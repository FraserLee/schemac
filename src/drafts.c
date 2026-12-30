// The readers of the older drafts. Each copies what it decodes into the structs of
// 2020-12, the only ones the rest of schemac knows.
#define JS03_IMPLEMENTATION
#define JS04_IMPLEMENTATION
#define JS06_IMPLEMENTATION
#define JS07_IMPLEMENTATION
#define JS19_IMPLEMENTATION
#define SCHEMAC_VALIDATE 1
#include "meta-schema/js2019-09.h"
#include "meta-schema/js2020-12.h"
#include "meta-schema/jsDraft-03.h"
#include "meta-schema/jsDraft-04.h"
#include "meta-schema/jsDraft-06.h"
#include "meta-schema/jsDraft-07.h"
#include "schemac.h"

#include <ctype.h>
#include <string.h>

// The readers number their errors alike.
#define HOOK(js, Js, JS)                                                       \
    static_assert((int)JS##_ERR_DUPLICATE == JS_ERR_DUPLICATE);                \
    void schemac_##js##_fail_hook(const char *at, enum Js##Err err)            \
    {                                                                          \
        schemac_js_fail_hook(at, (enum JsErr)err);                             \
    }

HOOK(js04, Js04, JS04)
HOOK(js06, Js06, JS06)
HOOK(js07, Js07, JS07)
HOOK(js19, Js19, JS19)

// But draft-03's meta-schema enumerates nothing, so its reader lacks JS_ERR_ENUM.
static_assert((int)JS03_ERR_DUPLICATE + 1 == JS_ERR_DUPLICATE);
void schemac_js03_fail_hook(const char *at, enum Js03Err err)
{
    int n = (int)err;
    if (n >= JS_ERR_ENUM) n++;
    schemac_js_fail_hook(at, (enum JsErr)n);
}

// Leave a note for schema.c among the unknown keywords, as they can hold only JSON: with a
// key of "==items", that the schema spells its items as text says; with "=contains", that
// contains evaluates nothing.
static void mark(Arena *a, struct JsObject *o, const char *key, const char *text)
{
    typeof(o->extra.v) v = New(a, typeof(*v), o->extra.n + 1);
    for (uint32_t i = 0; i < o->extra.n; i++) v[i] = o->extra.v[i];
    v[o->extra.n].k = key;
    v[o->extra.n].v = (struct Raw){str_fmt(a, "\"%s\"", text).p, (uint32_t)strlen(text) + 2};
    o->extra.v = v;
    o->extra.n++;
}

static struct JsSchema object_schema(struct JsObject *o)
{
    return (struct JsSchema){.kind = JS_SCHEMA_OBJECT, .object = o};
}

static struct JsSchema boolean_schema(bool b)
{
    return (struct JsSchema){.kind = JS_SCHEMA_BOOLEAN, .boolean = b};
}

// Up to draft-07 an $id of "#name" is an $anchor. Other fragments mean nothing, nor does
// an $id beside $ref.
static void fragment_id(struct JsObject *o, bool root)
{
    const char *id = o->_id;
    if (!id) return;
    if (id[0] == '#' && isalpha((unsigned char)id[1])) o->_anchor = id + 1;
    if (id[0] == '#' || (o->_ref && !root)) o->_id = nullptr;
}

#define DRAFT      3
#define OLD(name)  Js03##name
#define OLD_(name) JS03_##name
#define DECODE     js03_decode_object
#define JS03_ADDITIONAL_ITEMS_BOOLEAN JS03_ADDITIONAL_PROPERTIES_BOOLEAN
#include "draft.h"

#define DRAFT      4
#define OLD(name)  Js04##name
#define OLD_(name) JS04_##name
#define DECODE     js04_decode_object
#include "draft.h"

#define DRAFT      6
#define OLD(name)  Js06##name
#define OLD_(name) JS06_##name
#define DECODE     js06_decode_schema
#include "draft.h"

#define DRAFT      7
#define OLD(name)  Js07##name
#define OLD_(name) JS07_##name
#define DECODE     js07_decode_schema
#include "draft.h"

#define DRAFT      2019
#define OLD(name)  Js19##name
#define OLD_(name) JS19_##name
#define DECODE     js19_decode_schema
#include "draft.h"

// An anchored $recursiveRef is a $dynamicRef to the one anchor with no name.
static void Js19Step(Arena *, const struct Js19Object *o, const struct Js19Object *resource,
                     struct JsObject *to)
{
    if (o == resource && o->_recursiveAnchor) to->_dynamicAnchor = "";
    if (!o->_recursiveRef) return;
    if (resource->_recursiveAnchor) {
        to->_dynamicRef = o->_recursiveRef;
        return;
    }
    if (o->_ref)
        diag_fail(o->_recursiveRef,
                  S("$recursiveRef: beside $ref, it needs a $recursiveAnchor to refer to"),
                  (Str){0});
    to->_ref = o->_recursiveRef;
}

// --- draft-03 ----------------------------------------------------------------

static void sole(bool taken)
{
    if (taken)
        diag_fail(nullptr, S("a draft-03 schema has type, extends, disallow or divisibleBy "
                             "beside the anyOf, allOf, not or multipleOf that replaced it"),
                  (Str){0});
}

// 0 for "any".
static enum JsSimpleTypes type_named(const char *name)
{
    static const char *const names[] = {"any", "array", "boolean", "integer", "null",
                                        "number", "object", "string"};
    for (int i = 0; i < 8; i++)
        if (strcmp(name, names[i]) == 0) return (enum JsSimpleTypes)i;
    diag_fail(name, S("type: not one of the seven JSON type names, nor any"), (Str){0});
}

// Whether t, or what it says of the resource it refers to, is one type but not array.
static bool no_array(const struct Js03Object *o, const struct Js03Object *resource)
{
    if (o->_ref && strcmp(o->_ref, "#") == 0) o = resource;
    enum JsSimpleTypes one = o->type.kind == JS03_TYPE_STRING ? type_named(o->type.string) : 0;
    return one && one != JS_SIMPLE_TYPES_ARRAY;
}

// Say in to what a type or a disallow lists. One that lists schemas is an anyOf.
static void list_types(Arena *a, const struct Js03Type *t, const struct Js03Object *resource,
                       struct JsObject *to)
{
    uint32_t n = t->array.n, schemas = 0;
    if (t->kind != JS03_TYPE_ARRAY) {
        enum JsSimpleTypes one = t->kind ? type_named(t->string) : 0;
        if (one) to->type = (struct JsObject_Type){JS_OBJECT_TYPE_SIMPLE_TYPES, {one}};
        return;
    }

    if (!n) diag_fail(nullptr, S("a draft-03 type or disallow lists no types"), (Str){0});

    bool                typed = to->items; // whether items can move to the branch it is for
    enum JsSimpleTypes *names = New(a, enum JsSimpleTypes, n);
    for (uint32_t i = 0; i < n; i++) {
        const struct Js03Array *it = &t->array.v[i];
        if (it->kind == JS03_ARRAY_OBJECT) {
            schemas++;
            typed &= no_array(&it->object, resource);
        } else if (!(names[i] = type_named(it->string))) {
            return;
        }
    }
    if (!schemas) {
        to->type.kind    = JS_OBJECT_TYPE_ARRAY;
        to->type.array.v = names;
        to->type.array.n = n;
        return;
    }

    sole(to->anyOf.v);
    to->anyOf.v = New(a, struct JsSchema, n);
    to->anyOf.n = n;
    for (uint32_t i = 0; i < n; i++) {
        const struct Js03Array *it = &t->array.v[i];
        if (!names[i]) {
            to->anyOf.v[i] = *Js03Schemas(a, &it->object, 1, resource);
            continue;
        }
        struct JsObject *branch = New(a, struct JsObject, 1);
        branch->type   = (struct JsObject_Type){JS_OBJECT_TYPE_SIMPLE_TYPES, {names[i]}};
        to->anyOf.v[i] = object_schema(branch);
        if (names[i] != JS_SIMPLE_TYPES_ARRAY || !typed) continue;
        branch->prefixItems = to->prefixItems;
        branch->items       = to->items;
        branch->extra       = to->extra;
        to->prefixItems.v   = nullptr;
        to->prefixItems.n   = 0;
        to->items           = nullptr;
    }
    mark(a, to, "==anyOf", "type");
}

static void Js03Step(Arena *a, const struct Js03Object *o, const struct Js03Object *resource,
                     struct JsObject *to)
{
    list_types(a, &o->type, resource, to);

    // Each property says whether it is required.
    to->required.v = New(a, const char *, o->properties.n);
    for (uint32_t i = 0; i < o->properties.n; i++)
        if (o->properties.v[i].v.required)
            to->required.v[to->required.n++] = o->properties.v[i].k;
    if (!to->required.n) to->required.v = nullptr;

    if (o->has.divisibleBy) {
        sole(o->has.multipleOf);
        to->multipleOf     = o->divisibleBy;
        to->has.multipleOf = true;
        mark(a, to, "==multipleOf", "divisibleBy");
    }
    if (o->disallow.kind) {
        sole(o->not_);
        struct JsObject *no = New(a, struct JsObject, 1);
        struct Js03Type  type;
        static_assert(sizeof type == sizeof o->disallow);
        memcpy(&type, &o->disallow, sizeof type);
        list_types(a, &type, resource, no);
        *(to->not_ = New(a, struct JsSchema, 1)) = object_schema(no);
        mark(a, to, "==not", "disallow");
    }
    if (o->extends) {
        sole(o->allOf.v);
        bool many   = o->extends->kind == JS03_ITEMS_ARRAY;
        to->allOf.n = many ? o->extends->array.n : 1;
        to->allOf.v = Js03Schemas(a, many ? o->extends->array.v : o->extends->object,
                                  to->allOf.n, resource);
        mark(a, to, "==allOf", "extends");
    }
}

// --- choosing one ------------------------------------------------------------

// The root's $schema, found before anything has checked the text.
static Str schema_uri(char *p)
{
    int depth = 0;
    for (; *p; p++) {
        if (*p == '{' || *p == '[') depth++;
        if (*p == '}' || *p == ']') depth--;
        if (*p != '"') continue;

        char *key = ++p;
        while (*p && *p != '"') {
            if (*p == '\\' && p[1]) p++;
            p++;
        }
        if (!*p) break;
        char *value = p + 1 + strspn(p + 1, " \t\r\n:");
        if (depth == 1 && *value == '"' && str_eq((Str){key, p - key}, S("$schema")))
            return (Str){value + 1, (ptrdiff_t)strcspn(value + 1, "\"")};
    }
    return (Str){0};
}

size_t draft_read(Arena *a, char *text, struct Arena *data, struct Arena *scratch,
                  struct JsSchema *doc)
{
    static const struct { const char *uri; typeof(draft_read) *read; } drafts[] = {
        {"draft-03/schema",      Js03Read},
        {"draft-04/schema",      Js04Read},
        {"draft-06/schema",      Js06Read},
        {"draft-07/schema",      Js07Read},
        {"draft/2019-09/schema", Js19Read},
        {"draft/2020-12/schema", nullptr},
    };
    Str uri = schema_uri(text), name = uri;
    if (!uri.n) return js_decode_schema(text, data, scratch, doc);

    if (name.p[name.n - 1] == '#') name.n--;
    name = str_cut(name, str_starts(name, S("https")) ? 5 : 4);
    for (size_t i = 0; i < sizeof drafts / sizeof *drafts; i++) {
        if (!str_eq(name, str_fmt(a, "://json-schema.org/%s", drafts[i].uri))) continue;
        if (drafts[i].read) return drafts[i].read(a, text, data, scratch, doc);
        return js_decode_schema(text, data, scratch, doc);
    }
    diag_warn(uri.p, diag_fmt("$schema: %S has no reader, so this is read as 2020-12", uri));
    return js_decode_schema(text, data, scratch, doc);
}
