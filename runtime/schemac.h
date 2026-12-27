//# Include once per translation unit. Generated headers supply the guard.
//# src/emit.c rewrites prefixes and drops //# comments. Any other mention
//# of an optional symbol, even in a comment, keeps its block.
//# Generated headers omit the prototypes: define a function before its first use.

#include <stdlib.h>

#include "shared.h"
#include "err.h"
#include "hooks.h"

#define SCHEMAC__FAIL(at, err) schemac_fail_hook((at), (err))
//#opt SCHEMAC__ENC_FAIL
#define SCHEMAC__ENC_FAIL(what, err) schemac_enc_fail_hook((what), (err))
//#end

//# No bytes still get an address: a null pointer means absent.
static inline void *schemac__alloc(
    struct Arena *a, size_t size, size_t align, size_t n
) {
    size_t want = size * n;
    if (n && want / n != size) SCHEMAC__FAIL(a->beg, SCHEMAC_ERR_SPACE);

    size_t pad = (size_t)(-(uintptr_t)a->beg & (align - 1));
    if (!a->beg || want + pad > (size_t)(a->end - a->beg)) {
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

// Validation rejects duplicate declared members.
// Without validation, the last declared value wins. Map entries and unknown
// members of open objects retain duplicates.

//#opt SCHEMAC__ONCE
#define SCHEMAC__ONCE(seen, w, b, at) do { \
        if (SCHEMAC_VALIDATE && ((seen)[(w)] & (UINT64_C(1) << (b)))) \
            SCHEMAC__FAIL((at), SCHEMAC_ERR_DUPLICATE); \
        (seen)[(w)] |= UINT64_C(1) << (b); \
    } while (0)
//#end

//#opt schemac__count
SCHEMAC__API uint32_t schemac__count(struct Schemac__Dec *d);
//#end

SCHEMAC__API void schemac__dec_finish(struct Schemac__Dec *d);

static inline void schemac__byte(struct Schemac__Dec *d, char c) {
    if (SCHEMAC_VALIDATE && (d->p >= d->end || *d->p != c))
        SCHEMAC__FAIL(d->p, SCHEMAC_ERR_SYNTAX);
    d->p++;
}

SCHEMAC__API struct Schemac__Str schemac__str(struct Schemac__Dec *d);
//#opt schemac__str_into
SCHEMAC__API void schemac__str_into(struct Schemac__Str s, char *out, size_t size);
//#end
//#opt schemac__i64
SCHEMAC__API int64_t schemac__i64(struct Schemac__Dec *d);
//#end
//#opt schemac__u64
SCHEMAC__API uint64_t schemac__u64(struct Schemac__Dec *d);
//#end
//#opt schemac__i8
SCHEMAC__API int8_t schemac__i8(struct Schemac__Dec *d);
//#end
//#opt schemac__i16
SCHEMAC__API int16_t schemac__i16(struct Schemac__Dec *d);
//#end
//#opt schemac__i32
SCHEMAC__API int32_t schemac__i32(struct Schemac__Dec *d);
//#end
//#opt schemac__u8
SCHEMAC__API uint8_t schemac__u8(struct Schemac__Dec *d);
//#end
//#opt schemac__u16
SCHEMAC__API uint16_t schemac__u16(struct Schemac__Dec *d);
//#end
//#opt schemac__u32
SCHEMAC__API uint32_t schemac__u32(struct Schemac__Dec *d);
//#end
//#opt schemac__real
SCHEMAC__API double schemac__real(struct Schemac__Dec *d, int bits);
//#end

//#opt schemac__bool
SCHEMAC__API int schemac__bool(struct Schemac__Dec *d);
//#end
//#opt schemac__null
SCHEMAC__API void schemac__null(struct Schemac__Dec *d);
//#end
//#opt schemac__b64
SCHEMAC__API struct Bytes schemac__b64(struct Schemac__Str s);
//#end
//#opt schemac__bytes_into
SCHEMAC__API uint32_t schemac__bytes_into(
    struct Schemac__Str s, unsigned char *out, size_t size
);
//#end
//#opt schemac__raw
SCHEMAC__API struct Raw schemac__raw(struct Schemac__Dec *d);
//#end
SCHEMAC__API void schemac__skip(struct Schemac__Dec *d);
//#opt schemac__const
SCHEMAC__API void schemac__const(struct Schemac__Dec *d, const char *s, uint32_t n);
//#end

SCHEMAC__API struct Schemac__Str schemac__key(struct Schemac__Dec *d);

//#opt schemac__first_key
SCHEMAC__API struct Schemac__Str schemac__first_key(struct Schemac__Dec *d);
SCHEMAC__API struct Schemac__Str schemac__next_key(struct Schemac__Dec *d);
//#end

//#opt schemac__mark
// Saved parse and count cursors for rereading a value.
struct Schemac__Mark { char *p; uint32_t count_at; };

static inline struct Schemac__Mark schemac__mark(struct Schemac__Dec *d) {
    struct Schemac__Mark m = {d->p, d->count_at};
    return m;
}

static inline void schemac__release(
    struct Schemac__Dec *d, struct Schemac__Mark m
) {
    d->p = m.p;
    d->count_at = m.count_at;
}
//#end

//#opt schemac__keep
SCHEMAC__API struct Raw schemac__keep(struct Schemac__Dec *d);

static inline void schemac__keep_end(struct Schemac__Dec *d) {
    d->keep_depth--;
}
//#end

//#opt schemac__key_cstr
// Keys may point into scratch or preserved input. Copy them to perm.
static inline const char *schemac__key_cstr(
    struct Schemac__Dec *d, struct Schemac__Str k
) {
    char *copy = SCHEMAC__NEW(d->perm, char, k.n + 1);
    memcpy(copy, k.p, k.n);
    copy[k.n] = '\0';
    return copy;
}
//#end

//#opt schemac__peek_tag
SCHEMAC__API struct Schemac__Str schemac__peek_tag(
    struct Schemac__Dec *d, const char *key, uint32_t key_n
);
//#end
//#opt schemac__peek_keys
SCHEMAC__API uint64_t schemac__peek_keys(struct Schemac__Dec *d,
                                         const char *const *keys,
                                         const uint32_t *lens,
                                         uint32_t n);
//#end
//#opt schemac__extent
SCHEMAC__API struct Raw schemac__extent(struct Schemac__Dec *d);
//#end
//#opt schemac_member
SCHEMAC__API struct Raw schemac_member(struct Schemac__Dec *d,
                                       const char *key, uint32_t key_n);
//#end
//#opt schemac__undecided
[[noreturn]] SCHEMAC__API void schemac__undecided(void);
//#end
//#opt schemac__cp_count
SCHEMAC__API uint32_t schemac__cp_count(const struct Schemac__Dec *d, struct Schemac__Str s,
                                        uint32_t cap);
//#end
//#opt schemac__multiple_of
SCHEMAC__API bool schemac__multiple_of(const char *p, const char *end, uint64_t m,
                                       int exp);
//#end
//#opt schemac__json_eq
SCHEMAC__API bool schemac__json_eq(const char *a, uint32_t an,
                                   const char *b, uint32_t bn);
//#end
//#opt schemac__unique
SCHEMAC__API bool schemac__unique(const char *p, const char *end, struct Arena *s);
//#end
//#opt schemac__unique_items
SCHEMAC__API bool schemac__unique_items(struct Schemac__Dec *d);
//#end
//#opt schemac__bits
SCHEMAC__API uint32_t schemac__bits(uint64_t v);
//#end
//#opt schemac__enter
SCHEMAC__API bool schemac__enter(struct Schemac__Dec *d, const char *key,
                                uint32_t key_n);
//#end

//#opt schemac__is_null
static inline int schemac__is_null(struct Schemac__Dec *d) {
    schemac__ws(d);
    if (d->end - d->p < 4 || memcmp(d->p, "null", 4) != 0) return 0;
    d->p += 4;
    return 1;
}
//#end

//#opt schemac__enc_inline
SCHEMAC__API void schemac__enc_inline(
    struct Schemac__Enc *e, const char *s, size_t size
);
//#end
//#opt schemac__enc_u64
SCHEMAC__API void schemac__enc_u64(struct Schemac__Enc *e, uint64_t v);
//#end
//#opt schemac__enc_i64
SCHEMAC__API void schemac__enc_i64(struct Schemac__Enc *e, int64_t v);
//#end
//#opt schemac__enc_real
SCHEMAC__API void schemac__enc_real(struct Schemac__Enc *e, double v, int bits);
//#end

//#opt schemac__enc_bytes
SCHEMAC__API void schemac__enc_bytes(
    struct Schemac__Enc *e, struct Bytes b
);
//#end
//#opt schemac__enc_raw
SCHEMAC__API void schemac__enc_raw(struct Schemac__Enc *e, struct Raw r);
//#end

//#opt schemac__enc_raw_except
SCHEMAC__API void schemac__enc_raw_except(struct Schemac__Enc *e,
                                          struct Raw r,
                                          const char *const *skip,
                                          const uint32_t *lens,
                                          uint32_t n_skip,
                                          bool (*routed)(const void *,
                                                         const char *,
                                                         const char *),
                                          const void *self);
//#end

//# Span validators report invalid input without calling failure hooks.
//# They read [p, end) without modifying it.

//#opt schemac__val_ws
static inline const char *schemac__val_ws(const char *p, const char *end) {
    for (; p < end; p++)
        if (*p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') break;
    return p;
}
//#end

//#opt schemac__val_str_end
SCHEMAC__API const char *schemac__val_str_end(const char *p, const char *end);
//#end

//#opt schemac__val_num_end
SCHEMAC__API const char *schemac__val_num_end(const char *p, const char *end);
//#end

//#opt schemac__val_int
SCHEMAC__API const char *schemac__val_int(const char *p, const char *end,
                                          bool below, bool above, uint64_t *mag,
                                          bool *neg);
//#end

//#opt schemac__val_f64
SCHEMAC__API double schemac__val_f64(const char *p, const char *end);
//#end

//#opt schemac__val_end
SCHEMAC__API const char *schemac__val_end(const char *p, const char *end,
                                          int depth);
//#end

//#opt schemac__val_next
//# Read decoded bytes without modifying the string.
struct Schemac__ValStr {
    const char   *p, *end;
    unsigned char buf[4]; // one code point
    uint32_t      n, at;
};

static inline struct Schemac__ValStr schemac__val_bytes(const char *p,
                                                        const char *end) {
    struct Schemac__ValStr s = {p + 1, end, {0}, 0, 0};
    return s;
}

SCHEMAC__API int32_t schemac__val_next(struct Schemac__ValStr *s);
//#end

//#opt schemac__val_cps
SCHEMAC__API uint32_t schemac__val_cps(const char *p, const char *end,
                                       uint32_t cap);
//#end

//#opt schemac__val_is
SCHEMAC__API bool schemac__val_is(const char *p, const char *end,
                                  const char *lit, uint32_t n);
//#end

//#opt schemac__val_b64
SCHEMAC__API bool schemac__val_b64(const char *p, const char *end);
//#end

//#opt schemac__val_names
SCHEMAC__API bool schemac__val_names(
    const char *p, const char *end, int depth,
    const char *(*name)(const char *, const char *, int, struct Arena *),
    struct Arena *s);
//#end

//#opt schemac__val_tag
SCHEMAC__API const char *schemac__val_tag(const char *p, const char *end,
                                          const char *key, uint32_t key_n,
                                          const char **te);
//#end

//#opt schemac__val_enter
SCHEMAC__API const char *schemac__val_enter(const char *p, const char *end,
                                            const char *key, uint32_t key_n);
//#end

//#opt schemac__val_match
SCHEMAC__API bool schemac__val_match(const char *p, const char *end,
                                     bool (*re)(const char *, uint32_t),
                                     struct Arena *scratch);
//#end

//#opt schemac__val_count
SCHEMAC__API int64_t schemac__val_count(
    const char *p, const char *end, int depth, struct Arena *s,
    const char *(*is)(const char *, const char *, int, struct Arena *));
//#end

//#opt schemac__val_unique
SCHEMAC__API bool schemac__val_unique(const char *p, const char *end, int depth,
                                      struct Arena *s);
//#end
