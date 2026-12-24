#include "schemac.h"

#include <float.h>

// --- scan --------------------------------------------------------------------
//
// One resumable pass recording how many members each container holds, and
// checking well-formedness on the way. It never writes to the buffer: a region
// handed back as a raw span must still be the bytes that arrived.

// Four hex digits, as \uXXXX spells a code unit. The caller has already
// checked that four bytes are there.
static uint32_t schemac__hex4(const char *p)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        char     c = p[i];
        uint32_t x;
        if      (c >= '0' && c <= '9') x = (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f') x = (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') x = (uint32_t)(c - 'A' + 10);
        else {
            SCHEMAC__FAIL(p + i, SCHEMAC_ERR_SYNTAX);
            return 0;
        }
        v = (v << 4) | x;
    }
    return v;
}

static void schemac__scan_ws(struct Schemac__Dec *d)
{
    while (d->scan_p < d->end) {
        char c = *d->scan_p;
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r') break;
        d->scan_p++;
    }
}

// Where a run of ordinary string content ends. The scan stops at a quote, a
// backslash, a control character, or any byte with the high bit set, since
// multi-byte UTF-8 needs checking that this does not do; decoding and skipping
// stop only at a quote or a backslash, having nothing to validate.
//
// One masked compare finds all of them eight bytes at a time, and the result
// names the stopping byte rather than the word it was found in -- otherwise the
// caller walks that word again a byte at a time.
#define SCHEMAC__ONES  UINT64_C(0x0101010101010101)
#define SCHEMAC__HIGHS UINT64_C(0x8080808080808080)

static inline uint64_t schemac__has_byte(uint64_t v, unsigned char c)
{
    uint64_t x = v ^ (SCHEMAC__ONES * c);
    return (x - SCHEMAC__ONES) & ~x & SCHEMAC__HIGHS;
}

static inline const char *schemac__run_end(const char *p, const char *end,
                                           int validating)
{
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    while (end - p >= 8) {
        uint64_t v;
        memcpy(&v, p, 8);

        uint64_t stop = schemac__has_byte(v, '"') | schemac__has_byte(v, '\\');
        if (validating) {
            // Below 0x20, and anything non-ASCII, both need looking at.
            stop |= (v - SCHEMAC__ONES * 0x20) & ~v & SCHEMAC__HIGHS;
            stop |= v & SCHEMAC__HIGHS;
        }
        // The has-byte trick can set a high bit from a borrow, but only above a
        // true match, so the lowest one is exact.
        if (stop) return p + (__builtin_ctzll(stop) >> 3);
        p += 8;
    }
#else
    (void)validating;
    (void)end;
#endif
    return p;
}


static void schemac__scan_string(struct Schemac__Dec *d)
{
    if (d->scan_p >= d->end || *d->scan_p != '"') {
        SCHEMAC__FAIL(d->scan_p, SCHEMAC_ERR_SYNTAX);
        return;
    }
    d->scan_p++;
    for (;;) {
        d->scan_p = (char *)schemac__run_end(d->scan_p, d->end, SCHEMAC_VALIDATE);
        if (d->scan_p >= d->end) {
            SCHEMAC__FAIL(d->scan_p, SCHEMAC_ERR_SYNTAX);
            return;
        }
        unsigned char c = (unsigned char)*d->scan_p;
        if (c == '"') {
            d->scan_p++;
            return;
        }
        if (c == '\\') {
            d->scan_p++;
            if (d->scan_p >= d->end) {
                SCHEMAC__FAIL(d->scan_p, SCHEMAC_ERR_SYNTAX);
                return;
            }
#if SCHEMAC_VALIDATE
            // Escapes are checked here rather than at decode time, because a
            // string inside a region that is only ever skipped still has to be
            // well formed.
            switch (*d->scan_p) {
            case '"': case '\\': case '/': case 'b':
            case 'f': case 'n': case 'r': case 't':
                break;
            case 'u': {
                if (d->end - d->scan_p < 5) {
                    SCHEMAC__FAIL(d->scan_p, SCHEMAC_ERR_SYNTAX);
                    return;
                }
                uint32_t cp = schemac__hex4(d->scan_p + 1);
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    if (d->end - d->scan_p < 11 ||
                        d->scan_p[5] != '\\' || d->scan_p[6] != 'u') {
                        SCHEMAC__FAIL(d->scan_p, SCHEMAC_ERR_UTF8);
                        return;
                    }
                    uint32_t lo = schemac__hex4(d->scan_p + 7);
                    if (lo < 0xDC00 || lo > 0xDFFF) {
                        SCHEMAC__FAIL(d->scan_p, SCHEMAC_ERR_UTF8);
                        return;
                    }
                    d->scan_p += 11;
                    continue;
                }
                if (cp >= 0xDC00 && cp <= 0xDFFF) {
                    SCHEMAC__FAIL(d->scan_p, SCHEMAC_ERR_UTF8);
                    return;
                }
                break;
            }
            default:
                SCHEMAC__FAIL(d->scan_p, SCHEMAC_ERR_SYNTAX);
                return;
            }
#endif
            d->scan_p += (*d->scan_p == 'u') ? 5 : 1;
            continue;
        }
#if SCHEMAC_VALIDATE
        if (c < 0x20) {
            SCHEMAC__FAIL(d->scan_p, SCHEMAC_ERR_SYNTAX);
            return;
        }
        if (c >= 0x80) {
            int      extra;
            uint32_t cp;
            if      (c >= 0xC2 && c <= 0xDF) {
                extra = 1;
                cp = c & 0x1Fu;
            }
            else if (c >= 0xE0 && c <= 0xEF) {
                extra = 2;
                cp = c & 0x0Fu;
            }
            else if (c >= 0xF0 && c <= 0xF4) {
                extra = 3;
                cp = c & 0x07u;
            }
            else {
                SCHEMAC__FAIL(d->scan_p, SCHEMAC_ERR_UTF8);
                return;
            }
            if (d->scan_p + extra >= d->end) {
                SCHEMAC__FAIL(d->scan_p, SCHEMAC_ERR_UTF8);
                return;
            }
            for (int i = 1; i <= extra; i++) {
                unsigned char cc = (unsigned char)d->scan_p[i];
                if ((cc & 0xC0) != 0x80) {
                    SCHEMAC__FAIL(d->scan_p, SCHEMAC_ERR_UTF8);
                    return;
                }
                cp = (cp << 6) | (cc & 0x3Fu);
            }
            if ((extra == 2 && cp < 0x800) || (extra == 3 && cp < 0x10000) ||
                (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) {
                SCHEMAC__FAIL(d->scan_p, SCHEMAC_ERR_UTF8);
                return;
            }
            d->scan_p += extra + 1;
            continue;
        }
#endif
        d->scan_p++;
    }
}

