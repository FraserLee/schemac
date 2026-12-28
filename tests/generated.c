#define GEN_IMPLEMENTATION
#include "gen.h"

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "check.h"

static jmp_buf trap;
static int     trapped;
static enum GenErr   last_err;
static const char  *last_what;

void schemac_gen_fail_hook(const char *at, enum GenErr err)
{
    (void)at;
    last_err = err;
    if (trapped) longjmp(trap, 1);
    fprintf(stderr, "\n  unexpected failure, err=%d", (int)err);
    abort();
}

void schemac_gen_enc_fail_hook(const char *what, enum GenErr err)
{
    last_what = what;
    last_err  = err;
    if (trapped) longjmp(trap, 1);
    fprintf(stderr, "\n  cannot encode %s, err=%d", what, (int)err);
    abort();
}

static char data_mem[1 << 20], scratch_mem[1 << 20];
static char buf[8192], out[8192];

#define LOAD(text)                                                             \
    struct Arena data = arena(data_mem, sizeof data_mem);                      \
    struct Arena scratch = arena(scratch_mem, sizeof scratch_mem);             \
    size_t  len     = strlen(text);                                            \
    memcpy(buf, (text), len + 1)

#define REJECTS(stmt)                                                          \
    do {                                                                       \
        checks++;                                                              \
        trapped = 1;                                                           \
        if (setjmp(trap) == 0) { stmt; failures++;                             \
            fprintf(stderr, "\n  %s:%d: accepted: %s", __FILE__, __LINE__, #stmt); } \
        trapped = 0;                                                           \
    } while (0)

static void test_typed_extras(void)
{
    LOAD("{\"name\":\"n\",\"vendor\":\"x\",\"other\":\"y\"}");

    struct GenLabelled v = {0};
    gen_decode_labelled(buf, len, &data, &scratch, &v);

    CHECK(v.extra.n == 2);
    CHECK(strcmp(v.extra.v[0].k, "vendor") == 0);
    CHECK(strcmp(v.extra.v[0].v, "x") == 0);
    CHECK(strcmp(v.extra.v[1].k, "other") == 0);

    size_t need = gen_encode_labelled(out, sizeof out, &v);
    out[need] = 0;
    CHECK(strcmp(out, "{\"name\":\"n\",\"vendor\":\"x\",\"other\":\"y\"}") == 0);

    // An extra key matching a declared member would produce a duplicate.
    v.extra.v[0].k = "name";
    REJECTS(gen_encode_labelled(out, sizeof out, &v));
    CHECK(last_err == GEN_ERR_DUPLICATE);
}

static void test_bounds_and_widths(void)
{
    {
        LOAD("{\"score\":5,\"tags\":[\"a\",\"b\"],\"small\":7,\"when\":1700000000}");
        struct GenBounded v = {0};
        gen_decode_bounded(buf, len, &data, &scratch, &v);
        CHECK(v.score == 5);
        CHECK(v.tags.n == 2);
        CHECK(v.small == 7);
        CHECK(v.when == 1700000000);
    }
    {
        LOAD("{\"score\":11}");
        struct GenBounded v = {0};
        REJECTS(gen_decode_bounded(buf, len, &data, &scratch, &v));
        CHECK(last_err == GEN_ERR_RANGE);
    }
    {
        LOAD("{\"score\":5,\"tags\":[\"a\",\"b\",\"c\",\"d\"]}");
        struct GenBounded v = {0};
        REJECTS(gen_decode_bounded(buf, len, &data, &scratch, &v));
        CHECK(last_err == GEN_ERR_RANGE);
    }
}

static void test_absent_null_and_value(void)
{
    // Distinguish absent, null and non-null values.
    {
        LOAD("{\"score\":1}");
        struct GenBounded v = {0};
        gen_decode_bounded(buf, len, &data, &scratch, &v);
        CHECK(!v.maybe);
        CHECK(!v.is_null.maybe);
    }
    {
        LOAD("{\"score\":1,\"maybe\":null}");
        struct GenBounded v = {0};
        gen_decode_bounded(buf, len, &data, &scratch, &v);
        CHECK(!v.maybe);
        CHECK(v.is_null.maybe);

        size_t need = gen_encode_bounded(out, sizeof out, &v);
        out[need] = 0;
        CHECK(strstr(out, "\"maybe\":null") != NULL);
    }
    {
        LOAD("{\"score\":1,\"maybe\":\"here\"}");
        struct GenBounded v = {0};
        gen_decode_bounded(buf, len, &data, &scratch, &v);
        CHECK(v.maybe);
        CHECK(!v.is_null.maybe);
        CHECK(strcmp(v.maybe, "here") == 0);
    }
}

static void decode_wide_int(void)
{
    struct Arena p2 = arena(data_mem, sizeof data_mem);
    struct Arena s2 = arena(scratch_mem, sizeof scratch_mem);
    const char *text = "{\"narrow\":4294967297}";
    size_t n = strlen(text);
    memcpy(buf, text, n + 1);
    struct GenNullPositions v = {0};
    gen_decode_null_positions(buf, n, &p2, &s2, &v);
}

static void decode_empty_tuple(void)
{
    LOAD("[]");
    struct GenTuple bad;
    gen_decode_tuple(buf, len, &data, &scratch, &bad);
}

static void test_tuple(void)
{
    LOAD("[\"head\",7,true,false]");

    struct GenTuple v = {0};
    gen_decode_tuple(buf, len, &data, &scratch, &v);
    CHECK(strcmp(v._0, "head") == 0);
    CHECK(v._1 == 7);
    CHECK(v.n == 2);
    CHECK(v.rest.n == 2);
    CHECK(v.rest.v[0] == 1);
    CHECK(v.rest.v[1] == 0);

    size_t need = gen_encode_tuple(out, sizeof out, &v);
    out[need] = 0;
    CHECK(strcmp(out, "[\"head\",7,true,false]") == 0);

    {
        LOAD("[\"head\"]");
        memset(&v, 0xbe, sizeof v);
        gen_decode_tuple(buf, len, &data, &scratch, &v);
        CHECK(v.n == 1);
        CHECK(strcmp(v._0, "head") == 0);
        CHECK(v._1 == 0);
        CHECK(v.rest.n == 0);
        need = gen_encode_tuple(out, sizeof out, &v);
        CHECK(need == 8 && memcmp(out, "[\"head\"]", 8) == 0);
    }
    REJECTS(decode_empty_tuple());
    CHECK(last_err == GEN_ERR_RANGE);

    v.n = 0;
    REJECTS(gen_encode_tuple(out, sizeof out, &v));
    CHECK(last_err == GEN_ERR_RANGE && strcmp(last_what, "Tuple") == 0);
    v.n = 3;
    REJECTS(gen_encode_tuple(out, sizeof out, &v));
    v.n = 1;
    v.rest.n = 1;
    REJECTS(gen_encode_tuple(out, sizeof out, &v));
    CHECK(last_err == GEN_ERR_RANGE);
}

static size_t encode_into(size_t need)
{
    out[need] = 0;
    return need;
}

static void test_pattern_properties(void)
{
    {
        LOAD("{\"id\":\"a\",\"x-trace\":\"t\",\"other\":1}");
        struct GenPatterns v = {0};
        gen_decode_patterns(buf, len, &data, &scratch, &v);
        CHECK(strcmp(v.id, "a") == 0);
        CHECK(v.pattern.n == 1);
        CHECK(strcmp(v.pattern.v[0].k, "x-trace") == 0);
        CHECK(strcmp(v.pattern.v[0].v, "t") == 0);
    }

    {
        LOAD("{\"id\":\"a\",\"x-trace\":\"t\",\"n\":5,\"x-b\":\"u\",\"\\u0078-c\":\"w\"}");
        struct GenRoutes v = {0};
        gen_decode_routes(buf, len, &data, &scratch, &v);
        CHECK(strcmp(v.id, "a") == 0);
        CHECK(v.pattern.n == 3);
        CHECK(strcmp(v.pattern.v[1].k, "x-b") == 0);
        CHECK(strcmp(v.pattern.v[2].k, "x-c") == 0);
        CHECK(v.extra.n == 1);
        CHECK(strcmp(v.extra.v[0].k, "n") == 0 && v.extra.v[0].v == 5);

        encode_into(gen_encode_routes(out, sizeof out, &v));
        CHECK(strcmp(out, "{\"id\":\"a\",\"x-trace\":\"t\",\"x-b\":\"u\","
                          "\"x-c\":\"w\",\"n\":5}") == 0);
    }
    {
        LOAD("{\"x-a\":1}");
        struct GenRoutes v = {0};
        REJECTS(gen_decode_routes(buf, len, &data, &scratch, &v));
        CHECK(last_err == GEN_ERR_SYNTAX);
    }
    {
        LOAD("{\"xa\":\"s\"}");
        struct GenRoutes v = {0};
        REJECTS(gen_decode_routes(buf, len, &data, &scratch, &v));
        CHECK(last_err == GEN_ERR_TYPE);
    }

    // Store the value under the first matching pattern and validate against both.
    {
        LOAD("{\"ab\":1,\"cb\":5,\"a\":-2}");
        struct GenOverlap v = {0};
        gen_decode_overlap(buf, len, &data, &scratch, &v);
        CHECK(v.pattern.n == 2 && v.pattern.v[0].v == 1 && v.pattern.v[1].v == -2);
        CHECK(v.pattern_2.n == 1 && strcmp(v.pattern_2.v[0].k, "cb") == 0);
        encode_into(gen_encode_overlap(out, sizeof out, &v));
        CHECK(strcmp(out, "{\"ab\":1,\"a\":-2,\"cb\":5}") == 0);
    }
    {
        LOAD("{\"ab\":-1}");
        struct GenOverlap v = {0};
        REJECTS(gen_decode_overlap(buf, len, &data, &scratch, &v));
        CHECK(last_err == GEN_ERR_SCHEMA);
    }
    {
        LOAD("{\"a\":\"s\"}");
        struct GenOverlap v = {0};
        REJECTS(gen_decode_overlap(buf, len, &data, &scratch, &v));
        CHECK(last_err == GEN_ERR_TYPE);
    }
    {
        LOAD("{\"zz\":1}"); // additionalProperties: false
        struct GenOverlap v = {0};
        REJECTS(gen_decode_overlap(buf, len, &data, &scratch, &v));
        CHECK(last_err == GEN_ERR_UNKNOWN);
    }

    // A declared property must also satisfy every matching pattern.
    {
        LOAD("{\"x-id\":\"abc\",\"x-n\":\"ab\"}");
        struct GenClaimed v = {0};
        gen_decode_claimed(buf, len, &data, &scratch, &v);
        CHECK(strcmp(v.x_id, "abc") == 0);
        CHECK(v.pattern.n == 1 && strcmp(v.pattern.v[0].v, "ab") == 0);
        CHECK(v.pattern_2.n == 0);
    }
    {
        LOAD("{\"x-id\":\"abcd\"}");
        struct GenClaimed v = {0};
        REJECTS(gen_decode_claimed(buf, len, &data, &scratch, &v));
        CHECK(last_err == GEN_ERR_SCHEMA);
    }
    {
        LOAD("{\"x-n\":\"a\"}");
        struct GenClaimed v = {0};
        REJECTS(gen_decode_claimed(buf, len, &data, &scratch, &v));
        CHECK(last_err == GEN_ERR_SCHEMA);
    }
    {
        LOAD("{\"x-n\":\"abcd\"}");
        struct GenClaimed v = {0};
        REJECTS(gen_decode_claimed(buf, len, &data, &scratch, &v));
        CHECK(last_err == GEN_ERR_RANGE);
    }

    // Emit retained members once, even when their keys contain escapes.
    {
        LOAD("{\"a\":\"1\",\"xy\":\"2\",\"\\u0078z\":\"3\",\"q\":[1]}");
        struct GenEchoed v = {0};
        gen_decode_echoed(buf, len, &data, &scratch, &v);
        CHECK(v.pattern.n == 2);
        v.pattern.v[0].v = "9";
        encode_into(gen_encode_echoed(out, sizeof out, &v));
        CHECK(strcmp(out, "{\"a\":\"1\",\"xy\":\"9\",\"xz\":\"3\",\"q\":[1]}") == 0);
    }

    {
        LOAD("{\"ab\":1,\"cd\":2}");
        struct GenWords v = {0};
        gen_decode_words(buf, len, &data, &scratch, &v);
        CHECK(v.n == 2 && strcmp(v.v[1].k, "cd") == 0 && v.v[1].v == 2);
    }
    {
        LOAD("{\"ab\":1,\"AB\":2}");
        struct GenWords v = {0};
        REJECTS(gen_decode_words(buf, len, &data, &scratch, &v));
        CHECK(last_err == GEN_ERR_UNKNOWN);
    }
    {
        LOAD("{\"ab\":1,\"CD\":\"x\",\"ef\":3}");
        struct GenSifted v = {0};
        gen_decode_sifted(buf, len, &data, &scratch, &v);
        CHECK(v.n == 2 && strcmp(v.v[1].k, "ef") == 0);
        encode_into(gen_encode_sifted(out, sizeof out, &v));
        CHECK(strcmp(out, "{\"ab\":1,\"ef\":3}") == 0);
    }
}

static void decode_cond(const char *text)
{
    LOAD(text);
    struct GenCond v = {0};
    gen_decode_cond(buf, len, &data, &scratch, &v);
}

// propertyNames checks decoded keys.
static void test_property_names(void)
{
    {
        LOAD("{\"id\":\"a\",\"abcde\":1,\"\\u0061bcde\":2,\"tally\":{\"ab\":3}}");
        struct GenTerse v = {0};
        gen_decode_terse(buf, len, &data, &scratch, &v);
        CHECK(strcmp(v.id, "a") == 0);
        CHECK(v.tally.n == 1 && v.tally.v[0].v == 3);
    }
    {
        LOAD("{\"abcdef\":1}");
        struct GenTerse v = {0};
        REJECTS(gen_decode_terse(buf, len, &data, &scratch, &v));
        CHECK(last_err == GEN_ERR_SCHEMA);
    }
    {
        LOAD("{\"tally\":{\"abcd\":1}}");
        struct GenTerse v = {0};
        REJECTS(gen_decode_terse(buf, len, &data, &scratch, &v));
        CHECK(last_err == GEN_ERR_SCHEMA);
    }
}

// `pattern` beside `format: byte` reads the base64 text.
static void test_byte_pattern(void)
{
    {
        LOAD("{\"b\":\"ZGk=\"}");
        struct GenCoded v = {0};
        gen_decode_coded(buf, len, &data, &scratch, &v);
        CHECK(v.b.n == 2 && memcmp(v.b.p, "di", 2) == 0);
    }
    {
        LOAD("{\"b\":\"aGk=\"}");
        struct GenCoded v = {0};
        REJECTS(gen_decode_coded(buf, len, &data, &scratch, &v));
        CHECK(last_err == GEN_ERR_PATTERN);
    }
    {
        LOAD("{\"b\":\"aGkhaGkhaGk=\"}");
        struct GenCoded v = {0};
        REJECTS(gen_decode_coded(buf, len, &data, &scratch, &v));
        CHECK(last_err == GEN_ERR_RANGE);
    }
    {
        LOAD("{\"b\":\"Z?k=\"}");
        struct GenCoded v = {0};
        REJECTS(gen_decode_coded(buf, len, &data, &scratch, &v));
        CHECK(last_err == GEN_ERR_TYPE);
    }
}

static void test_conditional_members_are_optional(void)
{
    // Conditional fields are optional in C. The validator enforces the condition.
    LOAD("{\"kind\":\"x\",\"xdata\":\"here\"}");

    struct GenCond v = {0};
    gen_decode_cond(buf, len, &data, &scratch, &v);
    CHECK(strcmp(v.kind, "x") == 0);
    CHECK(v.xdata);
    CHECK(!v.has.ydata);
    CHECK(strcmp(v.xdata, "here") == 0);

    decode_cond("{\"kind\":\"y\",\"ydata\":1}");
    REJECTS(decode_cond("{\"kind\":\"x\"}"));
    CHECK(last_err == GEN_ERR_SCHEMA);
    // The condition accepts a missing kind, so then still requires xdata.
    REJECTS(decode_cond("{}"));
    CHECK(last_err == GEN_ERR_SCHEMA);
}

static void test_null_is_a_branch(void)
{
    {
        LOAD("\"here\"");
        struct GenMaybe v = {0};
        gen_decode_maybe(buf, len, &data, &scratch, &v);
        CHECK(v.kind == GEN_MAYBE_STRING);
        CHECK(strcmp(v.string, "here") == 0);
        size_t need = gen_encode_maybe(out, sizeof out, &v);
        out[need] = 0;
        CHECK(strcmp(out, "\"here\"") == 0);
    }
    {
        LOAD("null");
        struct GenMaybe v = {0};
        gen_decode_maybe(buf, len, &data, &scratch, &v);
        CHECK(v.kind == GEN_MAYBE_NULL);
        size_t need = gen_encode_maybe(out, sizeof out, &v);
        out[need] = 0;
        CHECK(strcmp(out, "null") == 0);
    }
    {
        LOAD("[1,null,3]");
        struct GenMaybeItems v = {0};
        gen_decode_maybe_items(buf, len, &data, &scratch, &v);
        CHECK(v.n == 3);
        CHECK(v.v[1].kind == GEN_MAYBE_ITEMS_ITEM_NULL);
        size_t need = gen_encode_maybe_items(out, sizeof out, &v);
        out[need] = 0;
        CHECK(strcmp(out, "[1,null,3]") == 0);
    }
}

static void test_null_everywhere(void)
{
    // Members use presence bits. Array elements and map values need null tags.
    LOAD("{\"member\":null,\"items\":[\"a\",null],\"vals\":{\"k\":null}}");

    struct GenNullPositions v = {0};
    gen_decode_null_positions(buf, len, &data, &scratch, &v);
    CHECK(!v.member);
    CHECK(v.is_null.member);
    // Deduplication can change the type name; check the selected branches.
    CHECK(v.items.n == 2);
    CHECK(v.items.v[0].kind != v.items.v[1].kind);
    CHECK(v.vals.n == 1);
}

static void test_narrow_integer_does_not_wrap(void)
{
    REJECTS(decode_wide_int());
    CHECK(last_err == GEN_ERR_RANGE);
}

static void test_hostile_schema_text(void)
{
    LOAD("{\"a\\\"b\":\"one\",\"back\\\\slash\":\"two\","
         "\"a*/ int injected; /*b\":\"three\",\"quoted\":\"nl \\na\","
         "\"tied\":\"q'x\"}");
    struct GenHostile v = {0};
    gen_decode_hostile(buf, len, &data, &scratch, &v);
    CHECK(strcmp(v.a_b, "one") == 0);
    CHECK(v.back_slash);
    CHECK(strcmp(v.back_slash, "two") == 0);
    CHECK(strlen(v.a___int_injected____b) == 5);
    CHECK(v.quoted == GEN_HOSTILE_QUOTED_NL_A);
    CHECK(v.tied == GEN_HOSTILE_TIED_Q_X);

    // Check escaped output keys against a literal; decoding modified the input.
    {
        size_t n = gen_encode_hostile(out, sizeof out, &v);
        CHECK(n < sizeof out);
        out[n] = 0;
        CHECK(strcmp(out,
            "{\"a\\\"b\":\"one\",\"back\\\\slash\":\"two\","
            "\"a*/ int injected; /*b\":\"three\",\"quoted\":\"nl \\na\","
            "\"tied\":\"q'x\"}") == 0);
    }

    {
        LOAD("{\"a\\\"b\":\"x\",\"a*/ int injected; /*b\":\"y\","
             "\"tied\":\"q\\\\x\"}");
        struct GenHostile w = {0};
        gen_decode_hostile(buf, len, &data, &scratch, &w);
        CHECK(w.tied == GEN_HOSTILE_TIED_Q_X_2);
    }
}

// Keep \u0000 escaped in both enum constants and decoded C strings.
static void test_hostile_enum_nul_round_trips(void)
{
    LOAD("{\"a\\\"b\":\"x\",\"a*/ int injected; /*b\":\"y\","
         "\"quoted\":\"nul \\u0000a\"}");
    struct GenHostile v = {0};
    gen_decode_hostile(buf, len, &data, &scratch, &v);
    CHECK(v.has.quoted);
    CHECK(v.quoted == GEN_HOSTILE_QUOTED_NUL_U0000A);

    size_t n = gen_encode_hostile(out, sizeof out, &v);
    CHECK(n < sizeof out);
    out[n] = 0;
    CHECK(strlen(out) == n);
    CHECK(strcmp(out, "{\"a\\\"b\":\"x\",\"a*/ int injected; /*b\":\"y\","
                      "\"quoted\":\"nul \\u0000a\"}") == 0);
}

// Zero is reserved for unset enum values; encoding must reject it.
static void test_enum_zero_is_unset(void)
{
    CHECK(GEN_HOSTILE_QUOTED_DQ_ == 1);
    CHECK(GEN_HOSTILE_TIED_Q_X == 1);

    struct GenHostile v = {
        .a_b                   = "x",
        .a___int_injected____b = "y",
        .has.quoted            = true,
    };

    checks++;
    trapped = 1;
    if (setjmp(trap) == 0) {
        size_t n = gen_encode_hostile(out, sizeof out, &v);
        failures++;
        fprintf(stderr, "\n  encoded an unset enum as %.*s", (int)n, out);
    } else {
        CHECK(last_err == GEN_ERR_MISSING);
        CHECK(strcmp(last_what, "Hostile_Quoted") == 0);
    }
    trapped = 0;
}

// A constant needs storage only for its presence bit when optional.
static void test_pinned_members(void)
{
    static_assert(sizeof(struct GenPinned) ==
                  sizeof(struct { const char *p; bool a : 1, b : 1; }));
    const char *full = "{\"kind\":\"pin\",\"code\":-7,\"ratio\":0.5,"
                       "\"one\":\"only\",\"none\":null,\"nested\":{\"v\":1},"
                       "\"maybe\":\"here\",\"name\":\"n\"}";
    {
        LOAD(full);
        struct GenPinned v = {0};
        gen_decode_pinned(buf, len, &data, &scratch, &v);
        CHECK(v.has.maybe);
        CHECK(strcmp(v.name, "n") == 0);
    }
    {
        struct GenPinned v = {.name = "n", .has.maybe = true};
        size_t n = gen_encode_pinned(out, sizeof out, &v);
        out[n] = 0;
        CHECK(strcmp(out, full) == 0);
        v.has.maybe = false;
        n = gen_encode_pinned(out, sizeof out, &v);
        out[n] = 0;
        CHECK(strcmp(out, "{\"kind\":\"pin\",\"code\":-7,\"ratio\":0.5,"
                          "\"one\":\"only\",\"none\":null,\"nested\":{\"v\":1},"
                          "\"name\":\"n\"}") == 0);
    }

    static const struct { const char *text; enum GenErr err; } bad[] = {
        {"{\"kind\":\"pun\",\"code\":-7,\"ratio\":0.5,\"one\":\"only\","
         "\"none\":null,\"nested\":{\"v\":1},\"name\":\"n\"}", GEN_ERR_ENUM},
        {"{\"kind\":\"pin\",\"code\":-8,\"ratio\":0.5,\"one\":\"only\","
         "\"none\":null,\"nested\":{\"v\":1},\"name\":\"n\"}", GEN_ERR_RANGE},
        {"{\"kind\":\"pin\",\"code\":-7,\"ratio\":0.5,\"one\":\"only\","
         "\"none\":null,\"nested\":{\"v\":2},\"name\":\"n\"}", GEN_ERR_RANGE},
        {"{\"kind\":\"pin\",\"code\":-7,\"ratio\":0.5,\"one\":\"only\","
         "\"none\":null,\"nested\":{\"v\":1},\"maybe\":\"x\",\"name\":\"n\"}",
         GEN_ERR_ENUM},
        {"{\"code\":-7,\"ratio\":0.5,\"one\":\"only\",\"none\":null,"
         "\"nested\":{\"v\":1},\"name\":\"n\"}", GEN_ERR_MISSING},
    };
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        LOAD(bad[i].text);
        struct GenPinned v;
        REJECTS(gen_decode_pinned(buf, len, &data, &scratch, &v));
        CHECK(last_err == bad[i].err);
    }
}

static void test_tag_only_branch(void)
{
    {
        LOAD("{\"kind\":\"goblin\"}");
        struct GenBeast v = {0};
        gen_decode_beast(buf, len, &data, &scratch, &v);
        CHECK(v.kind == GEN_BEAST_GOBLIN);
        size_t n = gen_encode_beast(out, sizeof out, &v);
        out[n] = 0;
        CHECK(strcmp(out, "{\"kind\":\"goblin\"}") == 0);
    }
    {
        LOAD("{\"kind\":\"slime\",\"size\":3}");
        struct GenBeast v = {0};
        gen_decode_beast(buf, len, &data, &scratch, &v);
        CHECK(v.kind == GEN_BEAST_SLIME && v.slime.size == 3);
    }
}

static void test_scalar_bounds(void)
{
    {
        LOAD("{\"half\":0.5,\"even\":4,\"name\":\"ab\"}");
        struct GenLimits v = {0};
        gen_decode_limits(buf, len, &data, &scratch, &v);
        CHECK(v.half == 0.5);
        CHECK(v.even == 4);
        CHECK(strcmp(v.name, "ab") == 0);
    }
    {
        LOAD("{\"half\":0,\"even\":4,\"name\":\"ab\"}");
        struct GenLimits v = {0};
        REJECTS(gen_decode_limits(buf, len, &data, &scratch, &v));
    }
    {
        LOAD("{\"half\":10,\"even\":4,\"name\":\"ab\"}");
        struct GenLimits v = {0};
        REJECTS(gen_decode_limits(buf, len, &data, &scratch, &v));
    }
    {
        LOAD("{\"half\":0.3,\"even\":4,\"name\":\"ab\"}");
        struct GenLimits v = {0};
        REJECTS(gen_decode_limits(buf, len, &data, &scratch, &v));
    }
    {
        LOAD("{\"half\":0.5,\"even\":3,\"name\":\"ab\"}");
        struct GenLimits v = {0};
        REJECTS(gen_decode_limits(buf, len, &data, &scratch, &v));
    }
    {
        LOAD("{\"half\":0.5,\"even\":4,\"name\":\"a\"}");
        struct GenLimits v = {0};
        REJECTS(gen_decode_limits(buf, len, &data, &scratch, &v));
    }
    {
        LOAD("{\"half\":0.5,\"even\":4,\"name\":\"abcdef\"}");
        struct GenLimits v = {0};
        REJECTS(gen_decode_limits(buf, len, &data, &scratch, &v));
    }
    {
        LOAD("{\"half\":0.5,\"even\":4,\"name\":\"\\u00e9\\u00e9\"}");
        struct GenLimits v = {0};
        gen_decode_limits(buf, len, &data, &scratch, &v);
        CHECK(strlen(v.name) == 4);
    }
    {
        LOAD("{\"half\":0.5,\"even\":4,\"name\":\"\\u00e9\"}");
        struct GenLimits v = {0};
        REJECTS(gen_decode_limits(buf, len, &data, &scratch, &v));
    }
    {
        LOAD("{\"half\":0.5,\"even\":4,"
             "\"name\":\"\\u00e9\\u00e9\\u00e9\\u00e9\\u00e9\"}");
        struct GenLimits v = {0};
        gen_decode_limits(buf, len, &data, &scratch, &v);
        CHECK(strlen(v.name) == 10);
    }
    {
        LOAD("{\"half\":0.5,\"even\":4,\"name\":\"ab\",\"blob\":\"aGk=\"}");
        struct GenLimits v = {0};
        gen_decode_limits(buf, len, &data, &scratch, &v);
        CHECK(v.blob.n == 2 && memcmp(v.blob.p, "hi", 2) == 0);
    }
    {
        LOAD("{\"half\":0.5,\"even\":4,\"name\":\"ab\",\"blob\":\"aA\"}");
        struct GenLimits v = {0};
        REJECTS(gen_decode_limits(buf, len, &data, &scratch, &v));
    }
    {
        LOAD("{\"half\":0.5,\"even\":4,\"name\":\"ab\",\"blob\":\"aGVsbG8gd29y\"}");
        struct GenLimits v = {0};
        REJECTS(gen_decode_limits(buf, len, &data, &scratch, &v));
    }
    {
        LOAD("{\"half\":0.5,\"even\":4,\"name\":\"ab\",\"tag\":\"\\u0078-a\"}");
        struct GenLimits v = {0};
        gen_decode_limits(buf, len, &data, &scratch, &v);
        CHECK(strcmp(v.tag, "x-a") == 0);
    }
    {
        LOAD("{\"half\":0.5,\"even\":4,\"name\":\"ab\",\"tag\":\"y-a\"}");
        struct GenLimits v = {0};
        REJECTS(gen_decode_limits(buf, len, &data, &scratch, &v));
        CHECK(last_err == GEN_ERR_PATTERN);
    }
}

static void test_object_counts_and_dependencies(void)
{
    {
        LOAD("{\"a\":\"x\",\"b\":\"y\"}");
        struct GenCounted v = {0};
        gen_decode_counted(buf, len, &data, &scratch, &v);
        CHECK(strcmp(v.a, "x") == 0);
    }
    { // Undeclared members count towards the total.
        LOAD("{\"a\":\"x\"}");
        struct GenCounted v = {0};
        REJECTS(gen_decode_counted(buf, len, &data, &scratch, &v));
    }
    {
        LOAD("{\"a\":\"x\",\"b\":1,\"c\":2,\"d\":3}");
        struct GenCounted v = {0};
        REJECTS(gen_decode_counted(buf, len, &data, &scratch, &v));
    }
    {
        LOAD("{\"a\":\"x\",\"b\":\"y\"}");
        struct GenDepReq v = {0};
        gen_decode_dep_req(buf, len, &data, &scratch, &v);
        CHECK(strcmp(v.b, "y") == 0);
    }
    {
        LOAD("{\"a\":\"x\"}");
        struct GenDepReq v = {0};
        REJECTS(gen_decode_dep_req(buf, len, &data, &scratch, &v));
    }
    {
        LOAD("{\"b\":\"y\"}");
        struct GenDepReq v = {0};
        gen_decode_dep_req(buf, len, &data, &scratch, &v);
        CHECK(!v.a);
    }
}

// Numeric enums use a membership check at decode time.
static void test_numeric_and_boolean_enums(void)
{
    {
        LOAD("{\"grade\":2,\"ratio\":1.5,\"flag\":true}");
        struct GenPicked v = {0};
        gen_decode_picked(buf, len, &data, &scratch, &v);
        CHECK(v.grade == 2);
        CHECK(v.ratio == 1.5);
    }
    {
        LOAD("{\"grade\":4,\"ratio\":1.5,\"flag\":true}");
        struct GenPicked v = {0};
        REJECTS(gen_decode_picked(buf, len, &data, &scratch, &v));
    }
    {
        LOAD("{\"grade\":0,\"ratio\":1.5,\"flag\":true}");
        struct GenPicked v = {0};
        REJECTS(gen_decode_picked(buf, len, &data, &scratch, &v));
    }
    {
        LOAD("{\"grade\":2,\"ratio\":2.5,\"flag\":true}");
        struct GenPicked v = {0};
        REJECTS(gen_decode_picked(buf, len, &data, &scratch, &v));
    }
    {
        LOAD("{\"grade\":2,\"ratio\":1.5,\"flag\":false}");
        struct GenPicked v = {0};
        REJECTS(gen_decode_picked(buf, len, &data, &scratch, &v));
    }
}

static void decode_unique(const char *text)
{
    LOAD(text);
    struct GenUnique v = {0};
    gen_decode_unique(buf, len, &data, &scratch, &v);
}

// uniqueItems compares JSON values before conversion to C.
static void test_unique_items(void)
{
    {
        LOAD("{\"names\":[\"a\",\"\\u0062\"],\"scores\":[1,1.5,2e0],"
             "\"rows\":[{\"a\":1,\"b\":2},{\"b\":2,\"a\":1,\"c\":3}],"
             "\"mixed\":[1,\"1\",true,null,[1,2],[2,1],{\"a\":1}],"
             "\"dups\":[\"x\",\"x\"]}");
        struct GenUnique v = {0};
        gen_decode_unique(buf, len, &data, &scratch, &v);
        CHECK(v.names.n == 2);
        CHECK(strcmp(v.names.v[1], "b") == 0);
        CHECK(v.scores.n == 3);
        CHECK(v.rows.n == 2);
        CHECK(v.mixed.n == 7);
        CHECK(v.dups.n == 2);
    }
    {
        LOAD("{\"pair\":[1,2]}");
        struct GenUnique v = {0};
        gen_decode_unique(buf, len, &data, &scratch, &v);
        CHECK(v.pair._0 == 1);
    }

    REJECTS(decode_unique("{\"names\":[\"a\",\"\\u0061\"]}"));
    CHECK(last_err == GEN_ERR_DUPLICATE);

    REJECTS(decode_unique("{\"scores\":[1,1.000]}"));
    CHECK(last_err == GEN_ERR_DUPLICATE);
    REJECTS(decode_unique("{\"scores\":[0.05,5e-2]}"));
    CHECK(last_err == GEN_ERR_DUPLICATE);

    REJECTS(decode_unique("{\"rows\":[{\"a\":1,\"b\":2},{\"b\":2,\"a\":1}]}"));
    CHECK(last_err == GEN_ERR_DUPLICATE);

    REJECTS(decode_unique("{\"mixed\":[{\"a\":[1]}, { \"a\" : [ 1.0 ] }]}"));
    CHECK(last_err == GEN_ERR_DUPLICATE);
    REJECTS(decode_unique("{\"mixed\":[null,null]}"));
    CHECK(last_err == GEN_ERR_DUPLICATE);

    // uniqueItems also covers prefixItems.
    REJECTS(decode_unique("{\"pair\":[1,1]}"));
    CHECK(last_err == GEN_ERR_DUPLICATE);
}

// JSON equality ignores whitespace, number spelling and object member order.
static void test_compound_const_and_mixed_enum(void)
{
    {
        LOAD("{\"shape\":{ \"b\" : [2,3], \"a\":1},\"any\":\"a\"}");
        struct GenFixed v = {0};
        gen_decode_fixed(buf, len, &data, &scratch, &v);
        size_t n = gen_encode_fixed(out, sizeof out, &v);
        out[n] = 0;
        CHECK(strcmp(out, "{\"shape\":{\"a\":1,\"b\":[2,3]},\"any\":\"a\"}") == 0);
    }
    {
        LOAD("{\"shape\":{\"b\":[2,3],\"a\":1.0},\"any\":1}");
        struct GenFixed v = {0};
        gen_decode_fixed(buf, len, &data, &scratch, &v);
    }
    {
        LOAD("{\"shape\":{ \"a\" : 1 , \"b\" : [ 2 , 3 ] },\"any\":true}");
        struct GenFixed v = {0};
        gen_decode_fixed(buf, len, &data, &scratch, &v);
    }
    {
        LOAD("{\"shape\":{\"a\":1,\"b\":[2,3]},\"any\":null}");
        struct GenFixed v = {0};
        gen_decode_fixed(buf, len, &data, &scratch, &v);
    }
    {
        LOAD("{\"shape\":{\"a\":1,\"b\":[3,2]},\"any\":\"a\"}");
        struct GenFixed v = {0};
        REJECTS(gen_decode_fixed(buf, len, &data, &scratch, &v));
    }
    {
        LOAD("{\"shape\":{\"a\":2,\"b\":[2,3]},\"any\":\"a\"}");
        struct GenFixed v = {0};
        REJECTS(gen_decode_fixed(buf, len, &data, &scratch, &v));
    }
    {
        LOAD("{\"shape\":{\"a\":1,\"b\":[2,3]},\"any\":\"b\"}");
        struct GenFixed v = {0};
        REJECTS(gen_decode_fixed(buf, len, &data, &scratch, &v));
    }
}

static void decode_negations(const char *text)
{
    LOAD(text);
    struct GenNegations v = {0};
    gen_decode_negations(buf, len, &data, &scratch, &v);
}

// Check not against the original bytes before decoding.
static void test_negation(void)
{
    {
        LOAD("{\"notx\":\"y\",\"neither\":3,\"nota\":\"bc\",\"deep\":[1]}");
        struct GenNegations v = {0};
        gen_decode_negations(buf, len, &data, &scratch, &v);
        CHECK(strcmp(v.notx, "y") == 0);
        CHECK(v.neither == 3);
        CHECK(strcmp(v.nota, "bc") == 0);
        CHECK(v.deep.n == 1);
    }
    decode_negations("{}");

    REJECTS(decode_negations("{\"notx\":\"x\"}"));
    CHECK(last_err == GEN_ERR_SCHEMA);
    REJECTS(decode_negations("{\"notx\":\"\\u0078\"}"));
    CHECK(last_err == GEN_ERR_SCHEMA);
    REJECTS(decode_negations("{\"neither\":2}"));
    CHECK(last_err == GEN_ERR_SCHEMA);

    REJECTS(decode_negations("{\"never\":1}"));
    CHECK(last_err == GEN_ERR_SCHEMA);
    REJECTS(decode_negations("{\"never\":null}"));
    CHECK(last_err == GEN_ERR_SCHEMA);

    REJECTS(decode_negations("{\"nota\":\"abc\"}"));
    CHECK(last_err == GEN_ERR_SCHEMA);
    REJECTS(decode_negations("{\"nota\":\"\\u0061bc\"}"));
    CHECK(last_err == GEN_ERR_SCHEMA);
    decode_negations("{\"nota\":\"b\\u0061\"}");

    REJECTS(decode_negations("{\"deep\":[\"a\"]}"));
    CHECK(last_err == GEN_ERR_SCHEMA);
    REJECTS(decode_negations("{\"deep\":[]}"));
    CHECK(last_err == GEN_ERR_SCHEMA);
    decode_negations("{\"deep\":[\"a\",1]}");
}

static void decode_typeless(const char *text)
{
    LOAD(text);
    struct GenTypeless v = {0};
    gen_decode_typeless(buf, len, &data, &scratch, &v);
}

// Without type, each keyword constrains only values of the applicable type.
static void test_typeless(void)
{
    {
        LOAD("{\"min\":5,\"pat\":\"ab\",\"len\":\"ab\",\"both\":0,\"cfg\":{},"
             "\"need\":{\"a\":1},\"count\":{\"a\":1,\"b\":2},\"list\":[1,2]}");
        struct GenTypeless v = {0};
        gen_decode_typeless(buf, len, &data, &scratch, &v);
        CHECK(v.min.n == 1 && v.min.p[0] == '5');
        CHECK(v.list.n == 2 && v.list.v[1] == 2);
    }
    decode_typeless("{\"min\":\"s\",\"pat\":1,\"len\":12345,\"both\":[]}");

    REJECTS(decode_typeless("{\"min\":1}"));
    CHECK(last_err == GEN_ERR_SCHEMA);
    REJECTS(decode_typeless("{\"pat\":\"bc\"}"));
    CHECK(last_err == GEN_ERR_SCHEMA);
    REJECTS(decode_typeless("{\"len\":\"abc\"}"));
    CHECK(last_err == GEN_ERR_SCHEMA);
    REJECTS(decode_typeless("{\"both\":-1}"));
    CHECK(last_err == GEN_ERR_SCHEMA);
    REJECTS(decode_typeless("{\"both\":\"ab\"}"));
    CHECK(last_err == GEN_ERR_SCHEMA);

    REJECTS(decode_typeless("{\"cfg\":1}"));
    CHECK(last_err == GEN_ERR_TYPE);
    REJECTS(decode_typeless("{\"cfg\":[]}"));
    CHECK(last_err == GEN_ERR_TYPE);

    REJECTS(decode_typeless("{\"need\":{}}"));
    CHECK(last_err == GEN_ERR_SCHEMA);
    REJECTS(decode_typeless("{\"count\":{\"a\":1}}"));
    CHECK(last_err == GEN_ERR_SCHEMA);

    REJECTS(decode_typeless("{\"list\":7}"));
    CHECK(last_err == GEN_ERR_SYNTAX);
}

static void decode_rules(const char *text)
{
    LOAD(text);
    struct GenRules v = {0};
    gen_decode_rules(buf, len, &data, &scratch, &v);
}

// required can name undeclared keys. A map with required keys uses a struct.
static void test_rules_over_undeclared_names(void)
{
    {
        LOAD("{\"dict\":{\"k\":1,\"j\":2},\"held\":{\"x\":1,\"y\":2}}");
        struct GenRules v = {0};
        gen_decode_rules(buf, len, &data, &scratch, &v);
        CHECK(v.dict.extra.n == 2 && v.dict.extra.v[0].v == 1);
        CHECK(v.held.x == 1);
    }
    REJECTS(decode_rules("{\"dict\":{\"j\":2}}"));
    CHECK(last_err == GEN_ERR_MISSING);
    REJECTS(decode_rules("{\"held\":{\"x\":1}}"));
    CHECK(last_err == GEN_ERR_MISSING);
}

static void decode_conditions(const char *text)
{
    LOAD(text);
    struct GenConditions v = {0};
    gen_decode_conditions(buf, len, &data, &scratch, &v);
}

static void test_conditions(void)
{
    decode_conditions("{\"pet\":{\"kind\":\"dog\",\"bark\":\"woof\"},\"only\":15,"
                      "\"deps\":{\"card\":\"c\",\"billing\":\"b\"},\"some\":[1,7],"
                      "\"few\":[\"a\",1,\"b\"],\"none\":[1],\"maybe\":null}");
    decode_conditions("{\"pet\":{\"kind\":\"cat\",\"purr\":3},\"only\":3,"
                      "\"deps\":{\"billing\":\"b\"},\"none\":[],\"maybe\":[1]}");

    static const char *const bad[] = {
        "{\"pet\":{\"kind\":\"dog\"}}",              // then
        "{\"pet\":{\"kind\":\"cat\",\"bark\":\"x\"}}", // else
        "{\"only\":12}",
        "{\"deps\":{\"card\":\"c\"}}",
        "{\"some\":[1,2]}",
        "{\"some\":[]}",
        "{\"few\":[\"a\",1]}",
        "{\"few\":[\"a\",\"b\",\"c\",\"d\"]}",
        "{\"none\":[\"s\"]}",
        "{\"maybe\":[\"s\"]}",
    };
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        REJECTS(decode_conditions(bad[i]));
        CHECK(last_err == GEN_ERR_SCHEMA);
    }
}

