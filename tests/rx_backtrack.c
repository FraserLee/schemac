// The backtracking generator src/rx.c had before it compiled patterns to automata,
// kept as the oracle of tests/rx_diff.c. It reads the syntax tree of the rx.c it
// includes, so where the two disagree it is over what they generate.
//
// It emits one function per stretch of pattern, each tail-calling the rest, so it
// takes time exponential in the subject on patterns like ^(a+)+b$, and a stack
// frame per turn of a repeated group: keep its subjects short. Its functions count
// their calls in bt_steps, which the including program declares, and give up past
// BT_BUDGET of them.
#include "rx.c"

enum { GROUP_COPIES = 64 }; // repeats of a group are unrolled; bound the code size

// --- shape -------------------------------------------------------------------

// A fixed-position matcher: one literal run or one class, which a quantifier can
// scan over without recursion.
static bool simple(const Node *x) { return x->kind == N_LIT || x->kind == N_CLASS; }

// A positive class inside ASCII needs no decoding: one byte settles it.
static bool cls_ascii(const Node *x)
{
    return !x->neg && x->nranges > 0 && x->ranges[x->nranges - 1].hi < 0x80;
}

static bool nullable(const Node *x)
{
    switch (x->kind) {
    case N_LIT:   return x->lit.n == 0;
    case N_CLASS: return false;
    case N_CAT:
        for (int32_t i = 0; i < x->nkids; i++)
            if (!nullable(x->kids[i])) return false;
        return true;
    case N_ALT:
        for (int32_t i = 0; i < x->nkids; i++)
            if (nullable(x->kids[i])) return true;
        return false;
    case N_REP: return x->min == 0 || nullable(x->sub);
    }
    return true; // the anchors
}

// Must every match start at offset 0? Then the search needs one attempt.
static bool anchored(const Node *x)
{
    switch (x->kind) {
    case N_BOL: return true;
    case N_CAT: return x->nkids > 0 && anchored(x->kids[0]);
    case N_ALT:
        for (int32_t i = 0; i < x->nkids; i++)
            if (!anchored(x->kids[i])) return false;
        return true;
    case N_REP: return x->min > 0 && anchored(x->sub);
    }
    return false;
}

// The one byte every match must start with, for a memchr skip over the rest.
static bool first_byte(const Node *x, unsigned char *b)
{
    switch (x->kind) {
    case N_LIT: return x->lit.n > 0 && (*b = (unsigned char)x->lit.p[0], true);
    case N_CAT:
        for (int32_t i = 0; i < x->nkids; i++) {
            const Node *k = x->kids[i];
            if (k->kind == N_BOL || k->kind == N_EOL || k->kind == N_WORD) continue;
            return first_byte(k, b);
        }
        return false;
    case N_ALT: {
        unsigned char want;
        if (!first_byte(x->kids[0], &want)) return false;
        for (int32_t i = 1; i < x->nkids; i++) {
            unsigned char other;
            if (!first_byte(x->kids[i], &other) || other != want) return false;
        }
        *b = want;
        return true;
    }
    case N_REP: return x->min > 0 && first_byte(x->sub, b);
    }
    return false;
}

// Repeats of a group are unrolled, so a large count would explode the output.
static bool fits(const Node *x, const char **err)
{
    switch (x->kind) {
    case N_CAT: case N_ALT:
        for (int32_t i = 0; i < x->nkids; i++)
            if (!fits(x->kids[i], err)) return false;
        return true;
    case N_REP: {
        int32_t copies = x->max < 0 ? x->min : x->max;
        if (!simple(x->sub) && copies > GROUP_COPIES) {
            *err = "repeating a group that many times is not supported";
            return false;
        }
        return fits(x->sub, err);
    }
    }
    return true;
}

// --- code generation ---------------------------------------------------------

// Each generated function matches one stretch of the pattern and then calls the
// function standing for the rest, returning whether the whole tail matched. A
// function is created wherever the rest must be retried from more than one
// position: an alternation, or a quantifier that has to give bytes back.
//
// Extra uint32_t parameters b0.. carry the entry offsets of enclosing repeats of a
// nullable group, which is the only way an iteration can fail to consume anything.
// Each nested one adds a parameter; patterns without them pay nothing.
//
// Stack depth is one frame per function entered and not yet returned. A run of
// literals and classes is straight-line code in a single frame, and a quantified
// literal or class scans and gives bytes back in a loop, so patterns built from
// those cost O(pattern size) frames however long the subject is. Only an
// alternation entered or a turn round a repeated *group* adds a frame: `(ab)*`
// costs one per repetition, bounded by the length of the subject.
typedef struct Fn Fn;
struct Fn {
    Str     name;
    int32_t nb;
    Sb      body;
    Fn     *next;
};

