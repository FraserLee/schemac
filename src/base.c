#include "base.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// --- arena -------------------------------------------------------------------

Arena arena_new(size_t cap)
{
    char *mem = malloc(cap);
    if (!mem) die("arena_new: out of memory reserving %zu bytes", cap);
    return (Arena){mem, mem + cap};
}

void *arena_alloc(Arena *a, ptrdiff_t size, ptrdiff_t align, ptrdiff_t count)
{
    ptrdiff_t pad = -(uintptr_t)a->beg & (align - 1);
    if (count > (a->end - a->beg - pad) / size)
        die("arena exhausted: wanted %td bytes, %td left",
            size * count, a->end - a->beg);
    char *p = a->beg + pad;
    a->beg += pad + size * count;
    memset(p, 0, size * count);
    return p;
}

// --- strings -----------------------------------------------------------------

Str str_from(const char *cstr)
{
    return (Str){(char *)cstr, cstr ? (ptrdiff_t)strlen(cstr) : 0};
}

bool str_eq(Str a, Str b)
{
    return a.n == b.n && (a.n == 0 || memcmp(a.p, b.p, (size_t)a.n) == 0);
}

Str str_cut(Str s, ptrdiff_t from)
{
    if (from >= s.n) return (Str){s.p + s.n, 0};
    return (Str){s.p + from, s.n - from};
}

Str str_cat(Arena *a, Str x, Str y)
{
    char *p = New(a, char, x.n + y.n);
    if (x.n) memcpy(p, x.p, (size_t)x.n);
    if (y.n) memcpy(p + x.n, y.p, (size_t)y.n);
    return (Str){p, x.n + y.n};
}

// FNV-1a. Used for structural dedup of subschemas, not for anything adversarial.
uint64_t str_hash(Str s)
{
    uint64_t h = 0xcbf29ce484222325u;
    for (ptrdiff_t i = 0; i < s.n; i++) {
        h ^= (uint8_t)s.p[i];
        h *= 0x100000001b3u;
    }
    return h;
}

// --- C identifiers -----------------------------------------------------------

bool is_c_keyword(Str s)
{
    static const char *kw[] = {
        // C23.
        "alignas", "alignof", "auto", "bool", "break", "case", "char", "const",
        "constexpr", "continue", "default", "do", "double", "else", "enum",
        "extern", "false", "float", "for", "goto", "if", "inline", "int",
        "long", "nullptr", "register", "restrict", "return", "short", "signed",
        "sizeof", "static", "static_assert", "struct", "switch", "thread_local",
        "true", "typedef", "typeof", "typeof_unqual", "union", "unsigned",
        "void", "volatile", "while",
        // C++ as well: the header is declared extern "C" and so has to parse
        // as C++, where these are keywords too. Through C++20, because the
        // generated headers are built at both C++17 and C++20 -- `requires` is
        // an ordinary property name in plenty of schemas and a keyword in one
        // of those, and suffixing it in the other costs nothing.
        "and", "and_eq", "asm", "bitand", "bitor", "catch", "char16_t",
        "char32_t", "char8_t", "class", "co_await", "co_return", "co_yield",
        "compl", "concept", "const_cast", "consteval", "constinit", "decltype",
        "delete", "dynamic_cast", "explicit", "export", "friend", "mutable",
        "namespace", "new", "noexcept", "not", "not_eq", "operator", "or",
        "or_eq", "private", "protected", "public", "reinterpret_cast",
        "requires", "static_cast", "template", "this", "throw", "try",
        "typeid", "typename", "using", "virtual", "wchar_t", "xor", "xor_eq",
    };
    for (size_t i = 0; i < sizeof kw / sizeof *kw; i++)
        if (str_eq(s, str_from(kw[i]))) return true;
    return false;
}

