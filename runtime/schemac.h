//# Runtime for generated decoders and encoders.
//# Prefixes are rewritten in generated headers; this also builds standalone.
//# Optional blocks are emitted when their symbol is referenced (src/emit.c).
//# Keep block-only dependencies inside the block. Unconditional references,
//# including comments, prevent pruning. //# comments are not emitted.
//# No include guard: the generated header's covers it. Include once per unit.

#include <stdlib.h>

#include "shared.h"
#include "err.h"
#include "hooks.h"

#define SCHEMAC__FAIL(at, err) schemac_fail_hook((at), (err))
//#opt SCHEMAC__ENC_FAIL
#define SCHEMAC__ENC_FAIL(what, err) schemac_enc_fail_hook((what), (err))
//#end

// --- memory ------------------------------------------------------------------

static inline void *schemac__alloc(
    struct Arena *a, size_t size, size_t align, size_t n
) {
    size_t want = size * n;
    if (n && want / n != size) SCHEMAC__FAIL(a->beg, SCHEMAC_ERR_SPACE);

    size_t pad = (size_t)(-(uintptr_t)a->beg & (align - 1));
    if (want + pad > (size_t)(a->end - a->beg)) {
        if (!a->grow || !a->grow(a, want + align))
            SCHEMAC__FAIL(a->beg, SCHEMAC_ERR_SPACE);
        pad = (size_t)(-(uintptr_t)a->beg & (align - 1));
        if (want + pad > (size_t)(a->end - a->beg))
            SCHEMAC__FAIL(a->beg, SCHEMAC_ERR_SPACE);
    }
    char *p = a->beg + pad;
    a->beg += pad + want;
    return p;
}

#define SCHEMAC__NEW(a, T, n) \
    ((T *)schemac__alloc((a), sizeof(T), alignof(T), (n)))

// --- decoding ----------------------------------------------------------------
// Validation rejects duplicate declared members.
// Without validation, the last declared value wins. Map entries and unknown
// members of open objects retain duplicates.

//#opt SCHEMAC__ONCE
// Track a declared member using word w and bit b in seen; at points to its key.
#define SCHEMAC__ONCE(seen, w, b, at) do { \
        if ((seen)[(w)] & (UINT64_C(1) << (b))) \
            SCHEMAC__FAIL((at), SCHEMAC_ERR_DUPLICATE); \
        (seen)[(w)] |= UINT64_C(1) << (b); \
    } while (0)
//#end

//#opt schemac__count
// Count the current container's members, scanning as needed.
SCHEMAC__API uint32_t schemac__count(struct Schemac__Dec *d);
//#end

// Checks that nothing follows the value the parse read. Validation only.
SCHEMAC__API void schemac__dec_finish(struct Schemac__Dec *d);

static inline void schemac__byte(struct Schemac__Dec *d, char c) {
#if SCHEMAC_VALIDATE
    if (d->p >= d->end || *d->p != c) SCHEMAC__FAIL(d->p, SCHEMAC_ERR_SYNTAX);
#else
    (void)c;
#endif
    d->p++;
}

// Decode and NUL-terminate a string in place: the writer never overtakes the
// reader.
SCHEMAC__API struct Str schemac__str(struct Schemac__Dec *d);
//#opt schemac__i64
SCHEMAC__API int64_t schemac__i64(struct Schemac__Dec *d);
//#end
//#opt schemac__u64
SCHEMAC__API uint64_t schemac__u64(struct Schemac__Dec *d);
//#end
//#opt schemac__f64
// Correctly rounded for mantissas up to 2^53 and exponents within +/-22.
// Other values may differ by a few ulp due to repeated rounding.
SCHEMAC__API double schemac__f64(struct Schemac__Dec *d);
//#end
//#opt schemac__bool
SCHEMAC__API int schemac__bool(struct Schemac__Dec *d);
//#end
//#opt schemac__null
SCHEMAC__API void schemac__null(struct Schemac__Dec *d);
//#end
//#opt schemac__b64
// A string's base64 text, decoded over itself: four characters become three
// bytes.
SCHEMAC__API struct Bytes schemac__b64(struct Str s);
//#end
//#opt schemac__raw
// Return the next value verbatim without modifying its bytes.
SCHEMAC__API struct Raw schemac__raw(struct Schemac__Dec *d);
//#end
SCHEMAC__API void schemac__skip(struct Schemac__Dec *d);

// Read an object key without modifying input. Escaped keys use scratch.
// The result is not guaranteed to be NUL-terminated.
SCHEMAC__API struct Str schemac__key(struct Schemac__Dec *d);

//#opt schemac__mark
//# Keep mark and release in the same optional block.
// Saved parse and count cursors for rereading a value.
struct Schemac__Mark { char *p; uint32_t count_at; };

static inline struct Schemac__Mark schemac__mark(struct Schemac__Dec *d) {
    return (struct Schemac__Mark){d->p, d->count_at};
}

static inline void schemac__release(
    struct Schemac__Dec *d, struct Schemac__Mark m
) {
    d->p = m.p;
    d->count_at = m.count_at;
}
//#end

//#opt schemac__keep
// Preserve the current object as a raw input span without moving the cursor.
// Until schemac__keep_end, strings and bytes decode into perm. Unknown members
// are skipped without copying; the original object remains available to encode.
SCHEMAC__API struct Raw schemac__keep(struct Schemac__Dec *d);

