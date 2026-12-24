// Runtime for generated decoders and encoders. Emitted verbatim into the
// generated .c, with SCHEMAC/schemac_ rewritten to the schema's prefix, and compiled
// and tested standalone from runtime/.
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

// Emitted into a generated header this is `static`, so the compiler sees every
// decoder and the runtime it calls as one unit and can inline, specialise and
// dead-strip across the boundary. Built standalone it is empty.
#ifndef SCHEMAC_API
#  define SCHEMAC_API
#endif

#ifndef SCHEMAC_MAX_DEPTH
#  define SCHEMAC_MAX_DEPTH 512
#endif

typedef enum {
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
} SchemacErr;

// Supplied by the caller; may log, longjmp, or abort, but must not return
// normally if it wants the decode abandoned. Generated code calls it instead of
// threading an error return through every function.
void schemac_fail(const char *at, SchemacErr err);

#define SCHEMAC_FAIL(at, err) schemac_fail((at), (err))

// --- memory ------------------------------------------------------------------

typedef struct SchemacArena SchemacArena;
struct SchemacArena {
    char *beg, *end;
    // Optional. Called when a request does not fit; should install a fresh
    // block in beg/end and return 1, or return 0 to fail the decode. Blocks
    // already handed out are never moved, because decoded values point into
    // them -- which is why this chains rather than reallocating.
    int  (*grow)(SchemacArena *a, size_t need);
    void  *grow_ctx;
};

// An arena over memory you already have. Worth having because the struct grew
// an optional growth hook, and writing it out positionally now warns.
static inline SchemacArena schemac_arena(void *mem, size_t n)
{
    return (SchemacArena){.beg = (char *)mem, .end = (char *)mem + n};
}

static inline void *schemac_alloc(SchemacArena *a, size_t size, size_t align, size_t n)
{
    size_t want = size * n;
    if (n && want / n != size) {
        SCHEMAC_FAIL(a->beg, SCHEMAC_ERR_SPACE);
        return NULL;
    }

    size_t pad = (size_t)(-(uintptr_t)a->beg & (align - 1));
    if (want + pad > (size_t)(a->end - a->beg)) {
        if (!a->grow || !a->grow(a, want + align)) {
            SCHEMAC_FAIL(a->beg, SCHEMAC_ERR_SPACE);
            return NULL;
        }
        pad = (size_t)(-(uintptr_t)a->beg & (align - 1));
        if (want + pad > (size_t)(a->end - a->beg)) {
            SCHEMAC_FAIL(a->beg, SCHEMAC_ERR_SPACE);
            return NULL;
        }
    }
    char *p = a->beg + pad;
    a->beg += pad + want;
    return p;
}

#define SCHEMAC_NEW(a, T, n) ((T *)schemac_alloc((a), sizeof(T), _Alignof(T), (n)))

// --- values ------------------------------------------------------------------

// Points into the input buffer, which the decoder rewrote in place. p[n] is
// always '\0'.
typedef struct { char *p; uint32_t n; } SchemacStr;
typedef struct { unsigned char *p; uint32_t n; } SchemacBytes;
// Undecoded JSON, verbatim. Valid only as long as the input buffer is.
typedef struct { const char *p; uint32_t n; } SchemacRaw;

// --- decoding ----------------------------------------------------------------

// Where a container starts, and how many members it holds once it closes.
// Keyed by position rather than by sequence, so a decoder that skips a region
// needs no bookkeeping to stay in step, and only the decoders that actually
// need a count ask for one.
typedef struct {
    uint32_t at; // offset of the opening bracket
    uint32_t end; // one past the closing bracket
    uint32_t n; // members; UINT32_MAX until the container closes
} SchemacCount;

typedef struct {
    char      *p, *end;
    char      *base; // for reporting offsets
    SchemacArena *perm, *scratch;

    // The scanner. It runs ahead of the parser, far enough to have closed
    // whatever container the parser is about to size, and no further: the
    // bytes it reads are the ones the parser reads a moment later, so they are
    // still in cache when it gets there.
    //
    // Resumable rather than recursive, because the nesting it has to track
    // belongs to the input and not to the schema.
    char      *scan_p;
    SchemacCount *counts;
    uint32_t   count_n, count_cap, count_at;
    uint32_t  *open_slot;
    uint32_t  *open_len;
    uint8_t   *open_obj;
    int        scan_depth;
    uint8_t    scan_done, root_done;
} SchemacDec;

// `buf` is mutated by decoding and must outlive every value decoded from it.
// Nothing is scanned yet: the scan happens as the parse asks for it.
SCHEMAC_API void schemac_dec_init(SchemacDec *d, char *buf, size_t n,
                   SchemacArena *perm, SchemacArena *scratch);

// Members of the container at the cursor, driving the scanner as far as it
// takes to know. Objects with declared members do not need this -- they are
// driven by their keys and ended by '}' -- so the scanner is usually only
// pulled forward when an array or a map has to be sized.
SCHEMAC_API uint32_t schemac_count(SchemacDec *d);

// Finishes scanning whatever the parse did not need, so that a malformed tail
// is still caught. Validation only; it is the whole point of the lazy scan
// that a trusted decode never reads past what it used.
SCHEMAC_API void schemac_dec_finish(SchemacDec *d);

static inline void schemac_ws(SchemacDec *d)
{
    while (d->p < d->end) {
        char c = *d->p;
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r') break;
        d->p++;
    }
}

