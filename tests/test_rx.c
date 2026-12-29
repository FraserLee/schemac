// Test the parser and rx_matches, then write a program that tests the emitted matchers.
//     test_rx FILE [SEED [PATTERNS [EMITTED]]]
// Random patterns are judged by the backtracker below. EMITTED of them go in FILE.
#include "rx.c"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "check.h"

static const char *const accepts[] = {
    "[a\\-z]", "\\n\\r\\t\\f\\v\\0", "\\.\\*\\+\\?\\(\\)\\[\\]\\{\\}\\|\\^\\$\\/\\-\\\\",
    "a{b", "a}", "]", "a{1000000", "a{1,x}", "a??",
    // Counted loops use a fixed number of states. The last two need all 1024.
    "(a|b){1000}", "^[0-9a-f]{4000}$", "(a|b)*a(a|b){12}", "[ab]*a[ab]{9}$",
    "a{100000}", "(a{1000}){100}", "(\\p{Lu}\\p{Ll}){60000}",
    "\\p{Uppercase_Letter}", "\\p{punct}", "\\p{gc=Nd}", "\\p{General_Category=Decimal_Number}",
    "\\p{Script_Extensions=Deva}", "\\p{sc=Qaac}", "\\p{Emoji_Presentation}", "\\p{ExtPict}",
    "[^\\P{L}\\d]", "[\\p{L}-]", "\\u{000010FFFF}",
};

static const struct { const char *pat, *why; } rejects[] = {
    {"a\\1",        "backreference"},
    {"\\k<x>",      "named backreference"},
    {"(?=a)",       "lookahead"},
    {"(?!a)",       "lookahead"},
    {"(?<=a)",      "lookbehind"},
    {"(?<!a)",      "lookbehind"},
    {"(?<x>a)",     "named group"},
    {"(?i)a",       "group extension"},
    {"\\p",         "needs a property in braces"},
    {"\\pL",        "needs a property in braces"},
    {"\\p{L",       "needs a property in braces"},
    {"\\p{}",       "\"\" is not a Unicode property"},
    {"\\p{letter}", "\"letter\" is not a Unicode property"},
    {"[\\P{ L}]",   "\" L\" is not a Unicode property"},
    {"\\p{L Letter}", "\"L Letter\" is not a Unicode property"},
    {"\\p{WSpace}", "\"WSpace\" is not a Unicode property"},
    {"\\p{Script}", "\"Script\" is not a Unicode property"},
    {"\\p{Greek}",  "\"Greek\" is a script"},
    {"\\p{sc=greek}", "\"greek\" is not a script"},
    {"\\p{scx=}",   "\"\" is not a script"},
    {"\\p{gc=Greek}", "\"Greek\" is not a general category"},
    {"\\p{Alpha=Yes}", "\"Alpha\" is not a Unicode property that takes a value"},
    {"\\p{RGI_Emoji}", "\"RGI_Emoji\" is a property of strings"},
    {"[\\p{L}-z]",  "cannot bound a range"},
    {"[a-\\p{L}]",  "cannot bound a range"},
    {"\\u{}",       "needs hex digits"},
    {"\\u{41",      "needs hex digits"},
    {"\\u{110000}", "past U+10FFFF"},
    {"\\u{D83D}\\u{DE00}", "lone surrogate"},
    {"\\uD800",     "lone surrogate"},
    {"\\uDC00x",    "lone surrogate"},
    {"\\q",         "not a supported escape"},
    {"\\",          "ends in a backslash"},
    {"\\x4",        "two hex digits"},
    {"\\u41",       "four hex digits"},
    {"\\c1",        "needs a letter"},
    {"\\01",        "octal"},
    {"a**",         "cannot be quantified"},
    {"a*+",         "cannot be quantified"},
    {"*a",          "nothing to repeat"},
    {"{2}",         "nothing to repeat"},
    {"a*{2}",       "nothing to repeat"},
    {"^*",          "anchor cannot be quantified"},
    {"\\b*",        "anchor cannot be quantified"},
    {"a{3,2}",      "out of order"},
    {"a{100001}",   "too large"},
    {"(ab){100000}", "too large once its repetitions are written out"},
    {"((a{2,}){1000}){100}", "too large once its repetitions are written out"},
    {"[z-a]",       "out of order"},
    {"[a-\\d]",     "cannot bound a range"},
    {"[\\d-z]",     "cannot bound a range"},
    {"[",           "unterminated"},
    {"[a",          "unterminated"},
    {"(a",          "unbalanced ("},
    {"a)",          "unbalanced )"},
    {"\xff",        "not valid UTF-8"},
    {"(((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((a)))))))))))))"
     ")))))))))))))))))))))))))))))))))))))))))))))))))))", "nests too deeply"},
};