static void schemac__scan_number(struct Schemac__Dec *d)
{
    if (d->scan_p < d->end && *d->scan_p == '-') d->scan_p++;
#if SCHEMAC_VALIDATE
    if (d->scan_p >= d->end) {
        SCHEMAC__FAIL(d->scan_p, SCHEMAC_ERR_SYNTAX);
        return;
    }
    if (*d->scan_p == '0') {
        d->scan_p++;
    } else {
        if (*d->scan_p < '1' || *d->scan_p > '9') {
            SCHEMAC__FAIL(d->scan_p, SCHEMAC_ERR_SYNTAX);
            return;
        }
        while (d->scan_p < d->end && *d->scan_p >= '0' && *d->scan_p <= '9') d->scan_p++;
    }
    if (d->scan_p < d->end && *d->scan_p == '.') {
        d->scan_p++;
        if (d->scan_p >= d->end || *d->scan_p < '0' || *d->scan_p > '9') {
            SCHEMAC__FAIL(d->scan_p, SCHEMAC_ERR_SYNTAX);
            return;
        }
        while (d->scan_p < d->end && *d->scan_p >= '0' && *d->scan_p <= '9') d->scan_p++;
    }
    if (d->scan_p < d->end && (*d->scan_p == 'e' || *d->scan_p == 'E')) {
        d->scan_p++;
        if (d->scan_p < d->end && (*d->scan_p == '+' || *d->scan_p == '-')) d->scan_p++;
        if (d->scan_p >= d->end || *d->scan_p < '0' || *d->scan_p > '9') {
            SCHEMAC__FAIL(d->scan_p, SCHEMAC_ERR_SYNTAX);
            return;
        }
        while (d->scan_p < d->end && *d->scan_p >= '0' && *d->scan_p <= '9') d->scan_p++;
    }
#else
    while (d->scan_p < d->end) {
        char c = *d->scan_p;
        if ((c < '0' || c > '9') && c != '.' && c != 'e' && c != 'E' &&
            c != '+' && c != '-') break;
        d->scan_p++;
    }
#endif
}

static void schemac__scan_literal(struct Schemac__Dec *d, const char *lit, size_t n)
{
#if SCHEMAC_VALIDATE
    if ((size_t)(d->end - d->scan_p) < n || memcmp(d->scan_p, lit, n) != 0) {
        SCHEMAC__FAIL(d->scan_p, SCHEMAC_ERR_SYNTAX);
        return;
    }
#else
    (void)lit;
#endif
    d->scan_p += n;
}

// Both of the scan's tables are sized by what it finds rather than by the
// length of the document: a 60 KB message holding 622 containers nested four
// deep wants 7 KB of counts and 32 bytes of open containers, where reserving a
// count per byte and a level per SCHEMAC_MAX_DEPTH wanted 700 KB and 4,608.
//
// Doubling copies, because the arena cannot resize in place and the entries
// have to stay contiguous for a cursor to walk. Every read goes through the
// pointer in d, so moving a table is invisible to the scan in progress.
//
// A bump arena cannot reclaim what it hands out, so each generation before the
// last is stranded -- 12,096 bytes of the 24,384 of counts that message
// reserves. That is deliberate, not a leak: the alternative is a pre-pass over
// the document to count containers before reserving for them, and it buys
// 12 KB against the 700 KB the per-byte reservation cost.
#define SCHEMAC__SEED 16 // enough for ordinary traffic to never grow at all

// `have` is both the table's length and its old capacity, because a table only
// grows at the moment those meet.
static void *schemac__regrow(struct SchemacArena *a, const void *old,
                             size_t size, size_t align, uint32_t have,
                             uint32_t want)
{
    void *p = schemac_alloc(a, size, align, want);
    if (have) memcpy(p, old, (size_t)have * size);
    return p;
}

// Cast like SCHEMAC__NEW, because a generated header also compiles as C++.
#define SCHEMAC__REGROW(a, T, p, have, want)                                   \
    ((T *)schemac__regrow((a), (p), sizeof(T), _Alignof(T), (have), (want)))

static void schemac__counts_room(struct Schemac__Dec *d)
{
    if (d->count_n < d->count_cap) return;
    uint32_t cap = d->count_cap ? d->count_cap * 2 : SCHEMAC__SEED;
    d->counts = SCHEMAC__REGROW(d->scratch, struct Schemac__Count, d->counts,
                                d->count_cap, cap);
    d->count_cap = cap;
}

static void schemac__open_room(struct Schemac__Dec *d)
{
    if ((uint32_t)d->scan_depth < d->open_cap) return;
    uint32_t cap = d->open_cap ? d->open_cap * 2 : SCHEMAC__SEED;
    d->open = SCHEMAC__REGROW(d->scratch, struct Schemac__Open, d->open,
                              d->open_cap, cap);
    d->open_cap = cap;
}

// Advances until the scanner is past `until_past`, or until `until_slot` has
// closed, whichever was asked for. Suspending between calls is what lets it run
// exactly as far ahead as the parse needs; running a whole advance in one call
// is what keeps that from costing a state reload per member.
static void schemac__scan_step(struct Schemac__Dec *d);

static void schemac__scan_advance(struct Schemac__Dec *d, const char *until_past,
                                  uint32_t until_slot)
{
    while (!d->scan_done) {
        if (until_past && d->scan_p > until_past) return;
        if (until_slot != UINT32_MAX && d->counts[until_slot].n != UINT32_MAX) return;
        schemac__scan_step(d);
    }
}

