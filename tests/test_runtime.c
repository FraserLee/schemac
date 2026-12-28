// Built alone, and with a generated header in the same unit: either order must
// share Schemac__Dec and Arena.
#if defined RUNTIME_FIRST
#define SCHEMAC_DEFAULTS
#include "runtime.h"
#include "gen.h"
#elif defined GEN_IMPLEMENTATION
#define SCHEMAC_DEFAULTS
#include "gen.h"
#include "runtime.h"
#else
#include "runtime.h"
#endif

#include <limits.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>

#include "check.h"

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

void schemac_enc_fail_hook(const char *what, enum SchemacErr err)
{
    last_what = what;
    last_err  = err;
    if (trapped) longjmp(trap, 1);
    fprintf(stderr, "\n  unexpected encode failure: %s, err=%d", what, (int)err);
    abort();
}

static char  data_mem[1 << 20], scratch_mem[1 << 20];
static char  input[4096];

static struct Schemac__Dec open(const char *text, struct Arena *data,
                                struct Arena *scratch)
{
    size_t n = strlen(text);
    memcpy(input, text, n + 1);
    *data    = arena(data_mem, sizeof data_mem);
    *scratch = arena(scratch_mem, sizeof scratch_mem);

    return schemac__dec(input, n, data, scratch);
}

#define WITH(text, d)                                                          \
    struct Arena data, scratch; \
    struct Schemac__Dec d = open((text), &data, &scratch)

static void test_the_scan_runs_only_where_it_is_asked_to(void)
{
    WITH("{\"a\":[1,2,3],\"b\":{\"c\":[4]},\"tail\":\"x\"}", d);
    CHECK(d.count_n == 0);

    schemac__byte(&d, '{');
    const char *k = schemac__key(&d);
    CHECK(d.len == 1);
    CHECK(k[0] == 'a');
    // Reading an object key needs no scan.
    CHECK(d.count_n == 0);

    CHECK(schemac__count(&d) == 3);
    CHECK(d.count_n == 1);
    CHECK(d.counts[0].end == 12);
    schemac__skip(&d);

    // One scan records the entire subtree.
    schemac__ws(&d);
    schemac__byte(&d, ',');
    schemac__key(&d);
    schemac__skip(&d);
    CHECK(d.count_n == 3);

    schemac__ws(&d);
    schemac__byte(&d, ',');
    schemac__key(&d);
    schemac__str(&d);
    CHECK(d.len == 1);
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
    const char *s = schemac__str(&d);
    CHECK(d.len == 5);
    CHECK(memcmp(s, "hello", 5) == 0);

    schemac__ws(&d);
    schemac__byte(&d, ',');
    schemac__key(&d);
    const char *e = schemac__str(&d);
    CHECK(d.len == 3);
    CHECK(memcmp(e, "a\nb", 3) == 0);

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
    schemac__skip(&d); // consumes nothing from the count stream
    schemac__ws(&d);
    schemac__byte(&d, ',');
    schemac__key(&d);

    CHECK(schemac__count(&d) == 1);
}

static void test_the_scan_still_rejects_a_bad_tail(void)
{
    checks++;
    trapped = 1;
    if (setjmp(trap) == 0) {
        struct Arena data, scratch;
        struct Schemac__Dec   d = open("{\"a\":1} trailing", &data, &scratch);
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
        const char *s = schemac__str(&d);
        CHECK(d.len == cases[i].n);
        CHECK(memcmp(s, cases[i].want, d.len) == 0);
        CHECK(s[d.len] == '\0');
        CHECK(s >= input && s + d.len <= input + strlen(cases[i].text));
    }
}

static void test_raw_is_untouched(void)
{
    // Skipping must preserve raw bytes for forwarding or deferred decoding.
    const char *text = "{\"keep\":{\"s\":\"a\\nb\",\"n\":[1,2]},\"then\":\"x\"}";
    WITH(text, d);

    CHECK(schemac__count(&d) == 2);
    schemac__byte(&d, '{');
    const char *k1 = schemac__str(&d);
    CHECK(d.len == 4 && memcmp(k1, "keep", 4) == 0);
    schemac__byte(&d, ':');

    struct Raw raw  = schemac__raw(&d);
    const char *want = "{\"s\":\"a\\nb\",\"n\":[1,2]}";
    CHECK(raw.n == strlen(want));
    CHECK(memcmp(raw.p, want, raw.n) == 0);
    CHECK(memchr(raw.p, '\n', raw.n) == NULL);

    schemac__byte(&d, ',');
    const char *k2 = schemac__str(&d);
    CHECK(d.len == 4 && memcmp(k2, "then", 4) == 0);
    schemac__byte(&d, ':');
    const char *v = schemac__str(&d);
    CHECK(d.len == 1 && v[0] == 'x');
}

