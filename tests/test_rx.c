// Pattern compilation: what the parser accepts, what it refuses, and what the
// emitted matchers and rx_matches answer. Run with no arguments to check the
// parser and rx_matches; with --emit FILE to write a C program that compiles the
// matchers for every match case below and runs them, or with --emit-sim FILE to
// have every one the simulation that stands in for an automaton too large to
// emit, which is reached through rx.c's internals.
#include "rx.c"

#include <stdio.h>
#include <string.h>

#include "check.h"

// --- what compiles -----------------------------------------------------------

static const char *const accepts[] = {
    "", "a", "^a$", "a|b", "(a)(b)", "(?:ab)+", "a{0,3}", "a{3,}", "a{1000}",
    ".", "[a-z]", "[^a-z]", "[^]", "[\\]]", "[a\\-z]", "[\\d\\s\\w]", "[\\D]",
    "\\d\\D\\w\\W\\s\\S", "\\b\\B", "\\n\\r\\t\\f\\v\\0", "\\x41", "\\u0041",
    "\\uD83D\\uDE00", "\\cA", "\\.\\*\\+\\?\\(\\)\\[\\]\\{\\}\\|\\^\\$\\/\\-\\\\",
    "a{b", "a}", "]", "a{1000000", "a{1,x}", "(a*)*", "((a*)*)*", "a*?", "a+?", "a??", "a{2,3}?",
    "^[^#]*#?$", "^[A-Za-z_][-A-Za-z0-9._]*$", "(a|b){64}", "é", "[é-ê]", "[^\\W]",
    // Bounded by the automaton, not by counts: a counted loop is one stretch of
    // code. Searching, only the earliest `a` of a run of (a|b) matters; the last
    // needs all 1024 states allowed.
    "(a|b){1000}", "^[0-9a-f]{4000}$", "(a|b)*a(a|b){12}", "[ab]*a[ab]{9}$",
    // Past the automaton's limits, the simulation.
    "a{100000}", ".*a.{30}", "[ab]*a[ab]{10}$", "(a{1000}){100}",
    // Unicode properties, by every kind of name.
    "\\p{L}", "\\P{Lu}", "\\p{Uppercase_Letter}", "\\p{punct}", "\\p{gc=Nd}",
    "\\p{General_Category=Decimal_Number}", "\\p{Script=Greek}", "\\p{sc=Grek}",
    "\\p{Script_Extensions=Deva}", "\\p{scx=Zyyy}", "\\p{sc=Qaac}", "\\p{Any}", "\\p{ASCII}",
    "\\p{Assigned}", "\\p{Alpha}", "\\p{space}", "\\p{Emoji_Presentation}", "\\p{ExtPict}",
    "[\\p{L}\\p{N}_-]", "[^\\P{L}\\d]", "[\\p{L}-]", "\\u{41}", "[\\u{1F600}-\\u{1F64F}]",
    "\\u{000010FFFF}", "^\\p{L}{1,4000}$", "(\\p{Lu}\\p{Ll}){60000}",
};

// The reason is matched as a substring, so these pin down which complaint comes out.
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
    {"\\p{WSpace}", "\"WSpace\" is not a Unicode property"}, // Unicode's, not ECMA-262's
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
    {"\\u{D83D}\\u{DE00}", "lone surrogate"}, // two code points, never a pair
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

// --- what matches ------------------------------------------------------------

