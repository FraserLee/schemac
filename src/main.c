// schemac -- JSON Schema to zero-dependency C23 structs and codecs.
#include "base.h"
#include "refs.h"
#include "emit.h"
#include "ir.h"
#include "schema.h"

#include <stdio.h>
#include <stdlib.h>

static void usage(void)
{
    fputs("usage: schemac [options] <schema.json>\n"
          "\n"
          "  -o <dir>       write <schema>.h here (default .)\n"
          "  -p <prefix>    prefix the generated names, and name the header\n"
          "                 after the prefix: what lets two of them share a\n"
          "                 translation unit\n"
          "  -r <file>      load another schema document, for its $id\n"
          "  --dump-ir      print the lowered type table, generate nothing\n",
          stderr);
    exit(2);
}

// A document's own $id is its base; without one it answers to the path it was
// read from, so relative references between local files still resolve.
static Str doc_base(Arena *a, const struct JsSchema *doc, const char *path)
{
    Str id = doc->kind == JS_SCHEMA_OBJECT ? str_of(doc->object->_id)
                                           : (Str){0};
    if (id.n) return id;
    return str_cat(a, S("file:"), str_from(path));
}

// Whatever the names in a header are grouped under: the prefix where -p gave
// one, and otherwise the schema's own file name. It names the file, the include
// guard and every other macro, and the runtime's internal types are spelled
// from it, so it has to be an identifier even where nothing else is prefixed.
static Str module_of(Arena *a, const char *prefix, const char *path)
{
    if (prefix) return str_from(prefix);

    Str       base = str_from(path);
    ptrdiff_t cut  = base.n;
    while (cut > 0 && base.p[cut - 1] != '/') cut--;
    base = str_cut(base, cut);
    for (ptrdiff_t i = base.n; i-- > 0;)
        if (base.p[i] == '.') { base.n = i; break; } // the extension

    Str name = schemac_pascal(a, base);
    if (!name.n || (name.p[0] >= '0' && name.p[0] <= '9'))
        die("cannot name a header after %s: pass -p <prefix>", path);
    return name;
}

// --- main --------------------------------------------------------------------

int main(int argc, char **argv)
{
    const char *path    = nullptr;
    const char *outdir  = ".";
    const char *also[64];
    int         n_also  = 0;
    const char *prefix  = nullptr;
    bool        dump_ir = false;

    for (int i = 1; i < argc; i++) {
        Str arg = str_from(argv[i]);
        if (str_eq(arg, S("--dump-ir")))          dump_ir = true;
        else if (str_eq(arg, S("-p")) && i + 1 < argc) prefix = argv[++i];
        else if (str_eq(arg, S("-o")) && i + 1 < argc) outdir = argv[++i];
        else if (str_eq(arg, S("-r")) && i + 1 < argc) {
            if (n_also == 64) die("more than 64 reference documents");
            also[n_also++] = argv[++i];
        }
        else if (str_eq(arg, S("-h")) || str_eq(arg, S("--help"))) usage();
        else if (arg.n && arg.p[0] == '-') die("unknown option %s", argv[i]);
        else if (path) die("more than one schema given");
        else path = argv[i];
    }
    if (!path) usage();

    // The prefix is pasted into every generated identifier, so it has to be a
    // valid one, and not start with an underscore: C reserves those.
    if (prefix) {
        if (!*prefix) die("the prefix is empty");
        for (const char *c = prefix; *c; c++) {
            bool ok = (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') ||
                      (*c >= '0' && *c <= '9') || (*c == '_' && c != prefix);
            if (!ok) die("prefix %s is not a C identifier", prefix);
        }
        if (*prefix >= '0' && *prefix <= '9')
            die("prefix %s starts with a digit", prefix);
    }

    Arena            a    = arena_new((size_t)1 << 30);
    Str              text = read_file(&a, path);
    struct JsSchema *root = schema_read(&a, text, path);

    Ir   ir   = ir_new(&a, prefix ? str_from(prefix) : (Str){0},
                       module_of(&a, prefix, path));
    Refs refs = refs_new(&a, 1 << 12);

    // Recorded in the header, so whoever finds it can regenerate it.
    Sb cmd = sb_new(&a);
    for (int i = 0; i < argc; i++) {
        if (i) sb_ch(&cmd, ' ');
        sb_cstr(&cmd, argv[i]);
    }
    ir.command = sb_done(&cmd, &a);

    // This schema is indexed first, so that where several documents declare
    // the same $dynamicAnchor -- every 2020-12 meta-schema declares "meta" --
    // a $dynamicRef resolves to this one's.
    Str base = doc_base(&a, root, path);
    refs_index(&refs, root, base);

    // -r documents are loaded for their $id alone, so a $ref reaching outside
    // this schema resolves locally rather than over the network.
    for (int i = 0; i < n_also; i++) {
        Str              text = read_file(&a, also[i]);
        struct JsSchema *doc  = schema_read(&a, text, also[i]);
        refs_index(&refs, doc, doc_base(&a, doc, also[i]));
    }

    schema_lower(&ir, root, base, &refs);

    if (dump_ir) {
        Sb  b   = sb_new(&a);
        ir_dump(&ir, &b);
        Str out = sb_done(&b, &a);
        fwrite(out.p, 1, (size_t)out.n, stdout);
        return 0;
    }

    Str  lower  = schemac_snake(&a, ir.module);
    Str  header = emit_header(&ir, &a);
    char name[256];
    snprintf(name, sizeof name, "%s/%.*s.h", outdir, (int)lower.n, lower.p);

    FILE *f = fopen(name, "wb");
    if (!f) die("cannot write %s", name);
    fwrite(header.p, 1, (size_t)header.n, f);
    fclose(f);
    fprintf(stderr, "wrote %s (%td bytes)\n", name, header.n);
    return 0;
}
