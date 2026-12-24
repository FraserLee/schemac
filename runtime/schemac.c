#include "schemac.h"

//#opt DBL_MAX
#include <float.h>
//#end

// --- scan --------------------------------------------------------------------
// Read-only scan for container counts and JSON validation.

// Decode four hex digits; the caller checks that all four bytes exist.
static uint32_t schemac__hex4(const char *p) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        char     c = p[i];
        uint32_t x;
        if      (c >= '0' && c <= '9') x = (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f') x = (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') x = (uint32_t)(c - 'A' + 10);
        else SCHEMAC__FAIL(p + i, SCHEMAC_ERR_SYNTAX);
        v = (v << 4) | x;
    }
    return v;
}

// Find the first quote or backslash, eight bytes at a time when supported.
// Validation also stops at control and non-ASCII bytes for further checks.
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define SCHEMAC__ONES  UINT64_C(0x0101010101010101)
#define SCHEMAC__HIGHS UINT64_C(0x8080808080808080)

static inline uint64_t schemac__has_byte(uint64_t v, unsigned char c) {
    uint64_t x = v ^ (SCHEMAC__ONES * c);
    return (x - SCHEMAC__ONES) & ~x & SCHEMAC__HIGHS;
}
#endif

static inline char *schemac__run_end(char *p, char *end) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    while (end - p >= 8) {
        uint64_t v;
        memcpy(&v, p, 8);

        uint64_t stop = schemac__has_byte(v, '"') | schemac__has_byte(v, '\\');
#if SCHEMAC_VALIDATE
        // Check control and non-ASCII bytes separately.
        stop |= (v - SCHEMAC__ONES * 0x20) & ~v & SCHEMAC__HIGHS;
        stop |= v & SCHEMAC__HIGHS;
#endif
        // Borrow can mark bytes above a match; the lowest marked byte is exact.
        if (stop) return p + (__builtin_ctzll(stop) >> 3);
        p += 8;
    }
#endif
    // Handle the remaining bytes, or the whole string on other platforms.
    while (p < end) {
        unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\') break;
        if (SCHEMAC_VALIDATE && (c < 0x20 || c >= 0x80)) break;
        p++;
    }
    return p;
}

// Validate an escape, including any surrogate pair, and return its end.
// p starts immediately after the backslash.
static char *schemac__esc_end(char *p, char *end) {
    if (p >= end) SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
#if SCHEMAC_VALIDATE
    switch (*p) {
    case '"': case '\\': case '/': case 'b':
    case 'f': case 'n': case 'r': case 't':
        return p + 1;
    case 'u': {
        if (end - p < 5) SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
        uint32_t cp = schemac__hex4(p + 1);
        if (cp >= 0xD800 && cp <= 0xDBFF) {
            if (end - p < 11 || p[5] != '\\' || p[6] != 'u')
                SCHEMAC__FAIL(p, SCHEMAC_ERR_UTF8);
            uint32_t lo = schemac__hex4(p + 7);
            if (lo < 0xDC00 || lo > 0xDFFF) SCHEMAC__FAIL(p, SCHEMAC_ERR_UTF8);
            return p + 11;
        }
        if (cp >= 0xDC00 && cp <= 0xDFFF) SCHEMAC__FAIL(p, SCHEMAC_ERR_UTF8);
        return p + 5;
    }
    default:
        SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
    }
#else
    return p + (*p == 'u' ? 5 : 1);
#endif
}

