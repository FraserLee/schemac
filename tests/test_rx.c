// With no arguments, test the parser and rx_matches. The other modes write C tests:
//     --emit FILE                            the emitted matchers
//     --emit-sim FILE                        the same, all simulated
//     --diff SEED PATTERNS SUBJECTS FILE     random patterns against a backtracker
#include "rx.c"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "check.h"

static const char *const accepts[] = {
    "", "a", "^a$", "a|b", "(a)(b)", "(?:ab)+", "a{0,3}", "a{3,}", "a{1000}",
    ".", "[a-z]", "[^a-z]", "[^]", "[\\]]", "[a\\-z]", "[\\d\\s\\w]", "[\\D]",
    "\\d\\D\\w\\W\\s\\S", "\\b\\B", "\\n\\r\\t\\f\\v\\0", "\\x41", "\\u0041",
    "\\uD83D\\uDE00", "\\cA", "\\.\\*\\+\\?\\(\\)\\[\\]\\{\\}\\|\\^\\$\\/\\-\\\\",
    "a{b", "a}", "]", "a{1000000", "a{1,x}", "(a*)*", "((a*)*)*", "a*?", "a+?", "a??", "a{2,3}?",
    "^[^#]*#?$", "^[A-Za-z_][-A-Za-z0-9._]*$", "(a|b){64}", "é", "[é-ê]", "[^\\W]",
    // Counted loops use a fixed number of states. The last case needs all 1024.
    "(a|b){1000}", "^[0-9a-f]{4000}$", "(a|b)*a(a|b){12}", "[ab]*a[ab]{9}$",
    // Larger automata fall back to simulation.
    "a{100000}", ".*a.{30}", "[ab]*a[ab]{10}$", "(a{1000}){100}",
    "\\p{L}", "\\P{Lu}", "\\p{Uppercase_Letter}", "\\p{punct}", "\\p{gc=Nd}",
    "\\p{General_Category=Decimal_Number}", "\\p{Script=Greek}", "\\p{sc=Grek}",
    "\\p{Script_Extensions=Deva}", "\\p{scx=Zyyy}", "\\p{sc=Qaac}", "\\p{Any}", "\\p{ASCII}",
    "\\p{Assigned}", "\\p{Alpha}", "\\p{space}", "\\p{Emoji_Presentation}", "\\p{ExtPict}",
    "[\\p{L}\\p{N}_-]", "[^\\P{L}\\d]", "[\\p{L}-]", "\\u{41}", "[\\u{1F600}-\\u{1F64F}]",
    "\\u{000010FFFF}", "^\\p{L}{1,4000}$", "(\\p{Lu}\\p{Ll}){60000}",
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

// Use n = -1 for NUL-terminated input.
static const struct { const char *pat, *subj; int n; bool want; } cases[] = {
    {"^a",       "a",        -1, true},  {"^a",       "ba",       -1, false},
    {"a",        "ba",       -1, true},  {"a",        "bb",       -1, false},
    {"a$",       "ba",       -1, true},  {"a$",       "ab",       -1, false},
    {"^a$",      "a",        -1, true},  {"^a$",      "aa",       -1, false},
    {"abc",      "xxabcyy",  -1, true},  {"abc",      "xxabyy",   -1, false},
    {"foo",      "barfoo",   -1, true},  {"foo",      "barfo",    -1, false},
    {"",         "",          0, true},  {"",         "x",        -1, true},
    {"$",        "",          0, true},  {"$",        "a",        -1, true},
    {"^$",       "",          0, true},  {"^$",       "x",        -1, false},
    {"a$",       "a\n",      -1, false},
    {"^ab|cd$",  "abx",      -1, true},  {"^ab|cd$",  "xcd",      -1, true},
    {"^ab|cd$",  "xab",      -1, false}, {"^ab|cd$",  "cdx",      -1, false},

    {"^[abc]$",  "b",        -1, true},  {"^[abc]$",  "d",        -1, false},
    {"^[a-c]$",  "c",        -1, true},  {"^[a-c]$",  "d",        -1, false},
    {"^[^a-c]$", "d",        -1, true},  {"^[^a-c]$", "b",        -1, false},
    {"^[a\\-z]$","-",        -1, true},  {"^[a\\-z]$","b",        -1, false},
    {"^[\\]]$",  "]",        -1, true},  {"^[\\d]$",  "5",        -1, true},
    {"^\\d$",    "5",        -1, true},  {"^\\D$",    "5",        -1, false},
    {"^\\D$",    "a",        -1, true},  {"^\\w+$",   "a_9",      -1, true},
    {"^\\w$",    "-",        -1, false}, {"^\\W$",    "\xc3\xa9", -1, true},
    {"^\\s$",    " ",        -1, true},  {"^\\s$",    "\t",       -1, true},
    {"^\\s$",    "\xc2\xa0", -1, true},  {"^\\s$",    "x",        -1, false},
    {"^[\\D\\s]$","a",       -1, true},  {"^[\\D\\s]$","7",       -1, false},
    {"^[^\\W]$", "x",        -1, true},  {"^[^\\W]$", "-",        -1, false},
    {"^[^]$",    "\n",       -1, true},  {"^[^]$",    "ab",       -1, false},
    {"[]",       "",          0, false}, {"a|[]",     "a",        -1, true},

    {"^.$",      "\xc3\xa9", -1, true},  {"^..$",     "\xc3\xa9", -1, false},
    {"^.$",      "\n",       -1, false}, {"^.$",      "\r",       -1, false},
    {"^[^a]$",   "\xc3\xa9", -1, true},  {"^[^\xc3\xa9]$", "\xc3\xa9", -1, false},
    {"^[^#]$",   "\xc3",     -1, false}, // malformed UTF-8 is in no class
    {"^\xc3\xa9$", "\xc3\xa9", -1, true},
    {"^\\u00e9$","\xc3\xa9", -1, true},  {"^\\uD83D\\uDE00$", "\xf0\x9f\x98\x80", -1, true},
    {"^.$",      "\xf0\x9f\x98\x80", -1, true},
    {"^[\xc3\xa9-\xc3\xaa]$", "\xc3\xa9", -1, true},
    {"^[\xc3\xa9-\xc3\xaa]$", "\xc3\xab", -1, false},
    {"^[^a]*$", "\xc3\xa9\xc3\xa9", -1, true},
    {"\xc3\xa9",     "x\xc3\xa9y",  -1, true},  {"\xc3\xa9", "x\xc3\xab  y", -1, false},
    {"^\\x41$",  "A",        -1, true},  {"^\\cA$",   "\x01",     -1, true},
    {"^a\\tb$",  "a\tb",     -1, true},  {"^\\.$",    ".",        -1, true},
    {"^\\.$",    "x",        -1, false}, {"^\\$$",    "$",        -1, true},
    {"^a{b$",    "a{b",      -1, true},

    {"^(ab|cd)$","cd",       -1, true},  {"^(ab|cd)$","ad",       -1, false},
    {"^a(b|c)d$","acd",      -1, true},  {"^a(b|c)d$","ad",       -1, false},
    {"^(?:ab)+$","abab",     -1, true},  {"^(?:ab)+$","aba",      -1, false},
    {"^((a|b)c)+$","acbc",   -1, true},  {"^((a|b)c)+$","acb",    -1, false},
    {"^(a|ab)+c$","ababc",   -1, true},  {"^(a|ab)+c$","abab",    -1, false},

    {"^a*$",     "",          0, true},  {"^a*$",     "aaa",      -1, true},
    {"^a+$",     "",          0, false}, {"^a+$",     "a",        -1, true},
    {"^a?b$",    "b",        -1, true},  {"^a?b$",    "ab",       -1, true},
    {"^a?b$",    "aab",      -1, false},
    {"^a{3}$",   "aaa",      -1, true},  {"^a{3}$",   "aa",       -1, false},
    {"^a{3}$",   "aaaa",     -1, false},
    {"^a{2,}$",  "aa",       -1, true},  {"^a{2,}$",  "a",        -1, false},
    {"^a{2,4}$", "aa",       -1, true},  {"^a{2,4}$", "aaaa",     -1, true},
    {"^a{2,4}$", "a",        -1, false}, {"^a{2,4}$", "aaaaa",    -1, false},
    {"^(ab){2,3}$","abab",   -1, true},  {"^(ab){2,3}$","ababab",  -1, true},
    {"^(ab){2,3}$","ab",     -1, false}, {"^(ab){2,3}$","abababab",-1, false},
    {"^(ab)*$",  "ababab",   -1, true},  {"^(ab)*$",  "aba",      -1, false},
    {"^(ab)*$",  "",          0, true},

    {"a*ab",     "aab",      -1, true},  {"^a*ab$",   "aaab",     -1, true},
    {"^a*a$",    "a",        -1, true},  {"^[0-9]*5$","12345",    -1, true},
    {"^[0-9]*5$","1234",     -1, false}, {"(ab)*abc", "ababc",    -1, true},
    {"^.*b$",    "abcb",     -1, true},  {"^.*b$",    "abc",      -1, false},
    {"^[^#]*#$", "ab#",      -1, true},  {"^[^#]*#$", "ab",       -1, false},

    // lazy quantifiers accept the same strings as greedy ones
    {"^a*?b$",   "aaab",     -1, true},  {"^a*?b$",   "aaa",      -1, false},
    {"a+?",      "aaa",      -1, true},  {"^a{2,3}?$","aaa",      -1, true},

    // Stop repeating when an iteration consumes no input.
    {"(a*)*b",   "b",        -1, true},  {"(a*)*b",   "aab",      -1, true},
    {"(a*)*c",   "ab",       -1, false}, {"^(a*)*$",  "aaa",      -1, true},
    {"^(a|)*$",  "aa",       -1, true},  {"((a*)*)*b","b",        -1, true},
    {"((a*)*)*b","aaab",     -1, true},  {"((a*)*)*c","aab",      -1, false},
    {"^(a?b?)*$","abba",     -1, true},  {"^(a?b?)*$","abc",      -1, false},
    {"^(){0,2}$", "",         0, true},  {"^(|a)*$",  "aa",       -1, true},
    {"(?:^)*a",  "ba",       -1, true},  {"(?:\\b)+a", "ba",      -1, false},
    {"(?:$){2,3}", "x",      -1, true},  {"(?:^|b)+a", "ba",      -1, true},
    {"^()*a$",   "a",        -1, true},

    {"\\bfoo\\b","a foo b",  -1, true},  {"\\bfoo\\b","afoo b",   -1, false},
    {"\\bfoo\\b","a foob",   -1, false}, {"\\Bfoo",   "afoo",     -1, true},
    {"\\Bfoo",   "a foo",    -1, false}, {"^\\ba",    "ab",       -1, true},

    {"a\\b",     "a-",       -1, true},  {"a\\b",     "ab",       -1, false},
    {"a\\B",     "ab",       -1, true},  {"\\b\xc3\xa9", "a\xc3\xa9", -1, true},
    {"\\B\xc3\xa9", "a\xc3\xa9", -1, false}, {"\\B\xc3\xa9", "-\xc3\xa9", -1, true},
    {"^\\B$",    "",          0, true},  {"^\\b",     "",          0, false},

    // A match cannot start at a stray continuation byte.
    {"\\B",      "a\x80\x80" "b", -1, false}, {"\\B", "\x80",   -1, true},
    {"\\B",      "a\x80",   -1, true},

    {"^[0-9a-f]{8}$", "deadbeef",  -1, true},  {"^[0-9a-f]{8}$", "deadbee",  -1, false},
    {"^[0-9a-f]{8}$", "deadbeefa", -1, false}, {"^[0-9a-f]{8}$", "deadbeeg", -1, false},
    {"^(?:[ab]{6}|[ab]*c)", "c", -1, true},
    {"^(?:[ab]{6}|[ab]*c)", "abab", -1, false},
    {"a{3}",     "aabaaa",   -1, true},  {"a{3}",     "aabaab",   -1, false},
    {"^(?:[a-z]{2}\\.){2}$", "ab.cd.", -1, true},
    {"^(?:[a-z]{2}\\.){2}$", "ab.c.",  -1, false},
    {"^abc.def", "abcxdef",  -1, true},  {"^abc.def", "abcxde",   -1, false},
    {"^abc.def", "abdxdef",  -1, false}, {"x\\.json$", "a.x.json", -1, true},
    {"x\\.json$", "a.x.jsonx", -1, false},
    {"\xc3\xa9{2}", "a\xc3\xa9\xc3\xa9" "b", -1, true},
    {"\xc3\xa9{2}", "a\xc3\xa9\xc3\xa8", -1, false},
    {"a\\?\\?\\(", "xa?\?(", -1, true},  // no trigraph in the emitted literal
    {"^.{3}$",   "\xc3\xa9\xf0\x9f\x98\x80x", -1, true},
    {"^.{3}$",   "\xc3\xa9\xf0\x9f\x98x",      -1, false},

    {"^\\p{L}+$",  "a\xc3\xa9\xce\xbb\xe6\xbc\xa2\xf0\x9d\x92\x9c", -1, true},
    {"^\\p{L}+$",  "a1",       -1, false}, {"^\\p{L}+$",  "a\xc2\xb7",    -1, false},
    {"^\\p{L}+$",  "a\x80",    -1, false}, {"^\\P{L}+$",  "1 \xc2\xb7",   -1, true},
    {"^\\P{L}+$",  "1\xce\xbb", -1, false}, {"^\\P{L}+$", "1\xff",        -1, false},
    {"^[^\\p{L}]$", "\x80",    -1, false}, {"^[^\\p{L}]$", "-",           -1, true},
    {"^\\p{Lu}",   "\xce\x9b\xce\xbb", -1, true}, {"^\\p{Lu}", "\xce\xbb\xce\x9b", -1, false},
    {"\\p{Script=Greek}", "abc \xce\xbb", -1, true}, {"\\p{Script=Greek}", "abc \xd0\xbb", -1, false},
    {"^[\\p{L}\\p{N}_-]+$", "\xc3\xa9t\xc3\xa9_2-\xd9\xa3", -1, true},
    {"^[\\p{L}\\p{N}_-]+$", "a b",  -1, false},
    {"^\\p{sc=Deva}$",  "\xe0\xa5\xa4", -1, false}, // danda: Common, but used in Devanagari
    {"^\\p{scx=Deva}$", "\xe0\xa5\xa4", -1, true},  {"^\\p{scx=Zyyy}$", "\xe0\xa5\xa4", -1, false},
    {"^\\p{Assigned}$", "a",   -1, true},  {"^\\p{Assigned}$", "\xcd\xb8", -1, false},
    {"^\\p{Any}$",  "\xf4\x8f\xbf\xbf", -1, true}, {"^\\p{Any}$", "\xff",  -1, false},
    {"^\\p{ASCII}+$", "az~",   -1, true},  {"^\\p{ASCII}+$", "a\xc3\xa9", -1, false},
    {"^\\p{Cs}$",   "\xed\xa0\x80", -1, false}, // a surrogate is not UTF-8
    {"\\p{sc=Hrkt}", "\xe3\x83\xbc", -1, false},
    {"^\\p{Emoji}$", "\xf0\x9f\x98\x80", -1, true}, {"^\\p{Emoji}$", "7", -1, true},
    {"\\b\\p{L}\\b", "\xc3\xa9", -1, false}, {"\\b\\p{L}\\b", "\xc3\xa9 a", -1, true},
    {"\\B\\P{L}",   "\xc3\xa9\xe2\x82\xac", -1, true}, {"\\B|\\p{L}", "a", -1, true},
    {"^\\p{Lu}\\p{L}{2,8}$", "\xc3\x89t\xc3\xa9", -1, true},
    {"^\\p{Lu}\\p{L}{2,8}$", "\xc3\xa9t\xc3\xa9", -1, false},
    {"^(\\p{L}{4000}|b)", "ab",  -1, false}, {"^(\\p{L}{4000}|b)", "b", -1, true},
    {"\\p{L}{20000}|b", "ab",  -1, true},  {"\\p{L}{20000}|\\d", "ab", -1, false},
    {"^\\u{1F600}$", "\xf0\x9f\x98\x80", -1, true}, {"^[\\u{41}-\\u{0043}]$", "B", -1, true},

    {"^a{20000}$", "aaaa",   -1, false}, {"a{20000}|b", "ab",     -1, true},
    {".*a.{30}",  "a0123456789012345678901234567890", -1, true},
    {".*a.{30}",  "a01234567890123456789012345678",   -1, false},
    {"[ab]*a[ab]{10}$", "babbbbbbbbbb", -1, true},
    {"[ab]*a[ab]{10}$", "abbbbbbbbbbb", -1, false},
    {"\\b(\\w+\\s){20}x", "a b c d e f g h i j k l m n o p q r s t x", -1, true},
    {"\\b(\\w+\\s){20}x", "a b c d e f g h i j k l m n o p q r s t", -1, false},

    {"^[^#]*#?$",            "",            0, true},
    {"^[^#]*#?$",            "path/to",    -1, true},
    {"^[^#]*#?$",            "path#",      -1, true},
    {"^[^#]*#?$",            "a#b",        -1, false},
    {"^[^#]*#?$",            "#",          -1, true},
    {"^[^#]*#?$",            "\xc3\xa9#",  -1, true},
    {"^[A-Za-z_][-A-Za-z0-9._]*$", "schemac_x9.-", -1, true},
    {"^[A-Za-z_][-A-Za-z0-9._]*$", "A",            -1, true},
    {"^[A-Za-z_][-A-Za-z0-9._]*$", "9bad",         -1, false},
    {"^[A-Za-z_][-A-Za-z0-9._]*$", "has space",    -1, false},
    {"^[A-Za-z_][-A-Za-z0-9._]*$", "",              0, false},
    {"^[A-Za-z_][-A-Za-z0-9._]*$", "a\xc3\xa9",    -1, false},
};

// Repeat unit reps times, then append tail. These patterns stress nested
// repetition and backtracking on long inputs.
static const struct { const char *pat, *unit; int reps; const char *tail; bool want; } longs[] = {
    {"^(a+)+b$",          "a",     30000,   "",  false},
    {"^(a+)+b$",          "a",     30000,   "b", true},
    {"^(a|a)*b$",         "a",     30000,   "",  false},
    {"^(a|aa)+$",         "a",     30000,   "!", false},
    {"(x+x+)+y",          "x",     30000,   "",  false},
    {"^(\\w+\\s?)*$",     "word ", 6000,    "!", false},
    {"^(([a-z])+.)+[A-Z]([a-z])+$", "a", 30000, "!", false},
    {"(a*)*b",            "a",     1 << 20, "",  false},
    {"^(ab|cd)*$",        "abcd",  1 << 18, "",  true},
    {"^(ab|cd)*$",        "abcd",  1 << 18, "a", false},
    {"^(?:ab)*$",         "ab",    1 << 19, "",  true},
    {"^(?:[^#]|#.)*$",    "#\xc3\xa9", 1 << 18, "", true},
    {"^a{30000}$",        "a",     30000,   "",  true},
    {"^a{30000}$",        "a",     29999,   "",  false},
    {"a{1000}b",          "a",     3000,    "",  false},
    {"^(a+)+b{1000}$",    "a",     30000,   "",  false},
    {".*a.{30}",          "ab",    1 << 16, "",  true},
    {"^(\\p{L}+)+$",      "\xc3\xa9", 1 << 16, "!", false},
};

static int subj_len(int i)
{
    return cases[i].n >= 0 ? cases[i].n : (int)strlen(cases[i].subj);
}

static int matcher_for(int i)
{
    for (int j = 0; j < i; j++)
        if (strcmp(cases[j].pat, cases[i].pat) == 0) return j;
    return i;
}

// Escape ? to prevent trigraphs.
static void sb_lit(Sb *b, Str s)
{
    for (ptrdiff_t j = 0; j < s.n; j++)
        if (s.p[j] == '?') sb_cstr(b, "\\?");
        else sb_fmt(b, "%Q", (Str){s.p + j, 1});
}

static const char preamble[] =
    "#include <stdint.h>\n#include <stddef.h>\n#include <string.h>\n"
    "#include <stdlib.h>\n\n#include \"check.h\"\n\n"
    "typedef bool Matcher(const char *, uint32_t);\n\n"
    "// Exact allocation lets ASan catch overreads.\n"
    "static bool run(Matcher *m, const char *s, uint32_t n)\n"
    "{\n"
    "    char *buf = (char *)malloc(n ? n : 1);\n"
    "    memcpy(buf, s, n);\n"
    "    bool got = m(buf, n);\n"
    "    free(buf);\n"
    "    return got;\n"
    "}\n\n";

static void write_program(Arena *a, Sb *b, const char *path)
{
    Str   out = sb_done(b, a);
    FILE *f   = fopen(path, "wb");
    if (!f) die("cannot write %s", path);
    if (fwrite(out.p, 1, (size_t)out.n, f) != (size_t)out.n) die("short write on %s", path);
    fclose(f);
}

static void emit_matcher(Arena *a, Sb *b, const char *name, const char *pat, bool sim)
{
    static RxTable *tables;
    if (sim) gen_sim(a, b, str_from(name), parse_or_die(a, str_from(pat), "test_rx"));
    else rx_emit(a, b, &tables, str_from(name), str_from(pat));
    sb_ch(b, '\n');
}

static void emit_program(Arena *a, const char *path, bool sim)
{
    Sb b = sb_new(a);
    sb_cstr(&b, "// Generated by tests/test_rx.c.\n");
    sb_cstr(&b, preamble);

    int n = (int)(sizeof cases / sizeof *cases);
    for (int i = 0; i < n; i++) {
        if (matcher_for(i) != i) continue;
        char name[16];
        snprintf(name, sizeof name, "rx%d", i);
        emit_matcher(a, &b, name, cases[i].pat, sim);
    }

    int nl = (int)(sizeof longs / sizeof *longs);
    for (int i = 0; i < nl; i++) {
        char name[16];
        snprintf(name, sizeof name, "lr%d", i);
        emit_matcher(a, &b, name, longs[i].pat, sim);
    }
    sb_cstr(&b,
        "static const struct {\n"
        "    Matcher *m;\n"
        "    const char *pat, *unit;\n"
        "    int reps;\n"
        "    const char *tail;\n"
        "    bool want;\n"
        "} longs[] = {\n");
    for (int i = 0; i < nl; i++) {
        sb_fmt(&b, "    {lr%d, \"", i);
        sb_lit(&b, str_from(longs[i].pat));
        sb_cstr(&b, "\", \"");
        sb_lit(&b, str_from(longs[i].unit));
        sb_fmt(&b, "\", %d, \"", longs[i].reps);
        sb_lit(&b, str_from(longs[i].tail));
        sb_fmt(&b, "\", %s},\n", longs[i].want ? "true" : "false");
    }
    sb_cstr(&b, "};\n\n");

    sb_cstr(&b,
        "static const struct {\n"
        "    Matcher *m;\n"
        "    const char *pat, *subj;\n"
        "    uint32_t n;\n"
        "    bool want;\n"
        "} cases[] = {\n");
    for (int i = 0; i < n; i++) {
        sb_fmt(&b, "    {rx%d, \"", matcher_for(i));
        sb_lit(&b, str_from(cases[i].pat));
        sb_cstr(&b, "\", \"");
        sb_lit(&b, str_from(cases[i].subj));
        sb_fmt(&b, "\", %du, %s},\n", subj_len(i), cases[i].want ? "true" : "false");
    }
    sb_cstr(&b,
        "};\n\n"
        "int main(void)\n"
        "{\n"
        "    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {\n"
        "        bool got = run(cases[i].m, cases[i].subj, cases[i].n);\n"
        "        checks++;\n"
        "        if (got != cases[i].want) {\n"
        "            failures++;\n"
        "            fprintf(stderr, \"\\n  /%s/ on \\\"%s\\\": %s\", cases[i].pat,\n"
        "                    cases[i].subj, got ? \"matched\" : \"did not match\");\n"
        "        }\n"
        "    }\n"
        "    for (size_t i = 0; i < sizeof longs / sizeof *longs; i++) {\n"
        "        size_t u = strlen(longs[i].unit), t = strlen(longs[i].tail);\n"
        "        uint32_t n = (uint32_t)(u * (size_t)longs[i].reps + t);\n"
        "        char *s = (char *)malloc(n);\n"
        "        for (int r = 0; r < longs[i].reps; r++) memcpy(s + u * (size_t)r, longs[i].unit, u);\n"
        "        memcpy(s + n - t, longs[i].tail, t);\n"
        "        bool got = run(longs[i].m, s, n);\n"
        "        free(s);\n"
        "        checks++;\n"
        "        if (got != longs[i].want) {\n"
        "            failures++;\n"
        "            fprintf(stderr, \"\\n  /%s/ on %d of \\\"%s\\\": %s\", longs[i].pat,\n"
        "                    longs[i].reps, longs[i].unit, got ? \"matched\" : \"did not match\");\n"
        "        }\n"
        "    }\n"
        "    return check_report();\n"
        "}\n");

    write_program(a, &b, path);
}

static void test_accepts(Arena *a)
{
    for (size_t i = 0; i < sizeof accepts / sizeof *accepts; i++) {
        const char *why = rx_check(a, str_from(accepts[i]));
        if (why) fprintf(stderr, "\n  /%s/ was refused: %s", accepts[i], why);
        CHECK(why == NULL);
    }
}

static void test_rejects(Arena *a)
{
    for (size_t i = 0; i < sizeof rejects / sizeof *rejects; i++) {
        const char *why = rx_check(a, str_from(rejects[i].pat));
        bool        ok  = why && strstr(why, rejects[i].why);
        if (!ok)
            fprintf(stderr, "\n  /%s/ gave \"%s\", wanted \"%s\"",
                    rejects[i].pat, why ? why : "(accepted)", rejects[i].why);
        CHECK(ok);
    }
}

static void test_cases_compile(Arena *a)
{
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        const char *why = rx_check(a, str_from(cases[i].pat));
        if (why) fprintf(stderr, "\n  /%s/ was refused: %s", cases[i].pat, why);
        CHECK(why == NULL);
    }
}