static inline void schemac_byte(SchemacDec *d, char c)
{
#if SCHEMAC_VALIDATE
    if (d->p >= d->end || *d->p != c) SCHEMAC_FAIL(d->p, SCHEMAC_ERR_SYNTAX);
#else
    (void)c;
#endif
    d->p++;
}

// The string body, unescaped in place and NUL-terminated over the closing
// quote. Every escape shrinks, so the writer never overtakes the reader.
SCHEMAC_API SchemacStr   schemac_str(SchemacDec *d);
SCHEMAC_API int64_t   schemac_i64(SchemacDec *d);
SCHEMAC_API uint64_t  schemac_u64(SchemacDec *d);
// Bit-exact when the value has at most 17 significant digits and an exponent
// within +/-22, which covers everything a schema realistically carries; outside
// that it is within a few ulp. Correct rounding everywhere would mean a
// 128-bit power table, which is more code than this is worth.
SCHEMAC_API double    schemac_f64(SchemacDec *d);
SCHEMAC_API int       schemac_bool(SchemacDec *d);
SCHEMAC_API void      schemac_null(SchemacDec *d);
// base64, decoded in place: four characters become three bytes, so it fits.
SCHEMAC_API SchemacBytes schemac_bytes(SchemacDec *d);
// The next value's bytes, verbatim and unparsed. Nothing inside is rewritten,
// so the span stays re-encodable.
SCHEMAC_API SchemacRaw   schemac_raw(SchemacDec *d);
SCHEMAC_API void      schemac_skip(SchemacDec *d);

// An object key. Not NUL-terminated and not rewritten in place: a key inside a
// region that may be handed back raw must survive untouched. A key containing
// an escape -- legal, and essentially unseen in practice -- is unescaped into
// scratch instead, so comparisons stay correct either way.
SCHEMAC_API SchemacStr   schemac_key(SchemacDec *d);

// Walks the keys of the object at the cursor without writing anything and
// without moving it, so a union can decide which branch it is holding before
// decoding into that branch directly.
//
// schemac_peek_tag leaves the cursor alone and returns the string value found at
// `key`; schemac_peek_keys returns a bit per key in `keys` that is present.
// A saved position. Restoring one makes everything in between invisible to the
// walk that follows, which is how a value can be looked at twice.
typedef struct { char *p; uint32_t count_at; } SchemacMark;

static inline SchemacMark schemac_mark(SchemacDec *d)
{
    return (SchemacMark){d->p, d->count_at};
}

static inline void schemac_release(SchemacDec *d, SchemacMark m)
{
    d->p = m.p;
    d->count_at = m.count_at;
}

SCHEMAC_API SchemacStr   schemac_peek_tag(SchemacDec *d, const char *key, uint32_t key_n);
SCHEMAC_API uint64_t  schemac_peek_keys(SchemacDec *d, const char *const *keys,
                          const uint32_t *lens, uint32_t n);

// True when the next value is literally `null`, having consumed it if so.
static inline int schemac_is_null(SchemacDec *d)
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
enum { SCHEMAC_ENC_NEST = 32 };

typedef struct {
    char  *p;
    size_t cap, len;

    // Where each open container began, so members line up under it the way
    // Elm lays out a record. Past SCHEMAC_ENC_NEST levels the column is reused,
    // which costs alignment and nothing else.
    size_t line;
    uint16_t col[SCHEMAC_ENC_NEST];
    int      depth;
} SchemacEnc;

// Writing into `out`, or measuring when it is null.
static inline SchemacEnc schemac_enc(char *out, size_t cap)
{
    return (SchemacEnc){.p = out, .cap = cap};
}

static inline void schemac_put(SchemacEnc *e, const char *s, size_t n)
{
    if (e->len < e->cap) {
        size_t room = e->cap - e->len;
        memcpy(e->p + e->len, s, n < room ? n : room);
    }
    e->len += n;
}

static inline void schemac_putc(SchemacEnc *e, char c)
{
    if (e->len < e->cap) e->p[e->len] = c;
    e->len++;
}

SCHEMAC_API void schemac_enc_str(SchemacEnc *e, SchemacStr s);
SCHEMAC_API void schemac_enc_chars(SchemacEnc *e, const char *s, size_t n);
SCHEMAC_API void schemac_enc_i64(SchemacEnc *e, int64_t v);
SCHEMAC_API void schemac_enc_u64(SchemacEnc *e, uint64_t v);
SCHEMAC_API void schemac_enc_f64(SchemacEnc *e, double v);
SCHEMAC_API void schemac_enc_bytes(SchemacEnc *e, SchemacBytes b);
// Splices an undecoded span. Insignificant whitespace is dropped on the way so
// that a span carrying newlines cannot break a line-delimited transport.
//
// A span that came from a decode is well formed by construction, but one can
// also be built by hand, in which case splicing it would emit invalid JSON.
// Under validation it is scanned first, and a malformed span goes to the
// failure hook like anything else malformed.
SCHEMAC_API void schemac_enc_raw(SchemacEnc *e, SchemacRaw r);

// Splices the members of a raw object except those named in `skip`, which are
// the ones the struct carries in fields of its own and has already written.
// `first` tracks whether a comma is owed, and is updated.
//
// This is what makes an open object's kept bytes lossless: the members the
// schema declared come from the struct, so edits to them are honoured, and
// everything else survives exactly as it arrived.
SCHEMAC_API void schemac_enc_raw_except(SchemacEnc *e, SchemacRaw r, const char *const *skip,
                          const uint32_t *lens, uint32_t n_skip, int *first);

#endif
