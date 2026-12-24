// Lay out file-scope function signatures once the header is assembled: renaming
// the runtime changes its line lengths, so only the final text knows them.
#include "emit.h"

#include <assert.h>
#include <string.h>

enum { COLS = 80, MAX_PARAMS = 64 };

typedef struct {
    Str       head;            // through the '('
    Str       tail;            // after the ')': ";", " {", or empty before a '{' line
    Str       par[MAX_PARAMS]; // whitespace collapsed
    int32_t   n;
    ptrdiff_t end;             // the newline ending the ')' line
} Sig;

static bool ident_ch(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

static ptrdiff_t eol(Str s, ptrdiff_t i)
{
    while (i < s.n && s.p[i] != '\n') i++;
    return i;
}

// Whether a block comment is still open after s[i..end). Literals end with the line.
static bool in_comment(Str s, ptrdiff_t i, ptrdiff_t end, bool open)
{
    for (; i < end; i++) {
        char c = s.p[i], d = i + 1 < end ? s.p[i + 1] : 0;
        if (open) {
            if (c == '*' && d == '/') open = false, i++;
        } else if (c == '/' && d == '/') {
            return false;
        } else if (c == '/' && d == '*') {
            open = true, i++;
        } else if (c == '"' || c == '\'') {
            for (i++; i < end && s.p[i] != c; i++) i += s.p[i] == '\\';
        }
    }
    return open;
}

// Append c, collapsing whitespace runs to one space and dropping leading ones.
static void squash(Sb *b, bool *gap, char c)
{
    if (c == ' ' || c == '\n') {
        *gap = b->len > 0;
        return;
    }
    if (*gap) sb_ch(b, ' ');
    *gap = false;
    sb_ch(b, c);
}

// Parse a function declaration or definition whose line starts at s[i]. Specifiers,
// attributes and API macros precede the name; anything unusual inside the
// parameters (comments, literals, directives) means this is not ours to touch.
static bool parse(Arena *a, Str s, ptrdiff_t i, Sig *g)
{
    if (!ident_ch(s.p[i]) && s.p[i] != '[') return false;
    ptrdiff_t at    = i;
    int32_t   words = 0;
    for (; at < s.n && s.p[at] != '('; at++) {
        char c = s.p[at];
        if (ident_ch(c)) words += at == i || !ident_ch(s.p[at - 1]);
        else if (!c || !strchr(" *[]", c)) return false;
    }
    ptrdiff_t name = at;
    while (name > i && s.p[name - 1] == ' ') name--;
    if (at == s.n || words < 2 || !ident_ch(s.p[name - 1])) return false;
    // Runtime declarations align names for placeholder lengths; renaming breaks it.
    Sb   p   = sb_new(a);
    bool gap = false;
    for (ptrdiff_t k = i; k < name; k++) squash(&p, &gap, s.p[k]);
    sb_ch(&p, '(');
    g->head = sb_done(&p, a);

    g->n = 0;
    p   = sb_new(a);
    gap = false;
    int depth = 0;
    for (at++;; at++) {
        if (at == s.n) return false;
        char c = s.p[at], d = at + 1 < s.n ? s.p[at + 1] : 0;
        if (c == '"' || c == '\'' || (c == '/' && (d == '/' || d == '*')))
            return false;
        if (c == '\n') {
            ptrdiff_t k = at + 1;
            while (k < s.n && s.p[k] == ' ') k++;
            if (k < s.n && s.p[k] == '#') return false;
        }
        if (depth == 0 && (c == ',' || c == ')')) {
            Str q = sb_done(&p, a);
            if (q.n || c == ',' || g->n) {
                assert(g->n < MAX_PARAMS);
                g->par[g->n++] = q;
            }
            if (c == ')') break;
            p   = sb_new(a);
            gap = false;
            continue;
        }
        squash(&p, &gap, c);
        depth += (c == '(' || c == '[') - (c == ')' || c == ']');
    }

    g->end  = eol(s, at);
    g->tail = (Str){s.p + at + 1, g->end - at - 1};
    if (str_eq(g->tail, S(";")) || str_eq(g->tail, S(" {"))) return true;
    return g->tail.n == 0 && g->end + 1 < s.n && s.p[g->end + 1] == '{';
}

static void params(Sb *b, Sig *g, const char *sep)
{
    for (int32_t k = 0; k < g->n; k++) {
        if (k) sb_cstr(b, sep);
        sb_str(b, g->par[k]);
    }
    sb_ch(b, ')');
    sb_str(b, g->tail);
}

// One line if it fits; else one parameter per line under the first, if those fit;
// else each parameter indented on its own line.
static void layout(Sb *b, Arena *a, Sig *g)
{
    ptrdiff_t one = g->head.n + 1 + g->tail.n, widest = 0;
    for (int32_t k = 0; k < g->n; k++) {
        one += g->par[k].n + 2 * (k > 0);
        ptrdiff_t w = g->par[k].n + 1 + (k == g->n - 1) * g->tail.n;
        if (w > widest) widest = w;
    }
    sb_str(b, g->head);
    if (one <= COLS || g->n == 0) {
        params(b, g, ", ");
    } else if (g->head.n + widest <= COLS) {
        Sb pad = sb_new(a);
        sb_cstr(&pad, ",\n");
        for (ptrdiff_t k = 0; k < g->head.n; k++) sb_ch(&pad, ' ');
        params(b, g, sb_done(&pad, a).p);
    } else {
        sb_cstr(b, "\n    ");
        params(b, g, ",\n    ");
    }
}

Str layout_signatures(Arena *a, Str s)
{
    Sb   b       = sb_new(a);
    bool comment = false, cont = false;
    for (ptrdiff_t i = 0; i < s.n;) {
        ptrdiff_t e = eol(s, i);
        Sig       g;
        if (!comment && !cont && e > i && parse(a, s, i, &g)) {
            layout(&b, a, &g);
            e = g.end;
        } else {
            sb_str(&b, (Str){s.p + i, e - i});
            comment = in_comment(s, i, e, comment);
            cont    = e > i && s.p[e - 1] == '\\';
        }
        if (e < s.n) sb_ch(&b, '\n');
        i = e + 1;
    }
    return sb_done(&b, a);
}
