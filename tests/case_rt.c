// Round-trip driver for tests/cases/EXPECT. cases.sh supplies the decoder
// and input, then checks stdout. Rejections print !<ERR>; sanitizer failures
// are detected from the exit status.
#define SC_IMPLEMENTATION
#include "sc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *const errname[] = {
    [SC_ERR_SYNTAX] = "SYNTAX",       [SC_ERR_DEPTH] = "DEPTH",
    [SC_ERR_UTF8] = "UTF8",           [SC_ERR_TYPE] = "TYPE",
    [SC_ERR_MISSING] = "MISSING",     [SC_ERR_UNKNOWN] = "UNKNOWN",
    [SC_ERR_ENUM] = "ENUM",           [SC_ERR_RANGE] = "RANGE",
    [SC_ERR_AMBIGUOUS] = "AMBIGUOUS", [SC_ERR_SPACE] = "SPACE",
    [SC_ERR_DUPLICATE] = "DUPLICATE",
};

void sc_fail(const char *at, enum ScErr err)
{
    (void)at;
    printf("!%s\n", errname[err]);
    exit(0);
}

void sc_enc_fail(const char *what, enum ScErr err)
{
    printf("!%s %s\n", errname[err], what);
    exit(0);
}

int main(void)
{
    // #embed preserves the JSON bytes without shell or C-string escaping.
    static char in[] = {
#embed CASE_INSTANCE
    };
    // Poison arena memory to expose uninitialized reads, including array extras.
    static char mem[1 << 22];
    memset(mem, 0xbe, sizeof mem);
    struct ScArena perm = sc_arena(mem, sizeof mem / 2);
    struct ScArena scratch = sc_arena(mem + sizeof mem / 2, sizeof mem / 2);

    static CASE_TYPE v;
    CASE_DECODE(in, sizeof in, &perm, &scratch, &v);

    static char out[1 << 16];
    size_t n = CASE_ENCODE(&v, out, sizeof out);
    printf("%.*s\n", (int)n, out);
    return 0;
}
