// Runtime for generated decoders and encoders. Emitted verbatim into the
// generated .c, with JSHG/jshg_ rewritten to the schema's prefix, and compiled
// and tested standalone from runtime/.
//
// Nothing here allocates: the caller owns the input buffer, which is rewritten
// in place, and two bump arenas.
#ifndef JSHG_RUNTIME_H
#define JSHG_RUNTIME_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

// Validation is an assertion about the peer, so it follows NDEBUG. Override
// either way with -DJSHG_VALIDATE=1 or =0.
//
// A release build therefore trusts whatever it is sent. A server reading
// untrusted traffic wants -DJSHG_VALIDATE=1.
#ifndef JSHG_VALIDATE
#  ifdef NDEBUG
#    define JSHG_VALIDATE 0
#  else
#    define JSHG_VALIDATE 1
#  endif
#endif

// Emitted into a generated header this is `static`, so the compiler sees every
// decoder and the runtime it calls as one unit and can inline, specialise and
// dead-strip across the boundary. Built standalone it is empty.
#ifndef JSHG_API
#  define JSHG_API
#endif

#ifndef JSHG_MAX_DEPTH
#  define JSHG_MAX_DEPTH 512
#endif

typedef enum {
    JSHG_ERR_SYNTAX = 1,
    JSHG_ERR_DEPTH,
    JSHG_ERR_UTF8,
    JSHG_ERR_TYPE,
    JSHG_ERR_MISSING, // a required member was absent
    JSHG_ERR_UNKNOWN, // an unknown member, where the schema closed the object
    JSHG_ERR_ENUM,
    JSHG_ERR_RANGE,
    JSHG_ERR_AMBIGUOUS, // a union whose branch could not be determined
    JSHG_ERR_SPACE, // the arena ran out
    JSHG_ERR_DUPLICATE, // a member would be written twice
} JshgErr;

// Supplied by the caller; may log, longjmp, or abort, but must not return
// normally if it wants the decode abandoned. Generated code calls it instead of
// threading an error return through every function.
void jshg_fail(const char *at, JshgErr err);

#define JSHG_FAIL(at, err) jshg_fail((at), (err))

// --- memory ------------------------------------------------------------------

typedef struct JshgArena JshgArena;
struct JshgArena {
    char *beg, *end;
    // Optional. Called when a request does not fit; should install a fresh
    // block in beg/end and return 1, or return 0 to fail the decode. Blocks
    // already handed out are never moved, because decoded values point into
    // them -- which is why this chains rather than reallocating.
    int  (*grow)(JshgArena *a, size_t need);
    void  *grow_ctx;
};

// An arena over memory you already have. Worth having because the struct grew
// an optional growth hook, and writing it out positionally now warns.
static inline JshgArena jshg_arena(void *mem, size_t n)
{
    return (JshgArena){.beg = (char *)mem, .end = (char *)mem + n};
}

static inline void *jshg_alloc(JshgArena *a, size_t size, size_t align, size_t n)
{
    size_t want = size * n;
    if (n && want / n != size) {
        JSHG_FAIL(a->beg, JSHG_ERR_SPACE);
        return NULL;
    }

    size_t pad = (size_t)(-(uintptr_t)a->beg & (align - 1));
    if (want + pad > (size_t)(a->end - a->beg)) {
        if (!a->grow || !a->grow(a, want + align)) {
            JSHG_FAIL(a->beg, JSHG_ERR_SPACE);
            return NULL;
        }
        pad = (size_t)(-(uintptr_t)a->beg & (align - 1));
        if (want + pad > (size_t)(a->end - a->beg)) {
            JSHG_FAIL(a->beg, JSHG_ERR_SPACE);
            return NULL;
        }
    }
    char *p = a->beg + pad;
    a->beg += pad + want;
    return p;
}

#define JSHG_NEW(a, T, n) ((T *)jshg_alloc((a), sizeof(T), _Alignof(T), (n)))

// --- values ------------------------------------------------------------------

