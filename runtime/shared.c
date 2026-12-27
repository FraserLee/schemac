//# The implementation of shared.h, alike in every header (src/emit.c).
#include "shared.h"

#ifndef SCHEMAC__SHARED_IMPL
#define SCHEMAC__SHARED_IMPL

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

SCHEMAC__API void schemac__dec_init(struct Schemac__Dec *d,
                                    char *buf,
                                    size_t n,
                                    struct Arena *perm,
                                    struct Arena *scratch) {
    struct Schemac__Dec empty = {};
    *d = empty;
    d->p       = d->base = buf;
    d->end     = buf + n;
    d->perm    = perm;
    d->scratch = scratch;
}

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
#endif
