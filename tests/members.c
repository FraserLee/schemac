// Member keywords and narrow integers.
#define MEMBERS_IMPLEMENTATION
#include "members.h"

#include <setjmp.h>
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
    static_assert(_Generic(v.ratio, double: 1, default: 0));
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
    DECODE(widths, "{\"i8\":129,\"u8\":257,\"u16\":65537}", &v); // cast
    CHECK(v.i8 == -127 && v.u8 == 1 && v.u16 == 1);
#endif
}

int main(void)
{
    test_widths();
    return check_report();
}