typedef struct {
    Arena   *a;
    Str      fn;
    int32_t  ids;
    Fn      *first, **last;
    bool     need_cp, need_word;
} Gen;

// Short arena text without a builder block for every scrap of it.
static Str text(Arena *a, const char *pre, uint32_t v, const char *post)
{
    ptrdiff_t np = (ptrdiff_t)strlen(pre), ns = (ptrdiff_t)strlen(post), n;
    char     *q  = New(a, char, np + 12 + ns), digits[12];
    ptrdiff_t nd = 0;

    memcpy(q, pre, (size_t)np);
    do { digits[nd++] = (char)('0' + v % 10); v /= 10; } while (v);
    for (ptrdiff_t i = 0; i < nd; i++) q[np + i] = digits[nd - 1 - i];
    n = np + nd;
    memcpy(q + n, post, (size_t)ns);
    return (Str){q, n + ns};
}

static Fn *new_fn(Gen *g, int32_t nb)
{
    Fn *f   = New(g->a, Fn, 1);
    f->name = str_cat(g->a, g->fn, text(g->a, "__", (uint32_t)g->ids++, ""));
    f->nb   = nb;
    f->body = sb_new(g->a);
    *g->last = f;
    g->last  = &f->next;
    return f;
}

// Positions are kept as expressions over `at` so that a run of fixed-width tests
// costs no assignments.
static Str pos_at(Gen *g, int32_t off)
{
    return off ? text(g->a, "at + ", (uint32_t)off, "u") : S("at");
}

static Str pos_left(Gen *g, int32_t off) // bytes still ahead
{
    return off ? text(g->a, "n - at - ", (uint32_t)off, "u") : S("n - at");
}

static void gen_args(Sb *b, Str pos, int32_t nb)
{
    sb_fmt(b, "p, n, %S", pos);
    for (int32_t i = 0; i < nb; i++) sb_fmt(b, ", b%d", i);
}

// Try one way of matching the rest; fall through to the next on failure. An empty
// name is the whole pattern having matched, which makes the ways after it dead:
// true says so.
static bool gen_try(Sb *b, Str f, Str pos, int32_t nb)
{
    if (!f.n) { sb_cstr(b, "    return true;\n"); return true; }
    sb_fmt(b, "    if (%S(", f);
    gen_args(b, pos, nb);
    sb_cstr(b, ")) return true;\n");
    return false;
}

static void gen_call(Sb *b, Str k, Str pos, int32_t nb)
{
    if (!k.n) { sb_cstr(b, "    return true;\n"); return; }
    sb_fmt(b, "    return %S(", k);
    gen_args(b, pos, nb);
    sb_cstr(b, ");\n");
}

// The condition under which `var` is (or is not) in the class.
static void gen_cls(Sb *b, const Node *x, const char *var, bool want)
{
    if (x->nranges == 0) { sb_cstr(b, x->neg == want ? "1" : "0"); return; }
    if (x->neg == want) sb_ch(b, '!');
    sb_ch(b, '(');
    for (int32_t i = 0; i < x->nranges; i++) {
        Range r = x->ranges[i];
        if (i) sb_cstr(b, " || ");
        if (r.lo == r.hi) {
            sb_fmt(b, "%s == ", var);
            gen_cp(b, r.lo);
        } else {
            sb_fmt(b, "(%s >= ", var);
            gen_cp(b, r.lo);
            sb_fmt(b, " && %s <= ", var);
            gen_cp(b, r.hi);
            sb_ch(b, ')');
        }
    }
    sb_ch(b, ')');
}

static void gen_lit(Gen *g, Sb *b, Str lit, int32_t off)
{
    if (lit.n == 1) {
        sb_fmt(b, "    if (%S < 1u || (unsigned char)p[%S] != ",
               pos_left(g, off), pos_at(g, off));
        gen_cp(b, (unsigned char)lit.p[0]);
        sb_cstr(b, ") return false;\n");
        return;
    }
    sb_fmt(b, "    if (%S < %du || memcmp(p + %S, \"%Q\", %d) != 0) return false;\n",
           pos_left(g, off), (int)lit.n, pos_at(g, off), lit, (int)lit.n);
}

