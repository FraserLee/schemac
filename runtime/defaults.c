#include "defaults.h"

#include <stdio.h>
#include <stdlib.h>

// grow_ctx heads the chain of blocks. Blocks never move, since decoded values
// point into them.
struct Schemac__Block { struct Schemac__Block *prev; size_t size; };

static int schemac__heap_grow(struct SchemacArena *a, size_t need)
{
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

struct SchemacArena schemac_heap(void)
{
    return (struct SchemacArena){.grow = schemac__heap_grow};
}

void schemac_heap_free(struct SchemacArena *a)
{
    struct Schemac__Block *b = (struct Schemac__Block *)a->grow_ctx;
    while (b) {
        struct Schemac__Block *prev = b->prev;
        free(b);
        b = prev;
    }
    *a = schemac_heap();
}

void schemac_fail_hook(const char *at, enum SchemacErr err)
{
    fprintf(stderr, "schemac: decode failed at %p, error %d\n",
            (const void *)at, (int)err);
    abort();
}

void schemac_enc_fail_hook(const char *what, enum SchemacErr err)
{
    const char *why = "nothing set";
    if (err == SCHEMAC_ERR_SYNTAX)    why = "not well-formed JSON";
//#opt SCHEMAC_ERR_RANGE
    if (err == SCHEMAC_ERR_RANGE)     why = "JSON cannot spell it";
//#end
//#opt SCHEMAC_ERR_DUPLICATE
    if (err == SCHEMAC_ERR_DUPLICATE) why = "would be written twice";
//#end
    fprintf(stderr, "schemac: cannot encode %s: %s\n", what, why);
    abort();
}