// Each subject starts with + if it matches, or - if not.
static const struct { const char *pat, *subj[7]; } cases[] = {
    {"^a", {"+a", "-ba"}}, {"a", {"+ba", "-bb"}}, {"a$", {"+ba", "-ab", "-a\n"}},
    {"^a$", {"+a", "-aa"}}, {"abc", {"+xxabcyy", "-xxabyy"}}, {"foo", {"+barfoo", "-barfo"}},
    {"", {"+", "+x"}}, {"$", {"+", "+a"}}, {"^$", {"+", "-x"}},
    {"^ab|cd$", {"+abx", "+xcd", "-xab", "-cdx"}}, {"^[abc]$", {"+b", "-d"}},
    {"^[a-c]$", {"+c", "-d"}}, {"^[^a-c]$", {"+d", "-b"}}, {"^[a\\-z]$", {"+-", "-b"}},
    {"^[\\]]$", {"+]"}}, {"^[\\d]$", {"+5"}}, {"^\\d$", {"+5"}}, {"^\\D$", {"-5", "+a"}},
    {"^\\w+$", {"+a_9"}}, {"^\\w$", {"--"}}, {"^\\W$", {"+\xc3\xa9"}},
    {"^\\s$", {"+ ", "+\t", "+\xc2\xa0", "-x"}}, {"^[\\D\\s]$", {"+a", "-7"}},
    {"^[^\\W]$", {"+x", "--"}}, {"^[^]$", {"+\n", "-ab"}}, {"[]", {"-"}}, {"a|[]", {"+a"}},
    {"^.$", {"+\xc3\xa9", "-\n", "-\r", "+\xf0\x9f\x98\x80"}}, {"^..$", {"-\xc3\xa9"}},
    {"^[^a]$", {"+\xc3\xa9"}}, {"^[^\xc3\xa9]$", {"-\xc3\xa9"}}, {"^[^#]$", {"-\xc3"}},
    {"^\xc3\xa9$", {"+\xc3\xa9"}}, {"^\\u00e9$", {"+\xc3\xa9"}},
    {"^\\uD83D\\uDE00$", {"+\xf0\x9f\x98\x80"}},
    {"^[\xc3\xa9-\xc3\xaa]$", {"+\xc3\xa9", "-\xc3\xab"}}, {"^[^a]*$", {"+\xc3\xa9\xc3\xa9"}},
    {"\xc3\xa9", {"+x\xc3\xa9y", "-x\xc3\xab y"}}, {"^\\x41$", {"+A"}}, {"^\\cA$", {"+\x01"}},
    {"^a\\tb$", {"+a\tb"}}, {"^\\.$", {"+.", "-x"}}, {"^\\$$", {"+$"}}, {"^a{b$", {"+a{b"}},
    {"^(ab|cd)$", {"+cd", "-ad"}}, {"^a(b|c)d$", {"+acd", "-ad"}},
    {"^(?:ab)+$", {"+abab", "-aba"}}, {"^((a|b)c)+$", {"+acbc", "-acb"}},
    {"^(a|ab)+c$", {"+ababc", "-abab"}}, {"^a*$", {"+", "+aaa"}}, {"^a+$", {"-", "+a"}},
    {"^a?b$", {"+b", "+ab", "-aab"}}, {"^a{3}$", {"+aaa", "-aa", "-aaaa"}},
    {"^a{2,}$", {"+aa", "-a"}}, {"^a{2,4}$", {"+aa", "+aaaa", "-a", "-aaaaa"}},
    {"^(ab){2,3}$", {"+abab", "+ababab", "-ab", "-abababab"}},
    {"^(ab)*$", {"+ababab", "-aba", "+"}}, {"a*ab", {"+aab"}}, {"^a*ab$", {"+aaab"}},
    {"^a*a$", {"+a"}}, {"^[0-9]*5$", {"+12345", "-1234"}}, {"(ab)*abc", {"+ababc"}},
    {"^.*b$", {"+abcb", "-abc"}}, {"^[^#]*#$", {"+ab#", "-ab"}}, {"^a*?b$", {"+aaab", "-aaa"}},
    {"a+?", {"+aaa"}}, {"^a{2,3}?$", {"+aaa"}}, {"(a*)*b", {"+b", "+aab"}}, {"(a*)*c", {"-ab"}},
    {"^(a*)*$", {"+aaa"}}, {"^(a|)*$", {"+aa"}}, {"((a*)*)*b", {"+b", "+aaab"}},
    {"((a*)*)*c", {"-aab"}}, {"^(a?b?)*$", {"+abba", "-abc"}}, {"^(){0,2}$", {"+"}},
    {"^(|a)*$", {"+aa"}}, {"(?:^)*a", {"+ba"}}, {"(?:\\b)+a", {"-ba"}}, {"(?:$){2,3}", {"+x"}},
    {"(?:^|b)+a", {"+ba"}}, {"^()*a$", {"+a"}},
    {"\\bfoo\\b", {"+a foo b", "-afoo b", "-a foob"}}, {"\\Bfoo", {"+afoo", "-a foo"}},
    {"^\\ba", {"+ab"}}, {"a\\b", {"+a-", "-ab"}}, {"a\\B", {"+ab"}},
    {"\\b\xc3\xa9", {"+a\xc3\xa9"}}, {"\\B\xc3\xa9", {"-a\xc3\xa9", "+-\xc3\xa9"}},
    {"\\b", {"+z", "+Z", "+9", "+_", "-@[`{/:"}},
    {"^\\B$", {"+"}}, {"^\\b", {"-"}}, {"\\B", {"-a\x80\x80" "b", "+\x80", "+a\x80"}},
    {"^[0-9a-f]{8}$", {"+deadbeef", "-deadbee", "-deadbeefa", "-deadbeeg"}},
    {"^(?:[ab]{6}|[ab]*c)", {"+c", "-abab"}}, {"a{3}", {"+aabaaa", "-aabaab"}},
    {"^(?:[a-z]{2}\\.){2}$", {"+ab.cd.", "-ab.c."}},
    {"^abc.def", {"+abcxdef", "-abcxde", "-abdxdef"}},
    {"x\\.json$", {"+a.x.json", "-a.x.jsonx"}},
    {"\xc3\xa9{2}", {"+a\xc3\xa9\xc3\xa9" "b", "-a\xc3\xa9\xc3\xa8"}},
    {"a\\?\\?\\(", {"+xa?\?("}},
    {"^.{3}$", {"+\xc3\xa9\xf0\x9f\x98\x80x", "-\xc3\xa9\xf0\x9f\x98x"}},
    {"^\\p{L}+$", {"+a\xc3\xa9\xce\xbb\xe6\xbc\xa2\xf0\x9d\x92\x9c", "-a1", "-a\xc2\xb7", "-a\x80"}},
    {"^\\P{L}+$", {"+1 \xc2\xb7", "-1\xce\xbb", "-1\xff"}}, {"^[^\\p{L}]$", {"-\x80", "+-"}},
    {"^\\p{Lu}", {"+\xce\x9b\xce\xbb", "-\xce\xbb\xce\x9b"}},
    {"\\p{Script=Greek}", {"+abc \xce\xbb", "-abc \xd0\xbb"}},
    {"^[\\p{L}\\p{N}_-]+$", {"+\xc3\xa9t\xc3\xa9_2-\xd9\xa3", "-a b"}},
    {"^\\p{sc=Deva}$", {"-\xe0\xa5\xa4"}}, {"^\\p{scx=Deva}$", {"+\xe0\xa5\xa4"}},
    {"^\\p{scx=Zyyy}$", {"-\xe0\xa5\xa4"}}, {"^\\p{Assigned}$", {"+a", "-\xcd\xb8"}},
    {"^\\p{Any}$", {"+\xf4\x8f\xbf\xbf", "-\xff"}}, {"^\\p{ASCII}+$", {"+az~", "-a\xc3\xa9"}},
    {"^\\p{Cs}$", {"-\xed\xa0\x80"}}, {"\\p{sc=Hrkt}", {"-\xe3\x83\xbc"}},
    {"^\\p{Emoji}$", {"+\xf0\x9f\x98\x80", "+7"}},
    {"\\b\\p{L}\\b", {"-\xc3\xa9", "+\xc3\xa9 a"}}, {"\\B\\P{L}", {"+\xc3\xa9\xe2\x82\xac"}},
    {"\\B|\\p{L}", {"+a"}},
    {"^\\p{Lu}\\p{L}{2,8}$", {"+\xc3\x89t\xc3\xa9", "-\xc3\xa9t\xc3\xa9"}},
    {"^(\\p{L}{4000}|b)", {"-ab", "+b"}}, {"\\p{L}{20000}|b", {"+ab"}},
    {"\\p{L}{20000}|\\d", {"-ab"}}, {"^\\u{1F600}$", {"+\xf0\x9f\x98\x80"}},
    {"^[\\u{41}-\\u{0043}]$", {"+B"}}, {"^a{20000}$", {"-aaaa"}}, {"a{20000}|b", {"+ab"}},
    {".*a.{30}", {"+a0123456789012345678901234567890", "-a01234567890123456789012345678"}},
    {"[ab]*a[ab]{10}$", {"+babbbbbbbbbb", "-abbbbbbbbbbb"}},
    {"\\b(\\w+\\s){20}x", {"+a b c d e f g h i j k l m n o p q r s t x", "-a b c d e f g h i j k l m n o p q r s t"}},
    {"^[^#]*#?$", {"+", "+path/to", "+path#", "-a#b", "+#", "+\xc3\xa9#"}},
    {"^[A-Za-z_][-A-Za-z0-9._]*$", {"+schemac_x9.-", "+A", "-9bad", "-has space", "-", "-a\xc3\xa9"}},
};

