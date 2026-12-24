// The runtime the generated code sits on: structural scan, in-place unescape,
// raw spans, base64, and the snprintf-style encoder.
#include "jshg.h"

#include <limits.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>

static int checks = 0, failures = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        checks++; \
        if (!(cond)) {                                                         \
            failures++; \
            fprintf(stderr, "\n  %s:%d: CHECK(%s)", __FILE__, __LINE__, #cond); \
        }                                                                      \
    } while (0)

// The failure hook is the caller's: here it unwinds to whoever armed it, which
// is how a test asserts that bad input is rejected.
static jmp_buf  trap;
static int      trapped;
static JshgErr  last_err;

void jshg_fail(const char *at, JshgErr err)
{
    (void)at;
    last_err = err;
    if (trapped) longjmp(trap, 1);
    fprintf(stderr, "\n  unexpected failure, err=%d", (int)err);
    abort();
}

static char  heap[1 << 20], scratch_mem[1 << 20];
static char  input[4096];

static JshgDec open(const char *text, JshgArena *perm, JshgArena *scratch)
{
    size_t n = strlen(text);
    memcpy(input, text, n + 1);
    *perm    = (JshgArena){.beg = heap, .end = heap + sizeof heap};
    *scratch = (JshgArena){.beg = scratch_mem,
                           .end = scratch_mem + sizeof scratch_mem};

    JshgDec d;
    jshg_dec_init(&d, input, n, perm, scratch);
    return d;
}

#define WITH(text, d)                                                          \
    JshgArena perm, scratch; \
    JshgDec d = open((text), &perm, &scratch)

// --- cases -------------------------------------------------------------------

static void test_scanner_is_lazy(void)
{
    // The scanner stays just ahead of the parse rather than running the whole
    // document first, and it is never behind it -- decoding rewrites strings in
    // place, so a byte the parse overwrites must already have been read.
    WITH("{\"a\":[1,2,3],\"b\":{\"c\":[4]},\"tail\":\"x\"}", d);
    CHECK(d.count_n == 0);
    CHECK(d.scan_p == d.base);

    jshg_byte(&d, '{');
    JshgStr k = jshg_key(&d);
    CHECK(k.n == 1);
    CHECK(k.p[0] == 'a');
    CHECK(d.scan_p >= d.p);
    CHECK(!d.scan_done);
    jshg_ws(&d);
    jshg_byte(&d, ':');

    // Sizing the array pulls the scanner to that array's close and no further.
    CHECK(jshg_count(&d) == 3);
    CHECK(!d.scan_done);
    CHECK(d.scan_p < d.end);

    jshg_dec_finish(&d);
    CHECK(d.scan_done);
    // Four containers: the outer object, both arrays, and the inner object.
    CHECK(d.count_n == 4);
}

static void test_string_is_scanned_before_it_is_rewritten(void)
{
    // Unescaping writes over the closing quote. If the scanner had not already
    // read it, the drain at the end would see a NUL where a quote belongs.
    WITH("{\"s\":\"hello\",\"t\":\"a\\nb\"}", d);

    jshg_byte(&d, '{');
    jshg_key(&d);
    jshg_ws(&d);
    jshg_byte(&d, ':');
    JshgStr s = jshg_str(&d);
    CHECK(s.n == 5);
    CHECK(memcmp(s.p, "hello", 5) == 0);

    jshg_ws(&d);
    jshg_byte(&d, ',');
    jshg_key(&d);
    jshg_ws(&d);
    jshg_byte(&d, ':');
    JshgStr e = jshg_str(&d);
    CHECK(e.n == 3);
    CHECK(memcmp(e.p, "a\nb", 3) == 0);

    jshg_ws(&d);
    jshg_byte(&d, '}');
    jshg_dec_finish(&d);
    CHECK(d.scan_done);
}

static void test_counts_are_positional(void)
{
    // Counts are keyed by where the container starts, so a decode that skips a
    // region needs no bookkeeping to stay in step.
    WITH("{\"skipped\":{\"deep\":[1,2,3,4]},\"wanted\":[9]}", d);

    jshg_byte(&d, '{');
    jshg_key(&d);
    jshg_ws(&d);
    jshg_byte(&d, ':');
    jshg_skip(&d); // consumes nothing from the count stream
    jshg_ws(&d);
    jshg_byte(&d, ',');
    jshg_key(&d);
    jshg_ws(&d);
    jshg_byte(&d, ':');

    CHECK(jshg_count(&d) == 1);
}

