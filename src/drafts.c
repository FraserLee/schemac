// The readers of the older drafts. Each copies what it decodes into the structs of
// 2020-12, the only ones the rest of schemac knows.
#define JS04_IMPLEMENTATION
#define JS06_IMPLEMENTATION
#define JS07_IMPLEMENTATION
#define JS19_IMPLEMENTATION
#define SCHEMAC_VALIDATE 1
#include "meta-schema/js2019-09.h"
#include "meta-schema/js2020-12.h"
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
