#include "schemac.h"

#include <assert.h>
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

// Strip the extension and optional .schema suffix.
Str str_stem(Str path)
{
    ptrdiff_t cut = path.n;
    while (cut > 0 && path.p[cut - 1] != '/' && path.p[cut - 1] != ':') cut--;
    Str s = str_cut(path, cut);
    for (ptrdiff_t i = s.n; i-- > 0;)
        if (s.p[i] == '.') { s.n = i; break; }
    Str tail = S(".schema");
    if (s.n > tail.n && str_eq(str_cut(s, s.n - tail.n), tail)) s.n -= tail.n;
    return s;
}

bool str_starts(Str s, Str prefix)
{
    return s.n >= prefix.n && str_eq((Str){s.p, prefix.n}, prefix);
}

bool str_in(Str s, const char *const *list)
{
    while (*list && !str_eq(s, str_from(*list))) list++;
    return *list;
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
    static const char *const kw[] = {
        // C23.
        "alignas", "alignof", "auto", "bool", "break", "case", "char", "const",
        "constexpr", "continue", "default", "do", "double", "else", "enum",
        "extern", "false", "float", "for", "goto", "if", "inline", "int",
        "long", "nullptr", "register", "restrict", "return", "short", "signed",
        "sizeof", "static", "static_assert", "struct", "switch", "thread_local",
        "true", "typedef", "typeof", "typeof_unqual", "union", "unsigned",
        "void", "volatile", "while",
        // Include C++20 keywords for headers compiled as C++17 or C++20.
        "and", "and_eq", "asm", "bitand", "bitor", "catch", "char16_t",
        "char32_t", "char8_t", "class", "co_await", "co_return", "co_yield",
        "compl", "concept", "const_cast", "consteval", "constinit", "decltype",
        "delete", "dynamic_cast", "explicit", "export", "friend", "mutable",
        "namespace", "new", "noexcept", "not", "not_eq", "operator", "or",
        "or_eq", "private", "protected", "public", "reinterpret_cast",
        "requires", "static_cast", "template", "this", "throw", "try",
        "typeid", "typename", "using", "virtual", "wchar_t", "xor", "xor_eq",
        nullptr,
    };
    return str_in(s, kw);
}

// A # stands for digits and a last * for anything.
static bool fits(const char *pat, Str s)
{
    ptrdiff_t i = 0;
    for (; *pat && *pat != '*'; pat++) {
        if (i == s.n || (*pat == '#' ? s.p[i] < '0' || s.p[i] > '9' : s.p[i] != *pat))
            return false;
        i++;
        while (*pat == '#' && i < s.n && s.p[i] >= '0' && s.p[i] <= '9') i++;
    }
    return *pat || i == s.n;
}

