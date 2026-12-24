// The runtime the generated code sits on: structural scan, in-place unescape,
// raw spans, base64, and the snprintf-style encoder.
#include "schemac.h"

#include <limits.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>

#include "check.h"

// The failure hook is the caller's: here it unwinds to whoever armed it, which
// is how a test asserts that bad input is rejected.
static jmp_buf  trap;
static int      trapped;
static enum SchemacErr  last_err;

static const char *last_what;

void schemac_fail(const char *at, enum SchemacErr err)
{
    (void)at;
    last_err = err;
    if (trapped) longjmp(trap, 1);
    fprintf(stderr, "\n  unexpected failure, err=%d", (int)err);
    abort();
}

// The encode direction names the value instead of pointing into a buffer it
// has not got.
void schemac_enc_fail(const char *what, enum SchemacErr err)
{
    last_what = what;
    last_err  = err;
    if (trapped) longjmp(trap, 1);
    fprintf(stderr, "\n  unexpected encode failure: %s, err=%d", what, (int)err);
    abort();
}

static char  heap[1 << 20], scratch_mem[1 << 20];
static char  input[4096];

static struct Schemac__Dec open(const char *text, struct SchemacArena *perm,
                                struct SchemacArena *scratch)
{
    size_t n = strlen(text);
    memcpy(input, text, n + 1);
    *perm    = schemac_arena(heap, sizeof heap);
    *scratch = schemac_arena(scratch_mem, sizeof scratch_mem);

    struct Schemac__Dec d;
    schemac_dec_init(&d, input, n, perm, scratch);
    return d;
}

#define WITH(text, d)                                                          \
    struct SchemacArena perm, scratch; \
    struct Schemac__Dec d = open((text), &perm, &scratch)

// --- cases -------------------------------------------------------------------

static void test_the_scan_runs_only_where_it_is_asked_to(void)
{
    // The scan is not a first pass over the document. It runs over one
    // container, when the parse asks what that container holds or where it
    // ends, and over nothing else.
    WITH("{\"a\":[1,2,3],\"b\":{\"c\":[4]},\"tail\":\"x\"}", d);
    CHECK(d.count_n == 0);
    CHECK(d.scan_p == d.base);

    schemac_byte(&d, '{');
    struct SchemacStr k = schemac_key(&d);
    CHECK(k.n == 1);
    CHECK(k.p[0] == 'a');
    // Walking the key drove no scan: an object is paced by its own keys.
    CHECK(d.count_n == 0);
    schemac_ws(&d);
    schemac_byte(&d, ':');

    // Sizing the array scans that array, and stops at its close.
    CHECK(schemac_count(&d) == 3);
    CHECK(d.count_n == 1);
    CHECK(d.scan_p == d.base + 12); // one past the ']'
    schemac_skip(&d);               // the extent is already known

    // Stepping over the next member scans it, and the array nested in it, so
    // one scan answers for the whole subtree.
    schemac_ws(&d);
    schemac_byte(&d, ',');
    schemac_key(&d);
    schemac_ws(&d);
    schemac_byte(&d, ':');
    schemac_skip(&d);
    CHECK(d.count_n == 3);

    // The tail is read by the parse, and no scan goes near it.
    schemac_ws(&d);
    schemac_byte(&d, ',');
    schemac_key(&d);
    schemac_ws(&d);
    schemac_byte(&d, ':');
    CHECK(schemac_str(&d).n == 1);
    schemac_ws(&d);
    schemac_byte(&d, '}');
    schemac_dec_finish(&d);
    CHECK(d.count_n == 3);
}

