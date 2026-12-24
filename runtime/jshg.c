#include "jshg.h"

#include <math.h>

// --- scan --------------------------------------------------------------------
//
// One resumable pass that records, for every container, how many members it
// holds, and checks well-formedness on the way. Nothing is written to the
// buffer: a region handed back as a raw span must still be the bytes that
// arrived.

static void scan_ws(JshgDec *d)
{
    while (d->scan_p < d->end) {
        char c = *d->scan_p;
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r') break;
        d->scan_p++;
    }
}

// Word-at-a-time scan for the bytes that end a run of ordinary string content.
// Strings dominate the scan, and stepping a byte at a time through them was
// most of its cost.
//
// A run ends at a quote, a backslash, a control character, or any byte with
// the high bit set -- the last because multi-byte UTF-8 needs checking, which
// the fast path does not do.
#define JSHG_ONES  UINT64_C(0x0101010101010101)
#define JSHG_HIGHS UINT64_C(0x8080808080808080)

static inline uint64_t jshg_has_byte(uint64_t v, unsigned char c)
{
    uint64_t x = v ^ (JSHG_ONES * c);
    return (x - JSHG_ONES) & ~x & JSHG_HIGHS;
}

static inline const char *jshg_run_end(const char *p, const char *end)
{
    while (end - p >= 8) {
        uint64_t v;
        memcpy(&v, p, 8);

        uint64_t stop = jshg_has_byte(v, '"') | jshg_has_byte(v, '\\');
#if JSHG_VALIDATE
        // Below 0x20, and anything non-ASCII, both need looking at.
        stop |= (v - JSHG_ONES * 0x20) & ~v & JSHG_HIGHS;
        stop |= v & JSHG_HIGHS;
#endif
        if (stop) break;
        p += 8;
    }
    return p;
}

static void scan_string(JshgDec *d)
{
    if (d->scan_p >= d->end || *d->scan_p != '"') {
        JSHG_FAIL(d->scan_p, JSHG_ERR_SYNTAX);
        return;
    }
    d->scan_p++;
    for (;;) {
        d->scan_p = (char *)jshg_run_end(d->scan_p, d->end);
        if (d->scan_p >= d->end) {
            JSHG_FAIL(d->scan_p, JSHG_ERR_SYNTAX);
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
                JSHG_FAIL(d->scan_p, JSHG_ERR_SYNTAX);
                return;
            }
#if JSHG_VALIDATE
            // Escapes are checked here rather than at decode time, because a
            // string inside a region that is only ever skipped still has to be
            // well formed.
            switch (*d->scan_p) {
            case '"': case '\\': case '/': case 'b':
            case 'f': case 'n': case 'r': case 't':
                break;
            case 'u': {
                if (d->end - d->scan_p < 5) {
                    JSHG_FAIL(d->scan_p, JSHG_ERR_SYNTAX);
                    return;
                }
                uint32_t cp = 0;
                for (int i = 1; i <= 4; i++) {
                    char h = d->scan_p[i];
                    uint32_t x;
                    if      (h >= '0' && h <= '9') x = (uint32_t)(h - '0');
                    else if (h >= 'a' && h <= 'f') x = (uint32_t)(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') x = (uint32_t)(h - 'A' + 10);
                    else {
                        JSHG_FAIL(d->scan_p + i, JSHG_ERR_SYNTAX);
                        return;
                    }
                    cp = (cp << 4) | x;
                }
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    if (d->end - d->scan_p < 11 ||
                        d->scan_p[5] != '\\' || d->scan_p[6] != 'u') {
                        JSHG_FAIL(d->scan_p, JSHG_ERR_UTF8);
                        return;
                    }
                    uint32_t lo = 0;
                    for (int i = 7; i <= 10; i++) {
                        char h = d->scan_p[i];
                        uint32_t x;
                        if      (h >= '0' && h <= '9') x = (uint32_t)(h - '0');
                        else if (h >= 'a' && h <= 'f') x = (uint32_t)(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') x = (uint32_t)(h - 'A' + 10);
                        else {
                            JSHG_FAIL(d->scan_p + i, JSHG_ERR_SYNTAX);
                            return;
                        }
                        lo = (lo << 4) | x;
                    }
                    if (lo < 0xDC00 || lo > 0xDFFF) {
                        JSHG_FAIL(d->scan_p, JSHG_ERR_UTF8);
                        return;
                    }
                    d->scan_p += 11;
                    continue;
                }
                if (cp >= 0xDC00 && cp <= 0xDFFF) {
                    JSHG_FAIL(d->scan_p, JSHG_ERR_UTF8);
                    return;
                }
                break;
            }
            default:
                JSHG_FAIL(d->scan_p, JSHG_ERR_SYNTAX);
                return;
            }
#endif
            d->scan_p += (*d->scan_p == 'u') ? 5 : 1;
            continue;
        }
#if JSHG_VALIDATE
        if (c < 0x20) {
            JSHG_FAIL(d->scan_p, JSHG_ERR_SYNTAX);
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
                JSHG_FAIL(d->scan_p, JSHG_ERR_UTF8);
                return;
            }
            if (d->scan_p + extra >= d->end) {
                JSHG_FAIL(d->scan_p, JSHG_ERR_UTF8);
                return;
            }
            for (int i = 1; i <= extra; i++) {
                unsigned char cc = (unsigned char)d->scan_p[i];
                if ((cc & 0xC0) != 0x80) {
                    JSHG_FAIL(d->scan_p, JSHG_ERR_UTF8);
                    return;
                }
                cp = (cp << 6) | (cc & 0x3Fu);
            }
            if ((extra == 2 && cp < 0x800) || (extra == 3 && cp < 0x10000) ||
                (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) {
                JSHG_FAIL(d->scan_p, JSHG_ERR_UTF8);
                return;
            }
            d->scan_p += extra + 1;
            continue;
        }
#endif
        d->scan_p++;
    }
}

