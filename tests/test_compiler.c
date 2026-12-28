// With no arguments, run the tests. --emit-validators PREFIX SCHEMA DIR [TYPE...]
// writes the header and table that test_val.c runs, for every type by default.
#include "schemac.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "check.h"

static Ir lower_at(Arena *a, const char *text, Str base)
{
    ptrdiff_t n   = (ptrdiff_t)strlen(text);
    char     *buf = New(a, char, n + 1);
    memcpy(buf, text, (size_t)n);

    struct JsSchema *root = schema_read(a, (Str){buf, n}, "<test>");
    Ir        ir   = ir_new(a, S("T"), S("T"));
    Refs     *refs = New(a, Refs, 1);
    *refs = refs_new(a, 1 << 10);
    refs_index(refs, root, base);
    schema_lower(&ir, root, base, refs);
    return ir;
}

static Ir lower_text(Arena *a, const char *text)
{
    return lower_at(a, text, S("file:<test>"));
}

static TypeId by_name(Ir *ir, const char *name)
{
    for (TypeId i = 1; i < (TypeId)ir->n; i++) {
        if (str_eq(ir->types[i].name, str_from(name))) return i;
        for (int32_t k = 0; k < ir->types[i].n_aliases; k++)
            if (str_eq(ir->types[i].aliases[k].name, str_from(name))) return i;
    }
    die("test looked for type %s, which the lowering did not produce", name);
}

static Field *field_of(Ir *ir, TypeId id, const char *json_name)
{
    Type *t = ir_at(ir, id);
    if (t->kind != T_STRUCT) return nullptr;
    for (int32_t i = 0; i < t->st.n; i++)
        if (str_eq(t->st.fields[i].json, str_from(json_name)))
            return &t->st.fields[i];
    return nullptr;
}

// --- lowering ----------------------------------------------------------------

static void test_object_shapes(Arena *a)
{
    Ir ir = lower_text(a,
        "{\"$defs\":{"
        "  \"Plain\":   {\"type\":\"object\",\"properties\":{\"a\":{\"type\":\"string\"}}},"
        "  \"Bag\":     {\"type\":\"object\"},"
        "  \"OpenBag\": {\"type\":\"object\",\"additionalProperties\":true},"
        "  \"EmptyBag\":{\"type\":\"object\",\"additionalProperties\":{}},"
        "  \"Closed\":  {\"type\":\"object\",\"additionalProperties\":false},"
        "  \"StrMap\":  {\"type\":\"object\",\"additionalProperties\":{\"type\":\"string\"}},"
        "  \"Mixed\":   {\"type\":\"object\",\"properties\":{\"a\":{\"type\":\"string\"}},"
        "               \"additionalProperties\":true},"
        "  \"Holder\":  {\"type\":\"object\",\"required\":[\"in\"],\"properties\":{\"in\":"
        "               {\"type\":\"object\",\"properties\":{\"a\":{\"type\":\"string\"}},"
        "                \"required\":[\"a\"],\"additionalProperties\":{\"type\":\"integer\"}}}}"
        "}}");

    CHECK(ir_at(&ir, by_name(&ir, "TPlain"))->kind == T_STRUCT);
    CHECK(ir_at(&ir, by_name(&ir, "TBag"))->kind      == T_RAW);
    CHECK(ir_at(&ir, by_name(&ir, "TOpenBag"))->kind  == T_RAW);
    CHECK(ir_at(&ir, by_name(&ir, "TEmptyBag"))->kind == T_RAW);
    // A closed object with no properties accepts only {}.
    Type *closed = ir_at(&ir, by_name(&ir, "TClosed"));
    CHECK(closed->kind == T_STRUCT && closed->st.closed);
    CHECK(ir_at(&ir, by_name(&ir, "TStrMap"))->kind == T_MAP);
    CHECK(ir_at(&ir, ir_at(&ir, by_name(&ir, "TStrMap"))->map.val)->kind == T_STR);
    // An open object retains the original bytes for re-encoding.
    CHECK(ir_at(&ir, by_name(&ir, "TMixed"))->st.keep_raw);
    CHECK(!ir_at(&ir, by_name(&ir, "TPlain"))->st.keep_raw);
    Type *in = ir_at(&ir, field_of(&ir, by_name(&ir, "THolder"), "in")->type);
    CHECK(in->name.n > 0);
}

static void test_allof_merge(Arena *a)
{
    Ir ir = lower_text(a,
        "{\"$defs\":{"
        "  \"Base\":{\"type\":\"object\",\"properties\":{\"jsonrpc\":{\"type\":\"string\"},"
        "            \"id\":{\"type\":\"integer\"}},\"required\":[\"jsonrpc\"]},"
        "  \"Narrow\":{\"allOf\":[{\"$ref\":\"#/$defs/Base\"},"
        "             {\"type\":\"object\",\"properties\":{\"code\":{\"const\":-32020,"
        "              \"type\":\"integer\"}},\"required\":[\"code\"]}]}"
        "}}");

    TypeId narrow = by_name(&ir, "TNarrow");
    CHECK(ir_at(&ir, narrow)->kind == T_STRUCT);
    CHECK(ir_at(&ir, narrow)->st.n == 3);
    CHECK(field_of(&ir, narrow, "jsonrpc")->required);
    CHECK(field_of(&ir, narrow, "code")->required);
    CHECK(!field_of(&ir, narrow, "id")->required);
}

static void test_dedup_and_uses(Arena *a)
{
    Ir ir = lower_text(a,
        "{\"$defs\":{"
        // Distinct outer types share an inner type.
        "  \"A\":{\"type\":\"object\",\"properties\":{\"t\":{\"const\":\"x\",\"type\":\"string\"},"
        "        \"n\":{\"type\":\"integer\"}}},"
        "  \"B\":{\"type\":\"object\",\"properties\":{\"t\":{\"const\":\"x\",\"type\":\"string\"}}},"
        "  \"C\":{\"type\":\"object\",\"properties\":{\"t\":{\"const\":\"y\",\"type\":\"string\"}}},"
        "  \"Bis\":{\"type\":\"object\",\"properties\":{\"t\":{\"const\":\"x\",\"type\":\"string\"}}}"
        "}}");

    TypeId ta = field_of(&ir, by_name(&ir, "TA"), "t")->type;
    TypeId tb = field_of(&ir, by_name(&ir, "TB"), "t")->type;
    TypeId tc = field_of(&ir, by_name(&ir, "TC"), "t")->type;
    CHECK(ta == tb);
    CHECK(ta != tc);
    CHECK(ir_at(&ir, ta)->uses == 2);
    CHECK(ir_at(&ir, ta)->kind == T_ENUM && ir_at(&ir, ta)->en.n == 1);

    // Bis aliases B.
    CHECK(by_name(&ir, "TBis") == by_name(&ir, "TB"));
    CHECK(ir_at(&ir, by_name(&ir, "TB"))->n_aliases == 1);
    CHECK(str_eq(ir_at(&ir, by_name(&ir, "TB"))->aliases[0].name, S("TBis")));
}

