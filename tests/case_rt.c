// The driver behind an `rt` row in tests/cases/EXPECT: decode one instance
// with the case header's public entry point, re-encode it, print the result.
// tests/cases.sh compiles this once per row, supplying the entry point and the
// instance on the command line, and compares what it prints against the row.
//
// The failure hooks print instead of aborting, so that a rejection is an
// outcome a row can state (`!RANGE`) rather than a dead test binary. A row
// that expects the sanitizers to fire (`!ub`) is the one case where the
// process does die, and the script reads that from the exit status.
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
    // #embed rather than a -D string: the instance is JSON, and routing it
    // through the shell and the C preprocessor as a literal means escaping it
    // twice. The row in EXPECT reaches the decoder byte for byte.
    static char in[] = {
#embed CASE_INSTANCE
    };
    // Poisoned rather than left in .bss: an arena in the wild comes from
    // malloc, and a decoder that leaves a member unset should be caught
    // reading it back, not handed a zero that happens to look right. The
    // addlprops-array-uninitialised row is exactly that -- its out-of-bounds
    // index reads a pointer out of the arena, and from zeroed memory the read
    // lands on element 0 and looks fine.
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
