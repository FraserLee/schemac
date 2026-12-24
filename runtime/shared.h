//# The runtime every header spells alike: it cannot fail, so nothing in it
//# names a module's hooks or errors. Names it mentions are shared (src/emit.c),
//# so mention nothing else, comments included.

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "values.h"
#include "arena.h"

#ifndef SCHEMAC__SHARED
#define SCHEMAC__SHARED

#ifndef SCHEMAC_VALIDATE
#  ifdef NDEBUG
#    define SCHEMAC_VALIDATE 0
#  else
#    define SCHEMAC_VALIDATE 1
#  endif
#endif

//#opt schemac__api_fallback
//# Standalone build. Generated headers spell it [[maybe_unused]] static.
#ifndef SCHEMAC__API
#  define SCHEMAC__API
#endif
//#end

#ifndef SCHEMAC_MAX_DEPTH
#  define SCHEMAC_MAX_DEPTH 512
#endif

// NUL-terminated decoded string. Null p means absent; nonnull p with n == 0
// means empty. Storage belongs to the input buffer or permanent arena.
struct SchemacStr { char *p; uint32_t n; };

// Container bounds and member count, indexed by input offset.
struct Schemac__Count {
    uint32_t at;  // offset of the opening bracket
    uint32_t end; // one past the closing bracket
    uint32_t n;   // members
};

// Stack entry for an open container.
struct Schemac__Open {
    uint32_t slot;     // its entry in the count table
    uint32_t len : 31; // members taken so far
    uint32_t obj : 1;  // opened with '{' rather than '['
};

struct Schemac__Dec {
    char *p, *end;
    char *base; // counts are offsets from here
    struct SchemacArena *perm, *scratch;

    // Container counts and extents, scanned on demand, and the scan's stack.
    struct Schemac__Count *counts;
    uint32_t count_n, count_cap, count_at;
    struct Schemac__Open *open;
    uint32_t open_cap;

    // Nonzero inside preserved regions; decoded values must not overwrite input.
    uint32_t keep_depth;

    // The innermost object being decoded, which a chooser reads siblings from.
    // Only headers with a union to choose keep it up to date.
    struct SchemacRaw obj;
};

// buf is modified during decoding and must outlive all decoded values.
SCHEMAC__API void schemac__dec_init(struct Schemac__Dec *d,
                                    char *buf,
                                    size_t n,
                                    struct SchemacArena *perm,
                                    struct SchemacArena *scratch);

static inline char *schemac__ws_end(char *p, char *end) {
    for (; p < end; p++)
        if (*p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') break;
    return p;
}

static inline void schemac__ws(struct Schemac__Dec *d) {
    d->p = schemac__ws_end(d->p, d->end);
}

// Write up to capacity and track the full required length without allocating.
// Output is compact by default. SCHEMAC_PRETTY enables indented output with
// leading separators.
#ifdef SCHEMAC_PRETTY
#  define SCHEMAC__ENC_NEST 32
#endif

struct Schemac__Enc {
    char  *p;
    size_t cap, len;
#ifdef SCHEMAC_PRETTY
    // Where the current line starts, and the column each open container
    // started at. Deeper nesting reuses the last column.
    size_t line, col[SCHEMAC__ENC_NEST];
    int    depth;
#endif
};

// Write to out; use null with zero capacity to measure output.
static inline struct Schemac__Enc schemac__enc(char *out, size_t cap) {
    return (struct Schemac__Enc){.p = out, .cap = cap};
}

static inline void schemac__put(
    struct Schemac__Enc *e, const char *s, size_t n
) {
    if (e->len < e->cap) {
        size_t room = e->cap - e->len;
        memcpy(e->p + e->len, s, n < room ? n : room);
    }
    e->len += n;
}

static inline void schemac__putc(struct Schemac__Enc *e, char c) {
    if (e->len < e->cap) e->p[e->len] = c;
    e->len++;
}

SCHEMAC__API void schemac__enc_cstr(struct Schemac__Enc *e, const char *s);
#endif
