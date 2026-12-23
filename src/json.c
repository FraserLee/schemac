#include "json.h"

#include <stdlib.h>
#include <string.h>

enum { MAX_DEPTH = 512 };

typedef struct {
    char       *p, *end;
    char       *base;                 // for reporting byte offsets
    const char *file;
    int         depth;
} P;

[[noreturn]] static void bad(P *s, const char *msg)
{
    die("%s:%td: %s", s->file, s->p - s->base, msg);
}

static void ws(P *s)
{
    while (s->p < s->end) {
        char c = *s->p;
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r') break;
        s->p++;
    }
}

static char peek(P *s)
{
    if (s->p >= s->end) bad(s, "unexpected end of input");
    return *s->p;
}

static void expect(P *s, char c)
{
    if (peek(s) != c)
        die("%s:%td: expected '%c', found '%c'", s->file, s->p - s->base, c, *s->p);
    s->p++;
}

// --- scalars -----------------------------------------------------------------

// Validates one UTF-8 sequence starting at *pp, advancing past it. Rejects
// overlongs, surrogates encoded as UTF-8, and anything above U+10FFFF, as
// RFC 8259 s8.1 requires of conforming text.
static void utf8_check(P *s, char **pp)
{
    uint8_t c = (uint8_t)**pp;
    int     n;
    uint32_t cp;
    if (c < 0x80)        { (*pp)++; return; }
    else if (c >= 0xC2 && c <= 0xDF) { n = 1; cp = c & 0x1F; }
    else if (c >= 0xE0 && c <= 0xEF) { n = 2; cp = c & 0x0F; }
    else if (c >= 0xF0 && c <= 0xF4) { n = 3; cp = c & 0x07; }
    else bad(s, "invalid UTF-8 lead byte");

    if (*pp + n >= s->end) bad(s, "truncated UTF-8 sequence");
    for (int i = 1; i <= n; i++) {
        uint8_t cc = (uint8_t)(*pp)[i];
        if ((cc & 0xC0) != 0x80) bad(s, "invalid UTF-8 continuation byte");
        cp = (cp << 6) | (cc & 0x3F);
    }
    if (n == 2 && cp < 0x800)   bad(s, "overlong UTF-8 sequence");
    if (n == 3 && cp < 0x10000) bad(s, "overlong UTF-8 sequence");
    if (cp >= 0xD800 && cp <= 0xDFFF) bad(s, "UTF-8 encoded surrogate");
    if (cp > 0x10FFFF) bad(s, "UTF-8 beyond U+10FFFF");
    *pp += n + 1;
}

static uint32_t hex4(P *s, char *p)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i];
        v <<= 4;
        if      (c >= '0' && c <= '9') v |= (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (uint32_t)(c - 'A' + 10);
        else bad(s, "bad \\u escape");
    }
    return v;
}

static char *utf8_put(char *w, uint32_t cp)
{
    if (cp < 0x80)        { *w++ = (char)cp; }
    else if (cp < 0x800)  { *w++ = (char)(0xC0 | (cp >> 6));
                            *w++ = (char)(0x80 | (cp & 0x3F)); }
    else if (cp < 0x10000){ *w++ = (char)(0xE0 | (cp >> 12));
                            *w++ = (char)(0x80 | ((cp >> 6) & 0x3F));
                            *w++ = (char)(0x80 | (cp & 0x3F)); }
    else                  { *w++ = (char)(0xF0 | (cp >> 18));
                            *w++ = (char)(0x80 | ((cp >> 12) & 0x3F));
                            *w++ = (char)(0x80 | ((cp >> 6) & 0x3F));
                            *w++ = (char)(0x80 | (cp & 0x3F)); }
    return w;
}