static void test_cycles(Arena *a)
{
    Ir ir = lower_text(a,
        "{\"$defs\":{"
        "  \"Value\":{\"anyOf\":[{\"$ref\":\"#/$defs/Obj\"},{\"type\":\"string\"}]},"
        "  \"Obj\":{\"type\":\"object\",\"additionalProperties\":{\"$ref\":\"#/$defs/Value\"}},"
        "  \"Leaf\":{\"type\":\"object\",\"properties\":{\"n\":{\"type\":\"integer\"}}}"
        "}}");

    CHECK(ir_at(&ir, by_name(&ir, "TValue"))->in_cycle);
    CHECK(ir_at(&ir, by_name(&ir, "TObj"))->in_cycle);
    CHECK(!ir_at(&ir, by_name(&ir, "TLeaf"))->in_cycle);
    CHECK(!ir_at(&ir, by_name(&ir, "TValue"))->un.variants[0].boxed);
    CHECK(str_eq(ir_at(&ir, by_name(&ir, "TObj"))->entry, S("TObjEntry")));

    ir = lower_text(a,
        "{\"$defs\":{"
        "  \"Node\":{\"type\":\"object\",\"properties\":{"
        "     \"next\":{\"$ref\":\"#/$defs/Node\"},"
        "     \"kids\":{\"type\":\"array\",\"items\":{\"$ref\":\"#/$defs/Node\"}},"
        "     \"named\":{\"type\":\"object\",\"additionalProperties\":{\"$ref\":\"#/$defs/Node\"}}}},"
        "  \"Pair\":{\"type\":\"array\",\"prefixItems\":["
        "     {\"type\":\"integer\"},{\"$ref\":\"#/$defs/Tree\"}]},"
        "  \"Tree\":{\"anyOf\":[{\"$ref\":\"#/$defs/Pair\"},{\"type\":\"string\"}]},"
        "  \"List\":{\"type\":\"object\",\"properties\":{"
        "     \"head\":{\"$ref\":\"#/$defs/Node\"},"
        "     \"tree\":{\"$ref\":\"#/$defs/Tree\"}}}"
        "}}");
    TypeId node = by_name(&ir, "TNode"), list = by_name(&ir, "TList");
    // Only members inside a by-value cycle need pointers.
    CHECK(field_of(&ir, node, "next")->boxed);
    CHECK(!field_of(&ir, node, "kids")->boxed);
    CHECK(!field_of(&ir, node, "named")->boxed);
    CHECK(!field_of(&ir, list, "head")->boxed);
    CHECK(!field_of(&ir, list, "tree")->boxed);
    CHECK(ir_at(&ir, by_name(&ir, "TPair"))->tup.fields[1].boxed);
    CHECK(ir_at(&ir, by_name(&ir, "TTree"))->un.variants[0].boxed);
    CHECK(!ir_at(&ir, field_of(&ir, node, "kids")->type)->name.n);
    CHECK(!ir_at(&ir, field_of(&ir, node, "named")->type)->name.n);
    CHECK(str_eq(ir_at(&ir, field_of(&ir, node, "named")->type)->entry, S("TNamedEntry")));
}

static void test_pointer_escapes(Arena *a)
{
    // RFC 6901: ~1 is '/', ~0 is '~'.
    Ir ir = lower_text(a,
        "{\"$defs\":{"
        "  \"a/b\":{\"type\":\"string\"},"
        "  \"c~d\":{\"type\":\"integer\"},"
        "  \"Use\":{\"type\":\"object\",\"properties\":{"
        "     \"x\":{\"$ref\":\"#/$defs/a~1b\"},"
        "     \"y\":{\"$ref\":\"#/$defs/c~0d\"}}}"
        "}}");

    TypeId use = by_name(&ir, "TUse");
    CHECK(ir_at(&ir, field_of(&ir, use, "x")->type)->kind == T_STR);
    CHECK(ir_at(&ir, field_of(&ir, use, "y")->type)->kind == T_INT);
}

static void test_nullable(Arena *a)
{
    const char *schema =
        "{\"$defs\":{\"N\":{\"type\":\"object\","
        "  \"properties\":{\"a\":{\"type\":[\"string\",\"null\"]},"
        "                 \"b\":{\"type\":\"string\"},"
        "                 \"c\":{\"type\":[\"string\",\"null\"]}},"
        "  \"required\":[\"c\"]}}}";

    Ir ir = lower_text(a, schema);
    TypeId n = by_name(&ir, "TN");
    CHECK(ir_at(&ir, field_of(&ir, n, "a")->type)->kind == T_STR);
    CHECK(field_of(&ir, n, "a")->nullable);
    CHECK(!field_of(&ir, n, "a")->required);
    CHECK(!field_of(&ir, n, "b")->nullable);
    CHECK(field_of(&ir, n, "c")->nullable && field_of(&ir, n, "c")->required);
    // Folded unions are not emitted.
    for (TypeId i = 1; i < (TypeId)ir.n; i++)
        CHECK(ir.types[i].kind != T_UNION || !ir.types[i].name.n);
}

static void test_identifiers(Arena *a)
{
    Ir ir = lower_text(a,
        "{\"$defs\":{\"K\":{\"type\":\"object\",\"properties\":{"
        "   \"io.modelcontextprotocol/serverInfo\":{\"type\":\"string\"},"
        "   \"enum\":{\"type\":\"string\"},"
        "   \"2fa\":{\"type\":\"string\"},"
        "   \"ok_name\":{\"type\":\"string\"}}}}}");

    TypeId k = by_name(&ir, "TK");
    CHECK(str_eq(field_of(&ir, k, "io.modelcontextprotocol/serverInfo")->cname,
                 S("io_modelcontextprotocol_serverInfo")));
    CHECK(str_eq(field_of(&ir, k, "enum")->cname,    S("enum_"))); // C keyword
    CHECK(str_eq(field_of(&ir, k, "2fa")->cname,     S("_2fa"))); // leading digit
    CHECK(str_eq(field_of(&ir, k, "ok_name")->cname, S("ok_name")));
}

