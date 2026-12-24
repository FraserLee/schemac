// Runtime for generated decoders and encoders. Nothing here allocates: the
// caller owns the input buffer, which is rewritten in place, and two bump
// arenas.
//#
//# Emitted into a generated header with SCHEMAC/schemac_ rewritten to that
//# schema's prefix; also compiles and is tested standalone. Which of the two
//# this is reads off nothing here, so it is no business of a header's reader.
//#
//# A region between an opt marker and an end marker below reaches a generated
//# header only if that header names the symbol the marker names -- see the
//# runtime section of src/emit.c. Put whatever only that function uses inside
//# its block, and keep mentions of a block's symbol out of unconditional text,
//# comments included, or the block is never pruned. Getting it wrong is loud: a
//# missing symbol does not compile, and the gallery and the corpus compile
//# thousands of headers. Lines like this one stay here and are not emitted.
#ifndef SCHEMAC_RUNTIME_H
#define SCHEMAC_RUNTIME_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "values.h"

// Validation is an assertion about the peer, so it follows NDEBUG: a release
// build trusts whatever it is sent, and a server reading untrusted traffic
// wants -DSCHEMAC_VALIDATE=1. Overridable either way.
#ifndef SCHEMAC_VALIDATE
#  ifdef NDEBUG
#    define SCHEMAC_VALIDATE 0
#  else
#    define SCHEMAC_VALIDATE 1
#  endif
#endif

//#opt schemac__api_fallback
//# Never emitted, by the trick the enc_fail block below uses: a generated
//# header defines this itself, as `static`, so the compiler sees the runtime
//# and the decoders as one unit. Empty here, for the standalone build.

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

// Supplied by the caller; may log, longjmp, or abort, but must not return
// normally if it wants the decode abandoned. Generated code calls it instead of
// threading an error return through every function. `at` is a position in the
// input buffer: an encode has none to give and reports through the hook below.
void schemac_fail(const char *at, enum SchemacErr err);

#ifndef SCHEMAC__FAIL
#  define SCHEMAC__FAIL(at, err) schemac_fail((at), (err))
#endif
//#opt schemac_enc_fail
//# Never emitted: a generated header declares this itself, with the contract
//# spelled out, between the runtime's declarations and its implementation --
//# so no generated line names <prefix>_enc_fail and the block is always
//# dropped, which is why the blank line above it is inside it. It is here for
//# the standalone build, which has only this file. If the pruning ever keeps
//# the block, the cost is a second declaration of the same function and an
//# #ifndef that finds its macro already defined.

void schemac_enc_fail(const char *what, enum SchemacErr err);

#ifndef SCHEMAC__ENC_FAIL
#  define SCHEMAC__ENC_FAIL(what, err) schemac_enc_fail((what), (err))
#endif
//#end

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

#define SCHEMAC__NEW(a, T, n) ((T *)schemac_alloc((a), sizeof(T), alignof(T), (n)))

// --- decoding ----------------------------------------------------------------
//
// A member the schema declares may arrive once. Under SCHEMAC_VALIDATE a second
// copy is refused with SCHEMAC_ERR_DUPLICATE rather than decoded over the first:
// a struct has one place to put it, so taking the last would let a validating
// proxy and the consumer behind it disagree about what the document said. Keys
// the schema does not declare are not tracked -- a map's, and whatever an open
// object keeps to echo back -- so duplicates there arrive as they were sent and
// a map holds both entries. Without validation nothing is tracked and the last
// copy wins, as JavaScript and most parsers do.

//#opt SCHEMAC__ONCE
// The refusal above, as one line of generated code rather than three: `w` and
// `b` are the member's word and bit in the caller's `seen`, and `at` the key
// the second copy arrived under. Every declared member of every struct in the
// schema expands this, which is what makes it worth a macro.
#define SCHEMAC__ONCE(seen, w, b, at) do {                                    \
        if ((seen)[(w)] & (UINT64_C(1) << (b)))                               \
            SCHEMAC__FAIL((at), SCHEMAC_ERR_DUPLICATE);                       \
        (seen)[(w)] |= UINT64_C(1) << (b);                                    \
    } while (0)
