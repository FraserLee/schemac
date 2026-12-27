#include "schemac.h"
#include "shared.c"

#include <stdio.h>
//#opt DBL_MAX
#include <float.h>
//#end

// Caller guarantees four bytes.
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

// p follows the backslash. Consume both halves of a surrogate pair.
static char *schemac__esc_end(char *p, char *end) {
    if (p >= end) SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
    if (!SCHEMAC_VALIDATE) return p + (*p == 'u' ? 5 : 1);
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
}

static char *schemac__utf8_end(char *p, char *end) {
    if (!SCHEMAC_VALIDATE) return p + 1;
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
}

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

// Step past a run of digits, which must have at least one.
static char *schemac__digits_end(char *p, char *end) {
    if (p >= end || *p < '0' || *p > '9') SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
    while (p < end && *p >= '0' && *p <= '9') p++;
    return p;
}

static char *schemac__num_end(char *p, char *end) {
    if (p < end && *p == '-') p++;
    if (!SCHEMAC_VALIDATE) {
        for (; p < end; p++)
            if ((*p < '0' || *p > '9') && *p != '.' && *p != 'e' && *p != 'E' &&
                *p != '+' && *p != '-') break;
        return p;
    }
    p = p < end && *p == '0' ? p + 1 : schemac__digits_end(p, end);
    if (p < end && *p == '.') p = schemac__digits_end(p + 1, end);
    if (p < end && (*p == 'e' || *p == 'E')) {
        p++;
        if (p < end && (*p == '+' || *p == '-')) p++;
        p = schemac__digits_end(p, end);
    }
    return p;
}

static char *schemac__lit_end(char *p, char *end, const char *lit, size_t n) {
    if (SCHEMAC_VALIDATE && ((size_t)(end - p) < n || memcmp(p, lit, n) != 0))
        SCHEMAC__FAIL(p, SCHEMAC_ERR_SYNTAX);
    return p + n;
}

