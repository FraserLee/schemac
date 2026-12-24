#include "schemac.h"
//# Emitted outside the declaration guard when SCHEMAC_DEFAULTS is defined.
// Heap-backed arena and aborting failure hooks.
// Blocks are linked through grow_ctx. Freeing resets the arena for reuse.
struct SchemacArena schemac_heap(void);
void schemac_heap_free(struct SchemacArena *a);
