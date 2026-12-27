// Write src/ucd.h, the Unicode properties an ECMA-262 pattern can name, from the
// files of the Unicode Character Database:
//
//     ucd DIR > src/ucd.h
//
// DIR holds the files `make ucd` fetches. ECMA-262 lists the binary properties and
// their aliases, so they are listed here; the names of general categories and
// scripts it leaves to Unicode.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { CPS = 0x110000, SETS = 1024, FIELDS = 8, SCRIPTS = 256 };

// The rows of ECMA-262's table "Binary Unicode property aliases and their canonical
// property names", the first three of which Unicode's files do not list. An alias
// missing here is one ECMA-262 leaves out, as it does WSpace.
static const char *const binary[] = {
    "ASCII", "Any", "Assigned", "ASCII_Hex_Digit AHex", "Alphabetic Alpha",
    "Bidi_Control Bidi_C", "Bidi_Mirrored Bidi_M", "Case_Ignorable CI", "Cased",
    "Changes_When_Casefolded CWCF", "Changes_When_Casemapped CWCM",
    "Changes_When_Lowercased CWL", "Changes_When_NFKC_Casefolded CWKCF",
    "Changes_When_Titlecased CWT", "Changes_When_Uppercased CWU", "Dash",
    "Default_Ignorable_Code_Point DI", "Deprecated Dep", "Diacritic Dia", "Emoji",
    "Emoji_Component EComp", "Emoji_Modifier EMod", "Emoji_Modifier_Base EBase",
    "Emoji_Presentation EPres", "Extended_Pictographic ExtPict", "Extender Ext",
    "Grapheme_Base Gr_Base", "Grapheme_Extend Gr_Ext", "Hex_Digit Hex",
    "IDS_Binary_Operator IDSB", "IDS_Trinary_Operator IDST", "ID_Continue IDC",
    "ID_Start IDS", "Ideographic Ideo", "Join_Control Join_C",
    "Logical_Order_Exception LOE", "Lowercase Lower", "Math",
    "Noncharacter_Code_Point NChar", "Pattern_Syntax Pat_Syn",
    "Pattern_White_Space Pat_WS", "Quotation_Mark QMark", "Radical",
    "Regional_Indicator RI", "Sentence_Terminal STerm", "Soft_Dotted SD",
    "Terminal_Punctuation Term", "Unified_Ideograph UIdeo", "Uppercase Upper",
    "Variation_Selector VS", "White_Space space", "XID_Continue XIDC", "XID_Start XIDS",
};
enum { BINARY = sizeof binary / sizeof *binary };

// A property, or a value of one, and the code points that have it.
typedef struct {
    char    names[128]; // every spelling, spaced
    uint8_t has[CPS / 8];
} Prop;

static Prop gc[64], sc[SCRIPTS], scx[SCRIPTS], bin[BINARY];
static int  ngc, nsc;

static const char *dir;
static char        line[4096], *field[FIELDS], *comment;

static FILE *open_ucd(const char *name)
{
    char path[4096];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "r");
    if (!f) { perror(path); exit(1); }
    return f;
}

static char *trim(char *s)
{
    s += strspn(s, " \t");
    size_t n = strcspn(s, "\r\n");
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t')) n--;
    s[n] = 0;
    return s;
}

// The next line that is not only a comment, split at its semicolons.
static int next(FILE *f)
{
    while (fgets(line, sizeof line, f)) {
        assert(strchr(line, '\n'));
        comment = strchr(line, '#');
        if (comment) { *comment++ = 0; comment = trim(comment); }
        int   n = 0;
        char *s = line;
        for (char *e; (e = strchr(s, ';')); s = e + 1) {
            *e = 0;
            assert(n < FIELDS - 1);
            field[n++] = trim(s);
        }
        field[n++] = trim(s);
        if (n > 1) return n;
    }
    fclose(f);
    return 0;
}

static bool named(const Prop *p, const char *name)
{
    size_t n = strlen(name);
    for (const char *s = p->names; (s = strstr(s, name)); s += n)
        if ((s == p->names || s[-1] == ' ') && (!s[n] || s[n] == ' ')) return true;
    return false;
}

static Prop *find(Prop *v, int n, const char *name)
{
    for (int i = 0; i < n; i++)
        if (named(&v[i], name)) return &v[i];
    return NULL;
}