// Each matcher must compile independently with only the three allowed headers.
static void test_emitted_shape(Arena *a)
{
    RxTable *tables = NULL;
    Sb       b      = sb_new(a);
    rx_emit(a, &b, &tables, S("only"), S("^(a|b)*[^#]{2,3}\\bx?$"));
    Str out = sb_done(&b, a);

    CHECK(strstr(out.p, "[[maybe_unused]] static bool only([[maybe_unused]] const char *p,"
                        " [[maybe_unused]] uint32_t n)") != NULL);
    CHECK(strstr(out.p, "only__cp") != NULL);
    CHECK(strstr(out.p, "#include") == NULL);
    CHECK(strstr(out.p, "malloc") == NULL);

    int fns = 0;
    for (const char *q = out.p; (q = strstr(q, "static ")); q++) fns++;
    CHECK(fns == 2);

    Sb plain = sb_new(a);
    rx_emit(a, &plain, &tables, S("abc"), S("^ab$"));
    CHECK(strstr(sb_done(&plain, a).p, "__cp") == NULL);

    // x{n} is one counted loop, however large n.
    Sb hex = sb_new(a);
    rx_emit(a, &hex, &tables, S("hex"), S("^[0-9a-f]{4000}$"));
    Str h = sb_done(&hex, a);
    CHECK(strstr(h.p, "while (++cnt < 4000u)") != NULL);
    CHECK(h.n < 1000);

    // The simulation uses two stack bits per instruction.
    Sb big = sb_new(a);
    rx_emit(a, &big, &tables, S("big"), S("^a{100000}$"));
    Str g = sb_done(&big, a);
    CHECK(strstr(g.p, "big__prog") != NULL);
    CHECK(strstr(g.p, "{-100000, 1, 1},") != NULL);
    CHECK(strstr(g.p, "uint64_t cur[1563] = {0}, nxt[1563];") != NULL);
    CHECK(strstr(g.p, "#include") == NULL);
    CHECK(g.n < 6000);
    fns = 0;
    for (const char *q = g.p; (q = strstr(q, "static ")); q++) fns++;
    CHECK(fns == 4); // the decoder, two tables and the matcher
}

