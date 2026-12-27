// Pattern matching, compiled to C. A pattern becomes a deterministic automaton,
// built and minimised here and emitted as straight-line code, one label per state:
// a match is one pass over the subject, in time linear in its length and constant
// stack, whatever the pattern. One whose automaton is too large to emit runs as a
// simulation of its NFA, which is also one pass, but slower.
//
// Bytes, not characters. Literals compare byte for byte; `.` and character classes
// consume one whole UTF-8 code point, so no match can split a sequence or run past
// the end of the subject. Malformed UTF-8 satisfies no class. An astral character
// counts as one code point here where ECMA-262 without the `u` flag would see two
// surrogate code units, which shows only in `.` counting and in class bounds above
// U+FFFF. `.` excludes the four line terminators, and `^` and `$` are the ends of
// the subject: JSON Schema patterns carry no flags. `\p{...}` and `\u{...}`, which
// ECMA-262 reads only under the `u` flag, are read here too: a property is a class
// like any other, but for its hundreds of ranges, which become a table.
//
// `pattern` asks only whether a match exists; with no captures and no
// backreferences nothing can observe where it lands, so the strings a pattern
// accepts form a regular language and an automaton gives exactly the answers
// backtracking would. A lazy quantifier accepts the same strings as its greedy
// twin, so `?` is parsed and otherwise ignored.
#include "rx.h"
#include "ucd.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// --- syntax tree -------------------------------------------------------------

typedef struct Node Node;
typedef struct { uint32_t lo, hi; } Range;

enum { N_LIT = 1, N_CLASS, N_BOL, N_EOL, N_WORD, N_CAT, N_ALT, N_REP };

struct Node {
    uint8_t   kind;
    bool      neg;      // N_CLASS: the complement of its ranges. N_WORD: \B.
    bool      prop;     // the root: some class names a Unicode property
    Str       lit;      // N_LIT: UTF-8 text, matched whole
    Range    *ranges;   // N_CLASS: ascending and disjoint
    int32_t   nranges;
    Node    **kids;     // N_CAT, N_ALT
    int32_t   nkids;
    Node     *sub;      // N_REP
    int32_t   min, max; // N_REP: max < 0 is unbounded
};

// Past the first three a pattern is matched by simulating its NFA instead.
enum {
    NFA_LIMIT  = 10000,   // instructions, with every repetition written out
    DFA_WORK   = 1 << 22, // words of automaton states before minimising
    CODE_LIMIT = 1024,    // stretches of emitted code, a loop or a literal being one
    SIM_LIMIT  = 1 << 17, // the simulation's instructions, two bits each of stack
    REP_LIMIT  = 100000,  // {m,n} past this is a typo, not a pattern
    NEST_LIMIT = 64,      // the generator recurses over groups, so bound them
};

typedef struct {
    Arena      *a;
    const char *p, *end;
    const char *err;
    int32_t     depth;
    bool        prop; // a Unicode property was named
} P;

static bool bad(P *ps, const char *why)
{
    if (!ps->err) ps->err = why;
    return false;
}

static Node *fail(P *ps, const char *why)
{
    bad(ps, why);
    return NULL;
}

static Node *node(P *ps, int kind)
{
    Node *x = New(ps->a, Node, 1);
    x->kind = (uint8_t)kind;
    return x;
}

static bool more (P *ps) { return ps->p < ps->end; }
static char peek (P *ps) { return more(ps) ? *ps->p : 0; }
static bool eat  (P *ps, char c)
{
    if (more(ps) && *ps->p == c) { ps->p++; return true; }
    return false;
}

// --- UTF-8 -------------------------------------------------------------------

static bool pat_cp(P *ps, uint32_t *cp)
{
    const unsigned char *q = (const unsigned char *)ps->p;
    uint32_t c = q[0], len, least;
    if (c < 0x80)                { *cp = c; ps->p++; return true; }
    else if ((c & 0xE0) == 0xC0) { len = 2; least = 0x80;    c &= 0x1F; }
    else if ((c & 0xF0) == 0xE0) { len = 3; least = 0x800;   c &= 0x0F; }
    else if ((c & 0xF8) == 0xF0) { len = 4; least = 0x10000; c &= 0x07; }
    else return bad(ps, "the pattern is not valid UTF-8");

    if ((uint32_t)(ps->end - ps->p) < len) return bad(ps, "the pattern is not valid UTF-8");
    for (uint32_t i = 1; i < len; i++) {
        if ((q[i] & 0xC0) != 0x80) return bad(ps, "the pattern is not valid UTF-8");
        c = (c << 6) | (q[i] & 0x3F);
    }
    if (c < least || c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF))
        return bad(ps, "the pattern is not valid UTF-8");
    ps->p += len;
    *cp = c;
    return true;
}

static Str utf8_enc(Arena *a, uint32_t c)
{
    char     *q = New(a, char, 4);
    ptrdiff_t n = 0;
    if (c < 0x80) q[n++] = (char)c;
    else if (c < 0x800) {
        q[n++] = (char)(0xC0 | (c >> 6));
        q[n++] = (char)(0x80 | (c & 0x3F));
    } else if (c < 0x10000) {
        q[n++] = (char)(0xE0 | (c >> 12));
        q[n++] = (char)(0x80 | ((c >> 6) & 0x3F));
        q[n++] = (char)(0x80 | (c & 0x3F));
    } else {
        q[n++] = (char)(0xF0 | (c >> 18));
        q[n++] = (char)(0x80 | ((c >> 12) & 0x3F));
        q[n++] = (char)(0x80 | ((c >> 6) & 0x3F));
        q[n++] = (char)(0x80 | (c & 0x3F));
    }
    return (Str){q, n};
}

// --- character classes -------------------------------------------------------

// \s is ECMA-262's WhiteSpace and LineTerminator.
static const Range CLS_D[] = {{'0', '9'}};
static const Range CLS_W[] = {{'0', '9'}, {'A', 'Z'}, {'_', '_'}, {'a', 'z'}};
static const Range CLS_S[] = {
    {0x09, 0x0D},     {0x20, 0x20},     {0xA0, 0xA0},     {0x1680, 0x1680},
    {0x2000, 0x200A}, {0x2028, 0x2029}, {0x202F, 0x202F}, {0x205F, 0x205F},
    {0x3000, 0x3000}, {0xFEFF, 0xFEFF},
};
static const Range CLS_DOT[] = {{0x0A, 0x0A}, {0x0D, 0x0D}, {0x2028, 0x2029}};

static const Range *cls_escape(char c, int32_t *n)
{
    switch (c) {
    case 'd': case 'D': *n = 1;  return CLS_D;
    case 'w': case 'W': *n = 4;  return CLS_W;
    case 's': case 'S': *n = 10; return CLS_S;
    }
    *n = 0;
    return NULL;
}

typedef struct { Arena *a; Range *v; int32_t n, cap; } Set;

static Set set_new(Arena *a, int32_t cap) { return (Set){a, New(a, Range, cap), 0, cap}; }

static void set_add(Set *s, uint32_t lo, uint32_t hi)
{
    if (s->n == s->cap) {
        Range *v = New(s->a, Range, 2 * s->cap);
        memcpy(v, s->v, (size_t)s->n * sizeof *v);
        s->v    = v;
        s->cap *= 2;
    }
    s->v[s->n++] = (Range){lo, hi};
}

static int cmp_lo(const void *x, const void *y)
{
    uint32_t a = ((const Range *)x)->lo, b = ((const Range *)y)->lo;
    return (a > b) - (a < b);
}

// Ascending and disjoint, so a class emits as a short chain of comparisons.
static void set_norm(Set *s)
{
    qsort(s->v, (size_t)s->n, sizeof *s->v, cmp_lo);
    int32_t w = 0;
    for (int32_t i = 0; i < s->n; i++) {
        if (w && s->v[i].lo <= s->v[w - 1].hi + 1) {
            if (s->v[i].hi > s->v[w - 1].hi) s->v[w - 1].hi = s->v[i].hi;
        } else s->v[w++] = s->v[i];
    }
    s->n = w;
}

// A negated escape inside a class unions with its neighbours, so materialise it.
static void set_add_complement(Set *s, const Range *r, int32_t n)
{
    uint32_t at = 0;
    for (int32_t i = 0; i < n; i++) {
        if (r[i].lo > at) set_add(s, at, r[i].lo - 1);
        at = r[i].hi + 1;
    }
    if (at <= 0x10FFFF) set_add(s, at, 0x10FFFF);
}

// --- Unicode properties ------------------------------------------------------

static const UcdProp *prop_find(const UcdProp *v, size_t n, Str name)
{
    for (size_t i = 0; i < n; i++)
        for (const char *w = v[i].names;;) {
            size_t len = strcspn(w, " ");
            if (len == (size_t)name.n && !memcmp(w, name.p, len)) return &v[i];
            if (!w[len]) break;
            w += len + 1;
        }
    return NULL;
}
#define FIND(v, name) prop_find(v, sizeof v / sizeof *v, name)

// The properties of strings, which ECMA-262 allows only under the `v` flag.
static const UcdProp string_props[] = {
    {"Basic_Emoji Emoji_Keycap_Sequence RGI_Emoji RGI_Emoji_Flag_Sequence "
     "RGI_Emoji_Modifier_Sequence RGI_Emoji_Tag_Sequence RGI_Emoji_ZWJ_Sequence", 0, 0},
};

static bool bad_prop(P *ps, Str name, const char *why)
{
    Sb b = sb_new(ps->a);
    sb_fmt(&b, "\"%Q\" %s", name, why);
    return bad(ps, sb_done(&b, ps->a).p);
}

// Where in ucd_runs the code points of `name`, or of `name=value`, begin. Names
// match exactly, as ECMA-262 has it.
static bool prop_runs(P *ps, Str name, uint32_t *at)
{
    const UcdProp *p;
    const char    *eq = memchr(name.p, '=', (size_t)name.n);
    if (!eq) {
        if ((p = FIND(ucd_gc, name)) || (p = FIND(ucd_bin, name))) { *at = p->at; return true; }
        if (FIND(string_props, name))
            return bad_prop(ps, name, "is a property of strings, which needs the v flag");
        if (FIND(ucd_sc, name))
            return bad_prop(ps, name, "is a script, which is written \\p{Script=...}");
        return bad_prop(ps, name, "is not a Unicode property that patterns can use");
    }

    Str  value = str_cut(name, eq + 1 - name.p);
    name.n     = eq - name.p;
    bool ext   = str_eq(name, S("scx")) || str_eq(name, S("Script_Extensions"));
    if (str_eq(name, S("gc")) || str_eq(name, S("General_Category"))) {
        if (!(p = FIND(ucd_gc, value)))
            return bad_prop(ps, value, "is not a general category in Unicode " UCD_VERSION);
    } else if (ext || str_eq(name, S("sc")) || str_eq(name, S("Script"))) {
        if (!(p = FIND(ucd_sc, value)))
            return bad_prop(ps, value, "is not a script in Unicode " UCD_VERSION);
    } else return bad_prop(ps, name, "is not a Unicode property that takes a value");
    *at = ext ? p->ext : p->at;
    return true;
}

// The braces after a \p, or after a \P when neg: adds the code points they name.
static bool parse_prop(P *ps, bool neg, Set *s)
{
    char *beg = (char *)ps->p + 1;
    char *end = peek(ps) == '{' ? memchr(beg, '}', (size_t)(ps->end - beg)) : NULL;
    if (!end) return bad(ps, "\\p needs a property in braces, as in \\p{L}");
    ps->p    = end + 1;
    ps->prop = true;

    uint32_t at;
    if (!prop_runs(ps, (Str){beg, end - beg}, &at)) return false;
    const uint8_t *r  = &ucd_runs[at];
    bool           in = neg;
    for (uint32_t c = 0; c < 0x110000; in = !in) {
        uint32_t n = 0, shift = 0;
        do { n |= (*r & 0x7Fu) << shift; shift += 7; } while (*r++ & 0x80);
        if (in && n) set_add(s, c, c + n - 1);
        c += n;
    }
    return true;
}

