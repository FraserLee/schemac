// Compile ECMA-262 patterns to C matchers. One static function per pattern, with
// its helpers beside it; nothing at all for a schema without `pattern`.
#ifndef SCHEMAC_RX_H
#define SCHEMAC_RX_H

#include "base.h"

// Parse `pat`. Returns NULL when it compiles, else a short reason for a diagnostic
// ("lookahead is not supported"). Everything outside the supported subset is
// rejected: a wrong "no match" would quietly accept bad input. So is a pattern
// too large to match even by simulation.
const char *rx_check (Arena *a, Str pat);

// The tables of Unicode properties written so far, which later patterns use again.
// A header's list starts out NULL, and all of its patterns are given it.
typedef struct RxTable RxTable;

// Emit a matcher for `pat`, which must have passed rx_check:
//     [[maybe_unused]] static bool <fn_name>(const char *p, uint32_t n);
// answering whether the pattern matches anywhere in the n bytes at p, in one pass
// over them and constant stack. Helpers share the name as a prefix, a
// table that of the first pattern to need it. The code needs <stdint.h>, <stddef.h>
// and <string.h> and nothing else. A pattern whose automaton is too large to emit is
// simulated instead: slower by a factor of the pattern's size, and with up to 32 KiB
// of stack.
void rx_emit (Arena *a, Sb *b, RxTable **tabs, Str fn_name, Str pat);

// Whether `pat`, which must have passed rx_check, matches anywhere in `text`: the
// answer the matcher rx_emit writes would give, decided while generating.
bool rx_matches (Arena *a, Str pat, Str text);

#endif
