// Dispatch planning: how unions are told apart, and how object keys are matched.
#include "ir.h"
#include "json.h"
#include "refs.h"
#include "schema.h"

#include <stdio.h>
#include <string.h>

static int checks = 0, failures = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        checks++;                                                              \
        if (!(cond)) {                                                         \
            failures++;                                                        \
            fprintf(stderr, "\n  %s:%d: CHECK(%s)", __FILE__, __LINE__, #cond);\
        }                                                                      \
    } while (0)

static Ir lower_text(Arena *a, const char *text)
{
    ptrdiff_t n   = (ptrdiff_t)strlen(text);
    char     *buf = New(a, char, n + 1);
    memcpy(buf, text, (size_t)n);

    Json *root = json_parse(a, (Str){buf, n}, "<test>");
    Ir    ir   = ir_new(a, S("T"), 1 << 12);
    Refs *refs = New(a, Refs, 1);
    *refs = refs_new(a, 1 << 10);
    refs_index(refs, root, S("file:<test>"));
    schema_lower(&ir, root, S("file:<test>"), refs, (LowerOpts){0});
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

// --- cases -------------------------------------------------------------------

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

    // A scalar union is the same question answered by the token alone.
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
    CHECK(str_eq(variant(u, "A")->disc_value, S("a")));
    CHECK(str_eq(variant(u, "B")->disc_value, S("b")));
}

static void test_tag_beside_other_tokens(Arena *a)
{
    // Branches the opening token already separates need no further evidence,
    // so a tag still settles the object branches among themselves.
    Ir ir = lower_text(a,
        "{\"$defs\":{"
        "  \"A\":{\"type\":\"object\",\"properties\":{\"t\":{\"const\":\"a\",\"type\":\"string\"}}},"
        "  \"B\":{\"type\":\"object\",\"properties\":{\"t\":{\"const\":\"b\",\"type\":\"string\"}}},"
        "  \"U\":{\"anyOf\":[{\"$ref\":\"#/$defs/A\"},{\"$ref\":\"#/$defs/B\"},"
        "                   {\"type\":\"array\",\"items\":{\"type\":\"string\"}}]}"
        "}}");
    Type *u = by_name(&ir, "TU");
    CHECK(u->un.disc == DISC_TAG);
    CHECK(str_eq(u->un.disc_prop, S("t")));
}

static void test_keys_with_subset_branch(Arena *a)
{
    // The JSON-RPC shape: a notification is a request without an id, which no
    // single distinguishing key can express.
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

    // Every pair must be impossible to satisfy at once.
    for (int32_t i = 0; i < u->un.n; i++)
        for (int32_t j = i + 1; j < u->un.n; j++) {
            Variant *x = &u->un.variants[i], *y = &u->un.variants[j];
            CHECK((x->need & y->deny) || (y->need & x->deny));
        }

    // The notification cannot carry an id, and that is what identifies it.
    int32_t id_bit = -1;
    for (int32_t k = 0; k < u->un.n_keys; k++)
        if (str_eq(u->un.keys[k], S("id"))) id_bit = k;
    CHECK(id_bit >= 0);
    CHECK(variant(u, "Note")->deny & (1ull << id_bit));
    CHECK(variant(u, "Req")->need & (1ull << id_bit));
}

static void test_ambiguous(Arena *a)
{
    // Base requires nothing the others do not, and declares nothing they lack,
    // so a document with only `kind` satisfies both. Refuse rather than guess.
    Ir ir = lower_text(a,
        "{\"$defs\":{"
        "  \"Base\":{\"type\":\"object\",\"properties\":{\"kind\":{\"type\":\"string\"}},"
        "          \"required\":[\"kind\"],\"additionalProperties\":{}},"
        "  \"More\":{\"type\":\"object\",\"properties\":{\"kind\":{\"type\":\"string\"},"
        "          \"extra\":{\"type\":\"string\"}},\"required\":[\"kind\"]},"
        "  \"U\":{\"anyOf\":[{\"$ref\":\"#/$defs/Base\"},{\"$ref\":\"#/$defs/More\"}]}"
        "}}");
    CHECK(by_name(&ir, "TU")->un.disc == DISC_NONE);
}

static void test_explicit_discriminator_wins(Arena *a)
{
    // Structurally identical branches, separable only because the author said so.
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
    CHECK(str_eq(variant(u, "first")->disc_value, S("first")));
    CHECK(str_eq(variant(u, "second")->disc_value, S("second")));
}

static void test_key_dispatch(Arena *a)
{
    Ir ir = lower_text(a,
        "{\"$defs\":{"
        "  \"Lens\":{\"type\":\"object\",\"properties\":{\"a\":{\"type\":\"string\"},"
        "           \"bb\":{\"type\":\"string\"},\"ccc\":{\"type\":\"string\"}}},"
        "  \"Byte0\":{\"type\":\"object\",\"properties\":{\"aa\":{\"type\":\"string\"},"
        "            \"bb\":{\"type\":\"string\"}}},"
        "  \"Byte2\":{\"type\":\"object\",\"properties\":{\"aax\":{\"type\":\"string\"},"
        "            \"aay\":{\"type\":\"string\"}}},"
        "  \"Hard\":{\"type\":\"object\",\"properties\":{\"abc\":{\"type\":\"string\"},"
        "           \"bbc\":{\"type\":\"string\"},\"abd\":{\"type\":\"string\"}}},"
        "  \"One\":{\"type\":\"object\",\"properties\":{\"only\":{\"type\":\"string\"}}}"
        "}}");
    CHECK(by_name(&ir, "TLens")->st.key_byte  == -1); // length alone
    CHECK(by_name(&ir, "TByte0")->st.key_byte ==  0);
    CHECK(by_name(&ir, "TByte2")->st.key_byte ==  2);
    CHECK(by_name(&ir, "THard")->st.key_byte  == -2); // no single byte works
    CHECK(by_name(&ir, "TOne")->st.key_byte   == -1);
}

int main(void)
{
    Arena a = arena_new((size_t)1 << 28);

    test_token(&a);
    test_tag(&a);
    test_tag_beside_other_tokens(&a);
    test_keys_with_subset_branch(&a);
    test_ambiguous(&a);
    test_explicit_discriminator_wins(&a);
    test_key_dispatch(&a);

    if (failures) {
        fprintf(stderr, "\n%d/%d checks failed\n", failures, checks);
        return 1;
    }
    printf("%d checks passed\n", checks);
    return 0;
}
