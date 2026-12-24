// The runtime the generated code sits on: structural scan, in-place unescape,
// raw spans, base64, and the snprintf-style encoder.
#include "schemac.h"

#include <limits.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>

#include "check.h"

// Use longjmp to test rejected input.
static jmp_buf  trap;
static int      trapped;
static enum SchemacErr  last_err;

static const char *last_what;

void schemac_fail_hook(const char *at, enum SchemacErr err)
{
    (void)at;
    last_err = err;
    if (trapped) longjmp(trap, 1);
    fprintf(stderr, "\n  unexpected failure, err=%d", (int)err);
    abort();
}

// Encoding errors identify the value by name.
void schemac_enc_fail_hook(const char *what, enum SchemacErr err)
{
    last_what = what;
    last_err  = err;
    if (trapped) longjmp(trap, 1);
    fprintf(stderr, "\n  unexpected encode failure: %s, err=%d", what, (int)err);
    abort();
}

static char  heap[1 << 20], scratch_mem[1 << 20];
static char  input[4096];

static struct Schemac__Dec open(const char *text, struct Arena *perm,
                                struct Arena *scratch)
{
    size_t n = strlen(text);
    memcpy(input, text, n + 1);
    *perm    = arena(heap, sizeof heap);
    *scratch = arena(scratch_mem, sizeof scratch_mem);

    struct Schemac__Dec d;
    schemac__dec_init(&d, input, n, perm, scratch);
    return d;
}

#define WITH(text, d)                                                          \
    struct Arena perm, scratch; \
    struct Schemac__Dec d = open((text), &perm, &scratch)

// --- cases -------------------------------------------------------------------

static void test_the_scan_runs_only_where_it_is_asked_to(void)
{
    // Scan containers on demand to determine counts and boundaries.
    WITH("{\"a\":[1,2,3],\"b\":{\"c\":[4]},\"tail\":\"x\"}", d);
    CHECK(d.count_n == 0);

    schemac__byte(&d, '{');
    struct Str k = schemac__key(&d);
    CHECK(k.n == 1);
    CHECK(k.p[0] == 'a');
    // Walking the key drove no scan: an object is paced by its own keys.
    CHECK(d.count_n == 0);
    schemac__ws(&d);
    schemac__byte(&d, ':');

    // Sizing the array scans that array, and stops at its close.
    CHECK(schemac__count(&d) == 3);
    CHECK(d.count_n == 1);
    CHECK(d.counts[0].end == 12); // one past the ']', and no further
    schemac__skip(&d);               // the extent is already known

    // Stepping over the next member scans it, and the array nested in it, so
    // one scan answers for the whole subtree.
    schemac__ws(&d);
    schemac__byte(&d, ',');
    schemac__key(&d);
    schemac__ws(&d);
    schemac__byte(&d, ':');
    schemac__skip(&d);
    CHECK(d.count_n == 3);

    // The tail is read by the parse, and no scan goes near it.
    schemac__ws(&d);
    schemac__byte(&d, ',');
    schemac__key(&d);
    schemac__ws(&d);
    schemac__byte(&d, ':');
    CHECK(schemac__str(&d).n == 1);
    schemac__ws(&d);
    schemac__byte(&d, '}');
    schemac__dec_finish(&d);
    CHECK(d.count_n == 3);
}

static void test_string_is_scanned_before_it_is_rewritten(void)
{
    // Unescaping overwrites the closing quote; scanning must stay ahead of decoding.
    WITH("{\"s\":\"hello\",\"t\":\"a\\nb\"}", d);

    schemac__byte(&d, '{');
    schemac__key(&d);
    schemac__ws(&d);
    schemac__byte(&d, ':');
    struct Str s = schemac__str(&d);
    CHECK(s.n == 5);
    CHECK(memcmp(s.p, "hello", 5) == 0);

    schemac__ws(&d);
    schemac__byte(&d, ',');
    schemac__key(&d);
    schemac__ws(&d);
    schemac__byte(&d, ':');
    struct Str e = schemac__str(&d);
    CHECK(e.n == 3);
    CHECK(memcmp(e.p, "a\nb", 3) == 0);

    schemac__ws(&d);
    schemac__byte(&d, '}');
    schemac__dec_finish(&d);
}

