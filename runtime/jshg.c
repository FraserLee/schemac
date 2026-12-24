#include "jshg.h"

// --- scan --------------------------------------------------------------------

// One pass over the document that records, for every container in pre-order,
// how many elements it holds, and checks well-formedness. Nothing is written to
// the buffer: a region handed back as a raw span must still be the bytes that
// arrived.
typedef struct {
    const char *p, *end, *base;
    uint32_t   *out;
    uint32_t    n, cap;
    int         depth;
} Scan;

static void scan_value(Scan *s);

static void scan_ws(Scan *s)
{
    while (s->p < s->end) {
        char c = *s->p;
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r') break;
        s->p++;
    }
}

static void scan_string(Scan *s)
{
    if (s->p >= s->end || *s->p != '"') JSHG_FAIL(s->p, JSHG_ERR_SYNTAX);
    s->p++;
    for (;;) {
        if (s->p >= s->end) JSHG_FAIL(s->p, JSHG_ERR_SYNTAX);
        unsigned char c = (unsigned char)*s->p;
        if (c == '"') { s->p++; return; }
        if (c == '\\') {
            s->p++;
            if (s->p >= s->end) { JSHG_FAIL(s->p, JSHG_ERR_SYNTAX); return; }
#if JSHG_VALIDATE
            // Escapes are checked here rather than at decode time, because a
            // string inside a region that is only ever skipped still has to be
            // well formed.
            switch (*s->p) {
            case '"': case '\\': case '/': case 'b':
            case 'f': case 'n': case 'r': case 't':
                break;
            case 'u': {
                if (s->end - s->p < 5) { JSHG_FAIL(s->p, JSHG_ERR_SYNTAX); return; }
                uint32_t cp = 0;
                for (int i = 1; i <= 4; i++) {
                    char h = s->p[i];
                    uint32_t x;
                    if      (h >= '0' && h <= '9') x = (uint32_t)(h - '0');
                    else if (h >= 'a' && h <= 'f') x = (uint32_t)(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') x = (uint32_t)(h - 'A' + 10);
                    else { JSHG_FAIL(s->p + i, JSHG_ERR_SYNTAX); return; }
                    cp = (cp << 4) | x;
                }
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    if (s->end - s->p < 11 || s->p[5] != '\\' || s->p[6] != 'u')
                        { JSHG_FAIL(s->p, JSHG_ERR_UTF8); return; }
                    uint32_t lo = 0;
                    for (int i = 7; i <= 10; i++) {
                        char h = s->p[i];
                        uint32_t x;
                        if      (h >= '0' && h <= '9') x = (uint32_t)(h - '0');
                        else if (h >= 'a' && h <= 'f') x = (uint32_t)(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') x = (uint32_t)(h - 'A' + 10);
                        else { JSHG_FAIL(s->p + i, JSHG_ERR_SYNTAX); return; }
                        lo = (lo << 4) | x;
                    }
                    if (lo < 0xDC00 || lo > 0xDFFF)
                        { JSHG_FAIL(s->p, JSHG_ERR_UTF8); return; }
                    s->p += 11;
                    continue;
                }
                if (cp >= 0xDC00 && cp <= 0xDFFF)
                    { JSHG_FAIL(s->p, JSHG_ERR_UTF8); return; }
                break;
            }
            default:
                JSHG_FAIL(s->p, JSHG_ERR_SYNTAX);
                return;
            }
#endif
            s->p += (*s->p == 'u') ? 5 : 1;
            continue;
        }
#if JSHG_VALIDATE
        if (c < 0x20) JSHG_FAIL(s->p, JSHG_ERR_SYNTAX);
        if (c >= 0x80) {
            int      extra;
            uint32_t cp;
            if      (c >= 0xC2 && c <= 0xDF) { extra = 1; cp = c & 0x1Fu; }
            else if (c >= 0xE0 && c <= 0xEF) { extra = 2; cp = c & 0x0Fu; }
            else if (c >= 0xF0 && c <= 0xF4) { extra = 3; cp = c & 0x07u; }
            else { JSHG_FAIL(s->p, JSHG_ERR_UTF8); return; }
            if (s->p + extra >= s->end) JSHG_FAIL(s->p, JSHG_ERR_UTF8);
            for (int i = 1; i <= extra; i++) {
                unsigned char cc = (unsigned char)s->p[i];
                if ((cc & 0xC0) != 0x80) JSHG_FAIL(s->p, JSHG_ERR_UTF8);
                cp = (cp << 6) | (cc & 0x3Fu);
            }
            if ((extra == 2 && cp < 0x800) || (extra == 3 && cp < 0x10000) ||
                (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF)
                JSHG_FAIL(s->p, JSHG_ERR_UTF8);
            s->p += extra + 1;
            continue;
        }
#endif
        s->p++;
    }
}

static void scan_number(Scan *s)
{
    if (s->p < s->end && *s->p == '-') s->p++;
#if JSHG_VALIDATE
    if (s->p >= s->end) JSHG_FAIL(s->p, JSHG_ERR_SYNTAX);
    if (*s->p == '0') {
        s->p++;
    } else {
        if (*s->p < '1' || *s->p > '9') JSHG_FAIL(s->p, JSHG_ERR_SYNTAX);
        while (s->p < s->end && *s->p >= '0' && *s->p <= '9') s->p++;
    }
    if (s->p < s->end && *s->p == '.') {
        s->p++;
        if (s->p >= s->end || *s->p < '0' || *s->p > '9')
            JSHG_FAIL(s->p, JSHG_ERR_SYNTAX);
        while (s->p < s->end && *s->p >= '0' && *s->p <= '9') s->p++;
    }
    if (s->p < s->end && (*s->p == 'e' || *s->p == 'E')) {
        s->p++;
        if (s->p < s->end && (*s->p == '+' || *s->p == '-')) s->p++;
        if (s->p >= s->end || *s->p < '0' || *s->p > '9')
            JSHG_FAIL(s->p, JSHG_ERR_SYNTAX);
        while (s->p < s->end && *s->p >= '0' && *s->p <= '9') s->p++;
    }
#else
    while (s->p < s->end) {
        char c = *s->p;
        if ((c < '0' || c > '9') && c != '.' && c != 'e' && c != 'E' &&
            c != '+' && c != '-') break;
        s->p++;
    }
#endif
}

static void scan_literal(Scan *s, const char *lit, size_t n)
{
#if JSHG_VALIDATE
    if ((size_t)(s->end - s->p) < n || memcmp(s->p, lit, n) != 0)
        JSHG_FAIL(s->p, JSHG_ERR_SYNTAX);
#endif
    (void)lit;
    s->p += n;
}

static void scan_value(Scan *s)
{
    scan_ws(s);
    if (s->p >= s->end) { JSHG_FAIL(s->p, JSHG_ERR_SYNTAX); return; }

    switch (*s->p) {
    case '{':
    case '[': {
        char close = *s->p == '{' ? '}' : ']';
        int  obj   = *s->p == '{';
        if (++s->depth > JSHG_MAX_DEPTH) { JSHG_FAIL(s->p, JSHG_ERR_DEPTH); return; }
        s->p++;

        // Reserve this container's slot before descending, so the counts come
        // out in the order the parser will ask for them.
        if (s->n == s->cap) { JSHG_FAIL(s->p, JSHG_ERR_SPACE); return; }
        uint32_t slot = s->n++;
        uint32_t len  = 0;

        scan_ws(s);
        if (s->p < s->end && *s->p == close) {
            s->p++;
        } else {
            for (;;) {
                scan_ws(s);
                if (obj) {
                    scan_string(s);
                    scan_ws(s);
                    if (s->p >= s->end || *s->p != ':')
                        { JSHG_FAIL(s->p, JSHG_ERR_SYNTAX); return; }
                    s->p++;
                }
                scan_value(s);
                len++;
                scan_ws(s);
                if (s->p < s->end && *s->p == ',') { s->p++; continue; }
                if (s->p >= s->end || *s->p != close)
                    { JSHG_FAIL(s->p, JSHG_ERR_SYNTAX); return; }
                s->p++;
                break;
            }
        }
        s->out[slot] = len;
        s->depth--;
        return;
    }
    case '"': scan_string(s);                return;
    case 't': scan_literal(s, "true", 4);    return;
    case 'f': scan_literal(s, "false", 5);   return;
    case 'n': scan_literal(s, "null", 4);    return;
    default:  scan_number(s);                return;
    }
}

void jshg_dec_init(JshgDec *d, char *buf, size_t n,
                   JshgArena *perm, JshgArena *scratch)
{
    *d = (JshgDec){
        .p = buf, .end = buf + n, .base = buf, .perm = perm, .scratch = scratch,
    };

    // A container needs at least two bytes, so this bound cannot be exceeded.
    uint32_t cap = (uint32_t)(n / 2 + 1);
    Scan s = {
        .p = buf, .end = buf + n, .base = buf,
        .out = JSHG_NEW(scratch, uint32_t, cap), .cap = cap,
    };
    scan_value(&s);
    scan_ws(&s);
#if JSHG_VALIDATE
    if (s.p != s.end) JSHG_FAIL(s.p, JSHG_ERR_SYNTAX);
#endif

    d->counts  = s.out;
    d->count_n = s.n;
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
        else { JSHG_FAIL(p, JSHG_ERR_SYNTAX); return 0; }
        v = (v << 4) | x;
    }
    (void)d;
    return v;
}

JshgStr jshg_str(JshgDec *d)
{
    jshg_ws(d);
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
        if (r >= d->end) { JSHG_FAIL(r, JSHG_ERR_SYNTAX); return (JshgStr){0}; }
        if (*r == '"') break;

        r++; // past the backslash
        if (r >= d->end) { JSHG_FAIL(r, JSHG_ERR_SYNTAX); return (JshgStr){0}; }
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
            if (r + 4 > d->end) { JSHG_FAIL(r, JSHG_ERR_SYNTAX); return (JshgStr){0}; }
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

int64_t jshg_i64(JshgDec *d)
{
    jshg_ws(d);
    int neg = 0;
    if (d->p < d->end && *d->p == '-') { neg = 1; d->p++; }
#if JSHG_VALIDATE
    if (d->p >= d->end || *d->p < '0' || *d->p > '9')
        JSHG_FAIL(d->p, JSHG_ERR_TYPE);
#endif
    uint64_t u = 0;
    while (d->p < d->end && *d->p >= '0' && *d->p <= '9')
        u = u * 10 + (uint64_t)(*d->p++ - '0');
    return neg ? -(int64_t)u : (int64_t)u;
}

uint64_t jshg_u64(JshgDec *d)
{
    jshg_ws(d);
#if JSHG_VALIDATE
    if (d->p >= d->end || *d->p < '0' || *d->p > '9')
        JSHG_FAIL(d->p, JSHG_ERR_TYPE);
#endif
    uint64_t u = 0;
    while (d->p < d->end && *d->p >= '0' && *d->p <= '9')
        u = u * 10 + (uint64_t)(*d->p++ - '0');
    return u;
}

double jshg_f64(JshgDec *d)
{
    jshg_ws(d);
    const char *start = d->p;

    int neg = 0;
    if (d->p < d->end && *d->p == '-') { neg = 1; d->p++; }

    double mant = 0;
    int    digits = 0;
    while (d->p < d->end && *d->p >= '0' && *d->p <= '9') {
        mant = mant * 10 + (*d->p++ - '0');
        digits++;
    }
    int exp = 0;
    if (d->p < d->end && *d->p == '.') {
        d->p++;
        while (d->p < d->end && *d->p >= '0' && *d->p <= '9') {
            mant = mant * 10 + (*d->p++ - '0');
            exp--;
            digits++;
        }
    }
#if JSHG_VALIDATE
    if (digits == 0) JSHG_FAIL(start, JSHG_ERR_TYPE);
#endif
    (void)start;
    (void)digits;
    if (d->p < d->end && (*d->p == 'e' || *d->p == 'E')) {
        d->p++;
        int esign = 1;
        if (d->p < d->end && (*d->p == '+' || *d->p == '-'))
            esign = (*d->p++ == '-') ? -1 : 1;
        int e = 0;
        while (d->p < d->end && *d->p >= '0' && *d->p <= '9')
            e = e * 10 + (*d->p++ - '0');
        exp += esign * e;
    }

    // Scale by repeated squaring. Exact for the magnitudes schemas carry and
    // within an ulp elsewhere; a schema needing bit-exact round-tripping of
    // arbitrary decimals should be carrying a string.
    double scale = 1, base = exp < 0 ? 0.1 : 10.0;
    for (int e = exp < 0 ? -exp : exp; e; e >>= 1) {
        if (e & 1) scale *= base;
        base *= base;
    }
    double v = mant * scale;
    return neg ? -v : v;
}

int jshg_bool(JshgDec *d)
{
    jshg_ws(d);
    if (d->end - d->p >= 4 && memcmp(d->p, "true", 4) == 0) { d->p += 4; return 1; }
#if JSHG_VALIDATE
    if (d->end - d->p < 5 || memcmp(d->p, "false", 5) != 0)
        JSHG_FAIL(d->p, JSHG_ERR_TYPE);
#endif
    d->p += 5;
    return 0;
}

void jshg_null(JshgDec *d)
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
void jshg_skip(JshgDec *d)
{
    jshg_ws(d);
    if (d->p >= d->end) { JSHG_FAIL(d->p, JSHG_ERR_SYNTAX); return; }

    switch (*d->p) {
    case '{':
    case '[': {
        char     close = *d->p == '{' ? '}' : ']';
        int      obj   = *d->p == '{';
        uint32_t n     = jshg_count(d);
        d->p++;
        for (uint32_t i = 0; i < n; i++) {
            jshg_ws(d);
            if (obj) { skip_string(d); jshg_ws(d); jshg_byte(d, ':'); }
            jshg_skip(d);
            jshg_ws(d);
            if (i + 1 < n) jshg_byte(d, ',');
        }
        jshg_ws(d);
        jshg_byte(d, close);
        return;
    }
    case '"': skip_string(d); return;
    case 't': d->p += 4; return;
    case 'f': d->p += 5; return;
    case 'n': d->p += 4; return;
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

JshgStr jshg_key(JshgDec *d)
{
    jshg_ws(d);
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

// Saves and restores both the cursor and the count position, so a peek is
// invisible to the walk that follows it.
typedef struct { char *p; uint32_t count_at; } JshgMark;

static JshgMark mark(JshgDec *d)   { return (JshgMark){d->p, d->count_at}; }
static void release(JshgDec *d, JshgMark m)
{
    d->p = m.p;
    d->count_at = m.count_at;
}

JshgStr jshg_peek_tag(JshgDec *d, const char *key, uint32_t key_n)
{
    JshgMark m = mark(d);
    JshgStr  found = {0};

    jshg_ws(d);
    if (d->p >= d->end || *d->p != '{') { release(d, m); return found; }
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
    release(d, m);
    return found;
}

uint64_t jshg_peek_keys(JshgDec *d, const char *const *keys,
                        const uint32_t *lens, uint32_t n_keys)
{
    JshgMark m = mark(d);
    uint64_t seen = 0;

    jshg_ws(d);
    if (d->p >= d->end || *d->p != '{') { release(d, m); return 0; }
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
        if (i + 1 < n) jshg_byte(d, ',');
    }
    release(d, m);
    return seen;
}

JshgRaw jshg_raw(JshgDec *d)
{
    jshg_ws(d);
    const char *start = d->p;
    jshg_skip(d);
    return (JshgRaw){start, (uint32_t)(d->p - start)};
}

// --- base64 ------------------------------------------------------------------

JshgBytes jshg_bytes(JshgDec *d)
{
    jshg_ws(d);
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

void jshg_enc_chars(JshgEnc *e, const char *s, size_t n)
{
    jshg_putc(e, '"');
    size_t run = 0;
    for (size_t i = 0; i < n; i++) {
        if (!esc_table[(unsigned char)s[i]]) { run++; continue; }
        if (run) { jshg_put(e, s + i - run, run); run = 0; }
        char c = s[i];
        switch (c) {
        case '"':  jshg_put(e, "\\\"", 2); break;
        case '\\': jshg_put(e, "\\\\", 2); break;
        case '\b': jshg_put(e, "\\b", 2);  break;
        case '\f': jshg_put(e, "\\f", 2);  break;
        case '\n': jshg_put(e, "\\n", 2);  break;
        case '\r': jshg_put(e, "\\r", 2);  break;
        case '\t': jshg_put(e, "\\t", 2);  break;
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

void jshg_enc_str(JshgEnc *e, JshgStr s) { jshg_enc_chars(e, s.p, s.n); }

void jshg_enc_u64(JshgEnc *e, uint64_t v)
{
    char  tmp[20];
    char *end = tmp + sizeof tmp, *p = end;
    do { *--p = (char)('0' + v % 10); v /= 10; } while (v);
    jshg_put(e, p, (size_t)(end - p));
}

void jshg_enc_i64(JshgEnc *e, int64_t v)
{
    if (v < 0) { jshg_putc(e, '-'); jshg_enc_u64(e, -(uint64_t)v); }
    else       { jshg_enc_u64(e, (uint64_t)v); }
}

void jshg_enc_f64(JshgEnc *e, double v)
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
    while (a >= 10) { a /= 10; exp++; }
    while (a > 0 && a < 1) { a *= 10; exp--; }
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

void jshg_enc_bytes(JshgEnc *e, JshgBytes b)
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

void jshg_enc_raw(JshgEnc *e, JshgRaw r)
{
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
        if (c == '"') { in_string = 1; jshg_putc(e, c); continue; }
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') continue;
        jshg_putc(e, c);
    }
}
