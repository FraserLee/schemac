// Runtime for generated decoders and encoders. Emitted into the generated
// header with SCHEMAC/schemac_ rewritten to the schema's prefix; also compiles
// and is tested standalone.
//
// Nothing here allocates: the caller owns the input buffer, which is rewritten
// in place, and two bump arenas.
#ifndef SCHEMAC_RUNTIME_H
#define SCHEMAC_RUNTIME_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

// Validation is an assertion about the peer, so it follows NDEBUG. Override
// either way with -DSCHEMAC_VALIDATE=1 or =0.
//
// A release build therefore trusts whatever it is sent. A server reading
// untrusted traffic wants -DSCHEMAC_VALIDATE=1.
#ifndef SCHEMAC_VALIDATE
#  ifdef NDEBUG
#    define SCHEMAC_VALIDATE 0
#  else
#    define SCHEMAC_VALIDATE 1
#  endif
#endif

// `static` when emitted into a generated header, so the compiler can inline
// and dead-strip across the boundary. Empty when built standalone.
#ifndef SCHEMAC__API
#  define SCHEMAC__API
#endif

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
    SCHEMAC_ERR_DUPLICATE, // a member would be written twice
};

// Supplied by the caller; may log, longjmp, or abort, but must not return
// normally if it wants the decode abandoned. Generated code calls it instead of
// threading an error return through every function.
void schemac_fail(const char *at, enum SchemacErr err);

#ifndef SCHEMAC__FAIL
#  define SCHEMAC__FAIL(at, err) schemac_fail((at), (err))
#endif

// --- memory ------------------------------------------------------------------

struct SchemacArena {
    char *beg, *end;
    // Optional. Called when a request does not fit; should install a fresh
    // block in beg/end and return 1, or return 0 to fail the decode. Blocks
    // already handed out are never moved, because decoded values point into
    // them -- which is why this chains rather than reallocating.
    int  (*grow)(struct SchemacArena *a, size_t need);
    void  *grow_ctx;
};

// An arena over memory you already have. Worth having because the struct grew
// an optional growth hook, and writing it out positionally now warns.
static inline struct SchemacArena schemac_arena(void *mem, size_t n)
{
    return (struct SchemacArena){.beg = (char *)mem, .end = (char *)mem + n};
}