// Repeat unit reps times, then append tail. These patterns stress nested
// repetition and backtracking on long inputs.
static const struct { const char *pat, *unit; int reps; const char *tail; } longs[] = {
    {"^(a+)+b$",          "a",         30000,   "-"},
    {"^(a+)+b$",          "a",         30000,   "+b"},
    {"^(([a-z])+.)+[A-Z]([a-z])+$", "a", 30000, "-!"},
    {"(a*)*b",            "a",         1 << 16, "-"},
    {"^(ab|cd)*$",        "abcd",      1 << 14, "-a"},
    {"^(?:[^#]|#.)*$",    "#\xc3\xa9", 1 << 14, "+"},
    {"^a{30000}$",        "a",         30000,   "+"},
    {"^a{30000}$",        "a",         29999,   "-"},
    {"^(a+)+b{1000}$",    "a",         30000,   "-"},
    {"^(\\p{L}+)+$",      "\xc3\xa9",  1 << 16, "-!"},
};

static const struct { const char *pat, *names[5]; bool only; } onlys[] = {
    {"^[xyz]$", {"z", "x", "y"}, true}, {"^[xyz]$", {"x", "y"}, false},
    {"^[xy]$", {"y", "xy", "x", "w", "x"}, true}, {"^[xyz]$", {"x", "y", "y"}, false},
    {"[xyz]", {"x", "y", "z"}, false}, {"^x", {"x"}, false}, {"x$", {"x"}, false},
    {"^x|^y$", {"x", "y"}, false}, {"^(foo|ba[rz])$", {"foo", "bar", "baz"}, true},
    {"^(foo|ba[rz])$", {"foo", "bar", "ba"}, false}, {"^ab?$", {"a", "ab"}, true},
    {"^ab?$", {"ab"}, false}, {"^x*$", {"", "x", "xx"}, false}, {"^x*y$", {"y", "xy"}, false},
    {"^$", {""}, true}, {"^$", {"x"}, false}, {"^$", {}, false}, {"", {""}, false},
    {"^x?$", {"x"}, false}, {"^x?$", {"x", ""}, true}, {"[]", {}, true}, {"a^", {"a"}, true},
    {"^(x|a[])$", {"x"}, true}, {"^(x|a*[])$", {"x"}, true}, {"^a{2,3}$", {"aaa", "aa"}, true},
    {"^a{2,4}$", {"aaa", "aa"}, false}, {"^(a{2}){2}$", {"aaaa"}, true},
    {"^[\xc3\xa9\xc3\xaa]$", {"\xc3\xaa", "\xc3\xa9"}, true},
    {"^[\xc3\xa9-\xc3\xab]$", {"\xc3\xa9", "\xc3\xab"}, false},
    {"^\\u{1F600}?e$", {"e", "\xf0\x9f\x98\x80" "e"}, true}, {"^.$", {"a", "\xff"}, false},
    {"^\\bx\\b$", {"x"}, true}, {"^x\\B", {"x"}, false}, {"^x\\By$", {"xy"}, true},
    {"^x\\by$", {}, true}, {"^\\d$", {"0", "1", "2", "3", "4"}, false},
    {"^a{20000}$", {"a"}, false},
};