// n is the subject length; -1 asks for strlen.
static const struct { const char *pat, *subj; int n; bool want; } cases[] = {
    // the search is unanchored unless the pattern says otherwise
    {"^a",       "a",        -1, true},  {"^a",       "ba",       -1, false},
    {"a",        "ba",       -1, true},  {"a",        "bb",       -1, false},
    {"a$",       "ba",       -1, true},  {"a$",       "ab",       -1, false},
    {"^a$",      "a",        -1, true},  {"^a$",      "aa",       -1, false},
    {"abc",      "xxabcyy",  -1, true},  {"abc",      "xxabyy",   -1, false},
    {"foo",      "barfoo",   -1, true},  {"foo",      "barfo",    -1, false},
    {"",         "",          0, true},  {"",         "x",        -1, true},
    {"$",        "",          0, true},  {"$",        "a",        -1, true},
    {"^$",       "",          0, true},  {"^$",       "x",        -1, false},
    {"a$",       "a\n",      -1, false}, // $ is the end of the subject, not a line
    {"^ab|cd$",  "abx",      -1, true},  {"^ab|cd$",  "xcd",      -1, true},
    {"^ab|cd$",  "xab",      -1, false}, {"^ab|cd$",  "cdx",      -1, false},

    // classes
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

    // one code point at a time, and never half of one
    {"^.$",      "\xc3\xa9", -1, true},  {"^..$",     "\xc3\xa9", -1, false},
    {"^.$",      "\n",       -1, false}, {"^.$",      "\r",       -1, false},
    {"^[^a]$",   "\xc3\xa9", -1, true},  {"^[^\xc3\xa9]$", "\xc3\xa9", -1, false},
    {"^[^#]$",   "\xc3",     -1, false}, // malformed UTF-8 is in no class
    {"^\xc3\xa9$", "\xc3\xa9", -1, true},
    {"^\\u00e9$","\xc3\xa9", -1, true},  {"^\\uD83D\\uDE00$", "\xf0\x9f\x98\x80", -1, true},
    {"^.$",      "\xf0\x9f\x98\x80", -1, true},  // an astral character is one code point
    {"^[\xc3\xa9-\xc3\xaa]$", "\xc3\xa9", -1, true},
    {"^[\xc3\xa9-\xc3\xaa]$", "\xc3\xab", -1, false},
    {"^[^a]*$", "\xc3\xa9\xc3\xa9", -1, true},
    {"\xc3\xa9",     "x\xc3\xa9y",  -1, true},  {"\xc3\xa9", "x\xc3\xab  y", -1, false},
    {"^\\x41$",  "A",        -1, true},  {"^\\cA$",   "\x01",     -1, true},
    {"^a\\tb$",  "a\tb",     -1, true},  {"^\\.$",    ".",        -1, true},
    {"^\\.$",    "x",        -1, false}, {"^\\$$",    "$",        -1, true},
    {"^a{b$",    "a{b",      -1, true},  // a brace that quantifies nothing is a brace

    // groups and alternation
    {"^(ab|cd)$","cd",       -1, true},  {"^(ab|cd)$","ad",       -1, false},
    {"^a(b|c)d$","acd",      -1, true},  {"^a(b|c)d$","ad",       -1, false},
    {"^(?:ab)+$","abab",     -1, true},  {"^(?:ab)+$","aba",      -1, false},
    {"^((a|b)c)+$","acbc",   -1, true},  {"^((a|b)c)+$","acb",    -1, false},
    {"^(a|ab)+c$","ababc",   -1, true},  {"^(a|ab)+c$","abab",    -1, false},

    // quantifiers, including the bounds of {m,n}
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

    // giving bytes back to what follows
    {"a*ab",     "aab",      -1, true},  {"^a*ab$",   "aaab",     -1, true},
    {"^a*a$",    "a",        -1, true},  {"^[0-9]*5$","12345",    -1, true},
    {"^[0-9]*5$","1234",     -1, false}, {"(ab)*abc", "ababc",    -1, true},
    {"^.*b$",    "abcb",     -1, true},  {"^.*b$",    "abc",      -1, false},
    {"^[^#]*#$", "ab#",      -1, true},  {"^[^#]*#$", "ab",       -1, false},

    // lazy quantifiers accept the same strings as greedy ones
    {"^a*?b$",   "aaab",     -1, true},  {"^a*?b$",   "aaa",      -1, false},
    {"a+?",      "aaa",      -1, true},  {"^a{2,3}?$","aaa",      -1, true},

    // a turn round a loop that consumes nothing is abandoned, not repeated
    {"(a*)*b",   "b",        -1, true},  {"(a*)*b",   "aab",      -1, true},
    {"(a*)*c",   "ab",       -1, false}, {"^(a*)*$",  "aaa",      -1, true},
    {"^(a|)*$",  "aa",       -1, true},  {"((a*)*)*b","b",        -1, true},
    {"((a*)*)*b","aaab",     -1, true},  {"((a*)*)*c","aab",      -1, false},
    {"^(a?b?)*$","abba",     -1, true},  {"^(a?b?)*$","abc",      -1, false},
    {"^(){0,2}$", "",         0, true},  {"^(|a)*$",  "aa",       -1, true},
    {"(?:^)*a",  "ba",       -1, true},  {"(?:\\b)+a", "ba",      -1, false},
    {"(?:$){2,3}", "x",      -1, true},  {"(?:^|b)+a", "ba",      -1, true},
    {"^()*a$",   "a",        -1, true},

    // word boundaries
    {"\\bfoo\\b","a foo b",  -1, true},  {"\\bfoo\\b","afoo b",   -1, false},
    {"\\bfoo\\b","a foob",   -1, false}, {"\\Bfoo",   "afoo",     -1, true},
    {"\\Bfoo",   "a foo",    -1, false}, {"^\\ba",    "ab",       -1, true},

    // word boundaries look at the unit before, which states carry along
    {"a\\b",     "a-",       -1, true},  {"a\\b",     "ab",       -1, false},
    {"a\\B",     "ab",       -1, true},  {"\\b\xc3\xa9", "a\xc3\xa9", -1, true},
    {"\\B\xc3\xa9", "a\xc3\xa9", -1, false}, {"\\B\xc3\xa9", "-\xc3\xa9", -1, true},
    {"^\\B$",    "",          0, true},  {"^\\b",     "",          0, false},

    // a match begins only where a code point could, so never before a stray
    // continuation byte, which only an empty match can show
    {"\\B",      "a\x80\x80" "b", -1, false}, {"\\B", "\x80",   -1, true},
    {"\\B",      "a\x80",   -1, true},

    // the shapes states fold into: counted loops, literals, scans
    {"^[0-9a-f]{8}$", "deadbeef",  -1, true},  {"^[0-9a-f]{8}$", "deadbee",  -1, false},
    {"^[0-9a-f]{8}$", "deadbeefa", -1, false}, {"^[0-9a-f]{8}$", "deadbeeg", -1, false},
    {"^(?:[ab]{6}|[ab]*c)", "c", -1, true},  // a loop that can leave early is not counted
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

    // Unicode properties: in ASCII, past it, and past the BMP; malformed is in none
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
    {"\\p{sc=Hrkt}", "\xe3\x83\xbc", -1, false}, // a script no code point has
    {"^\\p{Emoji}$", "\xf0\x9f\x98\x80", -1, true}, {"^\\p{Emoji}$", "7", -1, true},
    {"\\b\\p{L}\\b", "\xc3\xa9", -1, false}, {"\\b\\p{L}\\b", "\xc3\xa9 a", -1, true},
    {"\\B\\P{L}",   "\xc3\xa9\xe2\x82\xac", -1, true}, {"\\B|\\p{L}", "a", -1, true},
    {"^\\p{Lu}\\p{L}{2,8}$", "\xc3\x89t\xc3\xa9", -1, true},
    {"^\\p{Lu}\\p{L}{2,8}$", "\xc3\xa9t\xc3\xa9", -1, false},
    {"^(\\p{L}{4000}|b)", "ab",  -1, false}, {"^(\\p{L}{4000}|b)", "b", -1, true},
    {"\\p{L}{20000}|b", "ab",  -1, true},  {"\\p{L}{20000}|\\d", "ab", -1, false},
    {"^\\u{1F600}$", "\xf0\x9f\x98\x80", -1, true}, {"^[\\u{41}-\\u{0043}]$", "B", -1, true},

    // too large an automaton, so simulated
    {"^a{20000}$", "aaaa",   -1, false}, {"a{20000}|b", "ab",     -1, true},
    {".*a.{30}",  "a0123456789012345678901234567890", -1, true},
    {".*a.{30}",  "a01234567890123456789012345678",   -1, false},
    {"[ab]*a[ab]{10}$", "babbbbbbbbbb", -1, true},
    {"[ab]*a[ab]{10}$", "abbbbbbbbbbb", -1, false},
    {"\\b(\\w+\\s){20}x", "a b c d e f g h i j k l m n o p q r s t x", -1, true},
    {"\\b(\\w+\\s){20}x", "a b c d e f g h i j k l m n o p q r s t", -1, false},

    // the two patterns the bundled schemas use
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

// Subjects too long to write out: reps copies of unit, then tail. Backtracking
// took time exponential in the subject where nested quantifiers fail to match,
// quadratic on (a*)*b, and a stack frame per turn of (ab|cd)*, which overflowed;
// an automaton reads each subject once.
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

// --- the emitted matchers ----------------------------------------------------

static int subj_len(int i)
{
    return cases[i].n >= 0 ? cases[i].n : (int)strlen(cases[i].subj);
}

// Which earlier case already has a matcher for this pattern.
static int matcher_for(int i)
{
    for (int j = 0; j < i; j++)
        if (strcmp(cases[j].pat, cases[i].pat) == 0) return j;
    return i;
}

// The body of a C string literal, with every ? escaped so that no ?? forms a
// trigraph.
static void sb_lit(Sb *b, const char *s)
{
    for (; *s; s++)
        if (*s == '?') sb_cstr(b, "\\?");
        else sb_fmt(b, "%Q", (Str){(char *)s, 1});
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
    sb_cstr(&b,
        "// Generated by tests/test_rx.c. The matchers below are the output of\n"
        "// rx_emit; the table runs each against its subject.\n"
        "#include <stdint.h>\n#include <stddef.h>\n#include <string.h>\n"
        "#include <stdlib.h>\n\n#include \"check.h\"\n\n"
        "// An exact-sized copy, so a read past p + n is a sanitizer error.\n"
        "static bool run(bool (*m)(const char *, uint32_t), const char *s, uint32_t n)\n"
        "{\n"
        "    char *buf = (char *)malloc(n ? n : 1);\n"
        "    memcpy(buf, s, n);\n"
        "    bool got = m(buf, n);\n"
        "    free(buf);\n"
        "    return got;\n"
        "}\n\n");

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
        "    bool (*m)(const char *, uint32_t);\n"
        "    const char *pat, *unit;\n"
        "    int reps;\n"
        "    const char *tail;\n"
        "    bool want;\n"
        "} longs[] = {\n");
    for (int i = 0; i < nl; i++) {
        sb_fmt(&b, "    {lr%d, \"", i);
        sb_lit(&b, longs[i].pat);
        sb_cstr(&b, "\", \"");
        sb_lit(&b, longs[i].unit);
        sb_fmt(&b, "\", %d, \"", longs[i].reps);
        sb_lit(&b, longs[i].tail);
        sb_fmt(&b, "\", %s},\n", longs[i].want ? "true" : "false");
    }
    sb_cstr(&b, "};\n\n");

    sb_cstr(&b,
        "static const struct {\n"
        "    bool (*m)(const char *, uint32_t);\n"
        "    const char *pat, *subj;\n"
        "    uint32_t n;\n"
        "    bool want;\n"
        "} cases[] = {\n");
    for (int i = 0; i < n; i++) {
        sb_fmt(&b, "    {rx%d, \"", matcher_for(i));
        sb_lit(&b, cases[i].pat);
        sb_cstr(&b, "\", \"");
        sb_lit(&b, cases[i].subj);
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

    Str   out = sb_done(&b, a);
    FILE *f   = fopen(path, "wb");
    if (!f) die("cannot write %s", path);
    if (fwrite(out.p, 1, (size_t)out.n, f) != (size_t)out.n) die("short write on %s", path);
    fclose(f);
}

// --- cases -------------------------------------------------------------------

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

// Every pattern the match table uses must compile, or the emitted program will not.
static void test_cases_compile(Arena *a)
{
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        const char *why = rx_check(a, str_from(cases[i].pat));
        if (why) fprintf(stderr, "\n  /%s/ was refused: %s", cases[i].pat, why);
        CHECK(why == NULL);
    }
}

