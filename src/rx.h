#ifndef SCHEMAC_RX_H
#define SCHEMAC_RX_H

#include "base.h"

// Return NULL on success, or a diagnostic for unsupported or oversized
// patterns.
const char *rx_check (Arena *a, Str pat);

// Share Unicode tables across patterns in one header. Initialize *tabs to NULL.
typedef struct RxTable RxTable;

// After rx_check, emit static bool fn_name(const char *p, uint32_t n) to search
// n bytes. Large patterns use NFA simulation with up to 32 KiB of stack.
void rx_emit (Arena *a, Sb *b, RxTable **tabs, Str fn_name, Str pat);

// Run a checked pattern at generation time.
bool rx_matches (Arena *a, Str pat, Str text);

#endif
