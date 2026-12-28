// The readers and writers that every generated header carries, on their own.
#include "runtime.h"

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>

#include "check.h"

static jmp_buf         trap;
static enum SchemacErr err;

void schemac_fail_hook(const char *at, enum SchemacErr e) { (void)at; err = e; longjmp(trap, 1); }
void schemac_enc_fail_hook(const char *what, enum SchemacErr e) { (void)what; err = e; longjmp(trap, 1); }

static char data_mem[1 << 20], scratch_mem[1 << 20], input[4096];

static struct Schemac__Dec open(const char *text, struct Arena *data, struct Arena *scratch)
{
    size_t n = strlen(text);
    memcpy(input, text, n + 1);
    *data    = arena(data_mem, sizeof data_mem);
    *scratch = arena(scratch_mem, sizeof scratch_mem);
    return schemac__dec(input, n, data, scratch);
}

#define WITH(text, d)                                                          \
    struct Arena        data, scratch;                                         \
    struct Schemac__Dec d = open((text), &data, &scratch)

#define LEN(a) (sizeof(a) / sizeof *(a))

#define FAILS(stmt, e, text)                                                   \
    do {                                                                       \
        if (setjmp(trap) == 0) {                                               \
            stmt;                                                              \
            fprintf(stderr, "\n  it took %s", text);                           \
            CHECK(!"rejected");                                                \
        } else CHECK(!(e) || err == (enum SchemacErr)(e));                     \
        if (setjmp(trap)) abort();                                             \
    } while (0)

static void test_strings(void)
{
    static const struct { const char *text, *want; } good[] = {
        {"\"plain\"", "plain"}, {"\"\"", ""}, {"\"a\\nb\"", "a\nb"}, {"\"\\u0041\"", "A"},
        {"\"\\u20ac\"", "\xe2\x82\xac"}, {"\"\\ud83d\\ude00\"", "\xf0\x9f\x98\x80"},
        {"\"long run then \\t tab\"", "long run then \t tab"},
        {"\"\xc3\xa9\xe2\x82\xac\xf0\x9f\x92\xa9\"", "\xc3\xa9\xe2\x82\xac\xf0\x9f\x92\xa9"},
    };
    for (size_t i = 0; i < LEN(good); i++) {
        WITH(good[i].text, d);
        const char *s = schemac__str(&d);
        CHECK(d.len == strlen(good[i].want) && strcmp(s, good[i].want) == 0);
    }

    static const char *const bad[] = {
        "\"\xc0\x80\"", "\"\xe0\x80\x80\"", // overlong
        "\"\xed\xa0\x80\"",                   // a surrogate
        "\"\xf5\x80\x80\x80\"",               // above U+10FFFF
        "\"\xc3\"", "\"\xc3\x28\"", "\"a\x01z\"", "\"raw\ncontrol\"",
        "\"\\q\"", "\"\\ud83d\"", "\"\\udc00\"", "\"\\u00\"", "\"unterminated",
    };
    for (volatile size_t i = 0; i < LEN(bad); i++) {
        WITH(bad[i], d);
        FAILS(schemac__str(&d), 0, bad[i]);
        FAILS((d = open(bad[i], &data, &scratch), schemac__skip(&d)), 0, bad[i]);
    }
}

static void test_rejects(void)
{
    static const char *const bad[] = {
        "{\"a\":1,}", "[1,2,]", "[1,,2]", "{\"a\" 1}", "[1] [2]", "{\"a\":1} x", "", "tru",
        "01", "1.", "1e", "-", ".5",
    };
    for (volatile size_t i = 0; i < LEN(bad); i++) {
        WITH(bad[i], d);
        FAILS((schemac__skip(&d), schemac__dec_finish(&d)), 0, bad[i]);
    }

    static char deep[SCHEMAC_MAX_DEPTH + 3];
    memset(deep, '[', sizeof deep - 1);
    WITH(deep, d);
    FAILS(schemac__skip(&d), SCHEMAC_ERR_DEPTH, "deep nesting");
}

