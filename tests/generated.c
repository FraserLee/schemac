// What a caller sees of a header: the C types, the arenas, the encoder's buffer, and the
// options. The rows in EXPECT cover which documents a schema takes. Built three times:
// validated, trusted with SCHEMAC_PRETTY, and as C++17.
#define SCHEMAC_DEFAULTS // for the heap arenas, not the hooks
#include "api.h"
#undef SCHEMAC_DEFAULTS

#define API_CHOOSE_REPLY(span, d)                                              \
    (api_member(d, "whole", 5).n == strlen("true") ? API_REPLY_REPLY_ALT : API_REPLY_REPLY_ALT_2)
#define API_IMPLEMENTATION
#include "api.h"

#include <setjmp.h>
#include <stdlib.h>

#include "check.h"

static jmp_buf     trap;
static enum ApiErr err;
static const char *err_what;

static char         mem[1 << 20], out[4096], *buf;
static size_t       len;
static struct Arena data, scratch;

void schemac_api_fail_hook(const char *at, enum ApiErr e)
{
    (void)at;
    err = e;
    longjmp(trap, 1);
}

void schemac_api_enc_fail_hook(const char *what, enum ApiErr e)
{
    err      = e;
    err_what = what;
    longjmp(trap, 1);
}

// Copy text to an allocation of its own, so that ASan sees a read past the NUL.
static void load(const char *text, size_t n)
{
    free(buf);
    buf     = (char *)memcpy(malloc(n + 1), text, n);
    buf[n]  = '\0';
    len     = n;
    data    = arena(mem, sizeof mem / 2);
    scratch = arena(mem + sizeof mem / 2, sizeof mem / 2);
}

// Undo SCHEMAC_PRETTY. No text here has a space of its own.
static bool wrote(size_t n, const char *want)
{
    if (strlen(out) != n) return false;
    char *w = out;
    for (char *r = out; *r; r++)
        if (*r != ' ' && *r != '\n') *w++ = *r;
    *w = 0;
    return strcmp(out, want) == 0;
}

