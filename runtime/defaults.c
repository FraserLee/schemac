#include "schemac.h"
#include "defaults.h"

#include <stdio.h>
#include <stdlib.h>

// Blocks are chained, never moved: decoded values point into them. The head of
// the chain is the arena's grow_ctx, which is what lets an arena be the whole
// of the heap: a null one is an empty chain, so the zero this returns is also
// the initialised state.
struct Schemac__Block { struct Schemac__Block *prev; size_t size; };

static int schemac__heap_grow(struct SchemacArena *a, size_t need)
{
    struct Schemac__Block *last = (struct Schemac__Block *)a->grow_ctx;
    size_t size = (last ? last->size : (size_t)1 << 16) * 2;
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

struct SchemacArena schemac_heap(void)
{
    return (struct SchemacArena){.grow = schemac__heap_grow};
}

void schemac_heap_free(struct SchemacArena *a)
{
    for (struct Schemac__Block *b = (struct Schemac__Block *)a->grow_ctx; b;) {
        struct Schemac__Block *prev = b->prev;
        free(b);
        b = prev;
    }
    *a = schemac_heap();
}

void schemac_fail(const char *at, enum SchemacErr err)
{
    fprintf(stderr, "schemac: decode failed at %p, error %d\n",
            (const void *)at, (int)err);
    abort();
}

// Four codes reach here and no more, so they are spelled out: a number to look
// up is the wrong answer to "which value, and what was wrong with it".
void schemac_enc_fail(const char *what, enum SchemacErr err)
{
    // No continuation line: the prefix rewrite changes every name's width and
    // would leave an aligned one ragged in the generated header.
    const char *why = "nothing set";
    if (err == SCHEMAC_ERR_DUPLICATE)   why = "would be written twice";
    else if (err == SCHEMAC_ERR_RANGE)  why = "JSON cannot spell it";
    else if (err == SCHEMAC_ERR_SYNTAX) why = "not well-formed JSON";
    fprintf(stderr, "schemac: cannot encode %s: %s\n", what, why);
    abort();
}
