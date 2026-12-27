#include <stddef.h>

#ifndef SCHEMAC__ARENA
#define SCHEMAC__ARENA
struct Arena {
    char *beg, *end;
    // On success, set beg and end to a new block and return 1.
    // Return 0 on failure. Keep previous allocations valid.
    int  (*grow)(struct Arena *a, size_t need);
    void  *grow_ctx;
};

static inline struct Arena arena(void *mem, size_t n) {
    struct Arena a = {};
    a.beg = (char *)mem;
    a.end = a.beg + n;
    return a;
}
#endif
