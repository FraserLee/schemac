// One schema's header, validated and trusted (-DSCHEMAC_VALIDATE=0).
#define GEN_IMPLEMENTATION
#define GEN_CHOOSE_SIDE(span, d)                                               \
    (gen_member(d, "right", 5).n == strlen("true") ? GEN_SIDE_RIGHT : GEN_SIDE_LEFT)
#include "gen.h"

#include <setjmp.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "check.h"

static jmp_buf     trap;
static int         trapped;
static enum GenErr last_err;
static const char *last_what;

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

static char         data_mem[1 << 20], scratch_mem[1 << 20];
static char         buf[8192], out[8192];
static struct Arena data, scratch;

// Leave the text unterminated: a decoder must keep to its length.
static size_t load(const char *text)
{
    data    = arena(data_mem, sizeof data_mem);
    scratch = arena(scratch_mem, sizeof scratch_mem);
    memcpy(buf, text, strlen(text));
    return strlen(text);
}

static bool wrote(size_t n, const char *text)
{
    return n == strlen(text) && strcmp(out, text) == 0;
}

#define DECODE(name, text, v)                                                  \
    gen_decode_##name(buf, load(text), &data, &scratch, (v))
#define ENCODES(name, v, text)                                                 \
    CHECK(wrote(gen_encode_##name(out, sizeof out, (v)), (text)))
#define REJECTS(stmt, err)                                                     \
    do {                                                                       \
        checks++;                                                              \
        trapped = 1;                                                           \
        if (setjmp(trap) == 0) { stmt; failures++;                             \
            fprintf(stderr, "\n  %s:%d: accepted: %s", __FILE__, __LINE__, #stmt); } \
        else CHECK(last_err == (err));                                         \
        trapped = 0;                                                           \
    } while (0)

// --- objects, bounds and nulls -----------------------------------------------

static void test_typed_extras(void)
{
    const char *text = "{\"name\":\"n\",\"vendor\":\"x\",\"other\":\"y\"}";
    struct GenLabelled v;
    DECODE(labelled, text, &v);
    CHECK(v.extra.n == 2);
    CHECK(strcmp(v.extra.v[0].k, "vendor") == 0);
    CHECK(strcmp(v.extra.v[0].v, "x") == 0);
    CHECK(strcmp(v.extra.v[1].k, "other") == 0);
    ENCODES(labelled, &v, text);

#if SCHEMAC_VALIDATE
    // An extra key matching a declared member would produce a duplicate.
    v.extra.v[0].k = "name";
    REJECTS(gen_encode_labelled(out, sizeof out, &v), GEN_ERR_DUPLICATE);
#endif
}

static void test_bounds_and_widths(void)
{
    struct GenBounded v;
    DECODE(bounded, "{\"score\":5,\"tags\":[\"a\",\"b\"],\"small\":7,"
                    "\"when\":1700000000}", &v);
    CHECK(v.score == 5);
    CHECK(v.tags.n == 2);
    CHECK(v.small == 7);
    CHECK(v.when == 1700000000);

#if SCHEMAC_VALIDATE
    REJECTS(DECODE(bounded, "{\"score\":11}", &v), GEN_ERR_RANGE);
    REJECTS(DECODE(bounded, "{\"score\":5,\"tags\":[\"a\",\"b\",\"c\",\"d\"]}", &v),
            GEN_ERR_RANGE);
    struct GenNullPositions narrow;
    REJECTS(DECODE(null_positions, "{\"narrow\":4294967297}", &narrow), GEN_ERR_RANGE);
#endif
}

static void test_absent_null_and_value(void)
{
    struct GenBounded v;
    DECODE(bounded, "{\"score\":1}", &v);
    CHECK(!v.maybe);
    CHECK(!v.is_null.maybe);

    DECODE(bounded, "{\"score\":1,\"maybe\":null}", &v);
    CHECK(!v.maybe);
    CHECK(v.is_null.maybe);
    ENCODES(bounded, &v, "{\"score\":1,\"maybe\":null}");

    DECODE(bounded, "{\"score\":1,\"maybe\":\"here\"}", &v);
    CHECK(v.maybe);
    CHECK(!v.is_null.maybe);
    CHECK(strcmp(v.maybe, "here") == 0);
}

static void test_null_is_a_branch(void)
{
    struct GenMaybe v;
    DECODE(maybe, "\"here\"", &v);
    CHECK(v.kind == GEN_MAYBE_STRING);
    CHECK(strcmp(v.string, "here") == 0);
    ENCODES(maybe, &v, "\"here\"");

    DECODE(maybe, "null", &v);
    CHECK(v.kind == GEN_MAYBE_NULL);
    ENCODES(maybe, &v, "null");

    struct GenMaybeItems items;
    DECODE(maybe_items, "[1,null,3]", &items);
    CHECK(items.n == 3);
    CHECK(items.v[1].kind == GEN_MAYBE_ITEMS_ITEM_NULL);
    ENCODES(maybe_items, &items, "[1,null,3]");
}

static void test_null_everywhere(void)
{
    // Members use presence bits. Array elements and map values need null tags.
    struct GenNullPositions v;
    DECODE(null_positions,
           "{\"member\":null,\"items\":[\"a\",null],\"vals\":{\"k\":null}}", &v);
    CHECK(!v.member);
    CHECK(v.is_null.member);
    // Deduplication can change the type name; check the selected branches.
    CHECK(v.items.n == 2);
    CHECK(v.items.v[0].kind != v.items.v[1].kind);
    CHECK(v.vals.n == 1);
}

static void test_tuple(void)
{
    struct GenTuple v;
    DECODE(tuple, "[\"head\",7,true,false]", &v);
    CHECK(strcmp(v._0, "head") == 0);
    CHECK(v._1 == 7);
    CHECK(v.n == 2);
    CHECK(v.rest.n == 2);
    CHECK(v.rest.v[0] == 1);
    CHECK(v.rest.v[1] == 0);
    ENCODES(tuple, &v, "[\"head\",7,true,false]");

    memset(&v, 0xbe, sizeof v);
    DECODE(tuple, "[\"head\"]", &v);
    CHECK(v.n == 1);
    CHECK(strcmp(v._0, "head") == 0);
    CHECK(v._1 == 0);
    CHECK(v.rest.n == 0);
    ENCODES(tuple, &v, "[\"head\"]");

#if SCHEMAC_VALIDATE
    REJECTS(DECODE(tuple, "[]", &(struct GenTuple){}), GEN_ERR_RANGE);
#endif
    v.n = 0;
    REJECTS(gen_encode_tuple(out, sizeof out, &v), GEN_ERR_RANGE);
    CHECK(strcmp(last_what, "Tuple") == 0);
    v.n = 3;
    REJECTS(gen_encode_tuple(out, sizeof out, &v), GEN_ERR_RANGE);
    v.n = 1;
    v.rest.n = 1;
    REJECTS(gen_encode_tuple(out, sizeof out, &v), GEN_ERR_RANGE);
}

// A constant needs storage only for its presence bit when optional.
static void test_pinned_members(void)
{
    static_assert(sizeof(struct GenPinned) ==
                  sizeof(struct { const char *p; bool a : 1, b : 1; }));
    const char *full = "{\"kind\":\"pin\",\"code\":-7,\"ratio\":0.5,"
                       "\"one\":\"only\",\"none\":null,\"nested\":{\"v\":1},"
                       "\"maybe\":\"here\",\"name\":\"n\"}";
    struct GenPinned v;
    DECODE(pinned, full, &v);
    CHECK(v.has.maybe);
    CHECK(strcmp(v.name, "n") == 0);

    v = (struct GenPinned){.name = "n", .has.maybe = true};
    ENCODES(pinned, &v, full);
    v.has.maybe = false;
    ENCODES(pinned, &v, "{\"kind\":\"pin\",\"code\":-7,\"ratio\":0.5,"
                        "\"one\":\"only\",\"none\":null,\"nested\":{\"v\":1},"
                        "\"name\":\"n\"}");

#if SCHEMAC_VALIDATE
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
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++)
        REJECTS(DECODE(pinned, bad[i].text, &v), bad[i].err);
#endif
}

static void test_tag_only_branch(void)
{
    struct GenBeast v;
    DECODE(beast, "{\"kind\":\"goblin\"}", &v);
    CHECK(v.kind == GEN_BEAST_GOBLIN);
    ENCODES(beast, &v, "{\"kind\":\"goblin\"}");

    DECODE(beast, "{\"kind\":\"slime\",\"size\":3}", &v);
    CHECK(v.kind == GEN_BEAST_SLIME && v.slime.size == 3);
}

// `mid`, inside `depth` of what `open` and `close` make.
static const char *nested(const char *open, const char *mid, const char *close, int depth)
{
    static char text[sizeof buf];
    char *w = text;
    for (int i = 0; i < depth; i++) w = stpcpy(w, open);
    w = stpcpy(w, mid);
    for (int i = 0; i < depth; i++) w = stpcpy(w, close);
    return text;
}

static void test_recursion_is_bounded(void)
{
    const char *text = nested("{\"next\":", "{}", "}", SCHEMAC_MAX_DEPTH - 1);
    struct GenChain chain;
    DECODE(chain, text, &chain);
    ENCODES(chain, &chain, text);
    REJECTS(DECODE(chain, nested("{\"next\":", "{}", "}", SCHEMAC_MAX_DEPTH), &chain),
            GEN_ERR_DEPTH);

    text = nested("[", "null", "]", SCHEMAC_MAX_DEPTH);
    struct GenNest nest;
    DECODE(nest, text, &nest);
    ENCODES(nest, &nest, text);
    REJECTS(DECODE(nest, nested("[", "null", "]", SCHEMAC_MAX_DEPTH + 1), &nest),
            GEN_ERR_DEPTH);

    struct GenPairs pairs;
    REJECTS(DECODE(pairs, nested("[", "", "]", SCHEMAC_MAX_DEPTH + 1), &pairs),
            GEN_ERR_DEPTH);
    struct GenTwigs twigs;
    REJECTS(DECODE(twigs, nested("{\"k\":", "{}", "}", SCHEMAC_MAX_DEPTH), &twigs),
            GEN_ERR_DEPTH);

    // A caller can build what no document decodes to.
    struct GenChain loop = {.next = &loop};
    REJECTS(gen_encode_chain(out, sizeof out, &loop), GEN_ERR_DEPTH);
    CHECK(strcmp(last_what, "Chain") == 0);
}

// --- hostile schema text -----------------------------------------------------

static void test_hostile_schema_text(void)
{
    const char *text =
        "{\"a\\\"b\":\"one\",\"back\\\\slash\":\"two\","
        "\"a*/ int injected; /*b\":\"three\",\"quoted\":\"nl \\na\","
        "\"tied\":\"q'x\"}";
    struct GenHostile v;
    DECODE(hostile, text, &v);
    CHECK(strcmp(v.a_b, "one") == 0);
    CHECK(v.back_slash);
    CHECK(strcmp(v.back_slash, "two") == 0);
    CHECK(strlen(v.a___int_injected____b) == 5);
    CHECK(v.quoted == GEN_HOSTILE_QUOTED_NL_A);
    CHECK(v.tied == GEN_HOSTILE_TIED_Q_X);
    ENCODES(hostile, &v, text);

    DECODE(hostile, "{\"a\\\"b\":\"x\",\"a*/ int injected; /*b\":\"y\","
                    "\"tied\":\"q\\\\x\"}", &v);
    CHECK(v.tied == GEN_HOSTILE_TIED_Q_X_2);
}

// Keep \u0000 escaped in both enum constants and decoded C strings.
static void test_hostile_enum_nul_round_trips(void)
{
    const char *text = "{\"a\\\"b\":\"x\",\"a*/ int injected; /*b\":\"y\","
                       "\"quoted\":\"nul \\u0000a\"}";
    struct GenHostile v;
    DECODE(hostile, text, &v);
    CHECK(v.has.quoted);
    CHECK(v.quoted == GEN_HOSTILE_QUOTED_NUL_U0000A);
    ENCODES(hostile, &v, text);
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
    REJECTS(gen_encode_hostile(out, sizeof out, &v), GEN_ERR_MISSING);
    CHECK(strcmp(last_what, "Hostile_Quoted") == 0);
}

// --- keys --------------------------------------------------------------------

static void test_pattern_properties(void)
{
    struct GenPatterns p;
    DECODE(patterns, "{\"id\":\"a\",\"x-trace\":\"t\",\"other\":1}", &p);
    CHECK(strcmp(p.id, "a") == 0);
    CHECK(p.pattern.n == 1);
    CHECK(strcmp(p.pattern.v[0].k, "x-trace") == 0);
    CHECK(strcmp(p.pattern.v[0].v, "t") == 0);

    struct GenRoutes r;
    DECODE(routes, "{\"id\":\"a\",\"x-trace\":\"t\",\"n\":5,\"x-b\":\"u\","
                   "\"\\u0078-c\":\"w\"}", &r);
    CHECK(strcmp(r.id, "a") == 0);
    CHECK(r.pattern.n == 3);
    CHECK(strcmp(r.pattern.v[1].k, "x-b") == 0);
    CHECK(strcmp(r.pattern.v[2].k, "x-c") == 0);
    CHECK(r.extra.n == 1);
    CHECK(strcmp(r.extra.v[0].k, "n") == 0 && r.extra.v[0].v == 5);
    ENCODES(routes, &r, "{\"id\":\"a\",\"x-trace\":\"t\",\"x-b\":\"u\","
                        "\"x-c\":\"w\",\"n\":5}");

    // Store the value under the first matching pattern and validate against both.
    struct GenOverlap o;
    DECODE(overlap, "{\"ab\":1,\"cb\":5,\"a\":-2}", &o);
    CHECK(o.pattern.n == 2 && o.pattern.v[0].v == 1 && o.pattern.v[1].v == -2);
    CHECK(o.pattern_2.n == 1 && strcmp(o.pattern_2.v[0].k, "cb") == 0);
    ENCODES(overlap, &o, "{\"ab\":1,\"a\":-2,\"cb\":5}");

    // A declared property must also satisfy every matching pattern.
    struct GenClaimed c;
    DECODE(claimed, "{\"x-id\":\"abc\",\"x-n\":\"ab\"}", &c);
    CHECK(strcmp(c.x_id, "abc") == 0);
    CHECK(c.pattern.n == 1 && strcmp(c.pattern.v[0].v, "ab") == 0);
    CHECK(c.pattern_2.n == 0);

    // Emit retained members once, even when their keys contain escapes.
    struct GenEchoed e;
    DECODE(echoed, "{\"a\":\"1\",\"xy\":\"2\",\"\\u0078z\":\"3\",\"q\":[1]}", &e);
    CHECK(e.pattern.n == 2);
    e.pattern.v[0].v = "9";
    ENCODES(echoed, &e, "{\"a\":\"1\",\"xy\":\"9\",\"xz\":\"3\",\"q\":[1]}");

    struct GenWords w;
    DECODE(words, "{\"ab\":1,\"cd\":2}", &w);
    CHECK(w.n == 2 && strcmp(w.v[1].k, "cd") == 0 && w.v[1].v == 2);

    struct GenSifted s;
    DECODE(sifted, "{\"ab\":1,\"CD\":\"x\",\"ef\":3}", &s);
    CHECK(s.n == 2 && strcmp(s.v[1].k, "ef") == 0);
    ENCODES(sifted, &s, "{\"ab\":1,\"ef\":3}");

#if SCHEMAC_VALIDATE
    REJECTS(DECODE(routes, "{\"x-a\":1}", &r), GEN_ERR_SYNTAX);
    REJECTS(DECODE(routes, "{\"xa\":\"s\"}", &r), GEN_ERR_TYPE);
    REJECTS(DECODE(overlap, "{\"ab\":-1}", &o), GEN_ERR_SCHEMA);
    REJECTS(DECODE(overlap, "{\"a\":\"s\"}", &o), GEN_ERR_TYPE);
    REJECTS(DECODE(overlap, "{\"zz\":1}", &o), GEN_ERR_UNKNOWN);
    REJECTS(DECODE(claimed, "{\"x-id\":\"abcd\"}", &c), GEN_ERR_SCHEMA);
    REJECTS(DECODE(claimed, "{\"x-n\":\"a\"}", &c), GEN_ERR_SCHEMA);
    REJECTS(DECODE(claimed, "{\"x-n\":\"abcd\"}", &c), GEN_ERR_RANGE);
    REJECTS(DECODE(words, "{\"ab\":1,\"AB\":2}", &w), GEN_ERR_UNKNOWN);
#endif
}

// propertyNames checks decoded keys.
static void test_property_names(void)
{
    struct GenTerse v;
    DECODE(terse, "{\"id\":\"a\",\"abcde\":1,\"\\u0061bcde\":2,\"tally\":{\"ab\":3}}", &v);
    CHECK(strcmp(v.id, "a") == 0);
    CHECK(v.tally.n == 1 && v.tally.v[0].v == 3);

#if SCHEMAC_VALIDATE
    REJECTS(DECODE(terse, "{\"abcdef\":1}", &v), GEN_ERR_SCHEMA);
    REJECTS(DECODE(terse, "{\"tally\":{\"abcd\":1}}", &v), GEN_ERR_SCHEMA);
#endif
}

static void test_object_counts_and_dependencies(void)
{
    struct GenCounted c;
    DECODE(counted, "{\"a\":\"x\",\"b\":\"y\"}", &c);
    CHECK(strcmp(c.a, "x") == 0);

    struct GenDepReq d;
    DECODE(dep_req, "{\"a\":\"x\",\"b\":\"y\"}", &d);
    CHECK(strcmp(d.b, "y") == 0);
    DECODE(dep_req, "{\"b\":\"y\"}", &d);
    CHECK(!d.a);

#if SCHEMAC_VALIDATE
    // Undeclared members count towards the total.
    REJECTS(DECODE(counted, "{\"a\":\"x\"}", &c), GEN_ERR_RANGE);
    REJECTS(DECODE(counted, "{\"a\":\"x\",\"b\":1,\"c\":2,\"d\":3}", &c), GEN_ERR_RANGE);
    REJECTS(DECODE(dep_req, "{\"a\":\"x\"}", &d), GEN_ERR_MISSING);
#endif
}

// required can name undeclared keys. A map with required keys uses a struct.
static void test_rules_over_undeclared_names(void)
{
    struct GenRules v;
    DECODE(rules, "{\"dict\":{\"k\":1,\"j\":2},\"held\":{\"x\":1,\"y\":2}}", &v);
    CHECK(v.dict.extra.n == 2 && v.dict.extra.v[0].v == 1);
    CHECK(v.held.x == 1);

#if SCHEMAC_VALIDATE
    REJECTS(DECODE(rules, "{\"dict\":{\"j\":2}}", &v), GEN_ERR_MISSING);
    REJECTS(DECODE(rules, "{\"held\":{\"x\":1}}", &v), GEN_ERR_MISSING);
#endif
}

// --- scalars and arrays ------------------------------------------------------

#define LIMITS(half, even, rest) "{\"half\":" half ",\"even\":" even "," rest "}"

static void test_scalar_bounds(void)
{
    struct GenLimits v;
    DECODE(limits, LIMITS("0.5", "4", "\"name\":\"ab\""), &v);
    CHECK(v.half == 0.5);
    CHECK(v.even == 4);
    CHECK(strcmp(v.name, "ab") == 0);
    DECODE(limits, LIMITS("0.5", "4", "\"name\":\"\\u00e9\\u00e9\""), &v);
    CHECK(strlen(v.name) == 4);
    DECODE(limits, LIMITS("0.5", "4",
                          "\"name\":\"\\u00e9\\u00e9\\u00e9\\u00e9\\u00e9\""), &v);
    CHECK(strlen(v.name) == 10);
    DECODE(limits, LIMITS("0.5", "4", "\"name\":\"ab\",\"blob\":\"aGk=\""), &v);
    CHECK(v.blob.n == 2 && memcmp(v.blob.p, "hi", 2) == 0);
    DECODE(limits, LIMITS("0.5", "4", "\"name\":\"ab\",\"tag\":\"\\u0078-a\""), &v);
    CHECK(strcmp(v.tag, "x-a") == 0);

#if SCHEMAC_VALIDATE
    static const struct { const char *text; enum GenErr err; } bad[] = {
        {LIMITS("0", "4", "\"name\":\"ab\""), GEN_ERR_RANGE},
        {LIMITS("10", "4", "\"name\":\"ab\""), GEN_ERR_RANGE},
        {LIMITS("0.3", "4", "\"name\":\"ab\""), GEN_ERR_RANGE},
        {LIMITS("0.5", "3", "\"name\":\"ab\""), GEN_ERR_RANGE},
        {LIMITS("0.5", "4", "\"name\":\"a\""), GEN_ERR_RANGE},
        {LIMITS("0.5", "4", "\"name\":\"abcdef\""), GEN_ERR_RANGE},
        {LIMITS("0.5", "4", "\"name\":\"\\u00e9\""), GEN_ERR_RANGE},
        {LIMITS("0.5", "4", "\"name\":\"ab\",\"blob\":\"aA\""), GEN_ERR_RANGE},
        {LIMITS("0.5", "4", "\"name\":\"ab\",\"blob\":\"aGVsbG8gd29y\""), GEN_ERR_RANGE},
        {LIMITS("0.5", "4", "\"name\":\"ab\",\"tag\":\"y-a\""), GEN_ERR_PATTERN},
    };
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++)
        REJECTS(DECODE(limits, bad[i].text, &v), bad[i].err);
#endif
}

// `pattern` beside `format: byte` reads the base64 text.
static void test_byte_pattern(void)
{
    struct GenCoded v;
    DECODE(coded, "{\"b\":\"ZGk=\"}", &v);
    CHECK(v.b.n == 2 && memcmp(v.b.p, "di", 2) == 0);

#if SCHEMAC_VALIDATE
    REJECTS(DECODE(coded, "{\"b\":\"aGk=\"}", &v), GEN_ERR_PATTERN);
    REJECTS(DECODE(coded, "{\"b\":\"aGkhaGkhaGk=\"}", &v), GEN_ERR_RANGE);
    REJECTS(DECODE(coded, "{\"b\":\"Z?k=\"}", &v), GEN_ERR_TYPE);
#endif
}

// Numeric enums use a membership check at decode time.
static void test_numeric_and_boolean_enums(void)
{
    struct GenPicked v;
    DECODE(picked, "{\"grade\":2,\"ratio\":1.5,\"flag\":true}", &v);
    CHECK(v.grade == 2);
    CHECK(v.ratio == 1.5);

#if SCHEMAC_VALIDATE
    REJECTS(DECODE(picked, "{\"grade\":4,\"ratio\":1.5,\"flag\":true}", &v), GEN_ERR_ENUM);
    REJECTS(DECODE(picked, "{\"grade\":0,\"ratio\":1.5,\"flag\":true}", &v), GEN_ERR_ENUM);
    REJECTS(DECODE(picked, "{\"grade\":2,\"ratio\":2.5,\"flag\":true}", &v), GEN_ERR_ENUM);
    REJECTS(DECODE(picked, "{\"grade\":2,\"ratio\":1.5,\"flag\":false}", &v), GEN_ERR_ENUM);
#endif
}

// uniqueItems compares JSON values before conversion to C.
static void test_unique_items(void)
{
    struct GenUnique v;
    DECODE(unique, "{\"names\":[\"a\",\"\\u0062\"],\"scores\":[1,1.5,2e0],"
                   "\"rows\":[{\"a\":1,\"b\":2},{\"b\":2,\"a\":1,\"c\":3}],"
                   "\"mixed\":[1,\"1\",true,null,[1,2],[2,1],{\"a\":1}],"
                   "\"dups\":[\"x\",\"x\"]}", &v);
    CHECK(v.names.n == 2);
    CHECK(strcmp(v.names.v[1], "b") == 0);
    CHECK(v.scores.n == 3);
    CHECK(v.rows.n == 2);
    CHECK(v.mixed.n == 7);
    CHECK(v.dups.n == 2);
    DECODE(unique, "{\"pair\":[1,2]}", &v);
    CHECK(v.pair._0 == 1);

#if SCHEMAC_VALIDATE
    static const char *const bad[] = {
        "{\"names\":[\"a\",\"\\u0061\"]}",
        "{\"scores\":[1,1.000]}",
        "{\"scores\":[0.05,5e-2]}",
        "{\"rows\":[{\"a\":1,\"b\":2},{\"b\":2,\"a\":1}]}",
        "{\"mixed\":[{\"a\":[1]}, { \"a\" : [ 1.0 ] }]}",
        "{\"mixed\":[null,null]}",
        "{\"pair\":[1,1]}", // uniqueItems also covers prefixItems
    };
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++)
        REJECTS(DECODE(unique, bad[i], &v), GEN_ERR_DUPLICATE);
#endif
}

// JSON equality ignores whitespace, number spelling and object member order.
static void test_compound_const_and_mixed_enum(void)
{
    struct GenFixed v;
    DECODE(fixed, "{\"shape\":{ \"b\" : [2,3], \"a\":1},\"any\":\"a\"}", &v);
    ENCODES(fixed, &v, "{\"shape\":{\"a\":1,\"b\":[2,3]},\"any\":\"a\"}");
    DECODE(fixed, "{\"shape\":{\"b\":[2,3],\"a\":1.0},\"any\":1}", &v);
    DECODE(fixed, "{\"shape\":{ \"a\" : 1 , \"b\" : [ 2 , 3 ] },\"any\":true}", &v);
    DECODE(fixed, "{\"shape\":{\"a\":1,\"b\":[2,3]},\"any\":null}", &v);

#if SCHEMAC_VALIDATE
    REJECTS(DECODE(fixed, "{\"shape\":{\"a\":1,\"b\":[3,2]},\"any\":\"a\"}", &v), GEN_ERR_ENUM);
    REJECTS(DECODE(fixed, "{\"shape\":{\"a\":2,\"b\":[2,3]},\"any\":\"a\"}", &v), GEN_ERR_ENUM);
    REJECTS(DECODE(fixed, "{\"shape\":{\"a\":1,\"b\":[2,3]},\"any\":\"b\"}", &v), GEN_ERR_ENUM);
#endif
}

// --- conditions and composition ----------------------------------------------

static void test_conditional_members_are_optional(void)
{
    // Conditional fields are optional in C. The validator enforces the condition.
    struct GenCond v;
    DECODE(cond, "{\"kind\":\"x\",\"xdata\":\"here\"}", &v);
    CHECK(strcmp(v.kind, "x") == 0);
    CHECK(v.xdata);
    CHECK(!v.has.ydata);
    CHECK(strcmp(v.xdata, "here") == 0);
    DECODE(cond, "{\"kind\":\"y\",\"ydata\":1}", &v);

#if SCHEMAC_VALIDATE
    REJECTS(DECODE(cond, "{\"kind\":\"x\"}", &v), GEN_ERR_SCHEMA);
    // The condition accepts a missing kind, so then still requires xdata.
    REJECTS(DECODE(cond, "{}", &v), GEN_ERR_SCHEMA);
#endif
}

static void test_conditions(void)
{
    struct GenConditions v;
    DECODE(conditions, "{\"pet\":{\"kind\":\"dog\",\"bark\":\"woof\"},\"only\":15,"
                       "\"deps\":{\"card\":\"c\",\"billing\":\"b\"},\"some\":[1,7],"
                       "\"few\":[\"a\",1,\"b\"],\"none\":[1],\"maybe\":null}", &v);
    DECODE(conditions, "{\"pet\":{\"kind\":\"cat\",\"purr\":3},\"only\":3,"
                       "\"deps\":{\"billing\":\"b\"},\"none\":[],\"maybe\":[1]}", &v);

#if SCHEMAC_VALIDATE
    static const char *const bad[] = {
        "{\"pet\":{\"kind\":\"dog\"}}",                // then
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
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++)
        REJECTS(DECODE(conditions, bad[i], &v), GEN_ERR_SCHEMA);
#endif
}

// Check not against the original bytes before decoding.
static void test_negation(void)
{
    struct GenNegations v;
    DECODE(negations, "{\"notx\":\"y\",\"neither\":3,\"nota\":\"bc\",\"deep\":[1]}", &v);
    CHECK(strcmp(v.notx, "y") == 0);
    CHECK(v.neither == 3);
    CHECK(strcmp(v.nota, "bc") == 0);
    CHECK(v.deep.n == 1);
    DECODE(negations, "{}", &v);
    DECODE(negations, "{\"nota\":\"b\\u0061\"}", &v);
    DECODE(negations, "{\"deep\":[\"a\",1]}", &v);

#if SCHEMAC_VALIDATE
    static const char *const bad[] = {
        "{\"notx\":\"x\"}",
        "{\"notx\":\"\\u0078\"}",
        "{\"neither\":2}",
        "{\"never\":1}",
        "{\"never\":null}",
        "{\"nota\":\"abc\"}",
        "{\"nota\":\"\\u0061bc\"}",
        "{\"deep\":[\"a\"]}",
        "{\"deep\":[]}",
    };
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++)
        REJECTS(DECODE(negations, bad[i], &v), GEN_ERR_SCHEMA);
#endif
}