static void test_numbers(void)
{
    struct { const char *text; double want; } exact[] = {
        {"1.5", 1.5},          {"-2.5e3", -2500.0},   {"0.1", 0.1},
        {"1e-2", 0.01},        {"3.14159", 3.14159},  {"1e22", 1e22},
        {"-0.0", -0.0},        {"123456789.123", 123456789.123},
        {"2.2250738585072014e-308", 2.2250738585072014e-308},
    };
    for (size_t i = 0; i < sizeof exact / sizeof *exact; i++) {
        WITH(exact[i].text, d);
        double got = schemac__real(&d, 64);
        CHECK(got == exact[i].want);
    }
    {
        // Beyond 17 significant digits the scaled conversion can err by a few ulps.
        WITH("1.7976931348623157e308", d);
        double got = schemac__real(&d, 64);
        double want = 1.7976931348623157e308;
        CHECK(got > want * 0.9999999999999 && got < want * 1.0000000000001);
    }
    {
        WITH("1e-400", d);
        CHECK(schemac__real(&d, 64) == 0.0);
    }
    {
        WITH("3.4028235e38", d); // rounds to FLT_MAX, from above
        CHECK((float)schemac__real(&d, 32) == 3.4028234663852886e38f);
    }
    {
        WITH("0.1", d);
        CHECK(schemac__real(&d, 32) == 0.1);
    }
    // 1e4294967296 has an exponent that would wrap to 0 in an int.
    struct { const char *text; int is_float; } too_big[] = {
        {"1e400", 0}, {"-1e309", 0}, {"1e4294967296", 0}, {"1e39", 1}, {"-3.5e38", 1},
    };
    for (volatile size_t i = 0; i < sizeof too_big / sizeof *too_big; i++) {
        checks++;
        trapped = 1;
        if (setjmp(trap) == 0) {
            WITH(too_big[i].text, d);
            if (too_big[i].is_float) schemac__real(&d, 32);
            else                     schemac__real(&d, 64);
            failures++;
            fprintf(stderr, "\n  read %s", too_big[i].text);
        } else {
            CHECK(last_err == SCHEMAC_ERR_RANGE);
        }
        trapped = 0;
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
    struct { const char *text; int64_t want; } whole[] = {
        {"1.0", 1},                {"1e2", 100},           {"-1.50E+1", -15},
        {"-0", 0},                 {"-0.0e5", 0},          {"0e999999999999999999999", 0},
        {"100e-2", 1},             {"9007199254740993.0", 9007199254740993},
        {"123456789012345678e1", 1234567890123456780},
        {"0.0001234e+7", 1234},    {"9223372036854775807.000", INT64_MAX},
        {"-9223372036854775.808e3", INT64_MIN},
        {"100000000000000000000000000000e-28", 10},
    };
    for (size_t i = 0; i < sizeof whole / sizeof *whole; i++) {
        WITH(whole[i].text, d);
        CHECK(schemac__i64(&d) == whole[i].want);
        CHECK(d.p == d.end);
    }
    {
        WITH("1844674407370955161.5e1", d);
        CHECK(schemac__u64(&d) == UINT64_MAX);
    }
    {
        WITH("-0.0", d);
        CHECK(schemac__u64(&d) == 0);
    }
    struct { const char *text; int is_u; enum SchemacErr err; } not_whole[] = {
        {"1.5", 0, SCHEMAC_ERR_TYPE},     {"1e-1", 0, SCHEMAC_ERR_TYPE},
        {"1.05e1", 1, SCHEMAC_ERR_TYPE},  {"1e-999999999999999999999", 1, SCHEMAC_ERR_TYPE},
        {"1e19", 0, SCHEMAC_ERR_RANGE},   {"-9223372036854775809.0", 0, SCHEMAC_ERR_RANGE},
        {"1e20", 1, SCHEMAC_ERR_RANGE},   {"18446744073709551616.0", 1, SCHEMAC_ERR_RANGE},
        {"1e999999999", 0, SCHEMAC_ERR_RANGE}, {"-1", 1, SCHEMAC_ERR_RANGE},
        {"1.", 0, SCHEMAC_ERR_SYNTAX},    {"1.e2", 0, SCHEMAC_ERR_SYNTAX},
        {"1e", 1, SCHEMAC_ERR_SYNTAX},    {"1e+", 1, SCHEMAC_ERR_SYNTAX},
    };
    for (volatile size_t i = 0; i < sizeof not_whole / sizeof *not_whole; i++) {
        checks++;
        trapped = 1;
        if (setjmp(trap) == 0) {
            WITH(not_whole[i].text, d);
            if (not_whole[i].is_u) schemac__u64(&d);
            else                   schemac__i64(&d);
            failures++;
            fprintf(stderr, "\n  read %s as an integer", not_whole[i].text);
        } else {
            CHECK(last_err == not_whole[i].err);
        }
        trapped = 0;
    }
    {
        static char big[1000016];
        memset(big, '0', sizeof big);
        big[0] = '7';
        memcpy(big + 1000001, "e-1000000", 9);
        struct Schemac__Dec d = {0};
        d.p   = big;
        d.end = big + 1000010;
        CHECK(schemac__i64(&d) == 7);
        CHECK(d.p == d.end);
    }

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
        CHECK(schemac__i64(&d) == 9007199254740993);
    }
    {
        WITH("18446744073709551615", d);
        CHECK(schemac__u64(&d) == UINT64_MAX);
    }
    {
        WITH("1.5", d);
        CHECK(schemac__real(&d, 64) == 1.5);
    }
    {
        WITH("-2.5e3", d);
        CHECK(schemac__real(&d, 64) == -2500.0);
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
    struct Bytes b = schemac__b64(&d, schemac__str(&d));
    CHECK(b.n == 5);
    CHECK(memcmp(b.p, "hello", 5) == 0);
    CHECK((char *)b.p >= input);
}

static void test_base64_may_escape_its_slash(void)
{
    WITH("\"\\/w==\"", d);
    struct Bytes b = schemac__b64(&d, schemac__str(&d));
    CHECK(b.n == 1 && b.p[0] == 0xFF);
}

// A byte that needs an escape, or only looks like one, at every offset in a word.
static void test_encoder_scans_every_offset(void)
{
    static const unsigned char odd[] = {'"', '\\', 1, 0x1f, ' ', '!', '#', '[', 0x7f, 0x80,
                                        0xa2, 0xdc, 0xff};
    for (size_t n = 1; n < 20; n++)
        for (size_t at = 0; at < n; at++)
            for (size_t i = 0; i < sizeof odd; i++) {
                char text[20] = {0}, want[32], out[32];
                memset(text, 'a', n);
                text[at] = (char)odd[i];
                int head = (int)at, tail = (int)(n - at - 1);
                const char *esc = i < 2 ? "\\" : i == 2 ? "\\u0001" : i == 3 ? "\\u001f" : "";
                int need = snprintf(want, sizeof want, "\"%.*s%s%.*s%s\"", head, text, esc,
                                    i == 2 || i == 3 ? 0 : 1, text + at, text + n - tail);
                struct Schemac__Enc e = schemac__enc(out, sizeof out);
                schemac__enc_cstr(&e, text);
                CHECK(e.len == (size_t)need && memcmp(out, want, e.len) == 0);
            }
}

static void test_encoder_reports_length(void)
{
    // Report the full length even when the buffer truncates the output.
    char    out[8];
    struct Schemac__Enc e = schemac__enc(out, sizeof out);
    schemac__enc_cstr(&e, "hello world");
    CHECK(e.len == 13);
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
    schemac__enc_i64(&e, -9223372036854775807LL - 1);
    out[e.len] = 0;
    CHECK(strcmp(out, "-9223372036854775808") == 0);

    e = schemac__enc(out, sizeof out);
    schemac__enc_real(&e, 42.0, 64);
    out[e.len] = 0;
    CHECK(strcmp(out, "42") == 0);
}

static void test_multiple_of(void)
{
    static const struct { const char *v; uint64_t m; int exp; bool want; } rows[] = {
        {"19.99", 1, -2, true},   {"0.07", 1, -2, true},    {"0.075", 1, -2, false},
        {"1e308", 1, -8, true},   {"-7.5", 25, -1, true},   {"7", 25, -1, false},
        {"0e999", 3, 9, true},    {"100", 1, 3, false},     {"1e3", 1, 3, true},
        {"1e999999999999", 3, 0, false}, {"3e999999999999", 3, 0, true},
        {"3e-999999999999", 3, 0, false}, {"9007199254740993", 2, 0, false},
        {"184467440737095516150", UINT64_MAX / 10, 1, false},
        {"18446744073709551610", UINT64_MAX / 10, 1, true},
    };
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        const char *end = rows[i].v + strlen(rows[i].v);
        CHECK(schemac__multiple_of(rows[i].v, end, rows[i].m, rows[i].exp) == rows[i].want);
    }
}

