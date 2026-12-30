// Copies a schema of one older draft into the structs of 2020-12. drafts.c includes this
// once per draft, with DRAFT its number, OLD and OLD_ spelling its types and constants,
// and DECODE its decoder.

#if DRAFT < 6 // where every schema is an object, the root too
#define SCHEMA        struct OLD(Object)
#define ARM           object
#define KIND(name)    OLD_(name)
#else
#define SCHEMA        struct OLD(Schema)
#define ARM           schema
#define KIND(name)    OLD_(OBJECT_##name)
#endif

static struct JsObject *OLD(Copy)(Arena *a, const struct OLD(Object) *o,
                                  const struct OLD(Object) *resource);

static struct JsSchema *OLD(Schemas)(Arena *a, const SCHEMA *from, uint32_t n,
                                     const struct OLD(Object) *resource)
{
    if (!from) return nullptr;
    struct JsSchema *to = New(a, struct JsSchema, n);
    for (uint32_t i = 0; i < n; i++) {
#if DRAFT < 6
        to[i] = object_schema(OLD(Copy)(a, &from[i], resource));
#else
        to[i] = from[i].kind == OLD_(SCHEMA_OBJECT)
                    ? object_schema(OLD(Copy)(a, from[i].object, resource))
                    : boolean_schema(from[i].boolean);
#endif
    }
    return to;
}

#define SAME(f)   to->f = o->f;
#define NUMBER(f) to->f = o->f; to->has.f = o->has.f;
#define LIST(f)                                                                \
    static_assert(sizeof *to->f.v == sizeof *o->f.v);                          \
    to->f.v = (void *)o->f.v; to->f.n = o->f.n;
#define UNION(f)                                                               \
    static_assert(sizeof to->f == sizeof o->f);                                \
    memcpy(&to->f, &o->f, sizeof to->f);
#define ONE(f)    to->f = OLD(Schemas)(a, o->f, 1, resource);
#define MANY(f)   to->f.v = OLD(Schemas)(a, o->f.v, o->f.n, resource); to->f.n = o->f.n;
#define MAP(f)                                                                 \
    if (o->f.v) to->f.v = New(a, typeof(*to->f.v), o->f.n);                    \
    for (; to->f.n < o->f.n; to->f.n++) {                                      \
        to->f.v[to->f.n].k = o->f.v[to->f.n].k;                                \
        to->f.v[to->f.n].v = *OLD(Schemas)(a, &o->f.v[to->f.n].v, 1, resource); \
    }

#if DRAFT < 6
#define REST(f, from)                                                          \
    if (o->from && o->from->kind == OLD_(ADDITIONAL_ITEMS_BOOLEAN))            \
        *(to->f = New(a, struct JsSchema, 1)) = boolean_schema(o->from->boolean); \
    else if (o->from)                                                          \
        to->f = OLD(Schemas)(a, o->from->object, 1, resource);