// --- the backtracker ---------------------------------------------------------

// It shares only the parser with the matchers.

static const char *subj, *subj_end;
static int         steps;

enum { STEPS = 100000 }; // after which it has no answer

// What follows a node: the rest of the sequence, or of the repetition, it is in.
typedef struct Then Then;
struct Then {
    const Node *in;
    int32_t     done;
    const char *at;
    const Then *then;
};

static bool match(const Node *x, const char *p, const Then *k);

static bool resume(const Then *k, const char *p)
{
    if (!k) return true;
    const Node *x = k->in;
    Then        next = {x, k->done + 1, p, k->then};
    if (x->kind == N_CAT)
        return k->done == x->nkids ? resume(k->then, p) : match(x->kids[k->done], p, &next);
    if (k->done > x->min && p == k->at) return false; // an empty repeat gets nowhere
    if ((x->max < 0 || k->done < x->max) && match(x->sub, p, &next)) return true;
    return k->done >= x->min && resume(k->then, p);
}

static bool word_at(const char *p)
{
    return p >= subj && p < subj_end &&
           ((*p >= '0' && *p <= '9') || ((*p | 32) >= 'a' && (*p | 32) <= 'z') || *p == '_');
}

static bool match(const Node *x, const char *p, const Then *k)
{
    if (++steps > STEPS) return false;
    switch (x->kind) {
    case N_BOL:  return p == subj && resume(k, p);
    case N_EOL:  return p == subj_end && resume(k, p);
    case N_WORD: return (word_at(p - 1) != word_at(p)) != x->neg && resume(k, p);
    case N_LIT:
        return subj_end - p >= x->lit.n && !memcmp(p, x->lit.p, (size_t)x->lit.n) &&
               resume(k, p + x->lit.n);
    case N_CLASS: {
        P ps = {.p = p, .end = subj_end};
        uint32_t c;
        if (p == subj_end || !pat_cp(&ps, &c)) return false;
        bool in = false;
        for (int32_t i = 0; i < x->nranges; i++) in |= c >= x->ranges[i].lo && c <= x->ranges[i].hi;
        return in != x->neg && resume(k, ps.p);
    }
    case N_ALT:
        for (int32_t i = 0; i < x->nkids; i++)
            if (match(x->kids[i], p, k)) return true;
        return false;
    }
    return resume(&(Then){x, 0, p, k}, p);
}