static void test_encode_floats(void)
{
    static const struct { float v; const char *want; } rows[] = {
        {0.1f, "0.1"}, {3.4f, "3.4"}, {-2.5e-7f, "-2.5e-07"}, {16777216.0f, "16777216"},
        {3.4028234663852886e38f, "3.4028235e+38"},
    };
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        char out[32] = {0};
        struct Schemac__Enc e = schemac__enc(out, sizeof out);
        schemac__enc_real(&e, rows[i].v, 32);
        CHECK(strcmp(out, rows[i].want) == 0);
        CHECK((float)strtod(out, NULL) == rows[i].v);
    }
}

static void test_encode_refuses_an_infinity(void)
{
    WITH("1e400", d);
    double inf = schemac__real(&d, 0);
    CHECK(inf > 1e308);

    char out[32];
    checks++;
    trapped = 1;
    if (setjmp(trap) == 0) {
        struct Schemac__Enc e = schemac__enc(out, sizeof out);
        schemac__enc_real(&e, inf, 64);
        failures++;
        fprintf(stderr, "\n  encoded an infinity as %.*s", (int)e.len, out);
    } else {
        CHECK(last_err == SCHEMAC_ERR_RANGE);
        CHECK(last_what && *last_what);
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
    CHECK(strcmp(out, "{\"a\":1,\"b\":\"x y\"}") == 0);
    CHECK(memchr(out, '\n', e.len) == NULL);
}

static void test_raw_validation(void)
{
    char    sink[64];
    struct Schemac__Enc ok = schemac__enc(sink, sizeof sink);
    schemac__enc_raw(&ok, (struct Raw){"{\"a\": [1, 2]}", 13});
    CHECK(ok.len == 11);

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
        struct Bytes back = schemac__b64(&d, schemac__str(&d));
        CHECK(back.n == n);
        CHECK(n == 0 || memcmp(back.p, src, n) == 0);
    }
}