#define EXCLUSIVE(f, bound)                                                    \
    if (o->f && o->has.bound) {                                                \
        to->f = o->bound; to->has.f = true;                                    \
        to->bound = 0;    to->has.bound = false;                               \
        mark(a, to, "==" #f, #bound);                                          \
    }
#else
#define REST(f, from)       to->f = OLD(Schemas)(a, o->from, 1, resource);
#define EXCLUSIVE(f, bound) NUMBER(f)
#endif

#if DRAFT == 3 || DRAFT == 2019
static void OLD(Step)(Arena *a, const struct OLD(Object) *o,
                      const struct OLD(Object) *resource, struct JsObject *to);
#endif

// resource is the root of the document or $id that o is in, or null at the former.
static struct JsObject *OLD(Copy)(Arena *a, const struct OLD(Object) *o,
                                  const struct OLD(Object) *resource)
{
    struct JsObject *to = New(a, struct JsObject, 1);
    bool             root = !resource;
#if DRAFT < 6
    const char *id = o->_id ? o->_id : o->id;
#else
    const char *id = o->_id;
#endif
    if (root || id) resource = o;

    LIST(extra) // first, as others mark it
    to->_id = id;
    SAME(_schema) SAME(_ref) SAME(_anchor) SAME(_comment)
    SAME(title) SAME(description) SAME(default_) LIST(examples)
    NUMBER(deprecated) NUMBER(readOnly) NUMBER(writeOnly)
    SAME(const_) LIST(enum_) SAME(format)
    NUMBER(multipleOf) NUMBER(maximum) NUMBER(minimum)
    EXCLUSIVE(exclusiveMaximum, maximum) EXCLUSIVE(exclusiveMinimum, minimum)
    NUMBER(maxLength) NUMBER(minLength) SAME(pattern)
    SAME(contentEncoding) SAME(contentMediaType) ONE(contentSchema)
    NUMBER(maxItems) NUMBER(minItems) NUMBER(uniqueItems)
    MANY(prefixItems) ONE(contains) NUMBER(maxContains) NUMBER(minContains)
    NUMBER(maxProperties) NUMBER(minProperties) LIST(dependentRequired)
    MAP(properties) MAP(patternProperties) REST(additionalProperties, additionalProperties)
    ONE(propertyNames) MAP(dependentSchemas) ONE(unevaluatedItems) ONE(unevaluatedProperties)
    ONE(if_) ONE(then) ONE(else_) MANY(allOf) MANY(anyOf) MANY(oneOf) ONE(not_)
    MAP(_defs) MAP(definitions)
    NUMBER(nullable) UNION(discriminator)
    NUMBER(x_kubernetes_int_or_string) NUMBER(x_kubernetes_preserve_unknown_fields)
    NUMBER(schemac_inline) NUMBER(schemac_inline_size) SAME(schemac_identifier)
    NUMBER(schemac_indirect) NUMBER(schemac_apply_default) NUMBER(schemac_discard)
    SAME(schemac_extends)

    if (o->items && o->items->kind == KIND(ITEMS_ARRAY)) {
        to->prefixItems.v = OLD(Schemas)(a, o->items->array.v, o->items->array.n, resource);
        to->prefixItems.n = o->items->array.n;
        REST(items, additionalItems)
        mark(a, to, "==prefixItems", "items");
        mark(a, to, "==items", "additionalItems");
    } else if (o->items) {
        to->items = OLD(Schemas)(a, o->items->ARM, 1, resource);
    }
    if (o->contains) mark(a, to, "=contains", "");

    if (o->dependencies.n)
        to->dependencies.v = New(a, struct JsDependenciesEntry, o->dependencies.n);
    for (; to->dependencies.n < o->dependencies.n; to->dependencies.n++) {
        const struct OLD(DependenciesEntry) *d = &o->dependencies.v[to->dependencies.n];
        struct JsDependenciesEntry          *e = &to->dependencies.v[to->dependencies.n];
        e->k      = d->k;
        e->v.kind = JS_OBJECT_DEPENDENCIES_STRING_ARRAY;
#if DRAFT == 3
        if (d->v.kind == JS03_DEPENDENCIES_STRING)
            e->v.string_array = (struct JsStringArray){(const char **)&d->v.string, 1};
        else if (d->v.kind == JS03_DEPENDENCIES_ARRAY)
            e->v.string_array = (struct JsStringArray){d->v.array.v, d->v.array.n};
#else
        if (d->v.kind == KIND(DEPENDENCIES_STRING_ARRAY))
            e->v.string_array = (struct JsStringArray){d->v.string_array.v,
                                                       d->v.string_array.n};
#endif
        else
            e->v = (struct JsObject_Dependencies){
                .kind   = JS_OBJECT_DEPENDENCIES_SCHEMA,
                .schema = *OLD(Schemas)(a, &d->v.ARM, 1, resource),
            };
    }

#if DRAFT != 3
    LIST(required) UNION(type)
#endif
#if DRAFT == 3 || DRAFT == 2019
    OLD(Step)(a, o, resource, to);
#endif
#if DRAFT < 2019
    fragment_id(to, root);
#endif
    return to;
}

static size_t OLD(Read)(Arena *a, char *text, struct Arena *data, struct Arena *scratch,
                        struct JsSchema *doc)
{
    SCHEMA *old  = New(a, SCHEMA, 1);
    size_t  used = DECODE(text, data, scratch, old);
    *doc = *OLD(Schemas)(a, old, 1, nullptr);
    return used;
}

#undef SCHEMA
#undef ARM
#undef KIND
#undef SAME
#undef NUMBER
#undef LIST
#undef UNION
#undef ONE
#undef MANY
#undef MAP
#undef REST
#undef EXCLUSIVE
#undef DRAFT
#undef OLD
#undef OLD_
#undef DECODE
