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
          "  --stats        report what the schema contains, generate nothing\n"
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

// --- stats -------------------------------------------------------------------

typedef struct {
    int nodes, objects, arrays, strings, numbers, refs, any_of, all_of,
        enums, consts, open_objects, typed_maps;
    int max_depth;
} Stats;

static void survey(const Json *v, Stats *st, int depth)
{
    st->nodes++;
    if (depth > st->max_depth) st->max_depth = depth;

    switch (v->kind) {
    case JSON_ARR:
        st->arrays++;
        for (int32_t i = 0; i < v->arr.n; i++) survey(&v->arr.v[i], st, depth + 1);
        return;
    case JSON_OBJ: {
        st->objects++;
        const Json *ap = json_get(v, S("additionalProperties"));
        if (json_has(v, S("$ref")))        st->refs++;
        if (json_has(v, S("anyOf")))       st->any_of++;
        if (json_has(v, S("allOf")))       st->all_of++;
        if (json_has(v, S("enum")))        st->enums++;
        if (json_has(v, S("const")))       st->consts++;
        if (ap) {
            bool open = (ap->kind == JSON_BOOL && ap->boolean)
                     || (ap->kind == JSON_OBJ && ap->obj.n == 0);
            if (open) st->open_objects++;
            else if (ap->kind == JSON_OBJ) st->typed_maps++;
        }
        for (int32_t i = 0; i < v->obj.n; i++) survey(&v->obj.v[i], st, depth + 1);
        return;
    }
    case JSON_STR:  st->strings++; return;
    case JSON_NUM:  st->numbers++; return;
    default:                       return;
    }
}

// --- main --------------------------------------------------------------------

int main(int argc, char **argv)
{
    const char *path    = nullptr;
    const char *outdir  = ".";
    const char *also[64];
    int         n_also  = 0;
    const char *prefix  = "Schemac";
    bool        stats   = false;
    bool        dump_ir = false;
    LowerOpts   opts    = {0};

    for (int i = 1; i < argc; i++) {
        Str arg = str_from(argv[i]);
        if (str_eq(arg, S("--stats")))            stats = true;
        else if (str_eq(arg, S("--dump-ir")))          dump_ir = true;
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

    Arena a    = arena_new((size_t)1 << 30);
    Str   text = read_file(&a, path);
    Json *root = json_parse(&a, text, path);

    if (stats) {
        Stats st   = {0};
        survey(root, &st, 0);
        Json *defs = json_get(root, S("$defs"));
        printf("%s: %td bytes\n", path, text.n);
        printf("  $defs           %d\n", defs ? defs->obj.n : 0);
        printf("  nodes           %d  (max depth %d)\n", st.nodes, st.max_depth);
        printf("  objects         %d\n", st.objects);
        printf("  $ref            %d\n", st.refs);
        printf("  anyOf / allOf   %d / %d\n", st.any_of, st.all_of);
        printf("  enum / const    %d / %d\n", st.enums, st.consts);
        printf("  open objects    %d\n", st.open_objects);
        printf("  typed maps      %d\n", st.typed_maps);
        return 0;
    }

    Ir   ir   = ir_new(&a, str_from(prefix), 1 << 15);
    Refs refs = refs_new(&a, 1 << 12);
    ir.source = path;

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
