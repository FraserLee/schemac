#include "runtime.h"

//#part includes ---------------------------------------------------------------
#include <stdio.h>
//#opt DBL_MAX
#include <float.h>
//#end

//#part shared -----------------------------------------------------------------
#ifndef SCHEMAC__SHARED_IMPL
#define SCHEMAC__SHARED_IMPL

#define SCHEMAC__ONES  UINT64_C(0x0101010101010101)
#define SCHEMAC__HIGHS UINT64_C(0x8080808080808080)

static inline uint64_t schemac__has_byte(uint64_t v, unsigned char c) {
    uint64_t x = v ^ (SCHEMAC__ONES * c);
    return (x - SCHEMAC__ONES) & ~x & SCHEMAC__HIGHS;
}

// Count the bytes before a quote, a backslash, or if asked, a control or non-ASCII
// byte.
static inline size_t schemac__run(const char *p, const char *end, bool ctl, bool high) {
    const char *q = p;
    for (uint64_t v; end - q >= 8; q += 8) {
        memcpy(&v, q, 8);
        uint64_t stop = schemac__has_byte(v, '"') | schemac__has_byte(v, '\\');
        if (ctl) stop |= (v - SCHEMAC__ONES * 0x20) & ~v & SCHEMAC__HIGHS;
        if (high) stop |= v & SCHEMAC__HIGHS;
        if (stop && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
            return (size_t)(q - p) + (size_t)(__builtin_ctzll(stop) >> 3);
        if (stop) break; // the loop below finds the byte
    }
    for (; q < end; q++) {
        unsigned char c = (unsigned char)*q;
        if (c == '"' || c == '\\' || (ctl && c < 0x20) || (high && c >= 0x80)) break;
    }
    return (size_t)(q - p);
}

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

#ifndef SCHEMAC_PRETTY

SCHEMAC__API void schemac__enc_open(struct Schemac__Enc *e, char open)   { schemac__putc(e, open); e->bare = true; }
SCHEMAC__API void schemac__enc_close(struct Schemac__Enc *e, char close) { schemac__putc(e, close); e->bare = false; }
SCHEMAC__API void schemac__enc_colon(struct Schemac__Enc *e)             { schemac__putc(e, ':'); }
SCHEMAC__API void schemac__enc_next(struct Schemac__Enc *e)              { if (!e->bare) schemac__putc(e, ','); e->bare = false; }

#else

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
    e->bare = true;
}

SCHEMAC__API void schemac__enc_next(struct Schemac__Enc *e) {
    if (!e->bare) {
        schemac__newline(e, e->depth - 1);
        schemac__put(e, ", ", 2);
    }
    e->bare = false;
}

SCHEMAC__API void schemac__enc_close(struct Schemac__Enc *e, char close) {
    e->depth--;
    if (!e->bare) schemac__newline(e, e->depth);
    schemac__putc(e, close);
    e->bare = false;
}

SCHEMAC__API void schemac__enc_colon(struct Schemac__Enc *e) {
    schemac__put(e, ": ", 2);
}

#endif

// Start a member. The key comes quoted and escaped.
SCHEMAC__API void schemac__enc_key(struct Schemac__Enc *e, const char *key, size_t n) {
    schemac__enc_next(e);
    schemac__put(e, key, n);
    schemac__enc_colon(e);
}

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
    for (const char *run = s, *end = s + strlen(s);; s++) {
        s += schemac__run(s, end, true, false);
        // Pass through the six bytes of \u0000 preserved by decoding.
        if (strncmp(s, "\\u0000", 6) == 0) {
            s += 5;
            continue;
        }
        schemac__put(e, run, (size_t)(s - run));
        if (s == end) break;
        schemac__esc(e, (unsigned char)*s);
        run = s + 1;
    }
    schemac__putc(e, '"');
}
#endif