static void add_name(Prop *p, const char *name)
{
    assert(strlen(p->names) + strlen(name) + 2 < sizeof p->names);
    if (p->names[0]) strcat(p->names, " ");
    strcat(p->names, name);
}

static bool has(const Prop *p, uint32_t c) { return p->has[c / 8] >> (c % 8) & 1; }
static void add(Prop *p, uint32_t c) { p->has[c / 8] |= (uint8_t)(1 << (c % 8)); }

// The code points field[0] gives, "0041" or "0041..005A".
static void range(uint32_t *lo, uint32_t *hi)
{
    int n = sscanf(field[0], "%x..%x", lo, hi);
    assert(n >= 1);
    if (n == 1) *hi = *lo;
    assert(*lo <= *hi && *hi < CPS);
}

static void read_names(void)
{
    FILE *f = open_ucd("PropertyValueAliases.txt");
    for (int n; (n = next(f));) {
        bool is_gc = !strcmp(field[0], "gc");
        if (!is_gc && strcmp(field[0], "sc")) continue;
        assert(ngc < 64 && nsc < SCRIPTS);
        Prop *p = is_gc ? &gc[ngc++] : &sc[nsc++];
        for (int i = 1; i < n; i++) add_name(p, field[i]);
        if (!is_gc) strcpy(scx[nsc - 1].names, p->names);
    }
}

// The groups of categories are defined by the comments of PropertyValueAliases.txt:
// "gc ; L ; Letter # Ll | Lm | Lo | Lt | Lu".
static void read_categories(void)
{
    static uint8_t seen[CPS];
    FILE *f = open_ucd("DerivedGeneralCategory.txt");
    while (next(f)) {
        uint32_t lo, hi;
        range(&lo, &hi);
        Prop *p = find(gc, ngc, field[1]);
        assert(p);
        for (uint32_t c = lo; c <= hi; c++) { add(p, c); seen[c]++; }
    }
    for (uint32_t c = 0; c < CPS; c++) assert(seen[c] == 1);

    f = open_ucd("PropertyValueAliases.txt");
    while (next(f)) {
        if (strcmp(field[0], "gc") || !comment) continue;
        Prop *group = find(gc, ngc, field[1]);
        for (char *s = strtok(comment, " |"); s; s = strtok(NULL, " |")) {
            const Prop *p = find(gc, ngc, s);
            assert(p);
            for (int i = 0; i < CPS / 8; i++) group->has[i] |= p->has[i];
        }
    }
}

static void read_scripts(void)
{
    static uint8_t listed[CPS]; // bit 0 by Scripts.txt, bit 1 by ScriptExtensions.txt
    uint32_t       lo, hi;
    FILE          *f = open_ucd("Scripts.txt");
    while (next(f)) {
        range(&lo, &hi);
        Prop *p = find(sc, nsc, field[1]);
        assert(p);
        for (uint32_t c = lo; c <= hi; c++) { add(p, c); listed[c] |= 1; }
    }
    Prop *unknown = find(sc, nsc, "Unknown");
    for (uint32_t c = 0; c < CPS; c++)
        if (!listed[c]) add(unknown, c);

    f = open_ucd("ScriptExtensions.txt");
    while (next(f)) {
        range(&lo, &hi);
        for (char *s = strtok(field[1], " "); s; s = strtok(NULL, " ")) {
            Prop *p = find(scx, nsc, s);
            assert(p);
            for (uint32_t c = lo; c <= hi; c++) { add(p, c); listed[c] |= 2; }
        }
    }
    for (int i = 0; i < nsc; i++) // elsewhere, the script itself
        for (uint32_t c = 0; c < CPS; c++)
            if (!(listed[c] & 2) && has(&sc[i], c)) add(&scx[i], c);
}

static void read_binary(void)
{
    static const char *const files[] = {
        "PropList.txt", "DerivedCoreProperties.txt", "DerivedNormalizationProps.txt",
        "DerivedBinaryProperties.txt", "emoji-data.txt",
    };
    for (int i = 0; i < BINARY; i++) strcpy(bin[i].names, binary[i]);
    bool found[BINARY] = {true, true, true};
    for (size_t i = 0; i < sizeof files / sizeof *files; i++) {
        FILE *f = open_ucd(files[i]);
        while (next(f)) {
            Prop *p = find(bin, BINARY, field[1]);
            if (!p) continue;
            uint32_t lo, hi;
            range(&lo, &hi);
            for (uint32_t c = lo; c <= hi; c++) add(p, c);
            found[p - bin] = true;
        }
    }
    for (int i = 0; i < BINARY; i++) assert(found[i]);

    const Prop *cn = find(gc, ngc, "Cn");
    for (uint32_t c = 0; c < CPS; c++) {
        if (c < 0x80) add(&bin[0], c);
        add(&bin[1], c);
        if (!has(cn, c)) add(&bin[2], c);
    }
}