//#end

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

    // Runs over one container at a time, ahead of the parse, when the parse
    // asks what that container holds or where it ends. Iterative rather than
    // recursive: the nesting it tracks belongs to the input, not to the schema.
    char                  *scan_p;
    struct Schemac__Count *counts;
    uint32_t               count_n, count_cap, count_at;
    struct Schemac__Open  *open;
    uint32_t               open_cap;
    int                    scan_depth;
    uint8_t                scan_done;

    // Nesting of the kept regions the cursor is inside. Non-zero means the
    // input must survive exactly as it arrived, so the decoders that would
    // otherwise rewrite it write somewhere else instead.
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

// Checks that nothing follows the value the parse read. Validation only.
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
//#opt schemac_u64
SCHEMAC__API uint64_t            schemac_u64  (struct Schemac__Dec *d);
//#end
//#opt schemac_f64
// Bit-exact when the mantissa fits in 2^53 -- any 15 digits -- and the
// exponent is within +/-22. Outside that it is within a few ulp: above 2^53
// the mantissa rounds once on the way to a double and again when scaled.
// Correct rounding everywhere would mean a 128-bit power table.
SCHEMAC__API double              schemac_f64  (struct Schemac__Dec *d);
//#end
//#opt schemac_bool
SCHEMAC__API int                 schemac_bool (struct Schemac__Dec *d);
//#end
//#opt schemac_null
SCHEMAC__API void                schemac_null (struct Schemac__Dec *d);
//#end
//#opt schemac_bytes
// base64, decoded in place: four characters become three bytes, so it fits.
SCHEMAC__API struct SchemacBytes schemac_bytes(struct Schemac__Dec *d);
//#end
//#opt schemac_raw
// The next value's bytes, verbatim and unparsed. Nothing inside is rewritten,
// so the span stays re-encodable.
SCHEMAC__API struct SchemacRaw   schemac_raw  (struct Schemac__Dec *d);
//#end
SCHEMAC__API void                schemac_skip (struct Schemac__Dec *d);

// An object key. Not NUL-terminated and not rewritten in place: a key inside a
// region that may be handed back raw must survive untouched. A key containing
// an escape -- legal, and essentially unseen in practice -- is unescaped into
// scratch instead, so comparisons stay correct either way.
SCHEMAC__API struct SchemacStr   schemac_key  (struct Schemac__Dec *d);

//#opt schemac_mark
//# schemac_release rides with the mark it restores: nothing can call one
//# without the other, so the two need no block apiece.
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
//#end

//#opt schemac_keep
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
//#end

//#opt schemac_key_cstr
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
//#end

//#opt schemac_peek_tag
// Reads the string at `key` in the object at the cursor without writing
// anything and without moving it, so a union can decide which branch it is
// holding before decoding into that branch directly.
SCHEMAC__API struct SchemacStr schemac_peek_tag(struct Schemac__Dec *d,
                                                const char *key,
                                                uint32_t key_n);
//#end
//#opt schemac_peek_keys
// The same walk, for a union told apart by which keys are present rather than
// by a tag's value: a bit per key in `keys`.
SCHEMAC__API uint64_t schemac_peek_keys(struct Schemac__Dec *d,
                                        const char *const *keys,
                                        const uint32_t *lens, uint32_t n);
//#end

//#opt schemac_is_null
// True when the next value is literally `null`, having consumed it if so.
static inline int schemac_is_null(struct Schemac__Dec *d)
{
    schemac_ws(d);
    if (d->end - d->p < 4 || memcmp(d->p, "null", 4) != 0) return 0;
    d->p += 4;
    return 1;
}
//#end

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
//#opt schemac_enc_u64
SCHEMAC__API void schemac_enc_u64(struct Schemac__Enc *e, uint64_t v);
//#end
//#opt schemac_enc_f64
SCHEMAC__API void schemac_enc_f64(struct Schemac__Enc *e, double v);
//#end
//#opt schemac_enc_bytes
SCHEMAC__API void schemac_enc_bytes(struct Schemac__Enc *e,
                                    struct SchemacBytes b);
//#end
//#opt schemac_enc_raw
// Splices an undecoded span. Insignificant whitespace is dropped on the way so
// that a span carrying newlines cannot break a line-delimited transport.
//
// A span that came from a decode is well formed by construction, but one can
// also be built by hand, in which case splicing it would emit invalid JSON.
// Under validation it is scanned first, and a malformed span goes to the
// failure hook like anything else malformed.
SCHEMAC__API void schemac_enc_raw(struct Schemac__Enc *e, struct SchemacRaw r);
//#end

//#opt schemac_enc_raw_except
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
//#end

#endif
