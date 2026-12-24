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
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define SCHEMAC__ONES  UINT64_C(0x0101010101010101)
#define SCHEMAC__HIGHS UINT64_C(0x8080808080808080)

static inline uint64_t schemac__has_byte(uint64_t v, unsigned char c)
{
    uint64_t x = v ^ (SCHEMAC__ONES * c);
    return (x - SCHEMAC__ONES) & ~x & SCHEMAC__HIGHS;
}
#endif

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
#endif
    // The last partial word, and the whole string where the word-at-a-time
    // path is not available. Callers rely on the answer naming a byte that
    // needs attention, so this cannot be left to them.
    while (p < end) {
        unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\') break;
        if (validating && (c < 0x20 || c >= 0x80)) break;
        p++;
    }
    return p;
}


// The byte after an escape sequence, its form checked. `p` is at the byte
// after the backslash. A surrogate pair is one sequence: its low half is
// checked here rather than left for a second visit to rediscover.
static char *schemac__esc_end(char *p, char *end)
{
    if (p >= end) {
        SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
        return end;
    }
#if SCHEMAC_VALIDATE
    switch (*p) {
    case '"': case '\\': case '/': case 'b':
    case 'f': case 'n': case 'r': case 't':
        return p + 1;
    case 'u': {
        if (end - p < 5) {
            SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
            return end;
        }
        uint32_t cp = schemac__hex4(p + 1);
        if (cp >= 0xD800 && cp <= 0xDBFF) {
            if (end - p < 11 || p[5] != '\\' || p[6] != 'u') {
                SCHEMAC__FAIL(p, SCHEMAC_ERR_UTF8);
                return end;
            }
            uint32_t lo = schemac__hex4(p + 7);
            if (lo < 0xDC00 || lo > 0xDFFF) {
                SCHEMAC__FAIL(p, SCHEMAC_ERR_UTF8);
                return end;
            }
            return p + 11;
        }
        if (cp >= 0xDC00 && cp <= 0xDFFF) {
            SCHEMAC__FAIL(p, SCHEMAC_ERR_UTF8);
            return end;
        }
        return p + 5;
    }
    default:
        SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
        return end;
    }
#else
    return p + (*p == 'u' ? 5 : 1);
#endif
}