// Without type, each keyword constrains only values of the applicable type.
static void test_typeless(void)
{
    struct GenTypeless v;
    DECODE(typeless, "{\"min\":5,\"pat\":\"ab\",\"len\":\"ab\",\"both\":0,\"cfg\":{},"
                     "\"need\":{\"a\":1},\"count\":{\"a\":1,\"b\":2},\"list\":[1,2]}", &v);
    CHECK(v.min.n == 1 && v.min.p[0] == '5');
    CHECK(v.list.n == 2 && v.list.v[1] == 2);
    DECODE(typeless, "{\"min\":\"s\",\"pat\":1,\"len\":12345,\"both\":[]}", &v);

#if SCHEMAC_VALIDATE
    static const struct { const char *text; enum GenErr err; } bad[] = {
        {"{\"min\":1}",             GEN_ERR_SCHEMA},
        {"{\"pat\":\"bc\"}",        GEN_ERR_SCHEMA},
        {"{\"len\":\"abc\"}",       GEN_ERR_SCHEMA},
        {"{\"both\":-1}",           GEN_ERR_SCHEMA},
        {"{\"both\":\"ab\"}",       GEN_ERR_SCHEMA},
        {"{\"cfg\":1}",             GEN_ERR_TYPE},
        {"{\"cfg\":[]}",            GEN_ERR_TYPE},
        {"{\"need\":{}}",           GEN_ERR_SCHEMA},
        {"{\"count\":{\"a\":1}}",   GEN_ERR_SCHEMA},
        {"{\"list\":7}",            GEN_ERR_SYNTAX},
    };
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++)
        REJECTS(DECODE(typeless, bad[i].text, &v), bad[i].err);