// Whether s matches, or -1 for no answer.
static int backtrack(const Node *root, Str s)
{
    subj     = s.p;
    subj_end = s.p + s.n;
    steps    = 0;
    for (const char *p = subj; p <= subj_end; p++) {
        if (p > subj && p < subj_end && (*p & 0xC0) == 0x80) continue;
        if (match(root, p, nullptr)) return true;
    }
    return steps > STEPS ? -1 : false;
}

// --- random patterns ---------------------------------------------------------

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

static const char *const units[] = {
    "a", "a", "a", "a", "b", "b", "c", "-", "_", " ", "#", "0", "A", "x", "\n", "\r",
    ".", "$", "(", "{", "}", "]", "\xc3\xa9", "\xc3\xaa", "\xf0\x9f\x98\x80",
    "\xf0\x9f\x98\x81", "\xe2\x80\xa8", "\xc2\xa0", "\x80", "\xbf", "\xc3", "\xff",
    "\xe2\x82", "\xed\xa0\x80", "\xc0\xaf", "\xf0\x9f\x98",
};

enum { EDGES = 40, SUBJECTS = 60 };

static void quant(Sb *b)
{
    int m = (int)rnd(rnd(5) ? 4 : 8), k = (int)rnd(3);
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

// Sample both sides of each class boundary.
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

// Half the units sit at the bounds of the pattern's classes.
static Str subject(Arena *a, const Str *edge, int nedge)
{
    Sb b = sb_new(a);
    for (uint32_t k = 0, len = rnd(15); k < len; k++)
        sb_str(&b, rnd(2) ? edge[rnd((uint32_t)nedge)] : str_from(PICK(units)));
    return sb_done(&b, a);
}

// --- the tests ---------------------------------------------------------------

static Sb       code, rows; // of the program
static RxTable *tables;
static int      n_pats;

static void put_lit(Sb *b, Str s)
{
    sb_ch(b, '"');
    for (ptrdiff_t j = 0; j < s.n; j++)
        if (s.p[j] == '?') sb_cstr(b, "\\?"); // no trigraphs
        else sb_fmt(b, "%Q", (Str){s.p + j, 1});
    sb_cstr(b, "\", ");
}

static void emit(Arena *a, const char *pat)
{
    Str p = str_from(pat);
    Sb  dfa = sb_new(a), sim = sb_new(a);
    sb_fmt(&dfa, "dfa%d", ++n_pats);
    sb_fmt(&sim, "sim%d", n_pats);
    rx_emit(a, &code, &tables, sb_done(&dfa, a), p);
    gen_sim(a, &code, &tables, sb_done(&sim, a), parse_or_die(a, p, "test_rx"));
}

static void try(Arena *a, const char *pat, bool want, const char *unit, int reps, Str tail,
                bool emitted)
{
    ptrdiff_t u = (ptrdiff_t)strlen(unit), n = u * reps;
    Str       s = {New(a, char, n + tail.n), n + tail.n};
    for (ptrdiff_t i = 0; i < n; i++) s.p[i] = unit[i % u];
    memcpy(s.p + n, tail.p, (size_t)tail.n);
    checks++;
    if (rx_matches(a, str_from(pat), s) != want) {
        failures++;
        fprintf(stderr, "\n  rx_matches is wrong: /%s/ on %d of \"%s\", then \"%.*s\"",
                pat, reps, unit, (int)tail.n, tail.p);
    }
    if (!emitted) return;
    sb_fmt(&rows, "    {dfa%d, sim%d, %s, ", n_pats, n_pats, want ? "true" : "false");
    put_lit(&rows, str_from(pat));
    put_lit(&rows, str_from(unit));
    sb_fmt(&rows, "%d, ", reps);
    put_lit(&rows, tail);
    sb_fmt(&rows, "%d},\n", (int)tail.n);
}

static void test_cases(Arena *a)
{
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        const Node *root = parse_or_die(a, str_from(cases[i].pat), "test_rx");
        emit(a, cases[i].pat);
        for (const char *const *s = cases[i].subj; *s; s++) {
            Str t    = str_from(*s + 1);
            int slow = backtrack(root, t);
            CHECK(slow < 0 || slow == (**s == '+'));
            try(a, cases[i].pat, **s == '+', "", 0, t, true);
        }
    }
    for (size_t i = 0; i < sizeof longs / sizeof *longs; i++) {
        emit(a, longs[i].pat);
        try(a, longs[i].pat, *longs[i].tail == '+', longs[i].unit, longs[i].reps,
            str_from(longs[i].tail + 1), true);
    }
}