static void scan_number(JshgDec *d)
{
    if (d->scan_p < d->end && *d->scan_p == '-') d->scan_p++;
#if JSHG_VALIDATE
    if (d->scan_p >= d->end) {
        JSHG_FAIL(d->scan_p, JSHG_ERR_SYNTAX);
        return;
    }
    if (*d->scan_p == '0') {
        d->scan_p++;
    } else {
        if (*d->scan_p < '1' || *d->scan_p > '9') {
            JSHG_FAIL(d->scan_p, JSHG_ERR_SYNTAX);
            return;
        }
        while (d->scan_p < d->end && *d->scan_p >= '0' && *d->scan_p <= '9') d->scan_p++;
    }
    if (d->scan_p < d->end && *d->scan_p == '.') {
        d->scan_p++;
        if (d->scan_p >= d->end || *d->scan_p < '0' || *d->scan_p > '9') {
            JSHG_FAIL(d->scan_p, JSHG_ERR_SYNTAX);
            return;
        }
        while (d->scan_p < d->end && *d->scan_p >= '0' && *d->scan_p <= '9') d->scan_p++;
    }
    if (d->scan_p < d->end && (*d->scan_p == 'e' || *d->scan_p == 'E')) {
        d->scan_p++;
        if (d->scan_p < d->end && (*d->scan_p == '+' || *d->scan_p == '-')) d->scan_p++;
        if (d->scan_p >= d->end || *d->scan_p < '0' || *d->scan_p > '9') {
            JSHG_FAIL(d->scan_p, JSHG_ERR_SYNTAX);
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

static void scan_literal(JshgDec *d, const char *lit, size_t n)
{
#if JSHG_VALIDATE
    if ((size_t)(d->end - d->scan_p) < n || memcmp(d->scan_p, lit, n) != 0) {
        JSHG_FAIL(d->scan_p, JSHG_ERR_SYNTAX);
        return;
    }
#else
    (void)lit;
#endif
    d->scan_p += n;
}

// Advances until the scanner is past `until_past`, or until `until_slot` has
// closed, whichever was asked for. Suspending between calls is what lets it run
// exactly as far ahead as the parse needs; running a whole advance in one call
// is what keeps that from costing a state reload per member.
static void scan_step(JshgDec *d);

static void scan_advance(JshgDec *d, const char *until_past, uint32_t until_slot)
{
    while (!d->scan_done) {
        if (until_past && d->scan_p > until_past) return;
        if (until_slot != UINT32_MAX && d->counts[until_slot].n != UINT32_MAX) return;
        scan_step(d);
    }
}

// Advances the scanner by one member or one close, then returns.
static void scan_step(JshgDec *d)
{
    if (d->scan_done) return;
    scan_ws(d);

    if (d->scan_depth == 0) {
        if (d->root_done) {
#if JSHG_VALIDATE
            if (d->scan_p != d->end) JSHG_FAIL(d->scan_p, JSHG_ERR_SYNTAX);
#endif
            d->scan_done = 1;
            return;
        }
    } else {
        int  top   = d->scan_depth - 1;
        char close = d->open_obj[top] ? '}' : ']';

        if (d->scan_p < d->end && *d->scan_p == close) {
            d->scan_p++;
            d->counts[d->open_slot[top]].end = (uint32_t)(d->scan_p - d->base);
            d->counts[d->open_slot[top]].n = d->open_len[top];
            if (--d->scan_depth == 0) d->root_done = 1;
            return;
        }
        if (d->open_len[top] > 0) {
            if (d->scan_p >= d->end || *d->scan_p != ',') {
                JSHG_FAIL(d->scan_p, JSHG_ERR_SYNTAX);
                return;
            }
            d->scan_p++;
            scan_ws(d);
        }
        if (d->open_obj[top]) {
            scan_string(d);
            scan_ws(d);
            if (d->scan_p >= d->end || *d->scan_p != ':') {
                JSHG_FAIL(d->scan_p, JSHG_ERR_SYNTAX);
                return;
            }
            d->scan_p++;
            scan_ws(d);
        }
        d->open_len[top]++;
    }

    if (d->scan_p >= d->end) {
        JSHG_FAIL(d->scan_p, JSHG_ERR_SYNTAX);
        return;
    }

    switch (*d->scan_p) {
    case '{':
    case '[': {
        if (d->scan_depth >= JSHG_MAX_DEPTH) {
            JSHG_FAIL(d->scan_p, JSHG_ERR_DEPTH);
            return;
        }
        if (d->count_n >= d->count_cap) {
            JSHG_FAIL(d->scan_p, JSHG_ERR_SPACE);
            return;
        }
        uint32_t slot = d->count_n++;
        d->counts[slot].at = (uint32_t)(d->scan_p - d->base);
        d->counts[slot].n  = UINT32_MAX;

        d->open_slot[d->scan_depth] = slot;
        d->open_len[d->scan_depth]  = 0;
        d->open_obj[d->scan_depth]  = (uint8_t)(*d->scan_p == '{');
        d->scan_depth++;
        d->scan_p++;
        return;
    }
    case '"':
        scan_string(d);
        break;
    case 't':
        scan_literal(d, "true", 4);
        break;
    case 'f':
        scan_literal(d, "false", 5);
        break;
    case 'n':
        scan_literal(d, "null", 4);
        break;
    default:
        scan_number(d);
        break;
    }
    if (d->scan_depth == 0) d->root_done = 1;
}

JSHG_API void jshg_dec_init(JshgDec *d, char *buf, size_t n,
                   JshgArena *perm, JshgArena *scratch)
{
    // A container needs at least two bytes, so this bound cannot be exceeded.
    uint32_t cap = (uint32_t)(n / 2 + 1);

    *d = (JshgDec){
        .p = buf, .end = buf + n, .base = buf, .perm = perm, .scratch = scratch,
        .scan_p = buf,
        .counts = JSHG_NEW(scratch, JshgCount, cap),
        .count_cap = cap,
        .open_slot = JSHG_NEW(scratch, uint32_t, JSHG_MAX_DEPTH),
        .open_len  = JSHG_NEW(scratch, uint32_t, JSHG_MAX_DEPTH),
        .open_obj  = JSHG_NEW(scratch, uint8_t,  JSHG_MAX_DEPTH),
    };
}

// The entry for the container at the cursor, with the scanner driven far enough
// to have closed it. Both the member count and the extent come from here, so
// skipping a container costs a lookup rather than another walk over its bytes.
static JshgCount *container_at_cursor(JshgDec *d)
{
    uint32_t want = (uint32_t)(d->p - d->base);

    for (;;) {
        // The cursor only moves forward; entries the parse skipped past are
        // simply stepped over.
        while (d->count_at < d->count_n && d->counts[d->count_at].at < want)
            d->count_at++;

        if (d->count_at < d->count_n && d->counts[d->count_at].at == want) {
            uint32_t slot = d->count_at;
            scan_advance(d, NULL, slot);
            if (d->counts[slot].n == UINT32_MAX) {
                JSHG_FAIL(d->p, JSHG_ERR_SYNTAX);
                return NULL;
            }
            return &d->counts[slot];
        }
        if (d->scan_done) {
            JSHG_FAIL(d->p, JSHG_ERR_SYNTAX);
            return NULL;
        }
        scan_step(d);
    }
}

JSHG_API uint32_t jshg_count(JshgDec *d)
{
    jshg_ws(d);
    JshgCount *c = container_at_cursor(d);
    return c ? c->n : 0;
}

// Decoding rewrites strings in place, so the scanner has to have read a byte
// before the parse is allowed to overwrite it.
//
// The scanner's position always sits on a member boundary, so a single step
// consumes the whole member the parse is looking at -- which is what keeps the
// scanner exactly one member ahead instead of a whole document ahead.
static void scan_past_cursor(JshgDec *d)
{
    if (d->scan_p > d->p) return; // the common case: already ahead
    scan_advance(d, d->p, UINT32_MAX);
}

JSHG_API void jshg_dec_finish(JshgDec *d)
{
#if JSHG_VALIDATE
    scan_advance(d, NULL, UINT32_MAX);
#else
    (void)d;
#endif
}

// --- strings -----------------------------------------------------------------

static char *utf8_put(char *w, uint32_t cp)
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

static uint32_t hex4(JshgDec *d, const char *p)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        char     c = p[i];
        uint32_t x;
        if      (c >= '0' && c <= '9') x = (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f') x = (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') x = (uint32_t)(c - 'A' + 10);
        else {
            JSHG_FAIL(p, JSHG_ERR_SYNTAX);
            return 0;
        }
        v = (v << 4) | x;
    }
    (void)d;
    return v;
}

JSHG_API JshgStr jshg_str(JshgDec *d)
{
    jshg_ws(d);
    scan_past_cursor(d);
    jshg_byte(d, '"');

    char *start = d->p, *w = d->p, *r = d->p;
    for (;;) {
        // Clean runs are the overwhelming majority, so move them in one go and
        // only decode at a backslash.
        char *run = r;
        while (r < d->end && *r != '"' && *r != '\\') r++;
        if (r > run) {
            if (w != run) memmove(w, run, (size_t)(r - run));
            w += r - run;
        }
        if (r >= d->end) {
            JSHG_FAIL(r, JSHG_ERR_SYNTAX);
            return (JshgStr){0};
        }
        if (*r == '"') break;

        r++; // past the backslash
        if (r >= d->end) {
            JSHG_FAIL(r, JSHG_ERR_SYNTAX);
            return (JshgStr){0};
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
                JSHG_FAIL(r, JSHG_ERR_SYNTAX);
                return (JshgStr){0};
            }
            uint32_t cp = hex4(d, r);
            r += 4;
            if (cp >= 0xD800 && cp <= 0xDBFF) {
                if (r + 6 > d->end || r[0] != '\\' || r[1] != 'u') {
                    JSHG_FAIL(r, JSHG_ERR_UTF8);
                    return (JshgStr){0};
                }
                uint32_t lo = hex4(d, r + 2);
                if (lo < 0xDC00 || lo > 0xDFFF) {
                    JSHG_FAIL(r, JSHG_ERR_UTF8);
                    return (JshgStr){0};
                }
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                r += 6;
            } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                JSHG_FAIL(r, JSHG_ERR_UTF8);
                return (JshgStr){0};
            }
            w = utf8_put(w, cp);
            break;
        }
        default:
            JSHG_FAIL(r - 1, JSHG_ERR_SYNTAX);
            return (JshgStr){0};
        }
    }

    d->p = r + 1; // past the closing quote
    *w   = '\0'; // fits: w is at or before that quote
    return (JshgStr){start, (uint32_t)(w - start)};
}