#endif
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
    struct GenComposed v;
    for (size_t i = 0; i < sizeof ok / sizeof *ok; i++) DECODE(composed, ok[i], &v);
    DECODE(composed, "{\"short2\":\"ab\",\"capped\":4,\"nmin\":3}", &v);
    CHECK(strcmp(v.short2, "ab") == 0);
    CHECK(v.capped == 4);

#if SCHEMAC_VALIDATE
    static const struct { const char *text; enum GenErr err; } bad[] = {
        {"{\"short\":\"abc\"}",                         GEN_ERR_SCHEMA},
        {"{\"short\":1}",                               GEN_ERR_SYNTAX},
        {"{\"short2\":\"abc\"}",                        GEN_ERR_SCHEMA},
        {"{\"short2\":1}",                              GEN_ERR_SYNTAX},
        {"{\"small\":6}",                               GEN_ERR_SCHEMA},
        {"{\"both\":0}",                                GEN_ERR_SCHEMA},
        {"{\"both\":4}",                                GEN_ERR_SCHEMA},
        {"{\"capped\":11}",                             GEN_ERR_RANGE},
        {"{\"capped\":-1}",                             GEN_ERR_RANGE},
        {"{\"nope\":7}",                                GEN_ERR_SCHEMA},
        {"{\"nope\":-1}",                               GEN_ERR_RANGE},
        {"{\"merged\":{\"name\":\"n\"}}",               GEN_ERR_MISSING},
        {"{\"merged\":{\"id\":\"x\"}}",                 GEN_ERR_TYPE},
        {"{\"clash\":{\"a\":\"abcd\"}}",                GEN_ERR_SCHEMA},
        {"{\"clash\":{\"a\":1}}",                       GEN_ERR_SYNTAX},
        {"{\"branch\":{\"kind\":\"s\",\"v\":3}}",       GEN_ERR_SCHEMA},
        {"{\"branch\":{\"kind\":\"n\",\"v\":\"x\"}}",   GEN_ERR_SCHEMA},
        {"{\"nmin\":-1}",                               GEN_ERR_RANGE},
        {"{\"nstr\":\"abc\"}",                          GEN_ERR_RANGE},
        {"{\"nobj\":{\"a\":\"x\"}}",                    GEN_ERR_TYPE},
    };
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++)
        REJECTS(DECODE(composed, bad[i].text, &v), bad[i].err);
