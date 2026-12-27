// Lowering: $ref resolution, allOf flattening, dedup, cycles, naming, and the
// object/map/raw decision.
#include "ir.h"
#include "refs.h"
#include "schema.h"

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

static TypeId by_path(Ir *ir, const char *path)
{
    for (TypeId i = 1; i < (TypeId)ir->n; i++)
        if (str_eq(ir->types[i].path, str_from(path))) return i;
    die("test looked for type at %s, which the lowering did not produce", path);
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

// --- cases -------------------------------------------------------------------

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
    // A bare object, however it is spelled, is an opaque span.
    CHECK(ir_at(&ir, by_name(&ir, "TBag"))->kind      == T_RAW);
    CHECK(ir_at(&ir, by_name(&ir, "TOpenBag"))->kind  == T_RAW);
    CHECK(ir_at(&ir, by_name(&ir, "TEmptyBag"))->kind == T_RAW);
    // additionalProperties:false with no properties is a struct with no fields,
    // not a bag: it accepts exactly {}, so it stores nothing and goes unnamed.
    Type *closed = ir_at(&ir, by_path(&ir, "#/$defs/Closed"));
    CHECK(closed->kind == T_STRUCT && closed->st.closed && !closed->name.n);
    CHECK(ir_at(&ir, by_name(&ir, "TStrMap"))->kind == T_MAP);
    CHECK(ir_at(&ir, ir_at(&ir, by_name(&ir, "TStrMap"))->map.val)->kind == T_STR);
    // Properties plus an open bag keeps the whole object for lossless echo.
    CHECK(ir_at(&ir, by_name(&ir, "TMixed"))->st.keep_raw);
    CHECK(!ir_at(&ir, by_name(&ir, "TPlain"))->st.keep_raw);
    // Inline, a struct would declare its fields and drop its bag.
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
    CHECK(ir_at(&ir, narrow)->st.n == 3); // merged, not nested
    CHECK(field_of(&ir, narrow, "jsonrpc")->required);
    CHECK(field_of(&ir, narrow, "code")->required);
    CHECK(!field_of(&ir, narrow, "id")->required); // required unions, keeps base
}

static void test_dedup_and_uses(Arena *a)
{
    Ir ir = lower_text(a,
        "{\"$defs\":{"
        // Same shared inner subschema, different outer shapes, so both outers
        // are lowered and the inner one is reached twice.
        "  \"A\":{\"type\":\"object\",\"properties\":{\"t\":{\"const\":\"x\",\"type\":\"string\"},"
        "        \"n\":{\"type\":\"integer\"}}},"
        "  \"B\":{\"type\":\"object\",\"properties\":{\"t\":{\"const\":\"x\",\"type\":\"string\"}}},"
        "  \"C\":{\"type\":\"object\",\"properties\":{\"t\":{\"const\":\"y\",\"type\":\"string\"}}},"
        // Identical to B in every respect: one type, two names.
        "  \"Bis\":{\"type\":\"object\",\"properties\":{\"t\":{\"const\":\"x\",\"type\":\"string\"}}}"
        "}}");

    TypeId ta = field_of(&ir, by_name(&ir, "TA"), "t")->type;
    TypeId tb = field_of(&ir, by_name(&ir, "TB"), "t")->type;
    TypeId tc = field_of(&ir, by_name(&ir, "TC"), "t")->type;
    CHECK(ta == tb);
    CHECK(ta != tc);
    CHECK(ir_at(&ir, ta)->uses == 2);
    CHECK(ir_at(&ir, ta)->kind == T_ENUM && ir_at(&ir, ta)->en.n == 1);

    // B and Bis are the same shape, so they are one definition carrying both
    // names: the second becomes an alias rather than a duplicate struct.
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
    // ["string","null"] is a nullable string, not a two-branch union.
    CHECK(ir_at(&ir, field_of(&ir, n, "a")->type)->kind == T_STR);
    CHECK(field_of(&ir, n, "a")->nullable);
    CHECK(!field_of(&ir, n, "a")->required);
    CHECK(!field_of(&ir, n, "b")->nullable);
    CHECK(field_of(&ir, n, "c")->nullable && field_of(&ir, n, "c")->required);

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
    // A format that only annotates leaves the type alone.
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
    // Two inline shapes that both want the leaf name "type", plus a def whose
    // name an inline branch would otherwise steal.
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
    // A definition keeps its own name no matter what an inline shape wants.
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
    // Test supported schema extensions.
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
    // Epoch seconds must not land in a double.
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
    ir = lower_at(a, obj, S("https://example.com/tool.schema.json"));
    CHECK(by_name(&ir, "TTool") != NO_TYPE);
    ir = lower_at(a, obj, S("file:schemas/schema.json"));
    CHECK(by_name(&ir, "TSchema") != NO_TYPE);
    ir = lower_at(a, obj, S("https://example.com/shape"));
    CHECK(by_name(&ir, "TShape") != NO_TYPE);
    ir = lower_at(a, obj, S("file:.json"));
    CHECK(by_name(&ir, "TRoot") != NO_TYPE);

    // Any value-shaping keyword makes a root definition, not just type.
    ir = lower_at(a, "{\"oneOf\":[{\"type\":\"string\"},{\"type\":\"integer\"}]}",
                  S("file:top.json"));
    CHECK(ir_at(&ir, by_name(&ir, "TTop"))->kind == T_UNION);
    CHECK(ir_at(&ir, by_name(&ir, "TTop"))->is_def);
    ir = lower_at(a, "{\"additionalProperties\":{\"type\":\"string\"}}",
                  S("file:top.json"));
    CHECK(ir_at(&ir, by_name(&ir, "TTop"))->kind == T_MAP);

    // A root holding only definitions describes no value of its own.
    ir = lower_at(a, "{\"$defs\":{\"A\":{\"type\":\"object\"}}}", S("file:top.json"));
    for (TypeId i = 1; i < (TypeId)ir.n; i++)
        CHECK(!str_eq(ir.types[i].name, S("TTop")));
}