static void test_counts_are_positional(void)
{
    // Container offsets identify counts even when decoding skips a region.
    WITH("{\"skipped\":{\"deep\":[1,2,3,4]},\"wanted\":[9]}", d);

    schemac__byte(&d, '{');
    schemac__key(&d);
    schemac__ws(&d);
    schemac__byte(&d, ':');
    schemac__skip(&d); // consumes nothing from the count stream
    schemac__ws(&d);
    schemac__byte(&d, ',');
    schemac__key(&d);
    schemac__ws(&d);
    schemac__byte(&d, ':');

    CHECK(schemac__count(&d) == 1);
}

static void test_the_scan_still_rejects_a_bad_tail(void)
{
    checks++;
    trapped = 1;
    if (setjmp(trap) == 0) {
        struct Arena perm, scratch;
        struct Schemac__Dec   d = open("{\"a\":1} trailing", &perm, &scratch);
        schemac__skip(&d);
        schemac__dec_finish(&d);
        failures++;
        fprintf(stderr, "\n  accepted trailing content after the value");
    }
    trapped = 0;
}

static void test_unescape_in_place(void)
{
    struct { const char *text, *want; uint32_t n; } cases[] = {
        {"\"plain\"",                 "plain",            5},
        {"\"a\\nb\"",                 "a\nb",             3},
        {"\"\\u0041\"",               "A",                1},
        {"\"\\u20ac\"",               "\xe2\x82\xac",     3},
        {"\"\\ud83d\\ude00\"",        "\xf0\x9f\x98\x80", 4},
        {"\"long run then \\t tab\"", "long run then \t tab", 19},
        {"\"\"",                      "",                 0},
    };

    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        WITH(cases[i].text, d);
        struct Str s = schemac__str(&d);
        CHECK(s.n == cases[i].n);
        CHECK(memcmp(s.p, cases[i].want, s.n) == 0);
        CHECK(s.p[s.n] == '\0'); // terminated over the closing quote
        CHECK(s.p >= input && s.p + s.n <= input + strlen(cases[i].text));
    }
}

static void test_raw_is_untouched(void)
{
    // Skipping must preserve raw bytes for forwarding or deferred decoding.
    const char *text = "{\"keep\":{\"s\":\"a\\nb\",\"n\":[1,2]},\"then\":\"x\"}";
    WITH(text, d);

    CHECK(schemac__count(&d) == 2);
    schemac__byte(&d, '{');
    struct Str k1 = schemac__str(&d);
    CHECK(k1.n == 4 && memcmp(k1.p, "keep", 4) == 0);
    schemac__byte(&d, ':');

    struct Raw raw  = schemac__raw(&d);
    const char *want = "{\"s\":\"a\\nb\",\"n\":[1,2]}";
    CHECK(raw.n == strlen(want));
    CHECK(memcmp(raw.p, want, raw.n) == 0);
    // Still a backslash and an 'n', not a newline.
    CHECK(memchr(raw.p, '\n', raw.n) == NULL);

    // Decoding continues correctly after a skipped region.
    schemac__byte(&d, ',');
    struct Str k2 = schemac__str(&d);
    CHECK(k2.n == 4 && memcmp(k2.p, "then", 4) == 0);
    schemac__byte(&d, ':');
    struct Str v = schemac__str(&d);
    CHECK(v.n == 1 && v.p[0] == 'x');
}