static void test_random(Arena *a, int patterns, int emitted)
{
    for (int i = 0; i < patterns;) {
        Sb b = sb_new(a);
        alt(&b, 3);
        Str pat = sb_done(&b, a);
        if (rx_check(a, pat)) continue;

        Str         edge[2 * EDGES];
        int         nedge = edges(a, pat, edge);
        const Node *root  = parse_or_die(a, pat, "test_rx");
        if (i < emitted) emit(a, pat.p);
        for (int j = 0; j < SUBJECTS; j++) {
            Str s    = subject(a, edge, nedge);
            int want = backtrack(root, s);
            if (want >= 0) try(a, pat.p, want, "", 0, s, i < emitted);
        }
        i++;
    }
}

static void test_parser(Arena *a)
{
    for (size_t i = 0; i < sizeof accepts / sizeof *accepts; i++) {
        const char *why = rx_check(a, str_from(accepts[i]));
        if (why) fprintf(stderr, "\n  /%s/ was refused: %s", accepts[i], why);
        CHECK(!why);
    }
    for (size_t i = 0; i < sizeof rejects / sizeof *rejects; i++) {
        const char *why = rx_check(a, str_from(rejects[i].pat));
        bool        ok  = why && strstr(why, rejects[i].why);
        if (!ok)
            fprintf(stderr, "\n  /%s/ gave \"%s\", wanted \"%s\"",
                    rejects[i].pat, why ? why : "(accepted)", rejects[i].why);
        CHECK(ok);
    }
}