// Advances the scanner by one member or one close, then returns.
static void schemac__scan_step(struct Schemac__Dec *d)
{
    if (d->scan_done) return;
    schemac__scan_ws(d);

    if (d->scan_depth == 0) {
        if (d->root_done) {
#if SCHEMAC_VALIDATE
            if (d->scan_p != d->end) SCHEMAC__FAIL(d->scan_p, SCHEMAC_ERR_SYNTAX);
#endif
            d->scan_done = 1;
            return;
        }
    } else {
        int  top   = d->scan_depth - 1;
        char close = d->open[top].obj ? '}' : ']';

        if (d->scan_p < d->end && *d->scan_p == close) {
            d->scan_p++;
            d->counts[d->open[top].slot].end = (uint32_t)(d->scan_p - d->base);
            d->counts[d->open[top].slot].n = d->open[top].len;
            if (--d->scan_depth == 0) d->root_done = 1;
            return;
        }
        if (d->open[top].len > 0) {
            if (d->scan_p >= d->end || *d->scan_p != ',') {
                SCHEMAC__FAIL(d->scan_p, SCHEMAC_ERR_SYNTAX);
                return;
            }
            d->scan_p++;
            schemac__scan_ws(d);
        }
        if (d->open[top].obj) {
            schemac__scan_string(d);
            schemac__scan_ws(d);
            if (d->scan_p >= d->end || *d->scan_p != ':') {
                SCHEMAC__FAIL(d->scan_p, SCHEMAC_ERR_SYNTAX);
                return;
            }
            d->scan_p++;
            schemac__scan_ws(d);
        }
        d->open[top].len++;
    }

    if (d->scan_p >= d->end) {
        SCHEMAC__FAIL(d->scan_p, SCHEMAC_ERR_SYNTAX);
        return;
    }

    switch (*d->scan_p) {
    case '{':
    case '[': {
        if (d->scan_depth >= SCHEMAC_MAX_DEPTH) {
            SCHEMAC__FAIL(d->scan_p, SCHEMAC_ERR_DEPTH);
            return;
        }
        schemac__counts_room(d);
        schemac__open_room(d);
        uint32_t slot = d->count_n++;
        d->counts[slot].at = (uint32_t)(d->scan_p - d->base);
        d->counts[slot].n  = UINT32_MAX;

        d->open[d->scan_depth] = (struct Schemac__Open){
            .slot = slot, .obj = *d->scan_p == '{'};
        d->scan_depth++;
        d->scan_p++;
        return;
    }
    case '"':
        schemac__scan_string(d);
        break;
    case 't':
        schemac__scan_literal(d, "true", 4);
        break;
    case 'f':
        schemac__scan_literal(d, "false", 5);
        break;
    case 'n':
        schemac__scan_literal(d, "null", 4);
        break;
    default:
        schemac__scan_number(d);
        break;
    }
    if (d->scan_depth == 0) d->root_done = 1;
}

SCHEMAC__API void schemac_dec_init(struct Schemac__Dec *d, char *buf, size_t n,
                   struct SchemacArena *perm, struct SchemacArena *scratch)
{
    // The count table starts empty and grows as containers are found, so a
    // document with none reserves none.
    *d = (struct Schemac__Dec){
        .p = buf, .end = buf + n, .base = buf, .perm = perm, .scratch = scratch,
        .scan_p = buf,
    };
}

// The entry for the container at the cursor, with the scanner driven far enough
// to have closed it. Both the member count and the extent come from here, so
// skipping a container costs a lookup rather than another walk over its bytes.
static struct Schemac__Count *schemac__container_at_cursor(struct Schemac__Dec *d)
{
    uint32_t want = (uint32_t)(d->p - d->base);

    for (;;) {
        // The cursor only moves forward; entries the parse skipped past are
        // simply stepped over.
        while (d->count_at < d->count_n && d->counts[d->count_at].at < want)
            d->count_at++;

        if (d->count_at < d->count_n && d->counts[d->count_at].at == want) {
            uint32_t slot = d->count_at;
            schemac__scan_advance(d, NULL, slot);
            if (d->counts[slot].n == UINT32_MAX) {
                SCHEMAC__FAIL(d->p, SCHEMAC_ERR_SYNTAX);
                return NULL;
            }
            return &d->counts[slot];
        }
        if (d->scan_done) {
            SCHEMAC__FAIL(d->p, SCHEMAC_ERR_SYNTAX);
            return NULL;
        }
        schemac__scan_step(d);
    }
}

SCHEMAC__API uint32_t schemac_count(struct Schemac__Dec *d)
{
    schemac_ws(d);
    struct Schemac__Count *c = schemac__container_at_cursor(d);
    return c ? c->n : 0;
}

// Decoding rewrites strings in place, so the scan must have read a byte before
// the parse overwrites it. The scan sits on a member boundary, so one step
// consumes the whole member being looked at.
static void schemac__scan_past_cursor(struct Schemac__Dec *d)
{
    if (d->scan_p > d->p) return; // the common case: already ahead
    schemac__scan_advance(d, d->p, UINT32_MAX);
}

SCHEMAC__API void schemac_dec_finish(struct Schemac__Dec *d)
{
#if SCHEMAC_VALIDATE
    schemac__scan_advance(d, NULL, UINT32_MAX);
#else
    (void)d;
#endif
}

// --- strings -----------------------------------------------------------------

static char *schemac__utf8_put(char *w, uint32_t cp)
{
    if (cp < 0x80) { *w++ = (char)cp; }
    else if (cp < 0x800) {
        *w++ = (char)(0xC0 | (cp >> 6));
        *w++ = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        *w++ = (char)(0xE0 | (cp >> 12));
        *w++ = (char)(0x80 | ((cp >> 6) & 0x3F));
        *w++ = (char)(0x80 | (cp & 0x3F));
    } else {
        *w++ = (char)(0xF0 | (cp >> 18));
        *w++ = (char)(0x80 | ((cp >> 12) & 0x3F));
        *w++ = (char)(0x80 | ((cp >> 6) & 0x3F));
        *w++ = (char)(0x80 | (cp & 0x3F));
    }
    return w;
}

static bool schemac__skip_string(struct Schemac__Dec *d);

// A string inside a kept region, where unescaping over the input would destroy
// bytes the caller still means to echo. The quoted text is copied to perm --
// the value outlives the decode -- and unescaped there by schemac_str itself,
// so the escape rules stay in one place. schemac_key does the same for the one
// key in a thousand that carries an escape.
static struct SchemacStr schemac__str_kept(struct Schemac__Dec *d)
{
    char *start = d->p;
    (void)schemac__skip_string(d);
    uint32_t n = (uint32_t)(d->p - start); // both quotes included

    char *copy = SCHEMAC__NEW(d->perm, char, n);
    memcpy(copy, start, n);

    struct Schemac__Dec tmp = *d;
    tmp.p   = copy;
    tmp.end = copy + n;
    // The copy is not the input, so the scanner must not be driven across it:
    // park it at the end so schemac_str finds nothing to wait for.
    tmp.scan_p     = tmp.end;
    tmp.keep_depth = 0;
    return schemac_str(&tmp);
}