static void test_keep_decodes_without_rewriting(void)
{
    // Preserve raw open-object bytes when decoding escaped declared members.
    const char *text = "{\"s\":\"a\\nb\"}";
    WITH(text, d);

    struct Raw raw = schemac__keep(&d);
    CHECK(raw.p == d.base && raw.n == strlen(text));

    schemac__byte(&d, '{');
    const char *k = schemac__key(&d);
    CHECK(d.len == 1 && k[0] == 's');
    const char *v = schemac__str(&d);
    schemac__byte(&d, '}');
    schemac__keep_end(&d);

    CHECK(d.len == 3 && memcmp(v, "a\nb", 4) == 0);
    CHECK(v < input || v >= input + sizeof input);
    CHECK(memcmp(raw.p, text, raw.n) == 0);
}

static void test_keep_covers_base64(void)
{
    const char *text = "{\"b\":\"aGk=\"}";
    WITH(text, d);

    struct Raw raw = schemac__keep(&d);
    schemac__byte(&d, '{');
    schemac__key(&d);
    struct Bytes b = schemac__b64(&d, schemac__str(&d));
    schemac__byte(&d, '}');
    schemac__keep_end(&d);

    CHECK(b.n == 2 && memcmp(b.p, "hi", 2) == 0);
    CHECK((char *)b.p < input || (char *)b.p >= input + sizeof input);
    CHECK(memcmp(raw.p, text, raw.n) == 0);
}

