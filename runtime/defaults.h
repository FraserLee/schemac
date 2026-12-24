#include "schemac.h"
// A heap-backed arena and a failure hook that aborts, so a generated header
// works without the caller writing either. Emitted into the header behind
// SCHEMAC_DEFAULTS; outside the declaration guard, so defining that macro
// after a first include still brings these in.
struct Schemac__Block;
struct SchemacHeap { struct Schemac__Block *last; };
struct SchemacArena schemac_heap(struct SchemacHeap *h);
void schemac_heap_free(struct SchemacHeap *h);
