// Test typed extras, bounds, integer widths and nullable optional members.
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

void schemac_ex_fail_hook(const char *at, enum ExErr err)
{
    (void)at;
    last_err = err;
    if (trapped) longjmp(trap, 1);
    fprintf(stderr, "\n  unexpected failure, err=%d", (int)err);
    abort();
}

// Encoding errors identify the value by name.
void schemac_ex_enc_fail_hook(const char *what, enum ExErr err)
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
    struct Arena perm = arena(perm_mem, sizeof perm_mem);                      \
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
    struct Arena p2 = arena(perm_mem, sizeof perm_mem);
    struct Arena s2 = arena(scratch_mem, sizeof scratch_mem);
    const char *text = "{\"narrow\":4294967297}";
    size_t n = strlen(text);
    memcpy(buf, text, n + 1);
    struct ExNullPositions v = {0};
    ex_decode_null_positions(buf, n, &p2, &s2, &v);
}

static void decode_short_tuple(void)
{
    struct Arena p2 = arena(perm_mem, sizeof perm_mem);
    struct Arena s2 = arena(scratch_mem, sizeof scratch_mem);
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

static size_t encode_into(size_t need)
{
    out[need] = 0;
    return need;
}

static void test_pattern_properties(void)
{
    // A key no pattern matches is skipped, the schema saying nothing of it.
    {
        LOAD("{\"id\":\"a\",\"x-trace\":\"t\",\"other\":1}");
        struct ExPatterns v = {0};
        ex_decode_patterns(buf, len, &perm, &scratch, &v);
        CHECK(strcmp(v.id, "a") == 0);
        CHECK(v.pattern.n == 1);
        CHECK(strcmp(v.pattern.v[0].k, "x-trace") == 0);
        CHECK(strcmp(v.pattern.v[0].v, "t") == 0);
    }

    // Each key to its route, in input order within a bag.
    {
        LOAD("{\"id\":\"a\",\"x-trace\":\"t\",\"n\":5,\"x-b\":\"u\",\"\\u0078-c\":\"w\"}");
        struct ExRoutes v = {0};
        ex_decode_routes(buf, len, &perm, &scratch, &v);
        CHECK(strcmp(v.id, "a") == 0);
        CHECK(v.pattern.n == 3);
        CHECK(strcmp(v.pattern.v[1].k, "x-b") == 0);
        CHECK(strcmp(v.pattern.v[2].k, "x-c") == 0); // matched decoded
        CHECK(v.extra.n == 1);
        CHECK(strcmp(v.extra.v[0].k, "n") == 0 && v.extra.v[0].v == 5);

        encode_into(ex_encode_routes(&v, out, sizeof out));
        CHECK(strcmp(out, "{\"id\":\"a\",\"x-trace\":\"t\",\"x-b\":\"u\","
                          "\"x-c\":\"w\",\"n\":5}") == 0);
    }
    {
        LOAD("{\"x-a\":1}"); // a string is read by its quote
        struct ExRoutes v = {0};
        REJECTS(ex_decode_routes(buf, len, &perm, &scratch, &v));
        CHECK(last_err == EX_ERR_SYNTAX);
    }
    {
        LOAD("{\"xa\":\"s\"}"); // not ^x-, so an integer
        struct ExRoutes v = {0};
        REJECTS(ex_decode_routes(buf, len, &perm, &scratch, &v));
        CHECK(last_err == EX_ERR_TYPE);
    }

    // A key both patterns match lands in the first one's bag, and must
    // satisfy the second too.
    {
        LOAD("{\"ab\":1,\"cb\":5,\"a\":-2}");
        struct ExOverlap v = {0};
        ex_decode_overlap(buf, len, &perm, &scratch, &v);
        CHECK(v.pattern.n == 2 && v.pattern.v[0].v == 1 && v.pattern.v[1].v == -2);
        CHECK(v.pattern_2.n == 1 && strcmp(v.pattern_2.v[0].k, "cb") == 0);
        encode_into(ex_encode_overlap(&v, out, sizeof out));
        CHECK(strcmp(out, "{\"ab\":1,\"a\":-2,\"cb\":5}") == 0);
    }
    {
        LOAD("{\"ab\":-1}"); // b$ wants it at least 0
        struct ExOverlap v = {0};
        REJECTS(ex_decode_overlap(buf, len, &perm, &scratch, &v));
        CHECK(last_err == EX_ERR_SCHEMA);
    }
    {
        LOAD("{\"a\":\"s\"}");
        struct ExOverlap v = {0};
        REJECTS(ex_decode_overlap(buf, len, &perm, &scratch, &v));
        CHECK(last_err == EX_ERR_TYPE);
    }
    {
        LOAD("{\"zz\":1}"); // additionalProperties: false
        struct ExOverlap v = {0};
        REJECTS(ex_decode_overlap(buf, len, &perm, &scratch, &v));
        CHECK(last_err == EX_ERR_UNKNOWN);
    }

    // The declared name and the first pattern store a member; every other
    // schema that applies to it is held against it as written.
    {
        LOAD("{\"x-id\":\"abc\",\"x-n\":\"ab\"}");
        struct ExClaimed v = {0};
        ex_decode_claimed(buf, len, &perm, &scratch, &v);
        CHECK(strcmp(v.x_id, "abc") == 0);
        CHECK(v.pattern.n == 1 && strcmp(v.pattern.v[0].v, "ab") == 0);
        CHECK(v.pattern_2.n == 0);
    }
    {
        LOAD("{\"x-id\":\"abcd\"}"); // ^x- allows three
        struct ExClaimed v = {0};
        REJECTS(ex_decode_claimed(buf, len, &perm, &scratch, &v));
        CHECK(last_err == EX_ERR_SCHEMA);
    }
    {
        LOAD("{\"x-n\":\"a\"}"); // stored under ^x-, and n$ wants two
        struct ExClaimed v = {0};
        REJECTS(ex_decode_claimed(buf, len, &perm, &scratch, &v));
        CHECK(last_err == EX_ERR_SCHEMA);
    }
    {
        LOAD("{\"x-n\":\"abcd\"}"); // the bag's own type says three
        struct ExClaimed v = {0};
        REJECTS(ex_decode_claimed(buf, len, &perm, &scratch, &v));
        CHECK(last_err == EX_ERR_RANGE);
    }

    // Kept raw, the members the bags hold are written once, as the bags have
    // them, escaped keys included.
    {
        LOAD("{\"a\":\"1\",\"xy\":\"2\",\"\\u0078z\":\"3\",\"q\":[1]}");
        struct ExEchoed v = {0};
        ex_decode_echoed(buf, len, &perm, &scratch, &v);
        CHECK(v.pattern.n == 2);
        v.pattern.v[0].v = "9";
        encode_into(ex_encode_echoed(&v, out, sizeof out));
        CHECK(strcmp(out, "{\"a\":\"1\",\"xy\":\"9\",\"xz\":\"3\",\"q\":[1]}") == 0);
    }

    // A lone pattern is a map: closed, its keys must match; open, the rest are
    // skipped.
    {
        LOAD("{\"ab\":1,\"cd\":2}");
        struct ExWords v = {0};
        ex_decode_words(buf, len, &perm, &scratch, &v);
        CHECK(v.n == 2 && strcmp(v.v[1].k, "cd") == 0 && v.v[1].v == 2);
    }
    {
        LOAD("{\"ab\":1,\"AB\":2}");
        struct ExWords v = {0};
        REJECTS(ex_decode_words(buf, len, &perm, &scratch, &v));
        CHECK(last_err == EX_ERR_UNKNOWN);
    }
    {
        LOAD("{\"ab\":1,\"CD\":\"x\",\"ef\":3}");
        struct ExSifted v = {0};
        ex_decode_sifted(buf, len, &perm, &scratch, &v);
        CHECK(v.n == 2 && strcmp(v.v[1].k, "ef") == 0);
        encode_into(ex_encode_sifted(&v, out, sizeof out));
        CHECK(strcmp(out, "{\"ab\":1,\"ef\":3}") == 0);
    }
}

static void decode_cond(const char *text)
{
    LOAD(text);
    struct ExCond v = {0};
    ex_decode_cond(buf, len, &perm, &scratch, &v);
}

// propertyNames holds each key, as the string the document wrote, against
// its schema: escapes count for nothing, the decoded text for everything.
static void test_property_names(void)
{
    {
        LOAD("{\"id\":\"a\",\"abcde\":1,\"\\u0061bcde\":2,\"tally\":{\"ab\":3}}");
        struct ExTerse v = {0};
        ex_decode_terse(buf, len, &perm, &scratch, &v);
        CHECK(strcmp(v.id, "a") == 0);
        CHECK(v.tally.n == 1 && v.tally.v[0].v == 3);
    }
    {
        LOAD("{\"abcdef\":1}");
        struct ExTerse v = {0};
        REJECTS(ex_decode_terse(buf, len, &perm, &scratch, &v));
        CHECK(last_err == EX_ERR_SCHEMA);
    }
    {
        LOAD("{\"tally\":{\"abcd\":1}}"); // the pattern takes it; the names do not
        struct ExTerse v = {0};
        REJECTS(ex_decode_terse(buf, len, &perm, &scratch, &v));
        CHECK(last_err == EX_ERR_SCHEMA);
    }
}

// `pattern` beside `format: byte` reads the base64 text.
static void test_byte_pattern(void)
{
    {
        LOAD("{\"b\":\"ZGk=\"}");
        struct ExCoded v = {0};
        ex_decode_coded(buf, len, &perm, &scratch, &v);
        CHECK(v.b.n == 2 && memcmp(v.b.p, "di", 2) == 0);
    }
    {
        LOAD("{\"b\":\"aGk=\"}");
        struct ExCoded v = {0};
        REJECTS(ex_decode_coded(buf, len, &perm, &scratch, &v));
        CHECK(last_err == EX_ERR_PATTERN);
    }
    {
        LOAD("{\"b\":\"aGkhaGkhaGk=\"}");
        struct ExCoded v = {0};
        REJECTS(ex_decode_coded(buf, len, &perm, &scratch, &v));
        CHECK(last_err == EX_ERR_RANGE);
    }
    {
        LOAD("{\"b\":\"Z?k=\"}");
        struct ExCoded v = {0};
        REJECTS(ex_decode_coded(buf, len, &perm, &scratch, &v));
        CHECK(last_err == EX_ERR_TYPE);
    }
}

static void test_conditional_members_are_optional(void)
{
    // then/else cannot make a struct conditional, so their members join as
    // optional, and the condition is held against the value by a validator.
    LOAD("{\"kind\":\"x\",\"xdata\":\"here\"}");

    struct ExCond v = {0};
    ex_decode_cond(buf, len, &perm, &scratch, &v);
    CHECK(strcmp(v.kind, "x") == 0);
    CHECK(v.xdata);
    CHECK(!v.has.ydata);
    CHECK(strcmp(v.xdata, "here") == 0);

    decode_cond("{\"kind\":\"y\",\"ydata\":1}");
    REJECTS(decode_cond("{\"kind\":\"x\"}"));
    CHECK(last_err == EX_ERR_SCHEMA);
    // The `if` names no required member, so with `kind` absent it holds, and
    // `then` asks for xdata: the spec's own trap, kept.
    REJECTS(decode_cond("{}"));
    CHECK(last_err == EX_ERR_SCHEMA);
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
    // Nullable members use presence bits; array items and map values need tags.
    // Test both nullable spellings in each context.
    LOAD("{\"member\":null,\"items\":[\"a\",null],\"vals\":{\"k\":null}}");

    struct ExNullPositions v = {0};
    ex_decode_null_positions(buf, len, &perm, &scratch, &v);
    CHECK(!v.member);
    CHECK(v.is_null.member);
    // Deduplication can change the type name; check the selected branches.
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
    // Check C identifier escaping and preservation of JSON values.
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
    // Discriminator bytes requiring C escapes must remain valid character literals.
    CHECK(v.tied == EX_HOSTILE_TIED_Q_X);

    // Check escaped output keys against a literal; decoding modified the input.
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

// Keep \u0000 escaped in both generated enums and runtime strings to avoid
// embedded NUL bytes. Check that decoded values match the generated enum.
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

// Zero is reserved for unset enum values; encoding must reject it.
static void test_enum_zero_is_unset(void)
{
    // Named enum values start at 1; zero remains unnamed.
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

// A member that admits one value is checked on the way in and written on the
// way out, with nothing in the struct but an optional one's presence bit.
static void test_pinned_members(void)
{
    static_assert(sizeof(struct ExPinned) ==
                  sizeof(struct { const char *p; bool a : 1, b : 1; }));
    const char *full = "{\"kind\":\"pin\",\"code\":-7,\"ratio\":0.5,"
                       "\"one\":\"only\",\"none\":null,\"nested\":{\"v\":1},"
                       "\"maybe\":\"here\",\"name\":\"n\"}";
    {
        LOAD(full);
        struct ExPinned v = {0};
        ex_decode_pinned(buf, len, &perm, &scratch, &v);
        CHECK(v.has.maybe);
        CHECK(strcmp(v.name, "n") == 0);
    }
    {
        struct ExPinned v = {.name = "n", .has.maybe = true};
        size_t n = ex_encode_pinned(&v, out, sizeof out);
        out[n] = 0;
        CHECK(strcmp(out, full) == 0);
        v.has.maybe = false;
        n = ex_encode_pinned(&v, out, sizeof out);
        out[n] = 0;
        CHECK(strcmp(out, "{\"kind\":\"pin\",\"code\":-7,\"ratio\":0.5,"
                          "\"one\":\"only\",\"none\":null,\"nested\":{\"v\":1},"
                          "\"name\":\"n\"}") == 0);
    }

    static const struct { const char *text; enum ExErr err; } bad[] = {
        {"{\"kind\":\"pun\",\"code\":-7,\"ratio\":0.5,\"one\":\"only\","
         "\"none\":null,\"nested\":{\"v\":1},\"name\":\"n\"}", EX_ERR_ENUM},
        {"{\"kind\":\"pin\",\"code\":-8,\"ratio\":0.5,\"one\":\"only\","
         "\"none\":null,\"nested\":{\"v\":1},\"name\":\"n\"}", EX_ERR_RANGE},
        {"{\"kind\":\"pin\",\"code\":-7,\"ratio\":0.5,\"one\":\"only\","
         "\"none\":null,\"nested\":{\"v\":2},\"name\":\"n\"}", EX_ERR_RANGE},
        {"{\"kind\":\"pin\",\"code\":-7,\"ratio\":0.5,\"one\":\"only\","
         "\"none\":null,\"nested\":{\"v\":1},\"maybe\":\"x\",\"name\":\"n\"}",
         EX_ERR_ENUM},
        {"{\"code\":-7,\"ratio\":0.5,\"one\":\"only\",\"none\":null,"
         "\"nested\":{\"v\":1},\"name\":\"n\"}", EX_ERR_MISSING},
    };
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        LOAD(bad[i].text);
        struct ExPinned v;
        REJECTS(ex_decode_pinned(buf, len, &perm, &scratch, &v));
        CHECK(last_err == bad[i].err);
    }
}

static void test_tag_only_branch(void)
{
    {
        LOAD("{\"kind\":\"goblin\"}");
        struct ExBeast v = {0};
        ex_decode_beast(buf, len, &perm, &scratch, &v);
        CHECK(v.kind == EX_BEAST_GOBLIN);
        size_t n = ex_encode_beast(&v, out, sizeof out);
        out[n] = 0;
        CHECK(strcmp(out, "{\"kind\":\"goblin\"}") == 0);
    }
    {
        LOAD("{\"kind\":\"slime\",\"size\":3}");
        struct ExBeast v = {0};
        ex_decode_beast(buf, len, &perm, &scratch, &v);
        CHECK(v.kind == EX_BEAST_SLIME && v.slime.size == 3);
    }
}

// Keywords that constrain a scalar without changing how it is represented.
static void test_scalar_bounds(void)
{
    {
        LOAD("{\"half\":0.5,\"even\":4,\"name\":\"ab\"}");
        struct ExLimits v = {0};
        ex_decode_limits(buf, len, &perm, &scratch, &v);
        CHECK(v.half == 0.5);
        CHECK(v.even == 4);
        CHECK(strcmp(v.name, "ab") == 0);
    }
    { // Exclusive bounds rule out the endpoints that minimum and maximum admit.
        LOAD("{\"half\":0,\"even\":4,\"name\":\"ab\"}");
        struct ExLimits v = {0};
        REJECTS(ex_decode_limits(buf, len, &perm, &scratch, &v));
    }
    {
        LOAD("{\"half\":10,\"even\":4,\"name\":\"ab\"}");
        struct ExLimits v = {0};
        REJECTS(ex_decode_limits(buf, len, &perm, &scratch, &v));
    }
    {
        LOAD("{\"half\":0.3,\"even\":4,\"name\":\"ab\"}");
        struct ExLimits v = {0};
        REJECTS(ex_decode_limits(buf, len, &perm, &scratch, &v));
    }
    { // multipleOf on an integer divides exactly.
        LOAD("{\"half\":0.5,\"even\":3,\"name\":\"ab\"}");
        struct ExLimits v = {0};
        REJECTS(ex_decode_limits(buf, len, &perm, &scratch, &v));
    }
    {
        LOAD("{\"half\":0.5,\"even\":4,\"name\":\"a\"}");
        struct ExLimits v = {0};
        REJECTS(ex_decode_limits(buf, len, &perm, &scratch, &v));
    }
    {
        LOAD("{\"half\":0.5,\"even\":4,\"name\":\"abcdef\"}");
        struct ExLimits v = {0};
        REJECTS(ex_decode_limits(buf, len, &perm, &scratch, &v));
    }
    { // Length counts code points: two of these are four bytes.
        LOAD("{\"half\":0.5,\"even\":4,\"name\":\"\\u00e9\\u00e9\"}");
        struct ExLimits v = {0};
        ex_decode_limits(buf, len, &perm, &scratch, &v);
        CHECK(strlen(v.name) == 4);
    }
    { // And one of them is short, however many bytes it occupies.
        LOAD("{\"half\":0.5,\"even\":4,\"name\":\"\\u00e9\"}");
        struct ExLimits v = {0};
        REJECTS(ex_decode_limits(buf, len, &perm, &scratch, &v));
    }
    { // Five code points pass where their ten bytes would not.
        LOAD("{\"half\":0.5,\"even\":4,"
             "\"name\":\"\\u00e9\\u00e9\\u00e9\\u00e9\\u00e9\"}");
        struct ExLimits v = {0};
        ex_decode_limits(buf, len, &perm, &scratch, &v);
        CHECK(strlen(v.name) == 10);
    }
    { // Base64 is bounded by its text, not by the bytes it stands for.
        LOAD("{\"half\":0.5,\"even\":4,\"name\":\"ab\",\"blob\":\"aGk=\"}");
        struct ExLimits v = {0};
        ex_decode_limits(buf, len, &perm, &scratch, &v);
        CHECK(v.blob.n == 2 && memcmp(v.blob.p, "hi", 2) == 0);
    }
    {
        LOAD("{\"half\":0.5,\"even\":4,\"name\":\"ab\",\"blob\":\"aA\"}");
        struct ExLimits v = {0};
        REJECTS(ex_decode_limits(buf, len, &perm, &scratch, &v));
    }
    {
        LOAD("{\"half\":0.5,\"even\":4,\"name\":\"ab\",\"blob\":\"aGVsbG8gd29y\"}");
        struct ExLimits v = {0};
        REJECTS(ex_decode_limits(buf, len, &perm, &scratch, &v));
    }
    { // A pattern reads the decoded text: \u0078 is the x it stands for.
        LOAD("{\"half\":0.5,\"even\":4,\"name\":\"ab\",\"tag\":\"\\u0078-a\"}");
        struct ExLimits v = {0};
        ex_decode_limits(buf, len, &perm, &scratch, &v);
        CHECK(strcmp(v.tag, "x-a") == 0);
    }
    {
        LOAD("{\"half\":0.5,\"even\":4,\"name\":\"ab\",\"tag\":\"y-a\"}");
        struct ExLimits v = {0};
        REJECTS(ex_decode_limits(buf, len, &perm, &scratch, &v));
        CHECK(last_err == EX_ERR_PATTERN);
    }
}

// Member counts and dependentRequired, which both read the object as a whole.
static void test_object_counts_and_dependencies(void)
{
    {
        LOAD("{\"a\":\"x\",\"b\":\"y\"}");
        struct ExCounted v = {0};
        ex_decode_counted(buf, len, &perm, &scratch, &v);
        CHECK(strcmp(v.a, "x") == 0);
    }
    { // Undeclared members count towards the total.
        LOAD("{\"a\":\"x\"}");
        struct ExCounted v = {0};
        REJECTS(ex_decode_counted(buf, len, &perm, &scratch, &v));
    }
    {
        LOAD("{\"a\":\"x\",\"b\":1,\"c\":2,\"d\":3}");
        struct ExCounted v = {0};
        REJECTS(ex_decode_counted(buf, len, &perm, &scratch, &v));
    }
    {
        LOAD("{\"a\":\"x\",\"b\":\"y\"}");
        struct ExDepReq v = {0};
        ex_decode_dep_req(buf, len, &perm, &scratch, &v);
        CHECK(strcmp(v.b, "y") == 0);
    }
    { // a without b is what the dependency forbids.
        LOAD("{\"a\":\"x\"}");
        struct ExDepReq v = {0};
        REJECTS(ex_decode_dep_req(buf, len, &perm, &scratch, &v));
    }
    { // b alone never triggers it.
        LOAD("{\"b\":\"y\"}");
        struct ExDepReq v = {0};
        ex_decode_dep_req(buf, len, &perm, &scratch, &v);
        CHECK(!v.a);
    }
}

// An enum of numbers stays a number: its members need not be identifiers, so
// membership is a decode-time comparison rather than a C enum.
static void test_numeric_and_boolean_enums(void)
{
    {
        LOAD("{\"grade\":2,\"ratio\":1.5,\"flag\":true}");
        struct ExPicked v = {0};
        ex_decode_picked(buf, len, &perm, &scratch, &v);
        CHECK(v.grade == 2);
        CHECK(v.ratio == 1.5); // the flag const admits one value, and stores none
    }
    {
        LOAD("{\"grade\":4,\"ratio\":1.5,\"flag\":true}");
        struct ExPicked v = {0};
        REJECTS(ex_decode_picked(buf, len, &perm, &scratch, &v));
    }
    { // Zero is outside the enum, and is also the unset value a C enum reserves.
        LOAD("{\"grade\":0,\"ratio\":1.5,\"flag\":true}");
        struct ExPicked v = {0};
        REJECTS(ex_decode_picked(buf, len, &perm, &scratch, &v));
    }
    {
        LOAD("{\"grade\":2,\"ratio\":2.5,\"flag\":true}");
        struct ExPicked v = {0};
        REJECTS(ex_decode_picked(buf, len, &perm, &scratch, &v));
    }
    { // const pins a boolean to one of its two values.
        LOAD("{\"grade\":2,\"ratio\":1.5,\"flag\":false}");
        struct ExPicked v = {0};
        REJECTS(ex_decode_picked(buf, len, &perm, &scratch, &v));
    }
}

static void decode_unique(const char *text)
{
    LOAD(text);
    struct ExUnique v = {0};
    ex_decode_unique(buf, len, &perm, &scratch, &v);
}

// uniqueItems is checked over the raw elements, so it holds whatever they
// lower to and sees past the spelling the document happens to use.
static void test_unique_items(void)
{
    {
        LOAD("{\"names\":[\"a\",\"\\u0062\"],\"scores\":[1,1.5,2e0],"
             "\"rows\":[{\"a\":1,\"b\":2},{\"b\":2,\"a\":1,\"c\":3}],"
             "\"mixed\":[1,\"1\",true,null,[1,2],[2,1],{\"a\":1}],"
             "\"dups\":[\"x\",\"x\"]}");
        struct ExUnique v = {0};
        ex_decode_unique(buf, len, &perm, &scratch, &v);
        CHECK(v.names.n == 2);
        CHECK(strcmp(v.names.v[1], "b") == 0); // and the bytes still unescaped
        CHECK(v.scores.n == 3);
        CHECK(v.rows.n == 2);
        CHECK(v.mixed.n == 7);
        CHECK(v.dups.n == 2); // without the keyword, repeats are kept
    }
    {
        LOAD("{\"pair\":[1,2]}");
        struct ExUnique v = {0};
        ex_decode_unique(buf, len, &perm, &scratch, &v);
        CHECK(v.pair._0 == 1);
    }

    // Strings by their text, not their escapes.
    REJECTS(decode_unique("{\"names\":[\"a\",\"\\u0061\"]}"));
    CHECK(last_err == EX_ERR_DUPLICATE);

    // Numbers by value, not by spelling.
    REJECTS(decode_unique("{\"scores\":[1,1.000]}"));
    CHECK(last_err == EX_ERR_DUPLICATE);
    REJECTS(decode_unique("{\"scores\":[0.05,5e-2]}"));
    CHECK(last_err == EX_ERR_DUPLICATE);

    // Objects by their members, whatever order they are written in.
    REJECTS(decode_unique("{\"rows\":[{\"a\":1,\"b\":2},{\"b\":2,\"a\":1}]}"));
    CHECK(last_err == EX_ERR_DUPLICATE);

    // Raw elements, where whitespace and nesting are all the check has to go on.
    REJECTS(decode_unique("{\"mixed\":[{\"a\":[1]}, { \"a\" : [ 1.0 ] }]}"));
    CHECK(last_err == EX_ERR_DUPLICATE);
    REJECTS(decode_unique("{\"mixed\":[null,null]}"));
    CHECK(last_err == EX_ERR_DUPLICATE);

    // prefixItems names the positions; it does not excuse them from the check.
    REJECTS(decode_unique("{\"pair\":[1,1]}"));
    CHECK(last_err == EX_ERR_DUPLICATE);
}

// A compound const and a mixed enum have no common C type, so they compare by
// JSON equality: spelling, key order and spacing are free. The const admits one
// value, so it stores none, and the encoder writes the literal.
static void test_compound_const_and_mixed_enum(void)
{
    {
        LOAD("{\"shape\":{ \"b\" : [2,3], \"a\":1},\"any\":\"a\"}");
        struct ExFixed v = {0};
        ex_decode_fixed(buf, len, &perm, &scratch, &v);
        size_t n = ex_encode_fixed(&v, out, sizeof out);
        out[n] = 0;
        CHECK(strcmp(out, "{\"shape\":{\"a\":1,\"b\":[2,3]},\"any\":\"a\"}") == 0);
    }
    { // Members in another order, and 1.0 for 1.
        LOAD("{\"shape\":{\"b\":[2,3],\"a\":1.0},\"any\":1}");
        struct ExFixed v = {0};
        ex_decode_fixed(buf, len, &perm, &scratch, &v);
    }
    { // Spacing the document chose, which the literal did not.
        LOAD("{\"shape\":{ \"a\" : 1 , \"b\" : [ 2 , 3 ] },\"any\":true}");
        struct ExFixed v = {0};
        ex_decode_fixed(buf, len, &perm, &scratch, &v);
    }
    {
        LOAD("{\"shape\":{\"a\":1,\"b\":[2,3]},\"any\":null}");
        struct ExFixed v = {0};
        ex_decode_fixed(buf, len, &perm, &scratch, &v);
    }
    { // Array order is part of the value, where member order is not.
        LOAD("{\"shape\":{\"a\":1,\"b\":[3,2]},\"any\":\"a\"}");
        struct ExFixed v = {0};
        REJECTS(ex_decode_fixed(buf, len, &perm, &scratch, &v));
    }
    {
        LOAD("{\"shape\":{\"a\":2,\"b\":[2,3]},\"any\":\"a\"}");
        struct ExFixed v = {0};
        REJECTS(ex_decode_fixed(buf, len, &perm, &scratch, &v));
    }
    {
        LOAD("{\"shape\":{\"a\":1,\"b\":[2,3]},\"any\":\"b\"}");
        struct ExFixed v = {0};
        REJECTS(ex_decode_fixed(buf, len, &perm, &scratch, &v));
    }
}

static void decode_negations(const char *text)
{
    LOAD(text);
    struct ExNegations v = {0};
    ex_decode_negations(buf, len, &perm, &scratch, &v);
}

// `not` holds a span validator against the value before it is decoded, so it
// sees the document's own bytes and reports a match it must not have.
static void test_negation(void)
{
    {
        LOAD("{\"notx\":\"y\",\"neither\":3,\"nota\":\"bc\",\"deep\":[1]}");
        struct ExNegations v = {0};
        ex_decode_negations(buf, len, &perm, &scratch, &v);
        CHECK(strcmp(v.notx, "y") == 0);
        CHECK(v.neither == 3);
        CHECK(strcmp(v.nota, "bc") == 0);
        CHECK(v.deep.n == 1);
    }
    decode_negations("{}"); // absent members ask nothing

    REJECTS(decode_negations("{\"notx\":\"x\"}"));
    CHECK(last_err == EX_ERR_SCHEMA);
    REJECTS(decode_negations("{\"notx\":\"\\u0078\"}")); // x, however spelt
    CHECK(last_err == EX_ERR_SCHEMA);
    REJECTS(decode_negations("{\"neither\":2}"));
    CHECK(last_err == EX_ERR_SCHEMA);

    // false: no value at all, not even null.
    REJECTS(decode_negations("{\"never\":1}"));
    CHECK(last_err == EX_ERR_SCHEMA);
    REJECTS(decode_negations("{\"never\":null}"));
    CHECK(last_err == EX_ERR_SCHEMA);

    // A pattern reads the unescaped text, which the validator copies to scratch.
    REJECTS(decode_negations("{\"nota\":\"abc\"}"));
    CHECK(last_err == EX_ERR_SCHEMA);
    REJECTS(decode_negations("{\"nota\":\"\\u0061bc\"}"));
    CHECK(last_err == EX_ERR_SCHEMA);
    decode_negations("{\"nota\":\"b\\u0061\"}");

    // An array of strings is ruled out, the empty one included.
    REJECTS(decode_negations("{\"deep\":[\"a\"]}"));
    CHECK(last_err == EX_ERR_SCHEMA);
    REJECTS(decode_negations("{\"deep\":[]}"));
    CHECK(last_err == EX_ERR_SCHEMA);
    decode_negations("{\"deep\":[\"a\",1]}");
}

static void decode_typeless(const char *text)
{
    LOAD(text);
    struct ExTypeless v = {0};
    ex_decode_typeless(buf, len, &perm, &scratch, &v);
}

// A keyword with no `type` beside it holds for values of its kind and lets every
// other kind through; the bytes are kept either way. Object rules with no
// properties to hold them are held against the bytes the same way.
static void test_typeless(void)
{
    {
        LOAD("{\"min\":5,\"pat\":\"ab\",\"len\":\"ab\",\"both\":0,\"cfg\":{},"
             "\"need\":{\"a\":1},\"count\":{\"a\":1,\"b\":2},\"list\":[1,2]}");
        struct ExTypeless v = {0};
        ex_decode_typeless(buf, len, &perm, &scratch, &v);
        CHECK(v.min.n == 1 && v.min.p[0] == '5');
        CHECK(v.list.n == 2 && v.list.v[1] == 2);
    }
    // Other kinds pass a kind's keywords.
    decode_typeless("{\"min\":\"s\",\"pat\":1,\"len\":12345,\"both\":[]}");

    REJECTS(decode_typeless("{\"min\":1}"));
    CHECK(last_err == EX_ERR_SCHEMA);
    REJECTS(decode_typeless("{\"pat\":\"bc\"}"));
    CHECK(last_err == EX_ERR_SCHEMA);
    REJECTS(decode_typeless("{\"len\":\"abc\"}"));
    CHECK(last_err == EX_ERR_SCHEMA);
    REJECTS(decode_typeless("{\"both\":-1}")); // each kind its own keywords
    CHECK(last_err == EX_ERR_SCHEMA);
    REJECTS(decode_typeless("{\"both\":\"ab\"}"));
    CHECK(last_err == EX_ERR_SCHEMA);

    // `type` alone still says something.
    REJECTS(decode_typeless("{\"cfg\":1}"));
    CHECK(last_err == EX_ERR_TYPE);
    REJECTS(decode_typeless("{\"cfg\":[]}"));
    CHECK(last_err == EX_ERR_TYPE);

    // Rules over bytes: the validator answers whether, not why.
    REJECTS(decode_typeless("{\"need\":{}}"));
    CHECK(last_err == EX_ERR_SCHEMA);
    REJECTS(decode_typeless("{\"count\":{\"a\":1}}"));
    CHECK(last_err == EX_ERR_SCHEMA);

    // items with no type is an array, refused as a typed one is.
    REJECTS(decode_typeless("{\"list\":7}"));
    CHECK(last_err == EX_ERR_SYNTAX);
}

static void decode_rules(const char *text)
{
    LOAD(text);
    struct ExRules v = {0};
    ex_decode_rules(buf, len, &perm, &scratch, &v);
}

// A required name no property declares is still required, seen as the keys go
// by; and a map that asks that of its keys is decoded as a struct, which can.
static void test_rules_over_undeclared_names(void)
{
    {
        LOAD("{\"dict\":{\"k\":1,\"j\":2},\"held\":{\"x\":1,\"y\":2}}");
        struct ExRules v = {0};
        ex_decode_rules(buf, len, &perm, &scratch, &v);
        CHECK(v.dict.extra.n == 2 && v.dict.extra.v[0].v == 1);
        CHECK(v.held.x == 1);
    }
    REJECTS(decode_rules("{\"dict\":{\"j\":2}}"));
    CHECK(last_err == EX_ERR_MISSING);
    REJECTS(decode_rules("{\"held\":{\"x\":1}}"));
    CHECK(last_err == EX_ERR_MISSING);
}

static void decode_conditions(const char *text)
{
    LOAD(text);
    struct ExConditions v = {0};
    ex_decode_conditions(buf, len, &perm, &scratch, &v);
}

// Whichever branch an `if` picks must hold; a present member brings its
// dependent schema; contains counts the elements that satisfy it.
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
        "{\"maybe\":[\"s\"]}", // a nullable type keeps its assertion
    };
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        REJECTS(decode_conditions(bad[i]));
        CHECK(last_err == EX_ERR_SCHEMA);
    }
}

static void decode_composed(const char *text)
{
    LOAD(text);
    struct ExComposed v = {0};
    ex_decode_composed(buf, len, &perm, &scratch, &v);
}

// Every member of an allOf holds, and so does every declaration of a property:
// the layout takes what merges, the rest is held against the value. A type
// array's scalar branches keep their keywords, and its null passes members
// that only describe an object.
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
        struct ExComposed v = {0};
        ex_decode_composed(buf, len, &perm, &scratch, &v);
        CHECK(strcmp(v.short2, "ab") == 0); // typed as the members agree
        CHECK(v.capped == 4);
    }
}

int main(void)
{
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

    return check_report();
}
