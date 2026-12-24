#include "schemac.h"
#include "defaults.h"

#include <stdio.h>
#include <stdlib.h>

// Blocks are chained, never moved: decoded values point into them.
struct Schemac__Block { struct Schemac__Block *prev; size_t size; };

static int schemac__heap_grow(struct SchemacArena *a, size_t need)
{
    struct SchemacHeap *h = (struct SchemacHeap *)a->grow_ctx;
    size_t size = (h->last ? h->last->size : (size_t)1 << 16) * 2;
    while (size < need + sizeof(struct Schemac__Block)) size *= 2;

    struct Schemac__Block *b = (struct Schemac__Block *)malloc(size);
    if (!b) return 0;
    b->prev = h->last;
    b->size = size;
    h->last = b;
    a->beg = (char *)(b + 1);
    a->end = (char *)b + size;
    return 1;
}

struct SchemacArena schemac_heap(struct SchemacHeap *h)
{
    return (struct SchemacArena){.grow = schemac__heap_grow, .grow_ctx = h};
}

void schemac_heap_free(struct SchemacHeap *h)
{
    for (struct Schemac__Block *b = h->last; b;) {
        struct Schemac__Block *prev = b->prev;
        free(b);
        b = prev;
    }
    h->last = NULL;
}

void schemac_fail(const char *at, enum SchemacErr err)
{
    fprintf(stderr, "schemac: decode failed at %p, error %d\n",
            (const void *)at, (int)err);
    abort();
}
