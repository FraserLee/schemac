// Runtime for generated decoders and encoders. The caller owns the mutable
// input buffer and both arenas.
//# Prefixes are rewritten in generated headers; this also builds standalone.
//# Optional blocks are emitted when their symbol is referenced (src/emit.c).
//# Keep block-only dependencies inside the block. Unconditional references,
//# including comments, prevent pruning. //# comments are not emitted.
//# No include guard: the generated header's covers it. Include once per unit.

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "values.h"

// Validation defaults off under NDEBUG. Define SCHEMAC_VALIDATE=1 for
// untrusted input, or set it explicitly to override the default.
#ifndef SCHEMAC_VALIDATE
#  ifdef NDEBUG
#    define SCHEMAC_VALIDATE 0
#  else
#    define SCHEMAC_VALIDATE 1
#  endif
#endif

//#opt schemac__api_fallback
//# Standalone fallback. Generated headers define this as static.

#ifndef SCHEMAC__API
#  define SCHEMAC__API
#endif
//#end

#ifndef SCHEMAC_MAX_DEPTH
#  define SCHEMAC_MAX_DEPTH 512
#endif

enum SchemacErr {
    SCHEMAC_ERR_SYNTAX = 1,
    SCHEMAC_ERR_DEPTH,
    SCHEMAC_ERR_UTF8,
    SCHEMAC_ERR_TYPE,
    SCHEMAC_ERR_MISSING, // a required member was absent
    SCHEMAC_ERR_UNKNOWN, // an unknown member, where the schema closed the object
    SCHEMAC_ERR_ENUM,
    SCHEMAC_ERR_RANGE,
    SCHEMAC_ERR_AMBIGUOUS, // a union whose branch could not be determined
    SCHEMAC_ERR_SPACE, // the arena ran out
    SCHEMAC_ERR_DUPLICATE, // a declared member given twice, decoding or encoding
};

// Caller-supplied decode failure hook. Must longjmp or abort to stop decoding.
// at identifies the failure location; encoding uses the separate hook below.
void schemac_fail(const char *at, enum SchemacErr err);

#ifndef SCHEMAC__FAIL
#  define SCHEMAC__FAIL(at, err) schemac_fail((at), (err))
#endif
//#opt schemac_enc_fail
//# Standalone declaration; generated headers declare this hook separately.

void schemac_enc_fail(const char *what, enum SchemacErr err);

#ifndef SCHEMAC__ENC_FAIL
#  define SCHEMAC__ENC_FAIL(what, err) schemac_enc_fail((what), (err))
#endif
//#end

// --- memory ------------------------------------------------------------------

struct SchemacArena {
    char *beg, *end;
    // Optional growth hook: install a new block in beg/end and return 1,
    // or return 0 on failure. Existing allocations must remain valid.
    int  (*grow)(struct SchemacArena *a, size_t need);
    void  *grow_ctx;
};

// Fixed arena over caller-owned memory.
static inline struct SchemacArena schemac_arena(void *mem, size_t n)
{
    return (struct SchemacArena){.beg = (char *)mem, .end = (char *)mem + n};
}

static inline void *schemac__alloc(struct SchemacArena *a, size_t size,
                                  size_t align, size_t n)
{
    size_t want = size * n;
    if (n && want / n != size) {
        SCHEMAC__FAIL(a->beg, SCHEMAC_ERR_SPACE);
        return NULL;
    }

    size_t pad = (size_t)(-(uintptr_t)a->beg & (align - 1));
    if (want + pad > (size_t)(a->end - a->beg)) {
        if (!a->grow || !a->grow(a, want + align)) {
            SCHEMAC__FAIL(a->beg, SCHEMAC_ERR_SPACE);
            return NULL;
        }
        pad = (size_t)(-(uintptr_t)a->beg & (align - 1));
        if (want + pad > (size_t)(a->end - a->beg)) {
            SCHEMAC__FAIL(a->beg, SCHEMAC_ERR_SPACE);
            return NULL;
        }
    }
    char *p = a->beg + pad;
    a->beg += pad + want;
    return p;
}

#define SCHEMAC__NEW(a, T, n) ((T *)schemac__alloc((a), sizeof(T), alignof(T), (n)))

// --- decoding ----------------------------------------------------------------
// Validation rejects duplicate declared members with SCHEMAC_ERR_DUPLICATE.
// Without validation, the last declared value wins. Map entries and unknown
// members of open objects retain duplicates.

