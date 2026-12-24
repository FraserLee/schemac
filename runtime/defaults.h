//# Emitted outside the declaration guard when SCHEMAC_DEFAULTS is defined.
//# Static, so units implementing different headers never collide.
#include "schemac.h"

#ifndef SCHEMAC__HEAP
#define SCHEMAC__HEAP
#include <stdlib.h>

// Heap arenas chain their blocks through grow_ctx; freeing resets for reuse.
// Blocks never move, since decoded values point into them.
struct Schemac__Block { struct Schemac__Block *prev; size_t size; };

static inline int schemac__heap_grow(struct SchemacArena *a, size_t need) {
    struct Schemac__Block *last = (struct Schemac__Block *)a->grow_ctx;
    size_t size = last ? last->size * 2 : (size_t)1 << 17;
    while (size < need + sizeof(struct Schemac__Block)) size *= 2;

    struct Schemac__Block *b = (struct Schemac__Block *)malloc(size);
    if (!b) return 0;
    b->prev     = last;
    b->size     = size;
    a->grow_ctx = b;
    a->beg      = (char *)(b + 1);
    a->end      = (char *)b + size;
    return 1;
}

static inline struct SchemacArena schemac_heap(void) {
    return (struct SchemacArena){.grow = schemac__heap_grow};
}

static inline void schemac_heap_free(struct SchemacArena *a) {
    struct Schemac__Block *b = (struct Schemac__Block *)a->grow_ctx;
    while (b) {
        struct Schemac__Block *prev = b->prev;
        free(b);
        b = prev;
    }
    *a = schemac_heap();
}
#endif