// --- escapes -----------------------------------------------------------------

static bool hex_digits(P *ps, int32_t n, uint32_t *out)
{
    uint32_t v = 0;
    for (int32_t i = 0; i < n; i++) {
        if (!more(ps)) return false;
        char c = *ps->p++;
        if      (c >= '0' && c <= '9') v = v * 16 + (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f') v = v * 16 + (uint32_t)(c - 'a') + 10;
        else if (c >= 'A' && c <= 'F') v = v * 16 + (uint32_t)(c - 'A') + 10;
        else return false;
    }
    *out = v;
    return true;
}

static bool is_digit(char c) { return c >= '0' && c <= '9'; }
static bool is_alnum(char c)
{
    return is_digit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

// One escaped character, after the backslash. Class escapes are handled by the
// callers, which differ on what they mean.
static bool esc_cp(P *ps, uint32_t *cp)
{
    if (!more(ps)) return bad(ps, "the pattern ends in a backslash");
    char c = *ps->p++;
    switch (c) {
    case 'n': *cp = '\n'; return true;
    case 'r': *cp = '\r'; return true;
    case 't': *cp = '\t'; return true;
    case 'f': *cp = '\f'; return true;
    case 'v': *cp = 0x0B; return true;
    case '0':
        if (more(ps) && is_digit(*ps->p)) return bad(ps, "octal escapes are not supported");
        *cp = 0;
        return true;
    case 'x':
        if (!hex_digits(ps, 2, cp)) return bad(ps, "\\x needs two hex digits");
        return true;
    case 'c':
        if (!more(ps) || !((*ps->p | 32) >= 'a' && (*ps->p | 32) <= 'z'))
            return bad(ps, "\\c needs a letter");
        *cp = (uint32_t)(*ps->p++ & 31);
        return true;
    case 'u': {
        if (eat(ps, '{')) {
            uint32_t d;
            *cp = 0;
            do {
                if (!hex_digits(ps, 1, &d)) return bad(ps, "\\u{...} needs hex digits");
                *cp = *cp * 16 + d;
                if (*cp > 0x10FFFF) return bad(ps, "\\u{...} is past U+10FFFF");
            } while (!eat(ps, '}'));
            if (*cp >= 0xD800 && *cp <= 0xDFFF)
                return bad(ps, "a lone surrogate escape cannot be matched");
            return true;
        }
        if (!hex_digits(ps, 4, cp)) return bad(ps, "\\u needs four hex digits");
        if (*cp >= 0xD800 && *cp <= 0xDBFF) {
            const char *save = ps->p;
            uint32_t    lo;
            if (eat(ps, '\\') && eat(ps, 'u') && hex_digits(ps, 4, &lo) &&
                lo >= 0xDC00 && lo <= 0xDFFF) {
                *cp = 0x10000 + ((*cp - 0xD800) << 10) + (lo - 0xDC00);
                return true;
            }
            ps->p = save;
            return bad(ps, "a lone surrogate escape cannot be matched");
        }
        if (*cp >= 0xDC00 && *cp <= 0xDFFF)
            return bad(ps, "a lone surrogate escape cannot be matched");
        return true;
    }
    case 'k': return bad(ps, "named backreferences are not supported");
    }
    if (c >= '1' && c <= '9') return bad(ps, "backreferences are not supported");
    if (is_alnum(c) || (unsigned char)c >= 0x80) {
        Sb b = sb_new(ps->a);
        sb_fmt(&b, "\\%c is not a supported escape", c);
        return bad(ps, sb_done(&b, ps->a).p);
    }
    *cp = (unsigned char)c; // identity escape
    return true;
}

// A class member: 1 with its code point in *cp, 2 having added ranges itself.
static int class_item(P *ps, Set *s, uint32_t *cp)
{
    if (!eat(ps, '\\')) return pat_cp(ps, cp);
    char         c = peek(ps);
    int32_t      n;
    const Range *r = cls_escape(c, &n);
    if (r) {
        ps->p++;
        if (c >= 'A' && c <= 'Z') set_add_complement(s, r, n);
        else for (int32_t i = 0; i < n; i++) set_add(s, r[i].lo, r[i].hi);
        return 2;
    }
    if (eat(ps, 'p') || eat(ps, 'P')) return parse_prop(ps, c == 'P', s) ? 2 : 0;
    if (eat(ps, 'b')) { *cp = 0x08; return 1; } // backspace, in a class
    return esc_cp(ps, cp);
}

static Node *parse_class(P *ps) // past the '['
{
    Node *x = node(ps, N_CLASS);
    x->neg  = eat(ps, '^');
    Set   s = set_new(ps->a, 16);
    bool  closed = false;

    while (more(ps)) {
        if (eat(ps, ']')) { closed = true; break; }
        uint32_t lo;
        int      kind = class_item(ps, &s, &lo);
        if (!kind) return NULL;
        bool dash = peek(ps) == '-' && ps->p + 1 < ps->end && ps->p[1] != ']';
        if (kind == 2) {
            // Engines disagree on what [\d-z] means; refuse rather than pick.
            if (dash) return fail(ps, "a class escape cannot bound a range");
            continue;
        }

        if (dash) {
            ps->p++;
            uint32_t hi;
            int      k2 = class_item(ps, &s, &hi);
            if (!k2) return NULL;
            if (k2 == 2) return fail(ps, "a class escape cannot bound a range");
            if (hi < lo) return fail(ps, "character class range is out of order");
            set_add(&s, lo, hi);
        } else set_add(&s, lo, lo);
    }
    if (!closed) return fail(ps, "unterminated character class");

    set_norm(&s);
    if (x->neg && ps->prop) { // once here, not for every copy a repetition makes
        Set rest = set_new(ps->a, s.n + 1);
        set_add_complement(&rest, s.v, s.n);
        s      = rest;
        x->neg = false;
    }
    x->ranges  = s.v;
    x->nranges = s.n;
    return x;
}

// --- parser ------------------------------------------------------------------

static Node *parse_alt(P *ps);

// Decimal digits, saturating past REP_LIMIT; false when there are none.
static bool count(P *ps, int64_t *v)
{
    const char *at = ps->p;
    for (*v = 0; more(ps) && is_digit(*ps->p); ps->p++)
        if (*v <= REP_LIMIT) *v = *v * 10 + (*ps->p - '0');
    return ps->p > at;
}

// Whether a quantifier is here, reading it if so. A '{' that does not begin one is
// an ordinary brace.
static bool parse_quant(P *ps, int32_t *min, int32_t *max)
{
    if      (eat(ps, '*')) { *min = 0; *max = -1; }
    else if (eat(ps, '+')) { *min = 1; *max = -1; }
    else if (eat(ps, '?')) { *min = 0; *max =  1; }
    else {
        const char *save = ps->p;
        int64_t     m, u = -1;
        bool        ok = eat(ps, '{') && count(ps, &m);
        if (ok && !eat(ps, ',')) u = m;
        else if (ok && peek(ps) != '}') ok = count(ps, &u);
        if (!ok || !eat(ps, '}')) { ps->p = save; return false; }
        if (m > REP_LIMIT || u > REP_LIMIT) return bad(ps, "the repetition count is too large");
        if (u >= 0 && u < m) return bad(ps, "repetition bounds are out of order");
        *min = (int32_t)m;
        *max = (int32_t)u;
    }
    eat(ps, '?'); // lazy: the same language, so it changes nothing here
    if (more(ps) && (*ps->p == '*' || *ps->p == '+' || *ps->p == '?'))
        return bad(ps, "a quantifier cannot be quantified");
    return true;
}

static Node *class_node(P *ps, const Range *r, int32_t n, bool neg)
{
    Node *x    = node(ps, N_CLASS);
    x->neg     = neg;
    x->ranges  = (Range *)r;
    x->nranges = n;
    return x;
}

static Node *parse_atom(P *ps)
{
    switch (peek(ps)) {
    case '(': {
        ps->p++;
        if (eat(ps, '?') && !eat(ps, ':')) {
            char k = peek(ps);
            if (k == '=' || k == '!') return fail(ps, "lookahead is not supported");
            if (k == '<') return fail(ps, "lookbehind and named groups are not supported");
            return fail(ps, "this group extension is not supported");
        }
        Node *x = parse_alt(ps);
        if (!x) return NULL;
        if (!eat(ps, ')')) return fail(ps, "unbalanced ( in the pattern");
        return x;
    }
    case '[': ps->p++; return parse_class(ps);
    case '^': ps->p++; return node(ps, N_BOL);
    case '$': ps->p++; return node(ps, N_EOL);
    case '.': ps->p++; return class_node(ps, CLS_DOT, 3, true);
    case '*': case '+': case '?':
        return fail(ps, "a quantifier has nothing to repeat");
    case '{': {
        const char *save = ps->p;
        int32_t     m, u;
        if (parse_quant(ps, &m, &u) || ps->err)
            return fail(ps, "a quantifier has nothing to repeat");
        ps->p = save;
        break; // an ordinary brace
    }
    case '\\': {
        char         c = ps->p + 1 < ps->end ? ps->p[1] : 0;
        int32_t      n;
        const Range *r = cls_escape(c, &n);
        if (r) { ps->p += 2; return class_node(ps, r, n, c >= 'A' && c <= 'Z'); }
        if (c == 'b' || c == 'B') {
            ps->p  += 2;
            Node *x = node(ps, N_WORD);
            x->neg  = c == 'B';
            return x;
        }
        if (c == 'p' || c == 'P') {
            ps->p += 2;
            Set s  = set_new(ps->a, 16);
            return parse_prop(ps, c == 'P', &s) ? class_node(ps, s.v, s.n, false) : NULL;
        }
        break;
    }
    }

    uint32_t cp;
    if (eat(ps, '\\') ? !esc_cp(ps, &cp) : !pat_cp(ps, &cp)) return NULL;
    Node *x = node(ps, N_LIT);
    x->lit  = utf8_enc(ps->a, cp);
    return x;
}

// Adjacent literals become one.
static int32_t flatten(Arena *a, Node **kids, int32_t nk)
{
    int32_t w = 0;
    for (int32_t i = 0; i < nk; i++) {
        if (w && kids[w - 1]->kind == N_LIT && kids[i]->kind == N_LIT) {
            kids[w - 1]->lit = str_cat(a, kids[w - 1]->lit, kids[i]->lit);
            continue;
        }
        kids[w++] = kids[i];
    }
    return w;
}

static Node *parse_cat(P *ps)
{
    ptrdiff_t cap   = ps->end - ps->p + 1;
    Node    **kids  = New(ps->a, Node *, cap);
    int32_t   nk    = 0;

    while (more(ps) && *ps->p != '|' && *ps->p != ')') {
        bool  group = *ps->p == '(';
        Node *x     = parse_atom(ps);
        if (!x) return NULL;

        int32_t min, max;
        bool    q = parse_quant(ps, &min, &max);
        if (ps->err) return NULL;
        if (q && !group && (x->kind == N_BOL || x->kind == N_EOL || x->kind == N_WORD))
            return fail(ps, "an anchor cannot be quantified"); // though a group of one can

        if (q && (min != 1 || max != 1)) {
            Node *r = node(ps, N_REP);
            r->sub = x; r->min = min; r->max = max;
            kids[nk++] = r;
            continue;
        }
        if (x->kind == N_CAT) { // groups are transparent without captures
            for (int32_t i = 0; i < x->nkids; i++) kids[nk++] = x->kids[i];
            continue;
        }
        kids[nk++] = x;
    }

    nk = flatten(ps->a, kids, nk);
    if (nk == 1) return kids[0];

    Node *c = node(ps, N_CAT);
    c->kids  = kids;
    c->nkids = nk;
    return c;
}

static Node *parse_alt(P *ps)
{
    if (++ps->depth > NEST_LIMIT) return fail(ps, "the pattern nests too deeply");

    ptrdiff_t cap  = ps->end - ps->p + 2;
    Node    **kids = New(ps->a, Node *, cap);
    int32_t   nk   = 0;
    for (;;) {
        Node *x = parse_cat(ps);
        if (!x) return NULL;
        kids[nk++] = x;
        if (!eat(ps, '|')) break;
    }
    ps->depth--;
    if (nk == 1) return kids[0];

    Node *x = node(ps, N_ALT);
    x->kids  = kids;
    x->nkids = nk;
    return x;
}

static Node *rx_parse(Arena *a, Str pat, const char **err)
{
    P     ps = {.a = a, .p = pat.p, .end = pat.p + pat.n};
    Node *x  = parse_alt(&ps);
    if (x && ps.p != ps.end) x = fail(&ps, "unbalanced ) in the pattern");
    if (x) x->prop = ps.prop;
    *err = ps.err;
    return x;
}

// --- automaton ---------------------------------------------------------------

// The matcher steps over units: a code point, or a byte that begins no valid
// sequence, which no class admits. Such a byte is one of two values past the code
// points, for a stray continuation byte is also no place to begin a match: the
// search begins matches only where a code point could.
enum { U_BAD = 0x110000, U_CONT, U_END };

// A boundary's context: the subject's start, its end, a word boundary. An
// assertion is the set of the eight contexts it holds in, one bit each.
enum { X_START = 1, X_END = 2, X_EDGE = 4 };
enum { W_BOL = 0xAA, W_EOL = 0xCC, W_EDGE = 0xF0, W_NOEDGE = 0x0F };

// Thompson's construction. A CHAR consumes one unit in its ranges, a SPLIT forks,
// a WHEN passes where its assertion holds.
enum { I_CHAR, I_SPLIT, I_WHEN, I_MATCH };

typedef struct {
    uint8_t op, when;
    int32_t out, out2;
    int32_t lab; // I_CHAR: its ranges, shared by every CHAR with the same ones
} Ins;

typedef struct { const Range *r; int32_t n; } Lab;

typedef struct {
    Arena  *a;
    Ins    *ins;
    Lab    *lab;
    int32_t n, nlab, root;
    bool    word; // states must know whether the last unit was a word character
} Nfa;

static int32_t ins(Nfa *f, int op, int when, int32_t out, int32_t out2)
{
    f->ins[f->n] = (Ins){(uint8_t)op, (uint8_t)when, out, out2, -1};
    return f->n++;
}

// The label with these ranges, made if new.
static int32_t label(Arena *a, Lab *lab, int32_t *nlab, const Range *r, int32_t n)
{
    int32_t l = 0;
    while (l < *nlab && !(lab[l].n == n && !memcmp(lab[l].r, r, (size_t)n * sizeof *r))) l++;
    if (l == *nlab) {
        Range *own = New(a, Range, n);
        if (n) memcpy(own, r, (size_t)n * sizeof *r);
        lab[(*nlab)++] = (Lab){own, n};
    }
    return l;
}

static int32_t ins_char(Nfa *f, const Range *r, int32_t n, int32_t out)
{
    int32_t i = ins(f, I_CHAR, 0, out, -1);
    f->ins[i].lab = label(f->a, f->lab, &f->nlab, r, n);
    return i;
}

static int64_t cap_size(int64_t n) { return n > SIM_LIMIT ? SIM_LIMIT + 1 : n; }

// The instructions comp() emits for x, saturating past the limit.
static int64_t nfa_size(const Node *x)
{
    int64_t n = 0;
    switch (x->kind) {
    case N_LIT:
        for (ptrdiff_t i = 0; i < x->lit.n; i++)
            n += ((unsigned char)x->lit.p[i] & 0xC0) != 0x80;
        return n;
    case N_CAT: case N_ALT:
        for (int32_t i = 0; i < x->nkids; i++) n = cap_size(n + nfa_size(x->kids[i]));
        return cap_size(x->kind == N_ALT ? n + x->nkids - 1 : n);
    case N_REP: {
        if (x->max == 0) return 0;
        int64_t sub = nfa_size(x->sub);
        if (x->max < 0) return cap_size(1 + sub * (x->min > 1 ? x->min : 1));
        return cap_size(x->max * sub + (x->max - x->min));
    }
    }
    return 1; // a class or an anchor
}

// The units a class admits, ascending.
static const Range *class_ranges(Arena *a, const Node *x, int32_t *n)
{
    *n = x->nranges;
    if (!x->neg) return x->ranges;
    Set s = set_new(a, x->nranges + 1);
    set_add_complement(&s, x->ranges, x->nranges);
    *n = s.n;
    return s.v;
}

// Instructions matching x and then going on to k, built back to front.
static int32_t comp(Nfa *f, const Node *x, int32_t k)
{
    switch (x->kind) {
    case N_LIT:
        for (ptrdiff_t e = x->lit.n; e > 0;) {
            ptrdiff_t s = e - 1;
            while (((unsigned char)x->lit.p[s] & 0xC0) == 0x80) s--;
            const unsigned char *q = (const unsigned char *)x->lit.p + s;
            uint32_t c = e - s == 1 ? q[0] : q[0] & (0x7Fu >> (e - s));
            for (ptrdiff_t i = 1; i < e - s; i++) c = (c << 6) | (q[i] & 0x3Fu);
            k = ins_char(f, &(Range){c, c}, 1, k);
            e = s;
        }
        return k;
    case N_CLASS: {
        int32_t      n;
        const Range *r = class_ranges(f->a, x, &n);
        return ins_char(f, r, n, k);
    }
    case N_BOL:  return ins(f, I_WHEN, W_BOL, k, -1);
    case N_EOL:  return ins(f, I_WHEN, W_EOL, k, -1);
    case N_WORD:
        f->word = true;
        return ins(f, I_WHEN, x->neg ? W_NOEDGE : W_EDGE, k, -1);
    case N_CAT:
        for (int32_t i = x->nkids; i-- > 0;) k = comp(f, x->kids[i], k);
        return k;
    case N_ALT: {
        int32_t e = comp(f, x->kids[x->nkids - 1], k);
        for (int32_t i = x->nkids - 1; i-- > 0;)
            e = ins(f, I_SPLIT, 0, comp(f, x->kids[i], k), e);
        return e;
    }
    case N_REP: {
        // x{m,} is m - 1 copies before x+; x{m,n} is m copies before n - m nested
        // optional ones, so that each copy leads only to the next.
        int32_t e = k;
        if (x->max < 0) {
            int32_t loop = ins(f, I_SPLIT, 0, -1, k);
            f->ins[loop].out = comp(f, x->sub, loop);
            e = x->min ? f->ins[loop].out : loop;
            for (int32_t i = 1; i < x->min; i++) e = comp(f, x->sub, e);
        } else {
            for (int32_t i = x->min; i < x->max; i++)
                e = ins(f, I_SPLIT, 0, comp(f, x->sub, e), k);
            for (int32_t i = 0; i < x->min; i++) e = comp(f, x->sub, e);
        }
        return e;
    }
    }
    die("rx: node kind %d has no instructions", x->kind);
}

// --- determinising -----------------------------------------------------------

// A state is the set of instructions waiting for the next unit, with whether this
// is the subject's start and whether the last unit was a word character. A match
// ending at a boundary is seen when the unit after it is read, or at the end,
// since only then is the boundary's context known; MATCH is that verdict, and DEAD
// the verdict that no match can follow.
enum { DEAD, MATCH };
enum { F_START = 1, F_WORD = 2 };

typedef struct {
    int32_t  nst, ncls, start;
    int32_t *next;   // [nst][ncls]
    bool    *eof;    // whether a match ends where the subject does
    Range  **r;      // each class's units, ascending
    int32_t *nr;
} Dfa;

typedef struct {
    Arena    *a;
    Nfa      *f;
    int32_t   w, ncls;             // words in a set; classes
    uint64_t *set;                 // [cap][w]
    uint8_t  *fl;
    int32_t  *next;                // [cap][ncls]
    bool     *eof;
    int32_t   n, cap;
    int32_t  *tab, tcap;           // interning, by hash
    int32_t  *stack, *chars, nchars;
    uint32_t *seen, gen;
    uint64_t *lead;                // the CHARs the pattern's start reaches unconditionally
} Build;

static uint64_t set_hash(const uint64_t *v, int32_t w, uint8_t fl)
{
    uint64_t h = 0x9E3779B97F4A7C15u * (fl + 1u);
    for (int32_t i = 0; i < w; i++) h = (h ^ v[i]) * 0xFF51AFD7ED558CCDu;
    return h ^ h >> 32;
}

static void *expand(Arena *a, const void *p, ptrdiff_t had, ptrdiff_t want)
{
    void *q = arena_alloc(a, 1, 16, want);
    memcpy(q, p, (size_t)had);
    return q;
}

static void rehash(Build *d)
{
    d->tcap *= 2;
    d->tab = New(d->a, int32_t, d->tcap);
    for (int32_t s = 2; s < d->n; s++) {
        uint32_t j = (uint32_t)set_hash(&d->set[(ptrdiff_t)s * d->w], d->w, d->fl[s]);
        while (d->tab[j & (d->tcap - 1)]) j++;
        d->tab[j & (d->tcap - 1)] = s + 1;
    }
}

// The state for this set and these flags, made if new; -1 when the states would
// outgrow the compiler's budget.
static int32_t intern(Build *d, const uint64_t *set, uint8_t fl)
{
    ptrdiff_t w = d->w;
    uint32_t  j = (uint32_t)set_hash(set, d->w, fl);
    for (;; j++) {
        int32_t s = d->tab[j & (d->tcap - 1)] - 1;
        if (s < 0) break;
        if (d->fl[s] == fl && memcmp(&d->set[s * w], set, (size_t)w * 8) == 0) return s;
    }
    if ((int64_t)d->n * (2 * w + d->ncls + 1) > DFA_WORK) return -1;
    if (d->n == d->cap) {
        ptrdiff_t c = d->cap, k = d->ncls;
        d->set  = expand(d->a, d->set, c * w * 8, 2 * c * w * 8);
        d->fl   = expand(d->a, d->fl, c, 2 * c);
        d->next = expand(d->a, d->next, c * k * 4, 2 * c * k * 4);
        d->eof  = expand(d->a, d->eof, c, 2 * c);
        d->cap *= 2;
    }
    int32_t s = d->n++;
    memcpy(&d->set[s * w], set, (size_t)w * 8);
    d->fl[s] = fl;
    d->tab[j & (d->tcap - 1)] = s + 1;
    if (2 * d->n > d->tcap) rehash(d);
    return s;
}

static void push(Build *d, int32_t *sp, int32_t i)
{
    if (d->seen[i] == d->gen) return;
    d->seen[i] = d->gen;
    d->stack[(*sp)++] = i;
}

// Follow every move that consumes nothing, from the set and, when a match may begin
// here, from the pattern's start, at a boundary of context ctx. Collects the CHARs
// reached; true when MATCH is among them.
static bool closure(Build *d, const uint64_t *set, bool begin, int ctx)
{
    int32_t sp = 0;
    d->gen++;
    d->nchars = 0;
    if (begin) push(d, &sp, d->f->root);
    for (int32_t i = 0; i < d->w; i++)
        for (uint64_t m = set[i]; m; m &= m - 1) push(d, &sp, i * 64 + __builtin_ctzll(m));
    while (sp) {
        int32_t    i = d->stack[--sp];
        const Ins *x = &d->f->ins[i];
        switch (x->op) {
        case I_CHAR:  d->chars[d->nchars++] = i; break;
        case I_SPLIT: push(d, &sp, x->out); push(d, &sp, x->out2); break;
        case I_WHEN:  if (x->when >> ctx & 1) push(d, &sp, x->out); break;
        case I_MATCH: return true;
        }
    }
    return false;
}

// A state's set in its canonical form, so that sets alike in all but how they got
// here are one state. Past the start, follow the moves that need no context,
// keeping the CHARs and the assertions still undecided; `^` never holds again.
// Drop the CHARs in lead too: a match begins at every boundary where a CHAR could
// take the next unit, so the start brings them back. False when MATCH is reached
// whatever the context.
static bool settle(Build *d, uint64_t *set)
{
    int32_t sp = 0;
    d->gen++;
    for (int32_t i = 0; i < d->w; i++)
        for (uint64_t m = set[i]; m; m &= m - 1) push(d, &sp, i * 64 + __builtin_ctzll(m));
    memset(set, 0, (size_t)d->w * 8);
    while (sp) {
        int32_t    i    = d->stack[--sp];
        const Ins *x    = &d->f->ins[i];
        bool       keep = false;
        switch (x->op) {
        case I_CHAR:  keep = !(d->lead[i / 64] >> (i % 64) & 1); break;
        case I_SPLIT: push(d, &sp, x->out); push(d, &sp, x->out2); break;
        case I_WHEN:  keep = x->when != W_BOL; break;
        case I_MATCH: return false;
        }
        if (keep) set[i / 64] |= 1ull << (i % 64);
    }
    return true;
}

static int cmp_u32(const void *x, const void *y)
{
    uint32_t a = *(const uint32_t *)x, b = *(const uint32_t *)y;
    return (a > b) - (a < b);
}

static bool is_word(uint32_t c)
{
    for (int32_t i = 0; i < 4; i++)
        if (c >= CLS_W[i].lo && c <= CLS_W[i].hi) return true;
    return false;
}

static uint32_t pow2_above(int64_t n)
{
    uint32_t c = 16;
    while (c < n) c *= 2;
    return c;
}

// Units no instruction tells apart form one class, and the automaton steps on
// classes. Every range bound cuts the units into intervals, as do the word
// characters' when \b needs them; intervals with the same signature, the labels
// admitting them and the two flags, are one class.
typedef struct {
    uint32_t *cut;   // interval i is [cut[i], cut[i + 1])
    int32_t   niv, ncls, rw;
    int32_t  *cls;   // per interval
    uint64_t *sig;   // [interval][rw]: a bit per label, then word, then cont
    int32_t  *rep;   // per class, one of its intervals
} Alpha;

static bool has(const Alpha *al, int32_t k, int32_t bit)
{
    return al->sig[(ptrdiff_t)al->rep[k] * al->rw + bit / 64] >> (bit % 64) & 1;
}

static Alpha alphabet(Arena *a, const Nfa *f)
{
    int32_t n = 0, cap = 4 + 8;
    for (int32_t l = 0; l < f->nlab; l++) cap += 2 * f->lab[l].n;
    uint32_t *cut = New(a, uint32_t, cap);
    cut[n++] = 0; cut[n++] = U_BAD; cut[n++] = U_CONT; cut[n++] = U_END;
    for (int32_t l = 0; l < f->nlab; l++)
        for (int32_t j = 0; j < f->lab[l].n; j++) {
            cut[n++] = f->lab[l].r[j].lo;
            cut[n++] = f->lab[l].r[j].hi + 1;
        }
    if (f->word)
        for (int32_t j = 0; j < 4; j++) { cut[n++] = CLS_W[j].lo; cut[n++] = CLS_W[j].hi + 1; }
    qsort(cut, (size_t)n, sizeof *cut, cmp_u32);
    int32_t u = 0;
    for (int32_t i = 0; i < n; i++)
        if (!u || cut[i] != cut[u - 1]) cut[u++] = cut[i];

    Alpha al = {.cut = cut, .niv = u - 1, .rw = (f->nlab + 2 + 63) / 64};
    int32_t niv = al.niv, rw = al.rw;
    al.sig = New(a, uint64_t, (ptrdiff_t)niv * rw);
    for (int32_t l = 0; l < f->nlab; l++)
        for (int32_t j = 0; j < f->lab[l].n; j++) {
            Range   r  = f->lab[l].r[j];
            int32_t lo = 0, hi = niv - 1;
            while (lo < hi) { // the interval starting at r.lo
                int32_t mid = (lo + hi) / 2;
                if (cut[mid] < r.lo) lo = mid + 1; else hi = mid;
            }
            for (int32_t i = lo; i < niv && cut[i] <= r.hi; i++)
                al.sig[(ptrdiff_t)i * rw + l / 64] |= 1ull << (l % 64);
        }
    for (int32_t i = 0; i < niv; i++) {
        int32_t w = f->nlab, c = f->nlab + 1;
        if (f->word && is_word(cut[i])) al.sig[(ptrdiff_t)i * rw + w / 64] |= 1ull << (w % 64);
        if (cut[i] == U_CONT)           al.sig[(ptrdiff_t)i * rw + c / 64] |= 1ull << (c % 64);
    }

    uint32_t tcap = pow2_above(2 * (int64_t)niv);
    int32_t *tab  = New(a, int32_t, tcap);
    al.cls = New(a, int32_t, niv);
    al.rep = New(a, int32_t, niv);
    for (int32_t i = 0; i < niv; i++) {
        const uint64_t *row = &al.sig[(ptrdiff_t)i * rw];
        for (uint32_t j = (uint32_t)set_hash(row, rw, 0);; j++) {
            int32_t *slot = &tab[j & (tcap - 1)];
            if (!*slot) { *slot = i + 1; al.rep[al.ncls] = i; al.cls[i] = al.ncls++; break; }
            if (!memcmp(&al.sig[(ptrdiff_t)(*slot - 1) * rw], row, (size_t)rw * 8)) {
                al.cls[i] = al.cls[*slot - 1];
                break;
            }
        }
    }
    return al;
}

// The subset construction. Every state carries the pattern's start along, for the
// search is unanchored and `^` alone ties a match to offset 0. Its states come
// sinks first; false when they would outgrow DFA_WORK.
static bool determinise(Arena *a, Nfa *f, const Alpha *al, Dfa *out)
{
    int32_t K = al->ncls, w = (f->n + 63) / 64;
    Build   d = {.a = a, .f = f, .w = w, .ncls = K, .n = 2, .cap = 16, .tcap = 32};
    d.set   = New(a, uint64_t, (ptrdiff_t)d.cap * w);
    d.fl    = New(a, uint8_t, d.cap);
    d.next  = New(a, int32_t, (ptrdiff_t)d.cap * K);
    d.eof   = New(a, bool, d.cap);
    d.tab   = New(a, int32_t, d.tcap);
    d.stack = New(a, int32_t, f->n);
    d.chars = New(a, int32_t, f->n);
    d.seen  = New(a, uint32_t, f->n);
    d.lead  = New(a, uint64_t, w);
    d.eof[MATCH] = true;
    for (int32_t k = 0; k < K; k++) d.next[MATCH * K + k] = MATCH;

    uint64_t *cur = New(a, uint64_t, w), *nxt = New(a, uint64_t, w);
    nxt[f->root / 64] |= 1ull << (f->root % 64);
    if (settle(&d, nxt))
        for (int32_t i = 0; i < w; i++) // the CHARs alone
            for (uint64_t m = nxt[i]; m; m &= m - 1)
                if (f->ins[i * 64 + __builtin_ctzll(m)].op == I_CHAR) d.lead[i] |= m & -m;
    memset(nxt, 0, (size_t)w * 8);
    int32_t start = intern(&d, nxt, F_START);
    for (int32_t s = start; s < d.n; s++) {
        memcpy(cur, &d.set[(ptrdiff_t)s * w], (size_t)w * 8);
        int  at = d.fl[s] & F_START ? X_START : 0;
        bool pw = d.fl[s] & F_WORD;
        for (int32_t k = 0; k < K; k++) {
            bool    word = has(al, k, f->nlab), cont = has(al, k, f->nlab + 1);
            int32_t t    = MATCH;
            if (!closure(&d, cur, at || !cont, at | (pw != word ? X_EDGE : 0))) {
                memset(nxt, 0, (size_t)w * 8);
                for (int32_t j = 0; j < d.nchars; j++) {
                    const Ins *c = &f->ins[d.chars[j]];
                    if (has(al, k, c->lab)) nxt[c->out / 64] |= 1ull << (c->out % 64);
                }
                t = settle(&d, nxt) ? intern(&d, nxt, word ? F_WORD : 0) : MATCH;
                if (t < 0) return false;
            }
            d.next[(ptrdiff_t)s * K + k] = t;
        }
        d.eof[s] = closure(&d, cur, true, at | X_END | (pw ? X_EDGE : 0));
    }
    *out = (Dfa){.nst = d.n, .ncls = K, .start = start, .next = d.next, .eof = d.eof};
    return true;
}

// Moore's algorithm: split blocks until the states in each agree on the end of the
// subject and on the block every class leads to. Blocks are numbered by their
// first state, so the sinks keep theirs; a state that can never match falls in
// with DEAD, one that must with MATCH.
static void minimise(Arena *a, Dfa *d)
{
    int32_t   S = d->nst, K = d->ncls, nb = 2;
    int32_t  *blk = New(a, int32_t, S), *nbk = New(a, int32_t, S), *rep = New(a, int32_t, S);
    uint32_t  tcap = pow2_above(2 * (int64_t)S);
    int32_t  *tab  = New(a, int32_t, tcap);
    for (int32_t s = 0; s < S; s++) blk[s] = d->eof[s];
    for (;;) {
        memset(tab, 0, tcap * sizeof *tab);
        int32_t cnt = 0;
        for (int32_t s = 0; s < S; s++) {
            const int32_t *ns = &d->next[(ptrdiff_t)s * K];
            uint64_t       h  = (uint64_t)blk[s] * 0x9E3779B97F4A7C15u;
            for (int32_t k = 0; k < K; k++) h = (h ^ (uint64_t)blk[ns[k]]) * 0xFF51AFD7ED558CCDu;
            for (uint32_t j = (uint32_t)(h ^ h >> 32);; j++) {
                int32_t *slot = &tab[j & (tcap - 1)];
                if (!*slot) { *slot = s + 1; rep[cnt] = s; nbk[s] = cnt++; break; }
                int32_t        r  = *slot - 1, k = 0;
                const int32_t *nr = &d->next[(ptrdiff_t)r * K];
                if (blk[r] == blk[s])
                    while (k < K && blk[nr[k]] == blk[ns[k]]) k++;
                if (k == K && blk[r] == blk[s]) { nbk[s] = nbk[r]; break; }
            }
        }
        int32_t *t = blk; blk = nbk; nbk = t;
        if (cnt == nb) break;
        nb = cnt;
    }
    int32_t *next = New(a, int32_t, (ptrdiff_t)nb * K);
    bool    *eof  = New(a, bool, nb);
    for (int32_t b = 0; b < nb; b++) {
        for (int32_t k = 0; k < K; k++)
            next[(ptrdiff_t)b * K + k] = blk[d->next[(ptrdiff_t)rep[b] * K + k]];
        eof[b] = d->eof[rep[b]];
    }
    d->start = blk[d->start];
    d->nst   = nb;
    d->next  = next;
    d->eof   = eof;
}

// Classes that every state sends to the same place need no test between them:
// merge them, and give each its units as ranges.
static void merge_classes(Arena *a, Dfa *d, const Alpha *al)
{
    int32_t S = d->nst, K = d->ncls, nk = 0;
    int32_t *map = New(a, int32_t, K), *first = New(a, int32_t, K);
    for (int32_t k = 0; k < K; k++) {
        int32_t j = 0;
        for (; j < nk; j++) {
            int32_t s = 0, f = first[j];
            while (s < S && d->next[(ptrdiff_t)s * K + f] == d->next[(ptrdiff_t)s * K + k]) s++;
            if (s == S) break;
        }
        if (j == nk) first[nk++] = k;
        map[k] = j;
    }
    int32_t *next = New(a, int32_t, (ptrdiff_t)S * nk);
    for (int32_t s = 0; s < S; s++)
        for (int32_t j = 0; j < nk; j++)
            next[(ptrdiff_t)s * nk + j] = d->next[(ptrdiff_t)s * K + first[j]];

    d->r  = New(a, Range *, nk);
    d->nr = New(a, int32_t, nk);
    for (int32_t j = 0; j < nk; j++) d->r[j] = New(a, Range, al->niv);
    for (int32_t i = 0; i < al->niv; i++) {
        int32_t j = map[al->cls[i]], m = d->nr[j];
        Range   r = {al->cut[i], al->cut[i + 1] - 1};
        if (m && d->r[j][m - 1].hi + 1 == r.lo) d->r[j][m - 1].hi = r.hi;
        else d->r[j][d->nr[j]++] = r;
    }
    d->ncls = nk;
    d->next = next;
}

static Nfa nfa(Arena *a, const Node *root)
{
    int64_t size = nfa_size(root) + 1;
    Nfa     f    = {.a = a, .ins = New(a, Ins, size), .lab = New(a, Lab, size)};
    f.root = comp(&f, root, ins(&f, I_MATCH, 0, -1, -1));
    return f;
}

// The minimal automaton for a parsed pattern, unless it outgrows the limits.
static bool automaton(Arena *a, const Node *root, Dfa *d)
{
    if (nfa_size(root) + 1 > NFA_LIMIT) return false;
    Nfa   f  = nfa(a, root);
    Alpha al = alphabet(a, &f);
    if (!determinise(a, &f, &al, d)) return false;
    minimise(a, d);
    merge_classes(a, d, &al);
    return true;
}

// The unit at p + *i, stepping past it, read as the emitted decoder reads it.
static uint32_t unit_at(const unsigned char *p, ptrdiff_t n, ptrdiff_t *i)
{
    const unsigned char *q = p + *i;
    uint32_t c = q[0], len = 0, least = 0, j = 1;
    if (c < 0x80) { *i += 1; return c; }
    if      ((c & 0xE0) == 0xC0) { len = 2; least = 0x80;    c &= 0x1F; }
    else if ((c & 0xF0) == 0xE0) { len = 3; least = 0x800;   c &= 0x0F; }
    else if ((c & 0xF8) == 0xF0) { len = 4; least = 0x10000; c &= 0x07; }
    if (len && n - *i >= len)
        for (; j < len && (q[j] & 0xC0) == 0x80; j++) c = (c << 6) | (q[j] & 0x3F);
    if (j == len && c >= least && c <= 0x10FFFF && (c < 0xD800 || c > 0xDFFF)) {
        *i += len;
        return c;
    }
    *i += 1;
    return (q[0] & 0xC0) == 0x80 ? U_CONT : U_BAD;
}

static bool in_ranges(const Range *r, int32_t n, uint32_t c)
{
    for (int32_t j = 0; j < n; j++)
        if (c >= r[j].lo && c <= r[j].hi) return true;
    return false;
}

// --- code generation ---------------------------------------------------------

// A state becomes a stretch of code that reads one unit and jumps on its class, or
// returns once the answer is settled. Some runs of states take shortcuts: a
// literal is one memcmp, a state waiting for one byte skips to it with memchr, and
// states that differ only in which of them comes next, as x{n} makes, are one
// counted loop. The subject is read once, front to back, whatever the shape.
enum {
    LOOP_MIN  = 4,  // states that a counted loop is worth
    LOOP_LIT  = 16, // ... when they spell a literal, which memcmp would also take
    CHAIN_MAX = 8,  // a property's ranges past ASCII that are compared, not tabulated
};

enum { B_PLAIN, B_SCAN, B_LIT, B_LOOP };

typedef struct { int32_t to, n; Range *r; } Arm; // the units that lead to `to`

typedef struct {
    Arena     *a;
    const Dfa *d;
    Str        fn;
    bool       bytes;   // every unit past ASCII is alike, so read bytes and not units
    uint32_t   top;     // the largest value read
    Range    **cr;      // each class's values as read
    int32_t   *ncr;
    Arm      **arm;     // per state, one per state it leads to
    int32_t   *narm, *indeg;
    uint8_t   *kind;    // per block head
    bool      *absorbed, *jumped;
    int32_t   *exit;    // where a scan, a literal or a loop leaves for
    int32_t   *len, *step; // B_LOOP: its states, and the arm from one to the next
    Str       *lit;
    int32_t   *order, nord, *name;
    int32_t   *part;    // the arm each class takes, in the last state given arms
    bool       prop;    // tables may be emitted, into sets
    RxTable  **tabs;
    int32_t    nset;
    Sb         body, sets;
    bool       use_c, use_cp, use_cnt, use_q;
} Em;

static void make_arms(Em *e, int32_t s)
{
    const Dfa     *d    = e->d;
    const int32_t *ns   = &d->next[(ptrdiff_t)s * d->ncls];
    Arm           *a    = New(e->a, Arm, d->ncls);
    int32_t        na   = 0;
    bool           same = s > MATCH + 1; // as the state before divides the classes
    for (int32_t k = 0; k < d->ncls; k++) {
        int32_t i = 0;
        while (i < na && a[i].to != ns[k]) i++;
        if (i == na) a[na++].to = ns[k];
        a[i].n += e->ncr[k];
        same &= e->part[k] == i;
        e->part[k] = i;
    }
    e->arm[s]  = a;
    e->narm[s] = na;
    for (int32_t i = 0; i < na; i++) {
        if (same) { // a repetition's states share their ranges, which may be many
            a[i].r = e->arm[s - 1][i].r;
            a[i].n = e->arm[s - 1][i].n;
            continue;
        }
        Range  *r = New(e->a, Range, a[i].n);
        int32_t m = 0;
        for (int32_t k = 0; k < d->ncls; k++)
            if (ns[k] == a[i].to)
                for (int32_t j = 0; j < e->ncr[k]; j++) r[m++] = e->cr[k][j];
        qsort(r, (size_t)m, sizeof *r, cmp_lo);
        int32_t w = 0;
        for (int32_t j = 0; j < m; j++)
            if (w && r[w - 1].hi + 1 == r[j].lo) r[w - 1].hi = r[j].hi;
            else r[w++] = r[j];
        a[i].r = r;
        a[i].n = w;
    }
}

static bool absorbable(const Em *e, int32_t t)
{
    return t > MATCH && t != e->d->start && e->indeg[t] == 1 && !e->absorbed[t];
}

static bool one_unit(const Arm *a) { return a->n == 1 && a->r[0].lo == a->r[0].hi; }

// One code point of a literal: the state admits it and dies on anything else.
// Within the literal the subject may not end; before it, at its head, it may.
static int32_t lit_step(const Em *e, int32_t s, bool head, uint32_t *cp)
{
    const Arm *a = e->arm[s];
    if ((!head && e->d->eof[s]) || e->narm[s] != 2 || (a[0].to != DEAD && a[1].to != DEAD))
        return -1;
    a += a[0].to == DEAD;
    if (!one_unit(a) || a->r[0].lo >= U_BAD) return -1;
    *cp = a->r[0].lo;
    return a->to;
}

// Whether t is like h, but for where arm j of h leads; stores where it leads in t.
static bool alike(const Em *e, int32_t h, int32_t j, int32_t t, int32_t *nt)
{
    if (e->d->eof[t] != e->d->eof[h] || e->narm[t] != e->narm[h]) return false;
    const Arm *ah = e->arm[h], *at = e->arm[t];
    for (int32_t i = 0; i < e->narm[h]; i++) {
        int32_t k = 0;
        while (k < e->narm[t] && !(at[k].n == ah[i].n &&
               !memcmp(at[k].r, ah[i].r, (size_t)ah[i].n * sizeof *ah[i].r)))
            k++;
        if (k == e->narm[t] || (i != j && at[k].to != ah[i].to)) return false;
        if (i == j) *nt = at[k].to;
    }
    return true;
}

// The longest run of states like h, each leading to the next by the same arm.
static int32_t chain(const Em *e, int32_t h, int32_t *step, int32_t *exit)
{
    int32_t best = 1;
    *step = *exit = -1; // no run of two or more

    for (int32_t j = 0; j < e->narm[h]; j++) {
        int32_t t = e->arm[h][j].to, L = 1, nt;
        if (t == h || !absorbable(e, t)) continue;
        while (alike(e, h, j, t, &nt)) {
            L++;
            if (!absorbable(e, nt) || nt == h) { t = nt; break; }
            t = nt;
        }
        if (L > best) { best = L; *step = j; *exit = t; }
    }
    return best;
}

static void absorb_chain(Em *e, int32_t h)
{
    for (int32_t i = 1, t = e->arm[h][e->step[h]].to; i < e->len[h]; i++) {
        int32_t nt;
        e->absorbed[t] = true;
        alike(e, h, e->step[h], t, &nt);
        t = nt;
    }
}

// Decide what code each state reached from the start becomes.
static void shape(Em *e, int32_t h)
{
    int32_t  step, exit, L = chain(e, h, &step, &exit);
    uint32_t cp;
    int32_t  t = lit_step(e, h, true, &cp);

    if (L >= LOOP_LIT || (L >= LOOP_MIN && t < 0)) {
        e->kind[h] = B_LOOP; e->len[h] = L; e->step[h] = step; e->exit[h] = exit;
        absorb_chain(e, h);
        return;
    }
    if (t >= 0) { // measure the literal, then spell it
        int32_t   n = 1, u;
        ptrdiff_t len = utf8_enc(e->a, cp).n;
        for (; absorbable(e, t) && (u = lit_step(e, t, false, &cp)) >= 0; t = u, n++)
            len += utf8_enc(e->a, cp).n;
        if (len >= 2) {
            Str lit = {New(e->a, char, len), 0};
            for (int32_t i = 0, v = h; i < n; i++) {
                int32_t to = lit_step(e, v, i == 0, &cp);
                Str     c  = utf8_enc(e->a, cp);
                memcpy(lit.p + lit.n, c.p, (size_t)c.n);
                lit.n += c.n;
                if (i) e->absorbed[v] = true;
                v = to;
            }
            e->kind[h] = B_LIT; e->lit[h] = lit; e->exit[h] = t;
            return;
        }
    }
    if (L >= LOOP_MIN) {
        e->kind[h] = B_LOOP; e->len[h] = L; e->step[h] = step; e->exit[h] = exit;
        absorb_chain(e, h);
        return;
    }
    const Arm *a = e->arm[h];
    if (e->narm[h] == 2 && (a[0].to == h || a[1].to == h)) {
        a += a[0].to == h;
        if (one_unit(a) && a->r[0].lo < 0x80) {
            e->kind[h] = B_SCAN; e->exit[h] = a->to;
            return;
        }
    }
    e->kind[h] = B_PLAIN;
}

// Where control goes from block h, the one to lay out next first.
static int32_t exits(const Em *e, int32_t h, int32_t *out)
{
    int32_t n = 0;
    switch (e->kind[h]) {
    case B_SCAN: case B_LIT: out[n++] = e->exit[h]; break;
    case B_LOOP:
        for (int32_t i = 0; i < e->narm[h]; i++)
            if (i != e->step[h]) out[n++] = e->arm[h][i].to;
        out[n++] = e->exit[h];
        break;
    case B_PLAIN: {
        int32_t best = -1;
        for (int32_t i = 0; i < e->narm[h]; i++) {
            const Arm *a = &e->arm[h][i];
            if (a->to == h || a->to <= MATCH) continue;
            if (best < 0 || a->n > e->arm[h][best].n) best = i;
        }
        for (int32_t i = 0; i < e->narm[h]; i++)
            if (i != best) out[n++] = e->arm[h][i].to;
        if (best >= 0) out[n++] = e->arm[h][best].to;
        break;
    }
    }
    return n;
}

// Printable ASCII reads better as a character literal; anything else as hex, which
// also keeps byte comparisons unsigned.
static void gen_cp(Sb *b, uint32_t c)
{
    char t[16];
    if (c >= 0x20 && c < 0x7F) { t[0] = (char)c; sb_fmt(b, "'%Q'", (Str){t, 1}); }
    else { snprintf(t, sizeof t, "0x%xu", (unsigned)c); sb_cstr(b, t); }
}

static void gen_range_test(Sb *b, const Range *r, int32_t n, uint32_t top)
{
    for (int32_t i = 0; i < n; i++) {
        uint32_t lo = r[i].lo, hi = r[i].hi;
        if (i) sb_cstr(b, " || ");
        if (lo == hi) { sb_cstr(b, "c == "); gen_cp(b, lo); continue; }
        if (lo == 0)  { sb_cstr(b, "c <= "); gen_cp(b, hi); continue; }
        if (hi == top) { sb_cstr(b, "c >= "); gen_cp(b, lo); continue; }
        sb_cstr(b, n > 1 ? "(c >= " : "c >= ");
        gen_cp(b, lo);
        sb_cstr(b, " && c <= ");
        gen_cp(b, hi);
        if (n > 1) sb_ch(b, ')');
    }
}

static const char NOTICE[] =
    "// The sets below come from the Unicode Character Database, version " UCD_VERSION ",\n"
    "// under this licence:\n//\n";

struct RxTable {
    RxTable *next;
    Set      set;
    Str      name;
};

static void gen_nums(Sb *b, const char *fmt, const uint64_t *v, int32_t n)
{
    char t[32];
    for (int32_t i = 0, col = 99; i < n; i++) {
        if (col > 80) { sb_cstr(b, "\n   "); col = 3; }
        col += snprintf(t, sizeof t, fmt, (unsigned long long)v[i]);
        sb_cstr(b, t);
    }
    sb_cstr(b, "\n};\n");
}

// The name of a function testing membership of s, which is emitted if no pattern
// before has. It reads a bitmap in three steps: a block of 1024 values, a word of
// 64 in it, and a bit. Blocks alike are stored once, as are words.
static Str table_for(Em *e, Set s)
{
    RxTable **at = e->tabs;
    for (; *at; at = &(*at)->next)
        if ((*at)->set.n == s.n && !memcmp((*at)->set.v, s.v, (size_t)s.n * sizeof *s.v))
            return (*at)->name;

    int32_t   nblk = (int32_t)(s.v[s.n - 1].hi / 1024) + 1, nword = 0, nix = nblk;
    uint64_t *bits = New(e->a, uint64_t, nblk * 16), *word = New(e->a, uint64_t, nblk * 16);
    uint64_t *ix   = New(e->a, uint64_t, nblk * 17); // where each block begins, then blocks
    for (int32_t i = 0; i < s.n; i++)
        for (uint32_t c = s.v[i].lo; c <= s.v[i].hi; c++) bits[c / 64] |= 1ull << (c % 64);
    for (int32_t i = 0; i < nblk; i++) {
        uint64_t *blk = &ix[nix];
        for (int32_t j = 0; j < 16; j++) {
            int32_t w = 0;
            while (w < nword && word[w] != bits[i * 16 + j]) w++;
            if (w == nword) word[nword++] = bits[i * 16 + j];
            blk[j] = (uint64_t)w;
        }
        int32_t k = nblk;
        while (memcmp(&ix[k], blk, 16 * sizeof *ix)) k += 16;
        if (k == nix) nix += 16;
        ix[i] = (uint64_t)k;
    }

    Sb nb = sb_new(e->a);
    sb_fmt(&nb, "%S__set%d", e->fn, e->nset++);
    RxTable *t = *at = New(e->a, RxTable, 1);
    t->set  = s;
    t->name = sb_done(&nb, e->a);
    sb_fmt(&e->sets, "static const uint64_t %S__word[] = {", t->name);
    gen_nums(&e->sets, " 0x%llX,", word, nword);
    sb_fmt(&e->sets, "static const uint16_t %S__at[] = {", t->name);
    gen_nums(&e->sets, " %llu,", ix, nix);
    sb_fmt(&e->sets,
           "static bool %S(uint32_t c)\n"
           "{\n"
           "    return c < %du &&\n"
           "           (%S__word[%S__at[%S__at[c / 1024] + c / 64 %% 16]] >> (c %% 64) & 1u);\n"
           "}\n\n", t->name, nblk * 1024, t->name, t->name, t->name);
    return t->name;
}

// Whether c is among the ranges. Where they are too many to compare with, ASCII is
// still compared: it is common, and classes that differ only in ASCII then share a
// table. So does a set with its complement, for the table holds the one without
// U+10FFFF, and values past the code points are answered apart when they differ.
static void gen_test(Em *e, const Range *r, int32_t n)
{
    int32_t ascii = 0;
    while (ascii < n && r[ascii].lo < 0x80) ascii++;
    bool astride = ascii && r[ascii - 1].hi >= 0x80;
    if (!e->prop || e->bytes || n - ascii + astride <= CHAIN_MAX) {
        gen_range_test(&e->body, r, n, e->top);
        return;
    }
    bool     not = in_ranges(r, n, 0x10FFFF), bad = in_ranges(r, n, U_BAD);
    bool     cont = in_ranges(r, n, U_CONT);
    Set      s    = set_new(e->a, n + 1);
    uint32_t from = 0x80;
    for (int32_t i = ascii - astride; i < n && r[i].lo < U_BAD; i++) {
        uint32_t lo = r[i].lo > 0x80 ? r[i].lo : 0x80;
        if (!not) set_add(&s, lo, r[i].hi < U_BAD ? r[i].hi : U_BAD - 1);
        else if (lo > from) set_add(&s, from, lo - 1);
        from = r[i].hi + 1;
    }
    Str set = table_for(e, s);
    if (ascii) {
        Range *low = New(e->a, Range, ascii);
        memcpy(low, r, (size_t)ascii * sizeof *r);
        if (astride) low[ascii - 1].hi = 0x7F;
        sb_cstr(&e->body, "c < 0x80u ? ");
        gen_range_test(&e->body, low, ascii, 0x7F);
        sb_cstr(&e->body, " : ");
    } else if (not) sb_cstr(&e->body, "c < 0x80u ? false : "); // the table holds no ASCII
    if (bad != not || cont != not) sb_cstr(&e->body, "c < 0x110000u ? ");
    sb_fmt(&e->body, "%s%S(c)", not ? "!" : "", set);
    if (bad != not || cont != not)
        sb_cstr(&e->body, bad == cont ? bad ? " : true" : " : false"
                          : bad ? " : c == 0x110000u" : " : c == 0x110001u");
}

// The statement that leaves for state t, where `next` is reached by continuing.
static void gen_act(Em *e, int32_t t, int32_t next, bool loop)
{
    if (t == DEAD)       sb_cstr(&e->body, "return false;");
    else if (t == MATCH) sb_cstr(&e->body, "return true;");
    else if (loop && t == next) sb_cstr(&e->body, "continue;");
    else {
        sb_fmt(&e->body, "goto s%d;", e->name[t]);
        e->jumped[t] = true;
    }
}

static void gen_go(Em *e, int32_t t, int32_t next, const char *ind)
{
    if (t == next && t > MATCH) return;
    sb_cstr(&e->body, ind);
    gen_act(e, t, -1, false);
    sb_ch(&e->body, '\n');
}

static void gen_read(Em *e, const char *ind, bool keep)
{
    if (e->bytes) {
        sb_fmt(&e->body, keep ? "%sc = (unsigned char)p[i++];\n" : "%si++;\n", ind);
    } else {
        sb_fmt(&e->body, keep ? "%sc = %S__cp(p, n, &i);\n" : "%s(void)%S__cp(p, n, &i);\n",
               ind, e->fn);
        e->use_cp = true;
    }
    e->use_c |= keep;
}

// Read a unit and branch among the arms of state s on it. One arm goes untested,
// and costs nothing when it leads to `next`: the code that follows, or the next
// turn of a loop. Of two arms that is the one to `next`, whichever is the shorter
// test; of more, the one with the most ranges.
static void gen_branch(Em *e, int32_t s, int32_t next, bool loop, const char *ind)
{
    const Arm *a  = e->arm[s];
    int32_t    na = e->narm[s], def = 0;
    if (na == 1) {
        if (a[0].to > MATCH) gen_read(e, ind, false);
        gen_go(e, a[0].to, next, ind);
        return;
    }
    for (int32_t i = 1; i < na; i++)
        if (a[i].n > a[def].n || (a[i].n == a[def].n && a[i].to == next)) def = i;
    if (na == 2 && a[!def].to == next) def = !def;

    gen_read(e, ind, true);
    for (int pass = 0; pass < 2; pass++) // a loop back to s first
        for (int32_t i = 0; i < na; i++) {
            if (i == def || (a[i].to == s) == pass) continue;
            bool       flip = na == 2 && a[def].n < a[i].n; // test the default's units
            const Arm *t    = &a[flip ? def : i];
            sb_fmt(&e->body, "%sif (", ind);
            if (flip && one_unit(t)) {
                sb_cstr(&e->body, "c != ");
                gen_cp(&e->body, t->r[0].lo);
            } else {
                if (flip) sb_cstr(&e->body, "!(");
                gen_test(e, t->r, t->n);
                if (flip) sb_ch(&e->body, ')');
            }
            sb_cstr(&e->body, ") ");
            gen_act(e, a[i].to, next, loop);
            sb_ch(&e->body, '\n');
        }
    gen_go(e, a[def].to, next, ind);
}

static void gen_block(Em *e, int32_t h, int32_t next)
{
    const char *eof = e->d->eof[h] ? "true" : "false";
    switch (e->kind[h]) {
    case B_PLAIN:
        if (e->narm[h] == 1 && e->arm[h][0].to == DEAD) {
            sb_cstr(&e->body, "    return i == n;\n");
            return;
        }
        sb_fmt(&e->body, "    if (i == n) return %s;\n", eof);
        gen_branch(e, h, next, false, "    ");
        return;
    case B_SCAN: {
        const Arm *a = &e->arm[h][e->arm[h][0].to == h];
        e->use_q = true;
        sb_fmt(&e->body, "    if (i == n) return %s;\n"
                         "    q = (const char *)memchr(p + i, ", eof);
        gen_cp(&e->body, a->r[0].lo);
        sb_fmt(&e->body, ", n - i);\n"
                         "    if (!q) return %s;\n"
                         "    i = (uint32_t)(q - p) + 1u;\n", eof);
        gen_go(e, a->to, next, "    ");
        return;
    }
    case B_LIT: {
        Str lit = e->lit[h];
        if (e->d->eof[h]) sb_cstr(&e->body, "    if (i == n) return true;\n");
        sb_fmt(&e->body, "    if (n - i < %du || memcmp(p + i, \"", (int)lit.n);
        for (ptrdiff_t j = 0; j < lit.n; j++) // no ?? may form a trigraph
            if (lit.p[j] == '?') sb_cstr(&e->body, "\\?");
            else sb_fmt(&e->body, "%Q", (Str){lit.p + j, 1});
        sb_fmt(&e->body, "\", %d) != 0) return false;\n", (int)lit.n);
        if (e->exit[h] > MATCH) sb_fmt(&e->body, "    i += %du;\n", (int)lit.n);
        gen_go(e, e->exit[h], next, "    ");
        return;
    }
    case B_LOOP: {
        // Bytes that must all be there, or the match is lost, are counted once.
        const Arm *a    = e->arm[h];
        bool       sure = e->bytes && !e->d->eof[h] &&
                          (e->narm[h] == 1 ||
                           (e->narm[h] == 2 && a[!e->step[h]].to == DEAD));
        e->use_cnt = true;
        if (sure) sb_fmt(&e->body, "    if (n - i < %du) return false;\n", e->len[h]);
        sb_cstr(&e->body, "    cnt = 0u;\n    do {\n");
        if (!sure) sb_fmt(&e->body, "        if (i == n) return %s;\n", eof);
        gen_branch(e, h, a[e->step[h]].to, true, "        ");
        sb_fmt(&e->body, "    } while (++cnt < %du);\n", e->len[h]);
        gen_go(e, e->exit[h], next, "    ");
        return;
    }
    }
}

static void gen_unit(Sb *b, Str fn)
{
    sb_fmt(b,
        "// The unit at p + *i, stepping past it: a code point, or 0x110000 for a byte\n"
        "// that begins none, 0x110001 when that byte is a continuation byte.\n"
        "static uint32_t %S__cp(const char *p, uint32_t n, uint32_t *i)\n"
        "{\n"
        "    const unsigned char *q = (const unsigned char *)p + *i;\n"
        "    uint32_t c = q[0], len = 0u, least = 0u, j = 1u;\n"
        "    if (c < 0x80u) { *i += 1u; return c; }\n"
        "    if      ((c & 0xE0u) == 0xC0u) { len = 2u; least = 0x80u;    c &= 0x1Fu; }\n"
        "    else if ((c & 0xF0u) == 0xE0u) { len = 3u; least = 0x800u;   c &= 0x0Fu; }\n"
        "    else if ((c & 0xF8u) == 0xF0u) { len = 4u; least = 0x10000u; c &= 0x07u; }\n"
        "    if (len && n - *i >= len)\n"
        "        for (; j < len && (q[j] & 0xC0u) == 0x80u; j++) c = (c << 6) | (q[j] & 0x3Fu);\n"
        "    if (j == len && c >= least && c <= 0x10FFFFu && (c < 0xD800u || c > 0xDFFFu)) {\n"
        "        *i += len;\n"
        "        return c;\n"
        "    }\n"
        "    *i += 1u;\n"
        "    return (q[0] & 0xC0u) == 0x80u ? 0x110001u : 0x110000u;\n"
        "}\n\n", fn);
}

// Decide what code each state becomes and in what order, which is all but
// writing it.
static Em plan(Arena *a, const Dfa *d)
{
    int32_t S = d->nst, K = d->ncls;
    Em      e = {.a = a, .d = d, .top = U_CONT};

    // Bytes do when the class holding 0x80 holds everything above it too.
    for (int32_t k = 0; k < K; k++)
        for (int32_t j = 0; j < d->nr[k]; j++)
            if (d->r[k][j].lo <= 0x80 && d->r[k][j].hi >= 0x80) e.bytes = d->r[k][j].hi == U_CONT;
    e.cr  = d->r;
    e.ncr = d->nr;
    if (e.bytes) {
        e.top = 0xFF;
        e.cr  = New(a, Range *, K);
        for (int32_t k = 0; k < K; k++) {
            e.cr[k] = New(a, Range, d->nr[k]);
            for (int32_t j = 0; j < d->nr[k]; j++) {
                e.cr[k][j] = d->r[k][j];
                if (e.cr[k][j].hi == U_CONT) e.cr[k][j].hi = 0xFF;
            }
        }
    }

    e.part     = New(a, int32_t, K);
    e.arm      = New(a, Arm *, S);
    e.narm     = New(a, int32_t, S);
    e.indeg    = New(a, int32_t, S);
    e.kind     = New(a, uint8_t, S);
    e.absorbed = New(a, bool, S);
    e.jumped   = New(a, bool, S);
    e.len      = New(a, int32_t, S);
    e.exit     = New(a, int32_t, S);
    e.step     = New(a, int32_t, S);
    e.lit      = New(a, Str, S);
    e.order    = New(a, int32_t, S);
    e.name     = New(a, int32_t, S);
    for (int32_t s = MATCH + 1; s < S; s++) {
        make_arms(&e, s);
        for (int32_t i = 0; i < e.narm[s]; i++) e.indeg[e.arm[s][i].to]++;
    }

    // Shape the blocks breadth first, so a run is met at its head.
    int32_t *queue = New(a, int32_t, S), qn = 0, *nx = New(a, int32_t, K + 1);
    bool    *seen  = New(a, bool, S);
    if (d->start > MATCH) { queue[qn++] = d->start; seen[d->start] = true; }
    for (int32_t qi = 0; qi < qn; qi++) {
        int32_t h = queue[qi];
        if (e.absorbed[h]) continue;
        shape(&e, h);
        for (int32_t i = 0, m = exits(&e, h, nx); i < m; i++)
            if (nx[i] > MATCH && !seen[nx[i]]) { seen[nx[i]] = true; queue[qn++] = nx[i]; }
    }

    // Lay the blocks out depth first, each one's likeliest exit right after it.
    bool    *laid  = New(a, bool, S);
    int32_t *stack = New(a, int32_t, S * (K + 1) + 1), sp = 0;
    if (d->start > MATCH) stack[sp++] = d->start;
    while (sp) {
        int32_t h = stack[--sp];
        if (laid[h] || h <= MATCH) continue;
        laid[h] = true;
        e.name[h] = e.nord;
        e.order[e.nord++] = h;
        for (int32_t i = 0, m = exits(&e, h, nx); i < m; i++)
            if (!laid[nx[i]] && nx[i] > MATCH) stack[sp++] = nx[i];
    }
    return e;
}

static void gen_dfa(Arena *a, Sb *out, RxTable **tabs, Str fn, const Dfa *d, bool prop)
{
    Em e   = plan(a, d);
    e.fn   = fn;
    e.prop = prop;
    e.tabs = tabs;
    e.body = sb_new(a);
    e.sets = sb_new(a);
    int32_t *at = New(a, int32_t, e.nord + 1);
    for (int32_t i = 0; i < e.nord; i++) {
        at[i] = (int32_t)e.body.len;
        gen_block(&e, e.order[i], i + 1 < e.nord ? e.order[i + 1] : -1);
    }
    at[e.nord] = (int32_t)e.body.len;
    Str body = sb_done(&e.body, a);

    if (e.use_cp) gen_unit(out, fn);
    sb_str(out, sb_done(&e.sets, a));
    sb_fmt(out, "[[maybe_unused]] static bool %S([[maybe_unused]] const char *p,"
                " [[maybe_unused]] uint32_t n)\n{\n", fn);
    if (d->start <= MATCH) {
        sb_cstr(out, d->start == MATCH ? "    return true;\n}\n" : "    return false;\n}\n");
        return;
    }
    sb_fmt(out, "    uint32_t i = 0u%s%s;\n", e.use_c ? ", c" : "", e.use_cnt ? ", cnt" : "");
    if (e.use_q) sb_cstr(out, "    const char *q;\n");
    for (int32_t i = 0; i < e.nord; i++) {
        if (e.jumped[e.order[i]]) sb_fmt(out, "s%d:\n", i);
        sb_str(out, (Str){body.p + at[i], at[i + 1] - at[i]});
    }
    sb_cstr(out, "}\n");
}

// Whether root's automaton fits the limits, built in d if so.
static bool dfa_fits(Arena *a, const Node *root, Dfa *d)
{
    return automaton(a, root, d) && plan(a, d).nord <= CODE_LIMIT;
}

// --- simulation --------------------------------------------------------------

// A pattern whose automaton is too large runs its NFA instead, every thread at
// once, as the subset construction would but one subset at a time: time linear in
// the subject, by a factor the size of the NFA, and on the stack two bits per
// instruction. The program lays out each piece before what follows it, so a
// repetition's copies differ in nothing and it is written as one copy, repeated.
// An instruction's targets are relative to it: R_CHAR and R_WHEN go on to the
// next instruction, R_SPLIT to two, and only a loop jumps back.
enum { R_CHAR, R_WHEN, R_SPLIT, R_MATCH };

// R_CHAR: a is the label. R_WHEN: a is the assertion. R_SPLIT: a and b are the
// targets. A negative op repeats a block of the next a rows, b instructions each
// time, -op times.
typedef struct { int32_t op, a, b; } Row;

typedef struct {
    Arena  *a;
    Row    *row;
    Lab    *lab;
    int32_t nrow, cap, nlab, depth, deep;
    int64_t k; // instructions so far, every block written out
} Prog;

// The instructions prog() writes for x, saturating past the limit.
static int64_t sim_size(const Node *x)
{
    int64_t n = 0;
    switch (x->kind) {
    case N_LIT: return nfa_size(x);
    case N_CAT: case N_ALT:
        for (int32_t i = 0; i < x->nkids; i++) n = cap_size(n + sim_size(x->kids[i]));
        return cap_size(x->kind == N_ALT ? n + 2 * (x->nkids - 1) : n);
    case N_REP:
        n = sim_size(x->sub);
        if (x->max < 0) return cap_size(x->min ? x->min * n + 1 : n + 2);
        return cap_size(x->min * n + (x->max - x->min) * (n + 1));
    }
    return 1; // a class or an anchor
}

static int32_t row(Prog *g, int op, int64_t a, int64_t b)
{
    if (g->nrow == g->cap) {
        g->row  = expand(g->a, g->row, g->cap * (ptrdiff_t)sizeof *g->row,
                         2 * g->cap * (ptrdiff_t)sizeof *g->row);
        g->cap *= 2;
    }
    g->row[g->nrow] = (Row){op, (int32_t)a, (int32_t)b};
    g->k += op >= 0;
    return g->nrow++;
}

static void prog(Prog *g, const Node *x);

// x or nothing: SPLIT to x and past it.
static void opt(Prog *g, const Node *x)
{
    int64_t at = g->k;
    int32_t s  = row(g, R_SPLIT, 1, 0);
    prog(g, x);
    g->row[s].b = (int32_t)(g->k - at);
}

// n copies of x, or of x? when `maybe`.
static void block(Prog *g, const Node *x, int32_t n, bool maybe)
{
    if (n < 2) {
        if (n == 1) maybe ? opt(g, x) : prog(g, x);
        return;
    }
    int32_t r  = row(g, -n, 0, 0);
    int64_t at = g->k;
    if (++g->depth > g->deep) g->deep = g->depth;
    maybe ? opt(g, x) : prog(g, x);
    g->depth--;
    g->row[r].a = g->nrow - r - 1;
    g->row[r].b = (int32_t)(g->k - at);
    g->k += (n - 1) * (g->k - at);
}

static void prog(Prog *g, const Node *x)
{
    switch (x->kind) {
    case N_LIT:
        for (ptrdiff_t i = 0; i < x->lit.n;) {
            uint32_t c = unit_at((const unsigned char *)x->lit.p, x->lit.n, &i);
            row(g, R_CHAR, label(g->a, g->lab, &g->nlab, &(Range){c, c}, 1), 0);
        }
        return;
    case N_CLASS: {
        int32_t      n;
        const Range *r = class_ranges(g->a, x, &n);
        row(g, R_CHAR, label(g->a, g->lab, &g->nlab, r, n), 0);
        return;
    }
    case N_BOL:  row(g, R_WHEN, W_BOL, 0); return;
    case N_EOL:  row(g, R_WHEN, W_EOL, 0); return;
    case N_WORD: row(g, R_WHEN, x->neg ? W_NOEDGE : W_EDGE, 0); return;
    case N_CAT:
        for (int32_t i = 0; i < x->nkids; i++) prog(g, x->kids[i]);
        return;
    case N_ALT: {
        // Each alternative but the last is a SPLIT to it or on, and a jump past the
        // rest, which holds where it is until the end is known.
        int32_t *jump = New(g->a, int32_t, x->nkids);
        for (int32_t i = 0; i + 1 < x->nkids; i++) {
            int64_t at = g->k;
            int32_t s  = row(g, R_SPLIT, 1, 0);
            prog(g, x->kids[i]);
            jump[i]     = row(g, R_SPLIT, g->k, 0);
            g->row[s].b = (int32_t)(g->k - at);
        }
        prog(g, x->kids[x->nkids - 1]);
        for (int32_t i = 0; i + 1 < x->nkids; i++) {
            Row *j = &g->row[jump[i]];
            j->a = j->b = (int32_t)(g->k - j->a);
        }
        return;
    }
    case N_REP: {
        // x{m,n} is m copies before n - m of x?; x{m,} m - 1 copies before x+, and
        // x* is (x+)?.
        if (x->max >= 0) {
            block(g, x->sub, x->min, false);
            block(g, x->sub, x->max - x->min, true);
            return;
        }
        block(g, x->sub, x->min - 1, false);
        int64_t at = g->k;
        int32_t s  = x->min ? -1 : row(g, R_SPLIT, 1, 0);
        int64_t in = g->k;
        prog(g, x->sub);
        row(g, R_SPLIT, in - g->k, 1);
        if (s >= 0) g->row[s].b = (int32_t)(g->k - at);
        return;
    }
    }
    die("rx: node kind %d has no instructions", x->kind);
}

static Prog program(Arena *a, const Node *root)
{
    Prog g = {.a = a, .cap = 64};
    g.row  = New(a, Row, g.cap);
    g.lab  = New(a, Lab, sim_size(root));
    prog(&g, root);
    row(&g, R_MATCH, 0, 0);
    return g;
}

// The program as tables, and the code that runs it. Each label is its number of
// ranges and then their bounds; a CHAR names its label by where it starts.
static void gen_sim(Arena *a, Sb *out, Str fn, const Node *root)
{
    Prog     g        = program(a, root);
    int32_t *off      = New(a, int32_t, g.nlab + 1);
    bool     anchored = g.row[0].op == R_WHEN && g.row[0].a == W_BOL; // no thread restarts
    gen_unit(out, fn);
    sb_fmt(out, "static const uint32_t %S__set[] = {", fn);
    for (int32_t l = 0; l < g.nlab; l++) {
        off[l + 1] = off[l] + 1 + 2 * g.lab[l].n;
        sb_fmt(out, "%s%d", l ? ",\n    " : "\n    ", g.lab[l].n);
        for (int32_t j = 0; j < g.lab[l].n; j++) {
            sb_cstr(out, ", ");
            gen_cp(out, g.lab[l].r[j].lo);
            sb_cstr(out, ", ");
            gen_cp(out, g.lab[l].r[j].hi);
        }
    }
    sb_cstr(out, g.nlab ? "\n};\n" : "0};\n");
    sb_fmt(out, "static const int32_t %S__prog[][3] = {\n", fn);
    for (int32_t r = 0; r < g.nrow; r++) {
        Row x = g.row[r];
        sb_fmt(out, "    {%d, %d, %d},\n", x.op, x.op == R_CHAR ? off[x.a] : x.a, x.b);
    }
    sb_cstr(out, "};\n");

    // Whether c is in a label's ranges: by bisection where a property makes them many.
    const char *live = anchored ? " live = true;" : "";
    Sb          find = sb_new(a);
    sb_fmt(&find,
        "                        for (uint32_t j = (uint32_t)x[1] + 1u, e = j + 2u * %S__set[x[1]];\n",
        fn);
    if (root->prop) sb_fmt(&find,
        "                             at < n && j < e;) {\n"
        "                            uint32_t m = j + (e - j) / 4u * 2u;\n"
        "                            if (c < %S__set[m]) e = m;\n"
        "                            else if (c > %S__set[m + 1]) j = m + 2u;\n"
        "                            else {\n"
        "                                nxt[to / 64] |= 1ull << (to %% 64);%s\n"
        "                                break;\n"
        "                            }\n"
        "                        }\n", fn, fn, live);
    else sb_fmt(&find,
        "                             at < n && j < e; j += 2u)\n"
        "                            if (c >= %S__set[j] && c <= %S__set[j + 1]) {\n"
        "                                nxt[to / 64] |= 1ull << (to %% 64);%s\n"
        "                                break;\n"
        "                            }\n", fn, fn, live);
    sb_fmt(out,
        "[[maybe_unused]] static bool %S([[maybe_unused]] const char *p,"
        " [[maybe_unused]] uint32_t n)\n"
        "{\n"
        "    uint64_t cur[%d] = {0}, nxt[%d];\n"
        "    uint32_t top[%d], left[%d], i = 0u, c = 0u;\n"
        "    bool     pw = false;\n"
        "    for (;;) {\n"
        "        uint32_t at = i, ctx = i ? 0u : 1u;\n"
        "        bool     word = false, again = true%s;\n"
        "        if (i < n) {\n"
        "            c    = %S__cp(p, n, &i);\n"
        "            word = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || c == '_' ||\n"
        "                   (c >= 'a' && c <= 'z');\n"
        "            ctx |= pw != word ? 4u : 0u;\n"
        "        } else ctx |= pw ? 6u : 2u;\n"
        "        if (!at || at == n || c != 0x110001u) cur[0] |= 1u; // a match may begin\n"
        "        memset(nxt, 0, sizeof nxt);\n"
        "        while (again) {\n"
        "            uint32_t sp = 0u, r = 0u, k = 0u;\n"
        "            for (again = false; r < %du;) {\n"
        "                const int32_t *x = %S__prog[r++];\n"
        "                if (x[0] < 0) {\n"
        "                    top[sp]    = r;\n"
        "                    left[sp++] = (uint32_t)-x[0];\n"
        "                } else if (cur[k / 64] >> (k %% 64) & 1u) {\n"
        "                    uint32_t to = k + 1u;\n"
        "                    if (x[0] == 0) {\n"
        "%S"
        "                    } else if (x[0] == 1) {\n"
        "                        if (x[1] >> ctx & 1) cur[to / 64] |= 1ull << (to %% 64);\n"
        "                    } else if (x[0] == 2) {\n"
        "                        for (int t = 1; t < 3; t++) {\n"
        "                            to = k + (uint32_t)x[t];\n"
        "                            again |= to < k && !(cur[to / 64] >> (to %% 64) & 1u);\n"
        "                            cur[to / 64] |= 1ull << (to %% 64);\n"
        "                        }\n"
        "                    } else return true;\n"
        "                }\n"
        "                k += x[0] >= 0;\n"
        "                // Go round a block again, skipping the copies that hold no thread.\n"
        "                while (sp) {\n"
        "                    const int32_t *b = %S__prog[top[sp - 1] - 1];\n"
        "                    uint32_t       lim = k, j = k;\n"
        "                    if (r == top[sp - 1] + (uint32_t)b[1]) {\n"
        "                        if (!--left[sp - 1]) { sp--; continue; }\n"
        "                        r = top[sp - 1];\n"
        "                    }\n"
        "                    if (r != top[sp - 1]) break;\n"
        "                    for (lim += left[sp - 1] * (uint32_t)b[2]; j < lim; j = (j | 63u) + 1u) {\n"
        "                        uint64_t bits = cur[j / 64] >> (j %% 64);\n"
        "                        if (lim - j < 64u - j %% 64) bits &= (1ull << (lim - j)) - 1u;\n"
        "                        if (bits) break;\n"
        "                    }\n"
        "                    if (j >= lim) {\n"
        "                        k = lim;\n"
        "                        r += (uint32_t)b[1];\n"
        "                        left[sp - 1] = 1u;\n"
        "                        continue;\n"
        "                    }\n"
        "                    left[sp - 1] -= (j - k) / (uint32_t)b[2];\n"
        "                    k += (j - k) / (uint32_t)b[2] * (uint32_t)b[2];\n"
        "                    break;\n"
        "                }\n"
        "            }\n"
        "        }\n"
        "        if (at == n%s) return false;\n"
        "        memcpy(cur, nxt, sizeof cur);\n"
        "        pw = word;\n"
        "    }\n"
        "}\n",
        fn, (int)(g.k + 63) / 64, (int)(g.k + 63) / 64, g.deep + 1, g.deep + 1,
        anchored ? ", live = false" : "", fn, g.nrow, fn, sb_done(&find, a),
        fn, anchored ? " || !live" : "");
}

// --- interface ---------------------------------------------------------------

static Node *parse_or_die(Arena *a, Str pat, const char *who)
{
    const char *err  = NULL;
    Node       *root = rx_parse(a, pat, &err);
    if (!root) die("%s: %s", who, err);
    return root;
}

const char *rx_check(Arena *a, Str pat)
{
    const char *err  = NULL;
    Node       *root = rx_parse(a, pat, &err);
    if (!root) return err;
    if (sim_size(root) + 1 <= SIM_LIMIT) return NULL;
    Sb b = sb_new(a);
    sb_fmt(&b, "the pattern is too large once its repetitions are written out: over %d "
               "instructions", SIM_LIMIT);
    return sb_done(&b, a).p;
}

void rx_emit(Arena *a, Sb *b, RxTable **tabs, Str fn_name, Str pat)
{
    Node *root = parse_or_die(a, pat, "rx_emit");
    if (root->prop && !*tabs) { // the first in its header; an empty set heads the list
        *tabs = New(a, RxTable, 1);
        sb_cstr(b, NOTICE);
        sb_cstr(b, ucd_licence);
        sb_ch(b, '\n');
    }
    sb_fmt(b, "// pattern \"%Q\"\n", pat);
    Arena scratch = *a; // the trial automaton is thrown away; b must not grow meanwhile
    Dfa   d;
    if (!dfa_fits(&scratch, root, &d)) {
        gen_sim(a, b, fn_name, root);
        return;
    }
    automaton(a, root, &d);
    gen_dfa(a, b, tabs, fn_name, &d, root->prop);
}

// Simulated over comp()'s instructions, the steps of the subset construction one
// subset at a time: neither emitted matcher runs these as such.
bool rx_matches(Arena *a, Str pat, Str text)
{
    Arena     scratch = *a; // nothing outlives the answer
    Nfa       f       = nfa(&scratch, parse_or_die(&scratch, pat, "rx_matches"));
    int32_t   w       = (f.n + 63) / 64;
    Build     d       = {.a = &scratch, .f = &f, .w = w, .stack = New(&scratch, int32_t, f.n),
                         .chars = New(&scratch, int32_t, f.n),
                         .seen  = New(&scratch, uint32_t, f.n)};
    uint64_t *cur     = New(&scratch, uint64_t, w), *nxt = New(&scratch, uint64_t, w);
    bool      pw      = false;
    for (ptrdiff_t i = 0;;) {
        int at = i ? 0 : X_START;
        if (i == text.n) return closure(&d, cur, true, at | X_END | (pw ? X_EDGE : 0));
        uint32_t c    = unit_at((const unsigned char *)text.p, text.n, &i);
        bool     word = is_word(c);
        if (closure(&d, cur, at || c != U_CONT, at | (pw != word ? X_EDGE : 0))) return true;
        memset(nxt, 0, (size_t)w * 8);
        for (int32_t j = 0; j < d.nchars; j++) {
            const Ins *x = &f.ins[d.chars[j]];
            if (in_ranges(f.lab[x->lab].r, f.lab[x->lab].n, c))
                nxt[x->out / 64] |= 1ull << (x->out % 64);
        }
        uint64_t *t = cur;
        cur = nxt;
        nxt = t;
        pw  = word;
    }
}
