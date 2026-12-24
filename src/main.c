// schemac -- JSON Schema to zero-dependency C23 structs, decoders and encoders.
#include "base.h"
#include "refs.h"
#include "emit.h"
#include "ir.h"
#include "json.h"
#include "schema.h"

#include <stdio.h>
#include <stdlib.h>

static void usage(void)
{
    fputs("usage: schemac [options] <schema.json>\n"
          "\n"
          "  -o <dir>       write <prefix>.h here (default .)\n"
          "  -p <prefix>    symbol and file prefix (default from schema name)\n"
          "  -r <file>      load another schema document, for its $id\n"
          "  --dump-ir      print the lowered type table, generate nothing\n"
          "  --null-as-absent  decode JSON null as an absent field\n",
          stderr);
    exit(2);
}

// A document's own $id is its base; without one it is identified by the path it
// was read from, so that relative references between local files still work.
static Str doc_base(Arena *a, const Json *doc, const char *path)
{
    const Json *id = json_get(doc, S("$id"));
    if (id && id->kind == JSON_STR) return id->str;
    return str_cat(a, S("file:"), str_from(path));
}

// --- main --------------------------------------------------------------------

int main(int argc, char **argv)
{
    const char *path    = nullptr;
    const char *outdir  = ".";
    const char *also[64];
    int         n_also  = 0;
    const char *prefix  = "Schemac";
    bool        dump_ir = false;
    LowerOpts   opts    = {0};

    for (int i = 1; i < argc; i++) {
        Str arg = str_from(argv[i]);
        if (str_eq(arg, S("--dump-ir")))          dump_ir = true;
        else if (str_eq(arg, S("--null-as-absent")))   opts.null_as_absent = true;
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
    for (const char *c = prefix; *c; c++) {
        bool ok = (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') ||
                  (*c >= '0' && *c <= '9') || (*c == '_' && c != prefix);
        if (!ok) die("prefix %s is not a C identifier", prefix);
    }
    if (*prefix >= '0' && *prefix <= '9')
        die("prefix %s starts with a digit", prefix);

    Arena a    = arena_new((size_t)1 << 30);
    Str   text = read_file(&a, path);
    Json *root = json_parse(&a, text, path);


    Ir   ir   = ir_new(&a, str_from(prefix), 1 << 15);
    Refs refs = refs_new(&a, 1 << 12);

    // The command is recorded in the header, so whoever finds it can regenerate
    // it without guessing.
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

    // Documents named with -r are loaded for their $id alone, so that a $ref
    // reaching outside this schema resolves against something local rather
    // than over the network.
    for (int i = 0; i < n_also; i++) {
        Str   text = read_file(&a, also[i]);
        Json *doc  = json_parse(&a, text, also[i]);
        refs_index(&refs, doc, doc_base(&a, doc, also[i]));
    }

    schema_lower(&ir, root, base, &refs, opts);

    if (dump_ir) {
        Sb  b   = sb_new(&a);
        ir_dump(&ir, &b);
        Str out = sb_done(&b, &a);
        fwrite(out.p, 1, (size_t)out.n, stdout);
        return 0;
    }

    Str  lower  = schemac_snake(&a, ir.prefix);
    Str  module = emit_header(&ir, &a);
    char name[256];
    snprintf(name, sizeof name, "%s/%.*s.h", outdir, (int)lower.n, lower.p);

    FILE *f = fopen(name, "wb");
    if (!f) die("cannot write %s", name);
    fwrite(module.p, 1, (size_t)module.n, f);
    fclose(f);
    fprintf(stderr, "wrote %s (%td bytes)\n", name, module.n);
    return 0;
}