// The emitted text is self-contained: no stray references to another pattern's
// helpers, and nothing outside the three allowed headers.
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

    // One function and its decoder: nothing calls itself, so the stack is constant.
    int fns = 0;
    for (const char *q = out.p; (q = strstr(q, "static ")); q++) fns++;
    CHECK(fns == 2);

    // A pattern of plain bytes needs no code point decoding at all.
    Sb plain = sb_new(a);
    rx_emit(a, &plain, &tables, S("abc"), S("^ab$"));
    CHECK(strstr(sb_done(&plain, a).p, "__cp") == NULL);

    // x{n} is one counted loop, however large n.
    Sb hex = sb_new(a);
    rx_emit(a, &hex, &tables, S("hex"), S("^[0-9a-f]{4000}$"));
    Str h = sb_done(&hex, a);
    CHECK(strstr(h.p, "while (++cnt < 4000u)") != NULL);
    CHECK(h.n < 1000);

    // Past the limits the simulation, whose program writes a repetition once and
    // whose stack is two bits an instruction. It too calls nothing but its decoder.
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

// Classes that differ in ASCII or by complement read one table between them, and
// few enough ranges need none.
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
    CHECK(out.n < 16000 + (ptrdiff_t)sizeof ucd_licence);
}

// Unicode's licence goes with its data: once in a header that has any, whichever
// way its patterns match, and not in others.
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
    CHECK(count_of(out.p, ucd_licence) == 1);
    CHECK(strstr(out.p, ucd_licence) > strstr(out.p, "static bool w("));
}