static void test_reals(void)
{
    static const struct { const char *text; double want; } good[] = {
        {"1.5", 1.5}, {"-2.5e3", -2500.0}, {"0.1", 0.1}, {"1e-2", 0.01}, {"3.14159", 3.14159},
        {"1e22", 1e22}, {"-0.0", -0.0}, {"123456789.123", 123456789.123}, {"1e-400", 0},
        {"2.2250738585072014e-308", 2.2250738585072014e-308},
    };
    for (size_t i = 0; i < LEN(good); i++) {
        WITH(good[i].text, d);
        CHECK(schemac__real(&d, 64) == good[i].want);
    }
    {
        WITH("3.4028235e38", d); // rounds to FLT_MAX, from above
        CHECK((float)schemac__real(&d, 32) == 3.4028234663852886e38f);
    }
    // 1e4294967296 has an exponent that would wrap to 0 in an int.
    static const struct { const char *text; int bits; enum SchemacErr err; } bad[] = {
        {"1e400", 64, SCHEMAC_ERR_RANGE}, {"-1e309", 64, SCHEMAC_ERR_RANGE},
        {"1e4294967296", 64, SCHEMAC_ERR_RANGE}, {"1e39", 32, SCHEMAC_ERR_RANGE},
        {"01.5", 64, SCHEMAC_ERR_SYNTAX}, {"-.724", 64, 0},
    };
    for (volatile size_t i = 0; i < LEN(bad); i++) {
        WITH(bad[i].text, d);
        FAILS(schemac__real(&d, bad[i].bits), bad[i].err, bad[i].text);
    }
}

