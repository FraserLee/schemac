// jshg -- JSON Schema to zero-dependency C23 structs, decoders and encoders.
#include "base.h"
#include "json.h"

#include <stdio.h>
#include <stdlib.h>

static void usage(void)
{
    fputs("usage: jshg [options] <schema.json>\n"
          "\n"
          "  -o <dir>       write <prefix>.h and <prefix>.c here (default .)\n"
          "  -p <prefix>    symbol and file prefix (default from schema name)\n"
          "  --stats        report what the schema contains, generate nothing\n",
          stderr);
    exit(2);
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
    const char *path   = nullptr;
    bool        stats  = false;

    for (int i = 1; i < argc; i++) {
        Str arg = str_from(argv[i]);
        if (str_eq(arg, S("--stats")))     stats = true;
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

    die("code generation not wired up yet; try --stats");
}