static int count_of(const char *s, const char *what)
{
    int n = 0;
    for (; (s = strstr(s, what)); s++) n++;
    return n;
}

// Classes can share a range table despite ASCII differences or negation.
static void test_shared_tables(Arena *a)
{
    RxTable *tables = NULL;
    Sb       b      = sb_new(a);
    rx_emit(a, &b, &tables, S("x"), S("^\\p{L}+$"));
    CHECK(tables != NULL);
    rx_emit(a, &b, &tables, S("y"), S("^[^\\p{L}][\\p{L}\\d_-]*\\P{L}$"));
    rx_emit(a, &b, &tables, S("z"), S("^\\p{White_Space}*$"));
    Str out = sb_done(&b, a);
    CHECK(count_of(out.p, "static const uint64_t") == 1);
    CHECK(strstr(out.p, "static bool x__set0(uint32_t c)") != NULL);
    CHECK(out.n < 16000 + (ptrdiff_t)strlen(ucd_licence()));
}

// Include the Unicode license once if the header uses Unicode data.
static void test_licence(Arena *a)
{
    RxTable *tables = NULL;
    Sb       b      = sb_new(a);
    rx_emit(a, &b, &tables, S("w"), S("^[a-z]+$"));
    CHECK(tables == NULL);
    rx_emit(a, &b, &tables, S("x"), S("^\\p{ASCII_Hex_Digit}"));
    rx_emit(a, &b, &tables, S("y"), S("\\p{L}.{0,40}[^\\p{L}].{400}$"));
    rx_emit(a, &b, &tables, S("z"), S("^\\p{L}+$"));
    Str out = sb_done(&b, a);
    CHECK(strstr(out.p, "y__prog") != NULL);
    CHECK(count_of(out.p, ucd_licence()) == 1);
    CHECK(strstr(out.p, ucd_licence()) > strstr(out.p, "static bool w("));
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

static void test_matches_here(Arena *a)
{
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        Str  subj = {(char *)cases[i].subj, subj_len((int)i)};
        bool got  = rx_matches(a, str_from(cases[i].pat), subj);
        if (got != cases[i].want)
            fprintf(stderr, "\n  rx_matches /%s/ on \"%s\": %s", cases[i].pat, cases[i].subj,
                    got ? "matched" : "did not match");
        CHECK(got == cases[i].want);
    }
    for (size_t i = 0; i < sizeof longs / sizeof *longs; i++) {
        ptrdiff_t u = (ptrdiff_t)strlen(longs[i].unit), t = (ptrdiff_t)strlen(longs[i].tail);
        Str       s = {New(a, char, u * longs[i].reps + t), u * longs[i].reps + t};
        for (int r = 0; r < longs[i].reps; r++) memcpy(s.p + u * r, longs[i].unit, (size_t)u);
        memcpy(s.p + s.n - t, longs[i].tail, (size_t)t);
        CHECK(rx_matches(a, str_from(longs[i].pat), s) == longs[i].want);
    }
}