static void decode_composed(const char *text)
{
    LOAD(text);
    struct GenComposed v = {0};
    gen_decode_composed(buf, len, &data, &scratch, &v);
}

// The validator enforces allOf constraints that the C layout cannot express.
static void test_composition(void)
{
    static const char *const ok[] = {
        "{}",
        "{\"short\":\"ab\"}",
        "{\"short2\":\"ab\"}",
        "{\"small\":5}",
        "{\"both\":2}",
        "{\"both\":\"s\"}",
        "{\"capped\":10}",
        "{\"nope\":6}",
        "{\"merged\":{\"id\":1,\"name\":\"n\"}}",
        "{\"clash\":{\"a\":\"abc\"}}",
        "{\"branch\":{\"kind\":\"s\",\"v\":\"x\"}}",
        "{\"branch\":{\"kind\":\"n\",\"v\":3}}",
        "{\"nmin\":0}",
        "{\"nmin\":null}",
        "{\"nstr\":\"ab\"}",
        "{\"nstr\":null}",
        "{\"nobj\":null}",
        "{\"nobj\":{\"a\":1}}",
    };
    static const char *const bad[] = {
        "{\"short\":\"abc\"}",
        "{\"short\":1}",
        "{\"short2\":\"abc\"}",
        "{\"short2\":1}",
        "{\"small\":6}",
        "{\"both\":0}",
        "{\"both\":4}",
        "{\"capped\":11}",
        "{\"capped\":-1}",
        "{\"nope\":7}",
        "{\"nope\":-1}",
        "{\"merged\":{\"name\":\"n\"}}",
        "{\"merged\":{\"id\":\"x\"}}",
        "{\"clash\":{\"a\":\"abcd\"}}",
        "{\"clash\":{\"a\":1}}",
        "{\"branch\":{\"kind\":\"s\",\"v\":3}}",
        "{\"branch\":{\"kind\":\"n\",\"v\":\"x\"}}",
        "{\"nmin\":-1}",
        "{\"nstr\":\"abc\"}",
        "{\"nobj\":{\"a\":\"x\"}}",
    };
    for (size_t i = 0; i < sizeof ok / sizeof *ok; i++) decode_composed(ok[i]);
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) REJECTS(decode_composed(bad[i]));
    {
        LOAD("{\"short2\":\"ab\",\"capped\":4,\"nmin\":3}");
        struct GenComposed v = {0};
        gen_decode_composed(buf, len, &data, &scratch, &v);
        CHECK(strcmp(v.short2, "ab") == 0);
        CHECK(v.capped == 4);
    }
}