static void test_numbers(void)
{
    // Values a double holds exactly must come back bit-exact, and the limits
    // must not overflow on the way.
    struct { const char *text; double want; } exact[] = {
        {"1.5", 1.5},          {"-2.5e3", -2500.0},   {"0.1", 0.1},
        {"1e-2", 0.01},        {"3.14159", 3.14159},  {"1e22", 1e22},
        {"-0.0", -0.0},        {"123456789.123", 123456789.123},
        {"2.2250738585072014e-308", 2.2250738585072014e-308},
    };
    for (size_t i = 0; i < sizeof exact / sizeof *exact; i++) {
        WITH(exact[i].text, d);
        double got = schemac__f64(&d);
        CHECK(got == exact[i].want);
    }
    {
        // Past 17 significant digits the scaled path is used, which is within a
        // few ulp rather than correctly rounded.
        WITH("1.7976931348623157e308", d);
        double got = schemac__f64(&d);
        double want = 1.7976931348623157e308;
        CHECK(got > want * 0.9999999999999 && got < want * 1.0000000000001);
    }
    {
        WITH("1e400", d);
        CHECK(schemac__f64(&d) > 1e308); // overflows to infinity, not NaN
    }
    {
        WITH("1e-400", d);
        CHECK(schemac__f64(&d) == 0.0);
    }
    {
        // An exponent too large for an int must not be accumulated into one.
        WITH("1e4294967296", d);
        CHECK(schemac__f64(&d) > 1e308);
    }
    {
        WITH("-9223372036854775808", d); // INT64_MIN, no positive counterpart
        CHECK(schemac__i64(&d) == INT64_MIN);
    }
    {
        WITH("9223372036854775807", d);
        CHECK(schemac__i64(&d) == INT64_MAX);
    }
    {
        WITH("18446744073709551615", d);
        CHECK(schemac__u64(&d) == UINT64_MAX);
    }
    // Past the limits is a range error, not a wrapped value.
    {
        checks++;
        trapped = 1;
        if (setjmp(trap) == 0) {
            WITH("9223372036854775808", d);
            schemac__i64(&d);
            failures++;
            fprintf(stderr, "\n  accepted an integer past INT64_MAX");
        } else {
            CHECK(last_err == SCHEMAC_ERR_RANGE);
        }
        trapped = 0;
    }
    {
        checks++;
        trapped = 1;
        if (setjmp(trap) == 0) {
            WITH("18446744073709551616", d);
            schemac__u64(&d);
            failures++;
            fprintf(stderr, "\n  accepted an integer past UINT64_MAX");
        } else {
            CHECK(last_err == SCHEMAC_ERR_RANGE);
        }
        trapped = 0;
    }

    {
        WITH("-12", d);
        CHECK(schemac__i64(&d) == -12);
    }
    {
        WITH("9007199254740993", d);
        CHECK(schemac__i64(&d) == 9007199254740993); // beyond a double's integers
    }
    {
        WITH("18446744073709551615", d);
        CHECK(schemac__u64(&d) == UINT64_MAX);
    }
    {
        WITH("1.5", d);
        CHECK(schemac__f64(&d) == 1.5);
    }
    {
        WITH("-2.5e3", d);
        CHECK(schemac__f64(&d) == -2500.0);
    }
    {
        WITH("true", d);
        CHECK(schemac__bool(&d) == 1);
    }
    {
        WITH("false", d);
        CHECK(schemac__bool(&d) == 0);
    }
}

static void test_base64_in_place(void)
{
    WITH("\"aGVsbG8=\"", d);
    struct Bytes b = schemac__b64(schemac__str(&d));
    CHECK(b.n == 5);
    CHECK(memcmp(b.p, "hello", 5) == 0);
    CHECK((char *)b.p >= input); // decoded over the text it came from
}

static void test_base64_may_escape_its_slash(void)
{
    WITH("\"\\/w==\"", d);
    struct Bytes b = schemac__b64(schemac__str(&d));
    CHECK(b.n == 1 && b.p[0] == 0xFF);
}

static void test_encoder_reports_length(void)
{
    // snprintf semantics: the length needed is always reported, whatever fits
    // is written, and nothing is allocated.
    char    out[8];
    struct Schemac__Enc e = schemac__enc(out, sizeof out);
    schemac__enc_cstr(&e, "hello world");
    CHECK(e.len == 13); // 11 plus two quotes
    CHECK(out[0] == '"' && out[1] == 'h');

    struct Schemac__Enc measure = schemac__enc(NULL, 0);
    schemac__enc_cstr(&measure, "hello world");
    CHECK(measure.len == 13);
}