static void test_string_is_scanned_before_it_is_rewritten(void)
{
    // Unescaping writes over the closing quote, so nothing may read those
    // bytes afterwards. The scan only ever runs ahead of the cursor, which is
    // what makes that safe.
    WITH("{\"s\":\"hello\",\"t\":\"a\\nb\"}", d);

    schemac_byte(&d, '{');
    schemac_key(&d);
    schemac_ws(&d);
    schemac_byte(&d, ':');
    struct SchemacStr s = schemac_str(&d);
    CHECK(s.n == 5);
    CHECK(memcmp(s.p, "hello", 5) == 0);

    schemac_ws(&d);
    schemac_byte(&d, ',');
    schemac_key(&d);
    schemac_ws(&d);
    schemac_byte(&d, ':');
    struct SchemacStr e = schemac_str(&d);
    CHECK(e.n == 3);
    CHECK(memcmp(e.p, "a\nb", 3) == 0);

    schemac_ws(&d);
    schemac_byte(&d, '}');
    schemac_dec_finish(&d);
}

static void test_counts_are_positional(void)
{
    // Counts are keyed by where the container starts, so a decode that skips a
    // region needs no bookkeeping to stay in step.
    WITH("{\"skipped\":{\"deep\":[1,2,3,4]},\"wanted\":[9]}", d);

    schemac_byte(&d, '{');
    schemac_key(&d);
    schemac_ws(&d);
    schemac_byte(&d, ':');
    schemac_skip(&d); // consumes nothing from the count stream
    schemac_ws(&d);
    schemac_byte(&d, ',');
    schemac_key(&d);
    schemac_ws(&d);
    schemac_byte(&d, ':');

    CHECK(schemac_count(&d) == 1);
}

static void test_the_scan_still_rejects_a_bad_tail(void)
{
    checks++;
    trapped = 1;
    if (setjmp(trap) == 0) {
        struct SchemacArena perm, scratch;
        struct Schemac__Dec   d = open("{\"a\":1} trailing", &perm, &scratch);
        schemac_skip(&d);
        schemac_dec_finish(&d);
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
        struct SchemacStr s = schemac_str(&d);
        CHECK(s.n == cases[i].n);
        CHECK(memcmp(s.p, cases[i].want, s.n) == 0);
        CHECK(s.p[s.n] == '\0'); // terminated over the closing quote
        CHECK(s.p >= input && s.p + s.n <= input + strlen(cases[i].text));
    }
}