static void test_scalars_and_arrays(Arena *a)
{
    Ir ir = lower_text(a,
        "{\"$defs\":{\"S\":{\"type\":\"object\",\"properties\":{"
        "   \"blob\":{\"type\":\"string\",\"format\":\"byte\"},"
        "   \"link\":{\"type\":\"string\",\"format\":\"uri\"},"
        "   \"when\":{\"type\":\"string\",\"format\":\"date-time\"},"
        "   \"list\":{\"type\":\"array\",\"items\":{\"type\":\"integer\"},\"maxItems\":4},"
        "   \"open\":{\"type\":\"array\",\"items\":{\"type\":\"integer\"}},"
        "   \"pick\":{\"type\":\"string\",\"enum\":[\"a\",\"b-c\"]}}}}}");

    TypeId s = by_name(&ir, "TS");
    CHECK(ir_at(&ir, field_of(&ir, s, "blob")->type)->kind == T_BYTES);
    CHECK(ir_at(&ir, field_of(&ir, s, "link")->type)->kind == T_STR);
    CHECK(ir_at(&ir, field_of(&ir, s, "when")->type)->kind == T_STR);

    Type *list = ir_at(&ir, field_of(&ir, s, "list")->type);
    CHECK(list->kind == T_ARRAY && list->arr.max_items == 4);
    CHECK(ir_at(&ir, list->arr.elem)->kind == T_INT);
    CHECK(ir_at(&ir, field_of(&ir, s, "open")->type)->arr.max_items == -1);

    Type *pick = ir_at(&ir, field_of(&ir, s, "pick")->type);
    CHECK(pick->kind == T_ENUM && pick->en.n == 2);
    CHECK(str_eq(pick->en.names[1], S("B_C")));
}

static void test_names_are_unique(Arena *a)
{
    Ir ir = lower_text(a,
        "{\"$defs\":{"
        "  \"X\":{\"type\":\"object\",\"properties\":{\"type\":{\"const\":\"a\",\"type\":\"string\"},"
        "        \"p\":{\"const\":\"a\",\"type\":\"string\"}}},"
        "  \"Y\":{\"type\":\"object\",\"properties\":{\"type\":{\"const\":\"b\",\"type\":\"string\"},"
        "        \"q\":{\"const\":\"b\",\"type\":\"string\"}}},"
        "  \"V\":{\"anyOf\":[{\"$ref\":\"#/$defs/X\"},{\"$ref\":\"#/$defs/Y\"}]}"
        "}}");

    for (TypeId i = 1; i < (TypeId)ir.n; i++) {
        if (ir.types[i].name.n == 0) continue;
        for (TypeId j = i + 1; j < (TypeId)ir.n; j++)
            CHECK(!str_eq(ir.types[i].name, ir.types[j].name));
    }
    // Explicit definitions take precedence over inline names.
    CHECK(by_name(&ir, "TV") != NO_TYPE);
    CHECK(ir_at(&ir, by_name(&ir, "TV"))->is_def);

    // Branches that want one name are numbered in schema order.
    ir = lower_at(a, "{\"anyOf\":[{\"enum\":[\"a\",\"x\"]},"
                     "{\"enum\":[\"b\",\"y\"]},{\"enum\":[\"c\",\"z\"]}]}",
                  S("file:top.json"));
    Type *u = ir_at(&ir, by_name(&ir, "TTop"));
    CHECK(str_eq(u->un.variants[0].cname, S("_Alt")));
    CHECK(str_eq(u->un.variants[1].cname, S("_Alt_2")));
    CHECK(str_eq(u->un.variants[2].cname, S("_Alt_3")));
}

static void test_conventions(Arena *a)
{
    Ir ir = lower_text(a,
        "{\"$defs\":{"
        "  \"W\":{\"type\":\"object\",\"properties\":{"
        "     \"small\":{\"type\":\"integer\",\"format\":\"int32\"},"
        "     \"big\":{\"type\":\"integer\",\"format\":\"int64\"},"
        "     \"count\":{\"type\":\"integer\",\"format\":\"uint32\"},"
        "     \"when\":{\"type\":\"integer\",\"format\":\"unix-time\"},"
        "     \"plain\":{\"type\":\"integer\"},"
        "     \"ratio\":{\"type\":\"number\",\"format\":\"float\"},"
        "     \"exact\":{\"type\":\"number\"},"
        "     \"old\":{\"type\":\"string\",\"deprecated\":true},"
        "     \"ro\":{\"type\":\"string\",\"readOnly\":true},"
        "     \"wo\":{\"type\":\"string\",\"writeOnly\":true},"
        "     \"kind\":{\"type\":\"string\",\"default\":\"basic\"},"
        "     \"port\":{\"x-kubernetes-int-or-string\":true},"
        "     \"spec\":{\"type\":\"object\","
        "               \"properties\":{\"a\":{\"type\":\"string\"}},"
        "               \"x-kubernetes-preserve-unknown-fields\":true}}}"
        "}}");

    TypeId w = by_name(&ir, "TW");
    CHECK(ir_at(&ir, field_of(&ir, w, "small")->type)->num.repr == NUM_I32);
    CHECK(ir_at(&ir, field_of(&ir, w, "big")->type)->num.repr   == NUM_I64);
    CHECK(ir_at(&ir, field_of(&ir, w, "count")->type)->num.repr == NUM_U32);
    CHECK(ir_at(&ir, field_of(&ir, w, "when")->type)->num.repr  == NUM_I64);
    CHECK(ir_at(&ir, field_of(&ir, w, "plain")->type)->num.repr == NUM_I64);
    CHECK(ir_at(&ir, field_of(&ir, w, "ratio")->type)->num.repr == NUM_F32);
    CHECK(ir_at(&ir, field_of(&ir, w, "exact")->type)->num.repr == NUM_F64);

    CHECK(field_of(&ir, w, "old")->deprecated);
    CHECK(field_of(&ir, w, "ro")->read_only);
    CHECK(field_of(&ir, w, "wo")->write_only);
    CHECK(str_eq(field_of(&ir, w, "kind")->default_json, S("\"basic\"")));
    CHECK(!field_of(&ir, w, "small")->read_only);

    Type *port = ir_at(&ir, field_of(&ir, w, "port")->type);
    CHECK(port->kind == T_UNION && port->un.n == 2);

    CHECK(ir_at(&ir, field_of(&ir, w, "spec")->type)->st.keep_raw);
}

