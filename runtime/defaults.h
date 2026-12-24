#include "schemac.h"
//# Emitted outside the declaration guard when SCHEMAC_DEFAULTS is defined.
// Heap arenas chain their blocks through grow_ctx; freeing resets for reuse.
struct SchemacArena schemac_heap(void);
void schemac_heap_free(struct SchemacArena *a);
