#include "schemac.h"

#include <float.h>

// --- scan --------------------------------------------------------------------
// Resumable, read-only scan for container counts and JSON validation.

// Decode four hex digits; the caller checks that all four bytes exist.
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

// Find the first quote or backslash, eight bytes at a time when supported.
// Validation also stops at control and non-ASCII bytes for further checks.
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
            // Check control and non-ASCII bytes separately.
            stop |= (v - SCHEMAC__ONES * 0x20) & ~v & SCHEMAC__HIGHS;
            stop |= v & SCHEMAC__HIGHS;
        }
        // Borrow can mark bytes above a match; the lowest marked byte is exact.
        if (stop) return p + (__builtin_ctzll(stop) >> 3);
        p += 8;
    }
#endif
    // Handle the remaining bytes, or the whole string on other platforms.
    while (p < end) {
        unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\') break;
        if (validating && (c < 0x20 || c >= 0x80)) break;
        p++;
    }
    return p;
}


// Validate an escape, including any surrogate pair, and return its end.
// p starts immediately after the backslash.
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

// Validate one UTF-8 sequence; reject unescaped control bytes.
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

// Scan a string without writing. Validate escapes and UTF-8 when enabled;
// report whether the string contains an escape.
static char *schemac__str_end(char *p, char *end, bool *escaped)
{
    if (p >= end || *p != '"') {
        SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
        return end;
    }
    p++;
    while ((p = (char *)schemac__run_end(p, end, SCHEMAC_VALIDATE)) < end) {
        unsigned char c = (unsigned char)*p;
        if (c == '"') return p + 1;
        if (c == '\\') {
            if (escaped) *escaped = true;
            p = schemac__esc_end(p + 1, end);
            continue;
        }
        p = schemac__utf8_end(p, end);
    }
    SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
    return end;
}

// Validate JSON number syntax and return its end.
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

// Grow scanner tables geometrically in the arena. Old storage remains until
// arena reset; all reads use the current pointers in d.
#define SCHEMAC__SEED 16 // enough for ordinary traffic to never grow at all

// Tables grow only when length equals capacity.
static void *schemac__regrow(struct SchemacArena *a, const void *old,
                             size_t size, size_t align, uint32_t have,
                             uint32_t want)
{
    void *p = schemac__alloc(a, size, align, want);
    if (have) memcpy(p, old, (size_t)have * size);
    return p;
}

// Explicit cast for generated C++ headers.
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

SCHEMAC__API void schemac__dec_init(struct Schemac__Dec *d, char *buf, size_t n,
                   struct SchemacArena *perm, struct SchemacArena *scratch)
{
    *d = (struct Schemac__Dec){
        .p = buf, .end = buf + n, .base = buf, .perm = perm, .scratch = scratch,
        .scan_p = buf,
    };
}

// Scan the current container and record all nested containers.
static void schemac__scan_here(struct Schemac__Dec *d)
{
    d->scan_p     = d->p;
    d->scan_depth = 0;
    d->scan_done  = 0;
    while (!d->scan_done) schemac__scan_step(d);
}

// Return the current container's count and extent, scanning if needed.
static struct Schemac__Count *schemac__container_at_cursor(struct Schemac__Dec *d)
{
    uint32_t want = (uint32_t)(d->p - d->base);

