#include "refs.h"

#include <string.h>

Refs refs_new(Arena *a, int32_t cap)
{
    return (Refs){
        .a = a,
        .ids = New(a, Target, cap), .cap_ids = cap,
        .dynamic = New(a, Target, cap), .cap_dynamic = cap,
    };
}

// --- URIs --------------------------------------------------------------------

static ptrdiff_t find_char(Str s, char c)
{
    for (ptrdiff_t i = 0; i < s.n; i++)
        if (s.p[i] == c) return i;
    return -1;
}

static bool has_scheme(Str s)
{
    // scheme = ALPHA *( ALPHA / DIGIT / "+" / "-" / "." ) ":"
    if (s.n == 0) return false;
    char c = s.p[0];
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) return false;
    for (ptrdiff_t i = 1; i < s.n; i++) {
        c = s.p[i];
        if (c == ':') return i > 0;
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.';
        if (!ok) return false;
    }
    return false;
}

// RFC 3986 section 5.2.4.
static Str remove_dot_segments(Arena *a, Str path)
{
    char     *out = New(a, char, path.n + 1);
    ptrdiff_t n = 0;
    ptrdiff_t i = 0;

    while (i < path.n) {
        Str rest = str_cut(path, i);
        if (rest.n >= 3 && memcmp(rest.p, "../", 3) == 0) {
            i += 3;
        } else if (rest.n >= 2 && memcmp(rest.p, "./", 2) == 0) {
            i += 2;
        } else if (rest.n >= 3 && memcmp(rest.p, "/./", 3) == 0) {
            i += 2;
        } else if (rest.n == 2 && memcmp(rest.p, "/.", 2) == 0) {
            out[n++] = '/';
            i += 2;
        } else if (rest.n >= 4 && memcmp(rest.p, "/../", 4) == 0) {
            while (n > 0 && out[n - 1] != '/') n--;
            if (n > 0) n--;
            i += 3;
        } else if (rest.n == 3 && memcmp(rest.p, "/..", 3) == 0) {
            while (n > 0 && out[n - 1] != '/') n--;
            if (n > 0) n--;
            out[n++] = '/';
            i += 3;
        } else if (rest.n == 1 && rest.p[0] == '.') {
            i += 1;
        } else if (rest.n == 2 && memcmp(rest.p, "..", 2) == 0) {
            i += 2;
        } else {
            if (path.p[i] == '/') out[n++] = path.p[i++];
            while (i < path.n && path.p[i] != '/') out[n++] = path.p[i++];
        }
    }
    return (Str){out, n};
}

Str uri_resolve(Arena *a, Str base, Str ref)
{
    if (ref.n == 0) return base;
    if (has_scheme(ref)) return ref;
    if (base.n == 0) return ref;

    // Split the base into scheme+authority and path, keeping any fragment off.
    ptrdiff_t hash = find_char(base, '#');
    Str       b    = hash < 0 ? base : (Str){base.p, hash};

    ptrdiff_t authority_end = b.n;
    ptrdiff_t scheme_end    = find_char(b, ':');
    if (scheme_end >= 0 && b.n > scheme_end + 2 &&
        b.p[scheme_end + 1] == '/' && b.p[scheme_end + 2] == '/') {
        authority_end = scheme_end + 3;
        while (authority_end < b.n && b.p[authority_end] != '/') authority_end++;
    } else if (scheme_end >= 0) {
        authority_end = scheme_end + 1;
    }
    Str prefix = {b.p, authority_end};
    Str b_path = str_cut(b, authority_end);

    if (ref.p[0] == '#') return str_cat(a, b, ref);
    if (ref.n >= 2 && ref.p[0] == '/' && ref.p[1] == '/')
        return str_cat(a, (Str){b.p, scheme_end + 1}, ref);
    if (ref.p[0] == '/')
        return str_cat(a, prefix, remove_dot_segments(a, ref));

    // Merge with the base path, which means dropping its last segment.
    ptrdiff_t cut = b_path.n;
    while (cut > 0 && b_path.p[cut - 1] != '/') cut--;
    Str merged = str_cat(a, (Str){b_path.p, cut}, ref);
    return str_cat(a, prefix, remove_dot_segments(a, merged));
}

// --- schema slots ------------------------------------------------------------
//
// Every keyword of an object whose value holds schemas. Both walks below -- one
// recording anchors, one resolving a JSON Pointer -- need the same list, and a
// pointer token after a map or array keyword is a key or an index rather than a
// keyword of its own, so what the slot holds travels with it. The vocabulary is
// fixed by the specification, and the five schema maps all decode to the same
// two arrays under five names, so one case serves them.

typedef enum : uint8_t { AT_NONE, AT_SCHEMA, AT_ARRAY, AT_MAP, AT_DEPS } At;

typedef struct {
    Str   key;
    At    at;  // AT_NONE when the keyword is absent
    void *v;
} Slot;

#define SLOT(key, member, at) {S(key), offsetof(struct JsObject, member), at}