SCHEMAC__API struct SchemacStr schemac_str(struct Schemac__Dec *d)
{
    schemac_ws(d);
    schemac__scan_past_cursor(d);
    if (d->keep_depth) return schemac__str_kept(d);
    schemac_byte(d, '"');

    char *start = d->p, *w = d->p, *r = d->p;
    for (;;) {
        // Clean runs are the overwhelming majority, so move them in one go and
        // only decode at a backslash.
        char *run = r;
        r = (char *)schemac__run_end(r, d->end, 0);
        while (r < d->end && *r != '"' && *r != '\\') r++;
        if (r > run) {
            if (w != run) memmove(w, run, (size_t)(r - run));
            w += r - run;
        }
        if (r >= d->end) {
            SCHEMAC__FAIL(r, SCHEMAC_ERR_SYNTAX);
            return (struct SchemacStr){0};
        }
        if (*r == '"') break;

        r++; // past the backslash
        if (r >= d->end) {
            SCHEMAC__FAIL(r, SCHEMAC_ERR_SYNTAX);
            return (struct SchemacStr){0};
        }
        switch (*r++) {
        case '"':
            *w++ = '"';
            break;
        case '\\':
            *w++ = '\\';
            break;
        case '/':
            *w++ = '/';
            break;
        case 'b':
            *w++ = '\b';
            break;
        case 'f':
            *w++ = '\f';
            break;
        case 'n':
            *w++ = '\n';
            break;
        case 'r':
            *w++ = '\r';
            break;
        case 't':
            *w++ = '\t';
            break;
        case 'u': {
            if (r + 4 > d->end) {
                SCHEMAC__FAIL(r, SCHEMAC_ERR_SYNTAX);
                return (struct SchemacStr){0};
            }
            uint32_t cp = schemac__hex4(r);
            r += 4;
            // The one escape left undecoded. A NUL in the middle of the bytes
            // would end the string early for every reader of it, so these six
            // characters stay as they arrived and pass back out unchanged --
            // which round-trips, where truncating or rejecting would not.
            // \u0000 is the only way a JSON string can hold U+0000 at all: a
            // raw control byte is invalid and refused above.
            if (cp == 0) {
                memcpy(w, r - 6, 6); // w is at or before the backslash
                w += 6;
                break;
            }
            if (cp >= 0xD800 && cp <= 0xDBFF) {
                if (r + 6 > d->end || r[0] != '\\' || r[1] != 'u') {
                    SCHEMAC__FAIL(r, SCHEMAC_ERR_UTF8);
                    return (struct SchemacStr){0};
                }
                uint32_t lo = schemac__hex4(r + 2);
                if (lo < 0xDC00 || lo > 0xDFFF) {
                    SCHEMAC__FAIL(r, SCHEMAC_ERR_UTF8);
                    return (struct SchemacStr){0};
                }
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                r += 6;
            } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                SCHEMAC__FAIL(r, SCHEMAC_ERR_UTF8);
                return (struct SchemacStr){0};
            }
            w = schemac__utf8_put(w, cp);
            break;
        }
        default:
            SCHEMAC__FAIL(r - 1, SCHEMAC_ERR_SYNTAX);
            return (struct SchemacStr){0};
        }
    }

    d->p = r + 1; // past the closing quote
    *w   = '\0'; // fits: w is at or before that quote
    return (struct SchemacStr){start, (uint32_t)(w - start)};
}

// --- scalars -----------------------------------------------------------------

SCHEMAC__API int64_t schemac_i64(struct Schemac__Dec *d)
{
    schemac_ws(d);
    int neg = 0;
    if (d->p < d->end && *d->p == '-') {
        neg = 1;
        d->p++;
    }
#if SCHEMAC_VALIDATE
    if (d->p >= d->end || *d->p < '0' || *d->p > '9') {
        SCHEMAC__FAIL(d->p, SCHEMAC_ERR_TYPE);
        return 0;
    }
#endif
    uint64_t u = 0;
    int      over = 0;
    while (d->p < d->end && *d->p >= '0' && *d->p <= '9') {
        uint64_t digit = (uint64_t)(*d->p++ - '0');
        if (u > (UINT64_MAX - digit) / 10) {
            over = 1;
            continue;
        }
        u = u * 10 + digit;
    }

    // The negative limit has no positive counterpart, so the magnitude is
    // checked as unsigned and converted by complement rather than by negating a
    // value that cannot be represented.
    uint64_t limit = neg ? (uint64_t)INT64_MAX + 1 : (uint64_t)INT64_MAX;
#if SCHEMAC_VALIDATE
    if (over || u > limit) {
        SCHEMAC__FAIL(d->p, SCHEMAC_ERR_RANGE);
        return 0;
    }
#else
    (void)over;
    if (u > limit) u = limit;
#endif
    return neg ? (int64_t)(~u + 1) : (int64_t)u;
}

SCHEMAC__API uint64_t schemac_u64(struct Schemac__Dec *d)
{
    schemac_ws(d);
#if SCHEMAC_VALIDATE
    if (d->p >= d->end || *d->p < '0' || *d->p > '9') {
        SCHEMAC__FAIL(d->p, SCHEMAC_ERR_TYPE);
        return 0;
    }
#endif
    uint64_t u = 0;
    int      over = 0;
    while (d->p < d->end && *d->p >= '0' && *d->p <= '9') {
        uint64_t digit = (uint64_t)(*d->p++ - '0');
        if (u > (UINT64_MAX - digit) / 10) {
            over = 1;
            continue;
        }
        u = u * 10 + digit;
    }
#if SCHEMAC_VALIDATE
    if (over) {
        SCHEMAC__FAIL(d->p, SCHEMAC_ERR_RANGE);
        return 0;
    }
#else
    if (over) u = UINT64_MAX;
#endif
    return u;
}

// Powers of ten that a double holds exactly. Within this range a single
// multiply or divide is correctly rounded, so the result is bit-exact.
static const double schemac__pow10_exact[] = {
    1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8,  1e9,  1e10, 1e11,
    1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22,
};

// Macros, not enum constants: a generated header #undefs these on its way
// out, and an enum constant cannot be undefined.
#define SCHEMAC__POW10_EXACT_MAX       22
#define SCHEMAC__MANTISSA_EXACT_DIGITS 19

