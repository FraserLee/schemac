#include "refs.h"

#include "diag.h"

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

enum { N_SLOTS = 21 }; // sized for the table below, which asserts the count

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
    static_assert(sizeof table / sizeof *table == N_SLOTS);
    if (i >= N_SLOTS) return false;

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

// Every reference that cannot be resolved is reported against the keyword that
// holds it: the string the decoder handed back points into its own document, so
// `ref.p` places it without anything being threaded down to here.
[[noreturn]] static void ref_die(Str ref, Sb *msg, Str note)
{
    diag_die(diag_at(ref.p), msg, note);
}

// What the author probably meant, when one name they could have written is
// close enough to read as a slip.
static Str did_you_mean(Str want, const Str *names, int32_t n)
{
    Str near = diag_nearest(want, names, n);
    if (!near.n) return (Str){0};

    Sb b = diag_msg();
    sb_fmt(&b, "the document has %S", near);
    return diag_text(&b);
}

// A $ref names a schema, so a pointer that stops anywhere else is an error.
static struct JsSchema *walk_pointer(Arena *a, struct JsSchema *root,
                                     Str pointer, Str whole)
{
    Slot cur  = {.at = AT_SCHEMA, .v = root};
    Str  last = {0};

    // RFC 6901: a pointer is a run of segments, each opened by a slash, and an
    // empty one names the member whose key is the empty string. Dropping those
    // instead would blame whichever later segment happened to fail.
    for (ptrdiff_t i = 0; i < pointer.n;) {
        ptrdiff_t start = ++i;
        while (i < pointer.n && pointer.p[i] != '/') i++;
        Str tok = last = unescape_token(a, (Str){pointer.p + start, i - start});

        // What this step could have matched instead, for the suggestion.
        Str    *cand   = nullptr;
        int32_t n_cand = 0;

        switch (cur.at) {
        case AT_NONE:
            break;
        // Only some of the vocabulary holds schemas, so a segment here either
        // names one of those and finds it absent, or names something a $ref
        // was never going to reach through. The two read nothing alike.
        case AT_SCHEMA: {
            const struct JsSchema *at    = cur.v;
            Slot                   slot  = {0};
            bool                   known = false;
            cur = (Slot){0};
            if (at->kind == JS_SCHEMA_OBJECT)
                for (int k = 0; schema_slot(at->object, k, &slot); k++) {
                    if (!str_eq(slot.key, tok)) continue;
                    known = true;
                    if (slot.at != AT_NONE) cur = slot;
                    break;
                }
            if (cur.at != AT_NONE) break;

            // A keyword it knows but this schema does not carry is not a
            // misspelling, so only the other case is worth a suggestion.
            if (!known && at->kind == JS_SCHEMA_OBJECT) {
                cand = New(a, Str, N_SLOTS);
                for (int k = 0; schema_slot(at->object, k, &slot); k++)
                    if (slot.at != AT_NONE) cand[n_cand++] = slot.key;
            }
            Sb b = diag_msg();
            if (known) sb_fmt(&b, "$ref %S: this schema has no %S", whole, tok);
            else       sb_fmt(&b, "$ref %S: %S is not a keyword that holds "
                                  "subschemas", whole, tok);
            ref_die(whole, &b, did_you_mean(tok, cand, n_cand));
        }
        case AT_ARRAY: {
            const struct JsSchemaArray *arr = cur.v;
            uint32_t                    idx = 0;
            for (ptrdiff_t k = 0; k < tok.n; k++) {
                if (tok.p[k] >= '0' && tok.p[k] <= '9') {
                    idx = idx * 10 + (uint32_t)(tok.p[k] - '0');
                    continue;
                }
                Sb b = diag_msg();
                sb_fmt(&b, "$ref %S: %S is not an array index", whole, tok);
                ref_die(whole, &b, (Str){0});
            }
            if (tok.n == 0 || idx >= arr->n) {
                Sb b = diag_msg();
                sb_fmt(&b, "$ref %S: index %S, where the array holds %d",
                       whole, tok, (int)arr->n);
                ref_die(whole, &b, (Str){0});
            }
            cur = (Slot){.at = AT_SCHEMA, .v = arr->v[idx]};
            break;
        }
        // The two maps are one case apart from where a dependency keeps its
        // schema, so both gather their keys the same way -- and only once the
        // lookup has missed, since the hit is every other step of every $ref.
        case AT_MAP: {
            const struct JsProperties *m = cur.v;
            cur = (Slot){0};
            for (uint32_t k = 0; k < m->n; k++) {
                if (!str_eq(str_of(m->v[k].k), tok)) continue;
                cur = (Slot){.at = AT_SCHEMA, .v = m->v[k].v};
                break;
            }
            if (cur.at == AT_NONE) {
                cand = New(a, Str, m->n);
                for (uint32_t k = 0; k < m->n; k++)
                    cand[n_cand++] = str_of(m->v[k].k);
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
            if (cur.at == AT_NONE) {
                cand = New(a, Str, m->n);
                for (uint32_t k = 0; k < m->n; k++)
                    cand[n_cand++] = str_of(m->v[k].k);
            }
            break;
        }
        }
        if (cur.at == AT_NONE) {
            Sb b = diag_msg();
            if (tok.n) sb_fmt(&b, "$ref %S: no member %S", whole, tok);
            else       sb_fmt(&b, "$ref %S: no member named \"\"", whole);
            ref_die(whole, &b, did_you_mean(tok, cand, n_cand));
        }
    }

    if (cur.at != AT_SCHEMA) {
        Sb b = diag_msg();
        sb_fmt(&b, "$ref %S: %S holds schemas rather than being one",
               whole, last);
        ref_die(whole, &b, (Str){0});
    }
    return cur.v;
}

// The anchors of one document, and the documents loaded, as they were recorded:
// a reference that missed was aiming at one of these.
static int32_t anchors_in(Refs *r, Str doc_uri, Str *out)
{
    int32_t n = 0;
    for (int32_t i = 0; i < r->n_ids; i++) {
        ptrdiff_t hash = find_char(r->ids[i].uri, '#');
        if (hash < 0) continue;
        if (!str_eq((Str){r->ids[i].uri.p, hash}, doc_uri)) continue;
        out[n++] = str_cut(r->ids[i].uri, hash + 1);
    }
    return n;
}

static int32_t documents_in(Refs *r, Str *out)
{
    int32_t n = 0;
    for (int32_t i = 0; i < r->n_ids; i++)
        if (find_char(r->ids[i].uri, '#') < 0) out[n++] = r->ids[i].uri;
    return n;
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
    if (!doc) {
        Str    *cand = New(r->a, Str, r->n_ids);
        int32_t n    = documents_in(r, cand);
        Sb      b    = diag_msg();
        sb_fmt(&b, "$ref %S: no document with id %S -- pass it with -r",
               ref, doc_uri);
        ref_die(ref, &b, did_you_mean(doc_uri, cand, n));
    }

    *base_out = doc_uri;
    if (frag.n == 0) return doc;
    if (frag.p[0] != '/') {
        Str    *cand = New(r->a, Str, r->n_ids);
        int32_t n    = anchors_in(r, doc_uri, cand);
        Sb      b    = diag_msg();
        sb_fmt(&b, "$ref %S: no anchor %S", ref, frag);
        ref_die(ref, &b, did_you_mean(frag, cand, n));
    }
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

    Str *cand = New(r->a, Str, r->n_dynamic);
    for (int32_t i = 0; i < r->n_dynamic; i++) cand[i] = r->dynamic[i].uri;

    Sb b = diag_msg();
    sb_fmt(&b, "$dynamicRef %S: no $dynamicAnchor of that name", ref);
    ref_die(ref, &b, did_you_mean(name, cand, r->n_dynamic));
}