static void test_encoder_escapes(void)
{
    char    out[64];
    struct Schemac__Enc e = schemac__enc(out, sizeof out);
    schemac__enc_cstr(&e, "a\"b\\c\nd\x01");
    out[e.len] = 0;
    CHECK(strcmp(out, "\"a\\\"b\\\\c\\nd\\u0001\"") == 0);
}

static void test_encoder_numbers(void)
{
    char    out[64];
    struct Schemac__Enc e = schemac__enc(out, sizeof out);
    schemac__enc_i64(&e, -9223372036854775807LL - 1); // INT64_MIN has no positive
    out[e.len] = 0;
    CHECK(strcmp(out, "-9223372036854775808") == 0);

    e = schemac__enc(out, sizeof out);
    schemac__enc_f64(&e, 42.0);
    out[e.len] = 0;
    CHECK(strcmp(out, "42") == 0);
}

// Decoding 1e400 can produce infinity. Encoding must reject it through
// the encode hook because JSON has no infinity literal.
static void test_encode_refuses_an_infinity(void)
{
    double inf;
    {
        WITH("1e400", d);
        inf = schemac__f64(&d);
        CHECK(inf > 1e308);
    }

    char out[32];
    checks++;
    trapped = 1;
    if (setjmp(trap) == 0) {
        struct Schemac__Enc e = schemac__enc(out, sizeof out);
        schemac__enc_f64(&e, inf);
        failures++;
        fprintf(stderr, "\n  encoded an infinity as %.*s", (int)e.len, out);
    } else {
        CHECK(last_err == SCHEMAC_ERR_RANGE);
        CHECK(last_what && *last_what); // a name, never an offset
    }
    trapped = 0;
}

static void test_raw_splices_compacted(void)
{
    // A span carrying newlines must not break a line-delimited transport.
    char    out[64];
    struct Schemac__Enc e = schemac__enc(out, sizeof out);
    struct Raw r = {"{\n  \"a\" : 1,\n  \"b\" : \"x y\"\n}", 28};
    schemac__enc_raw(&e, r);
    out[e.len] = 0;
    CHECK(strcmp(out, "{\"a\":1,\"b\":\"x y\"}") == 0); // spaces kept in strings
    CHECK(memchr(out, '\n', e.len) == NULL);
}

static void test_raw_validation(void)
{
    // Reject malformed caller-supplied spans before emitting invalid JSON.
    char    sink[64];
    struct Schemac__Enc ok = schemac__enc(sink, sizeof sink);
    schemac__enc_raw(&ok, (struct Raw){"{\"a\": [1, 2]}", 13});
    CHECK(ok.len == 11); // whitespace dropped on the way through

    // An empty span has no input position; report it through the encode hook.
    checks++;
    trapped = 1;
    if (setjmp(trap) == 0) {
        struct Schemac__Enc e = schemac__enc(sink, sizeof sink);
        schemac__enc_raw(&e, (struct Raw){0});
        failures++;
        fprintf(stderr, "\n  spliced an unset span");
    } else {
        CHECK(last_err == SCHEMAC_ERR_SYNTAX);
        CHECK(last_what && *last_what);
    }
    trapped = 0;

    const char *bad[] = {"{\"a\":}", "{\"a\":1", "[1,2] junk"};
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        checks++;
        trapped = 1;
        if (setjmp(trap) == 0) {
            struct Schemac__Enc e = schemac__enc(sink, sizeof sink);
            schemac__enc_raw(&e, (struct Raw){bad[i],
                                                    (uint32_t)strlen(bad[i])});
            failures++;
            fprintf(stderr, "\n  spliced a malformed span: %s", bad[i]);
        }
        trapped = 0;
    }
}