static Str fn_seq(Gen *g, Node *const *kids, int32_t i, int32_t nk, Str k, int32_t nb);
static Str fn_node(Gen *g, Node *x, Str k, int32_t nb);

// x{min,max} where x needs more than one position: unroll the mandatory and
// optional copies, and close an unbounded tail with a loop that re-enters itself.
static Str gen_rep(Gen *g, Node *x, int32_t min, int32_t max, Str k, int32_t nb)
{
    if (max == 0) return k;
    if (min > 0)
        return fn_node(g, x, gen_rep(g, x, min - 1, max < 0 ? -1 : max - 1, k, nb), nb);

    if (max > 0) {
        Str body = fn_node(g, x, gen_rep(g, x, 0, max - 1, k, nb), nb);
        Fn *f    = new_fn(g, nb);
        if (!gen_try(&f->body, body, S("at"), nb))
            gen_call(&f->body, k, S("at"), nb);
        return f->name;
    }

    Fn *loop = new_fn(g, nb);
    if (nullable(x)) {
        Fn *again = new_fn(g, nb + 1);
        Str body  = fn_node(g, x, again->name, nb + 1);

        sb_fmt(&again->body, "    if (at == b%d) return false;\n", nb);
        sb_fmt(&again->body, "    return %S(", loop->name);
        gen_args(&again->body, S("at"), nb);
        sb_cstr(&again->body, ");\n");

        sb_fmt(&loop->body, "    if (%S(", body);
        gen_args(&loop->body, S("at"), nb);
        sb_cstr(&loop->body, ", at)) return true;\n");
    } else {
        gen_try(&loop->body, fn_node(g, x, loop->name, nb), S("at"), nb);
    }
    gen_call(&loop->body, k, S("at"), nb); // the loop ends by matching no more
    return loop->name;
}

// A quantified literal or class: scan forward without recursing, then hand the
// rest of the pattern each end position, longest first.
static void gen_rep_simple(Gen *g, Sb *b, const Node *x, Str rest, int32_t nb,
                           int32_t off)
{
    const Node *s     = x->sub;
    bool        wide  = s->kind == N_CLASS && !cls_ascii(s);
    int32_t     w     = s->kind == N_LIT ? (int32_t)s->lit.n : 1;
    // Nothing counts the turns when they are unbounded and nothing follows.
    bool        count = x->max >= 0 || x->min > 0 || rest.n;
    const char *step  = count ? " cnt++;" : "";

    sb_fmt(b, "    {\n        uint32_t i = %S%s;\n", pos_at(g, off),
           count ? ", cnt = 0u" : "");
    sb_cstr(b, "        for (;;) {\n");
    if (x->max >= 0) sb_fmt(b, "            if (cnt == %du) break;\n", x->max);
    if (wide) {
        g->need_cp = true;
        sb_fmt(b, "            if (n - i == 0u) break;\n"
                  "            uint32_t w = 1u, c = (unsigned char)p[i];\n"
                  "            if (c >= 0x80u) c = %S__cp(p + i, n - i, &w);\n"
                  "            if (c == UINT32_MAX || ", g->fn);
        gen_cls(b, s, "c", false);
        sb_fmt(b, ") break;\n            i += w;%s\n", step);
    } else if (s->kind == N_LIT) {
        sb_fmt(b, "            if (n - i < %du || memcmp(p + i, \"%Q\", %d) != 0) break;\n",
               w, s->lit, w);
        sb_fmt(b, "            i += %du;%s\n", w, step);
    } else {
        sb_cstr(b, "            if (n - i < 1u) break;\n"
                   "            unsigned char c = (unsigned char)p[i];\n"
                   "            if (");
        gen_cls(b, s, "c", false);
        sb_fmt(b, ") break;\n            i += 1u;%s\n", step);
    }
    sb_cstr(b, "        }\n");

    if (x->min > 0) sb_fmt(b, "        if (cnt < %du) return false;\n", x->min);
    if (!rest.n) {
        sb_cstr(b, "        return true;\n    }\n");
        return;
    }
    sb_fmt(b, "        for (;;) {\n            if (%S(", rest);
    gen_args(b, S("i"), nb);
    sb_fmt(b, ")) return true;\n            if (cnt == %du) return false;\n", x->min);
    if (wide)
        sb_cstr(b, "            do { i--; }"
                   " while (((unsigned char)p[i] & 0xC0) == 0x80);\n");
    else sb_fmt(b, "            i -= %du;\n", w);
    sb_cstr(b, "            cnt--;\n        }\n    }\n");
}