static inline void schemac__keep_end(struct Schemac__Dec *d) {
    d->keep_depth--;
}
//#end

//#opt schemac__key_cstr
// Copy a key to perm as a C string. Escaped keys live in scratch, and others
// may lie in a preserved region.
static inline const char *schemac__key_cstr(
    struct Schemac__Dec *d, struct Str k
) {
    char *copy = SCHEMAC__NEW(d->perm, char, k.n + 1);
    memcpy(copy, k.p, k.n);
    copy[k.n] = '\0';
    return copy;
}
//#end

//#opt schemac__peek_tag
// Read an object's string tag without modifying input or advancing the cursor.
SCHEMAC__API struct Str schemac__peek_tag(
    struct Schemac__Dec *d, const char *key, uint32_t key_n
);
//#end
//#opt schemac__peek_keys
// Return a bit per matching key without advancing the cursor.
SCHEMAC__API uint64_t schemac__peek_keys(struct Schemac__Dec *d,
                                         const char *const *keys,
                                         const uint32_t *lens,
                                         uint32_t n);
//#end
//#opt schemac__extent
// The bounds of the container at the cursor, opening and closing bracket
// included. The cursor does not move.
SCHEMAC__API struct Raw schemac__extent(struct Schemac__Dec *d);
//#end
//#opt schemac_member
// The raw value of a member of the object a chooser was called from, found
// whatever order the members arrive in, or an empty span when it is absent.
// Reads no tables, so it cannot disturb the decode it interrupts. Keys are
// compared as written: an escaped key will not match.
SCHEMAC__API struct Raw schemac_member(struct Schemac__Dec *d,
                                       const char *key, uint32_t key_n);
//#end
//#opt schemac__undecided
// A union whose branches account for the same keys reached decoding with no
// CHOOSE macro defined for it. Nothing in the document can decide it, so this
// is a gap in the program rather than bad input: it traps instead of reporting
// through the failure hook, which a caller could catch and carry on from.
[[noreturn]] SCHEMAC__API void schemac__undecided(void);
//#end
//#opt schemac__cp_count
// Code points in a UTF-8 span, counted no further than `cap`, so a length bound
// costs time proportional to the bound and not to the string.
SCHEMAC__API uint32_t schemac__cp_count(const char *p, uint32_t n, uint32_t cap);
//#end
//#opt schemac__multiple_of
// Whether v divided by m is an integer, for multipleOf.
SCHEMAC__API bool schemac__multiple_of(double v, double m);
//#end
//#opt schemac__json_eq
// Whether two JSON texts denote the same value. Whitespace between tokens is
// insignificant, numbers compare by value rather than spelling, object members
// compare by key whatever order they arrive in, and strings compare by their
// unescaped text. Neither span is written to.
SCHEMAC__API bool schemac__json_eq(const char *a, uint32_t an,
                                   const char *b, uint32_t bn);
//#end
//#opt schemac__unique_items
// Whether every element of the array at the cursor is distinct under JSON
// equality, for uniqueItems. The cursor does not move.
SCHEMAC__API bool schemac__unique_items(struct Schemac__Dec *d);
//#end
//#opt schemac__bits
// How many of these bits are set, for ranking branches by the keys they
// declare. No builtin: the generated header stays portable C.
SCHEMAC__API uint32_t schemac__bits(uint64_t v);
//#end
//#opt schemac__enter
// Leave the cursor on the value of `key`, so a peek reads that member instead
// of the object holding it. Returns false, cursor unspecified, when the member
// is absent. Mark before, release after.
SCHEMAC__API bool schemac__enter(struct Schemac__Dec *d, const char *key,
                                uint32_t key_n);
//#end

//#opt schemac__is_null
// Consume null and return true if present.
static inline int schemac__is_null(struct Schemac__Dec *d) {
    schemac__ws(d);
    if (d->end - d->p < 4 || memcmp(d->p, "null", 4) != 0) return 0;
    d->p += 4;
    return 1;
}
//#end

// --- encoding ----------------------------------------------------------------

//#opt schemac__enc_u64
SCHEMAC__API void schemac__enc_u64(struct Schemac__Enc *e, uint64_t v);
//#end
//#opt schemac__enc_i64
SCHEMAC__API void schemac__enc_i64(struct Schemac__Enc *e, int64_t v);
//#end
//#opt schemac__enc_f64
SCHEMAC__API void schemac__enc_f64(struct Schemac__Enc *e, double v);
//#end
//#opt schemac__enc_bytes
SCHEMAC__API void schemac__enc_bytes(
    struct Schemac__Enc *e, struct Bytes b
);
//#end
//#opt schemac__enc_raw
// Write a raw span, removing insignificant whitespace. With validation enabled,
// reject malformed JSON through the encoding failure hook.
SCHEMAC__API void schemac__enc_raw(struct Schemac__Enc *e, struct Raw r);
//#end

//#opt schemac__enc_raw_except
// Write raw object members except keys in skip. Declared fields have already
// been written from the struct. Update first to track comma insertion.
SCHEMAC__API void schemac__enc_raw_except(struct Schemac__Enc *e,
                                          struct Raw r,
                                          const char *const *skip,
                                          const uint32_t *lens,
                                          uint32_t n_skip,
                                          int *first);
//#end