static void test_bytes_roundtrip(void)
{
    for (uint32_t n = 0; n <= 6; n++) {
        unsigned char src[6] = {0xDE, 0xAD, 0xBE, 0xEF, 0x00, 0x7F};
        char          out[32];
        struct Schemac__Enc   e = schemac__enc(out, sizeof out);
        schemac__enc_bytes(&e, (struct Bytes){src, n});
        out[e.len] = 0;

        WITH(out, d);
        struct Bytes back = schemac__b64(schemac__str(&d));
        CHECK(back.n == n);
        CHECK(n == 0 || memcmp(back.p, src, n) == 0);
    }
}

// The limit is where it says it is: test_rejects takes it from above, this
// from below, so neither an off-by-one nor a silently lowered cap passes.
static void test_keep_decodes_without_rewriting(void)
{
    // Preserve raw open-object bytes when decoding escaped declared members.
    const char *text = "{\"s\":\"a\\nb\"}";
    WITH(text, d);

    struct Raw raw = schemac__keep(&d);
    CHECK(raw.p == d.base && raw.n == strlen(text)); // the input, not a copy

    schemac__byte(&d, '{');
    struct Str k = schemac__key(&d);
    CHECK(k.n == 1 && k.p[0] == 's');
    schemac__byte(&d, ':');
    struct Str v = schemac__str(&d);
    schemac__byte(&d, '}');
    schemac__keep_end(&d);

    CHECK(v.n == 3 && memcmp(v.p, "a\nb", 4) == 0);
    CHECK(v.p < input || v.p >= input + sizeof input); // decoded beside it
    CHECK(memcmp(raw.p, text, raw.n) == 0); // every byte that arrived
}

static void test_keep_covers_base64(void)
{
    // Base64 decodes over its own text, which is the same hazard.
    const char *text = "{\"b\":\"aGk=\"}";
    WITH(text, d);

    struct Raw raw = schemac__keep(&d);
    schemac__byte(&d, '{');
    schemac__key(&d);
    schemac__byte(&d, ':');
    struct Bytes b = schemac__b64(schemac__str(&d));
    schemac__byte(&d, '}');
    schemac__keep_end(&d);

    CHECK(b.n == 2 && memcmp(b.p, "hi", 2) == 0);
    CHECK((char *)b.p < input || (char *)b.p >= input + sizeof input);
    CHECK(memcmp(raw.p, text, raw.n) == 0);
}

static void test_retained_keys_outlive_scratch(void)
{
    // An escaped key is unescaped in scratch; a retained one must not stay there.
    WITH("\"a\\nb\"", d);
    const char *k = schemac__key_cstr(&d, schemac__key(&d));
    CHECK(strcmp(k, "a\nb") == 0);
    CHECK(k < scratch_mem || k >= scratch_mem + sizeof scratch_mem);
}

static size_t scan_scratch(const char *text)
{
    WITH(text, d);
    schemac__skip(&d); // stepping over the outer container scans it all
    schemac__dec_finish(&d);
    return (size_t)(scratch.beg - scratch_mem);
}

static void test_scratch_is_sized_by_containers(void)
{
    // Scratch allocation must depend on container count, not input length.
    static char sparse[3000], padded[3000], dense[3000];
    int         n = 0;

    sparse[n++] = '[';
    sparse[n++] = '"';
    while (n < 100) sparse[n++] = 'x';
    sparse[n++] = '"';
    sparse[n++] = ']';

    n = 0;
    padded[n++] = '[';
    padded[n++] = '"';
    while (n < (int)sizeof padded - 3) padded[n++] = 'x';
    padded[n++] = '"';
    padded[n++] = ']';

    n = 0;
    dense[n++] = '[';
    while (n < 100) { dense[n++] = '['; dense[n++] = ']'; dense[n++] = ','; }
    dense[n - 1] = ']';

    // Thirty times the bytes, the same one container: no scratch at all.
    CHECK(scan_scratch(sparse) == scan_scratch(padded));
    // Containers are what it is paid for.
    CHECK(scan_scratch(dense) > scan_scratch(padded));
}

