// Member keywords and narrow integers.
#define MEMBERS_IMPLEMENTATION
#include "members.h"

#include <setjmp.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "check.h"

static jmp_buf         trap;
static int             trapped;
static enum MembersErr last_err;

void schemac_members_fail_hook(const char *at, enum MembersErr err)
{
    (void)at;
    last_err = err;
    if (trapped) longjmp(trap, 1);
    fprintf(stderr, "\n  unexpected failure, err=%d", (int)err);
    abort();
}

void schemac_members_enc_fail_hook(const char *what, enum MembersErr err)
{
    last_err = err;
    if (trapped) longjmp(trap, 1);
    fprintf(stderr, "\n  cannot encode %s, err=%d", what, (int)err);
    abort();
}

static char         perm_mem[1 << 16], scratch_mem[1 << 16];
static char         buf[1024], out[1024];
static struct Arena perm, scratch;

static size_t load(const char *text)
{
    perm    = arena(perm_mem, sizeof perm_mem);
    scratch = arena(scratch_mem, sizeof scratch_mem);
    memcpy(buf, text, strlen(text) + 1);
    return strlen(text);
}

#define DECODE(name, text, v)                                                  \
    members_decode_##name(buf, load(text), &perm, &scratch, (v))
#define ENCODES(name, v, text)                                                 \
    CHECK((out[members_encode_##name((v), out, sizeof out)] = 0,               \
           strcmp(out, (text)) == 0))
#define REJECTS(stmt, err)                                                     \
    do {                                                                       \
        checks++;                                                              \
        trapped = 1;                                                           \
        if (setjmp(trap) == 0) { stmt; failures++;                             \
            fprintf(stderr, "\n  %s:%d: accepted: %s", __FILE__, __LINE__, #stmt); } \
        else CHECK(last_err == (err));                                         \
        trapped = 0;                                                           \
    } while (0)

// --- narrow formats ----------------------------------------------------------

static void test_widths(void)
{
    struct MembersWidths v;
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
    REJECTS(DECODE(widths, "{\"i8\":128}", &v),      MEMBERS_ERR_RANGE);
    REJECTS(DECODE(widths, "{\"i8\":-129}", &v),     MEMBERS_ERR_RANGE);
    REJECTS(DECODE(widths, "{\"i16\":32768}", &v),   MEMBERS_ERR_RANGE);
    REJECTS(DECODE(widths, "{\"i16\":-32769}", &v),  MEMBERS_ERR_RANGE);
    REJECTS(DECODE(widths, "{\"u8\":256}", &v),      MEMBERS_ERR_RANGE);
    REJECTS(DECODE(widths, "{\"u16\":65536}", &v),   MEMBERS_ERR_RANGE);
    REJECTS(DECODE(widths, "{\"volume\":101}", &v),  MEMBERS_ERR_RANGE);
    REJECTS(DECODE(widths, "{\"bytes\":[256]}", &v), MEMBERS_ERR_RANGE);
#else
    DECODE(widths, "{\"i8\":129,\"u8\":257,\"u16\":65537}", &v); // clamped
    CHECK(v.i8 == 127 && v.u8 == 255 && v.u16 == 65535);
#endif
}

// --- schemac-identifier -------------------------------------------------------

static void test_identifier(void)
{
    // Member identifiers do not split types.
    struct MembersNamed v;
    static_assert(_Generic(v.start, typeof(v.stop): 1, default: 0));

    const char *text =
        "{\"class\":\"c\",\"aria-label\":\"l\",\"from\":{\"line\":1},\"to\":{\"line\":2},"
        "\"size\":[3,4],\"steps\":[{\"by\":5}],\"where\":{\"x\":6,\"y\":7}}";
    DECODE(named, text, &v);
    CHECK(strcmp(v.className, "c") == 0 && strcmp(v.label, "l") == 0);
    CHECK(v.start.line == 1 && v.stop.line == 2);
    CHECK(v.size.width == 3 && v.size.height == 4);
    struct MembersStep *step = v.steps.v;
    CHECK(step->by == 5);
    struct MembersVec2 at = v.where.atPoint;
    CHECK(v.where.kind == MEMBERS_NAMED_WHERE_AT_POINT && at.x == 6 && at.y == 7);
    ENCODES(named, &v, text);

    DECODE(named, "{\"where\":\"here\"}", &v);
    CHECK(v.where.kind == MEMBERS_NAMED_WHERE_AT_LABEL);
    CHECK(strcmp(v.where.atLabel, "here") == 0);
    ENCODES(named, &v, "{\"where\":\"here\"}");

    DECODE(vec2, "{\"x\":1,\"y\":2}", &at);
    CHECK(at.y == 2);
}

// --- schemac-indirect ---------------------------------------------------------

static void test_indirect(void)
{
    struct MembersPointers v;
    const char *text = "{\"need\":{\"x\":1,\"y\":2},\"may\":{\"x\":3,\"y\":4},"
                       "\"held\":{\"x\":5,\"y\":6},\"null\":{\"x\":7,\"y\":8},"
                       "\"any\":{\"x\":9,\"y\":0}}";
    DECODE(pointers, text, &v);
    CHECK(v.need->y == 2 && v.may->y == 4 && v.held.y == 6);
    CHECK(v.null->y == 8 && v.any.vec2->x == 9);
    CHECK((char *)v.need >= perm_mem && (char *)v.need < perm.beg);
    ENCODES(pointers, &v, text);

    text = "{\"need\":{\"x\":1,\"y\":2},\"null\":null}";
    DECODE(pointers, text, &v);
    CHECK(!v.may && !v.null && v.is_null.null);
    ENCODES(pointers, &v, text);

    v.need = nullptr;
    REJECTS(members_encode_pointers(&v, out, sizeof out), MEMBERS_ERR_MISSING);
    struct MembersPointers_Any any = {.kind = MEMBERS_POINTERS_ANY_VEC2};
    v = (struct MembersPointers){.need = &(struct MembersVec2){1, 2}, .any = any,
                                 .has.any = true};
    REJECTS(members_encode_pointers(&v, out, sizeof out), MEMBERS_ERR_MISSING);

    // Choose the pointer in a cycle.
    struct MembersBefore b;
    static_assert(_Generic(b.after, struct MembersAfter: 1, default: 0) &&
                  _Generic(b.after.before, struct MembersBefore *: 1, default: 0));
    text = "{\"after\":{\"before\":{\"id\":3}}}";
    DECODE(before, text, &b);
    CHECK(b.after.before->id == 3 && !b.after.before->has.after);
    ENCODES(before, &b, text);
}

// --- schemac-apply-default ----------------------------------------------------

#define TITLE "a \\\"b\\\"\\n\u00e9"

static void test_apply_default(void)
{
    struct MembersDefaults v;
    static_assert(sizeof v.has == 1);
    DECODE(defaults, "{}", &v);
    CHECK(v.visible && v.count == -3 && v.least == INT64_MIN && v.most == UINT64_MAX);
    CHECK(v.scale == 1 && v.ratio == 0.25f);
    CHECK(strcmp(v.title, "a \"b\"\n\u00e9") == 0 && v.unit == MEMBERS_DEFAULTS_UNIT_EM);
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
    REJECTS(members_encode_defaults(&v, out, sizeof out), MEMBERS_ERR_MISSING);
}

// --- schemac-discard ----------------------------------------------------------

static void test_discard(void)
{
    struct MembersDiscards v = {.has = {.a = true, .z = true}, .a = 1, .z = 2};
    static_assert(sizeof v == 3 * sizeof(int64_t) && sizeof v.has == 1);
    static_assert(offsetof(struct MembersDiscards, has) == 16);

    const char *text =
        "{\"a_text\":\"\\u0041\",\"a_null\":null,\"a\":1,\"a_number\":9,"
        "\"a_const\":\"k\",\"a_list\":[{\"of\":\"x\"},{\"of\":2},{}],"
        "\"any\":[1,{\"b\":2}],\"itself\":{\"a_number\":3,\"itself\":{}},\"z\":2}";
    v = (struct MembersDiscards){};
    DECODE(discards, text, &v);
    CHECK(v.a == 1 && v.z == 2 && perm.beg == perm_mem);
    ENCODES(discards, &v, "{\"a\":1,\"z\":2}");
    DECODE(discards, "{\"a_null\":4}", &v);
    ENCODES(discards, &v, "{}");

#if SCHEMAC_VALIDATE
    DECODE(discards, "{\"widths\":{\"i8\":-128,\"i16\":-32768,\"u8\":255}}", &v);
    DECODE(discards, "{\"widths\":{\"i8\":127,\"i16\":32767,\"u16\":65535}}", &v);
    REJECTS(DECODE(discards, "{\"widths\":{\"i8\":128}}", &v), MEMBERS_ERR_SCHEMA);
    REJECTS(DECODE(discards, "{\"widths\":{\"i8\":-129}}", &v), MEMBERS_ERR_SCHEMA);
    REJECTS(DECODE(discards, "{\"widths\":{\"i16\":32768}}", &v), MEMBERS_ERR_SCHEMA);
    REJECTS(DECODE(discards, "{\"widths\":{\"u8\":256}}", &v), MEMBERS_ERR_SCHEMA);
    REJECTS(DECODE(discards, "{\"widths\":{\"u8\":-1}}", &v), MEMBERS_ERR_SCHEMA);
    REJECTS(DECODE(discards, "{\"widths\":{\"u16\":65536}}", &v), MEMBERS_ERR_SCHEMA);
    REJECTS(DECODE(discards, "{\"a_text\":1}", &v), MEMBERS_ERR_SCHEMA);
    REJECTS(DECODE(discards, "{\"a_text\":\"\\ud800\"}", &v), MEMBERS_ERR_UTF8);
    REJECTS(DECODE(discards, "{\"a_number\":10}", &v), MEMBERS_ERR_SCHEMA);
    REJECTS(DECODE(discards, "{\"a_const\":\"j\"}", &v), MEMBERS_ERR_SCHEMA);
    REJECTS(DECODE(discards, "{\"a_list\":[{\"of\":true}]}", &v), MEMBERS_ERR_SCHEMA);
    REJECTS(DECODE(discards, "{\"itself\":{\"itself\":{\"a_number\":10}}}", &v),
            MEMBERS_ERR_SCHEMA);
    REJECTS(DECODE(discards, "{\"a_number\":1,\"a_number\":1}", &v),
            MEMBERS_ERR_DUPLICATE);
#else
    DECODE(discards, "{\"a_number\":10,\"a_text\":[true],\"z\":3}", &v);
    CHECK(v.z == 3);
#endif

    // Raw objects keep discarded members.
    struct MembersKept k;
    text = "{\"a\":1,\"b\":\"\\u0041\",\"c\":[]}";
    DECODE(kept, text, &k);
    CHECK(k.has.a && k.a == 1);
    k.a = 7;
    ENCODES(kept, &k, "{\"a\":7,\"b\":\"\\u0041\",\"c\":[]}");

    // Even if a pattern matches the key.
    struct MembersSorted s;
    text = "{\"x-a\":\"y\",\"x-b\":1,\"c\":2}";
    DECODE(sorted, text, &s);
    CHECK(s.pattern.n == 1);
    ENCODES(sorted, &s, "{\"x-b\":1,\"x-a\":\"y\",\"c\":2}");

    // A struct with nothing left to store disappears.
    struct MembersNothing n;
    static_assert(sizeof n == sizeof n.extra);
    DECODE(nothing, "{\"in\":{\"b\":1},\"x\":2}", &n);
    ENCODES(nothing, &n, "{\"in\":{},\"x\":2}");
#if SCHEMAC_VALIDATE
    REJECTS(DECODE(nothing, "{\"in\":{\"b\":\"\"}}", &n), MEMBERS_ERR_SCHEMA);
#endif
}

int main(void)
{
    test_discard();
    test_apply_default();
    test_indirect();
    test_widths();
    test_identifier();
    return check_report();
}