// The byte after one UTF-8 sequence. Reached only for a byte that stopped a
// validating run: a control character, which JSON forbids unescaped, or the
// lead byte of a multi-byte sequence, which has to be checked whole.
static char *schemac__utf8_end(char *p, char *end)
{
#if SCHEMAC_VALIDATE
    unsigned char c = (unsigned char)*p;
    int           extra;
    uint32_t      cp;

    if (c < 0x20) {
        SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
        return end;
    }
    if      (c >= 0xC2 && c <= 0xDF) { extra = 1; cp = c & 0x1Fu; }
    else if (c >= 0xE0 && c <= 0xEF) { extra = 2; cp = c & 0x0Fu; }
    else if (c >= 0xF0 && c <= 0xF4) { extra = 3; cp = c & 0x07u; }
    else {
        SCHEMAC__FAIL(p, SCHEMAC_ERR_UTF8);
        return end;
    }
    if (p + extra >= end) {
        SCHEMAC__FAIL(p, SCHEMAC_ERR_UTF8);
        return end;
    }
    for (int i = 1; i <= extra; i++) {
        unsigned char cc = (unsigned char)p[i];
        if ((cc & 0xC0) != 0x80) {
            SCHEMAC__FAIL(p, SCHEMAC_ERR_UTF8);
            return end;
        }
        cp = (cp << 6) | (cc & 0x3Fu);
    }
    if ((extra == 2 && cp < 0x800) || (extra == 3 && cp < 0x10000) ||
        (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) {
        SCHEMAC__FAIL(p, SCHEMAC_ERR_UTF8);
        return end;
    }
    return p + extra + 1;
#else
    (void)end;
    return p + 1;
#endif
}

// One string, as it stands in the input: escapes and UTF-8 checked, nothing
// written. Every pass that crosses a string goes through here, so a string is
// held to the same rules whichever pass reaches it first. `escaped` reports
// whether an escape was crossed, which a caller would otherwise rediscover by
// searching the bytes this just walked.
static char *schemac__str_end(char *p, char *end, bool *escaped)
{
    if (p >= end || *p != '"') {
        SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
        return end;
    }
    p++;
    for (;;) {
        p = (char *)schemac__run_end(p, end, SCHEMAC_VALIDATE);
        if (p >= end) {
            SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
            return end;
        }
        unsigned char c = (unsigned char)*p;
        if (c == '"') return p + 1;
        if (c == '\\') {
            if (escaped) *escaped = true;
            p = schemac__esc_end(p + 1, end);
            continue;
        }
        p = schemac__utf8_end(p, end);
    }
}

// The end of a JSON number, held to the grammar: no leading zero, no bare
// point, an exponent with at least one digit.
static char *schemac__num_end(char *p, char *end)
{
    if (p < end && *p == '-') p++;
#if SCHEMAC_VALIDATE
    if (p >= end) {
        SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
        return end;
    }
    if (*p == '0') {
        p++;
    } else {
        if (*p < '1' || *p > '9') {
            SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
            return end;
        }
        while (p < end && *p >= '0' && *p <= '9') p++;
    }
    if (p < end && *p == '.') {
        p++;
        if (p >= end || *p < '0' || *p > '9') {
            SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
            return end;
        }
        while (p < end && *p >= '0' && *p <= '9') p++;
    }
    if (p < end && (*p == 'e' || *p == 'E')) {
        p++;
        if (p < end && (*p == '+' || *p == '-')) p++;
        if (p >= end || *p < '0' || *p > '9') {
            SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
            return end;
        }
        while (p < end && *p >= '0' && *p <= '9') p++;
    }
#else
    while (p < end) {
        char c = *p;
        if ((c < '0' || c > '9') && c != '.' && c != 'e' && c != 'E' &&
            c != '+' && c != '-') break;
        p++;
    }
#endif
    return p;
}

// One of the three bare words, checked.
static char *schemac__lit_end(char *p, char *end, const char *lit, size_t n)
{
#if SCHEMAC_VALIDATE
    if ((size_t)(end - p) < n || memcmp(p, lit, n) != 0) {
        SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
        return end;
    }
#else
    (void)lit;
    (void)end;
#endif
    return p + n;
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
    ((T *)schemac__regrow((a), (p), sizeof(T), alignof(T), (have), (want)))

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

// Advances the scanner by one member or one close, then returns.
static void schemac__scan_step(struct Schemac__Dec *d)
{
    schemac__scan_ws(d);

    if (d->scan_depth > 0) {
        int  top   = d->scan_depth - 1;
        char close = d->open[top].obj ? '}' : ']';

        if (d->scan_p < d->end && *d->scan_p == close) {
            d->scan_p++;
            d->counts[d->open[top].slot].end = (uint32_t)(d->scan_p - d->base);
            d->counts[d->open[top].slot].n = d->open[top].len;
            if (--d->scan_depth == 0) d->scan_done = 1;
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
            d->scan_p = schemac__str_end(d->scan_p, d->end, NULL);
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
        d->scan_p = schemac__str_end(d->scan_p, d->end, NULL);
        break;
    case 't':
        d->scan_p = schemac__lit_end(d->scan_p, d->end, "true", 4);
        break;
    case 'f':
        d->scan_p = schemac__lit_end(d->scan_p, d->end, "false", 5);
        break;
    case 'n':
        d->scan_p = schemac__lit_end(d->scan_p, d->end, "null", 4);
        break;
    default:
        d->scan_p = schemac__num_end(d->scan_p, d->end);
        break;
    }
    if (d->scan_depth == 0) d->scan_done = 1;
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

// Scans the container at the cursor and nothing else: a fresh scan starting
// there, run until that container closes. Everything nested inside is recorded
// on the way, so one scan answers for a whole subtree.
static void schemac__scan_here(struct Schemac__Dec *d)
{
    d->scan_p     = d->p;
    d->scan_depth = 0;
    d->scan_done  = 0;
    while (!d->scan_done) schemac__scan_step(d);
}

// The entry for the container at the cursor, with the scan driven far enough
// to have closed it. Both the member count and the extent come from here, so
// skipping a container costs a lookup rather than another walk over its bytes.
static struct Schemac__Count *schemac__container_at_cursor(struct Schemac__Dec *d)
{
    uint32_t want = (uint32_t)(d->p - d->base);

    // The cursor only moves forward, so entries an earlier scan recorded and
    // the parse then skipped past are simply stepped over.
    while (d->count_at < d->count_n && d->counts[d->count_at].at < want)
        d->count_at++;
    if (d->count_at < d->count_n && d->counts[d->count_at].at == want)
        return &d->counts[d->count_at];

    uint32_t slot = d->count_n;
    schemac__scan_here(d);
    if (slot >= d->count_n || d->counts[slot].at != want ||
        d->counts[slot].n == UINT32_MAX) {
        SCHEMAC__FAIL(d->p, SCHEMAC_ERR_SYNTAX);
        return NULL;
    }
    d->count_at = slot;
    return &d->counts[slot];
}

SCHEMAC__API uint32_t schemac_count(struct Schemac__Dec *d)
{
    schemac_ws(d);
    struct Schemac__Count *c = schemac__container_at_cursor(d);
    return c ? c->n : 0;
}

// The parse reads every byte it is given, and the scan only ever runs ahead of
// it, over a container the parse is about to enter or step over -- so by the
// time the parse is done the whole document has been checked except whatever
// follows it.
SCHEMAC__API void schemac_dec_finish(struct Schemac__Dec *d)
{
#if SCHEMAC_VALIDATE
    schemac_ws(d);
    if (d->p != d->end) SCHEMAC__FAIL(d->p, SCHEMAC_ERR_SYNTAX);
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
    tmp.p          = copy;
    tmp.end        = copy + n;
    tmp.keep_depth = 0;
    return schemac_str(&tmp);
}

SCHEMAC__API struct SchemacStr schemac_str(struct Schemac__Dec *d)
{
    schemac_ws(d);
    if (d->keep_depth) return schemac__str_kept(d);
    schemac_byte(d, '"');

    char *start = d->p, *w = d->p, *r = d->p;
    for (;;) {
        // Clean runs are the overwhelming majority, so move them in one go and
        // only decode at a backslash.
        char *run = r;
        for (;;) {
            r = (char *)schemac__run_end(r, d->end, SCHEMAC_VALIDATE);
            if (r >= d->end) break;
            unsigned char c = (unsigned char)*r;
            if (c == '"' || c == '\\') break;
            r = schemac__utf8_end(r, d->end); // a control byte, or multi-byte
        }
        if (r > run) {
            if (w != run) memmove(w, run, (size_t)(r - run));
            w += r - run;
        }
        if (r >= d->end) {
            SCHEMAC__FAIL(r, SCHEMAC_ERR_SYNTAX);
            return (struct SchemacStr){};
        }
        if (*r == '"') break;

        r++; // past the backslash
        if (r >= d->end) {
            SCHEMAC__FAIL(r, SCHEMAC_ERR_SYNTAX);
            return (struct SchemacStr){};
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
                return (struct SchemacStr){};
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
                    return (struct SchemacStr){};
                }
                uint32_t lo = schemac__hex4(r + 2);
                if (lo < 0xDC00 || lo > 0xDFFF) {
                    SCHEMAC__FAIL(r, SCHEMAC_ERR_UTF8);
                    return (struct SchemacStr){};
                }
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                r += 6;
            } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                SCHEMAC__FAIL(r, SCHEMAC_ERR_UTF8);
                return (struct SchemacStr){};
            }
            w = schemac__utf8_put(w, cp);
            break;
        }
        default:
            SCHEMAC__FAIL(r - 1, SCHEMAC_ERR_SYNTAX);
            return (struct SchemacStr){};
        }
    }

    d->p = r + 1; // past the closing quote
    *w   = '\0'; // fits: w is at or before that quote
    return (struct SchemacStr){start, (uint32_t)(w - start)};
}

