//# Emitted above the prototypes, which take arenas. Shared by every header.
#include <stddef.h>

#ifndef SCHEMAC__ARENA
#define SCHEMAC__ARENA
struct Arena {
    char *beg, *end;
    // Optional growth hook: install a new block in beg/end and return 1,
    // or return 0 on failure. Existing allocations must remain valid.
    int  (*grow)(struct Arena *a, size_t need);
    void  *grow_ctx;
};

// Fixed arena over caller-owned memory.
static inline struct Arena arena(void *mem, size_t n) {
    struct Arena a = {};
    a.beg = (char *)mem;
    a.end = a.beg + n;
    return a;
}
#endif