SCHEMAC__API double schemac_f64(struct Schemac__Dec *d)
{
    schemac_ws(d);
    const char *start = d->p;
    (void)start; // only the validating build reports on it

    int neg = 0;
    if (d->p < d->end && *d->p == '-') {
        neg = 1;
        d->p++;
    }

    // The mantissa is accumulated as an integer; digits past what a uint64 can
    // hold only move the exponent, since they cannot change the value by more
    // than the rounding already applied.
    uint64_t mant = 0;
    int      digits = 0, exp = 0;
    while (d->p < d->end && *d->p >= '0' && *d->p <= '9') {
        if (digits < SCHEMAC__MANTISSA_EXACT_DIGITS) {
            mant = mant * 10 + (uint64_t)(*d->p - '0');
            if (mant || *d->p != '0') digits++;
        } else {
            exp++;
        }
        d->p++;
    }
    if (d->p < d->end && *d->p == '.') {
        d->p++;
#if SCHEMAC_VALIDATE
        if (d->p >= d->end || *d->p < '0' || *d->p > '9') {
            SCHEMAC__FAIL(d->p, SCHEMAC_ERR_SYNTAX);
            return 0;
        }
#endif
        while (d->p < d->end && *d->p >= '0' && *d->p <= '9') {
            if (digits < SCHEMAC__MANTISSA_EXACT_DIGITS) {
                mant = mant * 10 + (uint64_t)(*d->p - '0');
                if (mant || *d->p != '0') digits++;
                exp--;
            }
            d->p++;
        }
    }
#if SCHEMAC_VALIDATE
    if (digits == 0 && mant == 0 && d->p == start + neg) {
        SCHEMAC__FAIL(start, SCHEMAC_ERR_TYPE);
        return 0;
    }
#endif
    if (d->p < d->end && (*d->p == 'e' || *d->p == 'E')) {
        d->p++;
        int esign = 1;
        if (d->p < d->end && (*d->p == '+' || *d->p == '-'))
            esign = (*d->p++ == '-') ? -1 : 1;
#if SCHEMAC_VALIDATE
        if (d->p >= d->end || *d->p < '0' || *d->p > '9') {
            SCHEMAC__FAIL(d->p, SCHEMAC_ERR_SYNTAX);
            return 0;
        }
#endif
        int e = 0;
        while (d->p < d->end && *d->p >= '0' && *d->p <= '9') {
            // Clamped rather than accumulated: an exponent this large already
            // decides the answer, and overflowing the counter is undefined.
            if (e < 100000) e = e * 10 + (*d->p - '0');
            d->p++;
        }
        exp += esign * e;
    }

    if (mant == 0) return neg ? -0.0 : 0.0;

    double v;
    if (exp >= -SCHEMAC__POW10_EXACT_MAX && exp <= SCHEMAC__POW10_EXACT_MAX &&
        mant <= (UINT64_C(1) << 53)) {
        // One rounding, so this is the correctly rounded result.
        v = exp >= 0 ? (double)mant * schemac__pow10_exact[exp]
                     : (double)mant / schemac__pow10_exact[-exp];
    } else if (exp > 308 + SCHEMAC__MANTISSA_EXACT_DIGITS) {
        v = DBL_MAX * 2; // overflows to infinity
    } else if (exp < -340 - SCHEMAC__MANTISSA_EXACT_DIGITS) {
        v = 0.0;
    } else {
        // Outside the exact range the scaling is done in the largest exact
        // steps available, which keeps the error to a small number of ulp
        // rather than compounding it digit by digit.
        v = (double)mant;
        int e = exp;
        while (e > 0) {
            int step = e > SCHEMAC__POW10_EXACT_MAX ? SCHEMAC__POW10_EXACT_MAX : e;
            v *= schemac__pow10_exact[step];
            e -= step;
        }
        while (e < 0) {
            int step = -e > SCHEMAC__POW10_EXACT_MAX ? SCHEMAC__POW10_EXACT_MAX : -e;
            v /= schemac__pow10_exact[step];
            e += step;
        }
    }
    return neg ? -v : v;
}

SCHEMAC__API int schemac_bool(struct Schemac__Dec *d)
{
    schemac_ws(d);
    if (d->end - d->p >= 4 && memcmp(d->p, "true", 4) == 0) {
        d->p += 4;
        return 1;
    }
#if SCHEMAC_VALIDATE
    if (d->end - d->p < 5 || memcmp(d->p, "false", 5) != 0)
        SCHEMAC__FAIL(d->p, SCHEMAC_ERR_TYPE);
#endif
    d->p += 5;
    return 0;
}

SCHEMAC__API void schemac_null(struct Schemac__Dec *d)
{
    schemac_ws(d);
#if SCHEMAC_VALIDATE
    if (d->end - d->p < 4 || memcmp(d->p, "null", 4) != 0)
        SCHEMAC__FAIL(d->p, SCHEMAC_ERR_TYPE);
#endif
    d->p += 4;
}

// --- spans -------------------------------------------------------------------

// Walks a string without writing. The region may yet be handed back as a raw
// span, so skipping must leave the bytes as they arrived -- keys included.
//
// Reports whether it crossed an escape, which a caller would otherwise
// rediscover by searching the bytes this just walked.
static bool schemac__skip_string(struct Schemac__Dec *d)
{
    bool escaped = false;
    schemac_byte(d, '"');
    for (;;) {
        d->p = (char *)schemac__run_end(d->p, d->end, 0);
        if (d->p >= d->end || *d->p == '"') break;
        if (*d->p == '\\') {
            escaped = true;
            d->p += (d->p + 1 < d->end && d->p[1] == 'u') ? 6 : 2;
        } else {
            d->p++;
        }
    }
    schemac_byte(d, '"');
    return escaped;
}

// Walks one value without writing anything, keeping the count cursor in step.
SCHEMAC__API void schemac_skip(struct Schemac__Dec *d)
{
    schemac_ws(d);
    if (d->p >= d->end) {
        SCHEMAC__FAIL(d->p, SCHEMAC_ERR_SYNTAX);
        return;
    }

    switch (*d->p) {
    case '{':
    case '[': {
        // The scanner recorded where this container ends, so there is nothing
        // to rediscover.
        struct Schemac__Count *c = schemac__container_at_cursor(d);
        if (c) d->p = d->base + c->end;
        return;
    }
    case '"':
        schemac__skip_string(d);
        return;
    case 't':
        d->p += 4;
        return;
    case 'f':
        d->p += 5;
        return;
    case 'n':
        d->p += 4;
        return;
    default: {
        while (d->p < d->end) {
            char c = *d->p;
            if ((c < '0' || c > '9') && c != '-' && c != '+' && c != '.' &&
                c != 'e' && c != 'E') break;
            d->p++;
        }
        return;
    }
    }
}