static void test_raw_is_untouched(void)
{
    // The hazard worth guarding: a span handed back for pass-through or
    // deferred decoding must still be the bytes that arrived. Skipping must
    // therefore never unescape.
    const char *text = "{\"keep\":{\"s\":\"a\\nb\",\"n\":[1,2]},\"then\":\"x\"}";
    WITH(text, d);

    CHECK(schemac_count(&d) == 2);
    schemac_byte(&d, '{');
    struct SchemacStr k1 = schemac_str(&d);
    CHECK(k1.n == 4 && memcmp(k1.p, "keep", 4) == 0);
    schemac_byte(&d, ':');

    struct SchemacRaw raw  = schemac_raw(&d);
    const char *want = "{\"s\":\"a\\nb\",\"n\":[1,2]}";
    CHECK(raw.n == strlen(want));
    CHECK(memcmp(raw.p, want, raw.n) == 0);
    // Still a backslash and an 'n', not a newline.
    CHECK(memchr(raw.p, '\n', raw.n) == NULL);

    // Decoding continues correctly after a skipped region.
    schemac_byte(&d, ',');
    struct SchemacStr k2 = schemac_str(&d);
    CHECK(k2.n == 4 && memcmp(k2.p, "then", 4) == 0);
    schemac_byte(&d, ':');
    struct SchemacStr v = schemac_str(&d);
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
        double got = schemac_f64(&d);
        CHECK(got == exact[i].want);
    }
    {
        // Past 17 significant digits the scaled path is used, which is within a
        // few ulp rather than correctly rounded.
        WITH("1.7976931348623157e308", d);
        double got = schemac_f64(&d);
        double want = 1.7976931348623157e308;
        CHECK(got > want * 0.9999999999999 && got < want * 1.0000000000001);
    }
    {
        WITH("1e400", d);
        CHECK(schemac_f64(&d) > 1e308); // overflows to infinity, not NaN
    }
    {
        WITH("1e-400", d);
        CHECK(schemac_f64(&d) == 0.0);
    }
    {
        // An exponent too large for an int must not be accumulated into one.
        WITH("1e4294967296", d);
        CHECK(schemac_f64(&d) > 1e308);
    }
    {
        WITH("-9223372036854775808", d); // INT64_MIN, no positive counterpart
        CHECK(schemac_i64(&d) == INT64_MIN);
    }
    {
        WITH("9223372036854775807", d);
        CHECK(schemac_i64(&d) == INT64_MAX);
    }
    {
        WITH("18446744073709551615", d);
        CHECK(schemac_u64(&d) == UINT64_MAX);
    }
    // Past the limits is a range error, not a wrapped value.
    {
        checks++;
        trapped = 1;
        if (setjmp(trap) == 0) {
            WITH("9223372036854775808", d);
            schemac_i64(&d);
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
            schemac_u64(&d);
            failures++;
            fprintf(stderr, "\n  accepted an integer past UINT64_MAX");
        } else {
            CHECK(last_err == SCHEMAC_ERR_RANGE);
        }
        trapped = 0;
    }

    {
        WITH("-12", d);
        CHECK(schemac_i64(&d) == -12);
    }
    {
        WITH("9007199254740993", d);
        CHECK(schemac_i64(&d) == 9007199254740993); // beyond a double's integers
    }
    {
        WITH("18446744073709551615", d);
        CHECK(schemac_u64(&d) == UINT64_MAX);
    }
    {
        WITH("1.5", d);
        CHECK(schemac_f64(&d) == 1.5);
    }
    {
        WITH("-2.5e3", d);
        CHECK(schemac_f64(&d) == -2500.0);
    }
    {
        WITH("true", d);
        CHECK(schemac_bool(&d) == 1);
    }
    {
        WITH("false", d);
        CHECK(schemac_bool(&d) == 0);
    }
}

static void test_base64_in_place(void)
{
    WITH("\"aGVsbG8=\"", d);
    struct SchemacBytes b = schemac_bytes(&d);
    CHECK(b.n == 5);
    CHECK(memcmp(b.p, "hello", 5) == 0);
    CHECK((char *)b.p >= input); // decoded over the text it came from
}

static void test_encoder_reports_length(void)
{
    // snprintf semantics: the length needed is always reported, whatever fits
    // is written, and nothing is allocated.
    char    out[8];
    struct Schemac__Enc e = schemac_enc(out, sizeof out);
    schemac_enc_chars(&e, "hello world", 11);
    CHECK(e.len == 13); // 11 plus two quotes
    CHECK(out[0] == '"' && out[1] == 'h');

    struct Schemac__Enc measure = schemac_enc(NULL, 0);
    schemac_enc_chars(&measure, "hello world", 11);
    CHECK(measure.len == 13);
}

static void test_encoder_escapes(void)
{
    char    out[64];
    struct Schemac__Enc e = schemac_enc(out, sizeof out);
    schemac_enc_chars(&e, "a\"b\\c\nd\x01", 8);
    out[e.len] = 0;
    CHECK(strcmp(out, "\"a\\\"b\\\\c\\nd\\u0001\"") == 0);
}

static void test_encoder_numbers(void)
{
    char    out[64];
    struct Schemac__Enc e = schemac_enc(out, sizeof out);
    schemac_enc_i64(&e, -9223372036854775807LL - 1); // INT64_MIN has no positive
    out[e.len] = 0;
    CHECK(strcmp(out, "-9223372036854775808") == 0);

    e = schemac_enc(out, sizeof out);
    schemac_enc_f64(&e, 42.0);
    out[e.len] = 0;
    CHECK(strcmp(out, "42") == 0);
}