// Unescapes in place. Every escape shrinks: \n 2->1, \uXXXX 6->3 at most, and a
// surrogate pair 12->4. So the writer never overtakes the reader, and the NUL
// always fits where the closing quote was.
static Str parse_string(P *s)
{
    expect(s, '"');
    char *start = s->p;
    char *w = start, *r = start;
    for (;;) {
        if (r >= s->end) bad(s, "unterminated string");
        uint8_t c = (uint8_t)*r;
        if (c == '"') break;
        if (c < 0x20) bad(s, "unescaped control character in string");
        if (c != '\\') {
            char *was = r;
            s->p = r;
            utf8_check(s, &r);
            if (w != was) memmove(w, was, (size_t)(r - was));
            w += r - was;
            continue;
        }
        r++;
        if (r >= s->end) bad(s, "unterminated escape");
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
            if (r + 4 > s->end) { s->p = r; bad(s, "truncated \\u escape"); }
            s->p = r;
            uint32_t cp = hex4(s, r);
            r += 4;
            if (cp >= 0xD800 && cp <= 0xDBFF) {
                if (r + 6 > s->end || r[0] != '\\' || r[1] != 'u') {
                    s->p = r; bad(s, "high surrogate without low surrogate");
                }
                s->p = r + 2;
                uint32_t lo = hex4(s, r + 2);
                if (lo < 0xDC00 || lo > 0xDFFF) {
                    s->p = r + 2; bad(s, "invalid low surrogate");
                }
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                r += 6;
            } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                s->p = r; bad(s, "unpaired low surrogate");
            }
            w = utf8_put(w, cp);
            break;
        }
        default: s->p = r - 1; bad(s, "unknown escape");
        }
    }
    s->p = r + 1;                       // past the closing quote
    *w   = 0;                           // fits: w is at or before that quote
    return (Str){start, w - start};
}

// --- numbers -----------------------------------------------------------------

static void parse_number(P *s, Json *out)
{
    char *start = s->p;
    if (peek(s) == '-') s->p++;
    if (peek(s) == '0') {
        s->p++;
    } else {
        if (peek(s) < '1' || peek(s) > '9') bad(s, "invalid number");
        while (s->p < s->end && *s->p >= '0' && *s->p <= '9') s->p++;
    }
    bool is_int = true;
    if (s->p < s->end && *s->p == '.') {
        is_int = false;
        s->p++;
        if (s->p >= s->end || *s->p < '0' || *s->p > '9')
            bad(s, "digit required after decimal point");
        while (s->p < s->end && *s->p >= '0' && *s->p <= '9') s->p++;
    }
    if (s->p < s->end && (*s->p == 'e' || *s->p == 'E')) {
        is_int = false;
        s->p++;
        if (s->p < s->end && (*s->p == '+' || *s->p == '-')) s->p++;
        if (s->p >= s->end || *s->p < '0' || *s->p > '9')
            bad(s, "digit required in exponent");
        while (s->p < s->end && *s->p >= '0' && *s->p <= '9') s->p++;
    }

    out->kind   = JSON_NUM;
    out->is_int = is_int;
    // Exact for the integers schemas actually carry (error codes, bounds).
    if (is_int) {
        bool     neg = *start == '-';
        uint64_t u   = 0;
        for (char *q = start + neg; q < s->p; q++) u = u * 10 + (uint64_t)(*q - '0');
        out->num.i = neg ? -(int64_t)u : (int64_t)u;
        out->num.f = (double)out->num.i;
    } else {
        char tmp[348];
        ptrdiff_t n = s->p - start;
        if (n >= (ptrdiff_t)sizeof tmp) bad(s, "absurdly long number");
        memcpy(tmp, start, (size_t)n);
        tmp[n] = 0;
        out->num.f = strtod(tmp, nullptr);
        out->num.i = (int64_t)out->num.f;
    }
}

// --- skipping ----------------------------------------------------------------

// Advances past one value without writing anything, so that a region can be
// counted (or handed back verbatim) before it is parsed. Must not unescape:
// see DESIGN.md, raw regions are never parsed and parsed regions are never raw.
static void skip_value(P *s);