static bool schema_slot(const struct JsObject *o, int i, Slot *s)
{
    static const struct { Str key; size_t off; At at; } table[] = {
        SLOT("$defs",                 _defs,                 AT_MAP),
        SLOT("prefixItems",           prefixItems,           AT_ARRAY),
        SLOT("items",                 items,                 AT_SCHEMA),
        SLOT("contains",              contains,              AT_SCHEMA),
        SLOT("additionalProperties",  additionalProperties,  AT_SCHEMA),
        SLOT("properties",            properties,            AT_MAP),
        SLOT("patternProperties",     patternProperties,     AT_MAP),
        SLOT("dependentSchemas",      dependentSchemas,      AT_MAP),
        SLOT("propertyNames",         propertyNames,         AT_SCHEMA),
        SLOT("if",                    if_,                   AT_SCHEMA),
        SLOT("then",                  then,                  AT_SCHEMA),
        SLOT("else",                  else_,                 AT_SCHEMA),
        SLOT("allOf",                 allOf,                 AT_ARRAY),
        SLOT("anyOf",                 anyOf,                 AT_ARRAY),
        SLOT("oneOf",                 oneOf,                 AT_ARRAY),
        SLOT("not",                   not_,                  AT_SCHEMA),
        SLOT("unevaluatedItems",      unevaluatedItems,      AT_SCHEMA),
        SLOT("unevaluatedProperties", unevaluatedProperties, AT_SCHEMA),
        SLOT("contentSchema",         contentSchema,         AT_SCHEMA),
        SLOT("definitions",           definitions,           AT_MAP),
        SLOT("dependencies",          dependencies,          AT_DEPS),
    };
    if (i >= (int)(sizeof table / sizeof *table)) return false;

    // Every one of them is a pointer, so absence is a null and one read serves.
    void *v = *(void *const *)((const char *)o + table[i].off);
    *s = (Slot){table[i].key, v ? table[i].at : AT_NONE, v};
    return true;
}

#undef SLOT

// --- indexing ----------------------------------------------------------------

static void record(Refs *r, Target **list, int32_t *n, int32_t cap, Str uri,
                   struct JsSchema *node)
{
    for (int32_t i = 0; i < *n; i++)
        if (str_eq((*list)[i].uri, uri)) return; // first wins
    if (*n == cap) die("more than %d anchors in one schema set", cap);
    (*list)[(*n)++] = (Target){uri, node};
    (void)r;
}

static void index_node(Refs *r, struct JsSchema *node, Str base)
{
    if (node->kind != JS_SCHEMA_OBJECT) return;
    const struct JsObject *o = node->object;

    Str id = str_of(o->_id);
    if (id.n) {
        // An $id with a fragment is not a base; only the part before it is.
        ptrdiff_t hash = find_char(id, '#');
        Str       bare = hash < 0 ? id : (Str){id.p, hash};
        base = uri_resolve(r->a, base, bare);
        record(r, &r->ids, &r->n_ids, r->cap_ids, base, node);
    }

    Str anchor = str_of(o->_anchor);
    if (anchor.n)
        record(r, &r->ids, &r->n_ids, r->cap_ids,
               str_cat(r->a, str_cat(r->a, base, S("#")), anchor), node);

    Str dyn = str_of(o->_dynamicAnchor);
    if (dyn.n) {
        record(r, &r->ids, &r->n_ids, r->cap_ids,
               str_cat(r->a, str_cat(r->a, base, S("#")), dyn), node);
        record(r, &r->dynamic, &r->n_dynamic, r->cap_dynamic, dyn, node);
    }

    Slot s;
    for (int i = 0; schema_slot(o, i, &s); i++) {
        switch (s.at) {
        case AT_NONE:
            break;
        case AT_SCHEMA:
            index_node(r, s.v, base);
            break;
        case AT_ARRAY: {
            const struct JsSchemaArray *arr = s.v;
            for (uint32_t k = 0; k < arr->n; k++) index_node(r, arr->v[k], base);
            break;
        }
        case AT_MAP: {
            const struct JsProperties *m = s.v;
            for (uint32_t k = 0; k < m->n; k++) index_node(r, m->v[k].v, base);
            break;
        }
        case AT_DEPS: {
            const struct JsObject_Dependencies_2 *m = s.v;
            for (uint32_t k = 0; k < m->n; k++)
                if (m->v[k].v->kind == JS_OBJECT_DEPENDENCIES_SCHEMA)
                    index_node(r, m->v[k].v->schema, base);
            break;
        }
        }
    }
}

void refs_index(Refs *r, struct JsSchema *root, Str base)
{
    // The document answers to its base whether or not it declares an $id, so
    // that a same-document reference resolves without one.
    record(r, &r->ids, &r->n_ids, r->cap_ids, base, root);
    index_node(r, root, base);
}

// --- lookup ------------------------------------------------------------------

// RFC 6901: "~1" is '/', "~0" is '~', in that order.
static Str unescape_token(Arena *a, Str tok)
{
    if (find_char(tok, '~') < 0) return tok;

    Sb b = sb_new(a);
    for (ptrdiff_t i = 0; i < tok.n; i++) {
        if (tok.p[i] == '~' && i + 1 < tok.n) {
            if (tok.p[i + 1] == '1') { sb_ch(&b, '/'); i++; continue; }
            if (tok.p[i + 1] == '0') { sb_ch(&b, '~'); i++; continue; }
        }
        sb_ch(&b, tok.p[i]);
    }
    return sb_done(&b, a);
}