// Only the last allocation can grow in place. Reload table pointers
// from d after growth.
static void *schemac__grow_table(
    struct Arena *a, void *old, uint32_t *cap, size_t size, size_t align
) {
    uint32_t n    = *cap ? *cap * 2 : 16;
    size_t   have = (size_t)*cap * size;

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

#define SCHEMAC__GROW_TABLE(d, T, v, cap) \
    ((T *)schemac__grow_table((d)->scratch, (v), &(cap), sizeof(T), alignof(T)))

// Record bounds and counts for all nested containers without moving the cursor.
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
            struct Schemac__Open open = {};
            open.slot = d->count_n++;
            open.obj  = *p == '{';
            d->open[depth++] = open;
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

static struct Schemac__Count *schemac__container(struct Schemac__Dec *d) {
    uint32_t want = (uint32_t)(d->p - d->base);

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

// Reject trailing data when validation is enabled.
SCHEMAC__API void schemac__dec_finish(struct Schemac__Dec *d) {
    schemac__ws(d);
    if (SCHEMAC_VALIDATE && d->p != d->end) SCHEMAC__FAIL(d->p, SCHEMAC_ERR_SYNTAX);
}

// In-place unescaping never overtakes the reader.
SCHEMAC__API struct Str schemac__str(struct Schemac__Dec *d) {
    schemac__ws(d);
//#opt schemac__keep
    if (d->keep_depth) { // unescape a copy in perm, and leave the input be
        char *start = d->p;
        d->p = schemac__str_end(start, d->end);
        uint32_t n = (uint32_t)(d->p - start); // both quotes included

        struct Schemac__Dec tmp = *d;
        tmp.p = (char *)memcpy(SCHEMAC__NEW(d->perm, char, n), start, n);
        tmp.end        = tmp.p + n;
        tmp.keep_depth = 0;
        return schemac__str(&tmp);
    }
//#end
    schemac__byte(d, '"');

    char *end = d->end;
    char *start = d->p, *w = d->p, *r = d->p;
    while (1) {
        char *run = r;
        while ((r = schemac__run_end(r, end)) < end) {
            unsigned char c = (unsigned char)*r;
            if (c == '"' || c == '\\') break;
            r = schemac__utf8_end(r, end);
        }
        if (r > run) {
            if (w != run) memmove(w, run, (size_t)(r - run));
            w += r - run;
        }
        if (r >= end) SCHEMAC__FAIL(r, SCHEMAC_ERR_SYNTAX);
        if (*r == '"') break;

        r++;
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
            // Keep \u0000 escaped to avoid embedding NUL in a C string.
            if (cp == 0) {
                memmove(w, r - 6, 6);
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

    d->p = r + 1;
    *w   = '\0';
    struct Str s = {start, (uint32_t)(w - start)};
    return s;
}

//#opt schemac__span
// Find the next \u0000 escape in a string's text, or null.
static char *schemac__nul_escape(char *p, char *end) {
    while ((p = (char *)memchr(p, '\\', (size_t)(end - p)))) {
        if (strncmp(p + 1, "u0000", 5) == 0) return p;
        p += 2; // past an escaped backslash too
    }
    return NULL;
}

// Decode a string whose length is kept, so that \u0000 can become a NUL.
// Decode the text between NULs as strings of their own, writing the quotes that
// delimit them over the escapes, and join the results.
SCHEMAC__API struct Str schemac__span(struct Schemac__Dec *d) {
    schemac__ws(d);
    char *open = d->p, *end = schemac__str_end(open, d->end);
    char *nul  = schemac__nul_escape(open + 1, end);
    if (!nul) return schemac__str(d);

    struct Schemac__Dec tmp = *d;
    d->p = end;
    if (d->keep_depth) {
        size_t n    = (size_t)(end - open);
        char  *copy = SCHEMAC__NEW(d->perm, char, n);
        memcpy(copy, open, n);
        nul  = copy + (nul - open);
        open = copy;
        end  = copy + n;
        tmp.end        = end;
        tmp.keep_depth = 0;
    }

    char *start = open + 1, *w = start;
    for (;;) {
        if (nul) *nul = '"';
        tmp.p = open;
        struct Str s = schemac__str(&tmp);
        memmove(w, s.p, s.n);
        w   += s.n;
        *w   = '\0'; // the NUL escaped here, or the terminator
        if (!nul) break;
        w++;
        open  = nul + 5;
        *open = '"';
        nul   = schemac__nul_escape(open + 1, end);
    }
    struct Str joined = {start, (uint32_t)(w - start)};
    return joined;
}
//#end

//#opt schemac__str_into
// Copy a decoded string into out, which holds size bytes with the NUL. One too
// long fails even in trusted input: it would be written past the end.
SCHEMAC__API void schemac__str_into(struct Str s, char *out, size_t size) {
    if (s.n >= size) SCHEMAC__FAIL(s.p, SCHEMAC_ERR_RANGE);
    memcpy(out, s.p, s.n + 1);
}
//#end

//#opt schemac__number_head
static inline void schemac__number_head(struct Schemac__Dec *d) {
    if (!SCHEMAC_VALIDATE) return;
    if (d->p >= d->end || d->p[0] < '0' || d->p[0] > '9')
        SCHEMAC__FAIL(d->p, SCHEMAC_ERR_TYPE);
    if (d->p[0] == '0' && d->end - d->p >= 2 && d->p[1] >= '0' && d->p[1] <= '9')
        SCHEMAC__FAIL(d->p, SCHEMAC_ERR_SYNTAX);
}
//#end

//#opt schemac__digits
// Overflow saturates at UINT64_MAX unless validation rejects it.
static uint64_t schemac__digits(struct Schemac__Dec *d) {
    schemac__number_head(d);
    uint64_t u    = 0;
    bool     over = false;
    while (d->p < d->end && *d->p >= '0' && *d->p <= '9') {
        uint64_t digit = (uint64_t)(*d->p++ - '0');
        over |= u > (UINT64_MAX - digit) / 10;
        u     = over ? UINT64_MAX : u * 10 + digit;
    }
    if (SCHEMAC_VALIDATE && over) SCHEMAC__FAIL(d->p, SCHEMAC_ERR_RANGE);
    return u;
}
//#end

//#opt schemac__i64
SCHEMAC__API int64_t schemac__i64(struct Schemac__Dec *d) {
    schemac__ws(d);
    bool neg = d->p < d->end && *d->p == '-';
    d->p += neg;
    uint64_t u = schemac__digits(d);

    // The magnitude of INT64_MIN only fits in an unsigned 64-bit integer.
    uint64_t limit = (uint64_t)INT64_MAX + neg;
    if (SCHEMAC_VALIDATE && u > limit) SCHEMAC__FAIL(d->p, SCHEMAC_ERR_RANGE);
    if (u > limit) u = limit;
    return neg ? (int64_t)(~u + 1) : (int64_t)u;
}
//#end

//#opt schemac__u64
SCHEMAC__API uint64_t schemac__u64(struct Schemac__Dec *d) {
    schemac__ws(d);
    return schemac__digits(d);
}
//#end

//#opt schemac__i32
SCHEMAC__API int32_t schemac__i32(struct Schemac__Dec *d) {
    int64_t v = schemac__i64(d);
    if (SCHEMAC_VALIDATE && (v < INT32_MIN || v > INT32_MAX))
        SCHEMAC__FAIL(d->p, SCHEMAC_ERR_RANGE);
    return (int32_t)v;
}
//#end

//#opt schemac__u32
SCHEMAC__API uint32_t schemac__u32(struct Schemac__Dec *d) {
    uint64_t v = schemac__u64(d);
    if (SCHEMAC_VALIDATE && v > UINT32_MAX) SCHEMAC__FAIL(d->p, SCHEMAC_ERR_RANGE);
    return (uint32_t)v;
}
//#end

//#opt schemac__f64
// Exact powers of ten for single-rounding conversion.
static const double schemac__pow10_exact[] = {
    1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8,  1e9,  1e10, 1e11,
    1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22,
};

// Correctly rounded for mantissas up to 2^53 and exponents within +/-22.
// Other values may differ by a few ulp due to repeated rounding.
SCHEMAC__API double schemac__f64(struct Schemac__Dec *d) {
    enum { SCHEMAC__POW10_EXACT_MAX = 22, SCHEMAC__MANTISSA_EXACT_DIGITS = 19 };

    schemac__ws(d);
    bool neg = d->p < d->end && *d->p == '-';
    d->p += neg;

    // Excess mantissa digits shift the exponent.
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
        if (SCHEMAC_VALIDATE && (d->p >= d->end || *d->p < '0' || *d->p > '9'))
            SCHEMAC__FAIL(d->p, SCHEMAC_ERR_SYNTAX);
        while (d->p < d->end && *d->p >= '0' && *d->p <= '9') {
            if (digits < SCHEMAC__MANTISSA_EXACT_DIGITS) {
                mant = mant * 10 + (uint64_t)(*d->p - '0');
                if (mant || *d->p != '0') digits++;
                exp--;
            }
            d->p++;
        }
    }
    if (d->p < d->end && (*d->p == 'e' || *d->p == 'E')) {
        d->p++;
        int esign = 1;
        if (d->p < d->end && (*d->p == '+' || *d->p == '-'))
            esign = (*d->p++ == '-') ? -1 : 1;
        if (SCHEMAC_VALIDATE && (d->p >= d->end || *d->p < '0' || *d->p > '9'))
            SCHEMAC__FAIL(d->p, SCHEMAC_ERR_SYNTAX);
        int e = 0;
        while (d->p < d->end && *d->p >= '0' && *d->p <= '9') {
            if (e < 100000) e = e * 10 + (*d->p - '0');
            d->p++;
        }
        exp += esign * e;
    }

    // Scale in exact-power steps to limit rounding error, stopping at 0 or infinity.
    double v = (double)mant;
    while (exp && v > 0 && v <= DBL_MAX) {
        int step = exp > SCHEMAC__POW10_EXACT_MAX    ? SCHEMAC__POW10_EXACT_MAX
                   : exp < -SCHEMAC__POW10_EXACT_MAX ? -SCHEMAC__POW10_EXACT_MAX
                                                     : exp;
        v = step > 0 ? v * schemac__pow10_exact[step] : v / schemac__pow10_exact[-step];
        exp -= step;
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
    if (SCHEMAC_VALIDATE && (d->end - d->p < 5 || memcmp(d->p, "false", 5) != 0))
        SCHEMAC__FAIL(d->p, SCHEMAC_ERR_TYPE);
    d->p += 5;
    return 0;
}
//#end

//#opt schemac__null
SCHEMAC__API void schemac__null(struct Schemac__Dec *d) {
    schemac__ws(d);
    if (SCHEMAC_VALIDATE && (d->end - d->p < 4 || memcmp(d->p, "null", 4) != 0))
        SCHEMAC__FAIL(d->p, SCHEMAC_ERR_TYPE);
    d->p += 4;
}
//#end

// Advance the count cursor along with the input.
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

//#opt schemac__const
// Read a string that can only be s, or skip it when validation is off.
SCHEMAC__API void schemac__const(struct Schemac__Dec *d, const char *s, uint32_t n) {
    if (!SCHEMAC_VALIDATE) {
        schemac__skip(d);
        return;
    }
    struct Str got = schemac__str(d);
    if (got.n != n || memcmp(got.p, s, n) != 0) SCHEMAC__FAIL(got.p, SCHEMAC_ERR_ENUM);
}
//#end

// Read a key and its colon. Keys may lack a NUL terminator. Escaped keys use
// scratch.
SCHEMAC__API struct Str schemac__key(struct Schemac__Dec *d) {
    schemac__ws(d);
    char *start = d->p;
    d->p = schemac__str_end(start, d->end);
    uint32_t n = (uint32_t)(d->p - start); // both quotes included
    schemac__ws(d);
    schemac__byte(d, ':');
    if (!memchr(start, '\\', n)) {
        struct Str s = {start + 1, n - 2};
        return s;
    }

    // Unescape in scratch to preserve the input.
    char *copy = SCHEMAC__NEW(d->scratch, char, n);
    memcpy(copy, start, n);
    struct Schemac__Dec tmp = *d;
    tmp.p   = copy;
    tmp.end = copy + n;
    return schemac__str(&tmp);
}

//#opt schemac__first_key
// Walk an object by its keys, each leaving the cursor at the member's value.
// Past the last member, step over the brace and return a null key.
SCHEMAC__API struct Str schemac__first_key(struct Schemac__Dec *d) {
    schemac__ws(d);
    schemac__byte(d, '{');
    schemac__ws(d);
    if (d->p >= d->end || *d->p != '}') return schemac__key(d);
    d->p++;
    struct Str none = {};
    return none;
}

SCHEMAC__API struct Str schemac__next_key(struct Schemac__Dec *d) {
    schemac__ws(d);
    if (d->p < d->end && *d->p == ',') {
        d->p++;
        return schemac__key(d);
    }
    schemac__byte(d, '}');
    struct Str none = {};
    return none;
}
//#end

//#opt schemac__peek_tag
// Read an object's string tag without modifying input or advancing the cursor.
SCHEMAC__API struct Str schemac__peek_tag(
    struct Schemac__Dec *d, const char *key, uint32_t key_n
) {
    struct Str found = {};
    schemac__ws(d);
    if (d->p >= d->end || *d->p != '{') return found;

    struct Schemac__Mark m = schemac__mark(d);
    schemac__count(d); // so that skipping scans nothing again
    for (struct Str k = schemac__first_key(d); k.p; k = schemac__next_key(d)) {
        schemac__ws(d);
        if (k.n == key_n && memcmp(k.p, key, key_n) == 0 &&
            d->p < d->end && *d->p == '"') {
            char *e = schemac__str_end(d->p, d->end);
            found.p = d->p + 1;
            found.n = (uint32_t)(e - d->p - 2);
            break;
        }
        schemac__skip(d);
    }
    schemac__release(d, m);
    return found;
}
//#end

//#opt schemac__peek_keys
// Return a bit per matching key without advancing the cursor.
SCHEMAC__API uint64_t schemac__peek_keys(struct Schemac__Dec *d,
                                         const char *const *keys,
                                         const uint32_t *lens,
                                         uint32_t n_keys) {
    schemac__ws(d);
    if (d->p >= d->end || *d->p != '{') return 0;

    uint64_t all  = n_keys == 64 ? ~UINT64_C(0) : (UINT64_C(1) << n_keys) - 1;
    uint64_t seen = 0;

    struct Schemac__Mark m = schemac__mark(d);
    schemac__count(d); // so that skipping scans nothing again
    for (struct Str k = schemac__first_key(d); k.p; k = schemac__next_key(d)) {
        for (uint32_t j = 0; j < n_keys; j++)
            if (k.n == lens[j] && memcmp(k.p, keys[j], k.n) == 0)
                seen |= UINT64_C(1) << j;
        if (seen == all) break;
        schemac__skip(d);
    }
    schemac__release(d, m);
    return seen;
}
//#end

//#opt schemac__extent
// Include both brackets and leave the cursor in place.
SCHEMAC__API struct Raw schemac__extent(struct Schemac__Dec *d)
{
    schemac__ws(d);
    struct Schemac__Count *c = schemac__container(d);
    struct Raw r = {d->base + c->at, c->end - c->at};
    return r;
}
//#end

//#opt schemac_member
// Chooser lookups must leave the active decoder's scan tables untouched.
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

// Look up a sibling in the chooser's object. Return its raw value or an
// empty span if absent. Keys must match byte for byte, including escapes.
SCHEMAC__API struct Raw schemac_member(struct Schemac__Dec *d,
                                       const char *key, uint32_t key_n)
{
    struct Raw found = {};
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
        uint32_t kn = (uint32_t)(p - k - 1);

        p = schemac__ws_end((char *)p, (char *)end);
        if (p < end && *p == ':') p++;
        const char *v = schemac__ws_end((char *)p, (char *)end);
        p = schemac__span_value(v, end);

        if (kn == key_n && memcmp(k, key, key_n) == 0) {
            struct Raw r = {v, (uint32_t)(p - v)};
            return r;
        }

        p = schemac__ws_end((char *)p, (char *)end);
        if (p < end && *p == ',') p++;
    }
    return found;
}
//#end

//#opt schemac__undecided
// A missing CHOOSE macro is a programming error. Trap even if the
// caller handles decode errors.
[[noreturn]] SCHEMAC__API void schemac__undecided(void)
{
#if defined(__GNUC__) || defined(__clang__)
    __builtin_trap();
#else
    *(volatile int *)0 = 0; // fallback trap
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

//#opt schemac__cp_count
// Count up to cap code points, which JSON Schema measures length in.
SCHEMAC__API uint32_t schemac__cp_count(const char *p, uint32_t n, uint32_t cap)
{
    uint32_t k = 0;
    for (uint32_t i = 0; i < n && k < cap; i++)
        k += ((unsigned char)p[i] & 0xc0) != 0x80;
    return k;
}
//#end

//#opt schemac__multiple_of
// Above 2^53 every finite double is integral.
SCHEMAC__API bool schemac__multiple_of(double v, double m)
{
    double q = v / m;
    if (!(q >= -1.0e308 && q <= 1.0e308)) return false;
    if (q >= -9007199254740992.0 && q <= 9007199254740992.0)
        return (double)(int64_t)q == q;
    return true;
}
//#end

//#opt schemac__json_eq
// uniqueItems runs before decoding, so comparisons must preserve the input.

static bool schemac__eq(const char *a, const char *ae,
                        const char *b, const char *be);

static bool schemac__space(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

// Compare decimal digits directly to avoid rounding distinct values to
// the same double. Strip leading and trailing zeros and adjust exp.
struct Schemac__Num {
    const char *p, *end; // digits may span the decimal point
    int64_t     exp;
    bool        neg;
};

static struct Schemac__Num schemac__num_split(const char *p, const char *end)
{
    bool neg = p < end && *p == '-';
    p += neg;

    const char *first = p, *dot = NULL;
    for (; p < end && ((*p >= '0' && *p <= '9') || *p == '.'); p++)
        if (*p == '.') dot = p;
    const char *last = p;

    int64_t exp = 0;
    if (p < end && (*p == 'e' || *p == 'E')) {
        p++;
        int64_t sign = 1;
        if (p < end && (*p == '+' || *p == '-')) sign = *p++ == '-' ? -1 : 1;
        // Saturation can flag distinct values as duplicates if both
        // exponents overflow in the same direction.
        for (; p < end && *p >= '0' && *p <= '9'; p++)
            if (exp < INT64_C(1) << 40) exp = exp * 10 + (*p - '0');
        exp *= sign;
    }
    if (dot) exp -= last - dot - 1;

    while (first < last && (*first == '0' || *first == '.')) first++;
    while (last > first && (last[-1] == '0' || last[-1] == '.')) {
        exp += last[-1] == '0';
        last--;
    }
    struct Schemac__Num num = {first, last, exp, neg};
    return num;
}

static bool schemac__digits_eq(struct Schemac__Num x, struct Schemac__Num y)
{
    const char *a = x.p, *b = y.p;
    for (;;) {
        while (a < x.end && *a == '.') a++;
        while (b < y.end && *b == '.') b++;
        if (a == x.end || b == y.end) return a == x.end && b == y.end;
        if (*a++ != *b++) return false;
    }
}

static bool schemac__num_eq(const char *a, const char *ae,
                            const char *b, const char *be)
{
    struct Schemac__Num x = schemac__num_split(a, ae);
    struct Schemac__Num y = schemac__num_split(b, be);
    // Normalize -0 to 0.
    if (x.p == x.end || y.p == y.end) return x.p == x.end && y.p == y.end;
    return x.neg == y.neg && x.exp == y.exp && schemac__digits_eq(x, y);
}

// Return one unescaped byte or -1 at the end.
struct Schemac__StrIt {
    const char *p, *end;
    char        buf[4];
    uint8_t     n, i;
};

static int schemac__str_next(struct Schemac__StrIt *it)
{
    if (it->i < it->n) return (unsigned char)it->buf[it->i++];
    if (it->p >= it->end) return -1;
    if (*it->p != '\\') return (unsigned char)*it->p++;

    char c = it->p[1];
    it->p += 2;
    switch (c) {
    case 'b': return '\b';
    case 'f': return '\f';
    case 'n': return '\n';
    case 'r': return '\r';
    case 't': return '\t';
    case 'u': break;
    default:  return (unsigned char)c;
    }

    uint32_t cp = schemac__hex4(it->p);
    it->p += 4;
    if (cp >= 0xD800 && cp <= 0xDBFF) {
        cp = 0x10000 + ((cp - 0xD800) << 10) + (schemac__hex4(it->p + 2) - 0xDC00);
        it->p += 6;
    }
    it->n = (uint8_t)(schemac__utf8_put(it->buf, cp) - it->buf);
    it->i = 1;
    return (unsigned char)it->buf[0];
}

// Valid UTF-8 has a unique byte sequence for each code point.
static bool schemac__str_eq(const char *a, const char *ae,
                            const char *b, const char *be)
{
    const char *ap = a + 1, *bp = b + 1;
    ae--, be--;
    size_t an = (size_t)(ae - ap), bn = (size_t)(be - bp);
    if (!memchr(ap, '\\', an) && !memchr(bp, '\\', bn))
        return an == bn && memcmp(ap, bp, an) == 0;

    struct Schemac__StrIt x = {}, y = {};
    x.p = ap, x.end = ae;
    y.p = bp, y.end = be;
    for (;;) {
        int cx = schemac__str_next(&x), cy = schemac__str_next(&y);
        if (cx != cy) return false;
        if (cx < 0) return true;
    }
}

static const char *schemac__value_end(const char *p, const char *end)
{
    p = schemac__ws_end((char *)p, (char *)end);
    if (p >= end) return p;

    switch (*p) {
    case '"': return schemac__str_end((char *)p, (char *)end);
    case 't': return schemac__lit_end((char *)p, (char *)end, "true", 4);
    case 'f': return schemac__lit_end((char *)p, (char *)end, "false", 5);
    case 'n': return schemac__lit_end((char *)p, (char *)end, "null", 4);
    case '{': case '[': break;
    default:  return schemac__num_end((char *)p, (char *)end);
    }

    for (int32_t depth = 0; p < end; ) {
        if (*p == '"') {
            p = schemac__str_end((char *)p, (char *)end);
            continue;
        }
        depth += (*p == '{') + (*p == '[') - (*p == '}') - (*p == ']');
        p++;
        if (!depth) return p;
    }
    return p;
}

struct Schemac__Member { const char *k, *ke, *v, *ve; };

static bool schemac__member_at(const char **p, const char *end,
                               struct Schemac__Member *m)
{
    const char *q = schemac__ws_end((char *)*p, (char *)end);
    if (q >= end || *q != '"') return false;

    m->k  = q;
    m->ke = schemac__str_end((char *)q, (char *)end);
    q     = schemac__ws_end((char *)m->ke, (char *)end);
    m->v  = schemac__ws_end((char *)q + 1, (char *)end);
    m->ve = schemac__value_end(m->v, end);

    q  = schemac__ws_end((char *)m->ve, (char *)end);
    *p = q + (q < end && *q == ',');
    return true;
}

// Unordered comparison scans b once per key in a.
static bool schemac__obj_eq(const char *a, const char *ae,
                            const char *b, const char *be)
{
    struct Schemac__Member ma, mb;
    uint32_t na = 0, nb = 0;

    for (const char *q = b + 1; schemac__member_at(&q, be, &mb); ) nb++;

    for (const char *p = a + 1; schemac__member_at(&p, ae, &ma); na++) {
        bool found = false;
        for (const char *q = b + 1; !found && schemac__member_at(&q, be, &mb); )
            found = schemac__str_eq(ma.k, ma.ke, mb.k, mb.ke) &&
                    schemac__eq(ma.v, ma.ve, mb.v, mb.ve);
        if (!found) return false;
    }
    return na == nb;
}

static bool schemac__arr_eq(const char *a, const char *ae,
                            const char *b, const char *be)
{
    const char *p = a + 1, *q = b + 1;
    for (;;) {
        p = schemac__ws_end((char *)p, (char *)ae);
        q = schemac__ws_end((char *)q, (char *)be);
        bool pdone = p >= ae || *p == ']', qdone = q >= be || *q == ']';
        if (pdone || qdone) return pdone && qdone;

        const char *pe = schemac__value_end(p, ae);
        const char *qe = schemac__value_end(q, be);
        if (!schemac__eq(p, pe, q, qe)) return false;

        p = schemac__ws_end((char *)pe, (char *)ae);
        q = schemac__ws_end((char *)qe, (char *)be);
        p += p < ae && *p == ',';
        q += q < be && *q == ',';
    }
}

static char schemac__eq_shape(char c)
{
    return c == '-' || (c >= '0' && c <= '9') ? '0' : c;
}

static bool schemac__eq(const char *a, const char *ae,
                        const char *b, const char *be)
{
    a = schemac__ws_end((char *)a, (char *)ae);
    b = schemac__ws_end((char *)b, (char *)be);
    while (ae > a && schemac__space(ae[-1])) ae--;
    while (be > b && schemac__space(be[-1])) be--;
    if (a >= ae || b >= be) return a >= ae && b >= be;

    char shape = schemac__eq_shape(*a);
    if (shape != schemac__eq_shape(*b)) return false;

    switch (shape) {
    case '{': return schemac__obj_eq(a, ae, b, be);
    case '[': return schemac__arr_eq(a, ae, b, be);
    case '"': return schemac__str_eq(a, ae, b, be);
    case '0': return schemac__num_eq(a, ae, b, be);
    default:  return true; // shape distinguishes true, false and null
    }
}

// Compare JSON values without modifying either span. Ignore object key
// order, number formatting, escape spelling and whitespace between tokens.
SCHEMAC__API bool schemac__json_eq(const char *a, uint32_t an,
                                   const char *b, uint32_t bn)
{
    return schemac__eq(a, a + an, b, b + bn);
}
//#end

//#opt schemac__unique_items
// Check uniqueItems without advancing the cursor.
SCHEMAC__API bool schemac__unique_items(struct Schemac__Dec *d)
{
    schemac__ws(d);
    uint32_t n = schemac__count(d);
    if (n < 2) return true;

    // Restore both cursors before each pairwise scan of the remaining elements.
    struct Schemac__Mark whole = schemac__mark(d);
    bool uniq = true;
    d->p++;

    for (uint32_t i = 0; uniq && i + 1 < n; i++) {
        schemac__ws(d);
        const char *a = d->p;
        schemac__skip(d);
        uint32_t an = (uint32_t)(d->p - a);

        struct Schemac__Mark tail = schemac__mark(d);
        for (uint32_t j = i + 1; uniq && j < n; j++) {
            schemac__ws(d);
            schemac__byte(d, ',');
            schemac__ws(d);
            const char *b = d->p;
            schemac__skip(d);
            uniq = !schemac__json_eq(a, an, b, (uint32_t)(d->p - b));
        }
        schemac__release(d, tail);
        schemac__ws(d);
        schemac__byte(d, ',');
    }
    schemac__release(d, whole);
    return uniq;
}
//#end

//#opt schemac__enter
// Move to the member value. On failure the cursor is unspecified.
// Save and restore the cursor around lookups.
SCHEMAC__API bool schemac__enter(struct Schemac__Dec *d, const char *key,
                                uint32_t key_n)
{
    schemac__ws(d);
    if (d->p >= d->end || *d->p != '{') return false;

    schemac__count(d); // so that skipping scans nothing again
    for (struct Str k = schemac__first_key(d); k.p; k = schemac__next_key(d)) {
        if (k.n == key_n && memcmp(k.p, key, key_n) == 0) return true;
        schemac__skip(d);
    }
    return false;
}
//#end

//#opt schemac__raw
SCHEMAC__API struct Raw schemac__raw(struct Schemac__Dec *d) {
    schemac__ws(d);
    const char *start = d->p;
    schemac__skip(d);
    struct Raw r = {start, (uint32_t)(d->p - start)};
    return r;
}
//#end

//#opt schemac__keep
// Preserve the raw object for re-encoding. Until schemac__keep_end,
// decode strings and bytes into perm and skip unknown members.
SCHEMAC__API struct Raw schemac__keep(struct Schemac__Dec *d) {
    struct Schemac__Mark here = schemac__mark(d);
    struct Raw r = schemac__raw(d);
    schemac__release(d, here);
    d->keep_depth++;
    return r;
}
//#end

//#opt schemac__b64

// Decode base64 in place after unescaping.
SCHEMAC__API struct Bytes schemac__b64(struct Str s) {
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
            if (SCHEMAC_VALIDATE && c != '=') SCHEMAC__FAIL(r, SCHEMAC_ERR_TYPE);
            continue;
        }
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            *w++ = (unsigned char)(acc >> bits);
        }
    }
    struct Bytes b = {start, (uint32_t)(w - start)};
    return b;
}
//#end

//#opt schemac__bytes_into
// Decode base64 into out, which holds size bytes, and return how many came. Too
// many fail even in trusted input.
SCHEMAC__API uint32_t schemac__bytes_into(
    struct Str s, unsigned char *out, size_t size
) {
    struct Bytes b = schemac__b64(s);
    if (b.n > size) SCHEMAC__FAIL((const char *)b.p, SCHEMAC_ERR_RANGE);
    memcpy(out, b.p, b.n);
    return b.n;
}
//#end

//#opt schemac__enc_span
// Write s.n bytes of text, NULs among them.
SCHEMAC__API void schemac__enc_span(struct Schemac__Enc *e, struct Str s) {
    schemac__putc(e, '"');
    const char *run = s.p, *end = s.p + s.n;
    for (const char *p = run; p < end; p++) {
        unsigned char c = (unsigned char)*p;
        if (c >= 0x20 && c != '"' && c != '\\') continue;
        schemac__put(e, run, (size_t)(p - run));
        schemac__esc(e, c);
        run = p + 1;
    }
    schemac__put(e, run, (size_t)(end - run));
    schemac__putc(e, '"');
}
//#end

//#opt schemac__enc_inline
// Write the string in s, an array of size bytes that must hold its NUL.
SCHEMAC__API void schemac__enc_inline(
    struct Schemac__Enc *e, const char *s, size_t size
) {
    if (!memchr(s, 0, size))
        SCHEMAC__ENC_FAIL("an inline string with no NUL", SCHEMAC_ERR_RANGE);
    schemac__enc_cstr(e, s);
}
//#end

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
    // JSON requires a decimal point even in locales that use a comma.
    for (int i = 0; i < n; i++) if (buf[i] == ',') buf[i] = '.';
    schemac__put(e, buf, (size_t)n);
}
//#end

//#opt schemac__enc_bytes
SCHEMAC__API void schemac__enc_bytes(
    struct Schemac__Enc *e, struct Bytes b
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
// Raw spans have no NUL terminator.
SCHEMAC__API const char *schemac__raw_ws(const char *p, const char *end) {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r'))
        p++;
    return p;
}

static const char *schemac__raw_quote(const char *p, const char *end) {
    for (p++; p < end && *p != '"'; p++)
        if (*p == '\\' && p + 1 < end) p++;
    return p;
}

// Check structure and strings only. Assume valid scalar tokens.
static bool schemac__raw_ok(const char *p, const char *end) {
    char close[SCHEMAC_MAX_DEPTH];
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

static void schemac__raw_check(struct Raw r) {
    if (SCHEMAC_VALIDATE && (!r.n || !schemac__raw_ok(r.p, r.p + r.n)))
        SCHEMAC__ENC_FAIL("a raw span", SCHEMAC_ERR_SYNTAX);
}

// Strip whitespace outside strings to keep each value on one line.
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
// Strip insignificant whitespace. Validate the span if enabled.
SCHEMAC__API void schemac__enc_raw(
    struct Schemac__Enc *e, struct Raw r
) {
    schemac__raw_check(r);
    schemac__raw_copy(e, r.p, r.p + r.n);
}
//#end

//#opt schemac__enc_raw_except
SCHEMAC__API bool schemac__val_is(const char *p, const char *end,
                                  const char *lit, uint32_t n);

// Merge remaining members after encoding declared fields and bags.
// Exclude decoded keys in skip. If supplied, routed tests each quoted
// key as written. Update first for comma placement.
SCHEMAC__API void schemac__enc_raw_except(struct Schemac__Enc *e,
                                          struct Raw r,
                                          const char *const *skip,
                                          const uint32_t *lens,
                                          uint32_t n_skip,
                                          bool (*routed)(const void *,
                                                         const char *,
                                                         const char *),
                                          const void *self,
                                          int *first) {
    if (!r.n) return;
    schemac__raw_check(r);
    const char *end = r.p + r.n, *p = schemac__raw_ws(r.p, end);
    if (p == end || *p != '{') return;

    struct Schemac__Enc sink = {}; // discard members already encoded
    for (p = schemac__raw_ws(p + 1, end); p < end && *p == '"';) {
        const char *key = p;
        p = schemac__raw_quote(p, end);
        p += p < end;
        uint32_t key_n = (uint32_t)(p - key);

        // Compare decoded keys to catch escaped spellings.
        bool held = false, plain = !memchr(key + 1, '\\', key_n - 2);
        for (uint32_t i = 0; i < n_skip && !held; i++)
            held = plain ? key_n == lens[i] + 2 && memcmp(key + 1, skip[i], lens[i]) == 0
                         : schemac__val_is(key, p, skip[i], lens[i]);
        held = held || (routed && routed(self, key, p));
        if (!held) {
            schemac__enc_key(e, *first, key, key_n);
            *first = 0;
        }
        p = schemac__raw_ws(p, end);
        p = schemac__raw_ws(p + (p < end), end);
        p = schemac__raw_copy(held ? &sink : e, p, end);
        p = schemac__raw_ws(p, end);
        if (p == end || *p != ',') return;
        p = schemac__raw_ws(p + 1, end);
    }
}
//#end

//# Span validation

//#opt schemac__val_str_end
static int32_t schemac__val_hex4(const char *p, const char *end) {
    if (end - p < 4) return -1;
    int32_t v = 0;
    for (int i = 0; i < 4; i++) {
        char    c = p[i];
        int32_t x;
        if      (c >= '0' && c <= '9') x = c - '0';
        else if (c >= 'a' && c <= 'f') x = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') x = c - 'A' + 10;
        else return -1;
        v = (v << 4) | x;
    }
    return v;
}

// p follows the backslash.
static const char *schemac__val_esc(const char *p, const char *end) {
    if (p >= end) return NULL;
    switch (*p) {
    case '"': case '\\': case '/': case 'b':
    case 'f': case 'n': case 'r': case 't':
        return p + 1;
    case 'u': break;
    default:
        return NULL;
    }
    int32_t cp = schemac__val_hex4(p + 1, end);
    if (cp < 0) return NULL;
    if (cp >= 0xD800 && cp <= 0xDBFF) {
        if (end - p < 11 || p[5] != '\\' || p[6] != 'u') return NULL;
        int32_t lo = schemac__val_hex4(p + 7, end);
        return lo >= 0xDC00 && lo <= 0xDFFF ? p + 11 : NULL;
    }
    return cp >= 0xDC00 && cp <= 0xDFFF ? NULL : p + 5;
}

static const char *schemac__val_utf8(const char *p, const char *end) {
    unsigned char c = (unsigned char)*p;
    int           extra;
    uint32_t      cp;

    if      (c >= 0xC2 && c <= 0xDF) { extra = 1; cp = c & 0x1Fu; }
    else if (c >= 0xE0 && c <= 0xEF) { extra = 2; cp = c & 0x0Fu; }
    else if (c >= 0xF0 && c <= 0xF4) { extra = 3; cp = c & 0x07u; }
    else return NULL;
    if (p + extra >= end) return NULL;
    for (int i = 1; i <= extra; i++) {
        unsigned char cc = (unsigned char)p[i];
        if ((cc & 0xC0) != 0x80) return NULL;
        cp = (cp << 6) | (cc & 0x3Fu);
    }
    if ((extra == 2 && cp < 0x800) || (extra == 3 && cp < 0x10000) ||
        (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF)
        return NULL;
    return p + extra + 1;
}

// Return the byte after the string or null on invalid input.
SCHEMAC__API const char *schemac__val_str_end(const char *p, const char *end) {
    if (p >= end || *p != '"') return NULL;
    for (p++; p < end;) {
        unsigned char c = (unsigned char)*p;
        if (c == '"')  return p + 1;
        if (c == '\\') p = schemac__val_esc(p + 1, end);
        else if (c < 0x20) return NULL;
        else if (c < 0x80) p++;
        else p = schemac__val_utf8(p, end);
        if (!p) return NULL;
    }
    return NULL;
}
//#end

//#opt schemac__val_num_end
SCHEMAC__API const char *schemac__val_num_end(const char *p, const char *end) {
    if (p < end && *p == '-') p++;
    if (p >= end) return NULL;
    if (*p == '0') {
        p++;
    } else {
        if (*p < '1' || *p > '9') return NULL;
        while (p < end && *p >= '0' && *p <= '9') p++;
    }
    if (p < end && *p == '.') {
        p++;
        if (p >= end || *p < '0' || *p > '9') return NULL;
        while (p < end && *p >= '0' && *p <= '9') p++;
    }
    if (p < end && (*p == 'e' || *p == 'E')) {
        p++;
        if (p < end && (*p == '+' || *p == '-')) p++;
        if (p >= end || *p < '0' || *p > '9') return NULL;
        while (p < end && *p >= '0' && *p <= '9') p++;
    }
    return p;
}
//#end

//#opt schemac__val_int
// Reject fractions, exponents and magnitudes over 64 bits.
SCHEMAC__API const char *schemac__val_int(const char *p, const char *end,
                                          bool neg_ok, uint64_t *mag,
                                          bool *neg) {
    *neg = neg_ok && p < end && *p == '-';
    p += *neg;
    if (p >= end || *p < '0' || *p > '9') return NULL;
    if (*p == '0' && end - p >= 2 && p[1] >= '0' && p[1] <= '9') return NULL;

    uint64_t u = 0;
    for (; p < end && *p >= '0' && *p <= '9'; p++) {
        uint64_t digit = (uint64_t)(*p - '0');
        if (u > (UINT64_MAX - digit) / 10) return NULL;
        u = u * 10 + digit;
    }
    if (p < end && (*p == '.' || *p == 'e' || *p == 'E')) return NULL;
    *mag = u;
    return p;
}
//#end

//#opt schemac__val_f64
SCHEMAC__API double schemac__val_f64(const char *p, const char *end) {
    // The scanner already validated the token.
    struct Schemac__Dec d = {};
    d.p   = (char *)p;
    d.end = (char *)end;
    return schemac__f64(&d);
}
//#end

//#opt schemac__val_end
static const char *schemac__val_lit(const char *p, const char *end,
                                    const char *lit, size_t n) {
    return (size_t)(end - p) >= n && memcmp(p, lit, n) == 0 ? p + n : NULL;
}

// Return the byte after the value or null. depth counts open containers.
SCHEMAC__API const char *schemac__val_end(const char *p, const char *end,
                                          int depth) {
    char close[SCHEMAC_MAX_DEPTH];
    int  n = 0;
    for (;;) {
        p = schemac__val_ws(p, end);
        if (n && close[n - 1] == '}') {
            p = schemac__val_str_end(p, end);
            if (!p) return NULL;
            p = schemac__val_ws(p, end);
            if (p == end || *p != ':') return NULL;
            p = schemac__val_ws(p + 1, end);
        }
        if (p == end) return NULL;

        switch (*p) {
        case '{':
        case '[':
            if (depth + n >= SCHEMAC_MAX_DEPTH) return NULL;
            close[n++] = *p == '{' ? '}' : ']';
            p = schemac__val_ws(p + 1, end);
            if (p == end || *p != close[n - 1]) continue;
            p++;
            n--;
            break;
        case '"': p = schemac__val_str_end(p, end);             break;
        case 't': p = schemac__val_lit(p, end, "true", 4);      break;
        case 'f': p = schemac__val_lit(p, end, "false", 5);     break;
        case 'n': p = schemac__val_lit(p, end, "null", 4);      break;
        default:  p = schemac__val_num_end(p, end);             break;
        }
        if (!p) return NULL;

        for (;;) {
            if (!n) return p;
            p = schemac__val_ws(p, end);
            if (p == end) return NULL;
            if (*p != close[n - 1]) break;
            p++;
            n--;
        }
        if (*p != ',') return NULL;
        p++;
    }
}
//#end

//#opt schemac__val_next
// The next decoded byte, or -1 at the closing quote.
SCHEMAC__API int32_t schemac__val_next(struct Schemac__ValStr *s) {
    if (s->at < s->n) return s->buf[s->at++];
    s->at = s->n = 0;
    if (s->p >= s->end) return -1;

    unsigned char c = (unsigned char)*s->p;
    if (c == '"')  return -1;
    if (c != '\\') { s->p++; return (int32_t)c; }

    char e = s->p[1];
    s->p += 2;
    switch (e) {
    case 'b': return '\b';
    case 'f': return '\f';
    case 'n': return '\n';
    case 'r': return '\r';
    case 't': return '\t';
    case 'u': break;
    default:  return (int32_t)(unsigned char)e; // " \ /
    }

    uint32_t cp = schemac__hex4(s->p);
    // Match the decoder by preserving all six bytes of \u0000.
    if (cp == 0) {
        memcpy(s->buf, s->p - 2, 6);
        s->p += 4;
        s->n  = 6;
        s->at = 1;
        return s->buf[0];
    }
    s->p += 4;
    if (cp >= 0xD800 && cp <= 0xDBFF) {
        cp = 0x10000 + ((cp - 0xD800) << 10) +
             (schemac__hex4(s->p + 2) - 0xDC00);
        s->p += 6;
    }
    s->n  = (uint32_t)(schemac__utf8_put((char *)s->buf, cp) - (char *)s->buf);
    s->at = 1;
    return s->buf[0];
}
//#end

//#opt schemac__val_cps
// Count up to cap decoded code points.
SCHEMAC__API uint32_t schemac__val_cps(const char *p, const char *end,
                                       uint32_t cap) {
    struct Schemac__ValStr s = schemac__val_bytes(p, end);
    uint32_t k = 0;
    for (int32_t c; k < cap && (c = schemac__val_next(&s)) >= 0; )
        k += (c & 0xc0) != 0x80;
    return k;
}
//#end

//#opt schemac__val_is
SCHEMAC__API bool schemac__val_is(const char *p, const char *end,
                                  const char *lit, uint32_t n) {
    struct Schemac__ValStr s = schemac__val_bytes(p, end);
    for (uint32_t i = 0; i < n; i++)
        if (schemac__val_next(&s) != (int32_t)(unsigned char)lit[i])
            return false;
    return schemac__val_next(&s) < 0;
}
//#end

//#opt schemac__val_b64
SCHEMAC__API bool schemac__val_b64(const char *p, const char *end) {
    struct Schemac__ValStr s = schemac__val_bytes(p, end);
    for (int32_t c; (c = schemac__val_next(&s)) >= 0; ) {
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                  (c >= '0' && c <= '9') || c == '+' || c == '/' || c == '=';
        if (!ok) return false;
    }
    return true;
}
//#end

//#opt schemac__val_walk
// Return the member value and set *key to the quoted key.
// Null indicates end of object or malformed input.
static const char *schemac__val_walk(const char **at, const char *end,
                                     const char **key, const char **key_end) {
    const char *p = schemac__val_ws(*at, end);
    if (p == end || *p == '}') return NULL;

    const char *ke = schemac__val_str_end(p, end);
    if (!ke) return NULL;
    *key     = p;
    *key_end = ke;

    p = schemac__val_ws(ke, end);
    if (p == end || *p != ':') return NULL;

    const char *v  = schemac__val_ws(p + 1, end);
    const char *ve = schemac__val_end(v, end, 1);
    if (!ve) return NULL;

    p = schemac__val_ws(ve, end);
    *at = p + (p < end && *p == ',');
    return v;
}
//#end

//#opt schemac__val_names
// Apply name to each quoted key. Non-objects pass.
SCHEMAC__API bool schemac__val_names(
    const char *p, const char *end, int depth,
    const char *(*name)(const char *, const char *, int, struct Arena *),
    struct Arena *s) {
    p = schemac__val_ws(p, end);
    if (p == end || *p != '{') return true;
    p++;

    for (const char *k, *ke; schemac__val_walk(&p, end, &k, &ke); )
        if (name(k, ke, depth + 1, s) != ke) return false;
    return true;
}
//#end

//#opt schemac__val_tag
// Return the quoted string or null. Store its end in *te.
SCHEMAC__API const char *schemac__val_tag(const char *p, const char *end,
                                          const char *key, uint32_t key_n,
                                          const char **te) {
    p = schemac__val_ws(p, end);
    if (p == end || *p != '{') return NULL;
    p++;

    for (const char *k, *ke, *v; (v = schemac__val_walk(&p, end, &k, &ke)); ) {
        if (*v != '"' || !schemac__val_is(k, ke, key, key_n)) continue;
        *te = schemac__val_str_end(v, end);
        return v;
    }
    return NULL;
}
//#end

//#opt schemac__val_enter
// Return the member value start or end if absent.
SCHEMAC__API const char *schemac__val_enter(const char *p, const char *end,
                                            const char *key, uint32_t key_n) {
    p = schemac__val_ws(p, end);
    if (p == end || *p != '{') return end;
    p++;

    for (const char *k, *ke, *v; (v = schemac__val_walk(&p, end, &k, &ke)); )
        if (schemac__val_is(k, ke, key, key_n)) return v;
    return end;
}
//#end

//#opt schemac__val_match
// Match the decoded string. Only escaped strings need a contiguous
// copy in scratch. Release the copy unless scratch grew.
SCHEMAC__API bool schemac__val_match(const char *p, const char *end,
                                     bool (*re)(const char *, uint32_t),
                                     struct Arena *scratch) {
    uint32_t body = (uint32_t)(end - p - 2);
    if (!memchr(p + 1, '\\', body)) return re(p + 1, body);

    // Unescaping cannot increase the byte count.
    char                  *beg = scratch->beg, *lim = scratch->end;
    char                  *buf = SCHEMAC__NEW(scratch, char, body);
    struct Schemac__ValStr s   = schemac__val_bytes(p, end);
    uint32_t               n   = 0;
    for (int32_t c; (c = schemac__val_next(&s)) >= 0; ) buf[n++] = (char)c;
    bool hit = re(buf, n);
    if (scratch->end == lim) scratch->beg = beg;
    return hit;
}
//#end

//#opt schemac__val_count
// Count matching elements or return -1 on malformed input.
// p points to the opening bracket. depth is the element depth.
SCHEMAC__API int64_t schemac__val_count(
    const char *p, const char *end, int depth, struct Arena *s,
    const char *(*is)(const char *, const char *, int, struct Arena *)
) {
    int64_t n = 0;
    for (const char *a = schemac__val_ws(p + 1, end); a < end && *a != ']'; ) {
        const char *ae = schemac__val_end(a, end, depth);
        if (!ae) return -1;
        n += is(a, ae, depth, s) == ae;
        a = schemac__val_ws(ae, end);
        if (a == end || *a != ',') break;
        a = schemac__val_ws(a + 1, end);
    }
    return n;
}
//#end

//#opt schemac__val_unique
// Compare array elements pairwise using JSON equality.
SCHEMAC__API bool schemac__val_unique(const char *p, const char *end,
                                      int depth) {
    for (const char *a = schemac__val_ws(p + 1, end); a < end && *a != ']'; ) {
        // The caller checks syntax separately.
        const char *ae = schemac__val_end(a, end, depth);
        if (!ae) return true;

        for (const char *b = schemac__val_ws(ae, end); b < end && *b == ','; ) {
            b = schemac__val_ws(b + 1, end);
            const char *be = schemac__val_end(b, end, depth);
            if (!be) return true;
            if (schemac__json_eq(a, (uint32_t)(ae - a), b,
                                 (uint32_t)(be - b)))
                return false;
            b = schemac__val_ws(be, end);
        }

        a = schemac__val_ws(ae, end);
        if (a == end || *a != ',') break;
        a = schemac__val_ws(a + 1, end);
    }
    return true;
}
//#end