static void skip_string(P *s)
{
    expect(s, '"');
    for (;;) {
        if (s->p >= s->end) bad(s, "unterminated string");
        char c = *s->p;
        if (c == '"') { s->p++; return; }
        if (c == '\\') {
            s->p++;
            if (s->p >= s->end) bad(s, "unterminated escape");
            s->p += (*s->p == 'u') ? 5 : 1;
        } else {
            s->p++;
        }
    }
}

static void skip_value(P *s)
{
    ws(s);
    switch (peek(s)) {
    case '"': skip_string(s); return;
    case '{':
    case '[': {
        char open  = *s->p;
        char close = open == '{' ? '}' : ']';
        if (++s->depth > MAX_DEPTH) bad(s, "nesting too deep");
        s->p++;
        ws(s);
        if (peek(s) == close) { s->p++; s->depth--; return; }
        for (;;) {
            ws(s);
            if (open == '{') { skip_string(s); ws(s); expect(s, ':'); }
            skip_value(s);
            ws(s);
            if (peek(s) == ',') { s->p++; continue; }
            expect(s, close);
            s->depth--;
            return;
        }
    }
    default: {
        Json scratch;
        char c = peek(s);
        if (c == 't')      { if (s->end - s->p < 4 || memcmp(s->p, "true", 4))
                                bad(s, "invalid literal");
                             s->p += 4; }
        else if (c == 'f') { if (s->end - s->p < 5 || memcmp(s->p, "false", 5))
                                bad(s, "invalid literal");
                             s->p += 5; }
        else if (c == 'n') { if (s->end - s->p < 4 || memcmp(s->p, "null", 4))
                                bad(s, "invalid literal");
                             s->p += 4; }
        else parse_number(s, &scratch);
        return;
    }
    }
}

// Counts elements of the container starting at s->p without consuming it.
static int32_t count_elems(P *s, char open)
{
    P      save  = *s;
    char   close = open == '{' ? '}' : ']';
    int32_t n    = 0;
    s->p++;                           // past the opening bracket
    ws(s);
    if (peek(s) == close) { *s = save; return 0; }
    for (;;) {
        ws(s);
        if (open == '{') { skip_string(s); ws(s); expect(s, ':'); }
        skip_value(s);
        n++;
        ws(s);
        if (peek(s) == ',') { s->p++; continue; }
        expect(s, close);
        break;
    }
    *s = save;
    return n;
}

// --- values ------------------------------------------------------------------

static void parse_value(P *s, Arena *a, Json *out)
{
    ws(s);
    switch (peek(s)) {
    case '{': {
        if (++s->depth > MAX_DEPTH) bad(s, "nesting too deep");
        int32_t n = count_elems(s, '{');
        out->kind  = JSON_OBJ;
        out->obj.n = n;
        out->obj.k = New(a, Str, n ? n : 1);
        out->obj.v = New(a, Json, n ? n : 1);
        s->p++;
        for (int32_t i = 0; i < n; i++) {
            ws(s);
            out->obj.k[i] = parse_string(s);
            for (int32_t j = 0; j < i; j++)
                if (str_eq(out->obj.k[j], out->obj.k[i]))
                    bad(s, "duplicate object key");
            ws(s);
            expect(s, ':');
            parse_value(s, a, &out->obj.v[i]);
            ws(s);
            if (i + 1 < n) expect(s, ',');
        }
        ws(s);
        expect(s, '}');
        s->depth--;
        return;
    }
    case '[': {
        if (++s->depth > MAX_DEPTH) bad(s, "nesting too deep");
        int32_t n = count_elems(s, '[');
        out->kind  = JSON_ARR;
        out->arr.n = n;
        out->arr.v = New(a, Json, n ? n : 1);
        s->p++;
        for (int32_t i = 0; i < n; i++) {
            parse_value(s, a, &out->arr.v[i]);
            ws(s);
            if (i + 1 < n) expect(s, ',');
        }
        ws(s);
        expect(s, ']');
        s->depth--;
        return;
    }
    case '"':
        out->kind = JSON_STR;
        out->str  = parse_string(s);
        return;
    case 't':
        if (s->end - s->p < 4 || memcmp(s->p, "true", 4)) bad(s, "invalid literal");
        s->p += 4;
        out->kind = JSON_BOOL;
        out->boolean = true;
        return;
    case 'f':
        if (s->end - s->p < 5 || memcmp(s->p, "false", 5)) bad(s, "invalid literal");
        s->p += 5;
        out->kind = JSON_BOOL;
        out->boolean = false;
        return;
    case 'n':
        if (s->end - s->p < 4 || memcmp(s->p, "null", 4)) bad(s, "invalid literal");
        s->p += 4;
        out->kind = JSON_NULL;
        return;
    default:
        parse_number(s, out);
        return;
    }
}