// A $ref names a schema, so a pointer that stops anywhere else is an error.
static struct JsSchema *walk_pointer(Arena *a, struct JsSchema *root,
                                     Str pointer, Str whole)
{
    Slot cur = {.at = AT_SCHEMA, .v = root};

    ptrdiff_t start = 0;
    for (ptrdiff_t i = 0; i <= pointer.n; i++) {
        if (i != pointer.n && pointer.p[i] != '/') continue;
        Str tok = {pointer.p + start, i - start};
        start   = i + 1;
        if (tok.n == 0) continue;
        tok = unescape_token(a, tok);

        switch (cur.at) {
        case AT_NONE:
            break;
        case AT_SCHEMA: {
            const struct JsSchema *at   = cur.v;
            Slot                   slot = {0};
            cur = (Slot){0};
            if (at->kind == JS_SCHEMA_OBJECT)
                for (int k = 0; schema_slot(at->object, k, &slot); k++) {
                    if (slot.at == AT_NONE || !str_eq(slot.key, tok)) continue;
                    cur = slot;
                    break;
                }
            break;
        }
        case AT_ARRAY: {
            const struct JsSchemaArray *arr = cur.v;
            uint32_t                    idx = 0;
            for (ptrdiff_t k = 0; k < tok.n; k++) {
                if (tok.p[k] < '0' || tok.p[k] > '9')
                    die("$ref %.*s: bad array index", (int)whole.n, whole.p);
                idx = idx * 10 + (uint32_t)(tok.p[k] - '0');
            }
            if (idx >= arr->n)
                die("$ref %.*s: index past the end", (int)whole.n, whole.p);
            cur = (Slot){.at = AT_SCHEMA, .v = arr->v[idx]};
            break;
        }
        case AT_MAP: {
            const struct JsProperties *m = cur.v;
            cur = (Slot){0};
            for (uint32_t k = 0; k < m->n; k++) {
                if (!str_eq(str_of(m->v[k].k), tok)) continue;
                cur = (Slot){.at = AT_SCHEMA, .v = m->v[k].v};
                break;
            }
            break;
        }
        case AT_DEPS: {
            const struct JsObject_Dependencies_2 *m = cur.v;
            cur = (Slot){0};
            for (uint32_t k = 0; k < m->n; k++) {
                if (!str_eq(str_of(m->v[k].k), tok)) continue;
                if (m->v[k].v->kind == JS_OBJECT_DEPENDENCIES_SCHEMA)
                    cur = (Slot){.at = AT_SCHEMA, .v = m->v[k].v->schema};
                break;
            }
            break;
        }
        }
        if (cur.at == AT_NONE)
            die("$ref %.*s: no member %.*s", (int)whole.n, whole.p,
                (int)tok.n, tok.p);
    }

    if (cur.at != AT_SCHEMA)
        die("$ref %.*s: pointer stops short of a schema", (int)whole.n, whole.p);
    return cur.v;
}

static struct JsSchema *find_uri(Refs *r, Str uri)
{
    for (int32_t i = 0; i < r->n_ids; i++)
        if (str_eq(r->ids[i].uri, uri)) return r->ids[i].node;
    return nullptr;
}

struct JsSchema *refs_find(Refs *r, Str ref, Str base, Str *base_out)
{
    Str absolute = uri_resolve(r->a, base, ref);

    ptrdiff_t hash = find_char(absolute, '#');
    Str doc_uri = hash < 0 ? absolute : (Str){absolute.p, hash};
    Str frag    = hash < 0 ? (Str){0} : str_cut(absolute, hash + 1);

    // An exact hit covers a plain $id as well as a named $anchor.
    struct JsSchema *exact = find_uri(r, absolute);
    if (exact) {
        *base_out = doc_uri;
        return exact;
    }

    struct JsSchema *doc = find_uri(r, doc_uri);
    if (!doc)
        die("$ref %.*s: no document with id %.*s -- pass it with -r",
            (int)ref.n, ref.p, (int)doc_uri.n, doc_uri.p);

    *base_out = doc_uri;
    if (frag.n == 0) return doc;
    if (frag.p[0] != '/')
        die("$ref %.*s: no anchor %.*s", (int)ref.n, ref.p, (int)frag.n, frag.p);
    return walk_pointer(r->a, doc, frag, ref);
}

struct JsSchema *refs_find_dynamic(Refs *r, Str ref, Str *base_out)
{
    Str name = (ref.n && ref.p[0] == '#') ? str_cut(ref, 1) : ref;
    for (int32_t i = 0; i < r->n_dynamic; i++) {
        if (!str_eq(r->dynamic[i].uri, name)) continue;
        *base_out = (Str){0};
        return r->dynamic[i].node;
    }
    die("$dynamicRef %.*s: no $dynamicAnchor of that name", (int)ref.n, ref.p);
}