//#opt SCHEMAC__ONCE
// Track a declared member using word w and bit b in seen; at points to its key.
#define SCHEMAC__ONCE(seen, w, b, at) do {                                    \
        if ((seen)[(w)] & (UINT64_C(1) << (b)))                               \
            SCHEMAC__FAIL((at), SCHEMAC_ERR_DUPLICATE);                       \
        (seen)[(w)] |= UINT64_C(1) << (b);                                    \
    } while (0)
//#end

// Container bounds and member count, indexed by input offset.
struct Schemac__Count {
    uint32_t at; // offset of the opening bracket
    uint32_t end; // one past the closing bracket
    uint32_t n; // members; UINT32_MAX until the container closes
};

// Stack entry for an open container.
struct Schemac__Open {
    uint32_t slot; // its entry in the count table
    uint32_t len : 31; // members taken so far
    uint32_t obj : 1; // opened with '{' rather than '['
};

struct Schemac__Dec {
    char                  *p, *end;
    char                  *base; // for reporting offsets
    struct SchemacArena   *perm, *scratch;

    // Iterative scanner for container counts and extents, run on demand.
    char                  *scan_p;
    struct Schemac__Count *counts;
    uint32_t               count_n, count_cap, count_at;
    struct Schemac__Open  *open;
    uint32_t               open_cap;
    int                    scan_depth;
    uint8_t                scan_done;

    // Nonzero inside preserved regions; decoded values must not overwrite input.
    uint32_t               keep_depth;
};

// buf is modified during decoding and must outlive all decoded values.
// Scanning starts on demand.
SCHEMAC__API void schemac__dec_init(struct Schemac__Dec *d, char *buf, size_t n,
                                   struct SchemacArena *perm,
                                   struct SchemacArena *scratch);

// Count the current container's members, scanning as needed.
SCHEMAC__API uint32_t schemac__count(struct Schemac__Dec *d);

// Checks that nothing follows the value the parse read. Validation only.
SCHEMAC__API void schemac__dec_finish(struct Schemac__Dec *d);

static inline void schemac__ws(struct Schemac__Dec *d)
{
    while (d->p < d->end) {
        char c = *d->p;
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r') break;
        d->p++;
    }
}

static inline void schemac__byte(struct Schemac__Dec *d, char c)
{
#if SCHEMAC_VALIDATE
    if (d->p >= d->end || *d->p != c) SCHEMAC__FAIL(d->p, SCHEMAC_ERR_SYNTAX);
#else
    (void)c;
#endif
    d->p++;
}

// Decode and NUL-terminate a string in place, or in perm inside kept regions.
// The writer never overtakes the reader.
SCHEMAC__API struct SchemacStr   schemac__str  (struct Schemac__Dec *d);
SCHEMAC__API int64_t             schemac__i64  (struct Schemac__Dec *d);
//#opt schemac__u64
SCHEMAC__API uint64_t            schemac__u64  (struct Schemac__Dec *d);
//#end
//#opt schemac__f64
// Correctly rounded for mantissas up to 2^53 and exponents within +/-22.
// Other values may differ by a few ulp due to repeated rounding.
SCHEMAC__API double              schemac__f64  (struct Schemac__Dec *d);
//#end
//#opt schemac__bool
SCHEMAC__API int                 schemac__bool (struct Schemac__Dec *d);
//#end
//#opt schemac__null
SCHEMAC__API void                schemac__null (struct Schemac__Dec *d);
//#end
//#opt schemac__bytes
// base64, decoded in place: four characters become three bytes, so it fits.
SCHEMAC__API struct SchemacBytes schemac__bytes(struct Schemac__Dec *d);
//#end
//#opt schemac__raw
// Return the next value verbatim without modifying its bytes.
SCHEMAC__API struct SchemacRaw   schemac__raw  (struct Schemac__Dec *d);
//#end
SCHEMAC__API void                schemac__skip (struct Schemac__Dec *d);

// Read an object key without modifying input. Escaped keys use scratch.
// The result is not guaranteed to be NUL-terminated.
SCHEMAC__API struct SchemacStr   schemac__key  (struct Schemac__Dec *d);

//#opt schemac__mark
//# Keep mark and release in the same optional block.
// Saved parse and count cursors for rereading a value.
struct Schemac__Mark { char *p; uint32_t count_at; };

static inline struct Schemac__Mark schemac__mark(struct Schemac__Dec *d)
{
    return (struct Schemac__Mark){d->p, d->count_at};
}

static inline void schemac__release(struct Schemac__Dec *d,
                                   struct Schemac__Mark m)
{
    d->p = m.p;
    d->count_at = m.count_at;
}
//#end

