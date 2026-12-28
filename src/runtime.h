//# src/emit.c pastes each //#part at its own place in the header, writes the includes
//# above the first itself, rewrites prefixes and drops //# comments. An //#opt block
//# is kept where its symbol is mentioned, even in a comment.
//# Include once per translation unit. Generated headers supply the guard, and omit the
//# prototypes: define a function before its first use. The parts called standalone are
//# for including these files as they are.

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

//# Where to unescape n bytes of text and leave the input be, or null if they are too
//# many for any name looked for. src/emit.c picks the place for each header.
#define SCHEMAC__SPARE(n) SCHEMAC__NEW(d->scratch, char, (n))

//#part values -----------------------------------------------------------------
//# Guard each type separately so generated headers can share it.
//#opt Bytes
#ifndef SCHEMAC__BYTES
#define SCHEMAC__BYTES
// Decoded base64 data may contain NUL bytes.
struct Bytes { unsigned char *p; uint32_t n; };
#endif

//#end
//#opt Raw
#ifndef SCHEMAC__RAW
#define SCHEMAC__RAW
// Raw JSON borrows the input buffer.
struct Raw { const char *p; uint32_t n; };
#endif

//#end

//#part err --------------------------------------------------------------------
//# Pruning unused errors changes enum values between generated headers.
enum SchemacErr {
    SCHEMAC_ERR_SYNTAX = 1,
//#opt SCHEMAC_ERR_DEPTH
    SCHEMAC_ERR_DEPTH,
//#end
//#opt SCHEMAC_ERR_UTF8
    SCHEMAC_ERR_UTF8,
//#end
//#opt SCHEMAC_ERR_TYPE
    SCHEMAC_ERR_TYPE,
//#end
//#opt SCHEMAC_ERR_MISSING
    SCHEMAC_ERR_MISSING, // missing required member
//#end
//#opt SCHEMAC_ERR_UNKNOWN
    SCHEMAC_ERR_UNKNOWN, // undeclared member in a closed object
//#end
//#opt SCHEMAC_ERR_ENUM
    SCHEMAC_ERR_ENUM,
//#end
//#opt SCHEMAC_ERR_PATTERN
    SCHEMAC_ERR_PATTERN, // pattern mismatch
//#end
//#opt SCHEMAC_ERR_RANGE
    SCHEMAC_ERR_RANGE,
//#end
//#opt SCHEMAC_ERR_AMBIGUOUS
    SCHEMAC_ERR_AMBIGUOUS, // cannot select a union branch
//#end
//#opt SCHEMAC_ERR_SPACE
    SCHEMAC_ERR_SPACE, // arena exhausted
//#end
//#opt SCHEMAC_ERR_DUPLICATE
    SCHEMAC_ERR_DUPLICATE, // duplicate member or uniqueItems violation
//#end
//#opt SCHEMAC_ERR_SCHEMA
    SCHEMAC_ERR_SCHEMA, // subschema validation failed
//#end
};

//#part hooks ------------------------------------------------------------------
// at points to the decode error. what identifies the value or key.
[[noreturn]] void schemac_fail_hook(const char *at, enum SchemacErr err);
//#opt SCHEMAC__ENC_FAIL
[[noreturn]] void schemac_enc_fail_hook(const char *what, enum SchemacErr err);
//#end

//#part arena ------------------------------------------------------------------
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

//#part shared -----------------------------------------------------------------
//# Generated headers share this code. Keep module-specific names out
//# of it, including comments (see src/emit.c).

//#opt schemac__api_fallback
#ifndef SCHEMAC__API
#  define SCHEMAC__API
#endif
//#end
//#opt SCHEMAC__STRUCT

// C++ knows a nested struct by an alias, which takes no keyword.
#ifndef SCHEMAC__STRUCT
#  ifdef __cplusplus
#    define SCHEMAC__STRUCT
#  else
#    define SCHEMAC__STRUCT struct
#  endif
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

struct Schemac__Count {
    uint32_t at;  // offset of the opening bracket
    uint32_t end; // one past the closing bracket
    uint32_t n;
};