static void test_lazy_scan_still_rejects_a_bad_tail(void)
{
    checks++;
    trapped = 1;
    if (setjmp(trap) == 0) {
        JshgArena perm, scratch;
        JshgDec   d = open("{\"a\":1} trailing", &perm, &scratch);
        jshg_skip(&d);
        jshg_dec_finish(&d);
        failures++;
        fprintf(stderr, "\n  accepted trailing content after a lazy scan");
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
        JshgStr s = jshg_str(&d);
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

    CHECK(jshg_count(&d) == 2);
    jshg_byte(&d, '{');
    JshgStr k1 = jshg_str(&d);
    CHECK(k1.n == 4 && memcmp(k1.p, "keep", 4) == 0);
    jshg_byte(&d, ':');

    JshgRaw raw  = jshg_raw(&d);
    const char *want = "{\"s\":\"a\\nb\",\"n\":[1,2]}";
    CHECK(raw.n == strlen(want));
    CHECK(memcmp(raw.p, want, raw.n) == 0);
    // Still a backslash and an 'n', not a newline.
    CHECK(memchr(raw.p, '\n', raw.n) == NULL);

    // Decoding continues correctly after a skipped region.
    jshg_byte(&d, ',');
    JshgStr k2 = jshg_str(&d);
    CHECK(k2.n == 4 && memcmp(k2.p, "then", 4) == 0);
    jshg_byte(&d, ':');
    JshgStr v = jshg_str(&d);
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
        double got = jshg_f64(&d);
        CHECK(got == exact[i].want);
    }
    {
        // Past 17 significant digits the scaled path is used, which is within a
        // few ulp rather than correctly rounded.
        WITH("1.7976931348623157e308", d);
        double got = jshg_f64(&d);
        double want = 1.7976931348623157e308;
        CHECK(got > want * 0.9999999999999 && got < want * 1.0000000000001);
    }
    {
        WITH("1e400", d);
        CHECK(jshg_f64(&d) > 1e308); // overflows to infinity, not NaN
    }
    {
        WITH("1e-400", d);
        CHECK(jshg_f64(&d) == 0.0);
    }
    {
        // An exponent too large for an int must not be accumulated into one.
        WITH("1e4294967296", d);
        CHECK(jshg_f64(&d) > 1e308);
    }
    {
        WITH("-9223372036854775808", d); // INT64_MIN, no positive counterpart
        CHECK(jshg_i64(&d) == INT64_MIN);
    }
    {
        WITH("9223372036854775807", d);
        CHECK(jshg_i64(&d) == INT64_MAX);
    }
    {
        WITH("18446744073709551615", d);
        CHECK(jshg_u64(&d) == UINT64_MAX);
    }
    // Past the limits is a range error, not a wrapped value.
    {
        checks++;
        trapped = 1;
        if (setjmp(trap) == 0) {
            WITH("9223372036854775808", d);
            jshg_i64(&d);
            failures++;
            fprintf(stderr, "\n  accepted an integer past INT64_MAX");
        } else {
            CHECK(last_err == JSHG_ERR_RANGE);
        }
        trapped = 0;
    }
    {
        checks++;
        trapped = 1;
        if (setjmp(trap) == 0) {
            WITH("18446744073709551616", d);
            jshg_u64(&d);
            failures++;
            fprintf(stderr, "\n  accepted an integer past UINT64_MAX");
        } else {
            CHECK(last_err == JSHG_ERR_RANGE);
        }
        trapped = 0;
    }

    {
        WITH("-12", d);
        CHECK(jshg_i64(&d) == -12);
    }
    {
        WITH("9007199254740993", d);
        CHECK(jshg_i64(&d) == 9007199254740993); // beyond a double's integers
    }
    {
        WITH("18446744073709551615", d);
        CHECK(jshg_u64(&d) == UINT64_MAX);
    }
    {
        WITH("1.5", d);
        CHECK(jshg_f64(&d) == 1.5);
    }
    {
        WITH("-2.5e3", d);
        CHECK(jshg_f64(&d) == -2500.0);
    }
    {
        WITH("true", d);
        CHECK(jshg_bool(&d) == 1);
    }
    {
        WITH("false", d);
        CHECK(jshg_bool(&d) == 0);
    }
}

static void test_base64_in_place(void)
{
    WITH("\"aGVsbG8=\"", d);
    JshgBytes b = jshg_bytes(&d);
    CHECK(b.n == 5);
    CHECK(memcmp(b.p, "hello", 5) == 0);
    CHECK((char *)b.p >= input); // decoded over the text it came from
}

static void test_encoder_reports_length(void)
{
    // snprintf semantics: the length needed is always reported, whatever fits
    // is written, and nothing is allocated.
    char    out[8];
    JshgEnc e = {out, sizeof out, 0};
    jshg_enc_chars(&e, "hello world", 11);
    CHECK(e.len == 13); // 11 plus two quotes
    CHECK(out[0] == '"' && out[1] == 'h');

    JshgEnc measure = {NULL, 0, 0};
    jshg_enc_chars(&measure, "hello world", 11);
    CHECK(measure.len == 13);
}

