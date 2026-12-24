// Paths the MCP spec has no example of: a typed additionalProperties beside
// declared members, schema bounds, explicit integer widths, and a member that
// can be absent or null.
#define EX_IMPLEMENTATION
#include "ex.h"

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "check.h"

static jmp_buf trap;
static int     trapped;
static enum ExErr   last_err;
static const char  *last_what;

void ex_fail(const char *at, enum ExErr err)
{
    (void)at;
    last_err = err;
    if (trapped) longjmp(trap, 1);
    fprintf(stderr, "\n  unexpected failure, err=%d", (int)err);
    abort();
}

// The encode direction reports a name, not a buffer position.
void ex_enc_fail(const char *what, enum ExErr err)
{
    last_what = what;
    last_err  = err;
    if (trapped) longjmp(trap, 1);
    fprintf(stderr, "\n  cannot encode %s, err=%d", what, (int)err);
    abort();
}

static char perm_mem[1 << 20], scratch_mem[1 << 20];
static char buf[4096], out[4096];

#define LOAD(text)                                                             \
    struct ExArena perm = ex_arena(perm_mem, sizeof perm_mem);               \
    struct ExArena scratch = ex_arena(scratch_mem, sizeof scratch_mem);      \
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

    struct ExLabelled v = {0};
    ex_decode_labelled(buf, len, &perm, &scratch, &v);

    CHECK(v.extra.n == 2);
    // Keys are terminated, so they read as ordinary C strings.
    CHECK(strcmp(v.extra.v[0].k, "vendor") == 0);
    CHECK(strcmp(v.extra.v[0].v, "x") == 0);
    CHECK(strcmp(v.extra.v[1].k, "other") == 0);

    // Order is preserved on the way out.
    size_t need = ex_encode_labelled(&v, out, sizeof out);
    out[need] = 0;
    CHECK(strcmp(out, "{\"name\":\"n\",\"vendor\":\"x\",\"other\":\"y\"}") == 0);

    // An extra key that repeats a declared member would emit it twice.
    v.extra.v[0].k = "name";
    REJECTS(ex_encode_labelled(&v, out, sizeof out));
    CHECK(last_err == EX_ERR_DUPLICATE);
}

static void test_bounds_and_widths(void)
{
    {
        LOAD("{\"score\":5,\"tags\":[\"a\",\"b\"],\"small\":7,\"when\":1700000000}");
        struct ExBounded v = {0};
        ex_decode_bounded(buf, len, &perm, &scratch, &v);
        CHECK(v.score == 5);
        CHECK(v.tags.n == 2);
        CHECK(v.small == 7);
        CHECK(v.when == 1700000000); // epoch seconds, not a double
    }
    {
        LOAD("{\"score\":11}");
        struct ExBounded v = {0};
        REJECTS(ex_decode_bounded(buf, len, &perm, &scratch, &v));
        CHECK(last_err == EX_ERR_RANGE);
    }
    {
        LOAD("{\"score\":5,\"tags\":[\"a\",\"b\",\"c\",\"d\"]}");
        struct ExBounded v = {0};
        REJECTS(ex_decode_bounded(buf, len, &perm, &scratch, &v));
        CHECK(last_err == EX_ERR_RANGE);
    }
}

static void test_absent_null_and_value(void)
{
    // Three distinct states, which RFC 9535 and RFC 7396 both keep apart.
    {
        LOAD("{\"score\":1}");
        struct ExBounded v = {0};
        ex_decode_bounded(buf, len, &perm, &scratch, &v);
        CHECK(!v.maybe);
        CHECK(!v.is_null.maybe);
    }
    {
        LOAD("{\"score\":1,\"maybe\":null}");
        struct ExBounded v = {0};
        ex_decode_bounded(buf, len, &perm, &scratch, &v);
        CHECK(!v.maybe); // null, and the bit is what says it was there
        CHECK(v.is_null.maybe);

        // And null is written back as null, not dropped.
        size_t need = ex_encode_bounded(&v, out, sizeof out);
        out[need] = 0;
        CHECK(strstr(out, "\"maybe\":null") != NULL);
    }
    {
        LOAD("{\"score\":1,\"maybe\":\"here\"}");
        struct ExBounded v = {0};
        ex_decode_bounded(buf, len, &perm, &scratch, &v);
        CHECK(v.maybe);
        CHECK(!v.is_null.maybe);
        CHECK(strcmp(v.maybe, "here") == 0);
    }
}

// --- 2020-12 keywords --------------------------------------------------------

static void decode_wide_int(void)
{
    struct ExArena p2 = ex_arena(perm_mem, sizeof perm_mem);
    struct ExArena s2 = ex_arena(scratch_mem, sizeof scratch_mem);
    const char *text = "{\"narrow\":4294967297}";
    size_t n = strlen(text);
    memcpy(buf, text, n + 1);
    struct ExNullPositions v = {0};
    ex_decode_null_positions(buf, n, &p2, &s2, &v);
}