static void test_integers(void)
{
    static const struct { const char *text; int64_t want; } good[] = {
        {"-12", -12}, {"-9223372036854775808", INT64_MIN}, {"9223372036854775807", INT64_MAX},
        {"1.0", 1}, {"1e2", 100}, {"-1.50E+1", -15}, {"-0", 0}, {"-0.0e5", 0},
        {"0e999999999999999999999", 0}, {"100e-2", 1}, {"9007199254740993.0", 9007199254740993},
        {"123456789012345678e1", 1234567890123456780}, {"0.0001234e+7", 1234},
        {"9223372036854775807.000", INT64_MAX}, {"-9223372036854775.808e3", INT64_MIN},
        {"100000000000000000000000000000e-28", 10},
    };
    for (size_t i = 0; i < LEN(good); i++) {
        WITH(good[i].text, d);
        CHECK(schemac__i64(&d) == good[i].want && d.p == d.end);
    }
    static const struct { const char *text; uint64_t want; } goodu[] = {
        {"18446744073709551615", UINT64_MAX}, {"1844674407370955161.5e1", UINT64_MAX}, {"-0.0", 0},
    };
    for (size_t i = 0; i < LEN(goodu); i++) {
        WITH(goodu[i].text, d);
        CHECK(schemac__u64(&d) == goodu[i].want);
    }

    static const struct { const char *text; bool u; enum SchemacErr err; } bad[] = {
        {"9223372036854775808", 0, SCHEMAC_ERR_RANGE}, {"18446744073709551616", 1, SCHEMAC_ERR_RANGE},
        {"1.5", 0, SCHEMAC_ERR_TYPE},     {"1e-1", 0, SCHEMAC_ERR_TYPE},
        {"1.05e1", 1, SCHEMAC_ERR_TYPE},  {"1e-999999999999999999999", 1, SCHEMAC_ERR_TYPE},
        {"1e19", 0, SCHEMAC_ERR_RANGE},   {"-9223372036854775809.0", 0, SCHEMAC_ERR_RANGE},
        {"1e20", 1, SCHEMAC_ERR_RANGE},   {"18446744073709551616.0", 1, SCHEMAC_ERR_RANGE},
        {"1e999999999", 0, SCHEMAC_ERR_RANGE}, {"-1", 1, SCHEMAC_ERR_RANGE},
        {"1.", 0, SCHEMAC_ERR_SYNTAX},    {"1.e2", 0, SCHEMAC_ERR_SYNTAX},
        {"1e", 1, SCHEMAC_ERR_SYNTAX},    {"1e+", 1, SCHEMAC_ERR_SYNTAX},
        {"01", 0, SCHEMAC_ERR_SYNTAX},    {"00", 1, SCHEMAC_ERR_SYNTAX},
        {"-.5", 0, 0},   {".5", 1, 0},
    };
    for (volatile size_t i = 0; i < LEN(bad); i++) {
        WITH(bad[i].text, d);
        FAILS(bad[i].u ? (void)schemac__u64(&d) : (void)schemac__i64(&d), bad[i].err, bad[i].text);
    }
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
static void test_unique_items(void)
{
    static const struct { const char *text; bool want; } rows[] = {
        {"[]", true}, {"[1]", true}, {"[\"\\u0041\",\"B\"]", true}, {"[[1,2],[2,1]]", true},
        {"[1,\"1\",true,false,null,[],{}]", true},
        {"[1, 1.000]", false}, {"[3,2,1,2]", false}, {"[\"a\",\"b\",\"\\u0061\"]", false},
        {"[[1,[2]],[1.0,[2e0]]]", false}, {"[null,null]", false},
    };
    for (size_t i = 0; i < LEN(rows); i++) {
        WITH(rows[i].text, d);
        CHECK(schemac__unique_items(&d) == rows[i].want);
        CHECK(d.p == input && strcmp(input, rows[i].text) == 0);
    }
}

// --- encoding ----------------------------------------------------------------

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

// A span carrying newlines must not break a line-delimited transport.
static void test_encode_raw(void)
{
    char out[64] = {0};
    struct Schemac__Enc e = schemac__enc(out, sizeof out);
    schemac__enc_raw(&e, (struct Raw){"{\n  \"a\" : 1,\n  \"b\" : \"x y\"\n}", 28});
    CHECK(strcmp(out, "{\"a\":1,\"b\":\"x y\"}") == 0);

    static const char *const bad[] = {"", "{\"a\":}", "{\"a\":1", "[1,2] junk"};
    for (volatile size_t i = 0; i < LEN(bad); i++)
        FAILS(schemac__enc_raw(&e, (struct Raw){bad[i], (uint32_t)strlen(bad[i])}),
              SCHEMAC_ERR_SYNTAX, bad[i]);
    FAILS(schemac__enc_real(&e, 2 * 1e308, 64), SCHEMAC_ERR_RANGE, "an infinity");
}

static void test_base64(void)
{
    for (uint32_t n = 0; n <= 6; n++) {
        unsigned char       src[6] = {0xDE, 0xAD, 0xBE, 0xEF, 0x00, 0x7F};
        char                out[32] = {0};
        struct Schemac__Enc e = schemac__enc(out, sizeof out);
        schemac__enc_bytes(&e, (struct Bytes){src, n});
        WITH(out, d);
        struct Bytes back = schemac__b64(&d, schemac__str(&d));
        CHECK(back.n == n && memcmp(back.p, src, n) == 0);
    }
}

// --- scratch -----------------------------------------------------------------

// The scan's memory grows with the containers and their depth, not with the input.
static size_t scan_scratch(const char *text)
{
    WITH(text, d);
    schemac__skip(&d);
    schemac__dec_finish(&d);
    return (size_t)(scratch.beg - scratch_mem);
}

static void test_scratch_is_sized_by_containers(void)
{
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

int main(void)
{
    if (setjmp(trap)) abort();
    test_strings();
    test_rejects();
    test_reals();
    test_integers();
    test_multiple_of();
    test_json_eq();
    test_unique_items();
    test_encoder_scans_every_offset();
    test_encode_floats();
    test_encode_raw();
    test_base64();
    test_scratch_is_sized_by_containers();
    test_push_moves_to_a_new_block();
    return check_report();
}
