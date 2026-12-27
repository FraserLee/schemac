// Differential test of the pattern compiler. Random patterns from the supported
// grammar are compiled by src/rx.c, both to the automaton and to the simulation
// that stands in for one too large to emit, and by the backtracking generator it
// replaced, into a program that runs the three on random subjects and requires
// the same answer from each. Half the units of a subject are the code points
// either side of a bound of the pattern's classes, the rest any kind of unit at
// all. Some subjects are drawn here and answered by rx_matches too, which the
// three must then agree with. Where backtracking takes too long to answer, the
// other two must agree with each other.
//
//     rx_diff SEED PATTERNS SUBJECTS FILE
//
// writes the program to FILE, with SUBJECTS subjects for each of PATTERNS
// patterns; it takes the seed for its subjects on its command line. A pattern
// either generator refuses is drawn again.
#include "rx_backtrack.c"

#include <stdio.h>

static uint64_t rng;

static uint32_t rnd(uint32_t n)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return (uint32_t)(rng % n);
}

static const char *pick(const char *const *v, size_t n) { return v[rnd((uint32_t)n)]; }
#define PICK(v) pick(v, sizeof v / sizeof *v)

// Weighted towards the letters the subjects are mostly made of.
static const char *const lits[] = {
    "a", "a", "a", "a", "b", "b", "c", "-", "_", " ", "#", "0", "A", "x",
    "\xc3\xa9", "\xf0\x9f\x98\x80", "\\n", "\\.", "\\u00e9", "\\x41", "\\$", "\\(",
    "\\uD83D\\uDE00", "{", "}", "]",
};
static const char *const classes[] = {
    ".", "[ab]", "[^a]", "[a-c]", "[^]", "[\xc3\xa9-\xc3\xaa]", "[^\\W]", "[\\d\\s]",
    "[^#]", "\\d", "\\D", "\\w", "\\W", "\\s", "\\S", "[\\uD83D\\uDE00-\\uD83D\\uDE02]",
    "[^\\s\\S]", "[\\w-]", "[a\\-z]", "[^\\n]", "[\\x00-\\x7f]", "[^\\x00-\\x7f]",
    "[^ab]", "[a\xc3\xa9]", "[^\xc3\xa9]", "[]",
    "\\p{L}", "[\\p{sc=Greek}_-]", "[^\\p{Sk}a]", "\\P{Sc}", "[^\\p{Sc}\\x00-\\x7f]",
    "\\p{White_Space}", "[\\u{1F600}-\\u{1F602}]",
};
static const char *const anchors[] = {"^", "$", "\\b", "\\B"};

// Every kind of unit: ASCII, multibyte, line terminators, and malformed bytes.
static const char *const units[] = {
    "a", "a", "a", "a", "b", "b", "c", "-", "_", " ", "#", "0", "A", "x", "\n", "\r",
    ".", "$", "(", "{", "}", "]", "\xc3\xa9", "\xc3\xaa", "\xf0\x9f\x98\x80",
    "\xf0\x9f\x98\x81", "\xe2\x80\xa8", "\xc2\xa0", "\x80", "\xbf", "\xc3", "\xff",
    "\xe2\x82", "\xed\xa0\x80", "\xc0\xaf", "\xf0\x9f\x98",
};

enum { EDGES = 40, HERE = 24 }; // edge units at most; subjects answered here

// The body of a C string literal, with ? escaped so that no ?? forms a trigraph.
static void lit(Sb *b, Str s)
{
    for (ptrdiff_t j = 0; j < s.n; j++)
        if (s.p[j] == '?') sb_cstr(b, "\\?");
        else sb_fmt(b, "%Q", (Str){s.p + j, 1});
}

static void quant(Sb *b)
{
    int m = (int)rnd(rnd(5) ? 4 : 8), k = (int)rnd(3); // now and then a counted loop
    switch (rnd(14)) {
    case 0: sb_ch(b, '*'); break;
    case 1: sb_ch(b, '+'); break;
    case 2: sb_ch(b, '?'); break;
    case 3: sb_fmt(b, "{%d}", m); break;
    case 4: sb_fmt(b, "{%d,}", m); break;
    case 5: sb_fmt(b, "{%d,%d}", m, m + k); break;
    case 6: sb_ch(b, '*'); break;
    default: return;
    }
    if (!rnd(4)) sb_ch(b, '?');
}

static void alt(Sb *b, int depth);

static void atom(Sb *b, int depth)
{
    uint32_t r = rnd(depth > 0 ? 11 : 8);
    if (r < 4)      sb_cstr(b, PICK(lits));
    else if (r < 7) sb_cstr(b, PICK(classes));
    else if (r < 8) { sb_cstr(b, PICK(anchors)); return; }
    else {
        sb_cstr(b, rnd(2) ? "(" : "(?:");
        alt(b, depth - 1);
        sb_ch(b, ')');
    }
    quant(b);
}