SCHEMAC__API struct SchemacStr schemac_key(struct Schemac__Dec *d)
{
    schemac_ws(d);
    // The key itself is not rewritten here, but a caller keeping an unknown
    // member terminates it in place, so the scanner has to be past it too.
    schemac__scan_past_cursor(d);
    char    *start   = d->p;
    bool     escaped = schemac__skip_string(d);
    char    *body    = start + 1;
    uint32_t n       = (uint32_t)(d->p - start - 2);

    if (!escaped) return (struct SchemacStr){body, n};

    // Rare path: unescape a scratch copy, so the escape rules stay in one
    // place and the input is still untouched.
    char *copy = SCHEMAC__NEW(d->scratch, char, n + 2);
    memcpy(copy, start, n + 2);
    struct Schemac__Dec tmp = *d;
    tmp.p   = copy;
    tmp.end = copy + n + 2;
    // The copy is not the input, so the scanner must not be driven across it:
    // park it at the end so schemac_str finds nothing to wait for.
    tmp.scan_p = tmp.end;
    return schemac_str(&tmp);
}

SCHEMAC__API struct SchemacStr schemac_peek_tag(struct Schemac__Dec *d,
                                                const char *key, uint32_t key_n)
{
    struct Schemac__Mark m = schemac_mark(d);
    struct SchemacStr  found = {0};

    schemac_ws(d);
    if (d->p >= d->end || *d->p != '{') { schemac_release(d, m); return found;
    }
    uint32_t n = schemac_count(d);
    d->p++;
    for (uint32_t i = 0; i < n; i++) {
        schemac_ws(d);
        struct SchemacStr k = schemac_key(d);
        schemac_ws(d);
        schemac_byte(d, ':');
        schemac_ws(d);
        if (k.n == key_n && memcmp(k.p, key, key_n) == 0 &&
            d->p < d->end && *d->p == '"') {
            char *vs = d->p + 1;
            (void)schemac__skip_string(d);
            found = (struct SchemacStr){vs, (uint32_t)(d->p - vs - 1)};
            break;
        }
        schemac_skip(d);
        schemac_ws(d);
        if (i + 1 < n) schemac_byte(d, ',');
    }
    schemac_release(d, m);
    return found;
}

SCHEMAC__API uint64_t schemac_peek_keys(struct Schemac__Dec *d,
                                        const char *const *keys,
                                        const uint32_t *lens, uint32_t n_keys)
{
    struct Schemac__Mark m = schemac_mark(d);
    uint64_t seen = 0;

    schemac_ws(d);
    if (d->p >= d->end || *d->p != '{') { schemac_release(d, m); return 0;
    }
    uint32_t n = schemac_count(d);
    d->p++;
    for (uint32_t i = 0; i < n; i++) {
        schemac_ws(d);
        struct SchemacStr k = schemac_key(d);
        schemac_ws(d);
        schemac_byte(d, ':');
        for (uint32_t j = 0; j < n_keys; j++)
            if (k.n == lens[j] && memcmp(k.p, keys[j], k.n) == 0)
                seen |= UINT64_C(1) << j;
        schemac_skip(d);
        schemac_ws(d);

        // Every key is accounted for; the rest cannot change the answer, and
        // the cursor is restored either way.
        uint64_t all = n_keys == 64 ? ~UINT64_C(0)
                                    : (UINT64_C(1) << n_keys) - 1;
        if (seen == all) break;
        if (i + 1 < n) schemac_byte(d, ',');
    }
    schemac_release(d, m);
    return seen;
}

SCHEMAC__API struct SchemacRaw schemac_raw(struct Schemac__Dec *d)
{
    schemac_ws(d);
    const char *start = d->p;
    schemac_skip(d);
    return (struct SchemacRaw){start, (uint32_t)(d->p - start)};
}

SCHEMAC__API struct SchemacRaw schemac_keep(struct Schemac__Dec *d)
{
    struct Schemac__Mark here = schemac_mark(d);
    struct SchemacRaw    r    = schemac_raw(d);
    schemac_release(d, here);
    d->keep_depth++;
    return r;
}

// --- base64 ------------------------------------------------------------------

SCHEMAC__API struct SchemacBytes schemac_bytes(struct Schemac__Dec *d)
{
    schemac_ws(d);
    schemac__scan_past_cursor(d);
    schemac_byte(d, '"');

    // RFC 4648: four characters become three bytes, so the decode fits inside
    // the text it came from -- except inside a kept region, where those bytes
    // have to survive as they arrived and the decode goes to perm instead.
    unsigned char *w = (unsigned char *)d->p;
    const char    *r = d->p;
    uint32_t       acc = 0;
    int            bits = 0;

    if (d->keep_depth) {
        const char *q = r;
        while (q < d->end && *q != '"') q++;
        w = SCHEMAC__NEW(d->perm, unsigned char, ((size_t)(q - r) + 3) / 4 * 3);
    }
    unsigned char *start = w;

    while (r < d->end && *r != '"') {
        char c = *r++;
        int  v;
        if      (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '+') v = 62;
        else if (c == '/') v = 63;
        else if (c == '=') continue;
        else {
#if SCHEMAC_VALIDATE
            SCHEMAC__FAIL(r - 1, SCHEMAC_ERR_TYPE);
#endif
            continue;
        }
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            *w++ = (unsigned char)(acc >> bits);
        }
    }
    d->p = (char *)r;
    schemac_byte(d, '"');
    return (struct SchemacBytes){start, (uint32_t)(w - start)};
}

// --- encoding ----------------------------------------------------------------

// Bytes that must be escaped: the control range, plus quote and backslash.
static const char schemac__esc_table[256] = {
    1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1,
    1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1,
    ['"'] = 1, ['\\'] = 1,
};

#ifndef SCHEMAC_PRETTY

SCHEMAC__API void schemac_enc_open(struct Schemac__Enc *e, char open)
{ schemac_putc(e, open); }
SCHEMAC__API void schemac_enc_close(struct Schemac__Enc *e, char close)
{ schemac_putc(e, close); }
SCHEMAC__API void schemac_enc_colon(struct Schemac__Enc *e)
{ schemac_putc(e, ':'); }