static void test_root_names(Arena *a)
{
    const char *obj = "{\"type\":\"object\"}";
    Ir ir = lower_at(a, obj, S("file:schemas/reply.json"));
    CHECK(by_name(&ir, "TReply") != NO_TYPE);
    ir = lower_at(a, obj, S("file:/tool.schema.json"));
    CHECK(by_name(&ir, "TTool") != NO_TYPE);
    ir = lower_at(a, obj, S("file:schemas/schema.json"));
    CHECK(by_name(&ir, "TSchema") != NO_TYPE);
    ir = lower_at(a, obj, S("file:/shape"));
    CHECK(by_name(&ir, "TShape") != NO_TYPE);
    ir = lower_at(a, obj, S("file:.json"));
    CHECK(by_name(&ir, "TRoot") != NO_TYPE);

    ir = lower_at(a, "{\"oneOf\":[{\"type\":\"string\"},{\"type\":\"integer\"}]}",
                  S("file:top.json"));
    CHECK(ir_at(&ir, by_name(&ir, "TTop"))->kind == T_UNION);
    CHECK(ir_at(&ir, by_name(&ir, "TTop"))->is_def);
    ir = lower_at(a, "{\"additionalProperties\":{\"type\":\"string\"}}",
                  S("file:top.json"));
    CHECK(ir_at(&ir, by_name(&ir, "TTop"))->kind == T_MAP);

    ir = lower_at(a, "{\"$defs\":{\"A\":{\"type\":\"object\"}}}", S("file:top.json"));
    for (TypeId i = 1; i < (TypeId)ir.n; i++)
        CHECK(!str_eq(ir.types[i].name, S("TTop")));
}

static void test_discriminator(Arena *a)
{
    // OpenAPI 3 uses a mapping object. Swagger 2 uses a string.
    Ir ir = lower_text(a,
        "{\"$defs\":{"
        "  \"Dir\":{\"type\":\"object\",\"properties\":{"
        "        \"type\":{\"const\":\"array\",\"type\":\"string\"},"
        "        \"entries\":{\"type\":\"integer\"}}},"
        "  \"File\":{\"type\":\"object\",\"properties\":{"
        "        \"type\":{\"const\":\"file\",\"type\":\"string\"},"
        "        \"size\":{\"type\":\"integer\"}}},"
        "  \"Content\":{\"oneOf\":[{\"$ref\":\"#/$defs/Dir\"},{\"$ref\":\"#/$defs/File\"}],"
        "        \"discriminator\":{\"propertyName\":\"type\","
        "          \"mapping\":{\"array\":\"#/$defs/Dir\",\"file\":\"#/$defs/File\"}}},"
        "  \"Legacy\":{\"anyOf\":[{\"$ref\":\"#/$defs/Dir\"},{\"$ref\":\"#/$defs/File\"}],"
        "        \"discriminator\":\"type\"}"
        "}}");

    Type *c = ir_at(&ir, by_name(&ir, "TContent"));
    CHECK(c->kind == T_UNION && c->un.n == 2);
    CHECK(str_eq(c->un.disc_prop, S("type")));
    TypeId dir = by_name(&ir, "TDir");
    for (int32_t i = 0; i < c->un.n; i++)
        if (c->un.variants[i].type == dir)
            CHECK(c->un.variants[i].n_disc == 1 &&
                  str_eq(c->un.variants[i].disc_values[0], S("array")));

    CHECK(str_eq(ir_at(&ir, by_name(&ir, "TLegacy"))->un.disc_prop, S("type")));
}