static void alt(Sb *b, int depth)
{
    int nalt = rnd(4) ? 1 : 2 + (int)rnd(2);
    for (int i = 0; i < nalt; i++) {
        if (i) sb_ch(b, '|');
        for (int j = 0, n = (int)rnd(5); j < n; j++) atom(b, depth);
    }
}

// The code points either side of every bound of the pattern's classes, where an
// off-by-one in a range test would show, or of as many as there is room for.
static int edges(Arena *a, Str pat, Str *out)
{
    const char *err = NULL;
    Node       *root = rx_parse(a, pat, &err);
    Nfa         f = {.a = a, .ins = New(a, Ins, nfa_size(root) + 1),
                     .lab = New(a, Lab, nfa_size(root) + 1)};
    f.root = comp(&f, root, ins(&f, I_MATCH, 0, -1, -1));
    Alpha al = alphabet(a, &f);
    int   n  = 0;
    for (int32_t k = 1; k < al.niv && n < EDGES; k++) {
        int32_t i = 2 * al.niv <= EDGES ? k : 1 + (int32_t)rnd((uint32_t)al.niv - 1);
        for (uint32_t c = al.cut[i] - 1; c <= al.cut[i] && c <= 0x10FFFF; c++)
            if (c < 0xD800 || c > 0xDFFF) out[n++] = utf8_enc(a, c);
    }
    if (!n) out[n++] = S("a");
    return n;
}

static Str subject(Arena *a, const Str *edge, int nedge)
{
    Sb b = sb_new(a);
    for (uint32_t k = 0, len = rnd(15); k < len; k++)
        sb_str(&b, rnd(2) ? edge[rnd((uint32_t)nedge)] : str_from(PICK(units)));
    return sb_done(&b, a);
}