// --- the backtracker ---------------------------------------------------------

// Both generators share the rx.c parser. Keep subjects short: repeated groups
// consume stack and nested quantifiers can take exponential time. Matchers give up
// after BT_BUDGET calls.

enum { GROUP_COPIES = 64 }; // repeats of a group are unrolled; bound the code size

// Quantified literals and classes can scan iteratively.
static bool simple(const Node *x) { return x->kind == N_LIT || x->kind == N_CLASS; }

// A positive ASCII class needs only one byte.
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
    return true;
}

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

// A fixed first byte lets memchr skip impossible starts.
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

// Split functions where backtracking can retry a suffix from multiple positions.
// Each b parameter records the start of a nullable repeated group to detect
// iterations that consume no input. Repeated groups use one frame per iteration.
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

// Track fixed offsets relative to at to avoid updating it after each test.
static Str pos_at(Gen *g, int32_t off)
{
    return off ? text(g->a, "at + ", (uint32_t)off, "u") : S("at");
}

static Str pos_left(Gen *g, int32_t off)
{
    return off ? text(g->a, "n - at - ", (uint32_t)off, "u") : S("n - at");
}

static void gen_args(Sb *b, Str pos, int32_t nb)
{
    sb_fmt(b, "p, n, %S", pos);
    for (int32_t i = 0; i < nb; i++) sb_fmt(b, ", b%d", i);
}

