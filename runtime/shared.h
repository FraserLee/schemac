//# Generated headers share this code. Keep module-specific names out
//# of it, including comments (see src/emit.c).

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "values.h"
#include "arena.h"

//#opt schemac__api_fallback
#ifndef SCHEMAC__API
#  define SCHEMAC__API
#endif
//#end

#ifndef SCHEMAC__SHARED
#define SCHEMAC__SHARED

#ifndef SCHEMAC_VALIDATE
#  ifdef NDEBUG
#    define SCHEMAC_VALIDATE 0
#  else
#    define SCHEMAC_VALIDATE 1
#  endif
#endif

#ifndef SCHEMAC_MAX_DEPTH
#  define SCHEMAC_MAX_DEPTH 512
#endif

// NUL-terminated string in input or perm. Null p means absent.
// An empty string has nonnull p and zero length.
struct Schemac__Str { char *p; uint32_t n; };

struct Schemac__Count {
    uint32_t at;  // offset of the opening bracket
    uint32_t end; // one past the closing bracket
    uint32_t n;
};

struct Schemac__Open {
    uint32_t slot; // count table index
    uint32_t len : 31; // members read
    uint32_t obj : 1; // 1 for object, 0 for array
};

struct Schemac__Dec {
    char *p, *end;
    char *base; // counts are offsets from here
    struct Arena *perm, *scratch;

    struct Schemac__Count *counts;
    uint32_t count_n, count_cap, count_at;
    struct Schemac__Open *open;
    uint32_t open_cap;

    uint32_t keep_depth; // preserve input while nonzero
    uint32_t nuls; // \u0000 kept in the last string

    // Only decoders with choosers track the enclosing object.
    struct Raw obj;
};

// buf is modified during decoding and must outlive all decoded values.
static inline struct Schemac__Dec schemac__dec(
    char *buf, size_t n, struct Arena *perm, struct Arena *scratch
) {
    struct Schemac__Dec d = {};
    d.p = d.base = buf;
    d.end        = buf + n;
    d.perm       = perm;
    d.scratch    = scratch;
    return d;
}

static inline char *schemac__ws_end(char *p, char *end) {
    for (; p < end; p++)
        if (*p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') break;
    return p;
}

static inline void schemac__ws(struct Schemac__Dec *d) {
    d->p = schemac__ws_end(d->p, d->end);
}

// Whether a name picked out by its length and at most one byte is the whole of
// it, which only untrusted input can fail.
static inline bool schemac__spells(const char *p, const char *name, size_t n) {
    return !SCHEMAC_VALIDATE || memcmp(p, name, n) == 0;
}

// Count all output bytes even after the buffer fills.
#ifdef SCHEMAC_PRETTY
#  define SCHEMAC__ENC_NEST 32
#endif

struct Schemac__Enc {
    char  *p;
    size_t cap, len;
    int    nest; // recursive values open, up to SCHEMAC_MAX_DEPTH
    bool   bare; // the container just opened holds nothing yet
    const char *seen, *seen_end; // the longest kept object just written
#ifdef SCHEMAC_PRETTY
    // Nested containers beyond the column table reuse its last column.
    size_t line, col[SCHEMAC__ENC_NEST];
    int    depth;
#endif
};

// Pass null and zero capacity to measure output.
static inline struct Schemac__Enc schemac__enc(char *out, size_t cap) {
    struct Schemac__Enc e = {};
    e.p   = out;
    e.cap = cap;
    return e;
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