// Validate one UTF-8 sequence; reject unescaped control bytes.
static char *schemac__utf8_end(char *p, char *end) {
#if SCHEMAC_VALIDATE
    unsigned char c = (unsigned char)*p;
    int           extra;
    uint32_t      cp;

    if (c < 0x20) SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
    if      (c >= 0xC2 && c <= 0xDF) { extra = 1; cp = c & 0x1Fu; }
    else if (c >= 0xE0 && c <= 0xEF) { extra = 2; cp = c & 0x0Fu; }
    else if (c >= 0xF0 && c <= 0xF4) { extra = 3; cp = c & 0x07u; }
    else SCHEMAC__FAIL(p, SCHEMAC_ERR_UTF8);
    if (p + extra >= end) SCHEMAC__FAIL(p, SCHEMAC_ERR_UTF8);
    for (int i = 1; i <= extra; i++) {
        unsigned char cc = (unsigned char)p[i];
        if ((cc & 0xC0) != 0x80) SCHEMAC__FAIL(p, SCHEMAC_ERR_UTF8);
        cp = (cp << 6) | (cc & 0x3Fu);
    }
    if ((extra == 2 && cp < 0x800) || (extra == 3 && cp < 0x10000) ||
        (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF)
        SCHEMAC__FAIL(p, SCHEMAC_ERR_UTF8);
    return p + extra + 1;
#else
    (void)end;
    return p + 1;
#endif
}

// Scan a string without writing. Validate escapes and UTF-8 when enabled.
static char *schemac__str_end(char *p, char *end) {
    if (p >= end || *p != '"') SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
    p++;
    while ((p = schemac__run_end(p, end)) < end) {
        unsigned char c = (unsigned char)*p;
        if (c == '"') return p + 1;
        p = c == '\\' ? schemac__esc_end(p + 1, end)
                      : schemac__utf8_end(p, end);
    }
    SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
}

// Validate JSON number syntax and return its end.
static char *schemac__num_end(char *p, char *end) {
    if (p < end && *p == '-') p++;
#if SCHEMAC_VALIDATE
    if (p >= end) SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
    if (*p == '0') {
        p++;
    } else {
        if (*p < '1' || *p > '9') SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
        while (p < end && *p >= '0' && *p <= '9') p++;
    }
    if (p < end && *p == '.') {
        p++;
        if (p >= end || *p < '0' || *p > '9')
            SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
        while (p < end && *p >= '0' && *p <= '9') p++;
    }
    if (p < end && (*p == 'e' || *p == 'E')) {
        p++;
        if (p < end && (*p == '+' || *p == '-')) p++;
        if (p >= end || *p < '0' || *p > '9')
            SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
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

static char *schemac__lit_end(char *p, char *end, const char *lit, size_t n) {
#if SCHEMAC_VALIDATE
    if ((size_t)(end - p) < n || memcmp(p, lit, n) != 0)
        SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
#else
    (void)lit;
    (void)end;
#endif
    return p + n;
}

// Double a full scanner table in scratch. A table is normally the newest thing
// in the arena, so doubling takes the bytes that follow it and the entries stay
// put; otherwise the table moves and all reads use the current pointers in d.
static void *schemac__grow_table(
    struct SchemacArena *a, void *old, uint32_t *cap, size_t size, size_t align
) {
    uint32_t n    = *cap ? *cap * 2 : 16;
    size_t   have = (size_t)*cap * size;

    // sizeof is a multiple of alignof, so the second half needs no padding.
    if (have && (char *)old + have == a->beg
        && have <= (size_t)(a->end - a->beg)) {
        a->beg += have;
        *cap = n;
        return old;
    }

    void *p = schemac__alloc(a, size, align, n);
    if (have) memcpy(p, old, have);
    *cap = n;
    return p;
}

// Explicit cast for generated C++ headers.
#define SCHEMAC__GROW_TABLE(d, T, v, cap) \
    ((T *)schemac__grow_table((d)->scratch, (v), &(cap), sizeof(T), alignof(T)))

// Scan the value at the cursor without moving it, recording the extent and
// member count of every container in it.
static void schemac__scan(struct Schemac__Dec *d) {
    char *p = d->p, *end = d->end;
    int   depth = 0;
    do {
        p = schemac__ws_end(p, end);
        if (depth > 0) {
            struct Schemac__Open *top = &d->open[depth - 1];
            if (p < end && *p == (top->obj ? '}' : ']')) {
                p++;
                d->counts[top->slot].end = (uint32_t)(p - d->base);
                d->counts[top->slot].n   = top->len;
                depth--;
                continue;
            }
            if (top->len > 0) {
                if (p >= end || *p != ',') SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
                p = schemac__ws_end(p + 1, end);
            }
            if (top->obj) {
                p = schemac__ws_end(schemac__str_end(p, end), end);
                if (p >= end || *p != ':') SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
                p = schemac__ws_end(p + 1, end);
            }
            top->len++;
        }
        if (p >= end) SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);

        switch (*p) {
        case '{':
        case '[': {
            if (depth >= SCHEMAC_MAX_DEPTH) SCHEMAC__FAIL(p, SCHEMAC_ERR_DEPTH);
            if (d->count_n == d->count_cap)
                d->counts = SCHEMAC__GROW_TABLE(
                    d, struct Schemac__Count, d->counts, d->count_cap);
            if ((uint32_t)depth == d->open_cap)
                d->open = SCHEMAC__GROW_TABLE(
                    d, struct Schemac__Open, d->open, d->open_cap);
            d->counts[d->count_n].at = (uint32_t)(p - d->base);
            d->open[depth++] = (struct Schemac__Open){
                .slot = d->count_n++, .obj = *p == '{'};
            p++;
            break;
        }
        case '"': p = schemac__str_end(p, end);             break;
        case 't': p = schemac__lit_end(p, end, "true", 4);  break;
        case 'f': p = schemac__lit_end(p, end, "false", 5); break;
        case 'n': p = schemac__lit_end(p, end, "null", 4);  break;
        default:  p = schemac__num_end(p, end);             break;
        }
    } while (depth);
}

SCHEMAC__API void schemac__dec_init(struct Schemac__Dec *d,
                                    char *buf,
                                    size_t n,
                                    struct SchemacArena *perm,
                                    struct SchemacArena *scratch) {
    *d = (struct Schemac__Dec){
        .p = buf, .end = buf + n, .base = buf, .perm = perm, .scratch = scratch,
    };
}

// Return the current container's count and extent, scanning if needed.
static struct Schemac__Count *schemac__container(struct Schemac__Dec *d) {
    uint32_t want = (uint32_t)(d->p - d->base);

    // Skip entries preceding the parse cursor.
    while (d->count_at < d->count_n && d->counts[d->count_at].at < want)
        d->count_at++;
    if (d->count_at < d->count_n && d->counts[d->count_at].at == want)
        return &d->counts[d->count_at];

    uint32_t slot = d->count_n;
    schemac__scan(d);
    if (slot == d->count_n) SCHEMAC__FAIL(d->p, SCHEMAC_ERR_SYNTAX); // a scalar
    d->count_at = slot;
    return &d->counts[slot];
}

//#opt schemac__count
SCHEMAC__API uint32_t schemac__count(struct Schemac__Dec *d) {
    schemac__ws(d);
    return schemac__container(d)->n;
}
//#end

// Parsing and scanning validated the value; check for trailing data.
SCHEMAC__API void schemac__dec_finish(struct Schemac__Dec *d) {
#if SCHEMAC_VALIDATE
    schemac__ws(d);
    if (d->p != d->end) SCHEMAC__FAIL(d->p, SCHEMAC_ERR_SYNTAX);
#else
    (void)d;
#endif
}

// --- strings -----------------------------------------------------------------

static char *schemac__utf8_put(char *w, uint32_t cp) {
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

//#opt schemac__keep
// Copy a preserved string to perm, then unescape it with the shared decoder.
static struct SchemacStr schemac__str_kept(struct Schemac__Dec *d) {
    char *start = d->p;
    d->p = schemac__str_end(start, d->end);
    uint32_t n = (uint32_t)(d->p - start); // both quotes included

    char *copy = SCHEMAC__NEW(d->perm, char, n);
    memcpy(copy, start, n);

    struct Schemac__Dec tmp = *d;
    tmp.p          = copy;
    tmp.end        = copy + n;
    tmp.keep_depth = 0;
    return schemac__str(&tmp);
}
//#end

SCHEMAC__API struct SchemacStr schemac__str(struct Schemac__Dec *d) {
    schemac__ws(d);
//#opt schemac__keep
    if (d->keep_depth) return schemac__str_kept(d);
//#end
    schemac__byte(d, '"');

    char *end = d->end; // nothing below moves it, and the scan reads it often
    char *start = d->p, *w = d->p, *r = d->p;
    while (1) {
        // Copy unescaped runs in bulk.
        char *run = r;
        while ((r = schemac__run_end(r, end)) < end) {
            unsigned char c = (unsigned char)*r;
            if (c == '"' || c == '\\') break;
            r = schemac__utf8_end(r, end); // a control byte, or multi-byte
        }
        if (r > run) {
            if (w != run) memmove(w, run, (size_t)(r - run));
            w += r - run;
        }
        if (r >= end) SCHEMAC__FAIL(r, SCHEMAC_ERR_SYNTAX);
        if (*r == '"') break;

        r++; // past the backslash
        if (r >= end) SCHEMAC__FAIL(r, SCHEMAC_ERR_SYNTAX);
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
            if (r + 4 > end) SCHEMAC__FAIL(r, SCHEMAC_ERR_SYNTAX);
            uint32_t cp = schemac__hex4(r);
            r += 4;
            // Preserve \u0000 as six bytes so C strings round-trip without truncation.
            if (cp == 0) {
                memcpy(w, r - 6, 6); // w is at or before the backslash
                w += 6;
                break;
            }
            if (cp >= 0xD800 && cp <= 0xDBFF) {
                if (r + 6 > end || r[0] != '\\' || r[1] != 'u')
                    SCHEMAC__FAIL(r, SCHEMAC_ERR_UTF8);
                uint32_t lo = schemac__hex4(r + 2);
                if (lo < 0xDC00 || lo > 0xDFFF)
                    SCHEMAC__FAIL(r, SCHEMAC_ERR_UTF8);
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                r += 6;
            } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                SCHEMAC__FAIL(r, SCHEMAC_ERR_UTF8);
            }
            w = schemac__utf8_put(w, cp);
            break;
        }
        default:
            SCHEMAC__FAIL(r - 1, SCHEMAC_ERR_SYNTAX);
        }
    }

    d->p = r + 1; // past the closing quote
    *w   = '\0'; // fits: w is at or before that quote
    return (struct SchemacStr){start, (uint32_t)(w - start)};
}

