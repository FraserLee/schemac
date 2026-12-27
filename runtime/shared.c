#include "shared.h"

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