#define DECODE(name, text, v)                                                  \
    (load(text, strlen(text)), api_decode_##name(buf, &data, &scratch, v))
#define ENCODES(name, v, text) CHECK(wrote(api_encode_##name(out, sizeof out, v), text))
#define FAILS(stmt, e)                                                         \
    do {                                                                       \
        if (setjmp(trap) == 0) { stmt; CHECK(!"it took " #stmt); }             \
        else CHECK(err == e);                                                  \
        if (setjmp(trap)) abort();                                             \
    } while (0)

#define ENTITY                                                                 \
    "{\"name\":\"0123456789012345678901234567890\",\"nick\":\"\","               \
    "\"position\":[1,-2.5,3],\"scores\":[7,8],\"wide\":[true],\"digest\":\"AAECAwQF\"," \
    "\"stats\":{\"a\":1,\"b\\n\":2},\"kids\":[{\"name\":\"kid\",\"position\":[0,0,0]}]," \
    "\"tone\":\"cold\",\"slug\":\"abc\",\"label\":\"\\u00e9t\\u00e9\"}"

static void test_values(void)
{
    struct ApiEntity v;
    DECODE(entity, ENTITY, &v);
    CHECK(sizeof v.name == 32 && sizeof v.nick == 4 && sizeof v.position == 12);
    CHECK(sizeof v.scores.n == 1 && sizeof v.wide.n == 2 && sizeof v.digest.v == 6);
    CHECK(strlen(v.name) == 31 && v.has.nick && !v.nick[0]);
    CHECK(v.position[1] == -2.5f && v.scores.n == 2 && v.scores.v[1] == 8);
    CHECK(v.digest.n == 6 && memcmp(v.digest.v, "\0\1\2\3\4\5", 6) == 0);
    CHECK(v.stats.n == 2 && strcmp(v.stats.v[1].k, "b\n") == 0 && v.stats.v[1].v == 2);
    CHECK(v.kids.n == 1 && strcmp(v.kids.v[0].name, "kid") == 0 && !v.kids.v[0].has.nick);
    CHECK(v.tone == API_ENTITY_TONE_COLD && strcmp(v.label, "\xc3\xa9t\xc3\xa9") == 0);
    ENCODES(entity, &v, "{\"name\":\"0123456789012345678901234567890\",\"nick\":\"\","
            "\"position\":[1,-2.5,3],\"scores\":[7,8],\"wide\":[true],\"digest\":\"AAECAwQF\","
            "\"stats\":{\"a\":1,\"b\\n\":2},\"kids\":[{\"name\":\"kid\",\"position\":[0,0,0]}],"
            "\"tone\":\"cold\",\"slug\":\"abc\",\"label\":\"\xc3\xa9t\xc3\xa9\"}");

    struct ApiWidths w;
    DECODE(widths, "{\"i8\":-128,\"u16\":65535,\"u32\":4294967295,\"gone\":1}", &w);
    CHECK(sizeof w.i8 == 1 && sizeof w.u16 == 2 && sizeof w.u32 == 4 && sizeof w <= 12);
    CHECK(w.i8 == -128 && w.u16 == 65535 && w.u32 == UINT32_MAX);
    CHECK(data.beg == mem);
}

static void test_unions(void)
{
    struct ApiMessage m;
    DECODE(message, "{\"id\":3,\"kind\":\"ping\"}", &m);
    CHECK(m.kind == API_MESSAGE_PING && m.ping.id == 3);
    ENCODES(message, &m, "{\"kind\":\"ping\",\"id\":3}");

    DECODE(message, "{\"text\":\"\\u20ac\\n\",\"kind\":\"text\",\"blob\":\"\\/wA=\"}", &m);
    CHECK(m.kind == API_MESSAGE_MESSAGE_ALT && strcmp(m.message_alt.text, "\xe2\x82\xac\n") == 0);
    CHECK(m.message_alt.text > buf && m.message_alt.text < buf + 24); // decoded in place
    CHECK(m.message_alt.blob.n == 2 && m.message_alt.blob.p[0] == 0xff);

    DECODE(message, "{\"kind\":\"text\",\"text\":null}", &m);
    CHECK(!m.message_alt.text && m.message_alt.is_null.text);
    ENCODES(message, &m, "{\"kind\":\"text\",\"text\":null}");
}

// The hook reads the object around the value, not one decoded before it.
static void test_choose(void)
{
    struct ApiCall v;
    DECODE(call, "{\"kids\":[{\"replies\":[{\"n\":1}],\"whole\":false}],"
                 "\"replies\":[{\"n\":2},{\"n\":3}],\"whole\":true}", &v);
    CHECK(v.kids.v[0].replies.v[0].kind == API_REPLY_REPLY_ALT_2);
    CHECK(v.kids.v[0].replies.v[0].reply_alt_2.n == 1.0);
    CHECK(v.replies.v[0].kind == API_REPLY_REPLY_ALT && v.replies.v[0].reply_alt.n == 2);
    CHECK(v.replies.v[1].kind == API_REPLY_REPLY_ALT);

    // Siblings before it are decoded, but still there to read.
    DECODE(call, "{\"note\":\"a\\n,\\\"whole\\\":0\",\"blob\":\"AAAA\",\"whole\":true,"
                 "\"replies\":[{\"n\":2}]}", &v);
    CHECK(strcmp(v.note, "a\n,\"whole\":0") == 0 && v.blob.n == 3 && !v.blob.p[0]);
    CHECK(v.replies.v[0].kind == API_REPLY_REPLY_ALT);
}

static void test_raw(void)
{
    struct ApiOpen v;
    const char *text = "{\"a\":\"\\t\",\"z\":[1,{\"b\\n\":2}],\"tool\":\"\\u0041\"}";
    DECODE(open, text, &v);
    CHECK(strcmp(v.a, "\t") == 0);
    CHECK(v.raw.p == buf && v.raw.n == strlen(text) && memcmp(buf, text, v.raw.n) == 0);
    v.a = "new";
    ENCODES(open, &v, "{\"a\":\"new\",\"z\":[1,{\"b\\n\":2}],\"tool\":\"\\u0041\"}");
}

static void test_pointers(void)
{
    struct ApiPointers v;
    const char *text = "{\"need\":{\"x\":1,\"y\":2},\"held\":{\"x\":5,\"y\":6},"
                       "\"own\":{\"mode\":\"off\"}}";
    DECODE(pointers, text, &v);
    CHECK(v.need->y == 2 && !v.may && v.in_place.y == 6);
    CHECK(v.own->mode == API_POINTERS_OWN_MODE_OFF);
    CHECK((char *)v.need >= mem && (char *)v.need < data.beg);
    ENCODES(pointers, &v, text);
}

static void test_defaults(void)
{
    struct ApiDefaults v;
    DECODE(defaults, "{}", &v);
    CHECK(v.count == -3 && strcmp(v.title, "a \"b\"\n\xc3\xa9") == 0);
    CHECK(v.unit == API_DEFAULTS_UNIT_EM && v.is_null.limit);
    CHECK(strcmp(v.short_, "seven!!") == 0 && !v.has.plain);

    const char *text = "{\"count\":0,\"title\":\"\",\"unit\":\"px\",\"limit\":0,\"short\":\"\"}";
    DECODE(defaults, text, &v);
    ENCODES(defaults, &v, text);
}

static void test_encoder_behaves_like_snprintf(void)
{
    struct ApiVec2 v = {-1, 20};
    char           all[64], some[64];
    size_t         n = api_encode_vec2(nullptr, 0, &v);
    CHECK(api_encode_vec2(all, sizeof all, &v) == n && strlen(all) == n);
    for (size_t cap = 1; cap <= n + 2; cap++) {
        memset(some, 0x7f, sizeof some);
        CHECK(api_encode_vec2(some, cap, &v) == n);
        CHECK(strlen(some) == (cap <= n ? cap - 1 : n) && !memcmp(some, all, strlen(some)));
        CHECK(some[cap] == 0x7f);
    }
}

// No document decodes to these.
static void test_encoder_refuses(void)
{
    struct ApiMessage m = {};
    FAILS(api_encode_message(out, sizeof out, &m), API_ERR_MISSING);
    CHECK(strcmp(err_what, "Message") == 0);

    struct ApiEntity e = {};
    e.has.tone = true;
    FAILS(api_encode_entity(out, sizeof out, &e), API_ERR_MISSING);
    e.has.tone = false;
    e.has.scores = true;
    e.scores.n = 5;
    FAILS(api_encode_entity(out, sizeof out, &e), API_ERR_RANGE);
    e.scores.n = 0;
    memset(e.name, 'x', sizeof e.name);
    FAILS(api_encode_entity(out, sizeof out, &e), API_ERR_RANGE);

    struct ApiPointers p = {};
    FAILS(api_encode_pointers(out, sizeof out, &p), API_ERR_MISSING);

    struct ApiChain loop = {&loop};
    FAILS(api_encode_chain(out, sizeof out, &loop), API_ERR_DEPTH);
}

// Capacities bound the struct, so they hold for trusted input too.
static void test_overflow(void)
{
    static const char *const text[] = {
        "{\"name\":\"01234567890123456789012345678901\"}", "{\"nick\":\"abcd\"}",
        "{\"position\":[1,2]}", "{\"position\":[1,2,3,4]}", "{\"scores\":[1,2,3,4,5]}",
        "{\"digest\":\"AAECAwQFBgcI\"}", "{\"stats\":{\"a\":1,\"b\":2,\"c\":3}}",
    };
    struct ApiEntity v;
    for (volatile size_t i = 0; i < sizeof text / sizeof *text; i = i + 1)
        FAILS(DECODE(entity, text[i], &v), API_ERR_RANGE);

    static char deep[8 * SCHEMAC_MAX_DEPTH + 16];
    char       *w = deep;
    for (int i = 0; i < SCHEMAC_MAX_DEPTH; i++) w = strcpy(w, "{\"next\":") + 8;
    strcpy(w, "{}");
    struct ApiChain c;
    FAILS(DECODE(chain, deep, &c), API_ERR_DEPTH);
    struct ApiTwigs t;
    FAILS(DECODE(twigs, deep, &t), API_ERR_DEPTH);
    memset(deep, '[', sizeof deep - 1);
    struct ApiPairs p;
    FAILS(DECODE(pairs, deep, &p), API_ERR_DEPTH);

    // An arena that cannot grow says so.
    load("{\"kids\":[{},{},{}]}", 19);
    data = arena(mem, 64);
    FAILS(api_decode_entity(buf, &data, &scratch, &v), API_ERR_SPACE);
}

#if SCHEMAC_VALIDATE
// Cut the document short everywhere, and put a stray byte everywhere. ASan judges.
static void test_hostile_input(void)
{
    static const char stray[] = "\"\\{}[],:0-e\xc3\x01";
    struct ApiEntity  v;
    for (volatile size_t n = 0; n < strlen(ENTITY); n = n + 1) {
        load(ENTITY, n);
        if (setjmp(trap) == 0) {
            api_decode_entity(buf, &data, &scratch, &v);
            CHECK(!"it took a truncated document");
        }
        for (volatile size_t i = 0; i < sizeof stray; i = i + 1) {
            load(ENTITY, strlen(ENTITY));
            buf[n] = stray[i];
            if (setjmp(trap) == 0) api_decode_entity(buf, &data, &scratch, &v);
        }
    }
    if (setjmp(trap)) abort();
}
#else
static void test_trusted(void)
{
    struct ApiVec2 v;
    DECODE(vec2, "{\"x\":1,\"y\":2,\"x\":3}", &v); // the last duplicate wins
    CHECK(v.x == 3);
    struct ApiWidths w;
    DECODE(widths, "{\"i8\":129,\"u16\":65537}", &w); // clamped, not wrapped
    CHECK(w.i8 == 127 && w.u16 == 65535);
}

static void test_pretty(void)
{
    struct ApiBag bag;
    DECODE(bag, "{\"a\":\"x\",\"y\":\"z\",\"bb\":2}", &bag);
    api_encode_bag(out, sizeof out, &bag);
    CHECK(strcmp(out, "{ \"a\": \"x\"\n, \"bb\": 2\n, \"y\": \"z\"\n}") == 0);
    api_encode_bag(out, sizeof out, &(struct ApiBag){0});
    CHECK(strcmp(out, "{}") == 0);
}
#endif

// The decoder looks 1024 bytes ahead at a time, for the NUL.
static void test_lookahead(void)
{
    for (size_t pad = 1000; pad < 1040; pad++) {
        char text[4096];
        int  n = snprintf(text, sizeof text, "%*s{%*s\"a\":\"", (int)pad, "", (int)pad, "");
        memset(text + n, 'x', pad);
        strcpy(text + n + pad, "\\u00e9\",\"bb\":12}");
        struct ApiBag v;
        CHECK(DECODE(bag, text, &v) == strlen(text));
        CHECK(strlen(v.a) == pad + 2 && v.bb == 12);
    }
}

static void test_values_in_a_row(void)
{
    static const char text[] = " {\"x\":1,\"y\":2}{\"x\":3,\"y\":4}\n{\"x\":5,\"y\":6}\n";
    load(text, strlen(text));
    int64_t sum = 0;
    char   *p   = buf;
    for (struct ApiVec2 v; *p; sum = sum * 100 + v.x * 10 + v.y)
        p += api_decode_vec2(p, &data, &scratch, &v);
    CHECK(sum == 123456 && p == buf + len);
}

// Each block of a heap arena is its own allocation, so LeakSanitizer or ASan would object.
static void test_heap(void)
{
    struct Arena d = heap(), s = heap();
    char text[] = "{\"kids\":[{\"name\":\"k\",\"position\":[1,2,3]}],\"name\":\"n\",\"position\":[1,2,3]}";
    struct ApiEntity v;
    api_decode_entity(text, &d, &s, &v);
    CHECK(strcmp(v.kids.v[0].name, "k") == 0);
    heap_free(&d);
    heap_free(&s);
}

int main(void)
{
    if (setjmp(trap)) {
        fprintf(stderr, "\n  unexpected failure %d\n", (int)err);
        abort();
    }
    test_values();
    test_unions();
    test_choose();
    test_raw();
    test_pointers();
    test_defaults();
    test_encoder_behaves_like_snprintf();
    test_lookahead();
    test_values_in_a_row();
    test_heap();
#if SCHEMAC_VALIDATE
    test_hostile_input();
#else
    test_trusted();
    test_pretty();
#endif
    test_encoder_refuses();
    test_overflow();
    free(buf);
    return check_report();
}