#endif
}

// Checking a child more than once a level would never finish.
static void test_deep_validation(void)
{
#if SCHEMAC_VALIDATE
#define DEEP(type, name)                                                       \
    do {                                                                       \
        struct type v;                                                         \
        DECODE(name, nested("{\"k\":1,\"c\":", "{\"k\":1}", "}", 400), &v);    \
        REJECTS(DECODE(name, nested("{\"k\":1,\"c\":", "{\"k\":\"\"}", "}", 400), &v), \
                GEN_ERR_SCHEMA);                                               \
    } while (0)
    DEEP(GenSpread, spread);
    DEEP(GenGuarded, guarded);
    DEEP(GenDoubled, doubled);
    DEEP(GenPing, ping);
#endif
}

// --- key dispatch ------------------------------------------------------------

// Keys no single byte tells apart, and undeclared keys that hash like declared ones.

static void test_closed_declared(void)
{
    struct GenClosed v;
    DECODE(closed, "{\"abd\":[\"q\"],\"bbc\":3,\"abc\":\"s\"}", &v);
    CHECK(strcmp(v.abc, "s") == 0);
    CHECK(v.bbc == 3);
    CHECK(v.abd.n == 1 && strcmp(v.abd.v[0], "q") == 0);
}

// "x" dispatches to "a". "zc" and "bz" miss "bb" and fall through to "bc".
static void test_lengths_skips_lookalikes(void)
{
    struct GenLengths v;
    DECODE(lengths, "{\"x\":{\"y\":[1]},\"zc\":\"t\",\"bz\":[1],\"a\":\"s\",\"bb\":3,"
                    "\"bc\":[\"q\"]}", &v);
    CHECK(strcmp(v.a, "s") == 0);
    CHECK(v.bb == 3);
    CHECK(v.bc.n == 1 && strcmp(v.bc.v[0], "q") == 0);
}

// "abz" and "acc" match "a?". "zzz" falls through to "bbc".
static void test_open_skips_lookalikes(void)
{
    struct GenOpen v;
    DECODE(open, "{\"abz\":{\"x\":[1]},\"zzz\":[true],\"abc\":\"s\",\"bbc\":3,"
                 "\"abd\":[\"q\"],\"acc\":null}", &v);
    CHECK(strcmp(v.abc, "s") == 0);
    CHECK(v.bbc == 3);
    CHECK(v.abd.n == 1 && strcmp(v.abd.v[0], "q") == 0);
}

static void test_bag_keeps_lookalikes(void)
{
    struct GenBag v;
    DECODE(bag, "{\"x\":\"t\",\"a\":\"s\",\"zb\":\"u\"}", &v);
    CHECK(strcmp(v.a, "s") == 0);
    CHECK(!v.has.bb);
    CHECK(v.extra.n == 2);
    CHECK(strcmp(v.extra.v[0].k, "x") == 0 && strcmp(v.extra.v[0].v, "t") == 0);
    CHECK(strcmp(v.extra.v[1].k, "zb") == 0 && strcmp(v.extra.v[1].v, "u") == 0);
}

static void test_routes_keep_lookalikes(void)
{
    struct GenRouted v;
    DECODE(routed, "{\"zbc\":\"t\",\"abc\":\"s\"}", &v);
    CHECK(strcmp(v.abc, "s") == 0);
    CHECK(!v.has.bbc);
    CHECK(v.pattern.n == 1 && strcmp(v.pattern.v[0].k, "zbc") == 0);
}