// Each pattern gets a separate collection. A single pattern can use a map.
static void test_pattern_routes(Arena *a)
{
    Ir ir = lower_text(a,
        "{\"$defs\":{"
        "\"Two\":{\"type\":\"object\",\"patternProperties\":{"
        "\"^x-\":{\"type\":\"string\"},\"^y-\":{\"type\":\"integer\"}},"
        "\"additionalProperties\":{\"type\":\"boolean\"}},"
        "\"Taken\":{\"type\":\"object\",\"properties\":{\"pattern\":{}},"
        "\"patternProperties\":{\"^x-\":{}}},"
        "\"Twice\":{\"allOf\":["
        "{\"properties\":{\"a\":{}},\"patternProperties\":{\"^x-\":{\"type\":\"string\"}}},"
        "{\"patternProperties\":{\"^x-\":{\"type\":\"integer\"},\"^z\":{}}}]},"
        "\"Only\":{\"type\":\"object\",\"patternProperties\":{\"^x-\":{\"type\":\"string\"}},"
        "\"additionalProperties\":false},"
        "\"Sieve\":{\"type\":\"object\",\"patternProperties\":{\"^x-\":{\"type\":\"string\"}}},"
        "\"Kept\":{\"type\":\"object\",\"patternProperties\":{\"^x-\":{\"type\":\"string\"}},"
        "\"additionalProperties\":true},"
        "\"Named\":{\"type\":\"object\",\"patternProperties\":{"
        "\"^x-\":{\"properties\":{\"a\":{}}},\"^[0-9]+$\":{\"properties\":{\"b\":{}}}}},"
        "\"Held\":{\"type\":\"object\",\"properties\":{\"a\":{}},"
        "\"propertyNames\":{\"type\":\"string\",\"maxLength\":3}},"
        "\"Free\":{\"type\":\"object\",\"properties\":{\"a\":{}},"
        "\"propertyNames\":{\"type\":\"string\"}},"
        "\"Any\":{\"type\":\"object\",\"properties\":{\"a\":{}},"
        "\"propertyNames\":true}}}");

    Type *two = ir_at(&ir, by_name(&ir, "TTwo"));
    CHECK(two->kind == T_STRUCT && two->st.n == 0 && two->st.n_routes == 2);
    CHECK(str_eq(two->st.routes[0].pattern, S("^x-")));
    CHECK(str_eq(two->st.routes[0].cname, S("pattern")));
    CHECK(str_eq(two->st.routes[1].cname, S("pattern_2")));
    CHECK(ir_at(&ir, two->st.routes[0].type)->kind == T_STR);
    CHECK(ir_at(&ir, two->st.routes[1].type)->kind == T_INT);
    CHECK(ir_at(&ir, two->st.extra)->kind == T_BOOL);

    Type *taken = ir_at(&ir, by_name(&ir, "TTaken"));
    CHECK(str_eq(taken->st.routes[0].cname, S("pattern_2")));

    // Repeated patterns in allOf keep their first position and last schema.
    Type *twice = ir_at(&ir, by_name(&ir, "TTwice"));
    CHECK(twice->st.n_routes == 2);
    CHECK(str_eq(twice->st.routes[1].pattern, S("^z")));
    CHECK(ir_at(&ir, twice->st.routes[0].type)->kind == T_INT);

    Type *only = ir_at(&ir, by_name(&ir, "TOnly"));
    CHECK(only->kind == T_MAP && only->map.closed);
    CHECK(str_eq(only->map.key, S("^x-")));
    Type *sieve = ir_at(&ir, by_name(&ir, "TSieve"));
    CHECK(sieve->kind == T_MAP && !sieve->map.closed);

    CHECK(ir_at(&ir, by_name(&ir, "TNamed"))->st.routes[1].type ==
          by_name(&ir, "TNamed_Pattern_2"));
    CHECK(by_name(&ir, "TNamed_Pattern") != NO_TYPE);

    // Skip propertyNames if it accepts every string.
    Type *held = ir_at(&ir, by_name(&ir, "THeld"));
    CHECK(held->n_asserts == 1 && held->asserts[0].kind == A_NAMES);
    CHECK(ir_at(&ir, held->asserts[0].on)->str.max_len == 3);
    CHECK(ir_at(&ir, by_name(&ir, "TFree"))->n_asserts == 0);
    CHECK(ir_at(&ir, by_name(&ir, "TAny"))->n_asserts == 0);

    // Members no pattern matches are kept raw, which a map has no room for.
    Type *kept = ir_at(&ir, by_name(&ir, "TKept"));
    CHECK(kept->kind == T_STRUCT && kept->st.keep_raw && kept->st.n_routes == 1);
}

static void lower_heard(Arena *a, const char *text, char *out, size_t cap)
{
    int   saved = dup(2);
    FILE *sink  = tmpfile();
    fflush(stderr);
    dup2(fileno(sink), 2);
    lower_text(a, text);
    fflush(stderr);
    dup2(saved, 2);
    close(saved);
    rewind(sink);
    out[fread(out, 1, cap - 1, sink)] = 0;
    fclose(sink);
}

// additionalProperties cannot see declarations inside allOf. A matching
// sibling pattern suppresses the warning.
static void test_closure_warning(Arena *a)
{
    char out[1024];
    lower_heard(a,
        "{\"allOf\":[{\"properties\":{\"x-id\":{}}}],\"additionalProperties\":false}",
        out, sizeof out);
    CHECK(strstr(out, "warning: additionalProperties rejects x-id") != nullptr);
    lower_heard(a,
        "{\"allOf\":[{\"properties\":{\"x-id\":{}}}],"
        "\"patternProperties\":{\"^x-\":{}},\"additionalProperties\":false}",
        out, sizeof out);
    CHECK(!out[0]);
}

// --- telling unions apart ----------------------------------------------------

static Type *type_at(Ir *ir, const char *name) { return ir_at(ir, by_name(ir, name)); }

static Variant *variant(Type *u, const char *cname)
{
    for (int32_t i = 0; i < u->un.n; i++)
        if (str_eq(u->un.variants[i].cname, str_from(cname)))
            return &u->un.variants[i];
    die("no variant named %s", cname);
}

static bool disc_is(const Variant *v, Str want)
{
    return v->n_disc == 1 && str_eq(v->disc_values[0], want);
}

static void test_token(Arena *a)
{
    Ir ir = lower_text(a,
        "{\"$defs\":{"
        "  \"Obj\":{\"type\":\"object\",\"properties\":{\"a\":{\"type\":\"string\"}}},"
        "  \"U\":{\"anyOf\":[{\"$ref\":\"#/$defs/Obj\"},"
        "                   {\"type\":\"array\",\"items\":{\"type\":\"integer\"}},"
        "                   {\"type\":\"string\"}]}"
        "}}");
    CHECK(type_at(&ir, "TU")->un.disc == DISC_TOKEN);

    Ir prim = lower_text(a,
        "{\"$defs\":{\"P\":{\"type\":[\"string\",\"integer\",\"boolean\"]}}}");
    CHECK(type_at(&prim, "TP")->un.disc == DISC_TOKEN);
}

static void test_tag(Arena *a)
{
    Ir ir = lower_text(a,
        "{\"$defs\":{"
        "  \"A\":{\"type\":\"object\",\"properties\":{\"kind\":{\"const\":\"a\",\"type\":\"string\"},"
        "        \"x\":{\"type\":\"string\"}},\"required\":[\"kind\"]},"
        "  \"B\":{\"type\":\"object\",\"properties\":{\"kind\":{\"const\":\"b\",\"type\":\"string\"},"
        "        \"y\":{\"type\":\"string\"}},\"required\":[\"kind\"]},"
        "  \"U\":{\"anyOf\":[{\"$ref\":\"#/$defs/A\"},{\"$ref\":\"#/$defs/B\"}]}"
        "}}");
    Type *u = type_at(&ir, "TU");
    CHECK(u->un.disc == DISC_TAG);
    CHECK(str_eq(u->un.disc_prop, S("kind")));
    CHECK(disc_is(variant(u, "A"), S("a")));
    CHECK(disc_is(variant(u, "B"), S("b")));
}