// --- scalars -----------------------------------------------------------------

//#opt schemac__number_head
// Reject a missing first digit or a leading zero before scalar conversion.
static inline void schemac__number_head(struct Schemac__Dec *d) {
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
//#end

//#opt schemac__digits
// Read a decimal magnitude, saturating at UINT64_MAX; validation rejects that.
static uint64_t schemac__digits(struct Schemac__Dec *d) {
    schemac__number_head(d);
    uint64_t u    = 0;
    bool     over = false;
    while (d->p < d->end && *d->p >= '0' && *d->p <= '9') {
        uint64_t digit = (uint64_t)(*d->p++ - '0');
        over |= u > (UINT64_MAX - digit) / 10;
        u     = over ? UINT64_MAX : u * 10 + digit;
    }
#if SCHEMAC_VALIDATE
    if (over) SCHEMAC__FAIL(d->p, SCHEMAC_ERR_RANGE);
#endif
    return u;
}
//#end

//#opt schemac__i64
SCHEMAC__API int64_t schemac__i64(struct Schemac__Dec *d) {
    schemac__ws(d);
    bool neg = d->p < d->end && *d->p == '-';
    d->p += neg;
    uint64_t u = schemac__digits(d);

    // Check the magnitude as unsigned: INT64_MIN has no signed positive value.
    uint64_t limit = (uint64_t)INT64_MAX + neg;
#if SCHEMAC_VALIDATE
    if (u > limit) SCHEMAC__FAIL(d->p, SCHEMAC_ERR_RANGE);
#else
    if (u > limit) u = limit;
#endif
    return neg ? (int64_t)(~u + 1) : (int64_t)u;
}
//#end

//#opt schemac__u64
SCHEMAC__API uint64_t schemac__u64(struct Schemac__Dec *d) {
    schemac__ws(d);
    return schemac__digits(d);
}
//#end

//#opt schemac__f64
// Exact powers of ten for single-rounding conversion.
static const double schemac__pow10_exact[] = {
    1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8,  1e9,  1e10, 1e11,
    1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22,
};

SCHEMAC__API double schemac__f64(struct Schemac__Dec *d) {
    enum { SCHEMAC__POW10_EXACT_MAX = 22, SCHEMAC__MANTISSA_EXACT_DIGITS = 19 };

    schemac__ws(d);
    const char *start = d->p;
    (void)start; // only the validating build reports on it

    bool neg = d->p < d->end && *d->p == '-';
    d->p += neg;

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
        if (d->p >= d->end || *d->p < '0' || *d->p > '9')
            SCHEMAC__FAIL(d->p, SCHEMAC_ERR_SYNTAX);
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
    if (digits == 0 && mant == 0 && d->p == start + neg)
        SCHEMAC__FAIL(start, SCHEMAC_ERR_TYPE);
#endif
    if (d->p < d->end && (*d->p == 'e' || *d->p == 'E')) {
        d->p++;
        int esign = 1;
        if (d->p < d->end && (*d->p == '+' || *d->p == '-'))
            esign = (*d->p++ == '-') ? -1 : 1;
#if SCHEMAC_VALIDATE
        if (d->p >= d->end || *d->p < '0' || *d->p > '9')
            SCHEMAC__FAIL(d->p, SCHEMAC_ERR_SYNTAX);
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
SCHEMAC__API int schemac__bool(struct Schemac__Dec *d) {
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
SCHEMAC__API void schemac__null(struct Schemac__Dec *d) {
    schemac__ws(d);
#if SCHEMAC_VALIDATE
    if (d->end - d->p < 4 || memcmp(d->p, "null", 4) != 0)
        SCHEMAC__FAIL(d->p, SCHEMAC_ERR_TYPE);
#endif
    d->p += 4;
}
//#end

// --- spans -------------------------------------------------------------------

// Walks one value without writing anything, keeping the count cursor in step.
SCHEMAC__API void schemac__skip(struct Schemac__Dec *d) {
    schemac__ws(d);
    if (d->p >= d->end) SCHEMAC__FAIL(d->p, SCHEMAC_ERR_SYNTAX);

    switch (*d->p) {
    case '{':
    case '[': d->p = d->base + schemac__container(d)->end; return;
    case '"': d->p = schemac__str_end(d->p, d->end);             return;
    case 't': d->p = schemac__lit_end(d->p, d->end, "true", 4);  return;
    case 'f': d->p = schemac__lit_end(d->p, d->end, "false", 5); return;
    case 'n': d->p = schemac__lit_end(d->p, d->end, "null", 4);  return;
    default:  d->p = schemac__num_end(d->p, d->end);             return;
    }
}

SCHEMAC__API struct SchemacStr schemac__key(struct Schemac__Dec *d) {
    schemac__ws(d);
    char *start = d->p;
    d->p = schemac__str_end(start, d->end);
    uint32_t n = (uint32_t)(d->p - start); // both quotes included
    if (!memchr(start, '\\', n)) return (struct SchemacStr){start + 1, n - 2};

    // Unescape in scratch to preserve the input.
    char *copy = SCHEMAC__NEW(d->scratch, char, n);
    memcpy(copy, start, n);
    struct Schemac__Dec tmp = *d;
    tmp.p   = copy;
    tmp.end = copy + n;
    return schemac__str(&tmp);
}

//#opt schemac__peek_tag
SCHEMAC__API struct SchemacStr schemac__peek_tag(
    struct Schemac__Dec *d, const char *key, uint32_t key_n
) {
    struct SchemacStr found = {};
    schemac__ws(d);
    if (d->p >= d->end || *d->p != '{') return found;

    struct Schemac__Mark m = schemac__mark(d);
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
            char *e = schemac__str_end(d->p, d->end);
            found = (struct SchemacStr){d->p + 1, (uint32_t)(e - d->p - 2)};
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
                                         const uint32_t *lens,
                                         uint32_t n_keys) {
    schemac__ws(d);
    if (d->p >= d->end || *d->p != '{') return 0;

    // Once every key is found, the remaining members cannot change the result.
    uint64_t all  = n_keys == 64 ? ~UINT64_C(0) : (UINT64_C(1) << n_keys) - 1;
    uint64_t seen = 0;

    struct Schemac__Mark m = schemac__mark(d);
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
        if (seen == all) break;
        if (i + 1 < n) schemac__byte(d, ',');
    }
    schemac__release(d, m);
    return seen;
}
//#end

//#opt schemac__extent
SCHEMAC__API struct SchemacRaw schemac__extent(struct Schemac__Dec *d)
{
    schemac__ws(d);
    struct Schemac__Count *c = schemac__container(d);
    return (struct SchemacRaw){d->base + c->at, c->end - c->at};
}
//#end

//#opt schemac_member
// Step over one value using no table: a chooser's lookup must not touch the
// scanner that the decode it interrupted is still reading.
static const char *schemac__span_value(const char *p, const char *end)
{
    p = schemac__ws_end((char *)p, (char *)end);
    if (p >= end) return p;

    if (*p == '{' || *p == '[') {
        int32_t depth = 0;
        while (p < end) {
            if (*p == '"') {
                p = schemac__str_end((char *)p, (char *)end);
                continue;
            }
            if (*p == '{' || *p == '[') depth++;
            if (*p == '}' || *p == ']') {
                if (--depth == 0) return p + 1;
            }
            p++;
        }
        return p;
    }

    switch (*p) {
    case '"': return schemac__str_end((char *)p, (char *)end);
    case 't': return schemac__lit_end((char *)p, (char *)end, "true", 4);
    case 'f': return schemac__lit_end((char *)p, (char *)end, "false", 5);
    case 'n': return schemac__lit_end((char *)p, (char *)end, "null", 4);
    default:  return schemac__num_end((char *)p, (char *)end);
    }
}

SCHEMAC__API struct SchemacRaw schemac_member(struct Schemac__Dec *d,
                                             const char *key, uint32_t key_n)
{
    struct SchemacRaw found = {};
    if (!d->obj.n) return found;

    const char *p = d->obj.p, *end = d->obj.p + d->obj.n;
    p = schemac__ws_end((char *)p, (char *)end);
    if (p >= end || *p != '{') return found;
    p++;

    while (p < end) {
        p = schemac__ws_end((char *)p, (char *)end);
        if (p >= end || *p != '"') break;

        const char *k = p + 1;
        p = schemac__str_end((char *)p, (char *)end);
        uint32_t kn = (uint32_t)(p - k - 1); // the closing quote is not the key

        p = schemac__ws_end((char *)p, (char *)end);
        if (p < end && *p == ':') p++;
        const char *v = schemac__ws_end((char *)p, (char *)end);
        p = schemac__span_value(v, end);

        if (kn == key_n && memcmp(k, key, key_n) == 0)
            return (struct SchemacRaw){v, (uint32_t)(p - v)};

        p = schemac__ws_end((char *)p, (char *)end);
        if (p < end && *p == ',') p++;
    }
    return found;
}
//#end

//#opt schemac__undecided
[[noreturn]] SCHEMAC__API void schemac__undecided(void)
{
#if defined(__GNUC__) || defined(__clang__)
    __builtin_trap();
#else
    *(volatile int *)0 = 0; // no builtin to hand: fault on purpose
#endif
}
//#end

//#opt schemac__bits
SCHEMAC__API uint32_t schemac__bits(uint64_t v)
{
    v -= (v >> 1) & UINT64_C(0x5555555555555555);
    v = (v & UINT64_C(0x3333333333333333)) +
        ((v >> 2) & UINT64_C(0x3333333333333333));
    v = (v + (v >> 4)) & UINT64_C(0x0f0f0f0f0f0f0f0f);
    return (uint32_t)((v * UINT64_C(0x0101010101010101)) >> 56);
}
//#end

//#opt schemac__enter
SCHEMAC__API bool schemac__enter(struct Schemac__Dec *d, const char *key,
                                uint32_t key_n)
{
    schemac__ws(d);
    if (d->p >= d->end || *d->p != '{') return false;

    uint32_t n = schemac__count(d);
    d->p++;
    for (uint32_t i = 0; i < n; i++) {
        schemac__ws(d);
        struct SchemacStr k = schemac__key(d);
        schemac__ws(d);
        schemac__byte(d, ':');
        schemac__ws(d);
        if (k.n == key_n && memcmp(k.p, key, key_n) == 0) return true;
        schemac__skip(d);
        schemac__ws(d);
        if (i + 1 < n) schemac__byte(d, ',');
    }
    return false;
}
//#end

//#opt schemac__raw
SCHEMAC__API struct SchemacRaw schemac__raw(struct Schemac__Dec *d) {
    schemac__ws(d);
    const char *start = d->p;
    schemac__skip(d);
    return (struct SchemacRaw){start, (uint32_t)(d->p - start)};
}
//#end

//#opt schemac__keep
SCHEMAC__API struct SchemacRaw schemac__keep(struct Schemac__Dec *d) {
    struct Schemac__Mark here = schemac__mark(d);
    struct SchemacRaw r = schemac__raw(d);
    schemac__release(d, here);
    d->keep_depth++;
    return r;
}
//#end

//#opt schemac__bytes
// --- base64 ------------------------------------------------------------------

// Decode the JSON string first, as text is, then shrink it in place.
SCHEMAC__API struct SchemacBytes schemac__bytes(struct Schemac__Dec *d) {
    struct SchemacStr s = schemac__str(d);
    unsigned char *start = (unsigned char *)s.p, *w = start;
    uint32_t       acc   = 0;
    int            bits  = 0;

    for (const char *r = s.p; r < s.p + s.n; r++) {
        char c = *r;
        int  v;
        if      (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '+') v = 62;
        else if (c == '/') v = 63;
        else {
#if SCHEMAC_VALIDATE
            if (c != '=') SCHEMAC__FAIL(r, SCHEMAC_ERR_TYPE);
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
    return (struct SchemacBytes){start, (uint32_t)(w - start)};
}
//#end

// --- encoding ----------------------------------------------------------------

#ifndef SCHEMAC_PRETTY

SCHEMAC__API void schemac__enc_open(struct Schemac__Enc *e, char open)   { schemac__putc(e, open); }
SCHEMAC__API void schemac__enc_close(struct Schemac__Enc *e, char close) { schemac__putc(e, close); }
SCHEMAC__API void schemac__enc_colon(struct Schemac__Enc *e)             { schemac__putc(e, ':'); }
SCHEMAC__API void schemac__enc_next(struct Schemac__Enc *e, int first)   { if (!first) schemac__putc(e, ','); }

#else

// Start a line at the column where container d opened.
static void schemac__newline(struct Schemac__Enc *e, int d) {
    size_t col = e->col[d < SCHEMAC__ENC_NEST ? d : SCHEMAC__ENC_NEST - 1];
    schemac__putc(e, '\n');
    e->line = e->len;
    for (size_t i = 0; i < col; i++) schemac__putc(e, ' ');
}

SCHEMAC__API void schemac__enc_open(struct Schemac__Enc *e, char open) {
    if (e->depth < SCHEMAC__ENC_NEST) e->col[e->depth] = e->len - e->line;
    e->depth++;
    schemac__putc(e, open);
    schemac__putc(e, ' ');
}

// Prefix each member after the first with a separator.
SCHEMAC__API void schemac__enc_next(struct Schemac__Enc *e, int first) {
    if (first) return;
    schemac__newline(e, e->depth - 1);
    schemac__put(e, ", ", 2);
}

SCHEMAC__API void schemac__enc_close(struct Schemac__Enc *e, char close) {
    schemac__newline(e, --e->depth);
    schemac__putc(e, close);
}

SCHEMAC__API void schemac__enc_colon(struct Schemac__Enc *e) {
    schemac__put(e, ": ", 2);
}

#endif

// Escape c: a quote, a backslash or a control character.
static void schemac__esc(struct Schemac__Enc *e, unsigned char c) {
    static const char from[] = "\"\\\b\f\n\r\t", to[] = "\"\\bfnrt";
    static const char hex[]  = "0123456789abcdef";
    const char *m = (const char *)memchr(from, c, sizeof from - 1);
    char u[6] = {'\\', m ? to[m - from] : 'u', '0', '0', hex[c >> 4],
                 hex[c & 15]};
    schemac__put(e, u, m ? 2 : 6);
}

SCHEMAC__API void schemac__enc_cstr(struct Schemac__Enc *e, const char *s) {
    schemac__putc(e, '"');
    for (const char *run = s;; s++) {
        unsigned char c = (unsigned char)*s;
        if (c >= 0x20 && c != '"' && c != '\\') continue;
        // Decoding keeps \u0000 escaped, so it passes through whole.
        if (c == '\\' && strncmp(s, "\\u0000", 6) == 0) {
            s += 5;
            continue;
        }
        schemac__put(e, run, (size_t)(s - run));
        if (!c) break;
        schemac__esc(e, c);
        run = s + 1;
    }
    schemac__putc(e, '"');
}

//#opt schemac__enc_u64
SCHEMAC__API void schemac__enc_u64(struct Schemac__Enc *e, uint64_t v) {
    char buf[20], *p = buf + sizeof buf;
    do *--p = (char)('0' + v % 10); while (v /= 10);
    schemac__put(e, p, (size_t)(buf + sizeof buf - p));
}
//#end

//#opt schemac__enc_i64
SCHEMAC__API void schemac__enc_i64(struct Schemac__Enc *e, int64_t v) {
    if (v < 0) schemac__putc(e, '-');
    schemac__enc_u64(e, v < 0 ? -(uint64_t)v : (uint64_t)v);
}
//#end

//#opt schemac__enc_f64
#include <stdio.h>
#include <stdlib.h>

// The shortest of 15, 16 or 17 significant digits that reads back exactly.
SCHEMAC__API void schemac__enc_f64(struct Schemac__Enc *e, double v) {
    if (!(v >= -DBL_MAX && v <= DBL_MAX))
        SCHEMAC__ENC_FAIL("an infinity or a NaN", SCHEMAC_ERR_RANGE);
    char buf[32];
    int  n = 0;
    for (int digits = 15; digits <= 17; digits++) {
        n = snprintf(buf, sizeof buf, "%.*g", digits, v);
        if (strtod(buf, NULL) == v) break;
    }
    // A locale may spell the decimal point as a comma; JSON may not.
    for (int i = 0; i < n; i++) if (buf[i] == ',') buf[i] = '.';
    schemac__put(e, buf, (size_t)n);
}
//#end

//#opt schemac__enc_bytes
SCHEMAC__API void schemac__enc_bytes(
    struct Schemac__Enc *e, struct SchemacBytes b
) {
    static const char b64[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    schemac__putc(e, '"');
    for (uint32_t i = 0; i < b.n; i += 3) {
        uint32_t rem = b.n - i;
        uint32_t v   = ((uint32_t)b.p[i] << 16) |
                       (rem > 1 ? (uint32_t)b.p[i + 1] << 8 : 0) |
                       (rem > 2 ? b.p[i + 2] : 0);
        char q[4] = {b64[v >> 18], b64[(v >> 12) & 63],
                     rem > 1 ? b64[(v >> 6) & 63] : '=',
                     rem > 2 ? b64[v & 63] : '='};
        schemac__put(e, q, 4);
    }
    schemac__putc(e, '"');
}
//#end

//#opt schemac__raw_copy
// Raw spans are scanned between p and end; none is NUL-terminated.
SCHEMAC__API const char *schemac__raw_ws(const char *p, const char *end) {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r'))
        p++;
    return p;
}

// Find the quote that closes the string opening at p, or end.
static const char *schemac__raw_quote(const char *p, const char *end) {
    for (p++; p < end && *p != '"'; p++)
        if (*p == '\\' && p + 1 < end) p++;
    return p;
}

#if SCHEMAC_VALIDATE
// Check brackets, separators and strings, though not how scalars are spelled.
static bool schemac__raw_ok(const char *p, const char *end) {
    char close[SCHEMAC_MAX_DEPTH]; // the bracket each open container awaits
    int  depth = 0;
    for (;;) {
        p = schemac__raw_ws(p, end);
        if (depth && close[depth - 1] == '}') {
            if (p == end || *p != '"') return false;
            p = schemac__raw_quote(p, end);
            if (p == end) return false;
            p = schemac__raw_ws(p + 1, end);
            if (p == end || *p != ':') return false;
            p = schemac__raw_ws(p + 1, end);
        }
        if (p == end) return false;
        if (*p == '"') {
            p = schemac__raw_quote(p, end);
            if (p == end) return false;
            p++;
        } else if (*p == '{' || *p == '[') {
            if (depth == SCHEMAC_MAX_DEPTH) return false;
            close[depth++] = *p == '{' ? '}' : ']';
            p = schemac__raw_ws(p + 1, end);
            if (p == end || *p != close[depth - 1]) continue;
            p++;
            depth--;
        } else {
            const char *was = p;
            while (p < end && !strchr(" \t\n\r,:]}", *p)) p++;
            if (p == was) return false;
        }
        // Close finished containers, then expect the next member.
        for (;;) {
            p = schemac__raw_ws(p, end);
            if (!depth) return p == end;
            if (p == end) return false;
            if (*p != close[depth - 1]) break;
            p++;
            depth--;
        }
        if (*p != ',') return false;
        p++;
    }
}
#endif

static void schemac__raw_check(struct SchemacRaw r) {
#if SCHEMAC_VALIDATE
    if (!r.n || !schemac__raw_ok(r.p, r.p + r.n))
        SCHEMAC__ENC_FAIL("a raw span", SCHEMAC_ERR_SYNTAX);
#else
    (void)r;
#endif
}

// Copy one value, dropping whitespace outside strings so raw spans cannot
// break line-delimited output. Return where the value ends.
static const char *schemac__raw_copy(
    struct Schemac__Enc *e, const char *p, const char *end
) {
    for (int depth = 0; p < end; p++) {
        char c = *p;
        if (c == '"') {
            const char *q = schemac__raw_quote(p, end);
            q += q < end;
            schemac__put(e, p, (size_t)(q - p));
            p = q - 1;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') continue;
        if (!depth && (c == ',' || c == '}' || c == ']')) break;
        depth += (c == '{' || c == '[') - (c == '}' || c == ']');
        schemac__putc(e, c);
    }
    return p;
}
//#end

//#opt schemac__enc_raw
SCHEMAC__API void schemac__enc_raw(
    struct Schemac__Enc *e, struct SchemacRaw r
) {
    schemac__raw_check(r);
    schemac__raw_copy(e, r.p, r.p + r.n);
}
//#end

//#opt schemac__enc_raw_except
SCHEMAC__API void schemac__enc_raw_except(struct Schemac__Enc *e,
                                          struct SchemacRaw r,
                                          const char *const *skip,
                                          const uint32_t *lens,
                                          uint32_t n_skip,
                                          int *first) {
    if (!r.n) return; // nothing was kept
    schemac__raw_check(r);
    const char *end = r.p + r.n, *p = schemac__raw_ws(r.p, end);
    if (p == end || *p != '{') return; // only an object has members to merge

    struct Schemac__Enc sink = {}; // swallows declared members' values
    for (p = schemac__raw_ws(p + 1, end); p < end && *p == '"';) {
        const char *key = p;
        p = schemac__raw_quote(p, end);
        p += p < end;
        uint32_t key_n = (uint32_t)(p - key); // with its quotes

        bool declared = false;
        for (uint32_t i = 0; i < n_skip && !declared; i++)
            declared = key_n == lens[i] + 2 &&
                       memcmp(key + 1, skip[i], lens[i]) == 0;
        if (!declared) {
            schemac__enc_next(e, *first);
            *first = 0;
            schemac__put(e, key, key_n);
            schemac__enc_colon(e);
        }
        p = schemac__raw_ws(p, end);
        p = schemac__raw_ws(p + (p < end), end); // past the colon
        p = schemac__raw_copy(declared ? &sink : e, p, end);
        p = schemac__raw_ws(p, end);
        if (p == end || *p != ',') return;
        p = schemac__raw_ws(p + 1, end);
    }
}
//#end
