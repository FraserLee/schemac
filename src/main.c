#define _POSIX_C_SOURCE 200809L // getcwd
#include "meta-schema/js2020-12.h"
#include "schemac.h"

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static void usage(void)
{
    fputs("usage: schemac [options] <schema.json>\n"
          "\n"
          "  -o <dir>       write the header here (default .), or to a name ending in .h\n"
          "  -p <prefix>    prefix the generated names and name the header after\n"
          "                 it; headers included together need distinct prefixes\n"
          "  -r <file>      load another document for references to find\n"
          "  --decode-only  leave out the encoders\n"
          "  --embed-schema put the schema in a comment at the top of the header\n"
          "  --dump-ir      print the lowered type table, generate nothing\n",
          stderr);
    exit(2);
}

static Str file_uri(Arena *a, const char *path)
{
    // Resolve ".." from the root, as a $ref does.
    Str full = str_from(path);
    if (*path != '/') {
        char dir[4096];
        if (!getcwd(dir, sizeof dir)) die("cannot read the working directory");
        full = str_cat(a, str_cat(a, str_from(dir), S("/")), full);
    }
    return uri_resolve(a, S("file:"), full);
}

static Str doc_base(const struct JsSchema *doc, Str file)
{
    Str id = doc->kind == JS_SCHEMA_OBJECT ? str_of(doc->object->_id)
                                           : (Str){0};
    return id.n ? uri_bare(id) : file;
}

static Str module_of(Arena *a, const char *prefix, const char *path)
{
    if (prefix) return str_from(prefix);

    Str name = schemac_pascal(a, str_stem(str_from(path)));
    if (!name.n || (name.p[0] >= '0' && name.p[0] <= '9'))
        die("cannot name a header after %s: pass -p <prefix>", path);
    return name;
}

int main(int argc, char **argv)
{
    const char *path    = nullptr;
    const char *outdir  = ".";
    const char *also[64];
    int         n_also  = 0;
    const char *prefix  = nullptr;
    bool        embed   = false;
    bool        dump_ir = false;
    bool        decode_only = false;

    for (int i = 1; i < argc; i++) {
        Str arg = str_from(argv[i]);
        if (str_eq(arg, S("--dump-ir")))           dump_ir = true;
        else if (str_eq(arg, S("--embed-schema"))) embed = true;
        else if (str_eq(arg, S("--decode-only")))  decode_only = true;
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
    Str              source = str_cat(&a, text, S("")); // decoding unescapes in place
    struct JsSchema *root = schema_read(&a, text, path);

    Ir   ir   = ir_new(&a, prefix ? str_from(prefix) : (Str){0},
                       module_of(&a, prefix, path));
    Refs refs = refs_new(&a);

    Sb cmd = sb_new(&a);
    sb_cstr(&cmd, "schemac");
    for (int i = 1; i < argc; i++) sb_fmt(&cmd, " %s", argv[i]);
    ir.command = sb_done(&cmd, &a);
    if (embed) ir.source = source;
    ir.decode_only = decode_only;

    Str  out   = str_from(outdir);
    bool named = out.n > 2 && str_eq(str_cut(out, out.n - 2), S(".h"));
    Str  name  = named ? out : str_fmt(&a, "%S/%S.h", out, schemac_snake(&a, ir.module));
    ir.file    = name;
    for (ptrdiff_t i = 0; i < name.n; i++)
        if (name.p[i] == '/') ir.file = str_cut(name, i + 1);

    // Index the root first so its dynamic anchors take precedence.
    Str file = file_uri(&a, path);
    Str base = doc_base(root, file);
    refs_index(&refs, root, base, file);

    for (int i = 0; i < n_also; i++) {
        Str              text = read_file(&a, also[i]);
        struct JsSchema *doc  = schema_read(&a, text, also[i]);
        Str              file = file_uri(&a, also[i]);
        refs_index(&refs, doc, doc_base(doc, file), file);
    }

    schema_lower(&ir, root, base, &refs);

    if (dump_ir) {
        Sb  b   = sb_new(&a);
        ir_dump(&ir, &b);
        Str text = sb_done(&b, &a);
        fwrite(text.p, 1, (size_t)text.n, stdout);
        return 0;
    }

    Str   header = emit_header(&ir, &a);
    FILE *f      = fopen(name.p, "wb");
    if (!f) die("cannot write %s", name.p);
    bool sent = fwrite(header.p, 1, (size_t)header.n, f) == (size_t)header.n;
    if (fclose(f) || !sent) die("cannot finish writing %s", name.p);
    fprintf(stderr, "wrote %s (%td bytes)\n", name.p, header.n);
    return 0;
}
