// Align trailing // comments that sit on nearby lines of the same indentation.
#include "emit.h"

// Group members may be one uncommented line apart. Alignment may add at most SPREAD
// spaces to any line, and must keep every aligned line within WIDTH columns.
enum { SPREAD = 24, WIDTH = 80 };

typedef struct {
    Str       s;      // without its newline
    ptrdiff_t indent;
    ptrdiff_t code;   // end of the code, before the spaces that precede the comment
    ptrdiff_t at;     // start of a trailing comment, or -1
    ptrdiff_t col;    // column to move it to, or -1 to leave the line alone
} Line;

// Where a // comment starts, skipping literals and /* */ blocks, which may span lines.
static ptrdiff_t comment_at(Str s, bool *block)
{
    char q = 0;
    for (ptrdiff_t i = 0; i < s.n; i++) {
        char c = s.p[i], d = i + 1 < s.n ? s.p[i + 1] : 0;
        if (*block) {
            if (c == '*' && d == '/') *block = false, i++;
        } else if (q) {
            if (c == '\\') i++;
            else if (c == q) q = 0;
        } else if (c == '"' || c == '\'') {
            q = c;
        } else if (c == '/' && d == '*') {
            *block = true, i++;
        } else if (c == '/' && d == '/') {
            return i;
        }
    }
    return -1;
}

static void align(Line *l, ptrdiff_t from, ptrdiff_t to, ptrdiff_t col)
{
    if (from == to) return; // a lone comment stays where it is
    for (ptrdiff_t i = from; i <= to; i++)
        if (l[i].at >= 0) l[i].col = col;
}

Str align_comments(Arena *a, Str text)
{
    ptrdiff_t n = 0;
    for (ptrdiff_t i = 0; i < text.n; i++) n += text.p[i] == '\n';
    Line *l = New(a, Line, n + 1);

    bool block = false;
    char *p = text.p, *end = text.p + text.n;
    for (ptrdiff_t i = 0; i <= n; i++) {
        char *e = p;
        while (e < end && *e != '\n') e++;
        Line *x = &l[i];
        *x = (Line){.s = {p, e - p}, .at = -1, .col = -1};
        while (x->indent < x->s.n && x->s.p[x->indent] == ' ') x->indent++;
        ptrdiff_t at = comment_at(x->s, &block);
        if (at > x->indent) {
            x->at = x->code = at;
            while (x->s.p[x->code - 1] == ' ') x->code--;
        }
        p = e + 1;
    }

    // Grow each group greedily; a line that would break the limits starts the next.
    ptrdiff_t first = -1, last = -1, lo = 0, hi = 0, tail = 0;
    for (ptrdiff_t i = 0; i <= n; i++) {
        Line *x = &l[i];
        if (x->at < 0) continue;
        ptrdiff_t nlo = x->code < lo ? x->code : lo, nhi = x->code > hi ? x->code : hi;
        ptrdiff_t ntail = x->s.n - x->at > tail ? x->s.n - x->at : tail;
        bool near = first >= 0 && i - last <= 2 && l[i - 1].s.n > 0 &&
                    x->indent == l[last].indent;
        if (near && nhi - nlo <= SPREAD && nhi + 1 + ntail <= WIDTH) {
            last = i, lo = nlo, hi = nhi, tail = ntail;
            continue;
        }
        if (first >= 0) align(l, first, last, hi + 1);
        first = last = i, lo = hi = x->code, tail = x->s.n - x->at;
    }
    if (first >= 0) align(l, first, last, hi + 1);

    Sb b = sb_new(a);
    for (ptrdiff_t i = 0; i <= n; i++) {
        Line *x = &l[i];
        if (x->col < 0) {
            sb_str(&b, x->s);
        } else {
            sb_str(&b, (Str){x->s.p, x->code});
            for (ptrdiff_t c = x->code; c < x->col; c++) sb_ch(&b, ' ');
            sb_str(&b, str_cut(x->s, x->at));
        }
        if (i < n) sb_ch(&b, '\n');
    }
    return sb_done(&b, a);
}