SCHEMAC__API void schemac_enc_next(struct Schemac__Enc *e, int first)
{
    if (!first) schemac_putc(e, ',');
}

#else

static uint16_t schemac__column(const struct Schemac__Enc *e)
{
    size_t col = e->len - e->line;
    return col > UINT16_MAX ? UINT16_MAX : (uint16_t)col;
}

static void schemac__indent_to(struct Schemac__Enc *e, uint16_t col)
{
    schemac_putc(e, '\n');
    e->line = e->len;
    for (uint16_t i = 0; i < col; i++) schemac_putc(e, ' ');
}

static uint16_t schemac__level(const struct Schemac__Enc *e, int depth)
{
    return e->col[depth < SCHEMAC_ENC_NEST ? depth : SCHEMAC_ENC_NEST - 1];
}

SCHEMAC__API void schemac_enc_open(struct Schemac__Enc *e, char open)
{
    if (e->depth < SCHEMAC_ENC_NEST) e->col[e->depth] = schemac__column(e);
    e->depth++;
    schemac_putc(e, open);
    schemac_putc(e, ' ');
}

// Leading separator: the first member gets none, the rest start their line
// with one, so every member reads the same way down the column.
SCHEMAC__API void schemac_enc_next(struct Schemac__Enc *e, int first)
{
    if (first) return;
    schemac__indent_to(e, schemac__level(e, e->depth - 1));
    schemac_put(e, ", ", 2);
}

SCHEMAC__API void schemac_enc_close(struct Schemac__Enc *e, char close)
{
    e->depth--;
    schemac__indent_to(e, schemac__level(e, e->depth));
    schemac_putc(e, close);
}

SCHEMAC__API void schemac_enc_colon(struct Schemac__Enc *e)
{
    schemac_put(e, ": ", 2);
}

#endif

// \u0000 reaches here as its six literal bytes, having been the one escape the
// decoder left alone, and goes back out as those six. Called with s[0] == '\\\\',
// so on a NUL-terminated string the comparisons stop at the terminator of
// their own accord; a counted one has to bound itself first.
static int schemac__nul_escape(const char *s)
{
    return s[1] == 'u' && s[2] == '0' && s[3] == '0' && s[4] == '0' &&
           s[5] == '0';
}

static void schemac__esc_one(struct Schemac__Enc *e, char c)
{
    switch (c) {
    case '"':
        schemac_put(e, "\\\"", 2);
        return;
    case '\\':
        schemac_put(e, "\\\\", 2);
        return;
    case '\b':
        schemac_put(e, "\\b", 2);
        return;
    case '\f':
        schemac_put(e, "\\f", 2);
        return;
    case '\n':
        schemac_put(e, "\\n", 2);
        return;
    case '\r':
        schemac_put(e, "\\r", 2);
        return;
    case '\t':
        schemac_put(e, "\\t", 2);
        return;
    default: {
        static const char hex[] = "0123456789abcdef";
        char u[6] = {'\\', 'u', '0', '0', hex[(unsigned char)c >> 4],
                     hex[c & 0xF]};
        schemac_put(e, u, 6);
    }
    }
}

SCHEMAC__API void schemac_enc_chars(struct Schemac__Enc *e, const char *s, size_t n)
{
    schemac_putc(e, '"');
    size_t run = 0;
    for (size_t i = 0; i < n; i++) {
        if (!schemac__esc_table[(unsigned char)s[i]]) {
            run++;
            continue;
        }
        if (s[i] == '\\' && n - i >= 6 && schemac__nul_escape(s + i)) {
            run += 6;
            i += 5;
            continue;
        }
        if (run) {
            schemac_put(e, s + i - run, run);
            run = 0;
        }
        schemac__esc_one(e, s[i]);
    }
    if (run) schemac_put(e, s + n - run, run);
    schemac_putc(e, '"');
}

SCHEMAC__API void schemac_enc_str(struct Schemac__Enc *e, struct SchemacStr s)
{ schemac_enc_chars(e, s.p, s.n); }

// The escape scan was already looking for the control range, quote and
// backslash, so it stops at the terminator without a pass to find it first.
SCHEMAC__API void schemac_enc_cstr(struct Schemac__Enc *e, const char *s)
{
    schemac_putc(e, '"');
    for (const char *run = s;;) {
        while (!schemac__esc_table[(unsigned char)*s]) s++;
        if (*s == '\\' && schemac__nul_escape(s)) {
            s += 6;
            continue;
        }
        if (s > run) schemac_put(e, run, (size_t)(s - run));
        if (!*s) break;
        schemac__esc_one(e, *s++);
        run = s;
    }
    schemac_putc(e, '"');
}

