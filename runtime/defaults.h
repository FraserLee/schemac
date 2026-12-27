//# SCHEMAC_DEFAULTS can appear on a second include, outside the guard.
#include <stdlib.h>

#include "schemac.h"

#ifndef SCHEMAC__HEAP
#define SCHEMAC__HEAP

// Decoded pointers must stay valid, so growth links blocks through grow_ctx.
struct Schemac__Block { struct Schemac__Block *prev; size_t size; };

static inline int schemac__heap_grow(struct Arena *a, size_t need) {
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

static inline struct Arena heap(void) {
    struct Arena a = {};
    a.grow = schemac__heap_grow;
    return a;
}

static inline void heap_free(struct Arena *a) {
    struct Schemac__Block *b = (struct Schemac__Block *)a->grow_ctx;
    while (b) {
        struct Schemac__Block *prev = b->prev;
        free(b);
        b = prev;
    }
    *a = heap();
}
#endif
