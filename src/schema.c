#include "schema.h"

#include <string.h>

enum { CACHE_SLOTS = 1 << 16 }; // power of two, keyed by Json address

typedef struct {
    Ir       *ir;
    Arena    *a; // persists for the run
    Arena     scratch; // per-object working space, LIFO
    Json     *root;
    Refs     *refs;
    LowerOpts opts;

    // Cycle breaking. A node is entered here with a placeholder TypeId before
    // its body is lowered, so a $ref that comes back around finds the id
    // instead of recursing forever.
    struct { const Json *node; TypeId id; } *cache;
} L;

static TypeId lower(L *l, Json *node, Str path, Str base);
static void   lower_array(L *l, TypeId id, Json *node, Str path, Str base);
static void   lower_object(L *l, TypeId id, Json *schema, Str path, Str base);

// --- identifiers -------------------------------------------------------------

// Names differing only in case or underscores collide once they become enum
// members or macro names.
static bool same_ident(Str a, Str b)
{
    ptrdiff_t i = 0, j = 0;
    for (;;) {
        while (i < a.n && a.p[i] == '_') i++;
        while (j < b.n && b.p[j] == '_') j++;
        if (i == a.n || j == b.n) return i == a.n && j == b.n;
        char x = a.p[i], y = b.p[j];
        if (x >= 'A' && x <= 'Z') x = (char)(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = (char)(y - 'A' + 'a');
        if (x != y) return false;
        i++;
        j++;
    }
}

static bool is_c_keyword(Str s)
{
    static const char *kw[] = {
        // C++ as well: the header is declared extern "C" and so has to parse
        // as C++, where these are keywords too.
        "and", "and_eq", "asm", "bitand", "bitor", "catch", "class", "compl",
        "const_cast", "decltype", "delete", "dynamic_cast", "explicit",
        "export", "friend", "mutable", "namespace", "new", "not", "not_eq",
        "operator", "or", "or_eq", "private", "protected", "public",
        "reinterpret_cast", "static_cast", "template", "this", "throw", "try",
        "typeid", "typename", "using", "virtual", "wchar_t", "xor", "xor_eq",
        "alignas","alignof","auto","bool","break","case","char","const",
        "constexpr","continue","default","do","double","else","enum","extern",
        "false","float","for","goto","if","inline","int","long","nullptr",
        "register","restrict","return","short","signed","sizeof","static",
        "static_assert","struct","switch","thread_local","true","typedef",
        "typeof","union","unsigned","void","volatile","while",
    };
    for (size_t i = 0; i < sizeof kw / sizeof *kw; i++)
        if (str_eq(s, str_from(kw[i]))) return true;
    return false;
}

// MCP carries keys like "io.modelcontextprotocol/serverInfo", and "enum" is
// both a property name in its elicitation schemas and a C keyword.
static Str cname_of(Arena *a, Str json)
{
    Sb b = sb_new(a);
    for (ptrdiff_t i = 0; i < json.n; i++) {
        char c = json.p[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_';
        sb_ch(&b, ok ? c : '_');
    }
    Str out = sb_done(&b, a);
    if (out.n == 0) return S("_");
    // C reserves __x and _X everywhere, so those need a letter in front. A
    // single underscore then lowercase is reserved only at file scope, and
    // these are struct members, so _meta and its like are left alone -- MCP
    // uses them throughout. A digit cannot lead an identifier at all.
    bool reserved = out.p[0] == '_' && out.n > 1 &&
                    (out.p[1] == '_' || (out.p[1] >= 'A' && out.p[1] <= 'Z'));
    if (reserved) out = str_cat(a, S("m"), out);
    else if (out.p[0] >= '0' && out.p[0] <= '9') out = str_cat(a, S("_"), out);
    if (is_c_keyword(out)) out = str_cat(a, out, S("_"));

    // Names a generated struct uses for its own bookkeeping.
    // Names a generated struct uses itself, and the handful of macro names a
    // system header is likely to have claimed.
    static const char *taken[] = {
        "present", "extra", "raw", "rest",
        // And the macro names a system header is most likely to have claimed.
        "NULL", "EOF", "errno", "stdin", "stdout", "stderr", "I", "complex",
        "INT_MAX", "INT_MIN", "SEEK_SET", "SEEK_CUR", "SEEK_END", "BUFSIZ",
    };
    for (size_t i = 0; i < sizeof taken / sizeof *taken; i++)
        if (str_eq(out, str_from(taken[i]))) return str_cat(a, out, S("_"));
    return out;
}

// SCREAMING_SNAKE for enum members, from an arbitrary JSON string value.
static Str enum_member_name(Arena *a, Str value)
{
    Sb   b    = sb_new(a);
    bool last_us = true;
    for (ptrdiff_t i = 0; i < value.n; i++) {
        char c = value.p[i];
        if (c >= 'a' && c <= 'z')      { sb_ch(&b, (char)(c - 'a' + 'A')); last_us = false; }
        else if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
                                       { sb_ch(&b, c); last_us = false; }
        else if (!last_us)             { sb_ch(&b, '_'); last_us = true; }
    }
    Str out = sb_done(&b, a);
    if (out.n == 0) return S("EMPTY");
    if (out.p[0] >= '0' && out.p[0] <= '9') out = str_cat(a, S("N"), out);
    return out;
}

// --- $ref --------------------------------------------------------------------

// --- cache -------------------------------------------------------------------

static TypeId *cache_slot(L *l, const Json *node)
{
    uint64_t h = (uint64_t)(uintptr_t)node * 0x9E3779B97F4A7C15u;
    int32_t  i = (int32_t)((h >> 32) & (CACHE_SLOTS - 1));
    for (;;) {
        if (!l->cache[i].node || l->cache[i].node == node) {
            l->cache[i].node = node;
            return &l->cache[i].id;
        }
        i = (i + 1) & (CACHE_SLOTS - 1);
    }
}

// --- helpers -----------------------------------------------------------------

static Str path_child(L *l, Str path, Str seg)
{
    return str_cat(l->a, str_cat(l->a, path, S("/")), seg);
}

static Str path_index(L *l, Str path, int32_t i)
{
    Sb b = sb_new(l->a);
    sb_str(&b, path);
    sb_ch(&b, '/');
    sb_i64(&b, i);
    return sb_done(&b, l->a);
}

static bool type_is(const Json *schema, Str want)
{
    const Json *t = json_get(schema, S("type"));
    if (!t) return false;
    if (t->kind == JSON_STR) return str_eq(t->str, want);
    if (t->kind == JSON_ARR)
        for (int32_t i = 0; i < t->arr.n; i++)
            if (t->arr.v[i].kind == JSON_STR && str_eq(t->arr.v[i].str, want))
                return true;
    return false;
}

static bool schema_is_nullable(const Json *schema)
{
    if (!schema) return false;
    const Json *n = json_get(schema, S("nullable")); // OpenAPI 3.0
    if (n && n->kind == JSON_BOOL && n->boolean) return true;
    if (type_is(schema, S("null"))) return true;
    // A null inside anyOf/oneOf is kept as a branch of the union, so it needs
    // no bit on the field.
    return false;
}

// OpenAPI spells integer and float widths as `format`, and it is the only
// trustworthy source for them: 7,500+ occurrences across the GitHub, Stripe and
// Kubernetes schemas, against which inferring a width from minimum/maximum
// would silently change struct layout whenever a bound moved.
static NumRepr num_repr_of(const Json *schema, bool is_integer)
{
    const Json *f = json_get(schema, S("format"));
    if (f && f->kind == JSON_STR) {
        if (str_eq(f->str, S("int32")))     return NUM_I32;
        if (str_eq(f->str, S("int64")))     return NUM_I64;
        if (str_eq(f->str, S("uint32")))    return NUM_U32;
        if (str_eq(f->str, S("uint64")))    return NUM_U64;
        if (str_eq(f->str, S("float")))     return NUM_F32;
        if (str_eq(f->str, S("double")))    return NUM_F64;
        // Stripe timestamps: seconds since the epoch, and they must not land
        // in a double.
        if (str_eq(f->str, S("unix-time"))) return NUM_I64;
    }
    return is_integer ? NUM_I64 : NUM_F64;
}

static bool flag_is_set(const Json *schema, Str key)
{
    const Json *v = json_get(schema, key);
    return v && v->kind == JSON_BOOL && v->boolean;
}

static Str doc_of(const Json *schema)
{
    const Json *d = json_get(schema, S("description"));
    return (d && d->kind == JSON_STR) ? d->str : (Str){0};
}

// --- object accumulation -----------------------------------------------------

// allOf in the wild is refinement: a $ref to a base plus a narrowing overlay.
// Flattening it means walking every branch and letting later ones win.
typedef struct {
    Json    **prop_schema;
    Str      *prop_name;
    // The base URI in force where each property was found. A member collected
    // from another document resolves its own references against that
    // document, not against whichever schema pulled it in.
    Str      *prop_base;
    int32_t   nprops, cap;

    Str      *required;
    int32_t   nreq, reqcap;

    const Json *additional; // last additionalProperties seen
    bool        saw_additional;

    Json       *pattern_value; // the first patternProperties value schema
    Str         pattern_base;
    int32_t     n_patterns;
} Acc;

static void acc_put(Acc *acc, Str name, Json *schema, Str base)
{
    for (int32_t i = 0; i < acc->nprops; i++) {
        if (!str_eq(acc->prop_name[i], name)) continue;
        acc->prop_schema[i] = schema;
        acc->prop_base[i]   = base;
        return;
    }
    if (acc->nprops == acc->cap) die("object with more than %d properties", acc->cap);
    acc->prop_name[acc->nprops]   = name;
    acc->prop_schema[acc->nprops] = schema;
    acc->prop_base[acc->nprops]   = base;
    acc->nprops++;
}

static void acc_require(Acc *acc, Str name)
{
    for (int32_t i = 0; i < acc->nreq; i++)
        if (str_eq(acc->required[i], name)) return;
    if (acc->nreq == acc->reqcap) die("object with more than %d required keys", acc->reqcap);
    acc->required[acc->nreq++] = name;
}

// `conditional` means the members found here belong to a branch that may not
// apply, so they join as optional however that branch marks them.
static void collect(L *l, Json *schema, Acc *acc, int depth, Str base,
                    bool conditional)
{
    if (depth > 64) die("subschemas nested too deep");

    Str id = json_get(schema, S("$id")) && json_get(schema, S("$id"))->kind == JSON_STR
                 ? json_get(schema, S("$id"))->str : (Str){0};
    if (id.n) base = uri_resolve(l->a, base, id);

    const Json *ref = json_get(schema, S("$ref"));
    if (ref && ref->kind == JSON_STR) {
        Str   inner;
        Json *target = refs_find(l->refs, ref->str, base, &inner);
        collect(l, target, acc, depth + 1, inner, conditional);
    }
    const Json *dref = json_get(schema, S("$dynamicRef"));
    if (dref && dref->kind == JSON_STR) {
        Str   inner;
        Json *target = refs_find_dynamic(l->refs, dref->str, &inner);
        collect(l, target, acc, depth + 1, inner.n ? inner : base, conditional);
    }

    const Json *all = json_get(schema, S("allOf"));
    if (all && all->kind == JSON_ARR)
        for (int32_t i = 0; i < all->arr.n; i++)
            collect(l, &all->arr.v[i], acc, depth + 1, base, conditional);

    // then/else and dependentSchemas describe shapes a document may also have.
    // A generated struct cannot be conditional, so their members are merged in
    // as optional -- the condition itself stays a validation matter.
    for (int pass = 0; pass < 2; pass++) {
        const Json *branch = json_get(schema, pass ? S("else") : S("then"));
        if (branch && branch->kind == JSON_OBJ)
            collect(l, (Json *)branch, acc, depth + 1, base, true);
    }
    Json *deps = json_get(schema, S("dependentSchemas"));
    if (deps && deps->kind == JSON_OBJ)
        for (int32_t i = 0; i < deps->obj.n; i++)
            collect(l, &deps->obj.v[i], acc, depth + 1, base, true);

    Json *props = json_get(schema, S("properties"));
    if (props && props->kind == JSON_OBJ)
        for (int32_t i = 0; i < props->obj.n; i++)
            acc_put(acc, props->obj.k[i], &props->obj.v[i], base);

    const Json *req = json_get(schema, S("required"));
    if (req && req->kind == JSON_ARR && !conditional)
        for (int32_t i = 0; i < req->arr.n; i++)
            if (req->arr.v[i].kind == JSON_STR) acc_require(acc, req->arr.v[i].str);

    const Json *ap = json_get(schema, S("additionalProperties"));
    if (ap) {
        acc->additional = ap;
        acc->saw_additional = true;
    }

    // patternProperties types members the schema does not name individually.
    // Matching the pattern needs a regex, which this does not have, so the
    // members land with the undeclared ones and keep their declared value type.
    Json *pp = json_get(schema, S("patternProperties"));
    if (pp && pp->kind == JSON_OBJ && pp->obj.n > 0) {
        acc->pattern_value = &pp->obj.v[0];
        acc->pattern_base  = base;
        acc->n_patterns   += pp->obj.n;
    }
}

static bool is_required(const Acc *acc, Str name)
{
    for (int32_t i = 0; i < acc->nreq; i++)
        if (str_eq(acc->required[i], name)) return true;
    return false;
}

// --- lowering ----------------------------------------------------------------

// An enum of strings becomes a C enum. Anything else -- numbers, mixed kinds --
// leaves the type to `type` and stays a validation matter, because there is no
// C type whose values are "1, 2 or 3".
static bool all_strings(const Json *values)
{
    for (int32_t i = 0; i < values->arr.n; i++)
        if (values->arr.v[i].kind != JSON_STR) return false;
    return true;
}

static void lower_enum(L *l, Type *t, const Json *values)
{
    t->kind     = T_ENUM;
    t->en.n     = values->arr.n;
    t->en.names = New(l->a, Str, t->en.n);
    t->en.values= New(l->a, Str, t->en.n);
    for (int32_t i = 0; i < values->arr.n; i++) {
        const Json *v = &values->arr.v[i];
        t->en.values[i] = v->str;
        t->en.names[i]  = enum_member_name(l->a, v->str);

        // Distinct values can reduce to the same identifier, so later ones
        // are numbered.
        for (int32_t j = 0; j < i; j++) {
            if (!same_ident(t->en.names[j], t->en.names[i])) continue;
            for (int32_t suffix = 2;; suffix++) {
                Sb b = sb_new(l->a);
                sb_str(&b, t->en.names[i]);
                sb_ch(&b, '_');
                sb_i64(&b, suffix);
                Str candidate = sb_done(&b, l->a);
                bool taken = false;
                for (int32_t k = 0; k < i; k++)
                    if (same_ident(t->en.names[k], candidate)) taken = true;
                if (!taken) {
                    t->en.names[i] = candidate;
                    break;
                }
            }
            break;
        }
    }
}

static void lower_tuple(L *l, TypeId id, Json *node, Json *prefix, Str path,
                        Str base)
{
    Field *fields = New(l->a, Field, prefix->arr.n);
    for (int32_t i = 0; i < prefix->arr.n; i++) {
        Sb b = sb_new(l->a);
        sb_ch(&b, '_');
        sb_i64(&b, i);
        Str name = sb_done(&b, l->a);
        fields[i] = (Field){
            .json     = name,
            .cname    = name,
            .doc      = doc_of(&prefix->arr.v[i]),
            .type     = lower(l, &prefix->arr.v[i],
                              path_index(l, path_child(l, path, S("prefixItems")), i),
                              base),
            .required = true,
        };
    }

    // `items` applies to whatever follows the prefix; `false` there means the
    // tuple is exactly this long.
    Json  *items = json_get(node, S("items"));
    TypeId rest  = NO_TYPE;
    if (items && !(items->kind == JSON_BOOL && !items->boolean))
        rest = lower(l, items, path_child(l, path, S("items")), base);

    Type *t      = ir_at(l->ir, id);
    t->kind      = T_TUPLE;
    t->tup.fields = fields;
    t->tup.n     = prefix->arr.n;
    t->tup.rest  = rest;
}

static void lower_array(L *l, TypeId id, Json *node, Str path, Str base)
{
    Json *prefix = json_get(node, S("prefixItems"));
    if (prefix && prefix->kind == JSON_ARR && prefix->arr.n > 0) {
        lower_tuple(l, id, node, prefix, path, base);
        return;
    }

    Json  *items = json_get(node, S("items"));
    TypeId elem  = items ? lower(l, items, path_child(l, path, S("items")), base)
                         : NO_TYPE;
    if (elem == NO_TYPE) { // untyped array: keep the bytes
        elem = ir_add(l->ir, T_RAW);
        ir_at(l->ir, elem)->path = path_child(l, path, S("items"));
        ir_at(l->ir, elem)->uses = 1;
    }
    const Json *maxi = json_get(node, S("maxItems"));
    const Json *mini = json_get(node, S("minItems"));
    Type *t          = ir_at(l->ir, id);
    t->kind          = T_ARRAY;
    t->arr.elem      = elem;
    t->arr.min_items = mini && mini->kind == JSON_NUM ? mini->num.i : 0;
    t->arr.max_items = maxi && maxi->kind == JSON_NUM ? maxi->num.i : -1;
}

// A two-branch union of some type and null, on a member, is better spelled as
// that type plus the member's null bit.
static TypeId without_null(L *l, TypeId id)
{
    Type *t = ir_at(l->ir, id);
    if (t->kind != T_UNION || t->un.n != 2 || t->name.n) return NO_TYPE;

    TypeId other = NO_TYPE;
    bool   saw_null = false;
    for (int32_t i = 0; i < 2; i++) {
        if (ir_at(l->ir, t->un.variants[i].type)->kind == T_NULL) saw_null = true;
        else other = t->un.variants[i].type;
    }
    return saw_null ? other : NO_TYPE;
}

static void lower_object(L *l, TypeId id, Json *schema, Str path, Str base)
{
    // Scratch must be its own arena, not a copy of the persistent one: the
    // property walk below allocates types, names and paths that have to
    // outlive this call, and those would land on top of the accumulator.
    // Save and restore gives the recursion a stack discipline.
    Arena saved = l->scratch;
    Acc   acc = {
        .cap          = 256,
        .reqcap       = 256,
        .prop_schema  = New(&l->scratch, Json *, 256),
        .prop_name    = New(&l->scratch, Str,    256),
        .prop_base    = New(&l->scratch, Str,    256),
        .required     = New(&l->scratch, Str,    256),
    };
    collect(l, schema, &acc, 0, base, false);

    bool open_bag = false, closed = false;
    TypeId extra  = NO_TYPE;

    if (acc.pattern_value) {
        if (acc.n_patterns > 1)
            warn("%.*s: %d patternProperties, so undeclared members take the "
                 "first one's type", (int)path.n, path.p, acc.n_patterns);
        extra = lower(l, acc.pattern_value,
                      path_child(l, path, S("patternProperties")),
                      acc.pattern_base);
    }
    if (acc.saw_additional) {
        const Json *ap = acc.additional;
        if (ap->kind == JSON_BOOL)      { open_bag = ap->boolean; closed = !ap->boolean; }
        else if (ap->kind == JSON_OBJ)  {
            if (ap->obj.n == 0) open_bag = true;
            else extra = lower(l, (Json *)ap, path_child(l, path, S("additionalProperties")), base);
        }
    }

    // No declared properties and nothing to type the values with: an opaque
    // bag. k8s RawExtension, DAP `body`, MCP `_meta` all land here, and a span
    // of the original bytes serves them better than a parse would.
    if (acc.nprops == 0 && extra == NO_TYPE) {
        Type *t = ir_at(l->ir, id);
        t->kind = closed ? T_STRUCT : T_RAW;
        if (closed) t->st.closed = true;
        l->scratch = saved;
        return;
    }

    // Values typed but no declared properties: a real dictionary.
    if (acc.nprops == 0 && extra != NO_TYPE) {
        Type *t    = ir_at(l->ir, id);
        t->kind    = T_MAP;
        t->map.val = extra;
        l->scratch = saved;
        return;
    }

    Field *fields = New(l->a, Field, acc.nprops);
    for (int32_t i = 0; i < acc.nprops; i++) {
        Str   name = acc.prop_name[i];
        Json *sub  = acc.prop_schema[i];
        const Json *dflt = json_get(sub, S("default"));
        fields[i] = (Field){
            .json         = name,
            .cname        = cname_of(l->a, name),
            .doc          = doc_of(sub),
            .type         = lower(l, sub, path_child(l, path_child(l, path, S("properties")), name),
                                  acc.prop_base[i]),
            .required     = is_required(&acc, name),
            .nullable     = !l->opts.null_as_absent && schema_is_nullable(sub),
            .deprecated   = flag_is_set(sub, S("deprecated")),
            .read_only    = flag_is_set(sub, S("readOnly")),
            .write_only   = flag_is_set(sub, S("writeOnly")),
            .default_json = dflt ? json_canonical(l->a, dflt) : (Str){0},
        };

        TypeId bare = without_null(l, fields[i].type);
        if (bare != NO_TYPE && !l->opts.null_as_absent) {
            fields[i].type     = bare;
            fields[i].nullable = true;
            ir_at(l->ir, bare)->uses++;
        }
    }

    // Two members can sanitise to the same identifier, so later collisions
    // are numbered.
    for (int32_t i = 0; i < acc.nprops; i++) {
        for (int32_t j = 0; j < i; j++) {
            if (!same_ident(fields[i].cname, fields[j].cname)) continue;
            for (int32_t suffix = 2;; suffix++) {
                Sb b = sb_new(l->a);
                sb_str(&b, fields[i].cname);
                sb_ch(&b, '_');
                sb_i64(&b, suffix);
                Str candidate = sb_done(&b, l->a);
                bool taken = false;
                for (int32_t k = 0; k < i; k++)
                    if (same_ident(fields[k].cname, candidate)) taken = true;
                if (!taken) {
                    fields[i].cname = candidate;
                    break;
                }
            }
            break;
        }
    }

    Type *t = ir_at(l->ir, id);
    t->kind        = T_STRUCT;
    t->st.fields   = fields;
    t->st.n        = acc.nprops;
    t->st.extra    = extra;
    t->st.closed   = closed;
    // Properties *and* an open bag: keep the whole object so a proxy can echo
    // what it did not understand. Kubernetes says the same thing its own way.
    t->st.keep_raw = open_bag || flag_is_set(schema, S("x-kubernetes-preserve-unknown-fields"));
    l->scratch     = saved;
}

// OpenAPI `discriminator`, in both spellings seen in the wild: the Swagger 2
// bare string (Kubernetes) and the OpenAPI 3 object with an optional mapping
// from tag value to branch (GitHub). Rare -- about 25 occurrences across the
// surveyed schemas -- but decisive, because it settles unions that no amount of
// structural reasoning can.
static void apply_discriminator(L *l, TypeId id, Json *parent, Str base)
{
    Json *d = json_get(parent, S("discriminator"));
    if (!d) return;

    Type *t = ir_at(l->ir, id);
    if (d->kind == JSON_STR) { t->un.disc_prop = d->str; return; }
    if (d->kind != JSON_OBJ) return;

    const Json *prop = json_get(d, S("propertyName"));
    if (prop && prop->kind == JSON_STR) t->un.disc_prop = prop->str;

    Json *mapping = json_get(d, S("mapping"));
    if (!mapping || mapping->kind != JSON_OBJ) return;
    for (int32_t i = 0; i < mapping->obj.n; i++) {
        const Json *target = &mapping->obj.v[i];
        if (target->kind != JSON_STR) continue;
        Str    mbase;
        TypeId want = *cache_slot(l, refs_find(l->refs, target->str, base, &mbase));
        if (want == NO_TYPE) continue;
        for (int32_t v = 0; v < t->un.n; v++)
            if (t->un.variants[v].type == want)
                t->un.variants[v].disc_value = mapping->obj.k[i];
    }
}

static void lower_union(L *l, TypeId id, const Json *alts, Str path, Str base)
{
    Variant *vs = New(l->a, Variant, alts->arr.n);
    int32_t  n  = 0;
    for (int32_t i = 0; i < alts->arr.n; i++) {
        Json *branch = (Json *)&alts->arr.v[i];
        TypeId bt = lower(l, branch, path_index(l, path_child(l, path, S("anyOf")), i), base);
        vs[n++] = (Variant){.type = bt, .doc = doc_of(branch)};
    }
    Type *t = ir_at(l->ir, id);
    t->kind        = T_UNION;
    t->un.variants = vs;
    t->un.n        = n;
}

// A bare `type` array like ["string","integer"] is a union over scalars,
// discriminated at decode time by the JSON token itself.
static void lower_type_array(L *l, TypeId id, Json *node, const Json *types,
                             Str path, Str base)
{
    Variant *vs = New(l->a, Variant, types->arr.n);
    int32_t  n  = 0;
    for (int32_t i = 0; i < types->arr.n; i++) {
        Str ty = types->arr.v[i].str;

        Str    bpath = path_child(l, path, ty);
        TypeId bt    = ir_add(l->ir, T_RAW);
        ir_at(l->ir, bt)->path = bpath;
        ir_at(l->ir, bt)->uses = 1;

        // "object" and "array" mean this same node read as that kind. The
        // 2020-12 meta-schema says ["object","boolean"]: a schema is either an
        // object with schema members or a bare true/false.
        if (str_eq(ty, S("object"))) {
            lower_object(l, bt, node, bpath, base);
        } else if (str_eq(ty, S("array"))) {
            lower_array(l, bt, node, bpath, base);
        } else {
            TypeKind k;
            if      (str_eq(ty, S("null")))    k = T_NULL;
            else if (str_eq(ty, S("string")))  k = T_STR;
            else if (str_eq(ty, S("integer"))) k = T_INT;
            else if (str_eq(ty, S("number")))  k = T_NUM;
            else if (str_eq(ty, S("boolean"))) k = T_BOOL;
            else die("unknown type %.*s", (int)ty.n, ty.p);
            ir_at(l->ir, bt)->kind = k;
            if (k == T_INT || k == T_NUM)
                ir_at(l->ir, bt)->num.repr = num_repr_of(node, k == T_INT);
        }
        vs[n++] = (Variant){.type = bt, .cname = ty};
    }
    if (n == 1) { // e.g. ["string","null"], or ["object"]
        Type *only = ir_at(l->ir, vs[0].type);
        Type *t    = ir_at(l->ir, id);
        Type  keep = *t;
        *t          = *only;
        t->path     = keep.path;
        t->uses     = keep.uses;
        t->is_def   = keep.is_def;
        t->name     = keep.name;
        t->doc      = keep.doc;
        t->aliases  = keep.aliases;
        t->n_aliases = keep.n_aliases;
        return;
    }
    Type *t        = ir_at(l->ir, id);
    t->kind        = T_UNION;
    t->un.variants = vs;
    t->un.n        = n;
}

static TypeId lower(L *l, Json *node, Str path, Str base)
{
    if (node->kind == JSON_BOOL) {
        // `true`/`false` as a schema: accept anything / accept nothing.
        TypeId id = ir_add(l->ir, T_RAW);
        ir_at(l->ir, id)->path = path;
        ir_at(l->ir, id)->uses = 1;
        return id;
    }
    if (node->kind != JSON_OBJ) die("%.*s: schema must be an object or boolean",
                                    (int)path.n, path.p);

    // Follow a lone $ref to its target so that the def's own identity, name and
    // cycle membership are what get recorded.
    // An $id here rebases every reference below it.
    const Json *idn = json_get(node, S("$id"));
    if (idn && idn->kind == JSON_STR) base = uri_resolve(l->a, base, idn->str);

    // A lone reference is followed to its target, so that the target's own
    // identity, name and cycle membership are what get recorded.
    for (int dyn = 0; dyn < 2; dyn++) {
        const Json *rn = json_get(node, dyn ? S("$dynamicRef") : S("$ref"));
        if (!rn || rn->kind != JSON_STR) continue;
        if (json_has(node, S("allOf")) || json_has(node, S("properties"))) break;

        Str   inner;
        Json *target = dyn ? refs_find_dynamic(l->refs, rn->str, &inner)
                           : refs_find(l->refs, rn->str, base, &inner);
        if (target == node) break; // a self reference cannot be followed
        TypeId got = lower(l, target, rn->str, inner.n ? inner : base);
        ir_at(l->ir, got)->uses++;
        return got;
    }

    TypeId *slot = cache_slot(l, node);
    if (*slot != NO_TYPE) { ir_at(l->ir, *slot)->uses++; return *slot; }

    // Structural dedup, so the same inline shape in twenty places is one type.
    Str canonical = json_canonical(l->a, node);
    TypeId existing = ir_lookup(l->ir, canonical);
    if (existing != NO_TYPE) {
        *slot = existing;
        ir_at(l->ir, existing)->uses++;
        return existing;
    }

    // Placeholder first: a $ref that cycles back finds this id and stops.
    TypeId id = ir_add(l->ir, T_RAW);
    *slot     = id;
    ir_intern(l->ir, canonical, id);
    {
        Type *t = ir_at(l->ir, id);
        t->path = path;
        t->doc        = doc_of(node);
        t->uses       = 1;
    }

    // Kubernetes marks these two shapes with extensions rather than with
    // schema keywords, and a CRD-derived schema is full of them.
    if (flag_is_set(node, S("x-kubernetes-int-or-string"))) {
        Variant *vs = New(l->a, Variant, 2);
        TypeId   si = ir_add(l->ir, T_STR);
        TypeId   ii = ir_add(l->ir, T_INT);
        ir_at(l->ir, si)->path = path;  ir_at(l->ir, si)->uses = 1;
        ir_at(l->ir, ii)->path = path;  ir_at(l->ir, ii)->uses = 1;
        ir_at(l->ir, ii)->num.repr = NUM_I64;
        vs[0] = (Variant){.type = si, .cname = S("string")};
        vs[1] = (Variant){.type = ii, .cname = S("integer")};
        Type *t        = ir_at(l->ir, id);
        t->kind        = T_UNION;
        t->un.variants = vs;
        t->un.n        = 2;
        return id;
    }

    const Json *en    = json_get(node, S("enum"));
    const Json *cst   = json_get(node, S("const"));
    const Json *anyof = json_get(node, S("anyOf"));
    const Json *oneof = json_get(node, S("oneOf"));
    const Json *ty    = json_get(node, S("type"));

    if (cst) {
        Type *t = ir_at(l->ir, id);
        switch (cst->kind) {
        case JSON_STR:
            // A const string is a one-member enum, which keeps it usable as a
            // discriminator rather than erasing it to a plain string.
            t->kind         = T_ENUM;
            t->en.n         = 1;
            t->en.values    = New(l->a, Str, 1);
            t->en.names     = New(l->a, Str, 1);
            t->en.values[0] = cst->str;
            t->en.names[0]  = enum_member_name(l->a, cst->str);
            return id;
        case JSON_NUM:
            t->kind        = cst->is_int ? T_INT : T_NUM;
            t->num.repr    = num_repr_of(node, cst->is_int);
            t->num.has_min = t->num.has_max = true;
            t->num.min = t->num.max = cst->num.f;
            return id;
        case JSON_BOOL:
            t->kind = T_BOOL;
            return id;
        default:
            // A const object, array or null carries no information worth a
            // field of its own; the bytes are kept so it can be echoed.
            t->kind = T_RAW;
            return id;
        }
    }
    if (en && en->kind == JSON_ARR && en->arr.n > 0 && all_strings(en)) {
        lower_enum(l, ir_at(l->ir, id), en);
        return id;
    }
    if (anyof && anyof->kind == JSON_ARR) {
        lower_union(l, id, anyof, path, base);
        apply_discriminator(l, id, node, base);
        return id;
    }
    if (oneof && oneof->kind == JSON_ARR) {
        lower_union(l, id, oneof, path, base);
        apply_discriminator(l, id, node, base);
        return id;
    }

    if (ty && ty->kind == JSON_ARR) {
        lower_type_array(l, id, node, ty, path, base);
        return id;
    }

    if (json_has(node, S("allOf")) || json_has(node, S("properties")) ||
        type_is(node, S("object")) || json_has(node, S("additionalProperties"))) {
        lower_object(l, id, node, path, base);
        return id;
    }

    if (type_is(node, S("array")) || json_has(node, S("prefixItems"))) {
        lower_array(l, id, node, path, base);
        return id;
    }

    Type *t = ir_at(l->ir, id);
    if (type_is(node, S("string"))) {
        const Json *f = json_get(node, S("format"));
        t->kind = (f && f->kind == JSON_STR && str_eq(f->str, S("byte")))
                      ? T_BYTES : T_STR;
        return id;
    }
    if (type_is(node, S("integer")) || type_is(node, S("number"))) {
        bool is_int = type_is(node, S("integer"));
        t->kind      = is_int ? T_INT : T_NUM;
        t->num.repr  = num_repr_of(node, is_int);
        const Json *mn = json_get(node, S("minimum"));
        const Json *mx = json_get(node, S("maximum"));
        if (mn && mn->kind == JSON_NUM) { t->num.has_min = true; t->num.min = mn->num.f; }
        if (mx && mx->kind == JSON_NUM) { t->num.has_max = true; t->num.max = mx->num.f; }
        return id;
    }
    if (type_is(node, S("boolean"))) {
        t->kind = T_BOOL;
        return id;
    }
    if (type_is(node, S("null"))) {
        t->kind = T_NULL;
        return id;
    }

    t->kind = T_RAW; // no `type`, no shape: opaque
    return id;
}

// --- entry -------------------------------------------------------------------

// Type names the runtime defines under the same prefix. A definition called
// Str or Arena would generate a header that does not compile.
static bool runtime_owns(Str bare)
{
    static const char *mine[] = {"Str", "Bytes", "Raw", "Arena", "Err", "Heap",
                                 "Dec", "Enc", "Count", "Mark", "Block"};
    for (size_t i = 0; i < sizeof mine / sizeof *mine; i++)
        if (str_eq(bare, str_from(mine[i]))) return true;
    return false;
}

static Str def_cname(Arena *a, Str prefix, Str name)
{
    Sb   b     = sb_new(a);
    bool upper = true;
    for (ptrdiff_t k = 0; k < name.n; k++) {
        char c = name.p[k];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9');
        if (!ok) {
            upper = true;
            continue;
        }
        if (upper && c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        sb_ch(&b, c);
        upper = false;
    }

    Str bare = sb_done(&b, a);
    if (runtime_owns(bare)) bare = str_cat(a, bare, S("_"));
    return str_cat(a, prefix, bare);
}


void schema_lower(Ir *ir, Json *root, Str base, Refs *refs, LowerOpts opts)
{
    Arena *a = ir->a;
    L l = {
        .ir      = ir,
        .a       = a,
        .root    = root,
        .refs    = refs,
        .opts    = opts,
        .cache   = New(a, typeof(*l.cache), CACHE_SLOTS),
        .scratch = arena_new(1 << 22),
    };

    // Named definitions first, so they own their names and so later $refs hit
    // an already-lowered type.
    for (int pass = 0; pass < 2; pass++) {
        Json *defs = json_get(root, pass ? S("definitions") : S("$defs"));
        if (!defs || defs->kind != JSON_OBJ) continue;
        for (int32_t i = 0; i < defs->obj.n; i++) {
            Str   name = defs->obj.k[i];
            Str   path = str_cat(a, pass ? S("#/definitions/") : S("#/$defs/"), name);
            TypeId id  = lower(&l, &defs->obj.v[i], path, base);
            Type  *t   = ir_at(ir, id);
            t->is_def  = true;

            Str cname = def_cname(a, ir->prefix, name);
            // Identical definitions share one type; the extra names become
            // typedefs. The type's own path picks the real name, so a
            // definition that is only a $ref to another does not claim it by
            // appearing earlier.
            if (t->name.n == 0) {
                t->name = cname;
            } else if (!str_eq(t->name, cname)) {
                if (str_eq(path, t->path)) {
                    ir_add_alias(ir, id, t->name);
                    t->name = cname;
                } else {
                    ir_add_alias(ir, id, cname);
                }
            }
        }
    }

    // A root schema that is itself a type, named from the last segment of its
    // $id: .../2020-12/schema becomes <prefix>Schema.
    if (json_has(root, S("type")) || json_has(root, S("properties")) ||
        json_has(root, S("anyOf")) || json_has(root, S("allOf"))) {
        TypeId id = lower(&l, root, S("#"), base);
        Type  *t  = ir_at(ir, id);
        t->is_def = true;
        if (t->name.n == 0) {
            ptrdiff_t cut = base.n;
            while (cut > 0 && base.p[cut - 1] != '/' && base.p[cut - 1] != ':') cut--;
            Str leaf = str_cut(base, cut);
            t->name = leaf.n ? def_cname(a, ir->prefix, leaf)
                             : str_cat(a, ir->prefix, S("Root"));
        }
    }

    ir_mark_cycles(ir);
    ir_assign_names(ir);
    ir_plan_dispatch(ir);
}