static void decode_short_tuple(void)
{
    struct ExArena p2 = ex_arena(perm_mem, sizeof perm_mem);
    struct ExArena s2 = ex_arena(scratch_mem, sizeof scratch_mem);
    const char *text = "[\"head\"]";
    size_t n = strlen(text);
    memcpy(buf, text, n + 1);
    struct ExTuple bad = {0};
    ex_decode_tuple(buf, n, &p2, &s2, &bad);
}

static void test_tuple(void)
{
    // prefixItems fixes the leading positions; `items` types what follows.
    LOAD("[\"head\",7,true,false]");

    struct ExTuple v = {0};
    ex_decode_tuple(buf, len, &perm, &scratch, &v);
    CHECK(strcmp(v._0, "head") == 0);
    CHECK(v._1 == 7);
    CHECK(v.rest.n == 2);
    CHECK(v.rest.v[0] == 1);
    CHECK(v.rest.v[1] == 0);

    size_t need = ex_encode_tuple(&v, out, sizeof out);
    out[need] = 0;
    CHECK(strcmp(out, "[\"head\",7,true,false]") == 0);

    // The fixed positions are not optional.
    REJECTS(decode_short_tuple());
    CHECK(last_err == EX_ERR_MISSING);
}

static void test_pattern_properties(void)
{
    // patternProperties types members the schema does not name one by one.
    LOAD("{\"id\":\"a\",\"x-trace\":\"t\"}");

    struct ExPatterns v = {0};
    ex_decode_patterns(buf, len, &perm, &scratch, &v);
    CHECK(strcmp(v.id, "a") == 0);
    CHECK(v.extra.n == 1);
    CHECK(strcmp(v.extra.v[0].k, "x-trace") == 0);
    CHECK(strcmp(v.extra.v[0].v, "t") == 0);
}

static void test_conditional_members_are_optional(void)
{
    // then/else cannot make a struct conditional, so their members join as
    // optional and the condition stays a validation matter.
    LOAD("{\"kind\":\"x\",\"xdata\":\"here\"}");

    struct ExCond v = {0};
    ex_decode_cond(buf, len, &perm, &scratch, &v);
    CHECK(strcmp(v.kind, "x") == 0);
    CHECK(v.xdata);
    CHECK(!v.has.ydata);
    CHECK(strcmp(v.xdata, "here") == 0);
}

static void test_null_is_a_branch(void)
{
    {
        LOAD("\"here\"");
        struct ExMaybe v = {0};
        ex_decode_maybe(buf, len, &perm, &scratch, &v);
        CHECK(v.kind == EX_MAYBE_STRING);
        CHECK(strcmp(v.string, "here") == 0);
        size_t need = ex_encode_maybe(&v, out, sizeof out);
        out[need] = 0;
        CHECK(strcmp(out, "\"here\"") == 0);
    }
    {
        LOAD("null");
        struct ExMaybe v = {0};
        ex_decode_maybe(buf, len, &perm, &scratch, &v);
        CHECK(v.kind == EX_MAYBE_NULL);
        size_t need = ex_encode_maybe(&v, out, sizeof out);
        out[need] = 0;
        CHECK(strcmp(out, "null") == 0);
    }
    {
        // And inside an array, where a member's bit would not reach.
        LOAD("[1,null,3]");
        struct ExMaybeItems v = {0};
        ex_decode_maybe_items(buf, len, &perm, &scratch, &v);
        CHECK(v.n == 3);
        CHECK(v.v[1].kind == EX_MAYBE_ITEMS_ITEM_NULL);
        size_t need = ex_encode_maybe_items(&v, out, sizeof out);
        out[need] = 0;
        CHECK(strcmp(out, "[1,null,3]") == 0);
    }
}

static void test_null_everywhere(void)
{
    // Only a member can carry nullability as a bit; an array item or a map
    // value needs a tag, and both spellings have to work in all three.
    LOAD("{\"member\":null,\"items\":[\"a\",null],\"vals\":{\"k\":null}}");

    struct ExNullPositions v = {0};
    ex_decode_null_positions(buf, len, &perm, &scratch, &v);
    CHECK(!v.member);
    CHECK(v.is_null.member);
    // The element union's own name depends on which identical shape was seen
    // first, so check the behaviour: the two items took different branches.
    CHECK(v.items.n == 2);
    CHECK(v.items.v[0].kind != v.items.v[1].kind);
    CHECK(v.vals.n == 1);
}

