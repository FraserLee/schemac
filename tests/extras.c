// Paths the MCP spec has no example of: a typed additionalProperties beside
// declared members, schema bounds, explicit integer widths, and a member that
// can be absent or null.
#include "ex.h"

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks = 0, failures = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        checks++;                                                              \
        if (!(cond)) {                                                         \
            failures++;                                                        \
            fprintf(stderr, "\n  %s:%d: CHECK(%s)", __FILE__, __LINE__, #cond);\
        }                                                                      \
    } while (0)

static jmp_buf trap;
static int     trapped;
static ExErr   last_err;

void ex_fail(const char *at, ExErr err)
{
    (void)at;
    last_err = err;
    if (trapped) longjmp(trap, 1);
    fprintf(stderr, "\n  unexpected failure, err=%d", (int)err);
    abort();
}

static char perm_mem[1 << 20], scratch_mem[1 << 20];
static char buf[4096], out[4096];

#define LOAD(text)                                                             \
    ExArena perm    = {perm_mem, perm_mem + sizeof perm_mem};                   \
    ExArena scratch = {scratch_mem, scratch_mem + sizeof scratch_mem};          \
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

    ExLabelled v = {0};
    ex_decode_labelled(buf, len, &perm, &scratch, &v);

    CHECK(v.extra.n == 2);
    // Keys are terminated, so they read as ordinary C strings.
    CHECK(strcmp(v.extra.v[0].k.p, "vendor") == 0);
    CHECK(strcmp(v.extra.v[0].v.p, "x") == 0);
    CHECK(strcmp(v.extra.v[1].k.p, "other") == 0);

    // Order is preserved on the way out.
    size_t need = ex_encode_labelled(&v, out, sizeof out);
    out[need] = 0;
    CHECK(strcmp(out, "{\"name\":\"n\",\"vendor\":\"x\",\"other\":\"y\"}") == 0);

    // An extra key that repeats a declared member would emit it twice.
    v.extra.v[0].k = (ExStr){(char *)"name", 4};
    REJECTS(ex_encode_labelled(&v, out, sizeof out));
    CHECK(last_err == EX_ERR_DUPLICATE);
}

static void test_bounds_and_widths(void)
{
    {
        LOAD("{\"score\":5,\"tags\":[\"a\",\"b\"],\"small\":7,\"when\":1700000000}");
        ExBounded v = {0};
        ex_decode_bounded(buf, len, &perm, &scratch, &v);
        CHECK(v.score == 5);
        CHECK(v.tags.n == 2);
        CHECK(v.small == 7);
        CHECK(v.when == 1700000000); // epoch seconds, not a double
    }
    {
        LOAD("{\"score\":11}");
        ExBounded v = {0};
        REJECTS(ex_decode_bounded(buf, len, &perm, &scratch, &v));
        CHECK(last_err == EX_ERR_RANGE);
    }
    {
        LOAD("{\"score\":5,\"tags\":[\"a\",\"b\",\"c\",\"d\"]}");
        ExBounded v = {0};
        REJECTS(ex_decode_bounded(buf, len, &perm, &scratch, &v));
        CHECK(last_err == EX_ERR_RANGE);
    }
}

static void test_absent_null_and_value(void)
{
    // Three distinct states, which RFC 9535 and RFC 7396 both keep apart.
    {
        LOAD("{\"score\":1}");
        ExBounded v = {0};
        ex_decode_bounded(buf, len, &perm, &scratch, &v);
        CHECK(!(v.present & EX_BOUNDED_HAS_MAYBE));
        CHECK(!(v.present & EX_BOUNDED_NULL_MAYBE));
    }
    {
        LOAD("{\"score\":1,\"maybe\":null}");
        ExBounded v = {0};
        ex_decode_bounded(buf, len, &perm, &scratch, &v);
        CHECK(v.present & EX_BOUNDED_HAS_MAYBE);
        CHECK(v.present & EX_BOUNDED_NULL_MAYBE);

        // And null is written back as null, not dropped.
        size_t need = ex_encode_bounded(&v, out, sizeof out);
        out[need] = 0;
        CHECK(strstr(out, "\"maybe\":null") != NULL);
    }
    {
        LOAD("{\"score\":1,\"maybe\":\"here\"}");
        ExBounded v = {0};
        ex_decode_bounded(buf, len, &perm, &scratch, &v);
        CHECK(v.present & EX_BOUNDED_HAS_MAYBE);
        CHECK(!(v.present & EX_BOUNDED_NULL_MAYBE));
        CHECK(strcmp(v.maybe.p, "here") == 0);
    }
}

int main(void)
{
    test_typed_extras();
    test_bounds_and_widths();
    test_absent_null_and_value();

    if (failures) {
        fprintf(stderr, "\n%d/%d checks failed\n", failures, checks);
        return 1;
    }
    printf("%d checks passed\n", checks);
    return 0;
}
