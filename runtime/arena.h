//# Emitted above the prototypes, which take arenas. Shared by every header.
#include <stddef.h>

#ifndef SCHEMAC__ARENA
#define SCHEMAC__ARENA
struct SchemacArena {
    char *beg, *end;
    // Optional growth hook: install a new block in beg/end and return 1,
    // or return 0 on failure. Existing allocations must remain valid.
    int  (*grow)(struct SchemacArena *a, size_t need);
    void  *grow_ctx;
};

// Fixed arena over caller-owned memory.
static inline struct SchemacArena schemac_arena(void *mem, size_t n) {
    return (struct SchemacArena){.beg = (char *)mem, .end = (char *)mem + n};
}
#endif