static void test_integers_by_value(void)
{
    struct GenNumbers v;
    DECODE(numbers, "{\"i\":-9007199254740993.0,\"u\":1844674407370955161.5E+1,\"w\":4e2,\"c\":7.0}", &v);
    CHECK(v.i == -9007199254740993);
    CHECK(v.u == UINT64_MAX);
    CHECK(v.w == 400);
    CHECK(v.has.c);

    ENCODES(numbers, &v, "{\"i\":-9007199254740993,\"u\":18446744073709551615,"
                         "\"w\":400,\"c\":7}");
}

static void test_short_prefix(void)
{
    static const char *const text[] = {"[]", "[\"a\"]", "[\"a\",2]", "[\"a\",2,\"k\"]",
                                       "[\"a\",2,\"k\",4,5]"};
    for (uint32_t i = 0; i < 5; i++) {
        struct GenPrefix v;
        memset(&v, 0xbe, sizeof v);
        DECODE(prefix, text[i], &v);
        CHECK(v.n == (i < 3 ? i : 3));
        CHECK(i ? strcmp(v._0, "a") == 0 : !v._0);
        CHECK(v._1 == (i > 1 ? 2 : 0));
        CHECK(v.rest.n == (i == 4 ? 2 : 0));
        ENCODES(prefix, &v, text[i]);
    }
}

// Two values alike for 128 bytes.
static void test_enum_values_alike_for_long(void)
{
    const char *text = "{\"n\":1,\"far\":\""
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
        "c\"}";
    struct GenRepeats v;
    DECODE(repeats, text, &v);
    ENCODES(repeats, &v, text);
}

#if !SCHEMAC_VALIDATE
static void test_the_last_duplicate_wins(void)
{
    struct GenRepeats v;
    DECODE(repeats, "{\"n\":null,\"n\":5}", &v);
    CHECK(!v.is_null.n && v.n == 5);
}
#endif

#if SCHEMAC_VALIDATE
static void test_closed_rejects_lookalikes(void)
{
    struct GenClosed v;
    REJECTS(DECODE(closed, "{\"abc\":\"s\",\"abz\":\"t\"}", &v), GEN_ERR_UNKNOWN);
    REJECTS(DECODE(closed, "{\"zbc\":1}", &v), GEN_ERR_UNKNOWN);
}

// The last key read, "fives", is as long as either tag.
static void test_nested_tag_is_absent(void)
{
    struct GenNested v;
    DECODE(nested, "{\"fives\":1,\"in\":{\"tag\":\"gamma\"}}", &v);
    CHECK(v.kind == GEN_NESTED_IN_1);
    REJECTS(DECODE(nested, "{\"fives\":1}", &v), GEN_ERR_AMBIGUOUS);
    REJECTS(DECODE(nested, "{\"in\":{\"fives\":1}}", &v), GEN_ERR_AMBIGUOUS);
}
#endif

// --- unions ------------------------------------------------------------------

static void test_branches_alike(void)
{
    static const char *const same[] = {
        "{\"word\":\"a\"}",
        "{\"word\":\"b\"}",
        "{\"number\":-7}",
        "{\"number\":1.5}",
        "{\"listed\":3}",
        "{\"listed\":0.5}",
        "{\"integerTag\":{\"k\":1,\"a\":\"x\"}}",
        "{\"integerTag\":{\"k\":2,\"a\":3}}",
        "{\"booleanTag\":{\"k\":true}}",
        "{\"booleanTag\":{\"k\":false}}",
        "{\"nullTag\":{\"k\":\"x\",\"a\":1}}",
        "{\"nullTag\":{\"k\":null,\"a\":1}}",
        "{\"nullTag\":{\"k\":\"y\"}}",
        "{\"someTags\":{\"k\":\"s\",\"x\":1}}",
        "{\"someTags\":{\"k\":\"n\",\"x\":\"a\"}}",
        "{\"someTags\":{\"k\":\"s\",\"x\":true}}",
        "{\"someTags\":null}",
        "{\"tagOrMap\":{\"k\":\"x\"}}",
        "{\"tagOrMap\":{\"k\":3,\"j\":4}}",
        "{\"tagOrMap\":{}}",
        "{\"nested\":\"s\"}",
        "{\"nested\":true}",
        "{\"nested\":{\"pet\":\"x\",\"name\":\"y\"}}",
        "{\"nested\":{\"pet\":\"x\",\"bark\":\"y\"}}",
        "{\"items\":[1,null,{\"k\":[]}]}",
        "{\"pet\":{\"pet\":\"c\",\"name\":\"x\"}}",
        "{\"pet\":{\"pet\":\"Dog\",\"bark\":\"x\"}}",
    };
    struct GenUnions v;
    for (size_t i = 0; i < sizeof same / sizeof *same; i++) {
        DECODE(unions, same[i], &v);
        ENCODES(unions, &v, same[i]);
    }

    DECODE(unions, "{\"number\":1e19}", &v); // more than an int64_t holds
    CHECK(v.number.kind == GEN_UNIONS_NUMBER_NUMBER && v.number.number == 1e19);
}

// Every level is chosen by one below it that is chosen the same way.
static void test_alike_all_the_way_down(void)
{
    static char text[4096];
    size_t      n = 0;
    for (int i = 0; i < 100; i++)
        n += (size_t)snprintf(text + n, sizeof text - n, "{\"k\":\"s\",\"c\":{\"k\":1,\"c\":");
    n += (size_t)snprintf(text + n, sizeof text - n, "{\"k\":0}");
    memset(text + n, '}', 200);
    struct GenAlike v;
    DECODE(alike, text, &v);
    ENCODES(alike, &v, text);
}

// --- values in place ---------------------------------------------------------

// Capacity is checked trusted or not: past it is past the end of the struct.

#define IS(member, type) _Generic(&((struct GenEntity *)0)->member, typeof(type) *: 1, default: 0)

static_assert(sizeof((struct GenEntity){}.name) == 32);
static_assert(sizeof((struct GenEntity){}.nick) == 41);
static_assert(sizeof((struct GenEntity){}.initials) == 4);
static_assert(sizeof((struct GenEntity){}.note) == 5);
static_assert(sizeof((struct GenEntity){}.digest.v) == 6);
static_assert(sizeof((struct GenEntity){}.sha256.v) == 32);
static_assert(sizeof((struct GenEntity){}.unpadded.v) == 7);
static_assert(IS(title, const char *) && IS(heapTag, const char *));
static_assert(IS(position, float[3]) && IS(basis, int64_t[2][3]));
static_assert(IS(velocity, struct GenVec3) && IS(allIds, struct GenIds));
static_assert(IS(scores.n, uint8_t) && IS(byteful.n, uint8_t) && IS(wide.n, uint16_t));
static_assert(IS(words.v, char (*)[8]) && IS(path.v, int64_t (*)[2]));
static_assert(IS(kids.v[0], struct GenEntity *));