int main(int argc, char **argv)
{
    if (argc != 5) die("usage: rx_diff SEED PATTERNS SUBJECTS FILE");
    rng = strtoull(argv[1], NULL, 10) * 0x9E3779B97F4A7C15u | 1;
    int count = atoi(argv[2]), subjects = atoi(argv[3]);

    Arena    a = arena_new((size_t)1 << 30);
    Sb       b = sb_new(&a), table = sb_new(&a);
    RxTable *tables = NULL;
    int      refused = 0, unfit = 0;
    sb_fmt(&b,
        "// Generated by tests/rx_diff.c: bt* are the backtracking generator's\n"
        "// matchers, lt* src/rx.c's, st* its simulations, and here* subjects\n"
        "// rx_matches answered.\n"
        "#include <stdint.h>\n#include <stddef.h>\n#include <string.h>\n"
        "#include <stdlib.h>\n\n#include \"check.h\"\n\n"
        "struct Here { const char *s; uint32_t n; bool want; };\n\n"
        "static unsigned long bt_steps;\n"
        "enum { BT_BUDGET = 1000000 };\n\n");

    for (int i = 0; i < count;) {
        Sb pb = sb_new(&a);
        alt(&pb, 3);
        Str pat = sb_done(&pb, &a);
        if (rx_check(&a, pat)) { refused++; continue; }

        Sb  nb = sb_new(&a);
        sb_fmt(&nb, "bt%d", i);
        if (!rx_emit_backtrack(&a, &b, sb_done(&nb, &a), pat)) { unfit++; continue; }
        nb = sb_new(&a);
        sb_fmt(&nb, "lt%d", i);
        rx_emit(&a, &b, &tables, sb_done(&nb, &a), pat);
        nb = sb_new(&a);
        sb_fmt(&nb, "st%d", i);
        gen_sim(&a, &b, sb_done(&nb, &a), parse_or_die(&a, pat, "rx_diff"));

        Str edge[2 * EDGES];
        int nedge = edges(&a, pat, edge);
        sb_fmt(&b, "static const char *const edge%d[] = {", i);
        for (int j = 0; j < nedge; j++) { sb_ch(&b, '"'); lit(&b, edge[j]); sb_cstr(&b, "\", "); }
        sb_fmt(&b, "};\nstatic const struct Here here%d[] = {\n", i);
        for (int j = 0; j < HERE; j++) {
            Str s = subject(&a, edge, nedge);
            sb_cstr(&b, "    {\"");
            lit(&b, s);
            sb_fmt(&b, "\", %du, %s},\n", (int)s.n, rx_matches(&a, pat, s) ? "true" : "false");
        }
        sb_cstr(&b, "};\n\n");
        sb_fmt(&table, "    {bt%d, lt%d, st%d, edge%d, sizeof edge%d / sizeof *edge%d, here%d, \"",
               i, i, i, i, i, i, i);
        lit(&table, pat);
        sb_cstr(&table, "\"},\n");
        i++;
    }
    fprintf(stderr, "rx_diff: %d patterns (%d refused, %d too big for the old generator)\n",
            count, refused, unfit);

    sb_cstr(&b,
        "typedef bool Matcher(const char *, uint32_t);\n\n"
        "static const struct {\n"
        "    Matcher           *bt, *lt, *st;\n"
        "    const char *const *edge; // units at the bounds of the pattern's classes\n"
        "    uint32_t           nedge;\n"
        "    const struct Here *here;\n"
        "    const char        *pat;\n"
        "} pats[] = {\n");
    sb_str(&b, sb_done(&table, &a));
    sb_cstr(&b, "};\n\nstatic const char *const units[] = {\n");
    for (size_t j = 0; j < sizeof units / sizeof *units; j++) {
        sb_cstr(&b, "    \"");
        lit(&b, str_from(units[j]));
        sb_cstr(&b, "\",\n");
    }
    sb_fmt(&b,
        "};\n\n"
        "// An exact-sized copy, so a read past the end is a sanitizer error.\n"
        "static bool run(Matcher *m, const char *s, uint32_t n)\n"
        "{\n"
        "    char *c = (char *)malloc(n ? n : 1);\n"
        "    memcpy(c, s, n);\n"
        "    bool got = m(c, n);\n"
        "    free(c);\n"
        "    return got;\n"
        "}\n\n"
        "// Backtracking's answer, or -1 when it gave up.\n"
        "static int run_bt(Matcher *m, const char *s, uint32_t n)\n"
        "{\n"
        "    bt_steps = 0;\n"
        "    bool got = run(m, s, n);\n"
        "    return bt_steps > BT_BUDGET ? -1 : got;\n"
        "}\n\n"
        "static void fail(const char *pat, const char *s, uint32_t n, const char *why)\n"
        "{\n"
        "    failures++;\n"
        "    fprintf(stderr, \"\\n  /%%s/ on \\\"\", pat);\n"
        "    for (uint32_t k = 0; k < n; k++)\n"
        "        fprintf(stderr, (unsigned char)s[k] >= 0x20 && (unsigned char)s[k] < 0x7f\n"
        "                        ? \"%%c\" : \"\\\\x%%02x\", (unsigned char)s[k]);\n"
        "    fprintf(stderr, \"\\\": %%s\", why);\n"
        "}\n\n"
        "static uint64_t rng;\n\n"
        "static uint32_t rnd(uint32_t n)\n"
        "{\n"
        "    rng ^= rng << 13;\n"
        "    rng ^= rng >> 7;\n"
        "    rng ^= rng << 17;\n"
        "    return (uint32_t)(rng %% n);\n"
        "}\n\n"
        "int main(int argc, char **argv)\n"
        "{\n"
        "    rng = (argc > 1 ? strtoull(argv[1], NULL, 10) : 1) * 0x9E3779B97F4A7C15u | 1;\n"
        "    char buf[64];\n"
        "    int  matched = 0, unanswered = 0;\n"
        "    for (size_t i = 0; i < sizeof pats / sizeof *pats; i++) {\n"
        "        for (int j = 0; j < %d; j++) {\n"
        "            const struct Here *h = &pats[i].here[j];\n"
        "            int  bt = run_bt(pats[i].bt, h->s, h->n);\n"
        "            bool lt = run(pats[i].lt, h->s, h->n), st = run(pats[i].st, h->s, h->n);\n"
        "            checks++;\n"
        "            unanswered += bt < 0;\n"
        "            if (lt != st || (bt >= 0 && bt != lt))\n"
        "                fail(pats[i].pat, h->s, h->n, \"the matchers differ\");\n"
        "            else if (lt != h->want) fail(pats[i].pat, h->s, h->n, \"rx_matches differs\");\n"
        "        }\n"
        "        for (int j = 0; j < %d; j++) {\n"
        "            uint32_t n = 0, len = rnd(15);\n"
        "            for (uint32_t k = 0; k < len; k++) {\n"
        "                const char *u = rnd(2) ? pats[i].edge[rnd(pats[i].nedge)]\n"
        "                                       : units[rnd(sizeof units / sizeof *units)];\n"
        "                memcpy(buf + n, u, strlen(u));\n"
        "                n += (uint32_t)strlen(u);\n"
        "            }\n"
        "            int  bt  = run_bt(pats[i].bt, buf, n);\n"
        "            bool got = run(pats[i].lt, buf, n), sim = run(pats[i].st, buf, n);\n"
        "            checks++;\n"
        "            matched += got;\n"
        "            unanswered += bt < 0;\n"
        "            if (got != sim)\n"
        "                fail(pats[i].pat, buf, n, got ? \"automaton matched, simulation did not\"\n"
        "                                              : \"simulation matched, automaton did not\");\n"
        "            else if (bt >= 0 && bt != got)\n"
        "                fail(pats[i].pat, buf, n, got ? \"automaton matched, backtracking did not\"\n"
        "                                              : \"backtracking matched, automaton did not\");\n"
        "        }\n"
        "    }\n"
        "    if (!failures) printf(\"%%d matched, %%d too slow to backtrack, \", matched, unanswered);\n"
        "    return check_report();\n"
        "}\n", (int)HERE, subjects);

    Str   out = sb_done(&b, &a);
    FILE *f   = fopen(argv[4], "wb");
    if (!f) die("cannot write %s", argv[4]);
    if (fwrite(out.p, 1, (size_t)out.n, f) != (size_t)out.n) die("short write on %s", argv[4]);
    fclose(f);
    return 0;
}