// --- scalars -----------------------------------------------------------------

// After its sign, a JSON number starts with a digit, and a leading zero stands
// alone. Neither is enforced by what the readers below accept -- ".5" would
// read as 5 and "01" as 1 -- so it is enforced here, where the walk is the
// only pass over the number.
static inline void schemac__number_head(struct Schemac__Dec *d)
{
#if SCHEMAC_VALIDATE
    if (d->p >= d->end || d->p[0] < '0' || d->p[0] > '9')
        SCHEMAC__FAIL(d->p, SCHEMAC_ERR_TYPE);
    else if (d->p[0] == '0' && d->end - d->p >= 2 &&
             d->p[1] >= '0' && d->p[1] <= '9')
        SCHEMAC__FAIL(d->p, SCHEMAC_ERR_SYNTAX);
#else
    (void)d;
#endif
}

SCHEMAC__API int64_t schemac_i64(struct Schemac__Dec *d)
{
    schemac_ws(d);
    int neg = 0;
    if (d->p < d->end && *d->p == '-') {
        neg = 1;
        d->p++;
    }
    schemac__number_head(d);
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

//#opt schemac_u64
SCHEMAC__API uint64_t schemac_u64(struct Schemac__Dec *d)
{
    schemac_ws(d);
    schemac__number_head(d);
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
//#end

//#opt schemac_f64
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
    schemac__number_head(d);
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
//#end

//#opt schemac_bool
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
//#end

//#opt schemac_null
SCHEMAC__API void schemac_null(struct Schemac__Dec *d)
{
    schemac_ws(d);
#if SCHEMAC_VALIDATE
    if (d->end - d->p < 4 || memcmp(d->p, "null", 4) != 0)
        SCHEMAC__FAIL(d->p, SCHEMAC_ERR_TYPE);
#endif
    d->p += 4;
}
//#end

// --- spans -------------------------------------------------------------------

// Walks a string without writing. The region may yet be handed back as a raw
// span, so skipping must leave the bytes as they arrived -- keys included.
//
// Reports whether it crossed an escape, which a caller would otherwise
// rediscover by searching the bytes this just walked.
static bool schemac__skip_string(struct Schemac__Dec *d)
{
    bool escaped = false;
    d->p = schemac__str_end(d->p, d->end, &escaped);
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
        d->p = schemac__lit_end(d->p, d->end, "true", 4);
        return;
    case 'f':
        d->p = schemac__lit_end(d->p, d->end, "false", 5);
        return;
    case 'n':
        d->p = schemac__lit_end(d->p, d->end, "null", 4);
        return;
    default:
        d->p = schemac__num_end(d->p, d->end);
        return;
    }
}

SCHEMAC__API struct SchemacStr schemac_key(struct Schemac__Dec *d)
{
    schemac_ws(d);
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
    return schemac_str(&tmp);
}

//#opt schemac_peek_tag
SCHEMAC__API struct SchemacStr schemac_peek_tag(struct Schemac__Dec *d,
                                                const char *key, uint32_t key_n)
{
    struct Schemac__Mark m = schemac_mark(d);
    struct SchemacStr  found = {};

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
//#end

//#opt schemac_peek_keys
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
//#end

//#opt schemac_raw
SCHEMAC__API struct SchemacRaw schemac_raw(struct Schemac__Dec *d)
{
    schemac_ws(d);
    const char *start = d->p;
    schemac_skip(d);
    return (struct SchemacRaw){start, (uint32_t)(d->p - start)};
}
//#end

//#opt schemac_keep
SCHEMAC__API struct SchemacRaw schemac_keep(struct Schemac__Dec *d)
{
    struct Schemac__Mark here = schemac_mark(d);
    struct SchemacRaw    r    = schemac_raw(d);
    schemac_release(d, here);
    d->keep_depth++;
    return r;
}
//#end

//#opt schemac_bytes
// --- base64 ------------------------------------------------------------------

SCHEMAC__API struct SchemacBytes schemac_bytes(struct Schemac__Dec *d)
{
    schemac_ws(d);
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
//#end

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

//#opt schemac_enc_u64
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
//#end

SCHEMAC__API void schemac_enc_i64(struct Schemac__Enc *e, int64_t v)
{
    if (v < 0) {
        schemac_putc(e, '-');
        schemac_enc_u64(e, -(uint64_t)v);
    }
    else       { schemac_enc_u64(e, (uint64_t)v); }
}

//#opt schemac_enc_f64
SCHEMAC__API void schemac_enc_f64(struct Schemac__Enc *e, double v)
{
    // JSON has no infinity or NaN, and decoding can produce one: 1e400 is
    // syntactically fine and overflows. Encoding has to cope rather than spin,
    // since the digit loops below never terminate on an infinity.
    if (!(v > -DBL_MAX && v < DBL_MAX)) {
        SCHEMAC__ENC_FAIL("an infinity or a NaN", SCHEMAC_ERR_RANGE);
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
//#end

//#opt schemac_enc_bytes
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
//#end

#if SCHEMAC_VALIDATE
// Structural check for a span nobody decoded. It needs no counts and has no
// arena to keep a stack in, so the nesting rides in two words: one bit per
// level for object-or-array, one for whether that level has a member yet. 64
// levels is far past anything a hand-built span should reach.
static void schemac__check_span(struct SchemacRaw r)
{
    // No bytes is not a well-formed value, and the span of a member left unset
    // is a null pointer, which may not have even a zero added to it. Reported
    // as what it is -- a value of the caller's that cannot be written -- since
    // there is no position in it to point at.
    if (!r.n) {
        SCHEMAC__ENC_FAIL("a raw span", SCHEMAC_ERR_SYNTAX);
        return;
    }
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
    // Nothing kept, so nothing to merge back. Worth saying before `end` is
    // formed: a struct built by hand leaves this span null, and a null pointer
    // may not have even a zero added to it.
    if (!r.n) return;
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