// `mid`, inside `depth` of what `open` and `close` make.
static size_t nested(const char *open, const char *mid, const char *close, int depth)
{
    char *w = buf;
    for (int i = 0; i < depth; i++) w = stpcpy(w, open);
    w = stpcpy(w, mid);
    for (int i = 0; i < depth; i++) w = stpcpy(w, close);
    return (size_t)(w - buf);
}

static void test_recursion_is_bounded(void)
{
    struct Arena data = arena(data_mem, sizeof data_mem);
    struct Arena scratch = arena(scratch_mem, sizeof scratch_mem);

    size_t len = nested("{\"next\":", "{}", "}", SCHEMAC_MAX_DEPTH - 1);
    struct GenChain chain = {0};
    gen_decode_chain(buf, len, &data, &scratch, &chain);
    CHECK(gen_encode_chain(out, sizeof out, &chain) == len);

    len = nested("{\"next\":", "{}", "}", SCHEMAC_MAX_DEPTH);
    REJECTS(gen_decode_chain(buf, len, &data, &scratch, &chain));
    CHECK(last_err == GEN_ERR_DEPTH);

    len = nested("[", "null", "]", SCHEMAC_MAX_DEPTH);
    struct GenNest nest = {0};
    gen_decode_nest(buf, len, &data, &scratch, &nest);
    CHECK(gen_encode_nest(out, sizeof out, &nest) == len);

    len = nested("[", "null", "]", SCHEMAC_MAX_DEPTH + 1);
    REJECTS(gen_decode_nest(buf, len, &data, &scratch, &nest));
    CHECK(last_err == GEN_ERR_DEPTH);

    // A caller can build what no document decodes to.
    struct GenChain loop = {.next = &loop};
    REJECTS(gen_encode_chain(out, sizeof out, &loop));
    CHECK(last_err == GEN_ERR_DEPTH && strcmp(last_what, "Chain") == 0);
}