bool same_ident(Str a, Str b)
{
    ptrdiff_t i = 0, j = 0;
    while (1) {
        while (i < a.n && a.p[i] == '_') i++;
        while (j < b.n && b.p[j] == '_') j++;
        if (i == a.n || j == b.n) return i == a.n && j == b.n;
        char x = a.p[i], y = b.p[j];
        if (x >= 'A' && x <= 'Z') x = (char)(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = (char)(y - 'A' + 'a');
        if (x != y) return false;
        i++;
        j++;
    }
}

// --- builder -----------------------------------------------------------------

enum { BLK_CAP = 4080 };

struct Blk {
    Blk      *next;
    ptrdiff_t len;
    char      buf[BLK_CAP];
};

Sb sb_new(Arena *a)
{
    Sb b = {.a = a};
    b.head = b.tail = New(a, Blk, 1);
    return b;
}

void sb_str(Sb *b, Str s)
{
    while (s.n > 0) {
        if (b->tail->len == BLK_CAP) {
            Blk *blk = New(b->a, Blk, 1);
            b->tail->next = blk;
            b->tail = blk;
        }
        ptrdiff_t room = BLK_CAP - b->tail->len;
        ptrdiff_t take = s.n < room ? s.n : room;
        memcpy(b->tail->buf + b->tail->len, s.p, (size_t)take);
        b->tail->len += take;
        b->len += take;
        s = str_cut(s, take);
    }
}

void sb_cstr(Sb *b, const char *s) { sb_str(b, str_from(s)); }
void sb_ch(Sb *b, char c)          { sb_str(b, (Str){&c, 1}); }

void sb_i64(Sb *b, int64_t v)
{
    char  tmp[24];
    char *end = tmp + sizeof tmp;
    char *p   = end;
    // Negate into unsigned so INT64_MIN has no special case.
    uint64_t u = v < 0 ? -(uint64_t)v : (uint64_t)v;
    do { *--p = (char)('0' + u % 10); u /= 10; } while (u);
    if (v < 0) *--p = '-';
    sb_str(b, (Str){p, end - p});
}

void sb_f64(Sb *b, double v)
{
    char tmp[32];
    int  n = snprintf(tmp, sizeof tmp, "%.17g", v);
    sb_str(b, (Str){tmp, n});
}

// Schema text reaching a generated literal is still code to the C tokenizer: a
// quote or a backslash ends the literal, a newline ends the line. Octal is
// fixed width where hex is not -- "\x41" "B" is a letter and a letter, "\x41B"
// one character -- so a byte without a short escape takes three digits and can
// never swallow the one after it. Escaping both quotes keeps the result good
// inside '...' as well, where a stray byte would otherwise be a multi-character
// literal the compiler only warns about.
static void sb_escaped(Sb *b, Str s)
{
    for (ptrdiff_t i = 0; i < s.n; i++) {
        unsigned char c = (unsigned char)s.p[i];
        switch (c) {
        case '"':  sb_cstr(b, "\\\"");  continue;
        case '\'': sb_cstr(b, "\\'");   continue;
        case '\\': sb_cstr(b, "\\\\");  continue;
        case '\n': sb_cstr(b, "\\n");   continue;
        case '\r': sb_cstr(b, "\\r");   continue;
        case '\t': sb_cstr(b, "\\t");   continue;
        }
        if (c >= 0x20 && c < 0x7f) { sb_ch(b, (char)c); continue; }
        sb_ch(b, '\\');
        sb_ch(b, (char)('0' + (c >> 6)));
        sb_ch(b, (char)('0' + ((c >> 3) & 7)));
        sb_ch(b, (char)('0' + (c & 7)));
    }
}

void sb_fmt(Sb *b, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    for (const char *p = fmt; *p; p++) {
        if (*p != '%') { sb_ch(b, *p); continue; }
        switch (*++p) {
        case 's': sb_cstr(b, va_arg(ap, const char *));      break;
        case 'S': sb_str(b, va_arg(ap, Str));                break;
        case 'Q': sb_escaped(b, va_arg(ap, Str));            break;
        case 'd': sb_i64(b, va_arg(ap, int));                break;
        case 'l': sb_i64(b, va_arg(ap, int64_t));            break;
        case 'f': sb_f64(b, va_arg(ap, double));             break;
        case 'c': sb_ch(b, (char)va_arg(ap, int));           break;
        case '%': sb_ch(b, '%');                             break;
        default:  die("sb_fmt: bad verb %%%c", *p);
        }
    }
    va_end(ap);
}

Str sb_done(Sb *b, Arena *a)
{
    char *p = New(a, char, b->len + 1);
    ptrdiff_t at = 0;
    for (Blk *blk = b->head; blk; blk = blk->next) {
        memcpy(p + at, blk->buf, (size_t)blk->len);
        at += blk->len;
    }
    p[at] = 0;
    return (Str){p, at};
}

// --- files -------------------------------------------------------------------

Str read_file(Arena *a, const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) die("cannot open %s", path);
    if (fseek(f, 0, SEEK_END) != 0) die("cannot seek %s", path);
    long size = ftell(f);
    if (size < 0) die("cannot size %s", path);
    rewind(f);

    char *buf = New(a, char, (ptrdiff_t)size + 1);
    if (size && fread(buf, 1, (size_t)size, f) != (size_t)size)
        die("short read on %s", path);
    fclose(f);
    buf[size] = 0;
    return (Str){buf, (ptrdiff_t)size};
}

// --- diagnostics -------------------------------------------------------------

void warn(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("schemac: warning: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

[[noreturn]] void die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("schemac: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(1);
}