// Every code point has one general category and one script, and a group of
// categories is all of those it is named for.
static void test_properties(Arena *a)
{
    const char *err;
    for (int by_script = 0; by_script < 2; by_script++) {
        const UcdProp *v    = by_script ? ucd_sc : ucd_gc;
        int            n    = by_script ? sizeof ucd_sc / sizeof *ucd_sc : sizeof ucd_gc / sizeof *ucd_gc;
        int64_t        size = 0;
        Sb             all  = sb_new(a);
        sb_ch(&all, '[');
        for (int i = 0; i < n; i++) {
            Str name = {(char *)v[i].names, (ptrdiff_t)strcspn(v[i].names, " ")};
            if (!by_script && (name.n == 1 || str_eq(name, S("LC")))) continue; // a group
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

// rx_matches answers while generating what the emitted matchers answer at run
// time, so it must pass the same tables.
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

int main(int argc, char **argv)
{
    Arena a = arena_new((size_t)1 << 28);

    if (argc == 3 && (strcmp(argv[1], "--emit") == 0 || strcmp(argv[1], "--emit-sim") == 0)) {
        emit_program(&a, argv[2], argv[1][6] == '-');
        return 0;
    }
    if (argc != 1) die("usage: test_rx [--emit FILE | --emit-sim FILE]");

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