    // Skip entries preceding the parse cursor.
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

SCHEMAC__API uint32_t schemac__count(struct Schemac__Dec *d)
{
    schemac__ws(d);
    struct Schemac__Count *c = schemac__container_at_cursor(d);
    return c ? c->n : 0;
}

// Parsing and scanning validated the value; check for trailing data.
SCHEMAC__API void schemac__dec_finish(struct Schemac__Dec *d)
{
#if SCHEMAC_VALIDATE
    schemac__ws(d);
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

// Copy a preserved string to perm, then unescape it with the shared decoder.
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
    return schemac__str(&tmp);
}

SCHEMAC__API struct SchemacStr schemac__str(struct Schemac__Dec *d)
{
    schemac__ws(d);
    if (d->keep_depth) return schemac__str_kept(d);
    schemac__byte(d, '"');

    char *end = d->end; // nothing below moves it, and the scan reads it often
    char *start = d->p, *w = d->p, *r = d->p;
    while (1) {
        // Copy unescaped runs in bulk.
        char *run = r;
        while ((r = (char *)schemac__run_end(r, end, SCHEMAC_VALIDATE)) < end) {
            unsigned char c = (unsigned char)*r;
            if (c == '"' || c == '\\') break;
            r = schemac__utf8_end(r, end); // a control byte, or multi-byte
        }
        if (r > run) {
            if (w != run) memmove(w, run, (size_t)(r - run));
            w += r - run;
        }
        if (r >= end) {
            SCHEMAC__FAIL(r, SCHEMAC_ERR_SYNTAX);
            return (struct SchemacStr){};
        }
        if (*r == '"') break;

        r++; // past the backslash
        if (r >= end) {
            SCHEMAC__FAIL(r, SCHEMAC_ERR_SYNTAX);
            return (struct SchemacStr){};
        }
        switch (*r++) {
        case '"':  *w++ = '"';  break;
        case '\\': *w++ = '\\'; break;
        case '/':  *w++ = '/';  break;
        case 'b':  *w++ = '\b'; break;
        case 'f':  *w++ = '\f'; break;
        case 'n':  *w++ = '\n'; break;
        case 'r':  *w++ = '\r'; break;
        case 't':  *w++ = '\t'; break;
        case 'u': {
            if (r + 4 > end) {
                SCHEMAC__FAIL(r, SCHEMAC_ERR_SYNTAX);
                return (struct SchemacStr){};
            }
            uint32_t cp = schemac__hex4(r);
            r += 4;
            // Preserve \u0000 as six bytes so C strings round-trip without truncation.
            if (cp == 0) {
                memcpy(w, r - 6, 6); // w is at or before the backslash
                w += 6;
                break;
            }
            if (cp >= 0xD800 && cp <= 0xDBFF) {
                if (r + 6 > end || r[0] != '\\' || r[1] != 'u') {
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

// Reject a missing first digit or a leading zero before scalar conversion.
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

SCHEMAC__API int64_t schemac__i64(struct Schemac__Dec *d)
{
    schemac__ws(d);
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

    // Check the magnitude as unsigned: INT64_MIN has no signed positive value.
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

//#opt schemac__u64
SCHEMAC__API uint64_t schemac__u64(struct Schemac__Dec *d)
{
    schemac__ws(d);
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

//#opt schemac__f64
// Exact powers of ten for single-rounding conversion.
static const double schemac__pow10_exact[] = {
    1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8,  1e9,  1e10, 1e11,
    1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22,
};

// Macros allow generated headers to #undef these names.
#define SCHEMAC__POW10_EXACT_MAX       22
#define SCHEMAC__MANTISSA_EXACT_DIGITS 19

SCHEMAC__API double schemac__f64(struct Schemac__Dec *d)
{
    schemac__ws(d);
    const char *start = d->p;
    (void)start; // only the validating build reports on it

    int neg = 0;
    if (d->p < d->end && *d->p == '-') {
        neg = 1;
        d->p++;
    }

    // Accumulate the mantissa in uint64; excess digits adjust the exponent.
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
            // Clamp the exponent to avoid integer overflow.
            if (e < 100000) e = e * 10 + (*d->p - '0');
            d->p++;
        }
        exp += esign * e;
    }

    if (mant == 0) return neg ? -0.0 : 0.0;

    double v;
    if (exp >= -SCHEMAC__POW10_EXACT_MAX && exp <= SCHEMAC__POW10_EXACT_MAX &&
        mant <= (UINT64_C(1) << 53)) {
        v = exp >= 0 ? (double)mant * schemac__pow10_exact[exp]
                     : (double)mant / schemac__pow10_exact[-exp];
    } else if (exp > 308 + SCHEMAC__MANTISSA_EXACT_DIGITS) {
        v = DBL_MAX * 2; // overflows to infinity
    } else if (exp < -340 - SCHEMAC__MANTISSA_EXACT_DIGITS) {
        v = 0.0;
    } else {
        // Scale in exact-power steps to limit rounding error.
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

//#opt schemac__bool
SCHEMAC__API int schemac__bool(struct Schemac__Dec *d)
{
    schemac__ws(d);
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

//#opt schemac__null
SCHEMAC__API void schemac__null(struct Schemac__Dec *d)
{
    schemac__ws(d);
#if SCHEMAC_VALIDATE
    if (d->end - d->p < 4 || memcmp(d->p, "null", 4) != 0)
        SCHEMAC__FAIL(d->p, SCHEMAC_ERR_TYPE);
#endif
    d->p += 4;
}
//#end

// --- spans -------------------------------------------------------------------

// Scan without modifying raw bytes; report whether an escape was present.
static bool schemac__skip_string(struct Schemac__Dec *d)
{
    bool escaped = false;
    d->p = schemac__str_end(d->p, d->end, &escaped);
    return escaped;
}

// Walks one value without writing anything, keeping the count cursor in step.
SCHEMAC__API void schemac__skip(struct Schemac__Dec *d)
{
    schemac__ws(d);
    if (d->p >= d->end) {
        SCHEMAC__FAIL(d->p, SCHEMAC_ERR_SYNTAX);
        return;
    }

    switch (*d->p) {
    case '{':
    case '[': {
        struct Schemac__Count *c = schemac__container_at_cursor(d);
        if (c) d->p = d->base + c->end;
        return;
    }
    case '"': schemac__skip_string(d);                           return;
    case 't': d->p = schemac__lit_end(d->p, d->end, "true", 4);  return;
    case 'f': d->p = schemac__lit_end(d->p, d->end, "false", 5); return;
    case 'n': d->p = schemac__lit_end(d->p, d->end, "null", 4);  return;
    default:  d->p = schemac__num_end(d->p, d->end);             return;
    }
}

SCHEMAC__API struct SchemacStr schemac__key(struct Schemac__Dec *d)
{
    schemac__ws(d);
    char    *start   = d->p;
    bool     escaped = schemac__skip_string(d);
    char    *body    = start + 1;
    uint32_t n       = (uint32_t)(d->p - start - 2);

    if (!escaped) return (struct SchemacStr){body, n};

    // Unescape in scratch to preserve the input.
    char *copy = SCHEMAC__NEW(d->scratch, char, n + 2);
    memcpy(copy, start, n + 2);
    struct Schemac__Dec tmp = *d;
    tmp.p   = copy;
    tmp.end = copy + n + 2;
    return schemac__str(&tmp);
}

//#opt schemac__peek_tag
SCHEMAC__API struct SchemacStr schemac__peek_tag(struct Schemac__Dec *d,
                                                const char *key, uint32_t key_n)
{
    struct Schemac__Mark m = schemac__mark(d);
    struct SchemacStr  found = {};

    schemac__ws(d);
    if (d->p >= d->end || *d->p != '{') { schemac__release(d, m); return found;
    }
    uint32_t n = schemac__count(d);
    d->p++;
    for (uint32_t i = 0; i < n; i++) {
        schemac__ws(d);
        struct SchemacStr k = schemac__key(d);
        schemac__ws(d);
        schemac__byte(d, ':');
        schemac__ws(d);
        if (k.n == key_n && memcmp(k.p, key, key_n) == 0 &&
            d->p < d->end && *d->p == '"') {
            char *vs = d->p + 1;
            (void)schemac__skip_string(d);
            found = (struct SchemacStr){vs, (uint32_t)(d->p - vs - 1)};
            break;
        }
        schemac__skip(d);
        schemac__ws(d);
        if (i + 1 < n) schemac__byte(d, ',');
    }
    schemac__release(d, m);
    return found;
}
//#end

//#opt schemac__peek_keys
SCHEMAC__API uint64_t schemac__peek_keys(struct Schemac__Dec *d,
                                        const char *const *keys,
                                        const uint32_t *lens, uint32_t n_keys)
{
    struct Schemac__Mark m = schemac__mark(d);
    uint64_t seen = 0;

    schemac__ws(d);
    if (d->p >= d->end || *d->p != '{') { schemac__release(d, m); return 0;
    }
    uint32_t n = schemac__count(d);
    d->p++;
    for (uint32_t i = 0; i < n; i++) {
        schemac__ws(d);
        struct SchemacStr k = schemac__key(d);
        schemac__ws(d);
        schemac__byte(d, ':');
        for (uint32_t j = 0; j < n_keys; j++)
            if (k.n == lens[j] && memcmp(k.p, keys[j], k.n) == 0)
                seen |= UINT64_C(1) << j;
        schemac__skip(d);
        schemac__ws(d);

        // All keys found; the remaining members cannot change the result.
        uint64_t all = n_keys == 64 ? ~UINT64_C(0)
                                    : (UINT64_C(1) << n_keys) - 1;
        if (seen == all) break;
        if (i + 1 < n) schemac__byte(d, ',');
    }
    schemac__release(d, m);
    return seen;
}
//#end

//#opt schemac__raw
SCHEMAC__API struct SchemacRaw schemac__raw(struct Schemac__Dec *d)
{
    schemac__ws(d);
    const char *start = d->p;
    schemac__skip(d);
    return (struct SchemacRaw){start, (uint32_t)(d->p - start)};
}
//#end

//#opt schemac__keep
SCHEMAC__API struct SchemacRaw schemac__keep(struct Schemac__Dec *d)
{
    struct Schemac__Mark here = schemac__mark(d);
    struct SchemacRaw    r    = schemac__raw(d);
    schemac__release(d, here);
    d->keep_depth++;
    return r;
}
//#end

//#opt schemac__bytes
// --- base64 ------------------------------------------------------------------

SCHEMAC__API struct SchemacBytes schemac__bytes(struct Schemac__Dec *d)
{
    schemac__ws(d);
    schemac__byte(d, '"');

    // Base64 decoding fits in place; preserved regions decode into perm.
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
    schemac__byte(d, '"');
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

SCHEMAC__API void schemac__enc_open(struct Schemac__Enc *e, char open)
{ schemac__putc(e, open); }
SCHEMAC__API void schemac__enc_close(struct Schemac__Enc *e, char close)
{ schemac__putc(e, close); }
SCHEMAC__API void schemac__enc_colon(struct Schemac__Enc *e)
{ schemac__putc(e, ':'); }

SCHEMAC__API void schemac__enc_next(struct Schemac__Enc *e, int first)
{
    if (!first) schemac__putc(e, ',');
}

#else

static uint16_t schemac__column(const struct Schemac__Enc *e)
{
    size_t col = e->len - e->line;
    return col > UINT16_MAX ? UINT16_MAX : (uint16_t)col;
}

static void schemac__indent_to(struct Schemac__Enc *e, uint16_t col)
{
    schemac__putc(e, '\n');
    e->line = e->len;
    for (uint16_t i = 0; i < col; i++) schemac__putc(e, ' ');
}

static uint16_t schemac__level(const struct Schemac__Enc *e, int depth)
{
    return e->col[depth < SCHEMAC__ENC_NEST ? depth : SCHEMAC__ENC_NEST - 1];
}

SCHEMAC__API void schemac__enc_open(struct Schemac__Enc *e, char open)
{
    if (e->depth < SCHEMAC__ENC_NEST) e->col[e->depth] = schemac__column(e);
    e->depth++;
    schemac__putc(e, open);
    schemac__putc(e, ' ');
}

// Prefix each member after the first with a separator.
SCHEMAC__API void schemac__enc_next(struct Schemac__Enc *e, int first)
{
    if (first) return;
    schemac__indent_to(e, schemac__level(e, e->depth - 1));
    schemac__put(e, ", ", 2);
}

SCHEMAC__API void schemac__enc_close(struct Schemac__Enc *e, char close)
{
    e->depth--;
    schemac__indent_to(e, schemac__level(e, e->depth));
    schemac__putc(e, close);
}

SCHEMAC__API void schemac__enc_colon(struct Schemac__Enc *e)
{
    schemac__put(e, ": ", 2);
}

#endif

// Recognize the preserved six-byte \u0000 escape. s starts at a backslash.
// Counted strings need a length check; C strings stop at their terminator.
static int schemac__nul_escape(const char *s)
{
    return s[1] == 'u' && s[2] == '0' && s[3] == '0' && s[4] == '0' &&
           s[5] == '0';
}

static void schemac__esc_one(struct Schemac__Enc *e, char c)
{
    switch (c) {
    case '"':  schemac__put(e, "\\\"", 2); return;
    case '\\': schemac__put(e, "\\\\", 2); return;
    case '\b': schemac__put(e, "\\b", 2);  return;
    case '\f': schemac__put(e, "\\f", 2);  return;
    case '\n': schemac__put(e, "\\n", 2);  return;
    case '\r': schemac__put(e, "\\r", 2);  return;
    case '\t': schemac__put(e, "\\t", 2);  return;
    default: {
        static const char hex[] = "0123456789abcdef";
        char u[6] = {'\\', 'u', '0', '0', hex[(unsigned char)c >> 4],
                     hex[c & 0xF]};
        schemac__put(e, u, 6);
    }
    }
}

SCHEMAC__API void schemac__enc_chars(struct Schemac__Enc *e, const char *s, size_t n)
{
    schemac__putc(e, '"');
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
            schemac__put(e, s + i - run, run);
            run = 0;
        }
        schemac__esc_one(e, s[i]);
    }
    if (run) schemac__put(e, s + n - run, run);
    schemac__putc(e, '"');
}

SCHEMAC__API void schemac__enc_str(struct Schemac__Enc *e, struct SchemacStr s)
{ schemac__enc_chars(e, s.p, s.n); }

// The escape scan also finds the NUL terminator.
SCHEMAC__API void schemac__enc_cstr(struct Schemac__Enc *e, const char *s)
{
    schemac__putc(e, '"');
    for (const char *run = s;;) {
        while (!schemac__esc_table[(unsigned char)*s]) s++;
        if (*s == '\\' && schemac__nul_escape(s)) {
            s += 6;
            continue;
        }
        if (s > run) schemac__put(e, run, (size_t)(s - run));
        if (!*s) break;
        schemac__esc_one(e, *s++);
        run = s;
    }
    schemac__putc(e, '"');
}

//#opt schemac__enc_u64
SCHEMAC__API void schemac__enc_u64(struct Schemac__Enc *e, uint64_t v)
{
    char  tmp[20];
    char *end = tmp + sizeof tmp, *p = end;
    do {
        *--p = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    schemac__put(e, p, (size_t)(end - p));
}
//#end

SCHEMAC__API void schemac__enc_i64(struct Schemac__Enc *e, int64_t v)
{
    if (v < 0) {
        schemac__putc(e, '-');
        schemac__enc_u64(e, -(uint64_t)v);
    }
    else       { schemac__enc_u64(e, (uint64_t)v); }
}

//#opt schemac__enc_f64
SCHEMAC__API void schemac__enc_f64(struct Schemac__Enc *e, double v)
{
    // Reject nonfinite values: JSON cannot encode them.
    if (!(v > -DBL_MAX && v < DBL_MAX)) {
        SCHEMAC__ENC_FAIL("an infinity or a NaN", SCHEMAC_ERR_RANGE);
        schemac__put(e, "null", 4);
        return;
    }

    // Encode integral values exactly.
    if (v == (double)(int64_t)v && v > -1e15 && v < 1e15) {
        schemac__enc_i64(e, (int64_t)v);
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
    schemac__put(e, tmp, (size_t)n);
    schemac__putc(e, 'e');
    schemac__enc_i64(e, exp);
}
//#end

//#opt schemac__enc_bytes
SCHEMAC__API void schemac__enc_bytes(struct Schemac__Enc *e, struct SchemacBytes b)
{
    static const char b64[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    schemac__putc(e, '"');
    uint32_t i = 0;
    for (; i + 3 <= b.n; i += 3) {
        uint32_t v = ((uint32_t)b.p[i] << 16) | ((uint32_t)b.p[i + 1] << 8) |
                     b.p[i + 2];
        char q[4] = {b64[v >> 18], b64[(v >> 12) & 63], b64[(v >> 6) & 63],
                     b64[v & 63]};
        schemac__put(e, q, 4);
    }
    if (i < b.n) {
        uint32_t rem = b.n - i;
        uint32_t v   = (uint32_t)b.p[i] << 16;
        if (rem == 2) v |= (uint32_t)b.p[i + 1] << 8;
        char q[4] = {b64[v >> 18], b64[(v >> 12) & 63],
                     rem == 2 ? b64[(v >> 6) & 63] : '=', '='};
        schemac__put(e, q, 4);
    }
    schemac__putc(e, '"');
}
//#end

//#opt schemac__enc_raw
#if SCHEMAC_VALIDATE
// Validate raw JSON with two 64-bit nesting masks: container type and
// whether each container has a member. Maximum depth is 64.
static void schemac__check_span(struct SchemacRaw r)
{
    // Reject empty spans before pointer arithmetic on a possibly null p.
    if (!r.n) {
        SCHEMAC__ENC_FAIL("a raw span", SCHEMAC_ERR_SYNTAX);
        return;
    }
    const char *p = r.p, *end = r.p + r.n;
    uint64_t    is_obj = 0, has_member = 0;
    int         depth = 0;
    int         done = 0;

    while (1) {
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

SCHEMAC__API void schemac__enc_raw(struct Schemac__Enc *e, struct SchemacRaw r)
{
#if SCHEMAC_VALIDATE
    schemac__check_span(r);
#endif

    // Remove whitespace so raw spans cannot break line-delimited output.
    int in_string = 0;
    for (uint32_t i = 0; i < r.n; i++) {
        char c = r.p[i];
        if (in_string) {
            schemac__putc(e, c);
            if (c == '\\' && i + 1 < r.n) schemac__putc(e, r.p[++i]);
            else if (c == '"') in_string = 0;
            continue;
        }
        if (c == '"') {
            in_string = 1;
            schemac__putc(e, c);
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') continue;
        schemac__putc(e, c);
    }
}

//#end

//#opt schemac__enc_raw_except
SCHEMAC__API void schemac__enc_raw_except(struct Schemac__Enc *e,
                                          struct SchemacRaw r,
                                          const char *const *skip,
                                          const uint32_t *lens,
                                          uint32_t n_skip, int *first)
{
    // An empty span needs no merge; avoid arithmetic on a null pointer.
    if (!r.n) return;
    const char *p = r.p, *end = r.p + r.n;

    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
    if (p >= end || *p != '{') return; // not an object: nothing to merge
    p++;

    while (1) {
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
            schemac__enc_next(e, *first);
            *first = 0;
            schemac__putc(e, '"');
            schemac__put(e, key, key_n);
            schemac__put(e, "\":", 2);
            schemac__enc_raw(e, (struct SchemacRaw){val, (uint32_t)(p - val)});
        }

        while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
        if (p < end && *p == ',') {
            p++;
            continue;
        }
        return;
    }
}
//#end