// Points into the input buffer, which the decoder rewrote in place. p[n] is
// always '\0'.
typedef struct { char *p; uint32_t n; } JshgStr;
typedef struct { unsigned char *p; uint32_t n; } JshgBytes;
// Undecoded JSON, verbatim. Valid only as long as the input buffer is.
typedef struct { const char *p; uint32_t n; } JshgRaw;

// --- decoding ----------------------------------------------------------------

// Where a container starts, and how many members it holds once it closes.
// Keyed by position rather than by sequence, so a decoder that skips a region
// needs no bookkeeping to stay in step, and only the decoders that actually
// need a count ask for one.
typedef struct {
    uint32_t at; // offset of the opening bracket
    uint32_t end; // one past the closing bracket
    uint32_t n; // members; UINT32_MAX until the container closes
} JshgCount;

typedef struct {
    char      *p, *end;
    char      *base; // for reporting offsets
    JshgArena *perm, *scratch;

    // The scanner. It runs ahead of the parser, far enough to have closed
    // whatever container the parser is about to size, and no further: the
    // bytes it reads are the ones the parser reads a moment later, so they are
    // still in cache when it gets there.
    //
    // Resumable rather than recursive, because the nesting it has to track
    // belongs to the input and not to the schema.
    char      *scan_p;
    JshgCount *counts;
    uint32_t   count_n, count_cap, count_at;
    uint32_t  *open_slot;
    uint32_t  *open_len;
    uint8_t   *open_obj;
    int        scan_depth;
    uint8_t    scan_done, root_done;
} JshgDec;

// `buf` is mutated by decoding and must outlive every value decoded from it.
// Nothing is scanned yet: the scan happens as the parse asks for it.
JSHG_API void jshg_dec_init(JshgDec *d, char *buf, size_t n,
                   JshgArena *perm, JshgArena *scratch);

// Members of the container at the cursor, driving the scanner as far as it
// takes to know. Objects with declared members do not need this -- they are
// driven by their keys and ended by '}' -- so the scanner is usually only
// pulled forward when an array or a map has to be sized.
JSHG_API uint32_t jshg_count(JshgDec *d);

// Finishes scanning whatever the parse did not need, so that a malformed tail
// is still caught. Validation only; it is the whole point of the lazy scan
// that a trusted decode never reads past what it used.
JSHG_API void jshg_dec_finish(JshgDec *d);

static inline void jshg_ws(JshgDec *d)
{
    while (d->p < d->end) {
        char c = *d->p;
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r') break;
        d->p++;
    }
}

static inline void jshg_byte(JshgDec *d, char c)
{
#if JSHG_VALIDATE
    if (d->p >= d->end || *d->p != c) JSHG_FAIL(d->p, JSHG_ERR_SYNTAX);
#else
    (void)c;
#endif
    d->p++;
}

// The string body, unescaped in place and NUL-terminated over the closing
// quote. Every escape shrinks, so the writer never overtakes the reader.
JSHG_API JshgStr   jshg_str(JshgDec *d);
JSHG_API int64_t   jshg_i64(JshgDec *d);
JSHG_API uint64_t  jshg_u64(JshgDec *d);
// Bit-exact when the value has at most 17 significant digits and an exponent
// within +/-22, which covers everything a schema realistically carries; outside
// that it is within a few ulp. Correct rounding everywhere would mean a
// 128-bit power table, which is more code than this is worth.
JSHG_API double    jshg_f64(JshgDec *d);
JSHG_API int       jshg_bool(JshgDec *d);
JSHG_API void      jshg_null(JshgDec *d);
// base64, decoded in place: four characters become three bytes, so it fits.
JSHG_API JshgBytes jshg_bytes(JshgDec *d);
// The next value's bytes, verbatim and unparsed. Nothing inside is rewritten,
// so the span stays re-encodable.
JSHG_API JshgRaw   jshg_raw(JshgDec *d);
JSHG_API void      jshg_skip(JshgDec *d);

// An object key. Not NUL-terminated and not rewritten in place: a key inside a
// region that may be handed back raw must survive untouched. A key containing
// an escape -- legal, and essentially unseen in practice -- is unescaped into
// scratch instead, so comparisons stay correct either way.
JSHG_API JshgStr   jshg_key(JshgDec *d);