static void test_retained_keys_outlive_scratch(void)
{
    // Retained keys must outlive scratch storage.
    WITH("\"a\\nb\":", d);
    const char *k = schemac__key_cstr(&d, schemac__key(&d));
    CHECK(strcmp(k, "a\nb") == 0);
    CHECK(k < scratch_mem || k >= scratch_mem + sizeof scratch_mem);
}

static size_t scan_scratch(const char *text)
{
    WITH(text, d);
    schemac__skip(&d);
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

    CHECK(scan_scratch(sparse) == scan_scratch(padded));
    CHECK(scan_scratch(dense) > scan_scratch(padded));
}

static int small_blocks(struct Arena *a, size_t need)
{
    static char block[8][256];
    int        *used = a->grow_ctx;
    if (need > sizeof *block || *used == 8) return 0;
    a->beg = block[(*used)++];
    a->end = a->beg + sizeof *block;
    return 1;
}

static void test_push_moves_to_a_new_block(void)
{
    int          used = 0;
    struct Arena a    = {.grow = small_blocks, .grow_ctx = &used};
    uint32_t    *v    = SCHEMAC__NEW(&a, uint32_t, 0);
    SCHEMAC__NEW(&a, char, 200);
    v = SCHEMAC__NEW(&a, uint32_t, 0);
    for (uint32_t i = 0; i < 25; i++) {
        v    = SCHEMAC__PUSH(&a, v, i);
        v[i] = i;
    }
    uint32_t sum = 0;
    for (uint32_t i = 0; i < 25; i++) sum += v[i];
    CHECK(sum == 300 && used == 2);
    CHECK(a.beg == (char *)(v + 25)); // and keeps no more than it needs
}

static void test_accepts_just_under_the_depth_limit(void)
{
    static char deep[2 * SCHEMAC_MAX_DEPTH + 8];
    int         levels = SCHEMAC_MAX_DEPTH - 2;
    for (int i = 0; i < levels; i++) deep[i] = '[';
    deep[levels] = '1';
    for (int i = 0; i < levels; i++) deep[levels + 1 + i] = ']';

    struct Arena data    = arena(data_mem, sizeof data_mem);
    struct Arena scratch = arena(scratch_mem, sizeof scratch_mem);
    struct Schemac__Dec d = schemac__dec(deep, strlen(deep), &data, &scratch);
    schemac__skip(&d);
    schemac__dec_finish(&d);
    CHECK(true);
}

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
            default: schemac__real(&d, 64); break;
            }
            failures++;
            fprintf(stderr, "\n  a number reader accepted %s",
                    bad_numbers[i].text);
        }
        trapped = 0;
    }

    {
        WITH("\"\xc3\xa9\xe2\x82\xac\xf0\x9f\x92\xa9\"", d);
        const char *s = schemac__str(&d);
        CHECK(d.len == 9);
        CHECK(memcmp(s, "\xc3\xa9\xe2\x82\xac\xf0\x9f\x92\xa9", 9) == 0);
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
            struct Arena data, scratch;
            struct Schemac__Dec   d = open(bad[i], &data, &scratch);
            schemac__skip(&d);
            schemac__dec_finish(&d);
            failures++;
            fprintf(stderr, "\n  accepted invalid input: %s", bad[i]);
        }
        trapped = 0;
    }

    // The scanner and decoder share a depth limit.
    checks++;
    trapped = 1;
    if (setjmp(trap) == 0) {
        static char deep[2 * SCHEMAC_MAX_DEPTH + 8];
        for (int i = 0; i < SCHEMAC_MAX_DEPTH + 2; i++) deep[i] = '[';
        for (int i = 0; i < SCHEMAC_MAX_DEPTH + 2; i++) deep[SCHEMAC_MAX_DEPTH + 2 + i] = ']';
        struct Arena data    = arena(data_mem, sizeof data_mem);
        struct Arena scratch =
            arena(scratch_mem, sizeof scratch_mem);
        struct Schemac__Dec d = schemac__dec(deep, strlen(deep), &data, &scratch);
        schemac__skip(&d);
        failures++;
        fprintf(stderr, "\n  accepted input past the depth limit");
    } else {
        CHECK(last_err == SCHEMAC_ERR_DEPTH);
    }
    trapped = 0;
}