// 1e400 is well-formed JSON and overflows, so a decode can put an infinity in a
// struct that an encode is then asked to write. JSON cannot spell one, and the
// failure is about this program's value rather than about anyone's bytes: it
// goes to the encode hook, which takes a name, and not to the decode hook,
// which would take a position that does not exist.
static void test_encode_refuses_an_infinity(void)
{
    double inf;
    {
        WITH("1e400", d);
        inf = schemac_f64(&d);
        CHECK(inf > 1e308);
    }

    char out[32];
    checks++;
    trapped = 1;
    if (setjmp(trap) == 0) {
        struct Schemac__Enc e = schemac_enc(out, sizeof out);
        schemac_enc_f64(&e, inf);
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
    struct Schemac__Enc e = schemac_enc(out, sizeof out);
    struct SchemacRaw r = {"{\n  \"a\" : 1,\n  \"b\" : \"x y\"\n}", 28};
    schemac_enc_raw(&e, r);
    out[e.len] = 0;
    CHECK(strcmp(out, "{\"a\":1,\"b\":\"x y\"}") == 0); // spaces kept in strings
    CHECK(memchr(out, '\n', e.len) == NULL);
}

static void test_raw_validation(void)
{
    // A span that came from a decode is well formed by construction, but one
    // can be built by hand, and splicing a malformed one would emit invalid
    // JSON.
    char    sink[64];
    struct Schemac__Enc ok = schemac_enc(sink, sizeof sink);
    schemac_enc_raw(&ok, (struct SchemacRaw){"{\"a\": [1, 2]}", 13});
    CHECK(ok.len == 11); // whitespace dropped on the way through

    // A span with no bytes is the one malformed case with no byte to blame --
    // a member left unset carries a null pointer -- so it reports as a value
    // that cannot be written rather than as input that cannot be read.
    checks++;
    trapped = 1;
    if (setjmp(trap) == 0) {
        struct Schemac__Enc e = schemac_enc(sink, sizeof sink);
        schemac_enc_raw(&e, (struct SchemacRaw){0});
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
            struct Schemac__Enc e = schemac_enc(sink, sizeof sink);
            schemac_enc_raw(&e, (struct SchemacRaw){bad[i],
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
        struct Schemac__Enc   e = schemac_enc(out, sizeof out);
        schemac_enc_bytes(&e, (struct SchemacBytes){src, n});
        out[e.len] = 0;

        WITH(out, d);
        struct SchemacBytes back = schemac_bytes(&d);
        CHECK(back.n == n);
        CHECK(n == 0 || memcmp(back.p, src, n) == 0);
    }
}

// The limit is where it says it is: test_rejects takes it from above, this
// from below, so neither an off-by-one nor a silently lowered cap passes.
static void test_keep_decodes_without_rewriting(void)
{
    // An open object hands back its own bytes rather than a copy of them, so
    // decoding its declared members must not write over them. The escape is
    // the proof: unescaping in place shrinks the value and drops a terminator
    // on its closing quote, which would leave the span unparseable.
    const char *text = "{\"s\":\"a\\nb\"}";
    WITH(text, d);

    struct SchemacRaw raw = schemac_keep(&d);
    CHECK(raw.p == d.base && raw.n == strlen(text)); // the input, not a copy

    schemac_byte(&d, '{');
    struct SchemacStr k = schemac_key(&d);
    CHECK(k.n == 1 && k.p[0] == 's');
    schemac_byte(&d, ':');
    struct SchemacStr v = schemac_str(&d);
    schemac_byte(&d, '}');
    schemac_keep_end(&d);

    CHECK(v.n == 3 && memcmp(v.p, "a\nb", 4) == 0);
    CHECK(v.p < input || v.p >= input + sizeof input); // decoded beside it
    CHECK(memcmp(raw.p, text, raw.n) == 0); // every byte that arrived
}

static void test_keep_covers_base64(void)
{
    // Base64 decodes over its own text, which is the same hazard.
    const char *text = "{\"b\":\"aGk=\"}";
    WITH(text, d);

    struct SchemacRaw raw = schemac_keep(&d);
    schemac_byte(&d, '{');
    schemac_key(&d);
    schemac_byte(&d, ':');
    struct SchemacBytes b = schemac_bytes(&d);
    schemac_byte(&d, '}');
    schemac_keep_end(&d);

    CHECK(b.n == 2 && memcmp(b.p, "hi", 2) == 0);
    CHECK((char *)b.p < input || (char *)b.p >= input + sizeof input);
    CHECK(memcmp(raw.p, text, raw.n) == 0);
}

static size_t scan_scratch(const char *text)
{
    WITH(text, d);
    schemac_skip(&d); // stepping over the outer container scans it all
    schemac_dec_finish(&d);
    return (size_t)(scratch.beg - scratch_mem);
}

static void test_scratch_is_sized_by_containers(void)
{
    // The count table used to reserve a slot per input byte, so scratch cost
    // twelve bytes for every byte of document however few containers it held.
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
    // The stack of open containers used to be SCHEMAC_MAX_DEPTH levels however
    // shallow the document, which was 4,608 of the 4,800 bytes an ordinary
    // message reserved. The same containers side by side or nested now differ,
    // and the shallow case costs a fraction of the limit.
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

    struct SchemacArena perm    = schemac_arena(heap, sizeof heap);
    struct SchemacArena scratch = schemac_arena(scratch_mem, sizeof scratch_mem);
    struct Schemac__Dec d;
    schemac_dec_init(&d, deep, strlen(deep), &perm, &scratch);
    schemac_skip(&d);
    schemac_dec_finish(&d);
    CHECK(true); // reaching here without the hook firing is the assertion
}

// The walk is the only pass over most of a document now, so every check the
// scan used to make has to hold on the typed readers too -- test_rejects
// covers the same ground through schemac_skip.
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
    for (size_t i = 0; i < sizeof bad_strings / sizeof *bad_strings; i++) {
        checks++;
        trapped = 1;
        if (setjmp(trap) == 0) {
            WITH(bad_strings[i], d);
            schemac_str(&d);
            failures++;
            fprintf(stderr, "\n  schemac_str accepted invalid UTF-8 or escape");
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
    for (size_t i = 0; i < sizeof bad_numbers / sizeof *bad_numbers; i++) {
        checks++;
        trapped = 1;
        if (setjmp(trap) == 0) {
            WITH(bad_numbers[i].text, d);
            switch (bad_numbers[i].which) {
            case 0: schemac_i64(&d); break;
            case 1: schemac_u64(&d); break;
            default: schemac_f64(&d); break;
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
        struct SchemacStr s = schemac_str(&d);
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
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        checks++;
        trapped = 1;
        if (setjmp(trap) == 0) {
            struct SchemacArena perm, scratch;
            struct Schemac__Dec   d = open(bad[i], &perm, &scratch);
            schemac_skip(&d);
            schemac_dec_finish(&d);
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
        struct SchemacArena perm    = schemac_arena(heap, sizeof heap);
        struct SchemacArena scratch =
            schemac_arena(scratch_mem, sizeof scratch_mem);
        struct Schemac__Dec   d;
        schemac_dec_init(&d, deep, strlen(deep), &perm, &scratch);
        schemac_skip(&d); // stepping over the outermost array scans it all
        failures++;
        fprintf(stderr, "\n  accepted input past the depth limit");
    } else {
        CHECK(last_err == SCHEMAC_ERR_DEPTH);
    }
    trapped = 0;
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
    test_encoder_reports_length();
    test_encoder_escapes();
    test_encoder_numbers();
    test_encode_refuses_an_infinity();
    test_raw_splices_compacted();
    test_raw_validation();
    test_bytes_roundtrip();
    test_keep_decodes_without_rewriting();
    test_keep_covers_base64();
    test_scratch_is_sized_by_containers();
    test_scratch_is_sized_by_nesting();
    test_accepts_just_under_the_depth_limit();
    test_the_typed_readers_check_what_they_read();
    test_rejects();

    return check_report();
}