static void test_tag_beside_other_tokens(Arena *a)
{
    // The opening token separates scalars from objects. A tag separates the objects.
    Ir ir = lower_text(a,
        "{\"$defs\":{"
        "  \"A\":{\"type\":\"object\",\"properties\":{\"t\":{\"const\":\"a\",\"type\":\"string\"}},"
        "        \"required\":[\"t\"]},"
        "  \"B\":{\"type\":\"object\",\"properties\":{\"t\":{\"const\":\"b\",\"type\":\"string\"}},"
        "        \"required\":[\"t\"]},"
        "  \"U\":{\"anyOf\":[{\"$ref\":\"#/$defs/A\"},{\"$ref\":\"#/$defs/B\"},"
        "                   {\"type\":\"array\",\"items\":{\"type\":\"string\"}}]}"
        "}}");
    Type *u = type_at(&ir, "TU");
    CHECK(u->un.disc == DISC_TAG);
    CHECK(str_eq(u->un.disc_prop, S("t")));
}

static void test_nested_keys(Arena *a)
{
    // Only the shape of items distinguishes these branches.
    Ir ir = lower_text(a,
        "{\"$defs\":{"
        "  \"U\":{\"anyOf\":[{\"$ref\":\"#/$defs/P\"},{\"$ref\":\"#/$defs/Q\"}]},"
        "  \"P\":{\"type\":\"object\",\"required\":[\"t\",\"items\"],\"properties\":{"
        "        \"t\":{\"const\":\"array\"},"
        "        \"items\":{\"type\":\"object\",\"required\":[\"enum\"],"
        "          \"properties\":{\"enum\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}}}}}},"
        "  \"Q\":{\"type\":\"object\",\"required\":[\"t\",\"items\"],\"properties\":{"
        "        \"t\":{\"const\":\"array\"},"
        "        \"items\":{\"type\":\"object\",\"required\":[\"anyOf\"],"
        "          \"properties\":{\"anyOf\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}}}}}}"
        "}}");
    Type *u = type_at(&ir, "TU");
    CHECK(u->un.disc == DISC_KEYS);
    CHECK(str_eq(u->un.nest_key, S("items")));
}

static void test_nesting_needs_a_required_member(Arena *a)
{
    // Without items, either branch matches.
    Ir ir = lower_text(a,
        "{\"$defs\":{"
        "  \"U\":{\"anyOf\":[{\"$ref\":\"#/$defs/P\"},{\"$ref\":\"#/$defs/Q\"}]},"
        "  \"P\":{\"type\":\"object\",\"required\":[\"t\"],\"properties\":{"
        "        \"t\":{\"const\":\"array\"},"
        "        \"items\":{\"type\":\"object\",\"required\":[\"enum\"],"
        "          \"properties\":{\"enum\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}}}}}},"
        "  \"Q\":{\"type\":\"object\",\"required\":[\"t\"],\"properties\":{"
        "        \"t\":{\"const\":\"array\"},"
        "        \"items\":{\"type\":\"object\",\"required\":[\"anyOf\"],"
        "          \"properties\":{\"anyOf\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}}}}}}"
        "}}");
    CHECK(type_at(&ir, "TU")->un.nest_key.n == 0);
}

static void test_optional_tag_is_no_tag(Arena *a)
{
    // An optional const cannot distinguish branches when both accept {}.
    Ir ir = lower_text(a,
        "{\"$defs\":{"
        "  \"A\":{\"type\":\"object\",\"properties\":{\"t\":{\"const\":\"a\",\"type\":\"string\"}}},"
        "  \"B\":{\"type\":\"object\",\"properties\":{\"t\":{\"const\":\"b\",\"type\":\"string\"}}},"
        "  \"U\":{\"anyOf\":[{\"$ref\":\"#/$defs/A\"},{\"$ref\":\"#/$defs/B\"}]}"
        "}}");
    CHECK(type_at(&ir, "TU")->un.disc != DISC_TAG);
}

static void test_enum_tag(Arena *a)
{
    Ir ir = lower_text(a,
        "{\"$defs\":{"
        "  \"N\":{\"type\":\"object\",\"properties\":"
        "        {\"t\":{\"enum\":[\"integer\",\"number\"]}},\"required\":[\"t\"]},"
        "  \"S\":{\"type\":\"object\",\"properties\":"
        "        {\"t\":{\"const\":\"string\"}},\"required\":[\"t\"]},"
        "  \"U\":{\"anyOf\":[{\"$ref\":\"#/$defs/N\"},{\"$ref\":\"#/$defs/S\"}]}"
        "}}");
    Type *u = type_at(&ir, "TU");
    CHECK(u->un.disc == DISC_TAG);
    CHECK(str_eq(u->un.disc_prop, S("t")));
    Variant *n = variant(u, "N");
    CHECK(n->n_disc == 2);
    CHECK(str_eq(n->disc_values[0], S("integer")));
    CHECK(str_eq(n->disc_values[1], S("number")));
    CHECK(disc_is(variant(u, "S"), S("string")));
}

static void test_keys_with_subset_branch(Arena *a)
{
    // Only requests require id, which notifications do not know.
    Ir ir = lower_text(a,
        "{\"$defs\":{"
        "  \"Req\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"integer\"},"
        "          \"method\":{\"type\":\"string\"}},\"required\":[\"id\",\"method\"]},"
        "  \"Note\":{\"type\":\"object\",\"properties\":{\"method\":{\"type\":\"string\"}},"
        "          \"required\":[\"method\"]},"
        "  \"Res\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"integer\"},"
        "          \"result\":{\"type\":\"string\"}},\"required\":[\"id\",\"result\"]},"
        "  \"U\":{\"anyOf\":[{\"$ref\":\"#/$defs/Req\"},{\"$ref\":\"#/$defs/Note\"},"
        "                   {\"$ref\":\"#/$defs/Res\"}]}"
        "}}");
    Type *u = type_at(&ir, "TU");
    CHECK(u->un.disc == DISC_KEYS);

    for (int32_t i = 0; i < u->un.n; i++)
        for (int32_t j = i + 1; j < u->un.n; j++) {
            Variant *x = &u->un.variants[i], *y = &u->un.variants[j];
            CHECK(x->need & ~y->decl || y->need & ~x->decl);
        }

    int32_t id_bit = -1;
    for (int32_t k = 0; k < u->un.n_keys; k++)
        if (str_eq(u->un.keys[k], S("id"))) id_bit = k;
    CHECK(id_bit >= 0);
    CHECK(!(variant(u, "Note")->decl & (1ull << id_bit)));
    CHECK(variant(u, "Req")->need & (1ull << id_bit));
}

