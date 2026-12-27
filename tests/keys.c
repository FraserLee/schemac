// Key dispatch, validated and trusted: keys no single byte tells apart, and
// undeclared keys that hash like declared ones.
#define KEYS_IMPLEMENTATION
#include "keys.h"

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "check.h"

static jmp_buf      trap;
static int          trapped;
static enum KeysErr last_err;

void schemac_keys_fail_hook(const char *at, enum KeysErr err)
{
    (void)at;
    last_err = err;
    if (trapped) longjmp(trap, 1);
    fprintf(stderr, "\n  unexpected failure, err=%d", (int)err);
    abort();
}

void schemac_keys_enc_fail_hook(const char *what, enum KeysErr err)
{
    fprintf(stderr, "\n  cannot encode %s, err=%d", what, (int)err);
    abort();
}

static char perm_mem[1 << 16], scratch_mem[1 << 16];
static char buf[1024];

#define LOAD(text)                                                             \
    struct Arena perm = arena(perm_mem, sizeof perm_mem);                      \
    struct Arena scratch = arena(scratch_mem, sizeof scratch_mem);             \
    size_t  len     = strlen(text);                                            \
    memcpy(buf, (text), len + 1)

#define REJECTS(stmt, err)                                                     \
    do {                                                                       \
        checks++;                                                              \
        trapped = 1;                                                           \
        if (setjmp(trap) == 0) { stmt; failures++;                             \
            fprintf(stderr, "\n  %s:%d: accepted: %s", __FILE__, __LINE__, #stmt); } \
        else CHECK(last_err == (err));                                         \
        trapped = 0;                                                           \
    } while (0)

// Trusted input decodes these without confirming a key.
static void test_closed_declared(void)
{
    LOAD("{\"abd\":[\"q\"],\"bbc\":3,\"abc\":\"s\"}");
    struct KeysClosed v;
    keys_decode_closed(buf, len, &perm, &scratch, &v);
    CHECK(strcmp(v.abc, "s") == 0);
    CHECK(v.bbc == 3);
    CHECK(v.abd.n == 1 && strcmp(v.abd.v[0], "q") == 0);
}

// Undeclared keys that reach a declared key's arm, with values of other types
// that its decoder would lose its place on. "x" reaches the arm of "a"
// untested; "zc" and "bz" fail the test for "bb" and fall to "bc".
static void test_lengths_skips_lookalikes(void)
{
    LOAD("{\"x\":{\"y\":[1]},\"zc\":\"t\",\"bz\":[1],\"a\":\"s\",\"bb\":3,"
         "\"bc\":[\"q\"]}");
    struct KeysLengths v;
    keys_decode_lengths(buf, len, &perm, &scratch, &v);
    CHECK(strcmp(v.a, "s") == 0);
    CHECK(v.bb == 3);
    CHECK(v.bc.n == 1 && strcmp(v.bc.v[0], "q") == 0);
}

// "abz" and "acc" pass the test for the "a?" group, "zzz" fails it and falls
// to "bbc".
static void test_open_skips_lookalikes(void)
{
    LOAD("{\"abz\":{\"x\":[1]},\"zzz\":[true],\"abc\":\"s\",\"bbc\":3,"
         "\"abd\":[\"q\"],\"acc\":null}");
    struct KeysOpen v;
    keys_decode_open(buf, len, &perm, &scratch, &v);
    CHECK(strcmp(v.abc, "s") == 0);
    CHECK(v.bbc == 3);
    CHECK(v.abd.n == 1 && strcmp(v.abd.v[0], "q") == 0);
}

static void test_bag_keeps_lookalikes(void)
{
    LOAD("{\"x\":\"t\",\"a\":\"s\",\"zb\":\"u\"}");
    struct KeysBag v;
    keys_decode_bag(buf, len, &perm, &scratch, &v);
    CHECK(strcmp(v.a, "s") == 0);
    CHECK(!v.has.bb);
    CHECK(v.extra.n == 2);
    CHECK(strcmp(v.extra.v[0].k, "x") == 0 && strcmp(v.extra.v[0].v, "t") == 0);
    CHECK(strcmp(v.extra.v[1].k, "zb") == 0 && strcmp(v.extra.v[1].v, "u") == 0);
}

static void test_routes_keep_lookalikes(void)
{
    LOAD("{\"zbc\":\"t\",\"abc\":\"s\"}");
    struct KeysRouted v;
    keys_decode_routed(buf, len, &perm, &scratch, &v);
    CHECK(strcmp(v.abc, "s") == 0);
    CHECK(!v.has.bbc);
    CHECK(v.pattern.n == 1 && strcmp(v.pattern.v[0].k, "zbc") == 0);
}

#if SCHEMAC_VALIDATE
// Trusted input holds no undeclared key here, so only validation looks.
static void test_closed_rejects_lookalikes(void)
{
    struct KeysClosed v;
    {
        LOAD("{\"abc\":\"s\",\"abz\":\"t\"}");
        REJECTS(keys_decode_closed(buf, len, &perm, &scratch, &v), KEYS_ERR_UNKNOWN);
    }
    {
        LOAD("{\"zbc\":1}");
        REJECTS(keys_decode_closed(buf, len, &perm, &scratch, &v), KEYS_ERR_UNKNOWN);
    }
}
#endif

int main(void)
{
    test_closed_declared();
    test_lengths_skips_lookalikes();
    test_open_skips_lookalikes();
    test_bag_keeps_lookalikes();
    test_routes_keep_lookalikes();
#if SCHEMAC_VALIDATE
    test_closed_rejects_lookalikes();
#endif
    return check_report();
}