Json *json_parse(Arena *a, Str text, const char *filename)
{
    P s = {.p = text.p, .end = text.p + text.n, .base = text.p, .file = filename};
    // RFC 8259 s8.1: a BOM is not permitted, but tolerating one on input is
    // universal practice and costs nothing.
    if (text.n >= 3 && memcmp(text.p, "\xEF\xBB\xBF", 3) == 0) s.p += 3;

    Json *root = New(a, Json, 1);
    parse_value(&s, a, root);
    ws(&s);
    if (s.p != s.end) bad(&s, "trailing content after top-level value");
    return root;
}

// --- queries -----------------------------------------------------------------

Json *json_get(const Json *v, Str key)
{
    if (!v || v->kind != JSON_OBJ) return nullptr;
    for (int32_t i = 0; i < v->obj.n; i++)
        if (str_eq(v->obj.k[i], key)) return &v->obj.v[i];
    return nullptr;
}

bool json_has(const Json *v, Str key) { return json_get(v, key) != nullptr; }

Str json_want_str(const Json *v, const char *what)
{
    if (!v || v->kind != JSON_STR) die("%s: expected a string", what);
    return v->str;
}

int64_t json_want_int(const Json *v, const char *what)
{
    if (!v || v->kind != JSON_NUM || !v->is_int) die("%s: expected an integer", what);
    return v->num.i;
}

// --- canonical ---------------------------------------------------------------

static void canon(Sb *b, const Json *v)
{
    switch (v->kind) {
    case JSON_NULL: sb_cstr(b, "null"); return;
    case JSON_BOOL: sb_cstr(b, v->boolean ? "true" : "false"); return;
    case JSON_NUM:
        if (v->is_int) sb_i64(b, v->num.i); else sb_f64(b, v->num.f);
        return;
    case JSON_STR:
        // Enough for dedup keys: the only ambiguity to avoid is a quote or
        // backslash inside the text colliding with the delimiters.
        sb_ch(b, '"');
        for (ptrdiff_t i = 0; i < v->str.n; i++) {
            char c = v->str.p[i];
            if (c == '"' || c == '\\') sb_ch(b, '\\');
            sb_ch(b, c);
        }
        sb_ch(b, '"');
        return;
    case JSON_ARR:
        sb_ch(b, '[');
        for (int32_t i = 0; i < v->arr.n; i++) {
            if (i) sb_ch(b, ',');
            canon(b, &v->arr.v[i]);
        }
        sb_ch(b, ']');
        return;
    case JSON_OBJ:
        sb_ch(b, '{');
        for (int32_t i = 0; i < v->obj.n; i++) {
            if (i) sb_ch(b, ',');
            sb_ch(b, '"');
            sb_str(b, v->obj.k[i]);
            sb_cstr(b, "\":");
            canon(b, &v->obj.v[i]);
        }
        sb_ch(b, '}');
        return;
    }
}

Str json_canonical(Arena *a, const Json *v)
{
    Sb b = sb_new(a);
    canon(&b, v);
    return sb_done(&b, a);
}