static void test_only(Arena *a)
{
    for (size_t i = 0; i < sizeof onlys / sizeof *onlys; i++) {
        Str     names[5];
        int32_t n = 0;
        for (; n < 5 && onlys[i].names[n]; n++) names[n] = str_from(onlys[i].names[n]);
        bool ok = rx_only(a, str_from(onlys[i].pat), names, n) == onlys[i].only;
        if (!ok) fprintf(stderr, "\n  rx_only is wrong: row %zu, /%s/", i, onlys[i].pat);
        CHECK(ok);
    }
}

static int count_of(const char *s, const char *what)
{
    int n = 0;
    for (; (s = strstr(s, what)); s++) n++;
    return n;
}

static const char *emitted_code(Arena *a, const char *const *pats)
{
    RxTable *own = nullptr;
    Sb       b   = sb_new(a);
    char     name[] = "a";
    for (; *pats; pats++, name[0]++) rx_emit(a, &b, &own, str_from(name), str_from(*pats));
    return sb_done(&b, a).p;
}

// Large repetitions stay small, classes share one table, and the header carries the
// Unicode licence once, if it has Unicode data.
static void test_emitted_size(Arena *a)
{
    CHECK(strlen(emitted_code(a, (const char *[]){"^[0-9a-f]{4000}$", nullptr})) < 1000);
    CHECK(strlen(emitted_code(a, (const char *[]){"^a{100000}$", nullptr})) < 6000);
    CHECK(!strstr(emitted_code(a, (const char *[]){"^[a-z]+$", nullptr}), ucd_licence()));

    const char *s = emitted_code(a, (const char *[]){
        "^\\p{L}+$", "^[^\\p{L}][\\p{L}\\d_-]*\\P{L}$", "^\\p{White_Space}*$",
        "\\p{L}.{0,40}[^\\p{L}].{400}$", nullptr});
    CHECK(count_of(s, "static const uint64_t") == 1);
    CHECK(count_of(s, ucd_licence()) == 1);
}