// Checking a child more than once a level would never finish.
static void test_deep_validation(void)
{
    struct Arena data = arena(data_mem, sizeof data_mem);
    struct Arena scratch = arena(scratch_mem, sizeof scratch_mem);
    size_t len;
#define DEEP(T, fn)                                                            \
    do {                                                                       \
        struct T v = {0};                                                      \
        len = nested("{\"k\":1,\"c\":", "{\"k\":1}", "}", 400);                 \
        ex_decode_##fn(buf, len, &data, &scratch, &v);                         \
        len = nested("{\"k\":1,\"c\":", "{\"k\":\"\"}", "}", 400);              \
        REJECTS(ex_decode_##fn(buf, len, &data, &scratch, &v));                \
    } while (0)
    DEEP(ExSpread, spread);
    DEEP(ExGuarded, guarded);
    DEEP(ExDoubled, doubled);
    DEEP(ExPing, ping);
}

int main(void)
{
    test_recursion_is_bounded();
    test_pinned_members();
    test_tag_only_branch();
    test_null_everywhere();
    test_hostile_schema_text();
    test_hostile_enum_nul_round_trips();
    test_enum_zero_is_unset();
    test_narrow_integer_does_not_wrap();
    test_null_is_a_branch();
    test_tuple();
    test_pattern_properties();
    test_byte_pattern();
    test_property_names();
    test_unique_items();
    test_conditional_members_are_optional();
    test_typed_extras();
    test_bounds_and_widths();
    test_scalar_bounds();
    test_object_counts_and_dependencies();
    test_numeric_and_boolean_enums();
    test_compound_const_and_mixed_enum();
    test_absent_null_and_value();
    test_negation();
    test_rules_over_undeclared_names();
    test_typeless();
    test_conditions();
    test_composition();
    test_deep_validation();

    return check_report();
}
