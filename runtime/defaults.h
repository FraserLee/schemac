#include "schemac.h"
//# Emitted behind SCHEMAC_DEFAULTS and outside the declaration guard, so
//# defining that macro after a first include still brings these in.
// A heap-backed arena and a failure hook that aborts, so a generated header
// works without the caller writing either.
//
// The chain of blocks hangs off the arena's own grow_ctx, so an arena from
// schemac_heap() is complete where it is declared: there is no separate heap to
// declare beside it, and so nothing a caller can leave uninitialised. Freeing
// takes the arena back to the state schemac_heap() returns, ready to use again.
struct SchemacArena schemac_heap(void);
void schemac_heap_free(struct SchemacArena *a);