bool is_c_macro(Str s)
{
    static const char *pats[] = {
        // float.h
        "DBL_*", "DEC#_*", "DECIMAL_DIG", "DEC_EVAL_METHOD", "DEC_INFINITY", "DEC_NAN",
        "FLT_*", "INFINITY", "LDBL_*", "NAN",
        // stddef.h and stdint.h
        "INT#_*", "INTMAX_*", "INTPTR_*", "INT_FAST#_*", "INT_LEAST#_*", "NULL",
        "PTRDIFF_*", "RSIZE_MAX", "SIG_ATOMIC_*", "SIZE_MAX", "SIZE_WIDTH", "UINT#_*",
        "UINTMAX_*", "UINTPTR_*", "UINT_FAST#_*", "UINT_LEAST#_*", "WCHAR_*", "WINT_*",
        // stdio.h
        "BUFSIZ", "EOF", "FILENAME_MAX", "FOPEN_MAX", "L_ctermid", "L_tmpnam", "P_tmpdir",
        "SEEK_CUR", "SEEK_DATA", "SEEK_END", "SEEK_HOLE", "SEEK_SET", "TMP_MAX", "stderr",
        "stdin", "stdout",
        // stdlib.h, and what POSIX and BSD add to it
        "BIG_ENDIAN", "BYTE_ORDER", "EXIT_FAILURE", "EXIT_SUCCESS", "LITTLE_ENDIAN",
        "MB_CUR_MAX", "PDP_ENDIAN", "RAND_MAX", "WCONTINUED", "WEXITED", "WNOHANG",
        "WNOWAIT", "WSTOPPED", "WUNTRACED",
        // predefined in GNU C
        "i386", "linux", "unix",
    };
    for (size_t i = 0; i < sizeof pats / sizeof *pats; i++)
        if (fits(pats[i], s)) return true;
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

Sb sb_new(Arena *a) { return (Sb){.a = a}; }

void sb_str(Sb *b, Str s)
{
    if (b->len + s.n > b->cap) {
        ptrdiff_t cap = b->cap ? 2 * b->cap : 64;
        while (cap < b->len + s.n) cap *= 2;
        char *p = New(b->a, char, cap);
        if (b->len) memcpy(p, b->p, (size_t)b->len);
        b->p   = p;
        b->cap = cap;
    }
    if (s.n) memcpy(b->p + b->len, s.p, (size_t)s.n);
    b->len += s.n;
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
    int  n = 0;
    for (int digits = 15; digits <= 17; digits++) {
        n = snprintf(tmp, sizeof tmp, "%.*g", digits, v);
        if (strtod(tmp, nullptr) == v) break;
    }
    sb_str(b, (Str){tmp, n});
}

// Escape schema text for C string and character literals. Use fixed-width octal escapes
// to avoid consuming subsequent digits.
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

static void sb_vfmt(Sb *b, const char *fmt, va_list ap)
{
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
}

void sb_fmt(Sb *b, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    sb_vfmt(b, fmt, ap);
    va_end(ap);
}

Str str_fmt(Arena *a, const char *fmt, ...)
{
    Sb      b = sb_new(a);
    va_list ap;
    va_start(ap, fmt);
    sb_vfmt(&b, fmt, ap);
    va_end(ap);
    return sb_done(&b, a);
}

Str sb_done(Sb *b, Arena *a)
{
    char *p = New(a, char, b->len + 1);
    if (b->len) memcpy(p, b->p, (size_t)b->len);
    return (Str){p, b->len};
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

// --- the documents -----------------------------------------------------------

// Chained rather than counted: no cap to run into.
typedef struct Doc Doc;
struct Doc {
    Doc        *prev;
    const char *path;
    Str         live, pristine;
};

static Doc    *last_doc;
static Arena  *arena; // for what is built here; any document's arena will do

void diag_document(Arena *a, const char *path, Str live, Str pristine)
{
    assert(live.n == pristine.n);
    Doc *d = New(a, Doc, 1);
    *d       = (Doc){last_doc, path, live, pristine};
    last_doc = d;
    arena    = a;
}

// --- tokens ------------------------------------------------------------------

static bool starts_value(char c)
{
    return c == '"' || c == '-' || (c >= '0' && c <= '9') ||
           c == 't' || c == 'f' || c == 'n' || c == '[' || c == '{';
}

// Measure token length; limit containers to the current line.
static ptrdiff_t token_len(Str t, ptrdiff_t i)
{
    char c = t.p[i];
    if (c == '"') {
        ptrdiff_t j = i + 1;
        while (j < t.n && t.p[j] != '"') {
            if (t.p[j] == '\\') j++; // whatever follows, it closes nothing
            j++;
        }
        return (j < t.n ? j + 1 : t.n) - i; // unterminated ends the text
    }
    if (c == '[' || c == '{') {
        // Brackets nest, so counting one kind reaches the right close.
        char    close = c == '[' ? ']' : '}';
        int32_t depth = 0;
        for (ptrdiff_t j = i; j < t.n && t.p[j] != '\n'; j++) {
            if (t.p[j] == '"')        j += token_len(t, j) - 1;
            else if (t.p[j] == c)     depth++;
            else if (t.p[j] == close && --depth == 0) return j + 1 - i;
        }
        return 1;
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
        ptrdiff_t j = i;
        while (j < t.n && (t.p[j] == '-' || t.p[j] == '+' || t.p[j] == '.' ||
                           t.p[j] == 'e' || t.p[j] == 'E' ||
                           (t.p[j] >= '0' && t.p[j] <= '9'))) j++;
        return j - i;
    }
    if (c == 't' || c == 'f' || c == 'n') {
        ptrdiff_t j = i;
        while (j < t.n && t.p[j] >= 'a' && t.p[j] <= 'z') j++;
        return j - i;
    }
    return 1; // a structural character stands alone
}

// --- the walk ----------------------------------------------------------------

typedef struct {
    Str     key;    // the member name, when the container is an object
    int32_t index;  // the element number, when it is an array
    bool    object;
} Frame;

typedef struct {
    Frame     stack[DEPTH_MAX];
    int32_t   depth;
    ptrdiff_t tok, tok_n; // the offending token, -1 if the text offered none
    bool      value_slot;
} Walk;

// Stop path traversal at the first malformed token.
static Walk walk_to(Str text, ptrdiff_t stop)
{
    Walk      w    = {.tok = -1};
    ptrdiff_t i    = 0, last = -1, last_n = 0;
    bool      want = true; // a value comes first, at the top level

    while (true) {
        while (i < text.n && (unsigned char)text.p[i] <= ' ') i++;
        if (i >= stop || i >= text.n) break;

        char c = text.p[i];
        if (c == '{' || c == '[') {
            assert(w.depth < DEPTH_MAX);
            w.stack[w.depth++] = (Frame){.object = c == '{'};
            want = c == '[';
            i++;
        } else if (c == '}' || c == ']') {
            if (w.depth == 0) break;
            w.depth--;
            want = false;
            i++;
        } else if (c == ',') {
            if (w.depth == 0) break;
            Frame *f = &w.stack[w.depth - 1];
            if (f->object) f->key = (Str){0}; // that member is behind us now
            else           f->index++;
            want = !f->object;
            i++;
        } else if (c == ':') {
            want = true;
            i++;
        } else {
            ptrdiff_t n = token_len(text, i);
            // Record object keys; otherwise retain the value as the caret target.
            if (c == '"' && !want && w.depth && w.stack[w.depth - 1].object)
                w.stack[w.depth - 1].key = (Str){text.p + i + 1, n - 2};
            else
                last = i, last_n = n;
            if (i + n > stop) { w.tok = i, w.tok_n = n; break; }
            want = false;
            i += n;
        }
    }
    w.value_slot = want;

    // A closing bracket after a number targets that number. Otherwise target the
    // current token or preceding value for punctuation.
    if (w.tok < 0) {
        bool after = last >= 0 && last + last_n == stop;
        bool bound = i < text.n && (text.p[i] == '}' || text.p[i] == ']');
        if (i < text.n && (starts_value(text.p[i]) || (bound && !after)))
            w.tok = i, w.tok_n = token_len(text, i);
        else
            w.tok = last, w.tok_n = last_n;
    }
    return w;
}

static Str pointer_of(const Walk *w)
{
    Sb b = sb_new(arena);
    sb_ch(&b, '#');
    for (int32_t i = 0; i < w->depth; i++) {
        Str k = w->stack[i].key;
        if (w->stack[i].object && k.n == 0) break; // the key is not read yet
        sb_ch(&b, '/');
        if (!w->stack[i].object) { sb_i64(&b, w->stack[i].index); continue; }
        for (ptrdiff_t j = 0; j < k.n; j++) // RFC 6901, so a key reads back
            if (k.p[j] == '~')      sb_cstr(&b, "~0");
            else if (k.p[j] == '/') sb_cstr(&b, "~1");
            else                    sb_ch(&b, k.p[j]);
    }
    return sb_done(&b, arena);
}

// The innermost member name, out past any array index.
static Str key_of(const Walk *w)
{
    for (int32_t i = w->depth - 1; i >= 0; i--)
        if (w->stack[i].object && w->stack[i].key.n) return w->stack[i].key;
    return (Str){0};
}

Where diag_at(const char *at)
{
    const Doc *d = last_doc;
    while (d && !(at >= d->live.p && at <= d->live.p + d->live.n)) d = d->prev;
    // Generated names and unpositioned warnings have no source location.
    if (!d) return (Where){0};

    Str       t   = d->pristine;
    Walk      w   = walk_to(t, at - d->live.p);
    ptrdiff_t tok = w.tok >= 0 ? w.tok : at - d->live.p;

    // Use the token's starting line, which may precede the error offset.
    ptrdiff_t bol = tok, eol = tok;
    while (bol > 0 && t.p[bol - 1] != '\n') bol--;
    while (eol < t.n && t.p[eol] != '\n') eol++;
    if (eol > bol && t.p[eol - 1] == '\r') eol--;

    int32_t line = 1;
    for (ptrdiff_t i = 0; i < bol; i++) line += t.p[i] == '\n';

    ptrdiff_t back = tok;
    while (back > 0 && (unsigned char)t.p[back - 1] <= ' ') back--;

    return (Where){
        .file       = str_from(d->path),
        .line       = line,
        .line_text  = (Str){t.p + bol, eol - bol},
        .span       = tok - bol,
        .span_n     = tok + w.tok_n > eol ? eol - tok : w.tok_n,
        .token      = (Str){t.p + tok, w.tok_n},
        .pointer    = pointer_of(&w),
        .key        = key_of(&w),
        .found      = tok < t.n ? t.p[tok] : 0,
        .before     = back > 0 ? t.p[back - 1] : 0,
        .is_value   = tok < t.n && w.tok_n && starts_value(t.p[tok]),
        .value_slot = w.value_slot,
    };
}

// --- reporting ---------------------------------------------------------------

Sb diag_msg(void)
{
    assert(arena); // no document read yet, so nothing can have failed in one
    return sb_new(arena);
}

Str diag_fmt(const char *fmt, ...)
{
    Sb      b = diag_msg();
    va_list ap;
    va_start(ap, fmt);
    sb_vfmt(&b, fmt, ap);
    va_end(ap);
    return sb_done(&b, arena);
}

enum { QUOTE = 78 }; // columns of the source line; a minified one is thousands

// Prefix warnings with "warning: "; errors have no prefix.
static void report(Where w, Str m, Str note, const char *kind)
{
    if (w.file.n == 0) { // an arena pointer: nowhere to place, so say it plain
        fprintf(stderr, "schemac: %s%.*s\n", kind, (int)m.n, m.p);
        return;
    }

    fprintf(stderr, "schemac: %.*s:%d:%td: %s%.*s\n", (int)w.file.n, w.file.p,
            w.line, w.span + 1, kind, (int)m.n, m.p);

    // Limit minified source lines to a window around the caret.
    Str       line = w.line_text;
    ptrdiff_t from = 0;
    if (line.n > QUOTE && w.span > QUOTE / 2) from = w.span - QUOTE / 2;
    ptrdiff_t to = from + QUOTE < line.n ? from + QUOTE : line.n;

    fputs("    ", stderr);
    if (from) fputs("...", stderr);
    fwrite(line.p + from, 1, (size_t)(to - from), stderr);
    if (to < line.n) fputs("...", stderr);
    fputc('\n', stderr);

    // Preserve tabs so caret alignment follows the display tab stops.
    fputs("    ", stderr);
    if (from) fputs("   ", stderr);
    for (ptrdiff_t i = from; i < w.span; i++)
        fputc(line.p[i] == '\t' ? '\t' : ' ', stderr);
    ptrdiff_t carets = w.span_n ? w.span_n : 1;
    if (w.span + carets > to) carets = to - w.span;
    if (carets < 1) carets = 1;
    for (ptrdiff_t i = 0; i < carets; i++) fputc('^', stderr);
    fputc('\n', stderr);

    if (w.pointer.n > 1)
        fprintf(stderr, "  in %.*s\n", (int)w.pointer.n, w.pointer.p);
    if (note.n)
        fprintf(stderr, "  note: %.*s\n", (int)note.n, note.p);
}

void diag_warn(const char *at, Str msg)
{
    report(diag_at(at), msg, (Str){0}, "warning: ");
}

[[noreturn]] void diag_fail(const char *at, Str msg, Str note)
{
    report(diag_at(at), msg, note, "");
    exit(1);
}

[[noreturn]] void diag_die(Where w, Sb *msg, Str note)
{
    report(w, sb_done(msg, arena), note, "");
    exit(1);
}

// --- suggestions -------------------------------------------------------------

// Two-row Levenshtein distance with a bounded name length.
static int32_t edit_distance(Str a, Str b)
{
    enum { LIMIT = 64 };
    if (a.n > LIMIT || b.n > LIMIT) return INT32_MAX;

    int32_t row[LIMIT + 1];
    for (ptrdiff_t j = 0; j <= b.n; j++) row[j] = (int32_t)j;

    for (ptrdiff_t i = 1; i <= a.n; i++) {
        int32_t diag = row[0];
        row[0] = (int32_t)i;
        for (ptrdiff_t j = 1; j <= b.n; j++) {
            int32_t was = row[j];
            int32_t sub = diag + (a.p[i - 1] != b.p[j - 1]);
            int32_t del = row[j] + 1, ins = row[j - 1] + 1;
            int32_t min = sub < del ? sub : del;
            row[j] = min < ins ? min : ins;
            diag   = was;
        }
    }
    return row[b.n];
}

Str diag_nearest(Str want, const Str *names, int32_t n)
{
    Str     best   = {0};
    int32_t best_d = INT32_MAX;
    for (int32_t i = 0; i < n; i++) {
        int32_t d = edit_distance(want, names[i]);
        if (d >= best_d) continue;
        best   = names[i];
        best_d = d;
    }
    // Suggest names within one third of the longer name length.
    ptrdiff_t len = want.n > best.n ? want.n : best.n;
    return best_d != INT32_MAX && best_d * 3 <= len ? best : (Str){0};
}