static void test_narrow_integer_does_not_wrap(void)
{
    // format: int32 is a promise about range; without a check the cast wraps.
    REJECTS(decode_wide_int());
    CHECK(last_err == EX_ERR_RANGE);
}

static void test_hostile_schema_text(void)
{
    // Names and values that are also C. The header compiling at all is most of
    // this test; what is left is that the bytes still mean what they said.
    LOAD("{\"a\\\"b\":\"one\",\"back\\\\slash\":\"two\","
         "\"a*/ int injected; /*b\":\"three\",\"quoted\":\"nl \\na\","
         "\"tied\":\"q'x\"}");
    struct ExHostile v = {0};
    ex_decode_hostile(buf, len, &perm, &scratch, &v);
    CHECK(strcmp(v.a_b, "one") == 0);
    CHECK(v.back_slash);
    CHECK(strcmp(v.back_slash, "two") == 0);
    CHECK(strlen(v.a___int_injected____b) == 5);
    CHECK(v.quoted == EX_HOSTILE_QUOTED_NL_A);
    // The byte that separates these three is the one a char literal cannot
    // hold raw, so the dispatch on it is where an unescaped one would show.
    CHECK(v.tied == EX_HOSTILE_TIED_Q_X);

    // The way back out. A key is written, not compared, so a quote in one has
    // to leave as \" -- unescaped it closes the key and the line stops being
    // JSON. Spelled out rather than compared against the input: the decode
    // unescaped that in place.
    {
        size_t n = ex_encode_hostile(&v, out, sizeof out);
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
        struct ExHostile w = {0};
        ex_decode_hostile(buf, len, &perm, &scratch, &w);
        CHECK(w.tied == EX_HOSTILE_TIED_Q_X_2);
    }
}

// \u0000 is the only way a JSON string can hold U+0000, and a NUL in the middle
// of the bytes would end the string early for every reader of them, so neither
// side decodes it: the runtime hands back those six characters, and the enum the
// generator wrote compares against the same six. Decoded rather than built,
// because the two agreeing is the whole of the test -- the generator used to
// read \u0000 as a NUL byte here, so the comparison was 6 bytes against 11 and
// this value had no way in at all.
static void test_hostile_enum_nul_round_trips(void)
{
    LOAD("{\"a\\\"b\":\"x\",\"a*/ int injected; /*b\":\"y\","
         "\"quoted\":\"nul \\u0000a\"}");
    struct ExHostile v = {0};
    ex_decode_hostile(buf, len, &perm, &scratch, &v);
    CHECK(v.has.quoted);
    CHECK(v.quoted == EX_HOSTILE_QUOTED_NUL_U0000A);

    size_t n = ex_encode_hostile(&v, out, sizeof out);
    CHECK(n < sizeof out);
    out[n] = 0;
    CHECK(strlen(out) == n); // a raw NUL would have cut the line short
    CHECK(strcmp(out, "{\"a\\\"b\":\"x\",\"a*/ int injected; /*b\":\"y\","
                      "\"quoted\":\"nul \\u0000a\"}") == 0);
}

// Zero is nothing in every generated enum, as it always was in every union tag.
// It used to be whichever value the schema declared first, so `= {0}` left a
// plausible wrong value in one member and a trap in the next, with nothing at
// the declaration to say which. The encoder tells the two apart by refusing
// zero, so nothing plausible goes out in place of a value never chosen.
static void test_enum_zero_is_unset(void)
{
    // Reserved and unnamed: the first value is 1, so nothing in the enum's
    // named domain stands for "unset" and a caller's switch over it is
    // exhaustive over exactly the schema's values.
    CHECK(EX_HOSTILE_QUOTED_DQ_ == 1);
    CHECK(EX_HOSTILE_TIED_Q_X == 1);

    struct ExHostile v = {
        .a_b                   = "x",
        .a___int_injected____b = "y",
        .has.quoted            = true, // present, and never chosen
    };

    checks++;
    trapped = 1;
    if (setjmp(trap) == 0) {
        size_t n = ex_encode_hostile(&v, out, sizeof out);
        failures++;
        fprintf(stderr, "\n  encoded an unset enum as %.*s", (int)n, out);
    } else {
        CHECK(last_err == EX_ERR_MISSING);
        CHECK(strcmp(last_what, "Hostile_Quoted") == 0);
    }
    trapped = 0;
}

int main(void)
{
    test_null_everywhere();
    test_hostile_schema_text();
    test_hostile_enum_nul_round_trips();
    test_enum_zero_is_unset();
    test_narrow_integer_does_not_wrap();
    test_null_is_a_branch();
    test_tuple();
    test_pattern_properties();
    test_conditional_members_are_optional();
    test_typed_extras();
    test_bounds_and_widths();
    test_absent_null_and_value();

    return check_report();
}