static Type *union_of(Arena *a, const char *one, const char *two)
{
    Sb b = sb_new(a);
    sb_fmt(&b, "{\"$defs\":{\"U\":{\"anyOf\":[%s,%s]}}}", one, two);
    static Ir ir;
    ir = lower_text(a, sb_done(&b, a).p);
    return type_at(&ir, "TU");
}

// Which branches need a check before they are taken.
static void test_doubt(Arena *a)
{
    static const struct { const char *one, *two; bool doubt[2]; } rows[] = {
        // One of them takes whatever the other does.
        {"{\"properties\":{\"k\":{\"type\":\"string\"}},\"required\":[\"k\"]}",
         "{\"properties\":{\"k\":{\"type\":\"string\"},\"x\":{\"type\":\"string\"}},\"required\":[\"k\"]}",
         {false, false}},
        {"{\"properties\":{\"k\":{\"type\":\"string\"}},\"required\":[\"k\"]}",
         "{\"properties\":{\"k\":{\"type\":\"integer\"}},\"required\":[\"k\"]}", {true, true}},
        {"{\"enum\":[\"a\"]}", "{\"type\":\"string\"}", {true, false}},
        // Nothing required, nothing shown by the key.
        {"{\"properties\":{\"b\":{\"type\":\"integer\"}}}", "{\"type\":\"object\",\"properties\":{\"c\":{}}}",
         {true, false}},
        // Refused keys rule a branch out before it is tried.
        {"{\"type\":\"object\",\"properties\":{\"k\":{}},\"additionalProperties\":false}",
         "{\"type\":\"object\",\"properties\":{\"k\":{},\"x\":{}},\"additionalProperties\":false}",
         {false, false}},
        // A map declares every key.
        {"{\"type\":\"object\",\"properties\":{\"k\":{\"const\":\"x\"}},\"required\":[\"k\"]}",
         "{\"type\":\"object\",\"additionalProperties\":{\"type\":\"integer\"}}", {true, true}},
    };
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        Type *u = union_of(a, rows[i].one, rows[i].two);
        CHECK(u->un.disc == DISC_RANK);
        for (int k = 0; k < 2; k++) CHECK(u->un.variants[k].doubt == rows[i].doubt[k]);
    }
}

static void test_explicit_discriminator_wins(Arena *a)
{
    // Only the explicit discriminator separates these branches.
    Ir ir = lower_text(a,
        "{\"$defs\":{"
        "  \"A\":{\"type\":\"object\",\"properties\":{\"s\":{\"type\":\"string\"}}},"
        "  \"B\":{\"type\":\"object\",\"properties\":{\"s\":{\"type\":\"integer\"}}},"
        "  \"U\":{\"oneOf\":[{\"$ref\":\"#/$defs/A\"},{\"$ref\":\"#/$defs/B\"}],"
        "        \"discriminator\":{\"propertyName\":\"s\","
        "          \"mapping\":{\"first\":\"#/$defs/A\",\"second\":\"#/$defs/B\"}}}"
        "}}");
    Type *u = type_at(&ir, "TU");
    CHECK(u->un.disc == DISC_TAG);
    CHECK(str_eq(u->un.disc_prop, S("s")));
    CHECK(disc_is(variant(u, "first"), S("first")));
    CHECK(disc_is(variant(u, "second"), S("second")));
}

static bool rivals(Arena a, const char *one, const char *two)
{
    Sb b = sb_new(&a);
    sb_fmt(&b, "{\"$defs\":{\"U\":{\"oneOf\":[%s,%s]}}}", one, two);
    Ir ir = lower_text(&a, sb_done(&b, &a).p);
    return ir_rivals(&ir, type_at(&ir, "TU"), 0, 1);
}

static void test_one_of(Arena a)
{
    CHECK(!rivals(a, "{\"type\":\"string\"}", "{\"type\":\"null\"}"));
    CHECK(rivals(a, "{\"type\":\"integer\"}", "{\"type\":\"number\"}"));
    CHECK(rivals(a, "{\"enum\":[\"a\",\"b\"]}", "{\"enum\":[\"b\",\"c\"]}"));
    CHECK(!rivals(a, "{\"enum\":[\"a\",\"b\"]}", "{\"const\":\"c\"}"));
    CHECK(rivals(a, "{\"type\":\"integer\",\"maximum\":3}", "{\"type\":\"integer\",\"minimum\":3}"));
    CHECK(!rivals(a, "{\"type\":\"integer\",\"maximum\":3}", "{\"type\":\"integer\",\"minimum\":4}"));

    const char *one = "{\"properties\":{\"v\":{\"const\":1}},\"required\":[\"v\"]}";
    CHECK(!rivals(a, one, "{\"properties\":{\"v\":{\"const\":2}}}"));
    CHECK(rivals(a, "{\"properties\":{\"v\":{\"const\":1}}}", "{\"properties\":{\"v\":{\"const\":2}}}"));
    CHECK(rivals(a, one, "{\"properties\":{\"v\":{\"type\":\"integer\"}}}"));
    CHECK(!rivals(a, "{\"properties\":{\"m\":{\"properties\":{\"k\":{\"const\":\"a\"}},\"required\":[\"k\"]}},"
                     "\"required\":[\"m\"]}",
                  "{\"properties\":{\"m\":{\"properties\":{\"k\":{\"const\":\"b\"}}}}}"));
    CHECK(rivals(a, "{\"properties\":{\"v\":{\"enum\":[\"a\",null]}},\"required\":[\"v\"]}",
                 "{\"properties\":{\"v\":{\"enum\":[\"b\",null]}},\"required\":[\"v\"]}"));

    const char *b = "{\"properties\":{\"b\":{}},\"required\":[\"b\"]}";
    CHECK(rivals(a, "{\"properties\":{\"a\":{}},\"required\":[\"a\"]}", b));
    CHECK(!rivals(a, "{\"properties\":{\"a\":{}},\"additionalProperties\":false}", b));
    CHECK(rivals(a, "{\"patternProperties\":{\"^b\":{\"type\":\"string\"}},"
                    "\"properties\":{\"a\":{}},\"additionalProperties\":false}", b));
}

// --- matching keys -----------------------------------------------------------

static int32_t split(const char *const *keys, int32_t n)
{
    Str s[8];
    for (int32_t i = 0; i < n; i++) s[i] = str_from(keys[i]);
    return ir_split_byte(s, n);
}