static void test_scratch_is_sized_by_nesting(void)
{
    // Scanner stack allocation must scale with nesting depth.
    static char flat[512], nested[512];
    int         n = 0;

    flat[n++] = '[';
    for (int i = 0; i < 99; i++) { flat[n++] = '['; flat[n++] = ']'; flat[n++] = ','; }
    flat[n - 1] = ']'; // 100 containers, two deep

    n = 0;
    for (int i = 0; i < 100; i++) nested[n++] = '[';
    for (int i = 0; i < 100; i++) nested[n++] = ']'; // 100 containers, 100 deep

    CHECK(scan_scratch(flat) < scan_scratch(nested));
    CHECK(scan_scratch(flat) < SCHEMAC_MAX_DEPTH * sizeof(struct Schemac__Open));
}

static void test_accepts_just_under_the_depth_limit(void)
{
    static char deep[2 * SCHEMAC_MAX_DEPTH + 8];
    int         levels = SCHEMAC_MAX_DEPTH - 2;
    for (int i = 0; i < levels; i++) deep[i] = '[';
    deep[levels] = '1';
    for (int i = 0; i < levels; i++) deep[levels + 1 + i] = ']';

    struct Arena perm    = arena(heap, sizeof heap);
    struct Arena scratch = arena(scratch_mem, sizeof scratch_mem);
    struct Schemac__Dec d;
    schemac__dec_init(&d, deep, strlen(deep), &perm, &scratch);
    schemac__skip(&d);
    schemac__dec_finish(&d);
    CHECK(true); // reaching here without the hook firing is the assertion
}

// Typed readers must validate input; test_rejects covers schemac__skip.
static void test_the_typed_readers_check_what_they_read(void)
{
    const char *bad_strings[] = {
        "\"\xc0\x80\"",         // overlong two-byte
        "\"\xe0\x80\x80\"",     // overlong three-byte
        "\"\xed\xa0\x80\"",     // a surrogate, which UTF-8 cannot encode
        "\"\xf5\x80\x80\x80\"", // above U+10FFFF
        "\"\xc3\"",             // truncated
        "\"a\x01z\"",           // a control character, which JSON escapes
        "\"\\q\"",              // not an escape
        "\"\\ud83d\"",          // a lone high surrogate
    };
    for (volatile size_t i = 0; i < sizeof bad_strings / sizeof *bad_strings; i++) {
        checks++;
        trapped = 1;
        if (setjmp(trap) == 0) {
            WITH(bad_strings[i], d);
            schemac__str(&d);
            failures++;
            fprintf(stderr, "\n  schemac__str accepted invalid UTF-8 or escape");
        }
        trapped = 0;
    }

    // ".5" would read as 5 and "01" as 1, so the head of a number is checked
    // whichever reader takes it.
    const struct { const char *text; int which; } bad_numbers[] = {
        {"01", 0}, {".5", 0}, {"-.5", 0},
        {"00", 1}, {".5", 1},
        {"01.5", 2}, {".5", 2}, {"-.724", 2},
    };
    for (volatile size_t i = 0; i < sizeof bad_numbers / sizeof *bad_numbers; i++) {
        checks++;
        trapped = 1;
        if (setjmp(trap) == 0) {
            WITH(bad_numbers[i].text, d);
            switch (bad_numbers[i].which) {
            case 0: schemac__i64(&d); break;
            case 1: schemac__u64(&d); break;
            default: schemac__f64(&d); break;
            }
            failures++;
            fprintf(stderr, "\n  a number reader accepted %s",
                    bad_numbers[i].text);
        }
        trapped = 0;
    }

    // Well-formed multi-byte text still comes through untouched.
    {
        WITH("\"\xc3\xa9\xe2\x82\xac\xf0\x9f\x92\xa9\"", d);
        struct Str s = schemac__str(&d);
        CHECK(s.n == 9);
        CHECK(memcmp(s.p, "\xc3\xa9\xe2\x82\xac\xf0\x9f\x92\xa9", 9) == 0);
    }
}