// Statements matching kids[i..nk) and then k. Every path returns.
static void gen_seq(Gen *g, Sb *b, Node *const *kids, int32_t i, int32_t nk, Str k,
                    int32_t nb)
{
    int32_t off = 0;
    for (; i < nk; i++) {
        Node *x = kids[i];
        switch (x->kind) {
        case N_BOL:
            sb_fmt(b, "    if (%S != 0u) return false;\n", pos_at(g, off));
            break;

        case N_EOL:
            sb_fmt(b, "    if (%S != 0u) return false;\n", pos_left(g, off));
            break;

        case N_WORD: {
            g->need_word = true;
            sb_cstr(b, "    if (");
            if (off) sb_fmt(b, "%S__w((unsigned char)p[%S])", g->fn, pos_at(g, off - 1));
            else     sb_fmt(b, "(at > 0u && %S__w((unsigned char)p[at - 1u]))", g->fn);
            sb_fmt(b, " %s\n        (%S > 0u && %S__w((unsigned char)p[%S]))) return false;\n",
                   x->neg ? "!=" : "==", pos_left(g, off), g->fn, pos_at(g, off));
            break;
        }

        case N_LIT:
            gen_lit(g, b, x->lit, off);
            off += (int32_t)x->lit.n;
            break;

        case N_CLASS:
            if (cls_ascii(x)) {
                sb_fmt(b, "    if (%S < 1u) return false;\n", pos_left(g, off));
                sb_fmt(b, "    { unsigned char c = (unsigned char)p[%S];\n"
                          "      if (", pos_at(g, off));
                gen_cls(b, x, "c", false);
                sb_cstr(b, ") return false; }\n");
                off += 1;
            } else {
                g->need_cp = true;
                sb_fmt(b, "    if (%S == 0u) return false;\n", pos_left(g, off));
                sb_fmt(b, "    { uint32_t w = 1u, c = (unsigned char)p[%S];\n"
                          "      if (c >= 0x80u) c = %S__cp(p + %S, %S, &w);\n"
                          "      if (c == UINT32_MAX || ",
                       pos_at(g, off), g->fn, pos_at(g, off), pos_left(g, off));
                gen_cls(b, x, "c", false);
                sb_fmt(b, ") return false;\n      at = %S + w; }\n", pos_at(g, off));
                off = 0;
            }
            break;

        case N_REP: {
            Str rest = fn_seq(g, kids, i + 1, nk, k, nb);
            if (simple(x->sub)) gen_rep_simple(g, b, x, rest, nb, off);
            else gen_call(b, gen_rep(g, x->sub, x->min, x->max, rest, nb),
                          pos_at(g, off), nb);
            return;
        }

        case N_ALT: {
            Str rest = fn_seq(g, kids, i + 1, nk, k, nb);
            Str at   = pos_at(g, off);
            for (int32_t j = 0; j < x->nkids; j++) {
                if (gen_try(b, fn_node(g, x->kids[j], rest, nb), at, nb))
                    return; // this branch always matches, so the rest are dead
            }
            sb_cstr(b, "    return false;\n");
            return;
        }

        default:
            die("rx: node kind %d was not flattened", x->kind);
        }
    }
    gen_call(b, k, pos_at(g, off), nb);
}

static Str fn_seq(Gen *g, Node *const *kids, int32_t i, int32_t nk, Str k, int32_t nb)
{
    if (i >= nk) return k;
    if (kids[i]->kind == N_REP && !simple(kids[i]->sub)) // gen_rep makes its own
        return gen_rep(g, kids[i]->sub, kids[i]->min, kids[i]->max,
                       fn_seq(g, kids, i + 1, nk, k, nb), nb);

    Fn *f = new_fn(g, nb);
    gen_seq(g, &f->body, kids, i, nk, k, nb);
    return f->name;
}

static Str fn_node(Gen *g, Node *x, Str k, int32_t nb)
{
    if (x->kind == N_CAT) return fn_seq(g, x->kids, 0, x->nkids, k, nb);
    Node **one = New(g->a, Node *, 1);
    one[0] = x;
    return fn_seq(g, one, 0, 1, k, nb);
}

static void gen_params(Sb *b, int32_t nb, bool named)
{
    sb_cstr(b, named ? "[[maybe_unused]] const char *p, [[maybe_unused]] uint32_t n,"
                       "\n        [[maybe_unused]] uint32_t at"
                     : "const char *, uint32_t, uint32_t");
    for (int32_t i = 0; i < nb; i++)
        if (named) sb_fmt(b, ", [[maybe_unused]] uint32_t b%d", i);
        else       sb_cstr(b, ", uint32_t");
}