#define DECODE_REJECTS(kind, text, err)                                        \
    REJECTS(DECODE(kind, text, &(kind##_t){}), err)

typedef struct GenEntity   entity_t;
typedef struct GenLabels   labels_t;
typedef struct GenEither   either_t;
typedef struct GenMixed    mixed_t;
typedef struct GenSieve    sieve_t;
typedef struct GenNarrowed narrowed_t;

#define ENTITY(rest) "{\"name\":\"n\",\"position\":[1,2,3]" rest "}"

static void test_inline_round_trip(void)
{
    static const char text[] =
        "{\"name\":\"0123456789012345678901234567890\",\"title\":\"T\","
        "\"nick\":\"\",\"initials\":\"abc\",\"tag\":\"1234567\",\"heapTag\":\"h\","
        "\"note\":\"a\\nb\",\"position\":[1,-2.5,3],\"velocity\":[4,5,6],"
        "\"basis\":[[1,2,3],[4,5,6]],\"scores\":[7,8],\"ids\":[9,10],"
        "\"allIds\":[1,2,3],\"byteful\":[],\"wide\":[true],\"words\":[\"one\",\"two\"],"
        "\"points\":[[1,2,3],[4,5,6]],\"path\":[[1,2],[3,4],[5,6]],"
        "\"digest\":\"AAECAwQF\",\"stats\":{\"a\":1,\"b\":2},"
        "\"kids\":[{\"name\":\"kid\",\"position\":[0,0,0]}]}";
    struct GenEntity v;
    DECODE(entity, text, &v);

    CHECK(strcmp(v.name, "0123456789012345678901234567890") == 0);
    CHECK(strcmp(v.title, "T") == 0);
    CHECK(v.has.nick && v.nick[0] == '\0');
    CHECK(strcmp(v.tag, "1234567") == 0 && strcmp(v.heapTag, "h") == 0);
    CHECK(v.has.note && !v.is_null.note && strcmp(v.note, "a\nb") == 0);
    CHECK(v.position[1] == -2.5f && v.velocity.v[2] == 6);
    CHECK(v.basis[0][2] == 3 && v.basis[1][0] == 4);
    CHECK(v.scores.n == 2 && v.scores.v[1] == 8);
    CHECK(v.ids.n == 2 && v.ids.v[1] == 10);
    CHECK(v.allIds.n == 3 && v.allIds.v[2] == 3);
    CHECK(v.has.byteful && v.byteful.n == 0);
    CHECK(v.words.n == 2 && strcmp(v.words.v[1], "two") == 0);
    CHECK(v.points.v[1].v[0] == 4 && v.path.v[2][1] == 6);
    CHECK(v.digest.n == 6 && memcmp(v.digest.v, "\0\1\2\3\4\5", 6) == 0);
    CHECK(v.stats.n == 2 && strcmp(v.stats.v[1].k, "b") == 0 && v.stats.v[1].v == 2);
    CHECK(v.kids.n == 1 && strcmp(v.kids.v[0]->name, "kid") == 0);
    ENCODES(entity, &v, text);
}

static void test_inline_absent(void)
{
    struct GenEntity v;
    DECODE(entity, ENTITY(",\"note\":null"), &v);
    CHECK(!v.has.nick && !v.has.velocity && !v.has.scores && !v.has.digest);
    CHECK(!v.title && !v.allIds.v && !v.words.v);
    CHECK(v.has.note && v.is_null.note);
    ENCODES(entity, &v, "{\"name\":\"n\",\"note\":null,\"position\":[1,2,3]}");
}

// Bytes are counted, not characters, and after unescaping.
static void test_capacity_is_bytes(void)
{
    struct GenEntity v;
    DECODE(entity, ENTITY(",\"initials\":\"\\u00e9a\""), &v);
    CHECK(strcmp(v.initials, "\xc3\xa9" "a") == 0);
    DECODE_REJECTS(entity, ENTITY(",\"initials\":\"\\u00e9\\u00e9\""), GEN_ERR_RANGE);
}

// Forty-four characters are 32 bytes with one '=', or up to 33 without.
static void test_base64(void)
{
#define A40 "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
    struct GenEntity v;
    DECODE(entity, ENTITY(",\"sha256\":\"" A40 "AAE=\",\"unpadded\":\"AAECAwQFBg\""), &v);
    CHECK(v.sha256.n == 32 && v.sha256.v[31] == 1);
    CHECK(v.unpadded.n == 7 && memcmp(v.unpadded.v, "\0\1\2\3\4\5\6", 7) == 0);
    ENCODES(entity, &v, ENTITY(",\"sha256\":\"" A40 "AAE=\","
                               "\"unpadded\":\"AAECAwQFBg==\""));
    DECODE_REJECTS(entity, ENTITY(",\"sha256\":\"" A40 "AAAA\""), GEN_ERR_RANGE);
}

static void test_inline_overflow(void)
{
    DECODE_REJECTS(entity, "{\"name\":\"01234567890123456789012345678901\"}",
                   GEN_ERR_RANGE);
    DECODE_REJECTS(entity, ENTITY(",\"initials\":\"abcd\""), GEN_ERR_RANGE);
    DECODE_REJECTS(entity, ENTITY(",\"note\":\"abcde\""), GEN_ERR_RANGE);
    DECODE_REJECTS(entity, ENTITY(",\"words\":[\"12345678\"]"), GEN_ERR_RANGE);
    DECODE_REJECTS(entity, ENTITY(",\"ids\":[1,2,3]"), GEN_ERR_RANGE);
    DECODE_REJECTS(entity, ENTITY(",\"scores\":[1,2,3,4,5]"), GEN_ERR_RANGE);
    DECODE_REJECTS(entity, ENTITY(",\"digest\":\"AAECAwQFBgcI\""), GEN_ERR_RANGE);
    DECODE_REJECTS(entity, ENTITY(",\"stats\":{\"a\":1,\"b\":2,\"c\":3}"),
                   GEN_ERR_RANGE);
    DECODE_REJECTS(labels, "{\"a\":\"12345678\"}", GEN_ERR_RANGE);
}

static void test_inline_exact(void)
{
    DECODE_REJECTS(entity, "{\"position\":[1,2]}", GEN_ERR_RANGE);
    DECODE_REJECTS(entity, "{\"position\":[1,2,3,4]}", GEN_ERR_RANGE);
    DECODE_REJECTS(entity, "{\"position\":[]}", GEN_ERR_RANGE);
    DECODE_REJECTS(entity, ENTITY(",\"velocity\":[1,2]"), GEN_ERR_RANGE);
    DECODE_REJECTS(entity, ENTITY(",\"basis\":[[1,2,3],[4,5]]"), GEN_ERR_RANGE);
    DECODE_REJECTS(entity, ENTITY(",\"path\":[[1,2,3]]"), GEN_ERR_RANGE);
}

static void test_inline_encode_overflow(void)
{
    struct GenEntity v = {.name = "n", .has.nick = true};
    memset(v.nick, 'x', sizeof v.nick);
    REJECTS(gen_encode_entity(out, sizeof out, &v), GEN_ERR_RANGE);

    v = (struct GenEntity){.name = "n", .has.ids = true, .ids.n = 3};
    REJECTS(gen_encode_entity(out, sizeof out, &v), GEN_ERR_RANGE);

    v = (struct GenEntity){.name = "n", .has.digest = true, .digest.n = 7};
    REJECTS(gen_encode_entity(out, sizeof out, &v), GEN_ERR_RANGE);

    v = (struct GenEntity){.name = "n", .has.stats = true, .stats.n = 3};
    REJECTS(gen_encode_entity(out, sizeof out, &v), GEN_ERR_RANGE);
}

static void test_inline_nested(void)
{
    {
        struct GenTree v;
        DECODE(tree, "{\"both\":[{\"both\":[{},{}]},{}]}", &v);
        CHECK(v.has.both && v.both[0]->has.both && !v.both[1]->has.both);
        ENCODES(tree, &v, "{\"both\":[{\"both\":[{},{}]},{}]}");
    }
    {
        struct GenEither v;
        DECODE(either, "[3,4]", &v);
        CHECK(v.kind == GEN_EITHER_ARRAY && v.array[1] == 4);
        ENCODES(either, &v, "[3,4]");
    }
    {
        struct GenLabels v;
        DECODE(labels, "{\"a\":\"1234567\"}", &v);
        CHECK(v.n == 1 && strcmp(v.v[0].v, "1234567") == 0);
        ENCODES(labels, &v, "{\"a\":\"1234567\"}");
    }
    DECODE_REJECTS(either, "\"123456\"", GEN_ERR_RANGE);
}

// Within a preserved object the input stays as it was, whatever is decoded.
static void test_decoding_leaves_a_kept_object_alone(void)
{
    static const char text[] =
        "{\"name\":\"\\u0041\",\"text\":\"\\t\","
        "\"t_1\":\"\\u0041\",\"z\":0}";
    struct GenKept v;
    DECODE(kept, text, &v);
    CHECK(strcmp(v.name, "A") == 0);
    CHECK(strcmp(v.text, "\t") == 0);
    CHECK(v.pattern.n == 1 && strcmp(v.pattern.v[0].v, "A") == 0);
    CHECK(memcmp(buf, text, sizeof text - 1) == 0);
    ENCODES(kept, &v, "{\"name\":\"A\",\"text\":\"\\t\","
                      "\"t_1\":\"A\",\"z\":0}");
}

// Storage changes where a value goes, not what its schema asks of it.
#define MIXED "{\"code\":\"h\u00e9\",\"text\":\"a\\\"\\n\",\"set\":[1,3],"        \
              "\"pair\":[1,2],\"named\":\"Ann\",\"s_a\":\"abc\",\"a_\":[4],"      \
              "\"z\":\"b\"}"

static void test_inline_keywords(void)
{
    struct GenMixed v;
    DECODE(mixed, MIXED, &v);
    CHECK(strcmp(v.code, "h\u00e9") == 0 && sizeof v.code == 5);
    CHECK(strcmp(v.text, "a\"\n") == 0);
    CHECK(v.set.n == 2 && v.set.v[1] == 3 && v.pair[1] == 2);
    CHECK(strcmp(v.named, "Ann") == 0 && sizeof v.named == 32);
    CHECK(v.pattern.n == 1 && strcmp(v.pattern.v[0].v, "abc") == 0);
    CHECK(v.pattern_2.v[0].v.n == 1 && v.pattern_2.v[0].v.v[0] == 4);
    CHECK(v.extra.n == 1 && strcmp(v.extra.v[0].v, "b") == 0);
    ENCODES(mixed, &v, MIXED);
    DECODE_REJECTS(mixed, "{\"s_a\":\"abcd\"}", GEN_ERR_RANGE);
    DECODE_REJECTS(mixed, "{\"a_\":[1,2,3]}", GEN_ERR_RANGE);
}

// A map that skips some members has room for those it keeps.
static void test_inline_map_skips(void)
{
    {
        struct GenSieve v;
        DECODE(sieve, "{\"a\":0,\"x1\":1,\"b\":0,\"x2\":2,\"c\":0}", &v);
        CHECK(v.n == 2 && v.v[1].v == 2);
        ENCODES(sieve, &v, "{\"x1\":1,\"x2\":2}");
    }
    DECODE_REJECTS(sieve, "{\"x1\":1,\"x2\":2,\"x3\":3}", GEN_ERR_RANGE);
}

#define NARROWED                                                               \
    "{\"few\":[1,2],\"positive\":[3],\"tag\":\"xy\",\"number\":5,"    \
    "\"pair\":[1,\"b\"],\"warm\":\"red\",\"nest\":[[[]]]}"

static void test_inline_narrowed(void)
{
    struct GenNarrowed v;
    DECODE(narrowed, NARROWED, &v);
    static_assert(_Generic(v.few.v, int64_t *: 1) && _Generic(v.positive.v, int64_t *: 1));
    static_assert(sizeof v.tag == 8);
    CHECK(v.few.n == 2 && v.positive.v[0] == 3 && strcmp(v.tag, "xy") == 0);
    CHECK(v.number.integer == 5 && strcmp(v.pair._1, "b") == 0 && v.warm == 1);
    CHECK(v.nest.n == 1);
    ENCODES(narrowed, &v, NARROWED);
}

#if SCHEMAC_VALIDATE
static void test_inline_narrowed_checked(void)
{
    DECODE_REJECTS(narrowed, "{\"positive\":[2,0]}", GEN_ERR_SCHEMA);
    DECODE_REJECTS(narrowed, "{\"tag\":\"xyzw\"}", GEN_ERR_SCHEMA);
    DECODE_REJECTS(narrowed, "{\"number\":4}", GEN_ERR_SCHEMA);
    DECODE_REJECTS(narrowed, "{\"warm\":\"blue\"}", GEN_ERR_SCHEMA);
    DECODE_REJECTS(narrowed, "{\"few\":[1,2,3]}", GEN_ERR_RANGE);
    DECODE_REJECTS(narrowed, "{\"nest\":[[[],[]]]}", GEN_ERR_RANGE);
    DECODE_REJECTS(narrowed, "{\"tag\":\"y\"}", GEN_ERR_PATTERN);
}

static bool takes(void (*decode)(const char *), const char *text)
{
    trapped = 1;
    bool ok = setjmp(trap) == 0;
    if (ok) decode(text);
    trapped = 0;
    return ok;
}

static void as_mixed(const char *text) { DECODE(mixed, text, &(struct GenMixed){}); }
static void as_boxed(const char *text) { DECODE(boxed, text, &(struct GenBoxed){}); }

// The decoder that fills the storage and the validator that checks a raw one agree.
static void test_inline_and_raw_agree(void)
{
    static const struct { bool ok; const char *text; } t[] = {
        {true,  MIXED},
        {false, "{\"code\":\"a\"}"},
        {false, "{\"code\":\"abcde\"}"},
        {false, "{\"code\":\"a1\"}"},
        {false, "{\"code\":null}"},
        {false, "{\"text\":\"a\"}"},
        {false, "{\"text\":\"abcd\"}"},
        {false, "{\"text\":\"a\\u0078\"}"},
        {false, "{\"set\":[]}"},
        {false, "{\"set\":[1]}"},
        {false, "{\"set\":[3,3]}"},
        {false, "{\"set\":[1,2,3,4,5]}"},
        {false, "{\"pair\":[1]}"},
        {false, "{\"pair\":[1,1]}"},
        {false, "{\"pair\":[1,2,3]}"},
        {false, "{\"named\":\"Bob\"}"},
        {false, "{\"s_a\":\"abcd\"}"},
        {false, "{\"a_\":[1,2,3]}"},
        {false, "{\"z\":1}"},
    };
    for (size_t i = 0; i < sizeof t / sizeof *t; i++) {
        char box[512];
        snprintf(box, sizeof box, "{\"it\":%s}", t[i].text);
        if (takes(as_mixed, t[i].text) != t[i].ok || takes(as_boxed, box) != t[i].ok)
            fprintf(stderr, "\n  %s", t[i].text);
        CHECK(takes(as_mixed, t[i].text) == t[i].ok);
        CHECK(takes(as_boxed, box) == t[i].ok);
    }
    DECODE_REJECTS(entity, ENTITY(",\"scores\":[]"), GEN_ERR_RANGE);
}
#endif

// --- narrow formats ----------------------------------------------------------

static void test_widths(void)
{
    struct GenWidths v;
    static_assert(sizeof v.i8 == 1 && sizeof v.i16 == 2 && sizeof v.u8 == 1 &&
                  sizeof v.u16 == 2 && sizeof *v.bytes.v == 1);
    static_assert(_Generic(v.ratio, double: 1, default: 0) &&
                  _Generic(v.score, double: 1, default: 0) &&
                  _Generic(v.total, double: 1, default: 0));
    static_assert((typeof(v.i8))-1 < 0 && (typeof(v.i16))-1 < 0 &&
                  (typeof(v.u8))-1 > 0 && (typeof(v.u16))-1 > 0);

    const char *low  = "{\"i8\":-128,\"i16\":-32768,\"u8\":0,\"u16\":0}";
    const char *high = "{\"i8\":127,\"i16\":32767,\"u8\":255,\"u16\":65535,"
                       "\"volume\":100,\"bytes\":[0,128,255]}";
    DECODE(widths, low, &v);
    CHECK(v.i8 == INT8_MIN && v.i16 == INT16_MIN && v.u8 == 0 && v.u16 == 0);
    ENCODES(widths, &v, low);
    DECODE(widths, high, &v);
    CHECK(v.i8 == INT8_MAX && v.i16 == INT16_MAX);
    CHECK(v.u8 == UINT8_MAX && v.u16 == UINT16_MAX && v.bytes.v[2] == 255);
    ENCODES(widths, &v, high);

    const char *reals = "{\"score\":2.5,\"total\":-1e+30}";
    DECODE(widths, reals, &v);
    CHECK(v.score == 2.5 && v.total == -1e30);
    ENCODES(widths, &v, reals);

#if SCHEMAC_VALIDATE
    REJECTS(DECODE(widths, "{\"i8\":128}", &v),      GEN_ERR_RANGE);
    REJECTS(DECODE(widths, "{\"i8\":-129}", &v),     GEN_ERR_RANGE);
    REJECTS(DECODE(widths, "{\"i16\":32768}", &v),   GEN_ERR_RANGE);
    REJECTS(DECODE(widths, "{\"i16\":-32769}", &v),  GEN_ERR_RANGE);
    REJECTS(DECODE(widths, "{\"u8\":256}", &v),      GEN_ERR_RANGE);
    REJECTS(DECODE(widths, "{\"u16\":65536}", &v),   GEN_ERR_RANGE);
    REJECTS(DECODE(widths, "{\"volume\":101}", &v),  GEN_ERR_RANGE);
    REJECTS(DECODE(widths, "{\"bytes\":[256]}", &v), GEN_ERR_RANGE);
#else
    DECODE(widths, "{\"i8\":129,\"u8\":257,\"u16\":65537}", &v); // clamped
    CHECK(v.i8 == 127 && v.u8 == 255 && v.u16 == 65535);
#endif
}

// --- schemac-identifier ------------------------------------------------------

static void test_identifier(void)
{
    // Member identifiers do not split types.
    struct GenNamed v;
    static_assert(_Generic(v.start, typeof(v.stop): 1, default: 0));

    const char *text =
        "{\"class\":\"c\",\"aria-label\":\"l\",\"from\":{\"line\":1},\"to\":{\"line\":2},"
        "\"size\":[3,4],\"steps\":[{\"by\":5}],\"where\":{\"x\":6,\"y\":7}}";
    DECODE(named, text, &v);
    CHECK(strcmp(v.className, "c") == 0 && strcmp(v.label, "l") == 0);
    CHECK(v.start.line == 1 && v.stop.line == 2);
    CHECK(v.size.width == 3 && v.size.height == 4);
    struct GenStep *step = v.steps.v;
    CHECK(step->by == 5);
    struct GenVec2 at = v.where.atPoint;
    CHECK(v.where.kind == GEN_NAMED_WHERE_AT_POINT && at.x == 6 && at.y == 7);
    ENCODES(named, &v, text);

    DECODE(named, "{\"where\":\"here\"}", &v);
    CHECK(v.where.kind == GEN_NAMED_WHERE_AT_LABEL);
    CHECK(strcmp(v.where.atLabel, "here") == 0);
    ENCODES(named, &v, "{\"where\":\"here\"}");

    DECODE(vec2, "{\"x\":1,\"y\":2}", &at);
    CHECK(at.y == 2);
}

// --- schemac-indirect --------------------------------------------------------

static void test_indirect(void)
{
    struct GenPointers v;
    const char *text = "{\"need\":{\"x\":1,\"y\":2},\"may\":{\"x\":3,\"y\":4},"
                       "\"held\":{\"x\":5,\"y\":6},\"null\":{\"x\":7,\"y\":8},"
                       "\"any\":{\"x\":9,\"y\":0}}";
    DECODE(pointers, text, &v);
    CHECK(v.need->y == 2 && v.may->y == 4 && v.held.y == 6);
    CHECK(v.null->y == 8 && v.any.vec2->x == 9);
    CHECK((char *)v.need >= data_mem && (char *)v.need < data.beg);
    ENCODES(pointers, &v, text);

    text = "{\"need\":{\"x\":1,\"y\":2},\"null\":null}";
    DECODE(pointers, text, &v);
    CHECK(!v.may && !v.null && v.is_null.null);
    ENCODES(pointers, &v, text);

    v.need = nullptr;
    REJECTS(gen_encode_pointers(out, sizeof out, &v), GEN_ERR_MISSING);
    struct GenPointers_Any any = {.kind = GEN_POINTERS_ANY_VEC2};
    v = (struct GenPointers){.need = &(struct GenVec2){1, 2}, .any = any,
                                 .has.any = true};
    REJECTS(gen_encode_pointers(out, sizeof out, &v), GEN_ERR_MISSING);

    // Choose the pointer in a cycle.
    struct GenBefore b;
    static_assert(_Generic(b.after, struct GenAfter: 1, default: 0) &&
                  _Generic(b.after.before, struct GenBefore *: 1, default: 0));
    text = "{\"after\":{\"before\":{\"id\":3}}}";
    DECODE(before, text, &b);
    CHECK(b.after.before->id == 3 && !b.after.before->has.after);
    ENCODES(before, &b, text);
}

// --- schemac-apply-default ---------------------------------------------------

#define TITLE "a \\\"b\\\"\\n\u00e9"

static void test_apply_default(void)
{
    struct GenDefaults v;
    static_assert(sizeof v.has == 1);
    DECODE(defaults, "{}", &v);
    CHECK(v.visible && v.count == -3 && v.least == INT64_MIN && v.most == UINT64_MAX);
    CHECK(v.scale == 1 && v.ratio == 0.25f);
    CHECK(strcmp(v.title, "a \"b\"\n\u00e9") == 0 && v.unit == GEN_DEFAULTS_UNIT_EM);
    CHECK(v.is_null.limit && !v.is_null.wrap && v.wrap == 80);
    CHECK(strcmp(v.short_, "seven!!") == 0);
    CHECK(!v.has.plain);

    // Applied defaults are always encoded.
    const char *all =
        "{\"visible\":true,\"count\":-3,\"least\":-9223372036854775808,"
        "\"most\":18446744073709551615,\"scale\":1,\"ratio\":0.25,"
        "\"title\":\"" TITLE "\",\"unit\":\"em\",\"limit\":null,\"wrap\":80,"
        "\"short\":\"seven!!\"}";
    ENCODES(defaults, &v, all);
    DECODE(defaults, all, &v);
    ENCODES(defaults, &v, all);

    const char *other =
        "{\"visible\":false,\"count\":0,\"least\":1,\"most\":0,\"scale\":0.5,"
        "\"ratio\":0,\"title\":\"\",\"unit\":\"px\",\"limit\":0,\"wrap\":null,"
        "\"short\":\"\",\"plain\":5}";
    DECODE(defaults, other, &v);
    CHECK(!v.is_null.limit && v.is_null.wrap && !v.visible && !*v.short_);
    ENCODES(defaults, &v, other);

    v.title = nullptr;
    REJECTS(gen_encode_defaults(out, sizeof out, &v), GEN_ERR_MISSING);
}

// --- schemac-discard ---------------------------------------------------------

// A hook reads the object around it, not one decoded before it.
static void test_hook_reads_siblings(void)
{
    struct GenHooked v;
    DECODE(hooked, "{\"kids\":[{\"sides\":[{\"v\":1}],\"right\":false}],"
                   "\"sides\":[{\"v\":2},{\"v\":3}],\"right\":true}", &v);
    CHECK(v.kids.v[0].sides.v[0].kind == GEN_SIDE_LEFT);
    CHECK(v.sides.v[0].kind == GEN_SIDE_RIGHT);
    CHECK(v.sides.v[1].kind == GEN_SIDE_RIGHT);
}

static void test_discard(void)
{
    struct GenDiscards v = {.has = {.a = true, .z = true}, .a = 1, .z = 2};
    static_assert(sizeof v == 3 * sizeof(int64_t) && sizeof v.has == 1);
    static_assert(offsetof(struct GenDiscards, has) == 16);

    const char *text =
        "{\"a_text\":\"\\u0041\",\"a_null\":null,\"a\":1,\"a_number\":9,"
        "\"a_const\":\"k\",\"a_list\":[{\"of\":\"x\"},{\"of\":2},{}],"
        "\"any\":[1,{\"b\":2}],\"itself\":{\"a_number\":3,\"itself\":{}},\"z\":2}";
    v = (struct GenDiscards){};
    DECODE(discards, text, &v);
    CHECK(v.a == 1 && v.z == 2 && data.beg == data_mem);
    ENCODES(discards, &v, "{\"a\":1,\"z\":2}");
    DECODE(discards, "{\"a_null\":4}", &v);
    ENCODES(discards, &v, "{}");

#if SCHEMAC_VALIDATE
    // A format bounds what its type holds, and nothing holds these.
    DECODE(discards, "{\"widths\":{\"i8\":128,\"i16\":-32769,\"u8\":-1,\"u16\":65536}}", &v);
    REJECTS(DECODE(discards, "{\"widths\":{\"i8\":1.5}}", &v), GEN_ERR_SCHEMA);
    REJECTS(DECODE(discards, "{\"a_text\":1}", &v), GEN_ERR_SCHEMA);
    REJECTS(DECODE(discards, "{\"a_text\":\"\\ud800\"}", &v), GEN_ERR_UTF8);
    REJECTS(DECODE(discards, "{\"a_number\":10}", &v), GEN_ERR_SCHEMA);
    REJECTS(DECODE(discards, "{\"a_const\":\"j\"}", &v), GEN_ERR_SCHEMA);
    REJECTS(DECODE(discards, "{\"a_list\":[{\"of\":true}]}", &v), GEN_ERR_SCHEMA);
    REJECTS(DECODE(discards, "{\"itself\":{\"itself\":{\"a_number\":10}}}", &v),
            GEN_ERR_SCHEMA);
    REJECTS(DECODE(discards, "{\"a_number\":1,\"a_number\":1}", &v),
            GEN_ERR_DUPLICATE);
#else
    DECODE(discards, "{\"a_number\":10,\"a_text\":[true],\"z\":3}", &v);
    CHECK(v.z == 3);
#endif

    // Raw objects keep discarded members.
    struct GenOpenDiscards k;
    text = "{\"a\":1,\"b\":\"\\u0041\",\"c\":[]}";
    DECODE(open_discards, text, &k);
    CHECK(k.has.a && k.a == 1);
    k.a = 7;
    ENCODES(open_discards, &k, "{\"a\":7,\"b\":\"\\u0041\",\"c\":[]}");

    // Even if a pattern matches the key.
    struct GenSorted s;
    text = "{\"x-a\":\"y\",\"x-b\":1,\"c\":2}";
    DECODE(sorted, text, &s);
    CHECK(s.pattern.n == 1);
    ENCODES(sorted, &s, "{\"x-b\":1,\"x-a\":\"y\",\"c\":2}");

    // A struct with nothing left to store disappears.
    struct GenNothing n;
    static_assert(sizeof n == sizeof n.extra);
    DECODE(nothing, "{\"in\":{\"b\":1},\"x\":2}", &n);
    ENCODES(nothing, &n, "{\"in\":{},\"x\":2}");
#if SCHEMAC_VALIDATE
    REJECTS(DECODE(nothing, "{\"in\":{\"b\":\"\"}}", &n), GEN_ERR_SCHEMA);
#endif
}

int main(void)
{
    test_typed_extras();
    test_bounds_and_widths();
    test_absent_null_and_value();
    test_null_is_a_branch();
    test_null_everywhere();
    test_tuple();
    test_pinned_members();
    test_tag_only_branch();
    test_recursion_is_bounded();

    test_hostile_schema_text();
    test_hostile_enum_nul_round_trips();
    test_enum_zero_is_unset();

    test_pattern_properties();
    test_property_names();
    test_object_counts_and_dependencies();
    test_rules_over_undeclared_names();

    test_scalar_bounds();
    test_byte_pattern();
    test_numeric_and_boolean_enums();
    test_unique_items();
    test_compound_const_and_mixed_enum();

    test_conditional_members_are_optional();
    test_conditions();
    test_negation();
    test_typeless();
    test_composition();
    test_deep_validation();

    test_closed_declared();
    test_lengths_skips_lookalikes();
    test_open_skips_lookalikes();
    test_bag_keeps_lookalikes();
    test_routes_keep_lookalikes();
    test_integers_by_value();
    test_short_prefix();
    test_enum_values_alike_for_long();
#if SCHEMAC_VALIDATE
    test_closed_rejects_lookalikes();
    test_nested_tag_is_absent();
#else
    test_the_last_duplicate_wins();
#endif

    test_branches_alike();
    test_alike_all_the_way_down();

    test_inline_round_trip();
    test_inline_absent();
    test_capacity_is_bytes();
    test_base64();
    test_inline_overflow();
    test_inline_exact();
    test_inline_encode_overflow();
    test_inline_nested();
    test_decoding_leaves_a_kept_object_alone();
    test_inline_keywords();
    test_inline_map_skips();
    test_inline_narrowed();
#if SCHEMAC_VALIDATE
    test_inline_narrowed_checked();
    test_inline_and_raw_agree();
#endif

    test_hook_reads_siblings();
    test_discard();
    test_apply_default();
    test_indirect();
    test_widths();
    test_identifier();

    return check_report();
}