struct Schemac__Dec {
    char *p, *base;  // counts are offsets from the base
    const char *end; // there is no NUL before here, as far as schemac__look has been
    struct Arena *data, *scratch; // null where the header has no use for one

    struct Schemac__Count *counts; // the containers scanned, in order
    uint32_t count_n, count_cap, count_at, verdict_cap;
    uint8_t *verdicts; // by container, then recursive type: 0 unknown, 1 no, 2 yes

    uint32_t depth; // recursive values open
    uint32_t keep_depth; // preserve input while nonzero
    uint32_t len, nuls; // of the last string or key: bytes, and \u0000 kept

    char *peek; // room to unescape a name, without an arena
    const char *obj; // the enclosing object, for choosers
};

static inline struct Schemac__Dec schemac__dec(
    char *buf, struct Arena *data, struct Arena *scratch
) {
    struct Schemac__Dec d = {};
    d.p = d.base = buf;
    d.end     = buf;
    d.data    = data;
    d.scratch = scratch;
    return d;
}

#define SCHEMAC__ONES  UINT64_C(0x0101010101010101)
#define SCHEMAC__HIGHS UINT64_C(0x8080808080808080)

// Skip whitespace, and quickly where it is indentation. Out of line, or loops over
// arrays grow too big for compilers to inline.
[[gnu::noinline, maybe_unused]] static char *schemac__ws_run(
    const char *p, const char *end
) {
    if (*p == ' ' && end - p > 1 && (unsigned char)p[1] > ' ') return (char *)p + 1;
    for (; p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r'); p++)
        for (uint64_t v; end - p > 8 && p[1] == ' '; p += 8) {
            memcpy(&v, p + 1, 8);
            v ^= SCHEMAC__ONES * ' ';
            if (v && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__) p += __builtin_ctzll(v) >> 3;
            if (v) break;
        }
    return (char *)p;
}

static inline char *schemac__ws_end(const char *p, const char *end) {
    return p < end && (unsigned char)*p <= ' ' ? schemac__ws_run(p, end) : (char *)p;
}

// Move end on, in short steps as other documents may follow this one, and return
// whether n bytes from p precede the NUL.
[[gnu::noinline, maybe_unused]] static bool schemac__look(
    const char **end, const char *p, ptrdiff_t n
) {
    const char *nul = (const char *)memchr(p, '\0', 1024);
    *end = nul ? nul : p + 1024;
    return *end - p >= n;
}

static inline bool schemac__has(const char **end, const char *p, ptrdiff_t n) {
    return *end - p >= n || schemac__look(end, p, n);
}

// Skip whitespace in text that ends with a NUL.
static inline char *schemac__space_end(const char *p, const char **end) {
    while ((unsigned char)*p <= ' ' &&
           (p = schemac__ws_run(p, *end)) >= *end && schemac__has(end, p, 1));
    return (char *)p;
}

static inline void schemac__ws(struct Schemac__Dec *d) {
    d->p = schemac__space_end(d->p, &d->end);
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
    char   last; // of the text that schemac__json wrote
    const char *seen, *seen_end; // the longest kept object just written
#ifdef SCHEMAC_PRETTY
    // Nested containers beyond the column table reuse its last column.
    size_t line, col[SCHEMAC__ENC_NEST];
    int    depth;
#endif
};

// Like snprintf: keep a byte for the NUL, and measure when cap is 0.
static inline struct Schemac__Enc schemac__enc(char *out, size_t cap) {
    struct Schemac__Enc e = {};
    e.p   = cap ? out : NULL;
    e.cap = cap ? cap - 1 : 0;
    return e;
}

static inline size_t schemac__enc_end(struct Schemac__Enc *e) {
    if (e->p) e->p[e->len < e->cap ? e->len : e->cap] = 0;
    return e->len;
}

[[gnu::noinline]] static void schemac__put_part(
    struct Schemac__Enc *e, const char *s, size_t at
) {
    if (at < e->cap) memcpy(e->p + at, s, e->cap - at);
}

static inline void schemac__put(
    struct Schemac__Enc *e, const char *s, size_t n
) {
    size_t at = e->len;
    e->len += n;
    if (e->len < e->cap) memcpy(e->p + at, s, n);
    else schemac__put_part(e, s, at);
}

static inline void schemac__putc(struct Schemac__Enc *e, char c) {
    if (e->len < e->cap) e->p[e->len] = c;
    e->len++;
}

SCHEMAC__API void schemac__enc_cstr(struct Schemac__Enc *e, const char *s);
#endif

//#part runtime ----------------------------------------------------------------
#define SCHEMAC__FAIL(at, err) schemac_fail_hook((at), (err))
//#opt SCHEMAC__ENC_FAIL
#define SCHEMAC__ENC_FAIL(what, err) schemac_enc_fail_hook((what), (err))
//#end

//#opt SCHEMAC__NEW
//#opt SCHEMAC__NEW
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
//#end

//#opt SCHEMAC__PUSH
// Room for v[n], where v is the last thing allocated in a.
static inline void *schemac__push(
    struct Arena *a, void *v, size_t n, size_t size, size_t align
) {
    if ((size_t)(a->end - a->beg) < size) {
        void *old = v;
        v = schemac__alloc(a, size, align, 2 * n + 1);
        if (n) memcpy(v, old, n * size);
        a->beg = (char *)v + n * size;
    }
    a->beg += size;
    return v;
}

#define SCHEMAC__PUSH(a, v, n) \
    ((__typeof__(v))schemac__push((a), (v), (n), sizeof *(v), alignof(__typeof__(*(v)))))
//#end
//#end

//#opt schemac__is
// Whether the key k is name, whose bit in seen is then set. Validation rejects
// duplicates; without it, the last value wins. Map entries and unknown members
// retain duplicates. Unless told to inline this, gcc calls it.
[[gnu::always_inline]] static inline bool schemac__is(
    const char *k, const char *name, size_t n, uint64_t *seen, int bit
) {
    if (memcmp(k, name, n) != 0) return false;
    if (SCHEMAC_VALIDATE && (*seen >> bit & 1))
        SCHEMAC__FAIL(k, SCHEMAC_ERR_DUPLICATE);
    *seen |= UINT64_C(1) << bit;
    return true;
}
//#end

//#opt schemac__must_be
// Require the key k to be name, and set its bit in seen. Validation rejects
// duplicates; without it, k is not compared and the last value wins. Unless told
// to inline this, gcc calls it.
[[gnu::always_inline]] static inline void schemac__must_be(
    const char *k, const char *name, size_t n, uint64_t *seen, int bit
) {
    if (!schemac__spells(k, name, n)) SCHEMAC__FAIL(k, SCHEMAC_ERR_UNKNOWN);
    if (SCHEMAC_VALIDATE && (*seen >> bit & 1))
        SCHEMAC__FAIL(k, SCHEMAC_ERR_DUPLICATE);
    *seen |= UINT64_C(1) << bit;
}
//#end

//#opt schemac__count
SCHEMAC__API uint32_t schemac__count(struct Schemac__Dec *d);
//#end

static inline void schemac__byte(struct Schemac__Dec *d, char c) {
    if (SCHEMAC_VALIDATE ? *d->p != c : !*d->p)
        SCHEMAC__FAIL(d->p, SCHEMAC_ERR_SYNTAX);
    d->p++;
}

//#opt schemac__need
// At the end of an object, all of want, its required members, must have been seen.
static inline void schemac__need(struct Schemac__Dec *d, uint64_t seen, uint64_t want) {
    if (SCHEMAC_VALIDATE && (seen & want) != want)
        SCHEMAC__FAIL(d->p, SCHEMAC_ERR_MISSING);
}
//#end

//#opt schemac__more
// Step to element or member i and return true, or past the closing bracket and
// return false.
static inline bool schemac__more(struct Schemac__Dec *d, uint32_t i, char close) {
    schemac__ws(d);
    if (!i) {
        schemac__byte(d, (char)(close - 2)); // [ and ], as { and }, are 2 apart
        schemac__ws(d);
    }
    if (!*d->p) SCHEMAC__FAIL(d->p, SCHEMAC_ERR_SYNTAX);
    if (*d->p == close) {
        d->p++;
        return false;
    }
    if (!i) return true;
    schemac__byte(d, ',');
    schemac__ws(d);
    if (SCHEMAC_VALIDATE && *d->p == close)
        SCHEMAC__FAIL(d->p, SCHEMAC_ERR_SYNTAX);
    return true;
}
//#end

SCHEMAC__API char *schemac__str(struct Schemac__Dec *d);
//#opt schemac__str_into
SCHEMAC__API void schemac__str_into(
    struct Schemac__Dec *d, const char *s, char *out, size_t size
);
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
SCHEMAC__API struct Bytes schemac__b64(struct Schemac__Dec *d, char *s);
//#end
//#opt schemac__bytes_into
SCHEMAC__API uint32_t schemac__bytes_into(
    struct Schemac__Dec *d, char *s, unsigned char *out, size_t size
);
//#end
//#opt schemac__raw
SCHEMAC__API struct Raw schemac__raw(struct Schemac__Dec *d);
//#end
//#opt schemac__skip
SCHEMAC__API void schemac__skip(struct Schemac__Dec *d);
//#end
//#opt schemac__const
SCHEMAC__API void schemac__const(struct Schemac__Dec *d, const char *s, uint32_t n);
//#end

//#opt schemac__key
SCHEMAC__API char *schemac__key(struct Schemac__Dec *d);
//#end

//#opt schemac__first_key
SCHEMAC__API char *schemac__first_key(struct Schemac__Dec *d);
SCHEMAC__API char *schemac__next_key(struct Schemac__Dec *d);
//#end

//#opt d->counts
// Move to the first container scanned at or after the cursor.
static inline void schemac__seek(struct Schemac__Dec *d) {
    uint32_t p = (uint32_t)(d->p - d->base);
    while (d->count_at < d->count_n && d->counts[d->count_at].at < p) d->count_at++;
}
//#end

//#opt schemac__mark
// Saved parse and count cursors for rereading a value.
struct Schemac__Mark { char *p; uint32_t count_at; };

static inline struct Schemac__Mark schemac__mark(struct Schemac__Dec *d) {
//#opt d->counts
    schemac__seek(d); // now, or each element of an array would start from the first
//#end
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
// A key lasts until the next one, and may lack a NUL. Copy it to data.
static inline const char *schemac__key_cstr(
    struct Schemac__Dec *d, const char *k
) {
    char *copy = SCHEMAC__NEW(d->data, char, d->len + 1);
    memcpy(copy, k, d->len);
    copy[d->len] = '\0';
    return copy;
}
//#end

//#opt schemac__peek_tag
SCHEMAC__API const char *schemac__peek_tag(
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
//#opt schemac__cp_count
SCHEMAC__API uint32_t schemac__cp_count(const struct Schemac__Dec *d, const char *s,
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
    if (!schemac__has(&d->end, d->p, 4) || memcmp(d->p, "null", 4) != 0) return 0;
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

//#part defaults ---------------------------------------------------------------
//# SCHEMAC_DEFAULTS can appear on a second include, outside the guard.
#ifdef SCHEMAC_DEFAULTS
#include <stdlib.h>

#ifndef SCHEMAC__HEAP
#define SCHEMAC__HEAP

// Decoded pointers must stay valid, so growth links blocks through grow_ctx.
struct Schemac__Block { struct Schemac__Block *prev; size_t size; };

static inline int schemac__heap_grow(struct Arena *a, size_t need) {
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

static inline struct Arena heap(void) {
    struct Arena a = {};
    a.grow = schemac__heap_grow;
    return a;
}

static inline void heap_free(struct Arena *a) {
    struct Schemac__Block *b = (struct Schemac__Block *)a->grow_ctx;
    while (b) {
        struct Schemac__Block *prev = b->prev;
        free(b);
        b = prev;
    }
    *a = heap();
}
#endif
#endif