static void test_discriminator(Arena *a)
{
    // Both spellings: OpenAPI 3's object with a mapping, and Swagger 2's bare
    // string.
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
    // The mapping says which tag value selects which branch.
    TypeId dir = by_name(&ir, "TDir");
    for (int32_t i = 0; i < c->un.n; i++)
        if (c->un.variants[i].type == dir)
            CHECK(c->un.variants[i].n_disc == 1 &&
                  str_eq(c->un.variants[i].disc_values[0], S("array")));

    CHECK(str_eq(ir_at(&ir, by_name(&ir, "TLegacy"))->un.disc_prop, S("type")));
}

// Each pattern gets a bag of its own, and additionalProperties keeps `extra`;
// propertyNames is held against the keys.
// A lone pattern holding every member the object keeps is a map, as a typed
// additionalProperties alone is.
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

    // A declared member's name is passed over.
    Type *taken = ir_at(&ir, by_name(&ir, "TTaken"));
    CHECK(str_eq(taken->st.routes[0].cname, S("pattern_2")));

    // Across allOf, a pattern written twice keeps its place and its last schema.
    Type *twice = ir_at(&ir, by_name(&ir, "TTwice"));
    CHECK(twice->st.n_routes == 2);
    CHECK(str_eq(twice->st.routes[1].pattern, S("^z")));
    CHECK(ir_at(&ir, twice->st.routes[0].type)->kind == T_INT);

    Type *only = ir_at(&ir, by_name(&ir, "TOnly"));
    CHECK(only->kind == T_MAP && only->map.closed);
    CHECK(str_eq(only->map.key, S("^x-")));
    Type *sieve = ir_at(&ir, by_name(&ir, "TSieve"));
    CHECK(sieve->kind == T_MAP && !sieve->map.closed);

    // A value is named for its bag, as a branch is for its place, and not for
    // the regex.
    CHECK(ir_at(&ir, by_name(&ir, "TNamed"))->st.routes[1].type ==
          by_name(&ir, "TNamed_Pattern_2"));
    CHECK(by_name(&ir, "TNamed_Pattern") != NO_TYPE);

    // propertyNames holds its schema against each key, unless every string,
    // and so every key, satisfies it.
    Type *held = ir_at(&ir, by_name(&ir, "THeld"));
    CHECK(held->n_asserts == 1 && held->asserts[0].kind == A_NAMES);
    CHECK(ir_at(&ir, held->asserts[0].on)->str.max_len == 3);
    CHECK(ir_at(&ir, by_name(&ir, "TFree"))->n_asserts == 0);
    CHECK(ir_at(&ir, by_name(&ir, "TAny"))->n_asserts == 0);

    // Members no pattern matches are kept raw, which a map has no room for.
    Type *kept = ir_at(&ir, by_name(&ir, "TKept"));
    CHECK(kept->kind == T_STRUCT && kept->st.keep_raw && kept->st.n_routes == 1);
}

// Lower text with stderr captured into out, so a CHECK failure stays visible.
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

// additionalProperties beside allOf counts a member's property as additional,
// which schemac warns of, unless a pattern beside it matches the name.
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

int main(void)
{
    Arena a = arena_new((size_t)1 << 29);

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

    return check_report();
}