// --- scalars -----------------------------------------------------------------

JSHG_API int64_t jshg_i64(JshgDec *d)
{
    jshg_ws(d);
    int neg = 0;
    if (d->p < d->end && *d->p == '-') {
        neg = 1;
        d->p++;
    }
#if JSHG_VALIDATE
    if (d->p >= d->end || *d->p < '0' || *d->p > '9') {
        JSHG_FAIL(d->p, JSHG_ERR_TYPE);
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
#if JSHG_VALIDATE
    if (over || u > limit) {
        JSHG_FAIL(d->p, JSHG_ERR_RANGE);
        return 0;
    }
#else
    (void)over;
    if (u > limit) u = limit;
#endif
    return neg ? (int64_t)(~u + 1) : (int64_t)u;
}

JSHG_API uint64_t jshg_u64(JshgDec *d)
{
    jshg_ws(d);
#if JSHG_VALIDATE
    if (d->p >= d->end || *d->p < '0' || *d->p > '9') {
        JSHG_FAIL(d->p, JSHG_ERR_TYPE);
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
#if JSHG_VALIDATE
    if (over) {
        JSHG_FAIL(d->p, JSHG_ERR_RANGE);
        return 0;
    }
#else
    if (over) u = UINT64_MAX;
#endif
    return u;
}

// Powers of ten that a double holds exactly. Within this range a single
// multiply or divide is correctly rounded, so the result is bit-exact.
static const double pow10_exact[] = {
    1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8,  1e9,  1e10, 1e11,
    1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22,
};

enum { POW10_EXACT_MAX = 22, MANTISSA_EXACT_DIGITS = 19 };

JSHG_API double jshg_f64(JshgDec *d)
{
    jshg_ws(d);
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
        if (digits < MANTISSA_EXACT_DIGITS) {
            mant = mant * 10 + (uint64_t)(*d->p - '0');
            if (mant || *d->p != '0') digits++;
        } else {
            exp++;
        }
        d->p++;
    }
    if (d->p < d->end && *d->p == '.') {
        d->p++;
#if JSHG_VALIDATE
        if (d->p >= d->end || *d->p < '0' || *d->p > '9') {
            JSHG_FAIL(d->p, JSHG_ERR_SYNTAX);
            return 0;
        }
#endif
        while (d->p < d->end && *d->p >= '0' && *d->p <= '9') {
            if (digits < MANTISSA_EXACT_DIGITS) {
                mant = mant * 10 + (uint64_t)(*d->p - '0');
                if (mant || *d->p != '0') digits++;
                exp--;
            }
            d->p++;
        }
    }
#if JSHG_VALIDATE
    if (digits == 0 && mant == 0 && d->p == start + neg) {
        JSHG_FAIL(start, JSHG_ERR_TYPE);
        return 0;
    }
#endif
    if (d->p < d->end && (*d->p == 'e' || *d->p == 'E')) {
        d->p++;
        int esign = 1;
        if (d->p < d->end && (*d->p == '+' || *d->p == '-'))
            esign = (*d->p++ == '-') ? -1 : 1;
#if JSHG_VALIDATE
        if (d->p >= d->end || *d->p < '0' || *d->p > '9') {
            JSHG_FAIL(d->p, JSHG_ERR_SYNTAX);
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
    if (exp >= -POW10_EXACT_MAX && exp <= POW10_EXACT_MAX &&
        mant <= (UINT64_C(1) << 53)) {
        // One rounding, so this is the correctly rounded result.
        v = exp >= 0 ? (double)mant * pow10_exact[exp]
                     : (double)mant / pow10_exact[-exp];
    } else if (exp > 308 + MANTISSA_EXACT_DIGITS) {
        v = (double)INFINITY;
    } else if (exp < -340 - MANTISSA_EXACT_DIGITS) {
        v = 0.0;
    } else {
        // Outside the exact range the scaling is done in the largest exact
        // steps available, which keeps the error to a small number of ulp
        // rather than compounding it digit by digit.
        v = (double)mant;
        int e = exp;
        while (e > 0) {
            int step = e > POW10_EXACT_MAX ? POW10_EXACT_MAX : e;
            v *= pow10_exact[step];
            e -= step;
        }
        while (e < 0) {
            int step = -e > POW10_EXACT_MAX ? POW10_EXACT_MAX : -e;
            v /= pow10_exact[step];
            e += step;
        }
    }
    return neg ? -v : v;
}

JSHG_API int jshg_bool(JshgDec *d)
{
    jshg_ws(d);
    if (d->end - d->p >= 4 && memcmp(d->p, "true", 4) == 0) {
        d->p += 4;
        return 1;
    }
#if JSHG_VALIDATE
    if (d->end - d->p < 5 || memcmp(d->p, "false", 5) != 0)
        JSHG_FAIL(d->p, JSHG_ERR_TYPE);
#endif
    d->p += 5;
    return 0;
}

JSHG_API void jshg_null(JshgDec *d)
{
    jshg_ws(d);
#if JSHG_VALIDATE
    if (d->end - d->p < 4 || memcmp(d->p, "null", 4) != 0)
        JSHG_FAIL(d->p, JSHG_ERR_TYPE);
#endif
    d->p += 4;
}

// --- spans -------------------------------------------------------------------

// Walks a string without writing: no unescaping, no terminator. Skipping has
// to leave the bytes exactly as they arrived, because the region may yet be
// handed back as a raw span -- and that applies to an object's keys as much as
// to its values.
static void skip_string(JshgDec *d)
{
    jshg_byte(d, '"');
    while (d->p < d->end && *d->p != '"') {
        if (*d->p == '\\') d->p += (d->p + 1 < d->end && d->p[1] == 'u') ? 6 : 2;
        else d->p++;
    }
    jshg_byte(d, '"');
}

// Walks one value without writing anything, keeping the count cursor in step.
JSHG_API void jshg_skip(JshgDec *d)
{
    jshg_ws(d);
    if (d->p >= d->end) {
        JSHG_FAIL(d->p, JSHG_ERR_SYNTAX);
        return;
    }

    switch (*d->p) {
    case '{':
    case '[': {
        // The scanner recorded where this container ends, so there is nothing
        // to rediscover.
        JshgCount *c = container_at_cursor(d);
        if (c) d->p = d->base + c->end;
        return;
    }
    case '"':
        skip_string(d);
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

JSHG_API JshgStr jshg_key(JshgDec *d)
{
    jshg_ws(d);
    // The key itself is not rewritten here, but a caller keeping an unknown
    // member terminates it in place, so the scanner has to be past it too.
    scan_past_cursor(d);
    char *start = d->p;
    skip_string(d);
    char    *body = start + 1;
    uint32_t n    = (uint32_t)(d->p - start - 2);

    if (memchr(body, '\\', n) == NULL) return (JshgStr){body, n};

    // Rare path: unescape a scratch copy, so the escape rules stay in one
    // place and the input is still untouched.
    char *copy = JSHG_NEW(d->scratch, char, n + 2);
    memcpy(copy, start, n + 2);
    JshgDec tmp = *d;
    tmp.p   = copy;
    tmp.end = copy + n + 2;
    return jshg_str(&tmp);
}

JSHG_API JshgStr jshg_peek_tag(JshgDec *d, const char *key, uint32_t key_n)
{
    JshgMark m = jshg_mark(d);
    JshgStr  found = {0};

    jshg_ws(d);
    if (d->p >= d->end || *d->p != '{') { jshg_release(d, m); return found;
    }
    uint32_t n = jshg_count(d);
    d->p++;
    for (uint32_t i = 0; i < n; i++) {
        jshg_ws(d);
        JshgStr k = jshg_key(d);
        jshg_ws(d);
        jshg_byte(d, ':');
        jshg_ws(d);
        if (k.n == key_n && memcmp(k.p, key, key_n) == 0 &&
            d->p < d->end && *d->p == '"') {
            char *vs = d->p + 1;
            skip_string(d);
            found = (JshgStr){vs, (uint32_t)(d->p - vs - 1)};
            break;
        }
        jshg_skip(d);
        jshg_ws(d);
        if (i + 1 < n) jshg_byte(d, ',');
    }
    jshg_release(d, m);
    return found;
}

JSHG_API uint64_t jshg_peek_keys(JshgDec *d, const char *const *keys,
                        const uint32_t *lens, uint32_t n_keys)
{
    JshgMark m = jshg_mark(d);
    uint64_t seen = 0;

    jshg_ws(d);
    if (d->p >= d->end || *d->p != '{') { jshg_release(d, m); return 0;
    }
    uint32_t n = jshg_count(d);
    d->p++;
    for (uint32_t i = 0; i < n; i++) {
        jshg_ws(d);
        JshgStr k = jshg_key(d);
        jshg_ws(d);
        jshg_byte(d, ':');
        for (uint32_t j = 0; j < n_keys; j++)
            if (k.n == lens[j] && memcmp(k.p, keys[j], k.n) == 0)
                seen |= UINT64_C(1) << j;
        jshg_skip(d);
        jshg_ws(d);

        // Every key is accounted for; the rest cannot change the answer, and
        // the cursor is restored either way.
        uint64_t all = n_keys == 64 ? ~UINT64_C(0)
                                    : (UINT64_C(1) << n_keys) - 1;
        if (seen == all) break;
        if (i + 1 < n) jshg_byte(d, ',');
    }
    jshg_release(d, m);
    return seen;
}

JSHG_API JshgRaw jshg_raw(JshgDec *d)
{
    jshg_ws(d);
    const char *start = d->p;
    jshg_skip(d);
    return (JshgRaw){start, (uint32_t)(d->p - start)};
}

// --- base64 ------------------------------------------------------------------

JSHG_API JshgBytes jshg_bytes(JshgDec *d)
{
    jshg_ws(d);
    scan_past_cursor(d);
    jshg_byte(d, '"');

    // RFC 4648: four characters become three bytes, so the decode fits inside
    // the text it came from.
    unsigned char *w = (unsigned char *)d->p;
    const char    *r = d->p;
    uint32_t       acc = 0;
    int            bits = 0;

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
#if JSHG_VALIDATE
            JSHG_FAIL(r - 1, JSHG_ERR_TYPE);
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
    unsigned char *start = (unsigned char *)d->p;
    d->p = (char *)r;
    jshg_byte(d, '"');
    return (JshgBytes){start, (uint32_t)(w - start)};
}

// --- encoding ----------------------------------------------------------------

// Bytes that must be escaped: the control range, plus quote and backslash.
static const char esc_table[256] = {
    1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1,
    1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1,
    ['"'] = 1, ['\\'] = 1,
};

#ifdef JSHG_COMPACT

JSHG_API void jshg_enc_open(JshgEnc *e, char open)   { jshg_putc(e, open); }
JSHG_API void jshg_enc_close(JshgEnc *e, char close) { jshg_putc(e, close); }
JSHG_API void jshg_enc_colon(JshgEnc *e)             { jshg_putc(e, ':'); }

JSHG_API void jshg_enc_next(JshgEnc *e, int first)
{
    if (!first) jshg_putc(e, ',');
}

#else

static uint16_t jshg_column(const JshgEnc *e)
{
    size_t col = e->len - e->line;
    return col > UINT16_MAX ? UINT16_MAX : (uint16_t)col;
}

static void jshg_indent_to(JshgEnc *e, uint16_t col)
{
    jshg_putc(e, '\n');
    e->line = e->len;
    for (uint16_t i = 0; i < col; i++) jshg_putc(e, ' ');
}

static uint16_t jshg_level(const JshgEnc *e, int depth)
{
    return e->col[depth < JSHG_ENC_NEST ? depth : JSHG_ENC_NEST - 1];
}

JSHG_API void jshg_enc_open(JshgEnc *e, char open)
{
    if (e->depth < JSHG_ENC_NEST) e->col[e->depth] = jshg_column(e);
    e->depth++;
    jshg_putc(e, open);
    jshg_putc(e, ' ');
}

// Leading separator: the first member gets none, the rest start their line
// with one, so every member reads the same way down the column.
JSHG_API void jshg_enc_next(JshgEnc *e, int first)
{
    if (first) return;
    jshg_indent_to(e, jshg_level(e, e->depth - 1));
    jshg_put(e, ", ", 2);
}

JSHG_API void jshg_enc_close(JshgEnc *e, char close)
{
    e->depth--;
    jshg_indent_to(e, jshg_level(e, e->depth));
    jshg_putc(e, close);
}

JSHG_API void jshg_enc_colon(JshgEnc *e)
{
    jshg_put(e, ": ", 2);
}

#endif

JSHG_API void jshg_enc_chars(JshgEnc *e, const char *s, size_t n)
{
    jshg_putc(e, '"');
    size_t run = 0;
    for (size_t i = 0; i < n; i++) {
        if (!esc_table[(unsigned char)s[i]]) {
            run++;
            continue;
        }
        if (run) {
            jshg_put(e, s + i - run, run);
            run = 0;
        }
        char c = s[i];
        switch (c) {
        case '"':
            jshg_put(e, "\\\"", 2);
            break;
        case '\\':
            jshg_put(e, "\\\\", 2);
            break;
        case '\b':
            jshg_put(e, "\\b", 2);
            break;
        case '\f':
            jshg_put(e, "\\f", 2);
            break;
        case '\n':
            jshg_put(e, "\\n", 2);
            break;
        case '\r':
            jshg_put(e, "\\r", 2);
            break;
        case '\t':
            jshg_put(e, "\\t", 2);
            break;
        default: {
            static const char hex[] = "0123456789abcdef";
            char u[6] = {'\\', 'u', '0', '0', hex[(unsigned char)c >> 4],
                         hex[c & 0xF]};
            jshg_put(e, u, 6);
        }
        }
    }
    if (run) jshg_put(e, s + n - run, run);
    jshg_putc(e, '"');
}

JSHG_API void jshg_enc_str(JshgEnc *e, JshgStr s) { jshg_enc_chars(e, s.p, s.n); }

JSHG_API void jshg_enc_u64(JshgEnc *e, uint64_t v)
{
    char  tmp[20];
    char *end = tmp + sizeof tmp, *p = end;
    do {
        *--p = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    jshg_put(e, p, (size_t)(end - p));
}

JSHG_API void jshg_enc_i64(JshgEnc *e, int64_t v)
{
    if (v < 0) {
        jshg_putc(e, '-');
        jshg_enc_u64(e, -(uint64_t)v);
    }
    else       { jshg_enc_u64(e, (uint64_t)v); }
}

JSHG_API void jshg_enc_f64(JshgEnc *e, double v)
{
    // Integral values are the common case in practice and round-trip exactly.
    if (v == (double)(int64_t)v && v > -1e15 && v < 1e15) {
        jshg_enc_i64(e, (int64_t)v);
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
    jshg_put(e, tmp, (size_t)n);
    jshg_putc(e, 'e');
    jshg_enc_i64(e, exp);
}

JSHG_API void jshg_enc_bytes(JshgEnc *e, JshgBytes b)
{
    static const char b64[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    jshg_putc(e, '"');
    uint32_t i = 0;
    for (; i + 3 <= b.n; i += 3) {
        uint32_t v = ((uint32_t)b.p[i] << 16) | ((uint32_t)b.p[i + 1] << 8) |
                     b.p[i + 2];
        char q[4] = {b64[v >> 18], b64[(v >> 12) & 63], b64[(v >> 6) & 63],
                     b64[v & 63]};
        jshg_put(e, q, 4);
    }
    if (i < b.n) {
        uint32_t rem = b.n - i;
        uint32_t v   = (uint32_t)b.p[i] << 16;
        if (rem == 2) v |= (uint32_t)b.p[i + 1] << 8;
        char q[4] = {b64[v >> 18], b64[(v >> 12) & 63],
                     rem == 2 ? b64[(v >> 6) & 63] : '=', '='};
        jshg_put(e, q, 4);
    }
    jshg_putc(e, '"');
}

#if JSHG_VALIDATE
// Structural check for a span nobody decoded. It needs no counts and has no
// arena to keep a stack in, so the nesting rides in two words: one bit per
// level for object-or-array, one for whether that level has a member yet. 64
// levels is far past anything a hand-built span should reach.
static void check_span(JshgRaw r)
{
    const char *p = r.p, *end = r.p + r.n;
    uint64_t    is_obj = 0, has_member = 0;
    int         depth = 0;
    int         done = 0;

    for (;;) {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;

        if (depth == 0 && done) {
            if (p != end) JSHG_FAIL(p, JSHG_ERR_SYNTAX);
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
                    JSHG_FAIL(p, JSHG_ERR_SYNTAX);
                    return;
                }
                p++;
                while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
            }
            if (is_obj & bit) {
                if (p >= end || *p != '"') {
                    JSHG_FAIL(p, JSHG_ERR_SYNTAX);
                    return;
                }
                p++;
                while (p < end && *p != '"') p += (*p == '\\' && p + 1 < end) ? 2 : 1;
                if (p >= end) {
                    JSHG_FAIL(p, JSHG_ERR_SYNTAX);
                    return;
                }
                p++;
                while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
                if (p >= end || *p != ':') {
                    JSHG_FAIL(p, JSHG_ERR_SYNTAX);
                    return;
                }
                p++;
                while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
            }
            has_member |= bit;
        }

        if (p >= end) {
            JSHG_FAIL(p, JSHG_ERR_SYNTAX);
            return;
        }
        if (*p == '{' || *p == '[') {
            if (depth == 64) {
                JSHG_FAIL(p, JSHG_ERR_DEPTH);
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
                JSHG_FAIL(p, JSHG_ERR_SYNTAX);
                return;
            }
            p++;
        } else {
            const char *was = p;
            while (p < end && *p != ',' && *p != '}' && *p != ']' &&
                   *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') p++;
            if (p == was) {
                JSHG_FAIL(p, JSHG_ERR_SYNTAX);
                return;
            }
        }
        if (depth == 0) done = 1;
    }
}
#endif

JSHG_API void jshg_enc_raw_except(JshgEnc *e, JshgRaw r, const char *const *skip,
                         const uint32_t *lens, uint32_t n_skip, int *first)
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
            jshg_enc_next(e, *first);
            *first = 0;
            jshg_putc(e, '"');
            jshg_put(e, key, key_n);
            jshg_put(e, "\":", 2);
            jshg_enc_raw(e, (JshgRaw){val, (uint32_t)(p - val)});
        }

        while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
        if (p < end && *p == ',') {
            p++;
            continue;
        }
        return;
    }
}

JSHG_API void jshg_enc_raw(JshgEnc *e, JshgRaw r)
{
#if JSHG_VALIDATE
    check_span(r);
#endif

    // Dropping insignificant whitespace keeps a spliced span from carrying a
    // newline into a line-delimited transport.
    int in_string = 0;
    for (uint32_t i = 0; i < r.n; i++) {
        char c = r.p[i];
        if (in_string) {
            jshg_putc(e, c);
            if (c == '\\' && i + 1 < r.n) jshg_putc(e, r.p[++i]);
            else if (c == '"') in_string = 0;
            continue;
        }
        if (c == '"') {
            in_string = 1;
            jshg_putc(e, c);
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') continue;
        jshg_putc(e, c);
    }
}