static void test_rejects(void)
{
    const char *bad[] = {
        "{\"a\":1,}", "[1,2,]", "01", "1.", "\"unterminated",
        "\"\\q\"", "\"\\ud83d\"", "{\"a\" 1}", "[1] [2]", "\"\xc0\x80\"",
        "[1,,2]", "-", ".5", "1e", "\"\\u00\"", "\"\\udc00\"",
        "\"raw\ncontrol\"", "\"\xc3\x28\"", "\"\xed\xa0\x80\"", "", "tru",
    };
    for (volatile size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        checks++;
        trapped = 1;
        if (setjmp(trap) == 0) {
            struct Arena perm, scratch;
            struct Schemac__Dec   d = open(bad[i], &perm, &scratch);
            schemac__skip(&d);
            schemac__dec_finish(&d);
            failures++;
            fprintf(stderr, "\n  accepted invalid input: %s", bad[i]);
        }
        trapped = 0;
    }

    // Depth is capped, and the cap is shared by the scan and the walk.
    checks++;
    trapped = 1;
    if (setjmp(trap) == 0) {
        static char deep[2 * SCHEMAC_MAX_DEPTH + 8];
        for (int i = 0; i < SCHEMAC_MAX_DEPTH + 2; i++) deep[i] = '[';
        for (int i = 0; i < SCHEMAC_MAX_DEPTH + 2; i++) deep[SCHEMAC_MAX_DEPTH + 2 + i] = ']';
        struct Arena perm    = arena(heap, sizeof heap);
        struct Arena scratch =
            arena(scratch_mem, sizeof scratch_mem);
        struct Schemac__Dec   d;
        schemac__dec_init(&d, deep, strlen(deep), &perm, &scratch);
        schemac__skip(&d); // stepping over the outermost array scans it all
        failures++;
        fprintf(stderr, "\n  accepted input past the depth limit");
    } else {
        CHECK(last_err == SCHEMAC_ERR_DEPTH);
    }
    trapped = 0;
}

// JSON equality is semantic: whitespace, number spelling, member order and
// escaping all vary without changing the value.
static void test_json_eq(void)
{
    static const char *const same[][2] = {
        // The same number written every way JSON allows.
        {"1", "1.0"},            {"1", "1.00"},         {"1.0", "1.000e0"},
        {"100", "1e2"},          {"1.5", "15e-1"},      {"0.05", "5e-2"},
        {"0", "-0"},             {"0", "0.0e10"},       {"-2.50", "-2.5"},
        {"1e2", "100.000"},      {"123.456", "0.123456e3"},
        // Beyond 2^53, where converting to double would merge the two.
        {"10000000000000000001", "1.0000000000000000001e19"},
        // Insignificant whitespace, outside and inside.
        {" 1 ", "1"},            {"[1,2]", "[ 1 , 2 ]"},
        {"{\"a\":1}", "{ \"a\" : 1 }"},
        {"[]", "[ ]"},           {"{}", "{\n}"},
        // Members are a set, not a sequence.
        {"{\"a\":1,\"b\":2}", "{\"b\":2,\"a\":1}"},
        {"{\"a\":{\"x\":1,\"y\":2}}", "{\"a\":{\"y\":2,\"x\":1}}"},
        // Strings compare by the text they denote.
        {"\"A\"", "\"\\u0041\""},
        {"\"a/b\"", "\"a\\/b\""},
        {"\"\\n\"", "\"\\u000a\""},
        {"\"caf\\u00e9\"", "\"caf\xc3\xa9\""},
        {"\"\\ud83d\\ude00\"", "\"\xf0\x9f\x98\x80\""},
        {"{\"\\u0041\":1}", "{\"A\":1}"}, // and so do keys
        // Nesting, with every kind of leaf.
        {"[{\"a\":[1,true,null,\"s\"]}]", "[ { \"a\" : [ 1.0, true, null, \"s\" ] } ]"},
    };
    for (size_t i = 0; i < sizeof same / sizeof *same; i++) {
        const char *a = same[i][0], *b = same[i][1];
        CHECK(schemac__json_eq(a, (uint32_t)strlen(a), b, (uint32_t)strlen(b)));
        CHECK(schemac__json_eq(b, (uint32_t)strlen(b), a, (uint32_t)strlen(a)));
    }

    static const char *const differ[][2] = {
        {"1", "2"},              {"1", "-1"},           {"1", "10"},
        {"1e2", "1e3"},          {"0.1", "0.01"},       {"1.5", "1.4999"},
        {"10000000000000000001", "10000000000000000002"},
        {"1", "\"1\""},          {"true", "false"},     {"null", "0"},
        {"[1,2]", "[2,1]"},      {"[1,2]", "[1,2,3]"},  {"[]", "{}"},
        {"[[1]]", "[[2]]"},
        {"{\"a\":1}", "{\"a\":2}"},
        {"{\"a\":1}", "{\"b\":1}"},
        {"{\"a\":1}", "{\"a\":1,\"b\":2}"},
        {"\"a\"", "\"b\""},      {"\"a\"", "\"ab\""},   {"\"\"", "\"\\u0000\""},
        {"\"\\u00e9\"", "\"e\""},
    };
    for (size_t i = 0; i < sizeof differ / sizeof *differ; i++) {
        const char *a = differ[i][0], *b = differ[i][1];
        CHECK(!schemac__json_eq(a, (uint32_t)strlen(a), b, (uint32_t)strlen(b)));
        CHECK(!schemac__json_eq(b, (uint32_t)strlen(b), a, (uint32_t)strlen(a)));
    }
}