// An empty continuation means success. Later alternatives are unreachable.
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

// Unroll bounded copies and loop over any unbounded tail.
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
    gen_call(&loop->body, k, S("at"), nb);
    return loop->name;
}

// Try end positions from longest to shortest.
static void gen_rep_simple(Gen *g, Sb *b, const Node *x, Str rest, int32_t nb,
                           int32_t off)
{
    const Node *s     = x->sub;
    bool        wide  = s->kind == N_CLASS && !cls_ascii(s);
    int32_t     w     = s->kind == N_LIT ? (int32_t)s->lit.n : 1;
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
                    return;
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
    if (kids[i]->kind == N_REP && !simple(kids[i]->sub))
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

static bool rx_emit_backtrack(Arena *a, Sb *b, Str fn_name, Str pat)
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

// --- the differential test ---------------------------------------------------

// Compare the automaton and simulation with the backtracker until its step
// limit, and a sample with rx_matches. Half the random units target character
// class boundaries. The compiled test takes a seed for its subjects.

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

enum { EDGES = 40, HERE = 24 };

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

static Str subject(Arena *a, const Str *edge, int nedge)
{
    Sb b = sb_new(a);
    for (uint32_t k = 0, len = rnd(15); k < len; k++)
        sb_str(&b, rnd(2) ? edge[rnd((uint32_t)nedge)] : str_from(PICK(units)));
    return sb_done(&b, a);
}

static void emit_diff(Arena *a, uint64_t seed, int count, int subjects, const char *path)
{
    rng = seed * 0x9E3779B97F4A7C15u | 1;

    Sb       b = sb_new(a), table = sb_new(a);
    RxTable *tables = NULL;
    int      refused = 0, unfit = 0;
    sb_cstr(&b,
        "// Generated by tests/test_rx.c. bt* uses backtracking, lt* the automaton\n"
        "// and st* the simulation. here* contains cases checked by rx_matches.\n");
    sb_cstr(&b, preamble);
    sb_cstr(&b,
        "struct Here { const char *s; uint32_t n; bool want; };\n\n"
        "static unsigned long bt_steps;\n"
        "enum { BT_BUDGET = 1000000 };\n\n");

    for (int i = 0; i < count;) {
        Sb pb = sb_new(a);
        alt(&pb, 3);
        Str pat = sb_done(&pb, a);
        if (rx_check(a, pat)) { refused++; continue; }

        Sb  nb = sb_new(a);
        sb_fmt(&nb, "bt%d", i);
        if (!rx_emit_backtrack(a, &b, sb_done(&nb, a), pat)) { unfit++; continue; }
        nb = sb_new(a);
        sb_fmt(&nb, "lt%d", i);
        rx_emit(a, &b, &tables, sb_done(&nb, a), pat);
        nb = sb_new(a);
        sb_fmt(&nb, "st%d", i);
        gen_sim(a, &b, sb_done(&nb, a), parse_or_die(a, pat, "rx_diff"));

        Str edge[2 * EDGES];
        int nedge = edges(a, pat, edge);
        sb_fmt(&b, "static const char *const edge%d[] = {", i);
        for (int j = 0; j < nedge; j++) { sb_ch(&b, '"'); sb_lit(&b, edge[j]); sb_cstr(&b, "\", "); }
        sb_fmt(&b, "};\nstatic const struct Here here%d[] = {\n", i);
        for (int j = 0; j < HERE; j++) {
            Str s = subject(a, edge, nedge);
            sb_cstr(&b, "    {\"");
            sb_lit(&b, s);
            sb_fmt(&b, "\", %du, %s},\n", (int)s.n, rx_matches(a, pat, s) ? "true" : "false");
        }
        sb_cstr(&b, "};\n\n");
        sb_fmt(&table, "    {bt%d, lt%d, st%d, edge%d, sizeof edge%d / sizeof *edge%d, here%d, \"",
               i, i, i, i, i, i, i);
        sb_lit(&table, pat);
        sb_cstr(&table, "\"},\n");
        i++;
    }
    fprintf(stderr, "rx_diff: %d patterns (%d refused, %d too big for the old generator)\n",
            count, refused, unfit);

    sb_cstr(&b,
        "static const struct {\n"
        "    Matcher           *bt, *lt, *st;\n"
        "    const char *const *edge; // units at the bounds of the pattern's classes\n"
        "    uint32_t           nedge;\n"
        "    const struct Here *here;\n"
        "    const char        *pat;\n"
        "} pats[] = {\n");
    sb_str(&b, sb_done(&table, a));
    sb_cstr(&b, "};\n\nstatic const char *const units[] = {\n");
    for (size_t j = 0; j < sizeof units / sizeof *units; j++) {
        sb_cstr(&b, "    \"");
        sb_lit(&b, str_from(units[j]));
        sb_cstr(&b, "\",\n");
    }
    sb_fmt(&b,
        "};\n\n"
        "// The backtracker returns -1 on budget exhaustion.\n"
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

    write_program(a, &b, path);
}

int main(int argc, char **argv)
{
    Arena a = arena_new((size_t)1 << 30);

    if (argc > 1) {
        const char *mode = argv[1];
        if (argc == 3 && strcmp(mode, "--emit") == 0) emit_program(&a, argv[2], false);
        else if (argc == 3 && strcmp(mode, "--emit-sim") == 0) emit_program(&a, argv[2], true);
        else if (argc == 6 && strcmp(mode, "--diff") == 0)
            emit_diff(&a, strtoull(argv[2], NULL, 10), atoi(argv[3]), atoi(argv[4]), argv[5]);
        else die("usage: test_rx [--emit FILE | --emit-sim FILE |"
                 " --diff SEED PATTERNS SUBJECTS FILE]");
        return 0;
    }

    test_accepts(&a);
    test_rejects(&a);
    test_cases_compile(&a);
    test_emitted_shape(&a);
    test_licence(&a);
    test_shared_tables(&a);
    test_properties(&a);
    test_matches_here(&a);

    return check_report();
}
