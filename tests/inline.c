// Values stored in place, as spans and raw, validated and trusted. Capacity is
// checked in both: past it is past the end of the struct.
#define IN_IMPLEMENTATION
#include "in.h"

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "check.h"

static jmp_buf    trap;
static int        trapped;
static enum InErr last_err;
static const char *last_at;

static void fail(const char *what, enum InErr err)
{
    last_err = err;
    if (trapped) longjmp(trap, 1);
    fprintf(stderr, "\n  unexpected failure, err=%d: %s", (int)err, what);
    abort();
}

void schemac_in_fail_hook(const char *at, enum InErr err)
{
    last_at = at;
    fail("decoding", err);
    abort();
}

void schemac_in_enc_fail_hook(const char *what, enum InErr err)
{
    fail(what, err);
    abort();
}

static char perm_mem[1 << 16], scratch_mem[1 << 16];
static char buf[4096], out[4096];

#define LOAD(text)                                                             \
    struct Arena perm = arena(perm_mem, sizeof perm_mem);                      \
    struct Arena scratch = arena(scratch_mem, sizeof scratch_mem);             \
    size_t  len     = strlen(text);                                            \
    memcpy(buf, (text), len)

#define REJECTS(stmt, err)                                                     \
    do {                                                                       \
        checks++;                                                              \
        trapped = 1;                                                           \
        if (setjmp(trap) == 0) { stmt; failures++;                             \
            fprintf(stderr, "\n  %s:%d: accepted: %s", __FILE__, __LINE__, #stmt); } \
        else CHECK(last_err == (err));                                         \
        trapped = 0;                                                           \
    } while (0)

#define DECODE_REJECTS(kind, text, err)                                        \
    do {                                                                       \
        LOAD(text);                                                            \
        REJECTS(in_decode_##kind(buf, len, &perm, &scratch, &(kind##_t){}), err); \
    } while (0)

typedef struct InEntity entity_t;
typedef struct InHeld   held_t;
typedef struct InLabels labels_t;
typedef struct InTree   tree_t;
typedef struct InEither either_t;
typedef struct InKept   kept_t;
typedef struct InMixed  mixed_t;
typedef struct InSieve  sieve_t;

#define ENCODES(kind, v, text)                                                 \
    do {                                                                       \
        size_t n = in_encode_##kind((v), out, sizeof out);                     \
        CHECK(n == strlen(text) && memcmp(out, (text), n) == 0);               \
    } while (0)

// --- layout ------------------------------------------------------------------

#define IS(member, type) _Generic(&((struct InEntity *)0)->member, typeof(type) *: 1, default: 0)

static_assert(sizeof((struct InEntity){}.name) == 32);
static_assert(sizeof((struct InEntity){}.nick) == 41);
static_assert(sizeof((struct InEntity){}.initials) == 4);
static_assert(sizeof((struct InEntity){}.note) == 5);
static_assert(sizeof((struct InEntity){}.digest.v) == 6);
static_assert(sizeof((struct InEntity){}.sha256.v) == 32);
static_assert(sizeof((struct InEntity){}.unpadded.v) == 7);
static_assert(IS(title, const char *) && IS(heapTag, const char *));
static_assert(IS(position, float[3]) && IS(basis, int64_t[2][3]));
static_assert(IS(velocity, struct InVec3) && IS(allIds, struct InIds));
static_assert(IS(scores.n, uint8_t) && IS(byteful.n, uint8_t) && IS(wide.n, uint16_t));
static_assert(IS(words.v, char (*)[8]) && IS(path.v, int64_t (*)[2]));
static_assert(IS(kids.v[0], struct InEntity *));

// --- in place ----------------------------------------------------------------

#define ENTITY(rest) "{\"name\":\"n\",\"position\":[1,2,3]" rest "}"

static void test_round_trip(void)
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
    LOAD(text);
    struct InEntity v;
    in_decode_entity(buf, len, &perm, &scratch, &v);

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

static void test_absent(void)
{
    LOAD(ENTITY(",\"note\":null"));
    struct InEntity v;
    in_decode_entity(buf, len, &perm, &scratch, &v);
    CHECK(!v.has.nick && !v.has.velocity && !v.has.scores && !v.has.digest);
    CHECK(!v.title && !v.allIds.v && !v.words.v);
    CHECK(v.has.note && v.is_null.note);
    ENCODES(entity, &v, "{\"name\":\"n\",\"note\":null,\"position\":[1,2,3]}");
}

// Bytes are counted, not characters, and after unescaping.
static void test_capacity_is_bytes(void)
{
    LOAD(ENTITY(",\"initials\":\"\\u00e9a\""));
    struct InEntity v;
    in_decode_entity(buf, len, &perm, &scratch, &v);
    CHECK(strcmp(v.initials, "\xc3\xa9" "a") == 0);
    DECODE_REJECTS(entity, ENTITY(",\"initials\":\"\\u00e9\\u00e9\""), IN_ERR_RANGE);
}

// Forty-four characters are 32 bytes with one '=', or up to 33 without.
static void test_base64(void)
{
#define A40 "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
    LOAD(ENTITY(",\"sha256\":\"" A40 "AAE=\",\"unpadded\":\"AAECAwQFBg\""));
    struct InEntity v;
    in_decode_entity(buf, len, &perm, &scratch, &v);
    CHECK(v.sha256.n == 32 && v.sha256.v[31] == 1);
    CHECK(v.unpadded.n == 7 && memcmp(v.unpadded.v, "\0\1\2\3\4\5\6", 7) == 0);
    ENCODES(entity, &v, ENTITY(",\"sha256\":\"" A40 "AAE=\","
                               "\"unpadded\":\"AAECAwQFBg==\""));
    DECODE_REJECTS(entity, ENTITY(",\"sha256\":\"" A40 "AAAA\""), IN_ERR_RANGE);
}

static void test_overflow(void)
{
    DECODE_REJECTS(entity, "{\"name\":\"01234567890123456789012345678901\"}",
                   IN_ERR_RANGE);
    DECODE_REJECTS(entity, ENTITY(",\"initials\":\"abcd\""), IN_ERR_RANGE);
    DECODE_REJECTS(entity, ENTITY(",\"note\":\"abcde\""), IN_ERR_RANGE);
    DECODE_REJECTS(entity, ENTITY(",\"words\":[\"12345678\"]"), IN_ERR_RANGE);
    DECODE_REJECTS(entity, ENTITY(",\"ids\":[1,2,3]"), IN_ERR_RANGE);
    DECODE_REJECTS(entity, ENTITY(",\"scores\":[1,2,3,4,5]"), IN_ERR_RANGE);
    DECODE_REJECTS(entity, ENTITY(",\"digest\":\"AAECAwQFBgcI\""), IN_ERR_RANGE);
    DECODE_REJECTS(entity, ENTITY(",\"stats\":{\"a\":1,\"b\":2,\"c\":3}"),
                   IN_ERR_RANGE);
    DECODE_REJECTS(labels, "{\"a\":\"12345678\"}", IN_ERR_RANGE);
}

static void test_exact(void)
{
    DECODE_REJECTS(entity, "{\"position\":[1,2]}", IN_ERR_RANGE);
    DECODE_REJECTS(entity, "{\"position\":[1,2,3,4]}", IN_ERR_RANGE);
    DECODE_REJECTS(entity, "{\"position\":[]}", IN_ERR_RANGE);
    DECODE_REJECTS(entity, ENTITY(",\"velocity\":[1,2]"), IN_ERR_RANGE);
    DECODE_REJECTS(entity, ENTITY(",\"basis\":[[1,2,3],[4,5]]"), IN_ERR_RANGE);
    DECODE_REJECTS(entity, ENTITY(",\"path\":[[1,2,3]]"), IN_ERR_RANGE);
}

static void test_encode_overflow(void)
{
    struct InEntity v = {.name = "n", .has.nick = true};
    memset(v.nick, 'x', sizeof v.nick);
    REJECTS(in_encode_entity(&v, out, sizeof out), IN_ERR_RANGE);

    v = (struct InEntity){.name = "n", .has.ids = true, .ids.n = 3};
    REJECTS(in_encode_entity(&v, out, sizeof out), IN_ERR_RANGE);

    v = (struct InEntity){.name = "n", .has.digest = true, .digest.n = 7};
    REJECTS(in_encode_entity(&v, out, sizeof out), IN_ERR_RANGE);

    v = (struct InEntity){.name = "n", .has.stats = true, .stats.n = 3};
    REJECTS(in_encode_entity(&v, out, sizeof out), IN_ERR_RANGE);
}

static void test_recursion_union_map(void)
{
    {
        LOAD("{\"both\":[{\"both\":[{},{}]},{}]}");
        struct InTree v;
        in_decode_tree(buf, len, &perm, &scratch, &v);
        CHECK(v.has.both && v.both[0]->has.both && !v.both[1]->has.both);
        ENCODES(tree, &v, "{\"both\":[{\"both\":[{},{}]},{}]}");
    }
    {
        LOAD("[3,4]");
        struct InEither v;
        in_decode_either(buf, len, &perm, &scratch, &v);
        CHECK(v.kind == IN_EITHER_ARRAY && v.array[1] == 4);
        ENCODES(either, &v, "[3,4]");
    }
    {
        LOAD("{\"a\":\"1234567\"}");
        struct InLabels v;
        in_decode_labels(buf, len, &perm, &scratch, &v);
        CHECK(v.n == 1 && strcmp(v.v[0].v, "1234567") == 0);
        ENCODES(labels, &v, "{\"a\":\"1234567\"}");
    }
    DECODE_REJECTS(either, "\"123456\"", IN_ERR_RANGE);
}

// --- spans and raw -----------------------------------------------------------

static void test_span(void)
{
    static const char text[] =
        "{\"text\":\"a\\u0000b\\\\u0000\",\"maybe\":null,\"name\":\"\\u0000\","
        "\"plain\":\"p\\u0000\"}";
    LOAD(text);
    struct InHeld v;
    in_decode_held(buf, len, &perm, &scratch, &v);
    CHECK(v.text.n == 9 && memcmp(v.text.p, "a\0b\\u0000", 10) == 0);
    CHECK(!v.maybe.p && v.is_null.maybe);
    CHECK(v.name.n == 1 && memcmp(v.name.p, "\0", 2) == 0);
    CHECK(strcmp(v.plain, "p\\u0000") == 0);
    ENCODES(held, &v, text);
}

static void test_span_absent_empty(void)
{
    LOAD("{\"text\":\"\"}");
    struct InHeld v;
    in_decode_held(buf, len, &perm, &scratch, &v);
    CHECK(v.text.p && v.text.n == 0 && !v.name.p);
    ENCODES(held, &v, "{\"text\":\"\"}");
}

// Encoding a raw value drops the space around its tokens, and nothing else.
#define RAWS "{\"body\":{\"x\": 1, \"label\":\"\\u0041\"},\"point\":{\"x\":2}," \
             "\"bodies\":[{\"x\":3},{\"x\" : 4}],\"few\":[\"\\n\"],"             \
             "\"later\":{\"later\":{}},\"either\":\"abc\","                    \
             "\"shape\":{\"at\":{\"x\":5},\"kind\":\"dot\"}}"

static void test_raw(void)
{
    LOAD(RAWS);
    struct InHeld v;
    in_decode_held(buf, len, &perm, &scratch, &v);
    static const char raw[] = "{\"x\": 1, \"label\":\"\\u0041\"}";
    CHECK(v.body.n == strlen(raw) && memcmp(v.body.p, raw, v.body.n) == 0);
    CHECK(v.point.x == 2 && v.bodies.n == 2 && v.bodies.v[1].n == 9);
    CHECK(v.shape.kind == IN_SHAPE_DOT);
    ENCODES(held, &v, "{\"body\":{\"x\":1,\"label\":\"\\u0041\"},\"point\":{\"x\":2},"
                      "\"bodies\":[{\"x\":3},{\"x\":4}],\"few\":[\"\\n\"],"
                      "\"later\":{\"later\":{}},\"either\":\"abc\","
                      "\"shape\":{\"at\":{\"x\":5},\"kind\":\"dot\"}}");

    // What was kept decodes later, through the type it names.
    struct InLater later;
    in_decode_later((char *)v.later.p, v.later.n, &perm, &scratch, &later);
    CHECK(later.later.n == 2 && memcmp(later.later.p, "{}", 2) == 0);
}

// Within a preserved object the input stays as it was, whatever is decoded.
static void test_kept(void)
{
    static const char text[] =
        "{\"name\":\"\\u0041\",\"text\":\"\\t\\u0000\",\"body\":{\"x\":1},"
        "\"t_1\":\"\\u0041\",\"z\":0}";
    LOAD(text);
    struct InKept v;
    in_decode_kept(buf, len, &perm, &scratch, &v);
    CHECK(strcmp(v.name, "A") == 0);
    CHECK(v.text.n == 2 && memcmp(v.text.p, "\t\0", 3) == 0);
    CHECK(v.pattern.n == 1 && strcmp(v.pattern.v[0].v, "A") == 0);
    CHECK(memcmp(buf, text, len) == 0);
    ENCODES(kept, &v, "{\"name\":\"A\",\"text\":\"\\t\\u0000\",\"body\":{\"x\":1},"
                      "\"t_1\":\"A\",\"z\":0}");
}

// Storage changes where a value goes, not what its schema asks of it.
#define MIXED "{\"code\":\"h\u00e9\",\"text\":\"a\\\"\\n\",\"set\":[1,3],"        \
              "\"pair\":[1,2],\"named\":\"Ann\",\"picked\":{\"k\":\"a\",\"n\":1},"  \
              "\"sealed\":{\"k\":\"b\",\"n\":1},\"s_a\":\"abc\",\"a_\":[4],"      \
              "\"z\":\"\\u0000\"}"

static void test_mixed(void)
{
    LOAD(MIXED);
    struct InMixed v;
    in_decode_mixed(buf, len, &perm, &scratch, &v);
    CHECK(strcmp(v.code, "h\u00e9") == 0 && sizeof v.code == 5);
    CHECK(v.text.n == 3 && memcmp(v.text.p, "a\"\n", 4) == 0);
    CHECK(v.set.n == 2 && v.set.v[1] == 3 && v.pair[1] == 2);
    CHECK(strcmp(v.named, "Ann") == 0 && sizeof v.named == 32);
    CHECK(v.picked.n == 15 && v.sealed.n == 15);
    CHECK(v.pattern.n == 1 && strcmp(v.pattern.v[0].v, "abc") == 0);
    CHECK(v.pattern_2.v[0].v.n == 1 && v.pattern_2.v[0].v.v[0] == 4);
    CHECK(v.extra.n == 1 && v.extra.v[0].v.n == 1);
    ENCODES(mixed, &v, MIXED);
    DECODE_REJECTS(mixed, "{\"s_a\":\"abcd\"}", IN_ERR_RANGE);
    DECODE_REJECTS(mixed, "{\"a_\":[1,2,3]}", IN_ERR_RANGE);
}

// A map that skips some members has room for those it keeps.
static void test_sieve(void)
{
    {
        LOAD("{\"a\":0,\"x1\":1,\"b\":0,\"x2\":2,\"c\":0}");
        struct InSieve v;
        in_decode_sieve(buf, len, &perm, &scratch, &v);
        CHECK(v.n == 2 && v.v[1].v == 2);
        ENCODES(sieve, &v, "{\"x1\":1,\"x2\":2}");
    }
    DECODE_REJECTS(sieve, "{\"x1\":1,\"x2\":2,\"x3\":3}", IN_ERR_RANGE);
}

#if SCHEMAC_VALIDATE
// What is kept raw fails where it starts in the input.
#define RAW_REJECTS(kind, text, value)                                         \
    do {                                                                       \
        DECODE_REJECTS(kind, text, IN_ERR_SCHEMA);                             \
        CHECK(last_at == buf + (strstr(text, value) - (text)));                \
    } while (0)

static void test_raw_checked(void)
{
    RAW_REJECTS(held, "{\"body\":{\"label\":\"l\"}}", "{\"label");
    RAW_REJECTS(held, "{\"body\": {\"x\":1,\"y\":2}}", "{\"x");
    RAW_REJECTS(held, "{\"bodies\":[{\"x\":1},{}]}", "{}");
    RAW_REJECTS(held, "{\"few\":[\"a\",\"b\",\"c\"]}", "[");
    RAW_REJECTS(held, "{\"later\":{\"later\":{\"no\":1}}}", "{\"later\":{\"no");
    RAW_REJECTS(held, "{\"shape\":{\"kind\":\"dot\",\"at\":{}}}", "{\"kind");
    RAW_REJECTS(held, "{\"either\":1}", "1");
    RAW_REJECTS(kept, "{\"body\":{}}", "{}");
    DECODE_REJECTS(entity, ENTITY(",\"scores\":[]"), IN_ERR_RANGE);
}

// A span holds a NUL as the one character it is.
static void test_span_bounds(void)
{
    {
        LOAD("{\"text\":\"\\u0000\\u0000\\u0000\"}");
        struct InMixed v;
        in_decode_mixed(buf, len, &perm, &scratch, &v);
        CHECK(v.text.n == 3);
    }
    DECODE_REJECTS(mixed, "{\"text\":\"\\u0000\"}", IN_ERR_RANGE);
    DECODE_REJECTS(mixed, "{\"text\":\"ax\"}", IN_ERR_PATTERN);
}

static bool takes(void (*decode)(size_t len, struct Arena *, struct Arena *),
                  const char *text)
{
    LOAD(text);
    trapped = 1;
    bool ok = setjmp(trap) == 0;
    if (ok) decode(len, &perm, &scratch);
    trapped = 0;
    return ok;
}

static void as_mixed(size_t len, struct Arena *perm, struct Arena *scratch)
{
    in_decode_mixed(buf, len, perm, scratch, &(struct InMixed){});
}

static void as_boxed(size_t len, struct Arena *perm, struct Arena *scratch)
{
    in_decode_boxed(buf, len, perm, scratch, &(struct InBoxed){});
}

// The decoder that fills the storage and the validator of a raw copy agree.
static void test_agreement(void)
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
        {false, "{\"set\":[1]}"},
        {false, "{\"set\":[3,3]}"},
        {false, "{\"set\":[1,2,3,4,5]}"},
        {false, "{\"pair\":[1]}"},
        {false, "{\"pair\":[1,1]}"},
        {false, "{\"pair\":[1,2,3]}"},
        {false, "{\"named\":\"Bob\"}"},
        {true,  "{\"picked\":{\"k\":\"b\"}}"},
        {false, "{\"picked\":{\"k\":\"a\"}}"},
        {true,  "{\"sealed\":{\"k\":\"b\"}}"},
        {false, "{\"sealed\":{\"k\":\"b\",\"m\":1}}"},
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
}
#else
static void test_raw_trusted(void)
{
    LOAD("{\"body\":{\"y\":[true]}}");
    struct InHeld v;
    in_decode_held(buf, len, &perm, &scratch, &v);
    CHECK(v.body.n == 12);
}
#endif

int main(void)
{
    test_round_trip();
    test_absent();
    test_capacity_is_bytes();
    test_base64();
    test_overflow();
    test_exact();
    test_encode_overflow();
    test_recursion_union_map();
    test_span();
    test_span_absent_empty();
    test_raw();
    test_kept();
    test_mixed();
    test_sieve();
#if SCHEMAC_VALIDATE
    test_raw_checked();
    test_span_bounds();
    test_agreement();
#else
    test_raw_trusted();
#endif
    return check_report();
}