// Each code point has exactly one general category and one script.
static void test_properties(Arena *a)
{
    const char *err;
    for (int by_script = 0; by_script < 2; by_script++) {
        int64_t size = 0;
        Sb      all  = sb_new(a);
        sb_ch(&all, '[');
        for (Prop q = {}; prop_next(&q);) {
            if (q.kind != (by_script ? 's' : 'c')) continue;
            Str name = {(char *)q.names, (ptrdiff_t)strcspn(q.names, " ")};
            if (!by_script && (name.n == 1 || str_eq(name, S("LC")))) continue;
            Sb one = sb_new(a);
            sb_fmt(&one, by_script ? "\\p{sc=%S}" : "\\p{%S}", name);
            Str p = sb_done(&one, a);
            sb_str(&all, p);
            const Node *x = rx_parse(a, p, &err);
            for (int32_t k = 0; k < x->nranges; k++) size += x->ranges[k].hi - x->ranges[k].lo + 1;
        }
        sb_ch(&all, ']');
        const Node *x = rx_parse(a, sb_done(&all, a), &err);
        CHECK(size == 0x110000);
        CHECK(x->nranges == 1 && x->ranges[0].lo == 0 && x->ranges[0].hi == 0x10FFFF);
    }
    const Node *l = rx_parse(a, S("\\p{L}"), &err);
    const Node *m = rx_parse(a, S("[\\p{Lu}\\p{Ll}\\p{Lt}\\p{Lm}\\p{Lo}]"), &err);
    CHECK(l->nranges == m->nranges &&
          !memcmp(l->ranges, m->ranges, (size_t)l->nranges * sizeof *l->ranges));
}

static const char head[] =
    "// Generated by tests/test_rx.c.\n"
    "#include <stdint.h>\n#include <string.h>\n#include <stdlib.h>\n\n#include \"check.h\"\n\n";

static const char tail[] =
    "};\n\n"
    "int main(void)\n"
    "{\n"
    "    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {\n"
    "        size_t   u = strlen(rows[i].unit), at = u * rows[i].reps;\n"
    "        uint32_t n = (uint32_t)(at + rows[i].ntail);\n"
    "        char    *s = malloc(n + !n); // exact, so that ASan sees an overread\n"
    "        for (size_t k = 0; k < at; k++) s[k] = rows[i].unit[k % u];\n"
    "        memcpy(s + at, rows[i].tail, rows[i].ntail);\n"
    "        bool dfa = rows[i].dfa(s, n), sim = rows[i].sim(s, n);\n"
    "        if (dfa != rows[i].want || sim != rows[i].want)\n"
    "            fprintf(stderr, \"\\n  /%s/ on %zu of \\\"%s\\\", then \\\"%s\\\"\", rows[i].pat,\n"
    "                    rows[i].reps, rows[i].unit, rows[i].tail);\n"
    "        CHECK(dfa == rows[i].want);\n"
    "        CHECK(sim == rows[i].want);\n"
    "        free(s);\n"
    "    }\n"
    "    return check_report();\n"
    "}\n";

int main(int argc, char **argv)
{
    Arena a        = arena_new((size_t)1 << 31);
    int   patterns = argc > 3 ? atoi(argv[3]) : 300, emitted = argc > 4 ? atoi(argv[4]) : 40;
    rng  = (argc > 2 ? strtoull(argv[2], nullptr, 10) : 1) * 0x9E3779B97F4A7C15u | 1;
    code = sb_new(&a);
    rows = sb_new(&a);

    test_parser(&a);
    test_properties(&a);
    test_emitted_size(&a);
    test_cases(&a);
    test_only(&a);
    test_random(&a, patterns, emitted);

    FILE *f = fopen(argv[1], "wb");
    fprintf(f, "%s%s\nstatic const struct {\n"
               "    bool (*dfa)(const char *, uint32_t), (*sim)(const char *, uint32_t);\n"
               "    bool want;\n    const char *pat, *unit;\n    size_t reps;\n"
               "    const char *tail;\n    size_t ntail;\n} rows[] = {\n%s%s",
            head, sb_done(&code, &a).p, sb_done(&rows, &a).p, tail);
    fclose(f);
    return check_report();
}