static inline void *schemac_alloc(struct SchemacArena *a, size_t size,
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

#define SCHEMAC__NEW(a, T, n) ((T *)schemac_alloc((a), sizeof(T), _Alignof(T), (n)))

// --- values ------------------------------------------------------------------
//
// A null pointer means the member was not in the document; a non-null one with
// nothing behind it means it was there and empty. Every span works this way --
// a string, a byte array, a raw region, an array, a map -- which is why none of
// them carries a presence bit. The encoder reads the same invariant back: an
// optional member with a null pointer is left out, and a required one with a
// null pointer is a bug rather than an empty value.
//
// A decode zeroes every byte of the struct it writes into, padding included, so
// a struct that holds nothing compares equal to a zeroed one.
//
// A JSON string member is a plain `const char *`. The decoder unescapes in
// place and writes the terminator over the closing quote, so `"add"` goes in as
// a literal and comes back out as one, with no length to carry. Inside a region
// kept for a lossless echo it goes to perm instead, because there the input has
// to survive as it arrived -- see schemac_keep.
//
// That leaves one escape undecoded: \u0000 stays as its six characters. A NUL
// in the middle of the bytes would end the string early for every reader, so
// those six pass straight back out instead and the document round-trips.
// \u0000 is the only route to U+0000 in a JSON string -- a raw control byte is
// invalid and refused -- so this is the whole of the exception.

// Points into the input buffer, which the decoder rewrote in place. p[n] is
// always '\0'.
struct SchemacStr { char *p; uint32_t n; };
// Base64 in the document, bytes here. Binary, so it holds NULs legitimately and
// keeps its length.
struct SchemacBytes { unsigned char *p; uint32_t n; };
// Undecoded JSON, verbatim and not a string. Valid only as long as the input
// buffer is.
struct SchemacRaw { const char *p; uint32_t n; };

// --- decoding ----------------------------------------------------------------

// Where a container starts, and how many members it holds once it closes.
// Keyed by position rather than by sequence, so a decoder that skips a region
// needs no bookkeeping to stay in step, and only the decoders that actually
// need a count ask for one.
struct Schemac__Count {
    uint32_t at; // offset of the opening bracket
    uint32_t end; // one past the closing bracket
    uint32_t n; // members; UINT32_MAX until the container closes
};

// A container the scan has opened and not yet closed. One bit for which
// bracket closes it keeps this to eight bytes, so the stack is smaller at
// every depth than the three parallel arrays it replaces.
struct Schemac__Open {
    uint32_t slot; // its entry in the count table
    uint32_t len : 31; // members taken so far
    uint32_t obj : 1; // opened with '{' rather than '['
};

struct Schemac__Dec {
    char                  *p, *end;
    char                  *base; // for reporting offsets
    struct SchemacArena   *perm, *scratch;

    // Runs ahead of the parse, far enough to have closed whatever container
    // it is about to size and no further. Resumable rather than recursive:
    // the nesting it tracks belongs to the input, not to the schema.
    char                  *scan_p;
    struct Schemac__Count *counts;
    uint32_t               count_n, count_cap, count_at;
    struct Schemac__Open  *open;
    uint32_t               open_cap;
    int                    scan_depth;
    uint8_t                scan_done, root_done;

    // Nesting of the kept regions the cursor is inside. Non-zero means the
    // input must survive exactly as it arrived, so the decoders that would
    // otherwise rewrite it write somewhere else instead. See schemac_keep.
    uint32_t               keep_depth;
};

// `buf` is mutated by decoding and must outlive every value decoded from it.
// Nothing is scanned yet: the scan happens as the parse asks for it.
SCHEMAC__API void schemac_dec_init(struct Schemac__Dec *d, char *buf, size_t n,
                                   struct SchemacArena *perm,
                                   struct SchemacArena *scratch);

// Members of the container at the cursor, driving the scanner as far as it
// takes to know. Only arrays and maps need this; an object is driven by its
// keys and ended by '}'.
SCHEMAC__API uint32_t schemac_count(struct Schemac__Dec *d);

// Scans whatever the parse did not reach, so a malformed tail is still
// caught. Validation only.
SCHEMAC__API void schemac_dec_finish(struct Schemac__Dec *d);

static inline void schemac_ws(struct Schemac__Dec *d)
{
    while (d->p < d->end) {
        char c = *d->p;
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r') break;
        d->p++;
    }
}

static inline void schemac_byte(struct Schemac__Dec *d, char c)
{
#if SCHEMAC_VALIDATE
    if (d->p >= d->end || *d->p != c) SCHEMAC__FAIL(d->p, SCHEMAC_ERR_SYNTAX);
#else
    (void)c;
#endif
    d->p++;
}

// The string body, unescaped in place and NUL-terminated over the closing
// quote. Every escape shrinks, so the writer never overtakes the reader.
SCHEMAC__API struct SchemacStr   schemac_str  (struct Schemac__Dec *d);
SCHEMAC__API int64_t             schemac_i64  (struct Schemac__Dec *d);
SCHEMAC__API uint64_t            schemac_u64  (struct Schemac__Dec *d);
// Bit-exact when the mantissa fits in 2^53 -- any 15 digits -- and the
// exponent is within +/-22. Outside that it is within a few ulp: above 2^53
// the mantissa rounds once on the way to a double and again when scaled.
// Correct rounding everywhere would mean a 128-bit power table.
SCHEMAC__API double              schemac_f64  (struct Schemac__Dec *d);
SCHEMAC__API int                 schemac_bool (struct Schemac__Dec *d);
SCHEMAC__API void                schemac_null (struct Schemac__Dec *d);
// base64, decoded in place: four characters become three bytes, so it fits.
SCHEMAC__API struct SchemacBytes schemac_bytes(struct Schemac__Dec *d);
// The next value's bytes, verbatim and unparsed. Nothing inside is rewritten,
// so the span stays re-encodable.
SCHEMAC__API struct SchemacRaw   schemac_raw  (struct Schemac__Dec *d);
SCHEMAC__API void                schemac_skip (struct Schemac__Dec *d);

// An object key. Not NUL-terminated and not rewritten in place: a key inside a
// region that may be handed back raw must survive untouched. A key containing
// an escape -- legal, and essentially unseen in practice -- is unescaped into
// scratch instead, so comparisons stay correct either way.
SCHEMAC__API struct SchemacStr   schemac_key  (struct Schemac__Dec *d);

// Walks the keys of the object at the cursor without writing anything and
// without moving it, so a union can decide which branch it is holding before
// decoding into that branch directly.
//
// schemac_peek_tag leaves the cursor alone and returns the string value found at
// `key`; schemac_peek_keys returns a bit per key in `keys` that is present.
// A saved position. Restoring one makes everything in between invisible to the
// walk that follows, which is how a value can be looked at twice.
struct Schemac__Mark { char *p; uint32_t count_at; };

static inline struct Schemac__Mark schemac_mark(struct Schemac__Dec *d)
{
    return (struct Schemac__Mark){d->p, d->count_at};
}

static inline void schemac_release(struct Schemac__Dec *d,
                                   struct Schemac__Mark m)
{
    d->p = m.p;
    d->count_at = m.count_at;
}

// The bytes of the object at the cursor, for an open object to echo back the
// members the schema did not declare. The cursor does not move: the object is
// decoded as usual afterwards, and the span is the input itself rather than a
// copy of it.
//
// Until schemac_keep_end, strings and byte arrays decode into perm instead of
// over the input, because the span has to stay the bytes that arrived. Only
// the object's *declared* members are decoded at all -- an undeclared one is
// skipped, and skipping writes nothing -- so what that copies is a handful of
// member values rather than the object.
SCHEMAC__API struct SchemacRaw schemac_keep(struct Schemac__Dec *d);

static inline void schemac_keep_end(struct Schemac__Dec *d)
{
    d->keep_depth--;
}

// An undeclared member being kept needs its key terminated. schemac_key leaves
// the key alone so that peeking at one cannot write, and inside a kept region
// the closing quote it would be terminated over has to survive, so there the
// key is copied instead.
static inline const char *schemac_key_cstr(struct Schemac__Dec *d,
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

SCHEMAC__API struct SchemacStr schemac_peek_tag(struct Schemac__Dec *d,
                                                const char *key,
                                                uint32_t key_n);
SCHEMAC__API uint64_t schemac_peek_keys(struct Schemac__Dec *d,
                                        const char *const *keys,
                                        const uint32_t *lens, uint32_t n);

// True when the next value is literally `null`, having consumed it if so.
static inline int schemac_is_null(struct Schemac__Dec *d)
{
    schemac_ws(d);
    if (d->end - d->p < 4 || memcmp(d->p, "null", 4) != 0) return 0;
    d->p += 4;
    return 1;
}

// --- encoding ----------------------------------------------------------------

// snprintf-style: always reports the length the output needs, writing only
// what fits. Never allocates.
// Output is one line with no whitespace, which is what a line-delimited
// transport needs. Define SCHEMAC_PRETTY to lay it out Elm style instead: the
// separator leads the line and members line up under the container that
// opened them.
//
//     { "name": "get_weather"
//     , "inputSchema": { "type": "object"
//                      }
//     }
#define SCHEMAC_ENC_NEST 32

struct Schemac__Enc {
    char  *p;
    size_t cap, len;

    // Where each open container began, so members line up under it the way
    // Elm lays out a record. Past SCHEMAC_ENC_NEST levels the column is reused,
    // which costs alignment and nothing else.
    size_t line;
    uint16_t col[SCHEMAC_ENC_NEST];
    int      depth;
};

// Writing into `out`, or measuring when it is null.
static inline struct Schemac__Enc schemac_enc(char *out, size_t cap)
{
    return (struct Schemac__Enc){.p = out, .cap = cap};
}

static inline void schemac_put(struct Schemac__Enc *e, const char *s, size_t n)
{
    if (e->len < e->cap) {
        size_t room = e->cap - e->len;
        memcpy(e->p + e->len, s, n < room ? n : room);
    }
    e->len += n;
}

static inline void schemac_putc(struct Schemac__Enc *e, char c)
{
    if (e->len < e->cap) e->p[e->len] = c;
    e->len++;
}

SCHEMAC__API void schemac_enc_str(struct Schemac__Enc *e, struct SchemacStr s);
SCHEMAC__API void schemac_enc_cstr(struct Schemac__Enc *e, const char *s);
SCHEMAC__API void schemac_enc_chars(struct Schemac__Enc *e, const char *s,
                                    size_t n);
SCHEMAC__API void schemac_enc_i64(struct Schemac__Enc *e, int64_t v);
SCHEMAC__API void schemac_enc_u64(struct Schemac__Enc *e, uint64_t v);
SCHEMAC__API void schemac_enc_f64(struct Schemac__Enc *e, double v);
SCHEMAC__API void schemac_enc_bytes(struct Schemac__Enc *e,
                                    struct SchemacBytes b);
// Splices an undecoded span. Insignificant whitespace is dropped on the way so
// that a span carrying newlines cannot break a line-delimited transport.
//
// A span that came from a decode is well formed by construction, but one can
// also be built by hand, in which case splicing it would emit invalid JSON.
// Under validation it is scanned first, and a malformed span goes to the
// failure hook like anything else malformed.
SCHEMAC__API void schemac_enc_raw(struct Schemac__Enc *e, struct SchemacRaw r);

// Splices the members of a raw object except those named in `skip`, which are
// the ones the struct carries in fields of its own and has already written.
// `first` tracks whether a comma is owed, and is updated.
//
// This is what makes an open object's kept bytes lossless: the members the
// schema declared come from the struct, so edits to them are honoured, and
// everything else survives exactly as it arrived.
SCHEMAC__API void schemac_enc_raw_except(struct Schemac__Enc *e,
                                         struct SchemacRaw r,
                                         const char *const *skip,
                                         const uint32_t *lens,
                                         uint32_t n_skip, int *first);

#endif