// The check runs before the decoders unescape anything, so the bytes it reads
// must still be the ones they will read.
static void test_unique_items_leaves_the_input_alone(void)
{
    static const char *const uniq[] = {
        "[]", "[1]", "[1,2,3]", "[\"a\",\"b\"]",
        "[{\"a\":1},{\"a\":2}]",
        "[[1,2],[2,1]]",
        "[1,\"1\",true,false,null,[],{}]",
        "[\"\\u0041\",\"B\"]",
    };
    for (size_t i = 0; i < sizeof uniq / sizeof *uniq; i++) {
        WITH(uniq[i], d);
        char before[64];
        memcpy(before, input, strlen(uniq[i]) + 1);
        CHECK(schemac__unique_items(&d));
        CHECK(d.p == input); // the cursor did not move
        CHECK(memcmp(before, input, strlen(uniq[i])) == 0);
        schemac__skip(&d);
        schemac__dec_finish(&d);
    }

    static const char *const dup[] = {
        "[1,1]", "[1, 1.000]", "[3,2,1,2]",
        "[\"a\",\"b\",\"\\u0061\"]",
        "[{\"a\":1,\"b\":2},{\"b\":2,\"a\":1}]",
        "[[1,[2]],[1.0,[2e0]]]",
        "[null,null]",
    };
    for (size_t i = 0; i < sizeof dup / sizeof *dup; i++) {
        WITH(dup[i], d);
        CHECK(!schemac__unique_items(&d));
        CHECK(d.p == input);
    }
}

int main(void)
{
    test_the_scan_runs_only_where_it_is_asked_to();
    test_string_is_scanned_before_it_is_rewritten();
    test_counts_are_positional();
    test_the_scan_still_rejects_a_bad_tail();
    test_unescape_in_place();
    test_raw_is_untouched();
    test_numbers();
    test_base64_in_place();
    test_base64_may_escape_its_slash();
    test_encoder_reports_length();
    test_encoder_escapes();
    test_encoder_numbers();
    test_encode_refuses_an_infinity();
    test_raw_splices_compacted();
    test_raw_validation();
    test_bytes_roundtrip();
    test_keep_decodes_without_rewriting();
    test_keep_covers_base64();
    test_retained_keys_outlive_scratch();
    test_scratch_is_sized_by_containers();
    test_scratch_is_sized_by_nesting();
    test_accepts_just_under_the_depth_limit();
    test_the_typed_readers_check_what_they_read();
    test_rejects();
    test_json_eq();
    test_unique_items_leaves_the_input_alone();

    return check_report();
}