//#part runtime ----------------------------------------------------------------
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
    while ((p += schemac__run(p, end, SCHEMAC_VALIDATE, SCHEMAC_VALIDATE)) < end) {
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

// Leave the length in d->len. In-place unescaping never overtakes the reader.
SCHEMAC__API char *schemac__str(struct Schemac__Dec *d) {
    schemac__ws(d);
//#opt schemac__keep
    if (d->keep_depth) { // unescape a copy in data, and leave the input be
        char *start = d->p;
        d->p = schemac__str_end(start, d->end);
        uint32_t n = (uint32_t)(d->p - start); // both quotes included

        struct Schemac__Dec tmp = *d;
        tmp.p = (char *)memcpy(SCHEMAC__NEW(d->data, char, n), start, n);
        tmp.end        = tmp.p + n;
        tmp.keep_depth = 0;
        char *s = schemac__str(&tmp);
        d->len  = tmp.len;
        d->nuls = tmp.nuls;
        return s;
    }
//#end
    schemac__byte(d, '"');

    char *end = d->end;
    char *start = d->p, *w = d->p, *r = d->p;
//#opt schemac__cp_count
    d->nuls = 0;
//#end
    while (1) {
        char *run = r;
        while ((r += schemac__run(r, end, SCHEMAC_VALIDATE, SCHEMAC_VALIDATE)) < end) {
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
//#opt schemac__cp_count
                d->nuls++;
//#end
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

    d->p   = r + 1;
    d->len = (uint32_t)(w - start);
    *w     = '\0';
    return start;
}

//#opt schemac__str_into
// Copy the string just read into out, which holds size bytes with the NUL. One
// too long fails even in trusted input: it would be written past the end.
SCHEMAC__API void schemac__str_into(
    struct Schemac__Dec *d, const char *s, char *out, size_t size
) {
    if (d->len >= size) SCHEMAC__FAIL(s, SCHEMAC_ERR_RANGE);
    memcpy(out, s, d->len + 1);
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

//#opt schemac__whole
// The magnitude of the integer that a number's text, times 10^shift, stands for, modulo
// mod unless 0. Returns an error code for a fraction, or past 64 bits, saturated.
static int schemac__whole(const char *p, const char *end, int shift, uint64_t mod,
                          uint64_t *mag) {
    const char *dot = p, *e;
    while (dot < end && *dot >= '0' && *dot <= '9') dot++;
    for (e = dot; e < end && *e != 'e' && *e != 'E';) e++;
    int64_t exp = 0;
    for (const char *q = e; q < end; q++)
        if (*q >= '0' && *q <= '9' && exp < INT64_C(1) << 40) exp = exp * 10 + (*q - '0');
    int64_t places = dot - p + shift + (end - e > 1 && e[1] == '-' ? -exp : exp);
    bool    over   = false;
    *mag = 0;
    for (int zeros = 64; p < e || (places > 0 && zeros--); places--) {
        p += p == dot && p < e;
        uint64_t digit = p < e ? (uint64_t)(*p++ - '0') : 0;
        if (places <= 0 && digit) return SCHEMAC_ERR_TYPE;
        if (places <= 0) continue;
        over |= *mag > (UINT64_MAX - digit) / 10;
        *mag  = over ? UINT64_MAX : *mag * 10 + digit;
        if (mod) *mag %= mod;
    }
    return over ? SCHEMAC_ERR_RANGE : 0;
}
//#end

//#opt schemac__integer
// Read an integer from -below to above. Others saturate unless validation rejects them.
static uint64_t schemac__integer(struct Schemac__Dec *d, uint64_t below, uint64_t above) {
    schemac__ws(d);
    bool neg = d->p < d->end && *d->p == '-';
    d->p += neg;
    schemac__number_head(d);
    char    *p   = d->p;
    uint64_t u   = 0;
    int      err = 0;
    for (; p < d->end && *p >= '0' && *p <= '9'; p++) u = u * 10 + (uint64_t)(*p - '0');
    if (p - d->p > 19 || (p < d->end && (*p == '.' || *p == 'e' || *p == 'E'))) {
        p   = schemac__num_end(d->p, d->end);
        err = schemac__whole(d->p, p, 0, 0, &u);
    }
    uint64_t limit = neg ? below : above;
    if (u > limit && err != SCHEMAC_ERR_TYPE) err = SCHEMAC_ERR_RANGE, u = limit;
    if (SCHEMAC_VALIDATE && err) SCHEMAC__FAIL(d->p, (enum SchemacErr)err);
    d->p = p;
    return neg ? ~u + 1 : u;
}
//#end

//#opt schemac__i64
SCHEMAC__API int64_t schemac__i64(struct Schemac__Dec *d) {
    return (int64_t)schemac__integer(d, (uint64_t)INT64_MAX + 1, INT64_MAX);
}
//#end

//#opt schemac__u64
SCHEMAC__API uint64_t schemac__u64(struct Schemac__Dec *d) {
    return schemac__integer(d, 0, UINT64_MAX);
}
//#end

//#opt schemac__i8
SCHEMAC__API int8_t schemac__i8(struct Schemac__Dec *d) {
    return (int8_t)schemac__integer(d, (uint64_t)INT8_MAX + 1, INT8_MAX);
}
//#end

//#opt schemac__i16
SCHEMAC__API int16_t schemac__i16(struct Schemac__Dec *d) {
    return (int16_t)schemac__integer(d, (uint64_t)INT16_MAX + 1, INT16_MAX);
}
//#end

//#opt schemac__i32
SCHEMAC__API int32_t schemac__i32(struct Schemac__Dec *d) {
    return (int32_t)schemac__integer(d, (uint64_t)INT32_MAX + 1, INT32_MAX);
}
//#end

//#opt schemac__u8
SCHEMAC__API uint8_t schemac__u8(struct Schemac__Dec *d) {
    return (uint8_t)schemac__integer(d, 0, UINT8_MAX);
}
//#end

//#opt schemac__u16
SCHEMAC__API uint16_t schemac__u16(struct Schemac__Dec *d) {
    return (uint16_t)schemac__integer(d, 0, UINT16_MAX);
}
//#end

//#opt schemac__u32
SCHEMAC__API uint32_t schemac__u32(struct Schemac__Dec *d) {
    return (uint32_t)schemac__integer(d, 0, UINT32_MAX);
}
//#end

//#opt schemac__real
// Exact powers of ten for single-rounding conversion.
static const double schemac__pow10_exact[] = {
    1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8,  1e9,  1e10, 1e11,
    1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22,
};

// Correctly rounded for mantissas up to 2^53 and exponents within +/-22.
// Other values may differ by a few ulp due to repeated rounding. A number must fit
// a double, or a float for 32 bits, but is not rounded to one. 0 admits infinities.
SCHEMAC__API double schemac__real(struct Schemac__Dec *d, int bits) {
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
    double max = bits == 32 ? 0x1.fffffefffffffp127 : DBL_MAX; // rounds to FLT_MAX
    if (SCHEMAC_VALIDATE && bits && v > max) SCHEMAC__FAIL(d->p, SCHEMAC_ERR_RANGE);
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
    const char *got = schemac__str(d);
    if (d->len != n || memcmp(got, s, n) != 0) SCHEMAC__FAIL(got, SCHEMAC_ERR_ENUM);
}
//#end

// Decode a string, quotes included, but leave the input be. It may lack a NUL
// terminator, and has its length in d->len.
static inline char *schemac__text(struct Schemac__Dec *d, char *p, const char *end) {
    uint32_t n = (uint32_t)(end - p);
    d->len = n - 2;
    if (!memchr(p, '\\', n)) return p + 1;

    struct Schemac__Dec tmp = *d;
    tmp.p   = (char *)memcpy(SCHEMAC__NEW(d->scratch, char, n), p, n);
    tmp.end = tmp.p + n;
    p       = schemac__str(&tmp);
    d->len  = tmp.len;
    return p;
}

// Read a key and its colon.
SCHEMAC__API char *schemac__key(struct Schemac__Dec *d) {
    schemac__ws(d);
    char *start = d->p, *end = schemac__str_end(start, d->end);
    d->p = end;
    schemac__ws(d);
    schemac__byte(d, ':');
    return schemac__text(d, start, end);
}

//#opt schemac__first_key
// Walk an object by its keys, each leaving the cursor at the member's value.
// Past the last member, step over the brace and return a null key.
SCHEMAC__API char *schemac__first_key(struct Schemac__Dec *d) {
    schemac__ws(d);
    schemac__byte(d, '{');
    schemac__ws(d);
    if (d->p >= d->end || *d->p != '}') return schemac__key(d);
    d->p++;
    return NULL;
}

SCHEMAC__API char *schemac__next_key(struct Schemac__Dec *d) {
    schemac__ws(d);
    if (d->p < d->end && *d->p == ',') {
        d->p++;
        return schemac__key(d);
    }
    schemac__byte(d, '}');
    return NULL;
}
//#end

//#opt schemac__peek_tag
// Read an object's string tag without modifying input or advancing the cursor.
// Return null, and a length of 0, if there is none.
SCHEMAC__API const char *schemac__peek_tag(
    struct Schemac__Dec *d, const char *key, uint32_t key_n
) {
    const char *tag = NULL;
    d->len = 0;
    schemac__ws(d);
    if (d->p >= d->end || *d->p != '{') return tag;

    struct Schemac__Mark m = schemac__mark(d);
    schemac__count(d); // so that skipping scans nothing again
    for (const char *k = schemac__first_key(d); k; k = schemac__next_key(d)) {
        schemac__ws(d);
        if (d->len == key_n && memcmp(k, key, key_n) == 0 &&
            d->p < d->end && *d->p == '"') {
            tag = schemac__text(d, d->p, schemac__str_end(d->p, d->end));
            break;
        }
        schemac__skip(d);
    }
    if (!tag) d->len = 0;
    schemac__release(d, m);
    return tag;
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
    for (const char *k = schemac__first_key(d); k; k = schemac__next_key(d)) {
        for (uint32_t j = 0; j < n_keys; j++)
            if (d->len == lens[j] && memcmp(k, keys[j], lens[j]) == 0)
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
SCHEMAC__API uint32_t schemac__cp_count(const struct Schemac__Dec *d, const char *s,
                                        uint32_t cap)
{
    uint32_t k = 0, extra = 5 * d->nuls; // one code point kept as six
    for (uint32_t i = 0; i < d->len && k < cap + extra; i++)
        k += ((unsigned char)s[i] & 0xc0) != 0x80;
    return k - extra;
}
//#end

//#opt schemac__multiple_of
// Whether the number [p, end) is a multiple of m * 10^exp, for m up to UINT64_MAX / 10.
SCHEMAC__API bool schemac__multiple_of(const char *p, const char *end, uint64_t m, int exp)
{
    uint64_t rest;
    return !schemac__whole(p + (*p == '-'), end, -exp, m, &rest) && !rest;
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

//#opt schemac__unique
struct Schemac__Slice {
    const char *p;
    size_t      n;
};

// Equal values get equal bytes, and no value is a prefix of another.
struct Schemac__Canon {
    const char            *p, *end;
    char                  *w, *tmp;
    struct Schemac__Slice *top; // top-level elements, then open objects' members
};

static void schemac__canon_push(struct Schemac__Canon *c, const char *from)
{
    c->top->p   = from;
    c->top++->n = (size_t)(c->w - from);
}

static bool schemac__slice_less(struct Schemac__Slice a, struct Schemac__Slice b)
{
    return memcmp(a.p, b.p, a.n < b.n ? a.n : b.n) < 0;
}

// Heapsort: no recursion, no extra memory and no quadratic case.
static void schemac__sort(struct Schemac__Slice *v, size_t n)
{
    for (size_t i = n / 2; n > 1; ) {
        struct Schemac__Slice x;
        if (i) {
            x = v[--i];
        } else {
            x    = v[--n];
            v[n] = v[0];
        }
        size_t at = i;
        for (size_t k; (k = 2 * at + 1) < n; at = k) {
            if (k + 1 < n && schemac__slice_less(v[k], v[k + 1])) k++;
            if (!schemac__slice_less(x, v[k])) break;
            v[at] = v[k];
        }
        v[at] = x;
    }
}

// The start of the next element or member, or null at the closing bracket.
static const char *schemac__canon_next(struct Schemac__Canon *c)
{
    c->p = schemac__ws_end((char *)c->p, (char *)c->end);
    if (*c->p == ',') c->p = schemac__ws_end((char *)c->p + 1, (char *)c->end);
    return *c->p == ']' || *c->p == '}' ? NULL : c->p;
}

static void schemac__canon(struct Schemac__Canon *c)
{
    c->p = schemac__ws_end((char *)c->p, (char *)c->end);
    char open = *c->p;
    if (open == '"') {
        struct Schemac__StrIt s = {};
        s.p   = c->p + 1;
        c->p  = schemac__str_end((char *)c->p, (char *)c->end);
        s.end = c->p - 1;
        *c->w++ = open;
        for (int b; (b = schemac__str_next(&s)) >= 0; ) *c->w++ = (char)b;
        *c->w++ = (char)0xFF; // never in UTF-8
        return;
    }
    if (open != '{' && open != '[') {
        const char *q = schemac__value_end(c->p, c->end);
        if (schemac__eq_shape(open) == '0') {
            struct Schemac__Num x = schemac__num_split(c->p, q);
            if (x.p == x.end) x.neg = false, x.exp = 0;
            if (x.neg) *c->w++ = '-';
            for (; x.p < x.end; x.p++) if (*x.p != '.') *c->w++ = *x.p;
            if (x.exp) *c->w++ = x.exp < 0 ? 'e' : 'E';
            for (int64_t e = x.exp < 0 ? -x.exp : x.exp; e; e /= 10)
                *c->w++ = (char)('0' + e % 10);
            open = ',';
        }
        *c->w++ = open;
        c->p = q;
        return;
    }

    struct Schemac__Slice *first = c->top;
    *c->w++ = open;
    char *body = c->w;
    for (c->p++; schemac__canon_next(c); ) {
        const char *from = c->w;
        schemac__canon(c);
        if (open == '[') continue;
        c->p = schemac__ws_end((char *)c->p, (char *)c->end) + 1; // the colon
        schemac__canon(c);
        schemac__canon_push(c, from);
    }
    if (c->top - first > 1) {
        schemac__sort(first, (size_t)(c->top - first));
        char *t = c->tmp;
        for (struct Schemac__Slice *m = first; m < c->top; t += m++->n)
            memcpy(t, m->p, m->n);
        memcpy(body, c->tmp, (size_t)(t - c->tmp));
    }
    c->top  = first;
    *c->w++ = *c->p++;
}

// Compare the elements of the valid array [p, end) as JSON. Long arrays use
// scratch, released unless it grew.
SCHEMAC__API bool schemac__unique(const char *p, const char *end, struct Arena *s)
{
    struct Schemac__Canon c = {};
    c.p   = p + 1;
    c.end = end;
    size_t size = (size_t)(end - p);

    // Few and short: compare pairwise, without scratch.
    struct Raw few[16];
    uint32_t   n = 0;
    while (size <= 1024 && n < 16) {
        const char *a = schemac__canon_next(&c);
        if (!a) return true;
        c.p = schemac__value_end(a, end);
        uint32_t an = (uint32_t)(c.p - a);
        for (uint32_t i = 0; i < n; i++)
            if (schemac__json_eq(few[i].p, few[i].n, a, an)) return false;
        few[n].p   = a;
        few[n++].n = an;
    }

    size_t cap = 1;
    bool   obj = false;
    for (const char *q = p; q < end; ) {
        if (*q == '"') {
            q = schemac__str_end((char *)q, (char *)end);
            continue;
        }
        cap += *q == ',' || *q == '{' || *q == '[';
        obj |= *q++ == '{';
    }

    // Canonical text is at most twice as long, as in 10 to 1E1 and a terminator.
    char *beg = s->beg, *lim = s->end;
    c.p   = p + 1;
    c.w   = SCHEMAC__NEW(s, char, 2 * size);
    c.tmp = obj ? SCHEMAC__NEW(s, char, 2 * size) : NULL;
    struct Schemac__Slice *v = c.top = SCHEMAC__NEW(s, struct Schemac__Slice, cap);
    while (schemac__canon_next(&c)) {
        const char *from = c.w;
        schemac__canon(&c);
        schemac__canon_push(&c, from);
    }
    schemac__sort(v, (size_t)(c.top - v));
    bool uniq = true;
    for (v++; uniq && v < c.top; v++)
        uniq = v[-1].n != v->n || memcmp(v[-1].p, v->p, v->n) != 0;
    if (s->end == lim) s->beg = beg;
    return uniq;
}
//#end

//#opt schemac__unique_items
// Check uniqueItems without advancing the cursor.
SCHEMAC__API bool schemac__unique_items(struct Schemac__Dec *d)
{
    struct Raw r = schemac__extent(d);
    return *r.p != '[' || schemac__unique(r.p, r.p + r.n, d->scratch);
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
    for (const char *k = schemac__first_key(d); k; k = schemac__next_key(d)) {
        if (d->len == key_n && memcmp(k, key, key_n) == 0) return true;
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
// decode strings and bytes into data and skip unknown members.
SCHEMAC__API struct Raw schemac__keep(struct Schemac__Dec *d) {
    struct Schemac__Mark here = schemac__mark(d);
    struct Raw r = schemac__raw(d);
    schemac__release(d, here);
    d->keep_depth++;
    return r;
}
//#end

//#opt schemac__b64

// Decode the string just read from base64, in place.
SCHEMAC__API struct Bytes schemac__b64(struct Schemac__Dec *d, char *s) {
    unsigned char *start = (unsigned char *)s, *w = start;
    uint32_t       acc   = 0, n = d->len;
    int            bits  = 0;

    // Padding may be left out, but where there is any it completes a group of four.
    if (n && n % 4 == 0)
        for (int i = 0; i < 2 && s[n - 1] == '='; i++) n--;
    if (SCHEMAC_VALIDATE && n % 4 == 1) SCHEMAC__FAIL(s, SCHEMAC_ERR_TYPE);

    for (const char *r = s; r < s + n; r++) {
        char c = *r;
        int  v;
        if      (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '+') v = 62;
        else if (c == '/') v = 63;
        else {
            if (SCHEMAC_VALIDATE) SCHEMAC__FAIL(r, SCHEMAC_ERR_TYPE);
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
    struct Schemac__Dec *d, char *s, unsigned char *out, size_t size
) {
    struct Bytes b = schemac__b64(d, s);
    if (b.n > size) SCHEMAC__FAIL((const char *)b.p, SCHEMAC_ERR_RANGE);
    memcpy(out, b.p, b.n);
    return b.n;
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

//#opt schemac__enc_real
// The shortest text that reads back as the same double, or float for 32 bits.
SCHEMAC__API void schemac__enc_real(struct Schemac__Enc *e, double v, int bits) {
    if (!(v >= -DBL_MAX && v <= DBL_MAX))
        SCHEMAC__ENC_FAIL("an infinity or a NaN", SCHEMAC_ERR_RANGE);
    char buf[32];
    int  n = 0;
    for (int digits = bits == 32 ? 6 : 15; digits <= 17; digits++) {
        n = snprintf(buf, sizeof buf, "%.*g", digits, v);
        double back = strtod(buf, NULL);
        if (bits == 32 ? (float)back == (float)v : back == v) break;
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
    for (p++; (p += schemac__run(p, end, false, false)) < end && *p != '"'; p++)
        if (p + 1 < end) p++;
    return p;
}

// Check structure and strings only. Assume valid scalar tokens, and what e has seen.
static bool schemac__raw_ok(const struct Schemac__Enc *e, const char *p, const char *end) {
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
        if (p == e->seen) {
            p = e->seen_end;
        } else if (*p == '"') {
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

static void schemac__raw_check(const struct Schemac__Enc *e, struct Raw r) {
    if (SCHEMAC_VALIDATE && (!r.n || !schemac__raw_ok(e, r.p, r.p + r.n)))
        SCHEMAC__ENC_FAIL("a raw span", SCHEMAC_ERR_SYNTAX);
}

// Strip whitespace outside strings to keep each value on one line. Omit
// what other has seen.
static const char *schemac__raw_copy(
    struct Schemac__Enc *e, const char *p, const char *end,
    const struct Schemac__Enc *other
) {
    for (int depth = 0; p < end; p++) {
        if (other && p == other->seen && (p = other->seen_end) >= end) break;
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
    schemac__raw_check(e, r);
    schemac__raw_copy(e, r.p, r.p + r.n, NULL);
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
// An integer of any size. One past 64 bits saturates, where below or above admits it.
SCHEMAC__API const char *schemac__val_int(const char *p, const char *end,
                                          bool below, bool above, uint64_t *mag,
                                          bool *neg) {
    const char *q = schemac__val_num_end(p, end);
    if (!q) return NULL;
    *neg    = *p == '-';
    int err = schemac__whole(p + *neg, q, 0, 0, mag);
    if (err == SCHEMAC_ERR_TYPE || (err && !(*neg ? below : above))) return NULL;
    *neg &= *mag != 0;
    return q;
}
//#end

//#opt schemac__val_f64
SCHEMAC__API double schemac__val_f64(const char *p, const char *end) {
    // The scanner already validated the token.
    struct Schemac__Dec d = {};
    d.p   = (char *)p;
    d.end = (char *)end;
    return schemac__real(&d, 0);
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
    for (uint32_t i = 0; i < n; i++) {
        int32_t c = schemac__val_next(&s);
        if (c == 0) { // spelled \u0000 in lit
            if (n - i < 6 || memcmp(lit + i, "\\u0000", 6) != 0) return false;
            i += 5;
        } else if (c != (int32_t)(unsigned char)lit[i]) {
            return false;
        }
    }
    return schemac__val_next(&s) < 0;
}
//#end

//#opt schemac__val_b64
SCHEMAC__API bool schemac__val_b64(const char *p, const char *end) {
    struct Schemac__ValStr s = schemac__val_bytes(p, end);
    uint32_t n = 0, pad = 0;
    for (int32_t c; (c = schemac__val_next(&s)) >= 0; n++) {
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                  (c >= '0' && c <= '9') || c == '+' || c == '/';
        if (c == '=') pad++;
        else if (!ok || pad) return false;
    }
    return pad ? pad <= 2 && n % 4 == 0 : n % 4 != 1;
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
    for (int32_t c; (c = schemac__val_next(&s)) >= 0; ) {
        if (c) { buf[n++] = (char)c; continue; }
        memcpy(buf + n, "\\u0000", 6);
        n += 6;
    }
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
SCHEMAC__API bool schemac__val_unique(const char *p, const char *end, int depth,
                                      struct Arena *s) {
    // The caller rejects malformed input.
    const char *q = schemac__val_end(p, end, depth);
    return !q || schemac__unique(p, q, s);
}
//#end

//#opt schemac__enc_raw_except
// Merge remaining members after encoding declared fields and bags.
// Exclude decoded keys in skip. If supplied, routed tests each quoted
// key as written.
SCHEMAC__API void schemac__enc_raw_except(struct Schemac__Enc *e,
                                          struct Raw r,
                                          const char *const *skip,
                                          const uint32_t *lens,
                                          uint32_t n_skip,
                                          bool (*routed)(const void *,
                                                         const char *,
                                                         const char *),
                                          const void *self) {
    if (!r.n) return;
    schemac__raw_check(e, r);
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
        if (!held) schemac__enc_key(e, key, key_n);
        p = schemac__raw_ws(p, end);
        p = schemac__raw_ws(p + (p < end), end);
        p = schemac__raw_copy(held ? &sink : e, p, end, held ? e : NULL);
        p = schemac__raw_ws(p, end);
        if (p == end || *p != ',') return;
        p = schemac__raw_ws(p + 1, end);
    }
}
//#end

//#part standalone -------------------------------------------------------------
#ifdef SCHEMAC_DEFAULTS

//#part defaults ---------------------------------------------------------------
void schemac_fail_hook(const char *at, enum SchemacErr err) {
    fprintf(stderr, "schemac: decode failed at %p, error %d\n",
            (const void *)at, (int)err);
    abort();
}

//#part defaults_enc -----------------------------------------------------------
void schemac_enc_fail_hook(const char *what, enum SchemacErr err) {
    const char *why = err == SCHEMAC_ERR_DEPTH ? "nested too deep" : "nothing set";
    if (err == SCHEMAC_ERR_SYNTAX)    why = "not well-formed JSON";
//#opt SCHEMAC_ERR_RANGE
    if (err == SCHEMAC_ERR_RANGE)     why = "JSON cannot spell it";
//#end
//#opt SCHEMAC_ERR_DUPLICATE
    if (err == SCHEMAC_ERR_DUPLICATE) why = "would be written twice";
//#end
    fprintf(stderr, "schemac: cannot encode %s: %s\n", what, why);
    abort();
}

//#part standalone -------------------------------------------------------------
#endif