static void test_encoder_escapes(void)
{
    char    out[64];
    JshgEnc e = {out, sizeof out, 0};
    jshg_enc_chars(&e, "a\"b\\c\nd\x01", 8);
    out[e.len] = 0;
    CHECK(strcmp(out, "\"a\\\"b\\\\c\\nd\\u0001\"") == 0);
}

static void test_encoder_numbers(void)
{
    char    out[64];
    JshgEnc e = {out, sizeof out, 0};
    jshg_enc_i64(&e, -9223372036854775807LL - 1); // INT64_MIN has no positive
    out[e.len] = 0;
    CHECK(strcmp(out, "-9223372036854775808") == 0);

    e = (JshgEnc){out, sizeof out, 0};
    jshg_enc_f64(&e, 42.0);
    out[e.len] = 0;
    CHECK(strcmp(out, "42") == 0);
}

static void test_raw_splices_compacted(void)
{
    // A span carrying newlines must not break a line-delimited transport.
    char    out[64];
    JshgEnc e = {out, sizeof out, 0};
    JshgRaw r = {"{\n  \"a\" : 1,\n  \"b\" : \"x y\"\n}", 28};
    jshg_enc_raw(&e, r);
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
    JshgEnc ok = {sink, sizeof sink, 0};
    jshg_enc_raw(&ok, (JshgRaw){"{\"a\": [1, 2]}", 13});
    CHECK(ok.len == 11); // whitespace dropped on the way through

    const char *bad[] = {"{\"a\":}", "{\"a\":1", "[1,2] junk"};
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        checks++;
        trapped = 1;
        if (setjmp(trap) == 0) {
            JshgEnc e = {sink, sizeof sink, 0};
            jshg_enc_raw(&e, (JshgRaw){bad[i], (uint32_t)strlen(bad[i])});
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
        JshgEnc       e = {out, sizeof out, 0};
        jshg_enc_bytes(&e, (JshgBytes){src, n});
        out[e.len] = 0;

        WITH(out, d);
        JshgBytes back = jshg_bytes(&d);
        CHECK(back.n == n);
        CHECK(n == 0 || memcmp(back.p, src, n) == 0);
    }
}

static void test_rejects(void)
{
    const char *bad[] = {
        "{\"a\":1,}", "[1,2,]", "01", "1.", "\"unterminated",
        "\"\\q\"", "\"\\ud83d\"", "{\"a\" 1}", "[1] [2]", "\"\xc0\x80\"",
    };
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        checks++;
        trapped = 1;
        if (setjmp(trap) == 0) {
            JshgArena perm, scratch;
            JshgDec   d = open(bad[i], &perm, &scratch);
            jshg_skip(&d);
            jshg_dec_finish(&d);
            failures++;
            fprintf(stderr, "\n  accepted invalid input: %s", bad[i]);
        }
        trapped = 0;
    }

    // Depth is capped, and the cap is shared by the scan and the walk.
    checks++;
    trapped = 1;
    if (setjmp(trap) == 0) {
        static char deep[2 * JSHG_MAX_DEPTH + 8];
        for (int i = 0; i < JSHG_MAX_DEPTH + 2; i++) deep[i] = '[';
        for (int i = 0; i < JSHG_MAX_DEPTH + 2; i++) deep[JSHG_MAX_DEPTH + 2 + i] = ']';
        JshgArena perm    = {.beg = heap, .end = heap + sizeof heap};
        JshgArena scratch = {.beg = scratch_mem,
                             .end = scratch_mem + sizeof scratch_mem};
        JshgDec   d;
        jshg_dec_init(&d, deep, strlen(deep), &perm, &scratch);
        jshg_dec_finish(&d); // the scan is lazy, so make it run
        failures++;
        fprintf(stderr, "\n  accepted input past the depth limit");
    } else {
        CHECK(last_err == JSHG_ERR_DEPTH);
    }
    trapped = 0;
}

int main(void)
{
    test_scanner_is_lazy();
    test_string_is_scanned_before_it_is_rewritten();
    test_counts_are_positional();
    test_lazy_scan_still_rejects_a_bad_tail();
    test_unescape_in_place();
    test_raw_is_untouched();
    test_numbers();
    test_base64_in_place();
    test_encoder_reports_length();
    test_encoder_escapes();
    test_encoder_numbers();
    test_raw_splices_compacted();
    test_raw_validation();
    test_bytes_roundtrip();
    test_rejects();

    if (failures) {
        fprintf(stderr, "\n%d/%d checks failed\n", failures, checks);
        return 1;
    }
    printf("%d checks passed\n", checks);
    return 0;
}
