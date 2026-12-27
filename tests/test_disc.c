#include "ir.h"
#include "refs.h"
#include "schema.h"

#include <string.h>

#include "check.h"

static Ir lower_text(Arena *a, const char *text)
{
    ptrdiff_t n   = (ptrdiff_t)strlen(text);
    char     *buf = New(a, char, n + 1);
    memcpy(buf, text, (size_t)n);

    struct JsSchema *root = schema_read(a, (Str){buf, n}, "<test>");
    Ir        ir   = ir_new(a, S("T"), S("T"));
    Refs     *refs = New(a, Refs, 1);
    *refs = refs_new(a, 1 << 10);
    refs_index(refs, root, S("file:<test>"));
    schema_lower(&ir, root, S("file:<test>"), refs);
    return ir;
}

static Type *by_name(Ir *ir, const char *name)
{
    for (TypeId i = 1; i < (TypeId)ir->n; i++)
        if (str_eq(ir->types[i].name, str_from(name))) return &ir->types[i];
    die("no type named %s", name);
}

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
    CHECK(by_name(&ir, "TU")->un.disc == DISC_TOKEN);

    Ir prim = lower_text(a,
        "{\"$defs\":{\"P\":{\"type\":[\"string\",\"integer\",\"boolean\"]}}}");
    CHECK(by_name(&prim, "TP")->un.disc == DISC_TOKEN);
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
    Type *u = by_name(&ir, "TU");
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
    Type *u = by_name(&ir, "TU");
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
    Type *u = by_name(&ir, "TU");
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
    CHECK(by_name(&ir, "TU")->un.nest_key.n == 0);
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
    CHECK(by_name(&ir, "TU")->un.disc != DISC_TAG);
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
    Type *u = by_name(&ir, "TU");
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
    // Only requests require id. Notifications forbid it.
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
    Type *u = by_name(&ir, "TU");
    CHECK(u->un.disc == DISC_KEYS);

    for (int32_t i = 0; i < u->un.n; i++)
        for (int32_t j = i + 1; j < u->un.n; j++) {
            Variant *x = &u->un.variants[i], *y = &u->un.variants[j];
            CHECK((x->need & y->deny) || (y->need & x->deny));
        }

    int32_t id_bit = -1;
    for (int32_t k = 0; k < u->un.n_keys; k++)
        if (str_eq(u->un.keys[k], S("id"))) id_bit = k;
    CHECK(id_bit >= 0);
    CHECK(variant(u, "Note")->deny & (1ull << id_bit));
    CHECK(variant(u, "Req")->need & (1ull << id_bit));
}

static void test_ambiguous(Arena *a)
{
    // The extra key favors More. Without it the branches tie.
    Ir ir = lower_text(a,
        "{\"$defs\":{"
        "  \"Base\":{\"type\":\"object\",\"properties\":{\"kind\":{\"type\":\"string\"}},"
        "          \"required\":[\"kind\"],\"additionalProperties\":{}},"
        "  \"More\":{\"type\":\"object\",\"properties\":{\"kind\":{\"type\":\"string\"},"
        "          \"extra\":{\"type\":\"string\"}},\"required\":[\"kind\"]},"
        "  \"U\":{\"anyOf\":[{\"$ref\":\"#/$defs/Base\"},{\"$ref\":\"#/$defs/More\"}]}"
        "}}");
    Type *u = by_name(&ir, "TU");
    CHECK(u->un.disc == DISC_BEST);
    CHECK(variant(u, "Base")->deny != variant(u, "More")->deny);
}

static void test_all_alike_is_undecidable(Arena *a)
{
    // Identical key sets tie on every input.
    Ir ir = lower_text(a,
        "{\"$defs\":{"
        "  \"P\":{\"type\":\"object\",\"properties\":{\"k\":{\"type\":\"string\"}},"
        "       \"required\":[\"k\"]},"
        "  \"Q\":{\"type\":\"object\",\"properties\":{\"k\":{\"type\":\"integer\"}},"
        "       \"required\":[\"k\"]},"
        "  \"U\":{\"anyOf\":[{\"$ref\":\"#/$defs/P\"},{\"$ref\":\"#/$defs/Q\"}]}"
        "}}");
    CHECK(by_name(&ir, "TU")->un.disc == DISC_NONE);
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
    Type *u = by_name(&ir, "TU");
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
    return ir_rivals(&ir, by_name(&ir, "TU"), 0, 1);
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

int main(void)
{
    Arena a = arena_new((size_t)1 << 28);

    test_token(&a);
    test_tag(&a);
    test_tag_beside_other_tokens(&a);
    test_optional_tag_is_no_tag(&a);
    test_enum_tag(&a);
    test_nested_keys(&a);
    test_nesting_needs_a_required_member(&a);
    test_keys_with_subset_branch(&a);
    test_ambiguous(&a);
    test_all_alike_is_undecidable(&a);
    test_explicit_discriminator_wins(&a);
    test_one_of(a);
    test_key_split();

    return check_report();
}