static void test_key_split(void)
{
    CHECK(split((const char *[]){"aa", "bb"}, 2) == 0);
    CHECK(split((const char *[]){"aax", "aay"}, 2) == 2);
    CHECK(split((const char *[]){"abc", "bbc", "abd"}, 3) == 0);
    CHECK(split((const char *[]){"abc", "abd"}, 2) == 2);
    // Maximize group count, then minimize the largest group.
    CHECK(split((const char *[]){"ab", "ac", "bd"}, 3) == 1);
    CHECK(split((const char *[]){"ac1", "ac2", "ad1", "bd1"}, 4) == 1);
}

// --- the validators test_val runs --------------------------------------------

static void write_file(const char *path, Str text)
{
    FILE *f = fopen(path, "wb");
    if (!f) die("cannot write %s", path);
    fwrite(text.p, 1, (size_t)text.n, f);
    fclose(f);
}

static bool wanted(Ir *ir, const Type *t, char **names, int n_names)
{
    if (!t->is_def || !schemac_has_fn(t)) return false;
    if (!n_names) return true;
    for (int i = 0; i < n_names; i++)
        if (str_eq(schemac_bare(ir, t->name), str_from(names[i]))) return true;
    return false;
}

static void emit_for_test_val(Arena *a, const char *prefix, const char *path,
                              const char *outdir, char **names, int n_names)
{
    struct JsSchema *root = schema_read(a, read_file(a, path), path);
    Ir               ir   = ir_new(a, str_from(prefix), str_from(prefix));
    Refs             refs = refs_new(a, 1 << 12);

    Str base = str_cat(a, S("file:"), str_from(path));
    refs_index(&refs, root, base);
    schema_lower(&ir, root, base, &refs);
    ir.command = str_from("build/test_compiler --emit-validators");

    ir.validate   = New(a, bool, ir.n);
    int32_t found = 0;
    for (TypeId id = 1; id < (TypeId)ir.n; id++) {
        if (!wanted(&ir, &ir.types[id], names, n_names)) continue;
        ir.validate[id] = true;
        found++;
    }
    if (found != n_names && n_names)
        die("named %d types, lowered %d of them", n_names, found);

    Str  lower = schemac_snake(a, ir.module);
    char name[256];
    snprintf(name, sizeof name, "%s/%.*s.h", outdir, (int)lower.n, lower.p);
    write_file(name, emit_header(&ir, a));

    Names nm = schemac_names(&ir, a);
    Sb    b  = sb_new(a);
    sb_cstr(&b, "// Generated by tests/test_compiler.c; see the Makefile.\n\n");

    for (TypeId id = 1; id < (TypeId)ir.n; id++) {
        Type *t = &ir.types[id];
        if (!wanted(&ir, t, names, n_names)) continue;
        Str dec = schemac_entry(&ir, a, "decode", t->name);
        sb_fmt(&b, "static void %S_run(char *buf, size_t n)\n{\n", dec);
        sb_cstr(&b, "    struct Arena data = arena(val_perm,"
                    " sizeof val_perm);\n");
        sb_cstr(&b, "    struct Arena scratch = arena(val_scratch,"
                    " sizeof val_scratch);\n");
        sb_fmt(&b, "    struct %S out = {0};\n", t->name);
        sb_fmt(&b, "    %S(buf, n, &data, &scratch, &out);\n}\n\n", dec);

        sb_fmt(&b, "static bool %S_fits(char *buf, size_t n)\n{\n", dec);
        sb_cstr(&b, "    struct Arena scratch = arena(val_scratch, sizeof val_scratch);\n");
        sb_cstr(&b, "    struct Schemac__Dec d = schemac__dec(buf, n, NULL, &scratch);\n"
                    "    schemac__ws(&d);\n");
        sb_fmt(&b, "    struct %SMark whole = %S_mark(&d);\n", nm.ty, nm.fn);
        sb_fmt(&b, "    %S_skip(&d);\n    %S_dec_finish(&d);\n", nm.fn, nm.fn);
        sb_fmt(&b, "    %S_release(&d, whole);\n", nm.fn);
        sb_fmt(&b, "    return %S_fits_%S(&d);\n}\n\n", nm.fn, schemac_bare(&ir, t->name));
    }

    sb_fmt(&b, "static const struct ValCase %S_cases[] = {\n", lower);
    for (TypeId id = 1; id < (TypeId)ir.n; id++) {
        Type *t = &ir.types[id];
        if (!wanted(&ir, t, names, n_names)) continue;
        Str dec = schemac_entry(&ir, a, "decode", t->name);
        sb_fmt(&b, "    {\"%S\", %S_fits, %S_run},\n", t->name, dec, dec);
    }
    sb_cstr(&b, "};\n");

    snprintf(name, sizeof name, "%s/%.*s_val.inc", outdir, (int)lower.n, lower.p);
    write_file(name, sb_done(&b, a));
}

int main(int argc, char **argv)
{
    Arena a = arena_new((size_t)1 << 30);

    if (argc >= 5 && strcmp(argv[1], "--emit-validators") == 0) {
        emit_for_test_val(&a, argv[2], argv[3], argv[4], argv + 5, argc - 5);
        return 0;
    }
    if (argc != 1)
        die("usage: test_compiler [--emit-validators PREFIX SCHEMA DIR [TYPE...]]");

    test_object_shapes(&a);
    test_allof_merge(&a);
    test_dedup_and_uses(&a);
    test_cycles(&a);
    test_pointer_escapes(&a);
    test_nullable(&a);
    test_identifiers(&a);
    test_scalars_and_arrays(&a);
    test_names_are_unique(&a);
    test_conventions(&a);
    test_root_names(&a);
    test_discriminator(&a);
    test_pattern_routes(&a);
    test_closure_warning(&a);

    test_token(&a);
    test_tag(&a);
    test_tag_beside_other_tokens(&a);
    test_optional_tag_is_no_tag(&a);
    test_enum_tag(&a);
    test_nested_keys(&a);
    test_nesting_needs_a_required_member(&a);
    test_keys_with_subset_branch(&a);
    test_doubt(&a);
    test_explicit_discriminator_wins(&a);
    test_one_of(a);
    test_key_split();

    return check_report();
}