// --- writing -----------------------------------------------------------------

static uint8_t runs[1 << 20];
static struct { int at, n; } set[SETS];
static int     nruns, nset;

static void put(uint32_t v)
{
    for (; v >= 0x80; v >>= 7) runs[nruns++] = (uint8_t)(v | 0x80);
    runs[nruns++] = (uint8_t)v;
}

// Where p's code points are in runs, added if no set before it is the same.
static int encode(const Prop *p)
{
    int  at = nruns;
    bool in = false;
    for (uint32_t c = 0, from = 0; c <= CPS; c++)
        if (c == CPS || has(p, c) != in) { put(c - from); from = c; in = !in; }
    int n = nruns - at;
    for (int i = 0; i < nset; i++)
        if (set[i].n == n && !memcmp(runs + set[i].at, runs + at, (size_t)n)) {
            nruns = at;
            return set[i].at;
        }
    assert(nset < SETS);
    set[nset].at  = at;
    set[nset++].n = n;
    return at;
}

static void write_table(const char *name, const Prop *v, const Prop *ext, int n)
{
    printf("static const UcdProp %s[] = {\n", name);
    for (int i = 0; i < n; i++) {
        int at = encode(&v[i]);
        printf("    {\"%s\", %d, %d},\n", v[i].names, at, ext ? encode(&ext[i]) : at);
    }
    printf("};\n\n");
}

// As a string of comment lines, which rx.c writes above the tables it emits.
static void write_licence(void)
{
    FILE *f = open_ucd("license.txt");
    printf("static const char ucd_licence[] =");
    while (fgets(line, sizeof line, f)) {
        trim(line);
        printf("\n    \"//%s", line[0] ? " " : "");
        for (char *p = line; *p; p++) printf(*p == '"' ? "\\%c" : "%c", *p);
        printf("\\n\"");
    }
    printf(";\n\n");
    fclose(f);
}

int main(int argc, char **argv)
{
    if (argc != 2) { fprintf(stderr, "usage: ucd DIR > src/ucd.h\n"); return 1; }
    dir = argv[1];

    char  version[32];
    FILE *f = open_ucd("PropList.txt");
    if (fscanf(f, "# PropList-%31[0-9.]", version) != 1) return 1;
    version[strlen(version) - 1] = 0; // the dot of ".txt"
    fclose(f);

    read_names();
    read_categories();
    read_scripts();
    read_binary();

    printf("// Generated by tools/ucd.c from the Unicode Character Database, version %s.\n"
           "// ucd_licence below is Unicode's licence for the data.\n"
           "#ifndef SCHEMAC_UCD_H\n#define SCHEMAC_UCD_H\n\n#include <stdint.h>\n\n"
           "#define UCD_VERSION \"%s\"\n\n", version, version);
    write_licence();
    printf("// A property or value by all its names, spaced, and where in ucd_runs the code\n"
           "// points having it begin; ext is the same for Script_Extensions.\n"
           "typedef struct { const char *names; uint32_t at, ext; } UcdProp;\n\n");
    write_table("ucd_gc", gc, NULL, ngc);
    write_table("ucd_sc", sc, scx, nsc);
    write_table("ucd_bin", bin, NULL, BINARY);

    printf("// Lengths of runs of code points, first of those outside the set and then by\n"
           "// turns, until they add up to 0x110000. Seven bits to a byte, low bits first,\n"
           "// the top bit set on all but the last.\n"
           "static const uint8_t ucd_runs[%d] = {", nruns);
    for (int i = 0, col = 99; i < nruns; i++) {
        if (col > 86) { printf("\n    "); col = 4; }
        col += printf("%d,", runs[i]);
    }
    printf("\n};\n\n#endif\n");
    return ferror(stdout) || fflush(stdout);
}