static void gen_support(Gen *g, Sb *b)
{
    if (g->need_cp)
        sb_fmt(b,
            "// One UTF-8 code point from a non-ASCII lead byte, or UINT32_MAX when\n"
            "// the bytes are not one.\n"
            "static uint32_t %S__cp(const char *p, uint32_t n, uint32_t *w)\n"
            "{\n"
            "    if (n == 0u) return UINT32_MAX;\n"
            "    uint32_t c = (unsigned char)p[0], len, least;\n"
            "    if (c < 0x80u) { *w = 1u; return c; }\n"
            "    else if ((c & 0xE0u) == 0xC0u) { len = 2u; least = 0x80u; c &= 0x1Fu; }\n"
            "    else if ((c & 0xF0u) == 0xE0u) { len = 3u; least = 0x800u; c &= 0x0Fu; }\n"
            "    else if ((c & 0xF8u) == 0xF0u) { len = 4u; least = 0x10000u; c &= 0x07u; }\n"
            "    else return UINT32_MAX;\n"
            "    if (n < len) return UINT32_MAX;\n"
            "    for (uint32_t i = 1u; i < len; i++) {\n"
            "        unsigned char b = (unsigned char)p[i];\n"
            "        if ((b & 0xC0u) != 0x80u) return UINT32_MAX;\n"
            "        c = (c << 6) | (b & 0x3Fu);\n"
            "    }\n"
            "    if (c < least || c > 0x10FFFFu || (c >= 0xD800u && c <= 0xDFFFu))\n"
            "        return UINT32_MAX;\n"
            "    *w = len;\n"
            "    return c;\n"
            "}\n\n", g->fn);

    if (g->need_word)
        sb_fmt(b,
            "static bool %S__w(unsigned char c)\n"
            "{\n"
            "    return (c >= '0' && c <= '9') || ((c | 32) >= 'a' && (c | 32) <= 'z')\n"
            "        || c == '_';\n"
            "}\n\n", g->fn);
}

bool rx_emit_backtrack(Arena *a, Sb *b, Str fn_name, Str pat)
{
    const char *err  = NULL;
    Node       *root = rx_parse(a, pat, &err);
    if (!root || !fits(root, &err)) return false;

    Gen g = {a, fn_name, 0, NULL, NULL, false, false};
    g.last = &g.first;
    Str entry = fn_node(&g, root, (Str){0}, 0);

    sb_fmt(b, "// pattern \"%Q\"\n", pat);
    gen_support(&g, b);

    for (Fn *f = g.first; f; f = f->next) {
        sb_fmt(b, "static bool %S(", f->name);
        gen_params(b, f->nb, false);
        sb_cstr(b, ");\n");
    }
    for (Fn *f = g.first; f; f = f->next) {
        sb_fmt(b, "\nstatic bool %S(", f->name);
        gen_params(b, f->nb, true);
        sb_cstr(b, ")\n{\n    if (++bt_steps > BT_BUDGET) return false;\n");
        sb_str(b, sb_done(&f->body, a));
        sb_cstr(b, "}\n");
    }

    sb_fmt(b, "\n[[maybe_unused]] static bool %S([[maybe_unused]] const char *p,"
              " [[maybe_unused]] uint32_t n)\n{\n", fn_name);
    unsigned char lead;
    if (!entry.n) {
        sb_cstr(b, "    return true;\n");
    } else if (anchored(root)) {
        sb_fmt(b, "    return %S(p, n, 0u);\n", entry);
    } else if (first_byte(root, &lead)) {
        sb_cstr(b, "    for (uint32_t at = 0u; at < n; at++) {\n"
                   "        const char *q = (const char *)memchr(p + at, ");
        gen_cp(b, lead);
        sb_fmt(b, ", n - at);\n"
                  "        if (!q) return false;\n"
                  "        at = (uint32_t)(q - p);\n"
                  "        if (%S(p, n, at)) return true;\n"
                  "    }\n"
                  "    return false;\n", entry);
    } else {
        sb_fmt(b, "    uint32_t at = 0u;\n"
                  "    for (;;) {\n"
                  "        if (%S(p, n, at)) return true;\n"
                  "        if (at >= n) return false;\n"
                  "        at++;\n"
                  "        while (at < n && ((unsigned char)p[at] & 0xC0) == 0x80) at++;\n"
                  "    }\n", entry);
    }
    sb_cstr(b, "}\n");
    return true;
}