SCHEMAC__API void schemac_enc_u64(struct Schemac__Enc *e, uint64_t v)
{
    char  tmp[20];
    char *end = tmp + sizeof tmp, *p = end;
    do {
        *--p = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    schemac_put(e, p, (size_t)(end - p));
}

SCHEMAC__API void schemac_enc_i64(struct Schemac__Enc *e, int64_t v)
{
    if (v < 0) {
        schemac_putc(e, '-');
        schemac_enc_u64(e, -(uint64_t)v);
    }
    else       { schemac_enc_u64(e, (uint64_t)v); }
}

SCHEMAC__API void schemac_enc_f64(struct Schemac__Enc *e, double v)
{
    // JSON has no infinity or NaN, and decoding can produce one: 1e400 is
    // syntactically fine and overflows. Encoding has to cope rather than spin,
    // since the digit loops below never terminate on an infinity.
    if (!(v > -DBL_MAX && v < DBL_MAX)) {
#if SCHEMAC_VALIDATE
        SCHEMAC__FAIL((const char *)0, SCHEMAC_ERR_RANGE);
#endif
        schemac_put(e, "null", 4);
        return;
    }

    // Integral values are the common case in practice and round-trip exactly.
    if (v == (double)(int64_t)v && v > -1e15 && v < 1e15) {
        schemac_enc_i64(e, (int64_t)v);
        return;
    }
    char tmp[32];
    int  n = 0;
    double a = v < 0 ? -v : v;
    if (v < 0) tmp[n++] = '-';
    // 17 significant digits round-trip any double.
    int exp = 0;
    while (a >= 10) {
        a /= 10;
        exp++;
    }
    while (a > 0 && a < 1) {
        a *= 10;
        exp--;
    }
    for (int i = 0; i < 17 && n < 24; i++) {
        int digit = (int)a;
        tmp[n++] = (char)('0' + digit);
        if (i == 0) tmp[n++] = '.';
        a = (a - digit) * 10;
    }
    schemac_put(e, tmp, (size_t)n);
    schemac_putc(e, 'e');
    schemac_enc_i64(e, exp);
}

SCHEMAC__API void schemac_enc_bytes(struct Schemac__Enc *e, struct SchemacBytes b)
{
    static const char b64[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    schemac_putc(e, '"');
    uint32_t i = 0;
    for (; i + 3 <= b.n; i += 3) {
        uint32_t v = ((uint32_t)b.p[i] << 16) | ((uint32_t)b.p[i + 1] << 8) |
                     b.p[i + 2];
        char q[4] = {b64[v >> 18], b64[(v >> 12) & 63], b64[(v >> 6) & 63],
                     b64[v & 63]};
        schemac_put(e, q, 4);
    }
    if (i < b.n) {
        uint32_t rem = b.n - i;
        uint32_t v   = (uint32_t)b.p[i] << 16;
        if (rem == 2) v |= (uint32_t)b.p[i + 1] << 8;
        char q[4] = {b64[v >> 18], b64[(v >> 12) & 63],
                     rem == 2 ? b64[(v >> 6) & 63] : '=', '='};
        schemac_put(e, q, 4);
    }
    schemac_putc(e, '"');
}

#if SCHEMAC_VALIDATE
// Structural check for a span nobody decoded. It needs no counts and has no
// arena to keep a stack in, so the nesting rides in two words: one bit per
// level for object-or-array, one for whether that level has a member yet. 64
// levels is far past anything a hand-built span should reach.
static void schemac__check_span(struct SchemacRaw r)
{
    const char *p = r.p, *end = r.p + r.n;
    uint64_t    is_obj = 0, has_member = 0;
    int         depth = 0;
    int         done = 0;

    for (;;) {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;

        if (depth == 0 && done) {
            if (p != end) SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
            return;
        }
        if (depth > 0) {
            uint64_t bit = UINT64_C(1) << (depth - 1);
            char close = (is_obj & bit) ? '}' : ']';
            if (p < end && *p == close) {
                p++;
                depth--;
                if (depth == 0) done = 1;
                continue;
            }
            if (has_member & bit) {
                if (p >= end || *p != ',') {
                    SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
                    return;
                }
                p++;
                while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
            }
            if (is_obj & bit) {
                if (p >= end || *p != '"') {
                    SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
                    return;
                }
                p++;
                while (p < end && *p != '"') p += (*p == '\\' && p + 1 < end) ? 2 : 1;
                if (p >= end) {
                    SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
                    return;
                }
                p++;
                while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
                if (p >= end || *p != ':') {
                    SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
                    return;
                }
                p++;
                while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
            }
            has_member |= bit;
        }

        if (p >= end) {
            SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
            return;
        }
        if (*p == '{' || *p == '[') {
            if (depth == 64) {
                SCHEMAC__FAIL(p, SCHEMAC_ERR_DEPTH);
                return;
            }
            uint64_t bit = UINT64_C(1) << depth;
            if (*p == '{') is_obj |= bit; else is_obj &= ~bit;
            has_member &= ~bit;
            depth++;
            p++;
            continue;
        }
        if (*p == '"') {
            p++;
            while (p < end && *p != '"') p += (*p == '\\' && p + 1 < end) ? 2 : 1;
            if (p >= end) {
                SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
                return;
            }
            p++;
        } else {
            const char *was = p;
            while (p < end && *p != ',' && *p != '}' && *p != ']' &&
                   *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') p++;
            if (p == was) {
                SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
                return;
            }
        }
        if (depth == 0) done = 1;
    }
}
#endif

SCHEMAC__API void schemac_enc_raw_except(struct Schemac__Enc *e,
                                          struct SchemacRaw r,
                                          const char *const *skip,
                                          const uint32_t *lens,
                                          uint32_t n_skip, int *first)
{
    const char *p = r.p, *end = r.p + r.n;

    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
    if (p >= end || *p != '{') return; // not an object: nothing to merge
    p++;

    for (;;) {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
        if (p >= end || *p == '}') return;

        if (*p != '"') return;
        const char *key = p + 1;
        p++;
        while (p < end && *p != '"') p += (*p == '\\' && p + 1 < end) ? 2 : 1;
        uint32_t key_n = (uint32_t)(p - key);
        if (p < end) p++;

        while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
        if (p >= end || *p != ':') return;
        p++;
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;

        // Find this member's extent without decoding it.
        const char *val = p;
        int         depth = 0;
        for (; p < end; p++) {
            if (*p == '"') {
                p++;
                while (p < end && *p != '"') p += (*p == '\\' && p + 1 < end) ? 2 : 1;
                continue;
            }
            if (*p == '{' || *p == '[') depth++;
            else if (*p == '}' || *p == ']') {
                if (depth == 0) break;
                depth--;
            } else if (*p == ',' && depth == 0) {
                break;
            }
        }

        bool declared = false;
        for (uint32_t i = 0; i < n_skip; i++)
            if (key_n == lens[i] && memcmp(key, skip[i], key_n) == 0) declared = true;

        if (!declared) {
            schemac_enc_next(e, *first);
            *first = 0;
            schemac_putc(e, '"');
            schemac_put(e, key, key_n);
            schemac_put(e, "\":", 2);
            schemac_enc_raw(e, (struct SchemacRaw){val, (uint32_t)(p - val)});
        }

        while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
        if (p < end && *p == ',') {
            p++;
            continue;
        }
        return;
    }
}

SCHEMAC__API void schemac_enc_raw(struct Schemac__Enc *e, struct SchemacRaw r)
{
#if SCHEMAC_VALIDATE
    schemac__check_span(r);
#endif

    // Dropping insignificant whitespace keeps a spliced span from carrying a
    // newline into a line-delimited transport.
    int in_string = 0;
    for (uint32_t i = 0; i < r.n; i++) {
        char c = r.p[i];
        if (in_string) {
            schemac_putc(e, c);
            if (c == '\\' && i + 1 < r.n) schemac_putc(e, r.p[++i]);
            else if (c == '"') in_string = 0;
            continue;
        }
        if (c == '"') {
            in_string = 1;
            schemac_putc(e, c);
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') continue;
        schemac_putc(e, c);
    }
}
