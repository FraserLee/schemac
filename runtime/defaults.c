#include "schemac.h"
#include "defaults.h"

#include <stdio.h>
#include <stdlib.h>

// Blocks are chained, never moved: decoded values point into them.
struct Schemac__Block { Schemac__Block *prev; size_t size; };

static int schemac__heap_grow(SchemacArena *a, size_t need)
{
    SchemacHeap *h = (SchemacHeap *)a->grow_ctx;
    size_t size = (h->last ? h->last->size : (size_t)1 << 16) * 2;
    while (size < need + sizeof(Schemac__Block)) size *= 2;

    Schemac__Block *b = (Schemac__Block *)malloc(size);
    if (!b) return 0;
    b->prev = h->last;
    b->size = size;
    h->last = b;
    a->beg = (char *)(b + 1);
    a->end = (char *)b + size;
    return 1;
}

SchemacArena schemac_heap(SchemacHeap *h)
{
    return (SchemacArena){.grow = schemac__heap_grow, .grow_ctx = h};
}

void schemac_heap_free(SchemacHeap *h)
{
    for (Schemac__Block *b = h->last; b;) {
        Schemac__Block *prev = b->prev;
        free(b);
        b = prev;
    }
    h->last = NULL;
}

void schemac_fail(const char *at, SchemacErr err)
{
    fprintf(stderr, "schemac: decode failed at %p, error %d\n",
            (const void *)at, (int)err);
    abort();
}