//#opt schemac__keep
// Preserve the current object as a raw input span without moving the cursor.
// Until schemac__keep_end, strings and bytes decode into perm. Unknown members
// are skipped without copying; the original object remains available to encode.
SCHEMAC__API struct SchemacRaw schemac__keep(struct Schemac__Dec *d);

static inline void schemac__keep_end(struct Schemac__Dec *d)
{
    d->keep_depth--;
}
//#end

//#opt schemac__key_cstr
// NUL-terminate a key, copying to perm if its input region must be preserved.
static inline const char *schemac__key_cstr(struct Schemac__Dec *d,
                                           struct SchemacStr k)
{
    if (!d->keep_depth) {
        k.p[k.n] = '\0';
        return k.p;
    }
    char *copy = SCHEMAC__NEW(d->perm, char, k.n + 1);
    memcpy(copy, k.p, k.n);
    copy[k.n] = '\0';
    return copy;
}
//#end

//#opt schemac__peek_tag
// Read an object's string tag without modifying input or advancing the cursor.
SCHEMAC__API struct SchemacStr schemac__peek_tag(struct Schemac__Dec *d,
                                                const char *key,
                                                uint32_t key_n);
//#end
//#opt schemac__peek_keys
// Return a bit per matching key without advancing the cursor.
SCHEMAC__API uint64_t schemac__peek_keys(struct Schemac__Dec *d,
                                        const char *const *keys,
                                        const uint32_t *lens, uint32_t n);
//#end

//#opt schemac__is_null
// Consume null and return true if present.
static inline int schemac__is_null(struct Schemac__Dec *d)
{
    schemac__ws(d);
    if (d->end - d->p < 4 || memcmp(d->p, "null", 4) != 0) return 0;
    d->p += 4;
    return 1;
}
//#end

// --- encoding ----------------------------------------------------------------

// Write up to capacity and track the full required length without allocating.
// Output is compact by default. SCHEMAC_PRETTY enables indented output with
// leading separators.
#define SCHEMAC__ENC_NEST 32

struct Schemac__Enc {
    char  *p;
    size_t cap, len;

    // Container columns for pretty output. Deeper nesting reuses the last column.
    size_t line;
    uint16_t col[SCHEMAC__ENC_NEST];
    int      depth;
};

// Write to out; use null with zero capacity to measure output.
static inline struct Schemac__Enc schemac__enc(char *out, size_t cap)
{
    return (struct Schemac__Enc){.p = out, .cap = cap};
}

static inline void schemac__put(struct Schemac__Enc *e, const char *s, size_t n)
{
    if (e->len < e->cap) {
        size_t room = e->cap - e->len;
        memcpy(e->p + e->len, s, n < room ? n : room);
    }
    e->len += n;
}

static inline void schemac__putc(struct Schemac__Enc *e, char c)
{
    if (e->len < e->cap) e->p[e->len] = c;
    e->len++;
}

SCHEMAC__API void schemac__enc_str(struct Schemac__Enc *e, struct SchemacStr s);
SCHEMAC__API void schemac__enc_cstr(struct Schemac__Enc *e, const char *s);
SCHEMAC__API void schemac__enc_chars(struct Schemac__Enc *e, const char *s,
                                    size_t n);
SCHEMAC__API void schemac__enc_i64(struct Schemac__Enc *e, int64_t v);
//#opt schemac__enc_u64
SCHEMAC__API void schemac__enc_u64(struct Schemac__Enc *e, uint64_t v);
//#end
//#opt schemac__enc_f64
SCHEMAC__API void schemac__enc_f64(struct Schemac__Enc *e, double v);
//#end
//#opt schemac__enc_bytes
SCHEMAC__API void schemac__enc_bytes(struct Schemac__Enc *e,
                                    struct SchemacBytes b);
//#end
//#opt schemac__enc_raw
// Write a raw span, removing insignificant whitespace. With validation enabled,
// reject malformed JSON through the encoding failure hook.
SCHEMAC__API void schemac__enc_raw(struct Schemac__Enc *e, struct SchemacRaw r);
//#end

//#opt schemac__enc_raw_except
// Write raw object members except keys in skip. Declared fields have already
// been written from the struct. Update first to track comma insertion.
SCHEMAC__API void schemac__enc_raw_except(struct Schemac__Enc *e,
                                         struct SchemacRaw r,
                                         const char *const *skip,
                                         const uint32_t *lens,
                                         uint32_t n_skip, int *first);
//#end