// Walks the keys of the object at the cursor without writing anything and
// without moving it, so a union can decide which branch it is holding before
// decoding into that branch directly.
//
// jshg_peek_tag leaves the cursor alone and returns the string value found at
// `key`; jshg_peek_keys returns a bit per key in `keys` that is present.
// A saved position. Restoring one makes everything in between invisible to the
// walk that follows, which is how a value can be looked at twice.
typedef struct { char *p; uint32_t count_at; } JshgMark;

static inline JshgMark jshg_mark(JshgDec *d)
{
    return (JshgMark){d->p, d->count_at};
}

static inline void jshg_release(JshgDec *d, JshgMark m)
{
    d->p = m.p;
    d->count_at = m.count_at;
}

JSHG_API JshgStr   jshg_peek_tag(JshgDec *d, const char *key, uint32_t key_n);
JSHG_API uint64_t  jshg_peek_keys(JshgDec *d, const char *const *keys,
                          const uint32_t *lens, uint32_t n);

// True when the next value is literally `null`, having consumed it if so.
static inline int jshg_is_null(JshgDec *d)
{
    jshg_ws(d);
    if (d->end - d->p < 4 || memcmp(d->p, "null", 4) != 0) return 0;
    d->p += 4;
    return 1;
}

// --- encoding ----------------------------------------------------------------

// snprintf-style: always reports the length the output needs, writing only
// what fits. Never allocates.
// Output is laid out Elm style by default: the separator leads the line, so
// each member sits with its own comma and adding one touches a single line.
//
//     { "name": "get_weather"
//     , "inputSchema":
//       { "type": "object"
//       }
//     }
//
// Define JSHG_COMPACT for no whitespace at all. A line-delimited transport --
// JSON-RPC over stdio, NDJSON -- needs that, since the layout below contains
// newlines.
enum { JSHG_ENC_NEST = 32 };

typedef struct {
    char  *p;
    size_t cap, len;

    // Where each open container began, so members line up under it the way
    // Elm lays out a record. Past JSHG_ENC_NEST levels the column is reused,
    // which costs alignment and nothing else.
    size_t line;
    uint16_t col[JSHG_ENC_NEST];
    int      depth;
} JshgEnc;

static inline void jshg_put(JshgEnc *e, const char *s, size_t n)
{
    if (e->len < e->cap) {
        size_t room = e->cap - e->len;
        memcpy(e->p + e->len, s, n < room ? n : room);
    }
    e->len += n;
}

static inline void jshg_putc(JshgEnc *e, char c)
{
    if (e->len < e->cap) e->p[e->len] = c;
    e->len++;
}

JSHG_API void jshg_enc_str(JshgEnc *e, JshgStr s);
JSHG_API void jshg_enc_chars(JshgEnc *e, const char *s, size_t n);
JSHG_API void jshg_enc_i64(JshgEnc *e, int64_t v);
JSHG_API void jshg_enc_u64(JshgEnc *e, uint64_t v);
JSHG_API void jshg_enc_f64(JshgEnc *e, double v);
JSHG_API void jshg_enc_bytes(JshgEnc *e, JshgBytes b);
// Splices an undecoded span. Insignificant whitespace is dropped on the way so
// that a span carrying newlines cannot break a line-delimited transport.
//
// A span that came from a decode is well formed by construction, but one can
// also be built by hand, in which case splicing it would emit invalid JSON.
// Under validation it is scanned first, and a malformed span goes to the
// failure hook like anything else malformed.
JSHG_API void jshg_enc_raw(JshgEnc *e, JshgRaw r);

// Splices the members of a raw object except those named in `skip`, which are
// the ones the struct carries in fields of its own and has already written.
// `first` tracks whether a comma is owed, and is updated.
//
// This is what makes an open object's kept bytes lossless: the members the
// schema declared come from the struct, so edits to them are honoured, and
// everything else survives exactly as it arrived.
JSHG_API void jshg_enc_raw_except(JshgEnc *e, JshgRaw r, const char *const *skip,
                          const uint32_t *lens, uint32_t n_skip, int *first);

#endif