// Among enough elements that none are compared pairwise.
static bool unique_among(const char *a, const char *b)
{
    char text[512];
    int  n = snprintf(text, sizeof text,
                      "[%s,70,71,72,73,74,75,76,77,78,79,80,81,82,83,84,85,86,%s]", a, b);
    struct Arena scratch = arena(scratch_mem, sizeof scratch_mem);
    char        *beg     = scratch.beg;
    bool         uniq    = schemac__unique(text, text + n, &scratch);
    CHECK(scratch.beg == beg);
    return uniq;
}

static void test_json_eq(void)
{
    static const char *const same[][2] = {
        {"1", "1.0"},            {"1", "1.00"},         {"1.0", "1.000e0"},
        {"100", "1e2"},          {"1.5", "15e-1"},      {"0.05", "5e-2"},
        {"0", "-0"},             {"0", "0.0e10"},       {"-2.50", "-2.5"},
        {"1e2", "100.000"},      {"123.456", "0.123456e3"},
        // Beyond 2^53, where converting to double would merge the two.
        {"10000000000000000001", "1.0000000000000000001e19"},
        {" 1 ", "1"},            {"[1,2]", "[ 1 , 2 ]"},
        {"{\"a\":1}", "{ \"a\" : 1 }"},
        {"[]", "[ ]"},           {"{}", "{\n}"},
        {"{\"a\":1,\"b\":2}", "{\"b\":2,\"a\":1}"},
        {"{\"a\":{\"x\":1,\"y\":2}}", "{\"a\":{\"y\":2,\"x\":1}}"},
        {"\"A\"", "\"\\u0041\""},
        {"\"a/b\"", "\"a\\/b\""},
        {"\"\\n\"", "\"\\u000a\""},
        {"\"caf\\u00e9\"", "\"caf\xc3\xa9\""},
        {"\"\\ud83d\\ude00\"", "\"\xf0\x9f\x98\x80\""},
        {"{\"\\u0041\":1}", "{\"A\":1}"},
        {"[{\"a\":[1,true,null,\"s\"]}]", "[ { \"a\" : [ 1.0, true, null, \"s\" ] } ]"},
    };
    for (size_t i = 0; i < sizeof same / sizeof *same; i++) {
        const char *a = same[i][0], *b = same[i][1];
        CHECK(schemac__json_eq(a, (uint32_t)strlen(a), b, (uint32_t)strlen(b)));
        CHECK(schemac__json_eq(b, (uint32_t)strlen(b), a, (uint32_t)strlen(a)));
        CHECK(!unique_among(a, b));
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
        CHECK(unique_among(a, b));
    }
}

// Equality checks must leave the input intact for decoding.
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
        CHECK(d.p == input);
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

#ifdef GEN_IMPLEMENTATION
static void test_beside_a_generated_header(void)
{
    struct Arena data = heap(), scratch = heap();
    char text[] = "{\"name\":\"n\"}";
    struct GenLabelled v = {0};
    gen_decode_labelled(text, sizeof text - 1, &data, &scratch, &v);
    CHECK(strcmp(v.name, "n") == 0);

    char key[] = "\"k\":";
    struct Schemac__Dec d = schemac__dec(key, sizeof key - 1, &data, &scratch);
    const char *k = schemac__key(&d);
    CHECK(d.len == 1 && k[0] == 'k');

    heap_free(&data);
    heap_free(&scratch);
}
#endif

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
    test_encoder_scans_every_offset();
    test_encoder_reports_length();
    test_encoder_escapes();
    test_encoder_numbers();
    test_multiple_of();
    test_encode_floats();
    test_encode_refuses_an_infinity();
    test_raw_splices_compacted();
    test_raw_validation();
    test_bytes_roundtrip();
    test_keep_decodes_without_rewriting();
    test_keep_covers_base64();
    test_retained_keys_outlive_scratch();
    test_scratch_is_sized_by_containers();
    test_push_moves_to_a_new_block();
    test_accepts_just_under_the_depth_limit();
    test_the_typed_readers_check_what_they_read();
    test_rejects();
    test_json_eq();
    test_unique_items_leaves_the_input_alone();
#ifdef GEN_IMPLEMENTATION
    test_beside_a_generated_header();
#endif

    return check_report();
}
