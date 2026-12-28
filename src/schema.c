// Implement the generated js.h schema decoder with validation enabled.
#define JS_IMPLEMENTATION
#define SCHEMAC_VALIDATE 1
#include "meta/js.h"
#include "schemac.h"

#include <assert.h>
#include <errno.h>
#include <float.h>
#include <stdlib.h>
#include <string.h>

// --- references --------------------------------------------------------------

static const char dialect[] = {
#embed "meta/schemac.json"
    , 0
};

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
        if (c == ':') return true;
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

    ptrdiff_t hash = find_char(base, '#');
    Str       b    = hash < 0 ? base : (Str){base.p, hash};

    ptrdiff_t authority_end = 0; // a relative base is all path
    ptrdiff_t scheme_end    = find_char(b, ':');
    if (scheme_end >= 0 && b.n > scheme_end + 2 &&
        b.p[scheme_end + 1] == '/' && b.p[scheme_end + 2] == '/') {
        authority_end = scheme_end + 3;
        while (authority_end < b.n && b.p[authority_end] != '/')
            authority_end++;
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

    // RFC 3986 section 5.2.3: merge drops the base path's last segment.
    ptrdiff_t cut = b_path.n;
    while (cut > 0 && b_path.p[cut - 1] != '/') cut--;
    Str merged = str_cat(a, (Str){b_path.p, cut}, ref);
    return str_cat(a, prefix, remove_dot_segments(a, merged));
}

// Schema-valued keyword slots; map and array slots consume the next pointer token as a
// key or index.

typedef enum : uint8_t { AT_NONE, AT_SCHEMA, AT_ARRAY, AT_MAP, AT_DEPS } At;

typedef struct {
    Str      key;
    At       at; // AT_NONE when the keyword is absent
    void    *v;  // first of n
    uint32_t n;
} Slot;

#define SLOT(key, member, at) {S_INIT(key), offsetof(struct JsObject, member), at}

enum { N_SLOTS = 21 };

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

    // A pointer, or a slice starting with one.
    struct { void *v; uint32_t n; } slice = {.n = 1};
    memcpy(&slice, (const char *)o + table[i].off,
           table[i].at == AT_SCHEMA ? sizeof slice.v : sizeof slice);
    *s = (Slot){table[i].key, slice.v ? table[i].at : AT_NONE, slice.v, slice.n};
    return true;
}

#undef SLOT

// The k-th entry of a slot, false past the last. Null for one that is no schema.
static bool slot_entry(const Slot *s, uint32_t k, struct JsSchema **out)
{
    if (s->at == AT_NONE || k >= s->n) return false;
    switch (s->at) {
    default:     *out = &((struct JsSchema *)s->v)[k];              break;
    case AT_MAP: *out = &((struct JsPropertiesEntry *)s->v)[k].v; break;
    case AT_DEPS: {
        struct JsObject_Dependencies *d = &((struct JsDependenciesEntry *)s->v)[k].v;
        *out = d->kind == JS_OBJECT_DEPENDENCIES_SCHEMA ? &d->schema : nullptr;
        break;
    }
    }
    return true;
}

// --- indexing ----------------------------------------------------------------

static void record(Target *list, int32_t *n, int32_t cap, Str uri,
                   struct JsSchema *node, Str base)
{
    for (int32_t i = 0; i < *n; i++)
        if (str_eq(list[i].uri, uri)) return; // first wins
    if (*n == cap) die("more than %d anchors in one schema set", cap);
    list[(*n)++] = (Target){uri, node, base};
}

struct Rebase {
    struct Rebase *prev;
    const char    *id; // shared by copies of the schema
    Str            uri;
};

static Str rebase(Refs *r, const char *id, Str uri)
{
    struct Rebase *b = New(r->a, struct Rebase, 1);
    *b       = (struct Rebase){r->bases, id, uri};
    r->bases = b;
    return uri;
}

// An $id that refs_base takes to mean uri.
static const char *refs_id(Refs *r, Str uri)
{
    char *id = str_cat(r->a, uri, S("")).p;
    rebase(r, id, uri);
    return id;
}

// The base URI inside o. Each $id resolves once, against the first base given.
static Str refs_base(Refs *r, const struct JsObject *o, Str base)
{
    Str id = str_of(o->_id);
    if (!id.n) return base;
    for (const struct Rebase *b = r->bases; b; b = b->prev)
        if (b->id == o->_id) return b->uri;

    // Strip the fragment from the base URI.
    ptrdiff_t hash = find_char(id, '#');
    return rebase(r, o->_id, uri_resolve(r->a, base, hash < 0 ? id : (Str){id.p, hash}));
}

static int32_t own_keywords(Str *names, int32_t cap)
{
    int32_t n = 0;
    for (const char *p = dialect; (p = strstr(p, "\"schemac-")); p++) {
        assert(n < cap);
        names[n++] = (Str){(char *)p + 1, strchr(p + 1, '"') - p - 1};
    }
    return n;
}

[[noreturn]] static void unknown_keyword(const char *key, struct Raw value)
{
    Str     names[32];
    int32_t n    = own_keywords(names, 32);
    Str     near = diag_nearest(str_from(key), names, n);

    Sb note = diag_msg();
    if (near.n) sb_fmt(&note, "did you mean %S?", near);
    Sb m = diag_msg();
    sb_fmt(&m, "schemac has no keyword %s", key);
    diag_die(diag_at(value.p), &m, diag_text(&note));
}

static inline bool is_marked(const struct JsObject *o)
{
    return o->schemac_identifier || o->has.schemac_indirect ||
           o->has.schemac_apply_default || o->has.schemac_discard;
}

[[noreturn]] static void keyword_die(const struct JsSchema *node, Str key, Sb *msg,
                                     Str note);

static void index_node(Refs *r, struct JsSchema *node, Str base, Str in)
{
    if (node->kind != JS_SCHEMA_OBJECT) return;
    struct JsObject *o = node->object;

    for (uint32_t i = 0; i < o->dependencies.n; i++) {
        const struct JsObject_Dependencies *d = &o->dependencies.v[i].v;
        if (d->kind != JS_OBJECT_DEPENDENCIES_SCHEMA || d->schema.kind != JS_SCHEMA_OBJECT)
            continue;
        Sb m = diag_msg();
        sb_cstr(&m, "this dialect does not take a schema here");
        keyword_die(node, S("dependencies"), &m,
                    S("dependencies lists property names; dependentSchemas is the one "
                      "that takes a schema"));
    }

    // Drop unknown keywords, which would affect deduplication, but not refs_bounds'.
    typeof(o->extra) kept = {0};
    for (uint32_t i = 0; i < o->extra.n; i++) {
        if (strncmp(o->extra.v[i].k, "schemac-", 8) == 0)
            unknown_keyword(o->extra.v[i].k, o->extra.v[i].v);
        if (o->extra.v[i].k[0] != '=') continue;
        kept.v           = o->extra.v;
        kept.v[kept.n++] = o->extra.v[i];
    }
    o->extra = kept;

    if (is_marked(o)) {
        Marked *m = New(r->a, Marked, 1);
        *m        = (Marked){r->marked, node, in};
        r->marked = m;
    }

    if (o->_id) {
        base = refs_base(r, o, base);
        record(r->ids, &r->n_ids, r->cap_ids, base, node, base);
    }

    Str anchor = str_of(o->_anchor);
    if (anchor.n)
        record(r->ids, &r->n_ids, r->cap_ids,
               str_cat(r->a, str_cat(r->a, base, S("#")), anchor), node, base);

    Str dyn = str_of(o->_dynamicAnchor);
    if (dyn.n) {
        record(r->ids, &r->n_ids, r->cap_ids,
               str_cat(r->a, str_cat(r->a, base, S("#")), dyn), node, base);
        record(r->dynamic, &r->n_dynamic, r->cap_dynamic, dyn, node, base);
    }

    Slot             s;
    struct JsSchema *entry;
    for (int i = 0; schema_slot(o, i, &s); i++)
        for (uint32_t k = 0; slot_entry(&s, k, &entry); k++)
            if (entry) index_node(r, entry, base, s.key);
}

void refs_index(Refs *r, struct JsSchema *root, Str base)
{
    // Register the base URI even without an explicit $id.
    record(r->ids, &r->n_ids, r->cap_ids, base, root, base);
    if (root->kind == JS_SCHEMA_OBJECT) rebase(r, root->object->_id, base);
    index_node(r, root, base, (Str){0});
}

// --- lookup ------------------------------------------------------------------

static int hex(char c)
{
    return c >= '0' && c <= '9' ? c - '0'
         : c >= 'a' && c <= 'f' ? c - 'a' + 10
         : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static Str percent_decode(Arena *a, Str s)
{
    if (find_char(s, '%') < 0) return s;

    Sb b = sb_new(a);
    for (ptrdiff_t i = 0; i < s.n; i++) {
        bool esc = s.p[i] == '%' && i + 2 < s.n && hex(s.p[i + 1]) >= 0 &&
                   hex(s.p[i + 2]) >= 0;
        sb_ch(&b, esc ? (char)(hex(s.p[i + 1]) << 4 | hex(s.p[i + 2])) : s.p[i]);
        if (esc) i += 2;
    }
    return sb_done(&b, a);
}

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

// ref.p points into its source document and supplies the diagnostic location.
[[noreturn]] static void ref_die(Str ref, Sb *msg, Str note)
{
    diag_die(diag_at(ref.p), msg, note);
}

static Str did_you_mean(Str want, const Str *names, int32_t n)
{
    Str near = diag_nearest(want, names, n);
    if (!near.n) return (Str){0};

    Sb b = diag_msg();
    sb_fmt(&b, "the document has %S", near);
    return diag_text(&b);
}

// A $ref names a schema, so a pointer that stops anywhere else is an error.
static struct JsSchema *walk_pointer(Refs *r, struct JsSchema *root,
                                     Str pointer, Str whole, Str *base)
{
    Arena *a = r->a;
    Slot cur  = {.at = AT_SCHEMA, .v = root};
    Str  last = {0};

    // Preserve empty RFC 6901 segments: they address empty member names.
    for (ptrdiff_t i = 0; i < pointer.n;) {
        ptrdiff_t start = ++i;
        while (i < pointer.n && pointer.p[i] != '/') i++;
        Str tok = unescape_token(a, (Str){pointer.p + start, i - start});
        last = tok;

        Str    *cand   = nullptr;
        int32_t n_cand = 0;

        switch (cur.at) {
        case AT_NONE: break;
        // Distinguish absent schema keywords from keywords that cannot contain schemas.
        case AT_SCHEMA: {
            const struct JsSchema *at    = cur.v;
            Slot                   slot  = {0};
            bool                   known = false;
            cur = (Slot){0};
            if (at->kind == JS_SCHEMA_OBJECT) {
                *base = refs_base(r, at->object, *base);
                for (int k = 0; schema_slot(at->object, k, &slot); k++) {
                    if (!str_eq(slot.key, tok)) continue;
                    known = true;
                    if (slot.at != AT_NONE) cur = slot;
                    break;
                }
            }
            if (cur.at != AT_NONE) break;

            // Suggest corrections only for unknown keywords, not absent ones.
            if (!known && at->kind == JS_SCHEMA_OBJECT) {
                cand = New(a, Str, N_SLOTS);
                for (int k = 0; schema_slot(at->object, k, &slot); k++)
                    if (slot.at != AT_NONE) cand[n_cand++] = slot.key;
            }
            Sb b = diag_msg();
            if (known)
                sb_fmt(&b, "$ref %S: this schema has no %S", whole, tok);
            else
                sb_fmt(&b, "$ref %S: %S is not a keyword that holds "
                           "subschemas", whole, tok);
            ref_die(whole, &b, did_you_mean(tok, cand, n_cand));
        }
        case AT_ARRAY: {
            struct JsSchema *v   = cur.v;
            uint64_t         idx = 0;
            for (ptrdiff_t k = 0; k < tok.n; k++) {
                if (tok.p[k] >= '0' && tok.p[k] <= '9') {
                    if (idx < cur.n) idx = idx * 10 + (uint64_t)(tok.p[k] - '0');
                    continue;
                }
                Sb b = diag_msg();
                sb_fmt(&b, "$ref %S: %S is not an array index", whole, tok);
                ref_die(whole, &b, (Str){0});
            }
            if (tok.n == 0 || idx >= cur.n) {
                Sb b = diag_msg();
                sb_fmt(&b, "$ref %S: index %S, where the array holds %d",
                       whole, tok, (int)cur.n);
                ref_die(whole, &b, (Str){0});
            }
            cur = (Slot){.at = AT_SCHEMA, .v = &v[idx]};
            break;
        }
        // Collect suggestion candidates only after lookup failure.
        case AT_MAP: {
            struct JsPropertiesEntry *v = cur.v;
            uint32_t                  n = cur.n;
            cur = (Slot){0};
            for (uint32_t k = 0; k < n; k++) {
                if (!str_eq(str_of(v[k].k), tok)) continue;
                cur = (Slot){.at = AT_SCHEMA, .v = &v[k].v};
                break;
            }
            if (cur.at == AT_NONE) {
                cand = New(a, Str, n);
                for (uint32_t k = 0; k < n; k++)
                    cand[n_cand++] = str_of(v[k].k);
            }
            break;
        }
        case AT_DEPS: {
            struct JsDependenciesEntry *v = cur.v;
            uint32_t                    n = cur.n;
            cur = (Slot){0};
            for (uint32_t k = 0; k < n; k++) {
                if (!str_eq(str_of(v[k].k), tok)) continue;
                if (v[k].v.kind == JS_OBJECT_DEPENDENCIES_SCHEMA)
                    cur = (Slot){.at = AT_SCHEMA, .v = &v[k].v.schema};
                break;
            }
            if (cur.at == AT_NONE) {
                cand = New(a, Str, n);
                for (uint32_t k = 0; k < n; k++)
                    cand[n_cand++] = str_of(v[k].k);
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

// Suggestions for unresolved references.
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

// Resolve a reference to its node and base URI; fail with the reference text on error.
static struct JsSchema *refs_find(Refs *r, Str ref, Str base, Str *base_out)
{
    Str absolute = uri_resolve(r->a, base, ref);

    ptrdiff_t hash = find_char(absolute, '#');
    Str doc_uri = hash < 0 ? absolute : (Str){absolute.p, hash};
    Str frag    = hash < 0 ? (Str){0}
                           : percent_decode(r->a, str_cut(absolute, hash + 1));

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
    return walk_pointer(r, doc, frag, ref, base_out);
}

// $dynamicRef must be a bare "#name".
static struct JsSchema *refs_find_dynamic(Refs *r, Str ref, Str *base_out)
{
    Str name = (ref.n && ref.p[0] == '#') ? str_cut(ref, 1) : ref;
    for (int32_t i = 0; i < r->n_dynamic; i++) {
        if (!str_eq(r->dynamic[i].uri, name)) continue;
        *base_out = r->dynamic[i].base;
        return r->dynamic[i].node;
    }

    Str *cand = New(r->a, Str, r->n_dynamic);
    for (int32_t i = 0; i < r->n_dynamic; i++) cand[i] = r->dynamic[i].uri;

    Sb b = diag_msg();
    sb_fmt(&b, "$dynamicRef %S: no $dynamicAnchor of that name", ref);
    ref_die(ref, &b, did_you_mean(name, cand, r->n_dynamic));
}

// --- source positions --------------------------------------------------------
//
// Walk the text beside the schemas decoded from it. Decoding has checked it, so
// brackets balance and every value is whole.

static const char *next_token(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == ',' ||
           *p == ':') p++;
    return p;
}

static const char *past_value(const char *p)
{
    int32_t depth = 0;
    do {
        p = next_token(p);
        if (*p == '"') {
            for (p++; *p != '"'; p++) p += *p == '\\';
            p++;
        } else if (*p == '{' || *p == '[') {
            depth++, p++;
        } else if (*p == '}' || *p == ']') {
            depth--, p++;
        } else {
            while (!strchr(" \t\n\r,:]}", *p)) p++;
        }
    } while (depth);
    return p;
}

// The quote that opens key in the object at p, or null.
static const char *find_key(const char *p, Str key)
{
    for (p = next_token(p + 1); *p == '"'; p = next_token(past_value(past_value(p))))
        if (strncmp(p + 1, key.p, (size_t)key.n) == 0 && p[key.n + 1] == '"')
            return p;
    return nullptr;
}

typedef const char *See(void *ctx, const char *text, struct JsSchema *node);

// Show see each schema below root with its text, until it returns nonnull.
static const char *walk_text(const char *text, struct JsSchema *root, See *see, void *ctx)
{
    text = next_token(text);
    if (root->kind != JS_SCHEMA_OBJECT) return nullptr;
    const char *found = see(ctx, text, root);
    if (found) return found;

    Slot s;
    for (int i = 0; schema_slot(root->object, i, &s); i++) {
        const char *p = s.at == AT_NONE ? nullptr : find_key(text, s.key);
        if (!p) continue;
        p = next_token(past_value(p));
        if (s.at != AT_SCHEMA) p = next_token(p + 1);

        struct JsSchema *entry;
        for (uint32_t k = 0; slot_entry(&s, k, &entry); k++) {
            if (s.at == AT_MAP || s.at == AT_DEPS) p = next_token(past_value(p));
            found = entry ? walk_text(p, entry, see, ctx) : nullptr;
            if (found) return found;
            p = next_token(past_value(p));
        }
    }
    return nullptr;
}

typedef struct { const struct JsSchema *node; Str key; } Keyword;

static const char *see_keyword(void *ctx, const char *text, struct JsSchema *node)
{
    const Keyword *k = ctx;
    return node == k->node ? find_key(text, k->key) : nullptr;
}

// Where text, the source root was decoded from, spells keyword key of a schema below
// root: for keywords whose decoded values point at no text. Null if it does not.
static const char *refs_keyword(const char *text, struct JsSchema *root,
                                const struct JsSchema *node, Str key)
{
    return walk_text(text, root, see_keyword, &(Keyword){node, key});
}

static const char *see_bounds(void *ctx, const char *text, struct JsSchema *node)
{
    static const char *const names[] = {"=minimum", "=maximum", "=exclusiveMinimum",
                                        "=exclusiveMaximum", "=multipleOf"};
    struct JsObject        *o        = node->object;
    enum { N = sizeof names / sizeof *names };
    uint32_t                n = o->extra.n;
    typeof(o->extra.v)      v = New((Arena *)ctx, typeof(*v), n + N);
    for (uint32_t i = 0; i < n; i++) v[i] = o->extra.v[i];
    for (int i = 0; i < N; i++) {
        const char *p = find_key(text, str_from(names[i] + 1));
        if (!p) continue;
        p = next_token(past_value(p));
        v[n].k   = names[i];
        v[n++].v = (struct Raw){p, (uint32_t)(past_value(p) - p)};
    }
    if (n > o->extra.n) o->extra.v = v, o->extra.n = n;
    return nullptr;
}

// Keep the text of each numeric bound below root, which a double can round, among the
// unknown keywords: maximum's as "=maximum".
static void refs_bounds(Arena *a, const char *text, struct JsSchema *root)
{
    walk_text(text, root, see_bounds, a);
}

// --- lowering state ----------------------------------------------------------

enum { CACHE_SLOTS = 1 << 16 }; // power of two, keyed by struct JsSchema address

// A type whose schema has storage keywords.
typedef struct Stored Stored;
struct Stored {
    Stored                *prev;
    TypeId                 id;
    const struct JsObject *o;    // the keywords, and the shape they store
    const struct JsSchema *node; // where they are written
};

// A use of schemac-indirect, checked once types have names.
typedef struct Pointed Pointed;
struct Pointed {
    Pointed               *prev;
    TypeId                 id;
    const struct JsSchema *node;
};

// One schema a property is declared with, and the base URI its references
// resolve against: two declarations may come from different documents.
typedef struct {
    struct JsSchema *schema;
    Str              base;
    bool             conditional; // from then, else or dependentSchemas
} Decl;

// A use of schemac-apply-default, checked once types are laid out.
typedef struct Defaulted Defaulted;
struct Defaulted {
    Defaulted       *prev;
    Field           *f;
    struct JsSchema *node;
    Decl            *decl;
    int32_t          n_decl;
};

typedef struct Cached Cached;
struct Cached {
    Cached                *next;
    const struct JsSchema *node;
    TypeId                 id;
};

typedef struct {
    Ir       *ir;
    Arena    *a; // persists for the run
    Refs     *refs;

    // Cache placeholder TypeIds before lowering to break reference cycles.
    Cached  **cache;
    int32_t   depth; // schemas being lowered

    // Nonzero while lowering a subschema only to check values against it.
    int32_t   checking;

    // Track the current node and which constraints its layout enforces.
    const struct JsObject *node;
    bool                   took_props, took_items, took_names, took_own;
    Stored   *stored; // newest first
    Pointed  *pointed;
    Defaulted *defaulted;
} L;

static TypeId lower(L *l, struct JsSchema *node, Str path, Str base);
static bool   lower_shape(L *l, TypeId id, struct JsSchema *node, Str path, Str base);
static void   lower_array(L *l, TypeId id, const struct JsObject *o, Str path, Str base);
static void   lower_object(L *l, TypeId id, struct JsSchema *schema, Str path, Str base);

// --- the schema reader -------------------------------------------------------

// Identify the JSON type at the error offset.
static Str found_kind(char c)
{
    switch (c) {
    case '{': return S("an object");
    case '[': return S("an array");
    case '"': return S("a string");
    case 't': return S("true");
    case 'f': return S("false");
    case 'n': return S("null");
    default:
        return c == '-' || (c >= '0' && c <= '9') ? S("a number") : S("this");
    }
}

// Identify schemaArray and type arrays, which must be nonempty.
static Str empty_array(Str key)
{
    return str_eq(key, S("type")) ? S("needs at least one type name")
                                  : S("needs at least one subschema");
}

// Diagnose obsolete keyword types with their source draft and migration.
static Str older_draft(Where w)
{
    bool flag = w.found == 't' || w.found == 'f';
    if (str_eq(w.key, S("items")) && w.found == '[')
        return S("2020-12 spells a tuple prefixItems, and items is what "
                 "follows one");
    if (str_eq(w.key, S("required")) && flag)
        return S("draft-03 marked each property; 2020-12 lists the names on "
                 "the object that holds them");
    if (flag && (str_eq(w.key, S("exclusiveMaximum")) ||
                 str_eq(w.key, S("exclusiveMinimum"))))
        return S("draft-04 made it a flag beside maximum; 2020-12 makes it the "
                 "bound itself");
    return (Str){0};
}

static void named(Sb *b, Str key)
{
    if (key.n) sb_fmt(b, "%S: ", key);
}

// Translate decoder errors into keyword-specific schema constraints.
static void explain(Sb *b, Where w, enum JsErr err)
{
    if (err == JS_ERR_SYNTAX && w.value_slot && w.is_value) err = JS_ERR_TYPE;
    else if (err == JS_ERR_TYPE && !w.is_value)             err = JS_ERR_SYNTAX;

    switch (err) {
    case JS_ERR_SYNTAX:
        if ((w.found == '}' || w.found == ']') && w.before == ',')
            sb_cstr(b, "a trailing comma");
        else
            sb_cstr(b, "malformed JSON");
        return;

    case JS_ERR_TYPE:
        // Report invalid root values without a keyword name.
        if (!w.key.n && w.pointer.n <= 1) {
            sb_fmt(b, "a schema is an object or a boolean, and this document "
                      "is %S", found_kind(w.found));
            return;
        }
        named(b, w.key);
        sb_fmt(b, "this dialect does not take %S here",
               w.found == '-' || (w.found >= '0' && w.found <= '9')
                   ? w.token : found_kind(w.found));
        return;

    case JS_ERR_RANGE:
        named(b, w.key);
        if (str_eq(w.key, S("multipleOf")) && strtod(w.token.p, nullptr) <= 0) {
            sb_cstr(b, "must be above 0");
            return;
        }
        if (str_eq(w.key, S("multipleOf")) || str_eq(w.key, S("minimum")) ||
            str_eq(w.key, S("maximum")) || str_eq(w.key, S("exclusiveMinimum")) ||
            str_eq(w.key, S("exclusiveMaximum"))) {
            sb_cstr(b, "outside what a double can hold");
            return;
        }
        if (w.found == '[')      sb_str(b, empty_array(w.key));
        else if (w.found == '-') sb_cstr(b, "must not be negative");
        else if (str_eq(w.token, S("0"))) sb_cstr(b, "must be at least 1");
        else                     sb_cstr(b, "does not fit in a 64-bit integer");
        return;

    case JS_ERR_ENUM:
        named(b, w.key);
        if (str_eq(w.key, S("type")))
            sb_cstr(b, "not one of the seven JSON type names");
        else
            sb_cstr(b, "not a value this keyword allows");
        return;

    case JS_ERR_UTF8:
        sb_cstr(b, "invalid UTF-8");
        return;
    case JS_ERR_DEPTH:
        sb_cstr(b, "nested too deep");
        return;
    case JS_ERR_SPACE:
        sb_cstr(b, "the schema does not fit in memory");
        return;
    case JS_ERR_MISSING:
        named(b, w.key);
        sb_cstr(b, "missing a keyword it requires");
        return;
    case JS_ERR_DUPLICATE:
        named(b, w.key);
        sb_cstr(b, "written twice in one object");
        return;

    case JS_ERR_PATTERN:
        named(b, w.key);
        if (str_eq(w.key, S("$anchor")) || str_eq(w.key, S("$dynamicAnchor")))
            sb_cstr(b, "an anchor is a letter or underscore, then letters, "
                       "digits, hyphen, period or underscore");
        else if (str_eq(w.key, S("$id")))
            sb_cstr(b, "an $id carries at most one fragment, at its end");
        else
            sb_cstr(b, "not spelled the way this keyword requires");
        return;
    }
}

// Report malformed schemas with a source location and stop.
void schemac_js_fail_hook(const char *at, enum JsErr err)
{
    Where w = diag_at(at);
    Sb    b = diag_msg();
    explain(&b, w, err);
    diag_die(w, &b, older_draft(w));
}

void schemac_js_enc_fail_hook(const char *what, enum JsErr err)
{
    if (err == JS_ERR_RANGE)
        die("a number in the schema is outside what a double can hold");
    die("encoding %s: error %d", what, (int)err);
}

static int arena_grow(struct Arena *ja, size_t need)
{
    size_t n = need < (1 << 20) ? (1 << 20) : need;
    ja->beg  = New((Arena *)ja->grow_ctx, char, (ptrdiff_t)n);
    ja->end  = ja->beg + n;
    return 1;
}

// The documents read, for finding keywords in their text.
typedef struct Source Source;
struct Source {
    Source          *prev;
    struct JsSchema *root;
    Str              live, pristine;
};

static Source *last_source;

// Whether any number is too long for a double to be sure to hold.
static bool has_long_number(Str text)
{
    for (ptrdiff_t i = 0, run = 0; i < text.n; i++) {
        char c = text.p[i];
        run    = c == '.' || (c >= '0' && c <= '9') ? run + 1 : 0;
        if (run > DBL_DIG) return true;
    }
    return false;
}

struct JsSchema *schema_read(Arena *a, Str text, const char *path)
{
    struct Arena     data    = {.grow = arena_grow, .grow_ctx = a};
    struct Arena     scratch = {.grow = arena_grow, .grow_ctx = a};
    struct JsSchema *doc     = New(a, struct JsSchema, 1);

    // Preserve original bytes for diagnostics. In-place unescaping keeps
    // offsets stable.
    Str pristine = {New(a, char, text.n), text.n};
    memcpy(pristine.p, text.p, (size_t)text.n);
    diag_document(a, path, text, pristine);

    size_t used = js_decode_schema(text.p, &data, &scratch, doc);
    if (used != (size_t)text.n) schemac_js_fail_hook(text.p + used, JS_ERR_SYNTAX);

    if (has_long_number(pristine)) refs_bounds(a, pristine.p, doc);

    Source *src = New(a, Source, 1);
    *src        = (Source){last_source, doc, text, pristine};
    last_source = src;
    return doc;
}

// Report msg at a keyword of node, which msg need not name.
[[noreturn]] static void keyword_die(const struct JsSchema *node, Str key, Sb *msg,
                                     Str note)
{
    Where w = {0};
    for (const Source *s = last_source; s; s = s->prev) {
        const char *at = refs_keyword(s->pristine.p, s->root, node, key);
        if (at) w = diag_at(s->live.p + (at - s->pristine.p));
    }
    Sb m = diag_msg();
    sb_fmt(&m, "%S: %S", key, diag_text(msg));
    diag_die(w, &m, note);
}

// Treat boolean schemas as empty keyword objects here.
static const struct JsObject empty;

static const struct JsObject *keywords(const struct JsSchema *s)
{
    return s->kind == JS_SCHEMA_OBJECT ? s->object : &empty;
}

// An unconstrained object has no keywords and compares equal to a zeroed schema struct.
static bool no_keywords(const struct JsObject *o)
{
    return memcmp(o, &empty, sizeof *o) == 0;
}

// Measure then encode minified schema text.
static Str encode(Arena *a, const struct JsSchema *node)
{
    ptrdiff_t n   = (ptrdiff_t)js_encode_schema(nullptr, 0, node);
    char     *out = New(a, char, n + 1);
    js_encode_schema(out, (size_t)n + 1, node);
    return (Str){out, n};
}

// Append resolved references: equal text can mean different things in two documents.
static Str canonical_text(Arena *a, const struct JsSchema *node, Str base)
{
    static const Str key = S_INIT("\"$ref\":\"");
    Str text = encode(a, node);
    Sb  b    = sb_new(a);
    sb_str(&b, text);
    for (ptrdiff_t i = 0; i + key.n < text.n; i++) {
        if (memcmp(text.p + i, key.p, (size_t)key.n) != 0) continue;
        ptrdiff_t end = i += key.n;
        while (text.p[end] != '"') end += text.p[end] == '\\' ? 2 : 1;
        sb_ch(&b, '\n');
        sb_str(&b, uri_resolve(a, base, (Str){text.p + i, end - i}));
    }
    return sb_done(&b, a);
}

// --- identifiers -------------------------------------------------------------

// Sanitize arbitrary property names, including C keywords.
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
    // Prefix reserved __x, _X and digit-leading names; retain member-scope _lowercase
    // names.
    bool reserved = out.p[0] == '_' && out.n > 1 &&
                    (out.p[1] == '_' || (out.p[1] >= 'A' && out.p[1] <= 'Z'));
    if (reserved) out = str_cat(a, S("m"), out);
    else if (out.p[0] >= '0' && out.p[0] <= '9') out = str_cat(a, S("_"), out);
    if (is_c_keyword(out)) out = str_cat(a, out, S("_"));

    // Members a struct may already have.
    static const char *taken[] = {"has", "is_null", "extra", "raw", "rest"};
    for (size_t i = 0; i < sizeof taken / sizeof *taken; i++)
        if (str_eq(out, str_from(taken[i]))) return str_cat(a, out, S("_"));
    return is_c_macro(out) ? str_cat(a, out, S("_")) : out;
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

// --- cache -------------------------------------------------------------------

static TypeId *cache_slot(L *l, const struct JsSchema *node)
{
    uint64_t h = (uint64_t)(uintptr_t)node * 0x9E3779B97F4A7C15u;
    Cached **at = &l->cache[(h >> 32) & (CACHE_SLOTS - 1)];
    while (*at && (*at)->node != node) at = &(*at)->next;
    if (!*at) {
        *at         = New(l->a, Cached, 1);
        (*at)->node = node;
    }
    return &(*at)->id;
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

static bool type_is(const struct JsObject *o, enum JsSimpleTypes want)
{
    if (o->type.kind == JS_OBJECT_TYPE_SIMPLE_TYPES)
        return o->type.simple_types == want;
    if (o->type.kind != JS_OBJECT_TYPE_ARRAY) return false;
    for (uint32_t i = 0; i < o->type.array.n; i++)
        if (o->type.array.v[i] == want) return true;
    return false;
}

// Map type tags to spellings used in paths and branch names.
static Str type_name(enum JsSimpleTypes t)
{
    static const Str names[] = {
        [JS_SIMPLE_TYPES_ARRAY]   = S_INIT("array"),
        [JS_SIMPLE_TYPES_BOOLEAN] = S_INIT("boolean"),
        [JS_SIMPLE_TYPES_INTEGER] = S_INIT("integer"),
        [JS_SIMPLE_TYPES_NULL]    = S_INIT("null"),
        [JS_SIMPLE_TYPES_NUMBER]  = S_INIT("number"),
        [JS_SIMPLE_TYPES_OBJECT]  = S_INIT("object"),
        [JS_SIMPLE_TYPES_STRING]  = S_INIT("string"),
    };
    return names[t];
}

static uint32_t hex4(const char *p)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i];
        v = v * 16 + (uint32_t)(c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10);
    }
    return v;
}

// UTF-8 for one code point, returning how many bytes it took.
static ptrdiff_t utf8_put(char *w, uint32_t cp)
{
    if (cp < 0x80) {
        w[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        w[0] = (char)(0xC0 | cp >> 6);
        w[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        w[0] = (char)(0xE0 | cp >> 12);
        w[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        w[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    w[0] = (char)(0xF0 | cp >> 18);
    w[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    w[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    w[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

static Str unquote(Arena *a, struct Raw raw)
{
    Str in = {(char *)raw.p + 1, (ptrdiff_t)raw.n - 2};
    if (!memchr(in.p, '\\', (size_t)in.n)) return in;

    char     *out = New(a, char, in.n);
    ptrdiff_t w   = 0;
    for (ptrdiff_t i = 0; i < in.n; i++) {
        if (in.p[i] != '\\') { out[w++] = in.p[i]; continue; }
        switch (in.p[++i]) {
        case 'b': out[w++] = '\b'; break;
        case 'f': out[w++] = '\f'; break;
        case 'n': out[w++] = '\n'; break;
        case 'r': out[w++] = '\r'; break;
        case 't': out[w++] = '\t'; break;
        case 'u': {
            uint32_t cp = hex4(in.p + i + 1);
            i += 4;
            // Preserve escaped NUL to match the runtime representation used by enum
            // comparisons.
            if (cp == 0) {
                memcpy(out + w, in.p + i - 5, 6); // w is at or before the '\\'
                w += 6;
                break;
            }
            if (cp >= 0xD800 && cp <= 0xDBFF) { // surrogate pair
                cp = 0x10000 + ((cp - 0xD800) << 10)
                   + (hex4(in.p + i + 3) - 0xDC00);
                i += 6;
            }
            w += utf8_put(out + w, cp);
            break;
        }
        default: out[w++] = in.p[i]; break; // a quote, backslash or solidus
        }
    }
    return (Str){out, w};
}

// Both "\u0000" and "\\u0000" decode to one text.
static bool tells_nul(Str s)
{
    for (ptrdiff_t i = 0; i + 6 <= s.n; i++)
        if (memcmp(s.p + i, "\\u0000", 6) == 0) return true;
    return false;
}

typedef struct { Wide digits; int64_t exp; } Decimal; // digits * 10^exp

static Decimal decimal(const char *p)
{
    Decimal n   = {0};
    bool    neg = *p == '-';
    p += neg;
    for (bool dot = false; *p == '.' || (*p >= '0' && *p <= '9'); p++) {
        if (*p == '.') {
            dot = true;
            continue;
        }
        n.exp -= dot;
        if (n.digits < WIDE_MAX) n.digits = n.digits * 10 + (*p - '0');
        else                     n.exp++;
    }
    if (*p == 'e' || *p == 'E') {
        long long e = strtoll(p + 1, nullptr, 10);
        n.exp += e < -(1 << 30) ? -(1 << 30) : e > 1 << 30 ? 1 << 30 : e;
    }
    while (n.digits && n.digits % 10 == 0) n.digits /= 10, n.exp++;
    if (!n.digits) n.exp = 0;
    if (neg) n.digits = -n.digits;
    return n;
}

// The nearest integer no less than n, or no more than n, within WIDE_MAX.
static Wide round_to(Decimal n, bool up)
{
    Wide v   = n.digits;
    bool cut = false;
    for (; n.exp > 0 && v && v < WIDE_MAX && v > -WIDE_MAX; n.exp--) v *= 10;
    for (; n.exp < 0 && v; n.exp++) cut |= v % 10 != 0, v /= 10;
    if (cut) v += up ? n.digits > 0 : -(n.digits < 0);
    return v > WIDE_MAX ? WIDE_MAX : v < -WIDE_MAX ? -WIDE_MAX : v;
}

// Whether a literal is an integer with a 64-bit magnitude.
static bool whole(struct Raw raw, Wide *v)
{
    Decimal n = decimal(raw.p);
    *v        = round_to(n, true);
    return *v == round_to(n, false) && -*v <= UINT64_MAX && *v <= UINT64_MAX;
}

static double const_num(struct Raw raw, bool *is_int)
{
    Wide v;
    *is_int = whole(raw, &v);
    for (uint32_t i = 0; i < raw.n; i++)
        if (raw.p[i] == '.' || raw.p[i] == 'e' || raw.p[i] == 'E')
            *is_int = false;
    return strtod(raw.p, nullptr);
}

// Derive numeric widths from format, never bounds, to preserve struct layout.
static NumRepr num_repr_of(const struct JsObject *o, bool is_integer)
{
    Str f = str_of(o->format);
    if (!is_integer) return str_eq(f, S("float")) ? NUM_F32 : NUM_F64;
    if (str_eq(f, S("int8")))      return NUM_I8;
    if (str_eq(f, S("int16")))     return NUM_I16;
    if (str_eq(f, S("int32")))     return NUM_I32;
    if (str_eq(f, S("uint8")))     return NUM_U8;
    if (str_eq(f, S("uint16")))    return NUM_U16;
    if (str_eq(f, S("uint32")))    return NUM_U32;
    if (str_eq(f, S("uint64")))    return NUM_U64;
    return NUM_I64;
}

// A bound as written, where v is what its keyword decoded to.
static Decimal bound(Arena *a, const struct JsObject *o, const char *key, double v)
{
    for (uint32_t i = 0; i < o->extra.n; i++)
        if (o->extra.v[i].k[0] == '=' && strcmp(o->extra.v[i].k + 1, key) == 0)
            return decimal(o->extra.v[i].v.p);
    Sb b = sb_new(a);
    sb_f64(&b, v);
    sb_ch(&b, 0);
    return decimal(sb_done(&b, a).p);
}

static void lower_multiple(Arena *a, Type *t, const struct JsObject *o)
{
    if (!o->has.multipleOf) return;
    Decimal m = bound(a, o, "multipleOf", o->multipleOf);
    if (m.digits > UINT64_MAX / 10)
        die("multipleOf %g has more significant digits than schemac takes", o->multipleOf);
    t->num.mult     = (uint64_t)m.digits;
    t->num.mult_exp = (int32_t)m.exp;

    // The least integer that is a multiple: m, less what 10^-exp cancels.
    for (int64_t e = m.exp; e < 0 && m.digits % 2 == 0; e++) m.digits /= 2;
    for (int64_t e = m.exp; e < 0 && m.digits % 5 == 0; e++) m.digits /= 5;
    if (m.exp < 0) m.exp = 0;
    t->num.step = round_to(m, true);
}

static void lower_num_bounds(Arena *a, Type *t, const struct JsObject *o)
{
    Wide lo = -WIDE_MAX, hi = WIDE_MAX;
    if (o->has.minimum) {
        t->num.has_min = true;
        t->num.min     = o->minimum;
        lo             = round_to(bound(a, o, "minimum", o->minimum), true);
    }
    if (o->has.maximum) {
        t->num.has_max = true;
        t->num.max     = o->maximum;
        hi             = round_to(bound(a, o, "maximum", o->maximum), false);
    }
    if (o->has.exclusiveMinimum) {
        t->num.has_emin = true;
        t->num.emin     = o->exclusiveMinimum;
        Wide above = round_to(bound(a, o, "exclusiveMinimum", o->exclusiveMinimum), false) + 1;
        if (above > lo) lo = above;
    }
    if (o->has.exclusiveMaximum) {
        t->num.has_emax = true;
        t->num.emax     = o->exclusiveMaximum;
        Wide below = round_to(bound(a, o, "exclusiveMaximum", o->exclusiveMaximum), true) - 1;
        if (below < hi) hi = below;
    }
    t->num.lo = lo;
    t->num.hi = hi;
    lower_multiple(a, t, o);
}

static void lower_str_bounds(Type *t, const struct JsObject *o)
{
    t->str.min_len     = o->has.minLength ? o->minLength : 0;
    t->str.has_max_len = o->has.maxLength;
    t->str.max_len     = o->maxLength;
    t->str.pattern     = str_of(o->pattern);
}

// Lower subschemas before copying assertions. Lowering can grow the type table.
static void add_assert(L *l, TypeId id, Assert x)
{
    Type   *t = ir_at(l->ir, id);
    Assert *a = New(l->a, Assert, t->n_asserts + 1);
    for (int32_t i = 0; i < t->n_asserts; i++) a[i] = t->asserts[i];
    a[t->n_asserts] = x;
    t->asserts      = a;
    t->n_asserts++;
}

// Only stored values affect type names. The first use supplies the path.
static TypeId used(L *l, TypeId id, Str path)
{
    if (l->checking) return id;
    Type *t = ir_at(l->ir, id);
    if (!t->uses) t->path = path;
    t->uses++;
    return id;
}

static TypeId lower_checked(L *l, struct JsSchema *node, Str path, Str base)
{
    l->checking++;
    TypeId id = lower(l, node, path, base);
    l->checking--;
    return id;
}

static TypeId lower_any(L *l, Str path)
{
    TypeId id = ir_add(l->ir, T_RAW);
    ir_at(l->ir, id)->path = path;
    ir_at(l->ir, id)->uses = 1;
    return id;
}

// --- storage keywords --------------------------------------------------------

static bool has_storage(const struct JsObject *o)
{
    return o->has.schemac_inline || o->has.schemac_inline_size;
}

static Str storage_key(const struct JsObject *o)
{
    return o->has.schemac_inline ? S("schemac-inline") : S("schemac-inline-size");
}

// Member keywords do not carry over to copies.
static void unmark(struct JsObject *o)
{
    o->schemac_identifier = nullptr;
    o->schemac_indirect = o->has.schemac_indirect = false;
    o->schemac_apply_default = o->has.schemac_apply_default = false;
    o->schemac_discard = o->has.schemac_discard = false;
}

static void set_storage(struct JsObject *to, const struct JsObject *from)
{
    to->schemac_inline          = from->schemac_inline;
    to->schemac_inline_size     = from->schemac_inline_size;
    to->has.schemac_inline      = from->has.schemac_inline;
    to->has.schemac_inline_size = from->has.schemac_inline_size;
}

static struct JsSchema *object_schema(Arena *a, const struct JsObject *o)
{
    struct JsSchema *s = New(a, struct JsSchema, 1);
    s->kind    = JS_SCHEMA_OBJECT;
    s->object  = New(a, struct JsObject, 1);
    *s->object = *o;
    return s;
}

// Whether unevaluatedItems or unevaluatedProperties would read differently were by,
// written beside a reference to to, held in to's allOf.
static bool entangled(const struct JsObject *to, const struct JsObject *by)
{
    return ((to->unevaluatedItems || to->unevaluatedProperties) &&
            (by->items || by->prefixItems.v || by->contains || by->properties.v ||
             by->patternProperties.v || by->additionalProperties || by->allOf.v ||
             by->anyOf.v || by->oneOf.v || by->if_ || by->dependentSchemas.v ||
             by->unevaluatedItems || by->unevaluatedProperties)) ||
           (by->unevaluatedItems && by->unevaluatedItems->kind != JS_SCHEMA_BOOLEAN) ||
           (by->unevaluatedProperties &&
            by->unevaluatedProperties->kind != JS_SCHEMA_BOOLEAN);
}

// Move bounds beside a reference into a copy of what it names. Return the rest.
// Storage of the target's own keeps the size its own bounds give it.
static struct JsSchema *tighten(Arena *a, struct JsObject *to, const struct JsObject *by,
                                bool sizes)
{
    struct JsSchema *rest = object_schema(a, by);
    struct JsObject *left = rest->object;
#define TIGHTEN(key, op)                                                       \
    if (by->has.key) {                                                         \
        if (!to->has.key || by->key op to->key) to->key = by->key;             \
        to->has.key   = true;                                                  \
        left->has.key = false;                                                 \
    }
    if (sizes) {
        TIGHTEN(maxLength, <)
        TIGHTEN(maxItems, <)
        TIGHTEN(maxProperties, <)
        TIGHTEN(minLength, >)
        TIGHTEN(minItems, >)
        TIGHTEN(minProperties, >)
    }
    TIGHTEN(maximum, <)
    TIGHTEN(exclusiveMaximum, <)
    TIGHTEN(minimum, >)
    TIGHTEN(exclusiveMinimum, >)
#undef TIGHTEN
#define MOVE(key) if (!to->key) to->key = by->key, left->key = 0;
    MOVE(pattern)
    MOVE(uniqueItems)
    MOVE(unevaluatedItems)
    MOVE(unevaluatedProperties)
#undef MOVE
    if (by->description) to->description = by->description;
    set_storage(left, &empty);
    unmark(left);
    left->_ref = left->_dynamicRef = nullptr;
    return rest;
}

// See to a type's storage once all are lowered: a cycle may still be lowering it.
static void store(L *l, TypeId id, const struct JsObject *o, const struct JsSchema *node)
{
    Stored *s = New(l->a, Stored, 1);
    *s        = (Stored){l->stored, id, o, node};
    l->stored = s;
}

static unsigned shape_kinds(L *l, TypeId id);

// The branch beside null in a union of two, or NO_TYPE.
static TypeId beside_null(L *l, TypeId id)
{
    Type *t = ir_at(l->ir, id);
    if (t->kind != T_UNION || t->un.n != 2) return NO_TYPE;

    TypeId other = NO_TYPE;
    bool   saw_null = false;
    for (int32_t i = 0; i < 2; i++) {
        const Type *v = ir_at(l->ir, t->un.variants[i].type);
        if (v->kind == T_NULL && !v->n_asserts) saw_null = true;
        else other = t->un.variants[i].type;
    }
    if (t->un.one && other && shape_kinds(l, other) & TOK_NULL) return NO_TYPE; // both take it
    return saw_null ? other : NO_TYPE;
}

// The keywords beside "type": ["string", "null"] speak of the string.
static Type *stored_type(L *l, const Stored *s)
{
    TypeId bare = s->o->type.kind == JS_OBJECT_TYPE_ARRAY ? beside_null(l, s->id)
                                                          : NO_TYPE;
    return ir_at(l->ir, bare ? bare : s->id);
}

// Report storage keywords where they would decide nothing.
static void reject_storage(const struct JsSchema *s, const char *why, Str note)
{
    const struct JsObject *o = keywords(s);
    if (!has_storage(o)) return;
    Sb m = diag_msg();
    sb_cstr(&m, why);
    keyword_die(s, storage_key(o), &m, note);
}

static void reject_branch_storage(const struct JsSchema *branch)
{
    reject_storage(branch, "an allOf branch sets no layout, so has no storage",
                   S("write it beside allOf"));
}

// Size a value stored in place. Decoding cannot fit more than its capacity, so the
// schema may not admit more.
static void size_inline(L *l, const Stored *s)
{
    const struct JsObject *o    = s->o;
    Type                  *t    = stored_type(l, s);
    bool                   told = o->has.schemac_inline_size;
    Str                    key  = told ? S("schemac-inline-size") : S("schemac-inline");
    Sb                     m    = diag_msg();

    const char *max, *min;
    int64_t     hi, lo, slack = 0;
    switch (t->kind) {
    case T_STR:
    case T_BYTES:
        max = "maxLength", hi = t->str.has_max_len ? t->str.max_len : -1;
        min = "minLength", lo = t->str.min_len;
        if (t->kind == T_BYTES) {
            // maxLength counts padding, so a size need only hold what the longest
            // padded text must, not all that unpadded text can.
            int64_t padded = hi / 4 * 3 - 2;
            if (hi >= 0) {
                hi    = hi / 4 * 3 + hi % 4 * 3 / 4;
                slack = hi - padded;
            }
            lo = lo / 4 * 3 - 2;
        }
        break;
    case T_ARRAY:
        max = "maxItems", hi = t->arr.max_items;
        min = "minItems", lo = t->arr.min_items;
        break;
    case T_MAP:
        max = "maxProperties", hi = t->map.max_props;
        min = "minProperties", lo = t->map.min_props;
        break;
    default:
        sb_cstr(&m, "only a string, an array or a map can be stored inline");
        keyword_die(s->node, key, &m,
                    S("a map is an object with additionalProperties and no properties"));
    }

    int64_t cap = told ? o->schemac_inline_size : hi;
    if (cap < 1) {
        sb_fmt(&m, "needs a %s above %d, or schemac-inline-size, to size it", max,
               t->kind == T_BYTES ? 1 : 0);
        keyword_die(s->node, key, &m, (Str){0});
    }
    if (cap > UINT32_MAX) {
        sb_fmt(&m, "%l is more than a 32-bit count holds", cap);
        keyword_die(s->node, key, &m, (Str){0});
    }
    bool over = hi - slack > cap;
    if (over || lo > cap) {
        sb_fmt(&m, "%l is less than the %l that %s %s", cap, over ? hi - slack : lo,
               over ? max : min, over && !slack ? "allows" : "needs");
        keyword_die(s->node, key, &m, (Str){0});
    }
    t->cap   = cap;
    t->exact = t->kind == T_ARRAY && lo == cap && hi == cap;
}

// --- what a schema constrains -------------------------------------------------

// Keywords that say something only of one kind of value.
static bool string_keywords(const struct JsObject *o)
{
    return o->has.minLength || o->has.maxLength || o->pattern;
}

static bool number_keywords(const struct JsObject *o)
{
    return o->has.minimum || o->has.maximum || o->has.exclusiveMinimum ||
           o->has.exclusiveMaximum || o->has.multipleOf;
}

static bool all_numbers(const struct JsObject *o)
{
    for (uint32_t i = 0; i < o->enum_.n; i++) {
        char c = o->enum_.v[i].p[0];
        if (c != '-' && (c < '0' || c > '9')) return false;
    }
    return o->enum_.n > 0;
}

// Infer a missing type from kind-specific keywords. See LIMITATIONS in
// schemac.1.
static bool object_keywords(const struct JsObject *o)
{
    return o->required.n || o->has.minProperties || o->has.maxProperties ||
           o->dependentRequired.n || o->dependentSchemas.v || o->propertyNames ||
           o->patternProperties.v || o->unevaluatedProperties;
}

static bool array_keywords(const struct JsObject *o)
{
    return o->items || o->contains || o->has.minItems || o->has.maxItems ||
           o->uniqueItems || o->unevaluatedItems;
}

enum { TOK_FRAC = 1 << 16, TOK_ALL = TOK_ANY | TOK_FRAC };

static unsigned simple_kinds(enum JsSimpleTypes t)
{
    switch (t) {
    case JS_SIMPLE_TYPES_OBJECT:  return TOK_OBJ;
    case JS_SIMPLE_TYPES_ARRAY:   return TOK_ARR;
    case JS_SIMPLE_TYPES_STRING:  return TOK_STR;
    case JS_SIMPLE_TYPES_INTEGER: return TOK_NUM;
    case JS_SIMPLE_TYPES_NUMBER:  return TOK_NUM | TOK_FRAC;
    case JS_SIMPLE_TYPES_BOOLEAN: return TOK_BOOL;
    case JS_SIMPLE_TYPES_NULL:    return TOK_NULL;
    }
    return 0;
}

static unsigned type_kinds(const struct JsObject *o)
{
    if (!o->type.kind) return TOK_ALL;
    if (o->type.kind == JS_OBJECT_TYPE_SIMPLE_TYPES) return simple_kinds(o->type.simple_types);
    unsigned k = 0;
    for (uint32_t i = 0; i < o->type.array.n; i++) k |= simple_kinds(o->type.array.v[i]);
    return k;
}

static bool constrains(const struct JsObject *o)
{
    return o->type.kind || o->const_.p || o->enum_.v || o->allOf.v || o->anyOf.v ||
           o->oneOf.v || o->not_ || o->if_ || o->properties.v || o->additionalProperties ||
           o->prefixItems.v || o->contains || object_keywords(o) || array_keywords(o) ||
           string_keywords(o) || number_keywords(o);
}

static bool describes_object(const struct JsObject *o)
{
    return o->properties.v || o->additionalProperties ||
           (o->type.kind ? type_kinds(o) == TOK_OBJ : object_keywords(o));
}

static unsigned member_kinds(L *l, struct JsSchema *s, Str base, int depth)
{
    if (depth > 64) die("subschemas nested too deep");
    if (s->kind != JS_SCHEMA_OBJECT) return TOK_ALL;
    const struct JsObject *o = s->object;
    unsigned               k = type_kinds(o);
    if (!o->type.kind && describes_object(o)) k = TOK_OBJ;
    base = refs_base(l->refs, o, base);
    Str ref = str_of(o->_ref);
    if (ref.n) {
        Str inner;
        struct JsSchema *t = refs_find(l->refs, ref, base, &inner);
        k &= member_kinds(l, t, inner.n ? inner : base, depth + 1);
    }
    for (uint32_t i = 0; i < o->allOf.n; i++)
        k &= member_kinds(l, &o->allOf.v[i], base, depth + 1);
    return k;
}

static struct JsSchema *with_type(L *l, const struct JsObject *o, unsigned kinds)
{
    enum JsSimpleTypes *v = New(l->a, enum JsSimpleTypes, N_KINDS);
    uint32_t            n = 0;
    for (enum JsSimpleTypes t = JS_SIMPLE_TYPES_ARRAY; t <= JS_SIMPLE_TYPES_STRING; t++)
        if (!(simple_kinds(t) & ~kinds) &&
            !(t == JS_SIMPLE_TYPES_INTEGER && kinds & TOK_FRAC))
            v[n++] = t;

    struct JsSchema *s     = object_schema(l->a, o);
    struct JsObject *typed = s->object;
    if (n == 1) {
        typed->type.kind         = JS_OBJECT_TYPE_SIMPLE_TYPES;
        typed->type.simple_types = v[0];
    } else {
        typed->type.kind    = JS_OBJECT_TYPE_ARRAY;
        typed->type.array.v = v;
        typed->type.array.n = n;
    }
    return s;
}

static bool merges_object(L *l, struct JsSchema *s, Str base)
{
    unsigned kinds = member_kinds(l, s, base, 0);
    return kinds != TOK_ALL && kinds & TOK_OBJ;
}

// Can the merged object enforce this member without a separate validator? Its
// type must allow every kind in admits.
static bool mergeable(L *l, struct JsSchema *s, Str base, int depth, unsigned admits)
{
    if (depth > 64) die("subschemas nested too deep");
    if (s->kind == JS_SCHEMA_BOOLEAN) return s->boolean;
    const struct JsObject *o = s->object;
    if ((type_kinds(o) & admits) != admits) return false;
    if (o->const_.p || o->enum_.v || o->anyOf.v || o->oneOf.v || o->not_ || o->if_ ||
        o->patternProperties.v || (o->propertyNames && !l->took_names) ||
        o->dependentSchemas.v || o->unevaluatedProperties || array_keywords(o) ||
        o->prefixItems.v || string_keywords(o) || number_keywords(o) || o->_dynamicRef)
        return false;
    base = refs_base(l->refs, o, base);
    Str ref = str_of(o->_ref);
    if (ref.n) {
        Str inner;
        struct JsSchema *t = refs_find(l->refs, ref, base, &inner);
        if (!mergeable(l, t, inner.n ? inner : base, depth + 1, admits)) return false;
    }
    for (uint32_t i = 0; i < o->allOf.n; i++)
        if (!mergeable(l, &o->allOf.v[i], base, depth + 1, admits)) return false;
    return true;
}

static TypeId lower_kind(L *l, const struct JsObject *o, enum JsSimpleTypes k,
                         Str path, Str base)
{
    struct JsObject *v = New(l->a, struct JsObject, 1);
    v->type     = (struct JsObject_Type){.kind = JS_OBJECT_TYPE_SIMPLE_TYPES,
                                         .simple_types = k};
    if (k == JS_SIMPLE_TYPES_STRING) {
        v->minLength     = o->minLength;
        v->maxLength     = o->maxLength;
        v->pattern       = o->pattern;
        v->has.minLength = o->has.minLength;
        v->has.maxLength = o->has.maxLength;
    } else {
        assert(k == JS_SIMPLE_TYPES_NUMBER);
        v->minimum              = o->minimum;
        v->maximum              = o->maximum;
        v->exclusiveMinimum     = o->exclusiveMinimum;
        v->exclusiveMaximum     = o->exclusiveMaximum;
        v->multipleOf           = o->multipleOf;
        v->extra                = o->extra;
        v->has.minimum          = o->has.minimum;
        v->has.maximum          = o->has.maximum;
        v->has.exclusiveMinimum = o->has.exclusiveMinimum;
        v->has.exclusiveMaximum = o->has.exclusiveMaximum;
        v->has.multipleOf       = o->has.multipleOf;
    }
    struct JsSchema *n = New(l->a, struct JsSchema, 1);
    n->kind   = JS_SCHEMA_OBJECT;
    n->object = v;
    return lower_checked(l, n, path, base);
}

static TypeId lower_present(L *l, const char *name, Str path, Str base)
{
    struct JsObject *v = New(l->a, struct JsObject, 1);
    const char     **n = New(l->a, const char *, 1);
    n[0]               = name;
    v->required        = (struct JsStringArray){n, 1};
    struct JsSchema *s = New(l->a, struct JsSchema, 1);
    s->kind            = JS_SCHEMA_OBJECT;
    s->object          = v;
    return lower_checked(l, s, path, base);
}

enum { MAX_HOPS = 64 };

// What o's $ref or $dynamicRef names, or null. *base becomes the base URI it is read by.
static struct JsSchema *follow(L *l, const struct JsObject *o, bool dyn, Str *base)
{
    Str ref = str_of(dyn ? o->_dynamicRef : o->_ref), inner;
    if (!ref.n) return nullptr;
    struct JsSchema *t = dyn ? refs_find_dynamic(l->refs, ref, &inner)
                             : refs_find(l->refs, ref, *base, &inner);
    if (inner.n) *base = inner;
    return t;
}

// --- unevaluatedProperties, unevaluatedItems ----------------------------------

// Record which keywords evaluate each member or element and the conditions that
// activate them.
typedef struct {
    Eval             *ev;
    int32_t           n;
    struct JsSchema **cond; // the subschema, or null for a member's presence
    const char      **key;  // that member
    Str              *cbase;
    int32_t           nc;
    bool              items;  // elements, not members
    bool              nested; // an evaluator below the node's own keywords
} Walk;

enum { MAX_EVALS = 256 };

static void walk_add(Walk *w, Eval e, int depth)
{
    if (w->n == MAX_EVALS) die("more than %d keywords evaluate one value", MAX_EVALS);
    w->ev[w->n++] = e;
    w->nested |= depth > 0;
}

static uint64_t walk_cond(Walk *w, struct JsSchema *s, const char *key, Str base)
{
    for (int32_t i = 0; i < w->nc; i++)
        if (w->cond[i] == s && w->key[i] == key && str_eq(w->cbase[i], base))
            return UINT64_C(1) << i;
    if (w->nc == 64) die("more than 64 conditions decide what one value evaluates");
    w->cond[w->nc]  = s;
    w->key[w->nc]   = key;
    w->cbase[w->nc] = base;
    return UINT64_C(1) << w->nc++;
}

static void walk(L *l, Walk *w, struct JsSchema *s, Str base, uint64_t need,
                 uint64_t deny, int depth);

static void walk_obj(L *l, Walk *w, const struct JsObject *o, Str base, uint64_t need,
                     uint64_t deny, int depth)
{
    if (depth > 64) die("subschemas nested too deep");
    base = refs_base(l->refs, o, base);

    Eval e = {.need = need, .deny = deny};
    if (!w->items) {
        for (uint32_t i = 0; i < o->properties.n; i++) {
            e.kind = E_NAME;
            e.s    = str_of(o->properties.v[i].k);
            walk_add(w, e, depth);
        }
        for (uint32_t i = 0; i < o->patternProperties.n; i++) {
            e.kind = E_PATTERN;
            e.s    = str_of(o->patternProperties.v[i].k);
            walk_add(w, e, depth);
        }
        if (o->additionalProperties || (depth && o->unevaluatedProperties)) {
            e.kind = E_ANY;
            walk_add(w, e, depth);
        }
        for (uint32_t i = 0; i < o->dependentSchemas.n; i++) {
            uint64_t c = walk_cond(w, nullptr, o->dependentSchemas.v[i].k, base);
            walk(l, w, &o->dependentSchemas.v[i].v, base, need | c, deny, depth + 1);
        }
    } else {
        if (o->prefixItems.v) {
            e.kind = E_PREFIX;
            e.n    = o->prefixItems.n;
            walk_add(w, e, depth);
        }
        if (o->items || (depth && o->unevaluatedItems)) {
            e.kind = E_ANY;
            walk_add(w, e, depth);
        }
        if (o->contains) {
            e.kind = E_CONTAINS;
            e.on   = lower_checked(l, o->contains, S("contains"), base);
            walk_add(w, e, depth);
        }
    }

    for (int dyn = 0; dyn < 2; dyn++) {
        Str              at = base;
        struct JsSchema *t  = follow(l, o, dyn, &at);
        if (t) walk(l, w, t, at, need, deny, depth + 1);
    }
    for (uint32_t i = 0; i < o->allOf.n; i++)
        walk(l, w, &o->allOf.v[i], base, need, deny, depth + 1);
    for (uint32_t i = 0; i < o->anyOf.n + o->oneOf.n; i++) {
        struct JsSchema *s = i < o->anyOf.n ? &o->anyOf.v[i] : &o->oneOf.v[i - o->anyOf.n];
        uint64_t         c = walk_cond(w, s, nullptr, base);
        walk(l, w, s, base, need | c, deny, depth + 1);
    }
    if (o->if_) {
        uint64_t c = walk_cond(w, o->if_, nullptr, base);
        walk(l, w, o->if_, base, need | c, deny, depth + 1);
        if (o->then)  walk(l, w, o->then, base, need | c, deny, depth + 1);
        if (o->else_) walk(l, w, o->else_, base, need, deny | c, depth + 1);
    }
}

static void walk(L *l, Walk *w, struct JsSchema *s, Str base, uint64_t need,
                 uint64_t deny, int depth)
{
    if (s->kind == JS_SCHEMA_OBJECT) walk_obj(l, w, s->object, base, need, deny, depth);
}

static Walk walk_node(L *l, const struct JsObject *o, Str base, bool items)
{
    Walk w = {
        .ev    = New(l->a, Eval, MAX_EVALS),
        .cond  = New(l->a, struct JsSchema *, 64),
        .key   = New(l->a, const char *, 64),
        .cbase = New(l->a, Str, 64),
        .items = items,
    };
    walk_obj(l, &w, o, base, 0, 0, 0);
    return w;
}

// Unconditional coverage makes the unevaluated constraint redundant.
// Conditional coverage needs a validator.
static bool walk_all(const Walk *w)
{
    for (int32_t i = 0; i < w->n; i++)
        if (w->ev[i].kind == E_ANY && !w->ev[i].need && !w->ev[i].deny) return true;
    return false;
}

static bool walk_fixed(const Walk *w)
{
    for (int32_t i = 0; i < w->n; i++)
        if (w->ev[i].need || w->ev[i].deny || w->ev[i].kind == E_CONTAINS) return false;
    return true;
}

typedef enum { U_OPEN, U_CLOSED, U_TYPED } Unevaluated;

static Unevaluated unevaluated(const struct JsSchema *u)
{
    if (u->kind == JS_SCHEMA_BOOLEAN) return u->boolean ? U_OPEN : U_CLOSED;
    return no_keywords(u->object) ? U_OPEN : U_TYPED;
}

// The kinds a laid-out value can take, as TOK_ bits, or 0 where it varies.
static unsigned shape_kinds(L *l, TypeId id)
{
    const Type *t = ir_at(l->ir, id);
    unsigned    k = 0;
    switch (t->kind) {
    case T_STRUCT: case T_MAP:                return TOK_OBJ;
    case T_ARRAY:  case T_TUPLE:              return TOK_ARR;
    case T_STR:    case T_BYTES: case T_ENUM: return TOK_STR;
    case T_INT:                               return TOK_NUM;
    case T_NUM:                               return TOK_NUM | TOK_FRAC;
    case T_BOOL:                              return TOK_BOOL;
    case T_NULL:                              return TOK_NULL;
    case T_RAW:                               return t->raw.kinds;
    case T_UNION:
        for (int32_t i = 0; i < t->un.n; i++) {
            TypeId v = t->un.variants[i].type;
            unsigned b = ir_at(l->ir, v)->kind == T_UNION ? 0 : shape_kinds(l, v);
            if (!b) return 0;
            k |= b;
        }
        return k;
    }
    return 0;
}

// OpenAPI 3.0's nullable, where the layout does not already say null for itself.
static bool takes_null(L *l, const struct JsObject *o, TypeId id)
{
    return o->nullable && (ir_at(l->ir, id)->n_asserts || !(shape_kinds(l, id) & TOK_NULL));
}

static bool only_type(L *l, struct JsSchema *s, Str base, unsigned shape, int depth)
{
    if (depth > 64) die("subschemas nested too deep");
    if (s->kind == JS_SCHEMA_BOOLEAN) return s->boolean;
    const struct JsObject *o = s->object;
    struct JsObject        rest = *o;
    rest.type = (struct JsObject_Type){0};
    if (constrains(&rest) || o->_dynamicRef) return false;
    if (o->type.kind) {
        unsigned k = type_kinds(o);
        if (o->nullable) k |= TOK_NULL;
        if (!shape || (shape & k) != shape) return false;
    }
    Str ref = str_of(o->_ref);
    if (!ref.n) return true;
    Str              inner;
    struct JsSchema *t = refs_find(l->refs, ref, base, &inner);
    return only_type(l, t, inner.n ? inner : base, shape, depth + 1);
}

#define CLEAR(m) ((m) = (typeof(m)){0})

// Whether s, held beside own, describes something own's layout would not store:
// a member it does not declare, a type for a value it leaves open, or how to store it.
static bool adds(L *l, struct JsSchema *own, Str own_base, struct JsSchema *s, Str base,
                 int depth)
{
    if (depth > 16) return true;
    while (own->kind == JS_SCHEMA_OBJECT && own->object->_ref && !constrains(own->object)) {
        Str inner;
        own_base = refs_base(l->refs, own->object, own_base);
        own = refs_find(l->refs, str_of(own->object->_ref), own_base, &inner);
        if (inner.n) own_base = inner;
    }
    if (s == own || s->kind == JS_SCHEMA_BOOLEAN) return false;
    const struct JsObject *o = s->object, *w = keywords(own);
    base = refs_base(l->refs, o, base);
    if (o->_ref) {
        Str              inner;
        struct JsSchema *t = refs_find(l->refs, str_of(o->_ref), base, &inner);
        if (adds(l, own, own_base, t, inner.n ? inner : base, depth + 1)) return true;
    }
    if (has_storage(o) || is_marked(o) || o->_dynamicRef) return true;
    if (!constrains(o)) return false;
    if (!constrains(w)) return true;

    const struct JsSchema *ap = o->additionalProperties;
    if (o->patternProperties.v || o->prefixItems.v || o->unevaluatedItems ||
        o->unevaluatedProperties || (ap && (ap->kind != JS_SCHEMA_BOOLEAN || ap->boolean)))
        return true;
    if (o->items && (!w->items || adds(l, w->items, own_base, o->items, base, depth + 1)))
        return true;
    for (uint32_t i = 0; i < o->properties.n; i++) {
        struct JsSchema *member = nullptr;
        for (uint32_t k = 0; k < w->properties.n; k++)
            if (str_eq(str_of(w->properties.v[k].k), str_of(o->properties.v[i].k)))
                member = &w->properties.v[k].v;
        if (!member || adds(l, member, own_base, &o->properties.v[i].v, base, depth + 1))
            return true;
    }

    const struct { struct JsSchema *v; uint32_t n; } all[] = {
        {o->allOf.v, o->allOf.n}, {o->anyOf.v, o->anyOf.n}, {o->oneOf.v, o->oneOf.n},
    };
    for (int k = 0; k < 3; k++)
        for (uint32_t i = 0; i < all[k].n; i++)
            if (adds(l, own, own_base, &all[k].v[i], base, depth + 1)) return true;
    for (uint32_t i = 0; i < o->dependentSchemas.n; i++)
        if (adds(l, own, own_base, &o->dependentSchemas.v[i].v, base, depth + 1)) return true;
    return (o->then && adds(l, own, own_base, o->then, base, depth + 1)) ||
           (o->else_ && adds(l, own, own_base, o->else_, base, depth + 1));
}

static bool lays_out(L *l, struct JsSchema *node, struct JsSchema *alts, uint32_t n, Str base);

// Validate constraints outside the const, enum or union layout separately.
static void lower_beside(L *l, TypeId id, struct JsSchema *node, Str path, Str base)
{
    const struct JsObject *o = node->object;
    struct JsObject *rest = New(l->a, struct JsObject, 1);
    *rest = *o;
    if (o->x_kubernetes_int_or_string) {
        // Kubernetes has anyOf beside it say the same again.
        rest->x_kubernetes_int_or_string     = false;
        rest->has.x_kubernetes_int_or_string = false;
        CLEAR(rest->anyOf);
    } else if (o->const_.p) {
        rest->const_ = (struct Raw){0};
    } else if (o->enum_.n) {
        rest->enum_.n = 0;
        if (all_numbers(o)) // the layout checks their bounds
            rest->has.minimum = rest->has.maximum = rest->has.multipleOf =
                rest->has.exclusiveMinimum = rest->has.exclusiveMaximum = false;
    } else if (lays_out(l, node, o->anyOf.v, o->anyOf.n, base)) {
        CLEAR(rest->anyOf);
    } else if (lays_out(l, node, o->oneOf.v, o->oneOf.n, base)) {
        CLEAR(rest->oneOf);
    } else if (o->anyOf.v || o->oneOf.v) {
        *rest = (struct JsObject){.anyOf = o->anyOf, .oneOf = o->oneOf};
    } else {
        return;
    }

    unmark(rest);
    if (!rest->enum_.n) rest->enum_.v = nullptr;
    rest->_id = rest->_ref = rest->_dynamicRef = nullptr;
    CLEAR(rest->allOf);
    rest->not_          = rest->if_ = rest->contains = rest->propertyNames = nullptr;
    CLEAR(rest->dependentSchemas);
    rest->unevaluatedProperties = rest->unevaluatedItems = nullptr;

    struct JsSchema *s = New(l->a, struct JsSchema, 1);
    *s = (struct JsSchema){.kind = JS_SCHEMA_OBJECT, .object = rest};
    if (only_type(l, s, base, shape_kinds(l, id), 0)) return;
    TypeId on = lower_checked(l, s, path, base);
    add_assert(l, id, (Assert){.kind = A_ALL, .on = on});
}

// Check each allOf member and adjacent $ref unless the merged layout already
// enforces it.
static void lower_members(L *l, TypeId id, struct JsSchema *node, Str path,
                          Str base, bool merged)
{
    const struct JsObject *o      = node->object;
    unsigned               admits = o->type.kind == JS_OBJECT_TYPE_ARRAY ? type_kinds(o)
                                                                         : TOK_OBJ;
    for (int dyn = 0; dyn < 2; dyn++) {
        Str              rn = str_of(dyn ? o->_dynamicRef : o->_ref), at = base;
        struct JsSchema *t  = follow(l, o, dyn, &at);
        if (!t) continue;
        if (merged && !dyn && mergeable(l, t, at, 0, admits)) continue;
        if (!dyn && only_type(l, t, at, shape_kinds(l, id), 0)) continue;
        TypeId on = lower_checked(l, t, rn, at);
        add_assert(l, id, (Assert){.kind = A_ALL, .on = on});
    }
    for (uint32_t i = 0; i < o->allOf.n; i++) {
        struct JsSchema *m = &o->allOf.v[i];
        reject_branch_storage(m);
        if (merged && mergeable(l, m, base, 0, admits)) continue;
        if (only_type(l, m, base, shape_kinds(l, id), 0)) continue;
        Str    at = path_index(l, path_child(l, path, S("allOf")), (int32_t)i);
        TypeId on = lower_checked(l, m, at, base);
        add_assert(l, id, (Assert){.kind = A_ALL, .on = on});
    }
}

static void lower_asserts(L *l, TypeId id, const struct JsObject *o, Str path,
                          Str base)
{
    if (o->enum_.v && !o->enum_.n) // no value is one of none
        add_assert(l, id, (Assert){.kind = A_NOT, .on = lower_any(l, path)});
    if (o->not_) {
        TypeId on = lower_checked(l, o->not_, path_child(l, path, S("not")), base);
        add_assert(l, id, (Assert){.kind = A_NOT, .on = on});
    }

    // `if` alone asks nothing. With a branch, whichever it picks must hold.
    if (o->if_ && (o->then || o->else_)) {
        Assert a = {.kind = A_IF};
        a.on     = lower_checked(l, o->if_, path_child(l, path, S("if")), base);
        if (o->then)  a.then  = lower_checked(l, o->then,  path_child(l, path, S("then")), base);
        if (o->else_) a.else_ = lower_checked(l, o->else_, path_child(l, path, S("else")), base);
        add_assert(l, id, a);
    }

    if (o->dependentSchemas.v) {
        Str dpath = path_child(l, path, S("dependentSchemas"));
        for (uint32_t i = 0; i < o->dependentSchemas.n; i++) {
            const char *k = o->dependentSchemas.v[i].k;
            Str         at = path_child(l, dpath, str_from(k));
            Assert      a  = {.kind = A_IF};
            a.on           = lower_present(l, k, at, base);
            a.then         = lower_checked(l, &o->dependentSchemas.v[i].v, at, base);
            add_assert(l, id, a);
        }
    }

    if (o->contains) {
        Assert a = {
            .kind = A_CONTAINS,
            .min  = o->has.minContains ? o->minContains : 1,
            .max  = o->has.maxContains ? o->maxContains : -1,
        };
        a.on = lower_checked(l, o->contains, path_child(l, path, S("contains")), base);
        add_assert(l, id, a);
    }
    // Every key is a string, so a schema every string satisfies asks nothing.
    if (o->propertyNames && !l->took_names) {
        TypeId on = lower_checked(l, o->propertyNames,
                                  path_child(l, path, S("propertyNames")), base);
        if (!ir_any_string(l->ir, on))
            add_assert(l, id, (Assert){.kind = A_NAMES, .on = on});
    }
}

static void lower_unevaluated(L *l, TypeId id, const struct JsObject *o, Str path,
                              Str base)
{
    for (int items = 0; items < 2; items++) {
        struct JsSchema *u    = items ? o->unevaluatedItems : o->unevaluatedProperties;
        bool             took = items ? l->took_items : l->took_props;
        if (!u || took || unevaluated(u) == U_OPEN) continue;
        Walk w = walk_node(l, o, base, items);
        if (walk_all(&w)) continue;

        Str    at = path_child(l, path, items ? S("unevaluatedItems")
                                              : S("unevaluatedProperties"));
        Assert a  = {.kind = items ? A_ITEMS : A_PROPS, .evals = w.ev, .n_evals = w.n};
        a.on      = lower_checked(l, u, at, base);
        a.conds   = New(l->a, TypeId, w.nc ? w.nc : 1);
        for (int32_t i = 0; i < w.nc; i++)
            a.conds[a.n_conds++] = w.cond[i] ? lower_checked(l, w.cond[i], at, w.cbase[i])
                                             : lower_present(l, w.key[i], at, w.cbase[i]);
        TypeId rule = lower_any(l, at);
        add_assert(l, rule, a);
        add_assert(l, id, (Assert){.kind = A_ALL, .on = rule});
    }
}

static Str doc_of(const struct JsSchema *schema)
{
    return str_of(keywords(schema)->description);
}

// --- member keywords ---------------------------------------------------------

static bool holds_member(Str in)
{
    return str_eq(in, S("properties")) || str_eq(in, S("anyOf")) ||
           str_eq(in, S("oneOf")) || str_eq(in, S("prefixItems"));
}

static bool holds_type(Str in)
{
    return !in.n || str_eq(in, S("$defs")) || str_eq(in, S("definitions")) ||
           str_eq(in, S("items")) || str_eq(in, S("additionalProperties")) ||
           str_eq(in, S("patternProperties"));
}

// Whether node's identifier names a member rather than a type.
static bool is_member(const L *l, const struct JsSchema *node)
{
    for (const Marked *m = l->refs->marked; m; m = m->prev)
        if (m->node->object == node->object) return holds_member(m->in);
    return false;
}

static bool is_identifier(Str s)
{
    for (ptrdiff_t i = 0; i < s.n; i++) {
        char c = s.p[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' ||
              (i && c >= '0' && c <= '9'))) return false;
    }
    return s.n > 0;
}

[[noreturn]] static void identifier_die(Str name, const char *msg, Str note)
{
    Sb m = diag_msg();
    sb_fmt(&m, "schemac-identifier: %S %s", name, msg);
    diag_die(diag_at(name.p), &m, note);
}

static void check_identifier(L *l, const Marked *m)
{
    Str  name   = str_of(m->node->object->schemac_identifier);
    bool member = holds_member(m->in);
    if (!member && !holds_type(m->in))
        identifier_die(name, "names nothing: this schema is neither a member nor a type",
                       (Str){0});
    if (!is_identifier(name)) identifier_die(name, "is not a C identifier", (Str){0});
    if (is_c_keyword(name))
        identifier_die(name, "is a keyword of C or C++", (Str){0});

    Str  spelled  = member ? name : str_cat(l->a, l->ir->prefix, name);
    bool reserved = !str_eq(cname_of(l->a, spelled), spelled) ||
                    (member ? !str_eq(m->in, S("properties")) && str_eq(name, S("kind"))
                            : ir_reserved(name));
    if (reserved || strncmp(name.p, "schemac", 7) == 0 ||
        strncmp(name.p, "SCHEMAC", 7) == 0)
        identifier_die(name, "is reserved", (Str){0});
    const struct JsObject *o = m->node->object;
    if (!member && m->in.n && !str_eq(m->in, S("$defs")) &&
        !str_eq(m->in, S("definitions")) && (o->_ref || o->_dynamicRef) &&
        !o->allOf.v && !o->properties.v)
        identifier_die(name, "names nothing: a type is named where it is defined",
                       (Str){0});
}

static void misplaced(const struct JsSchema *node, Str key, const char *where)
{
    Sb m = diag_msg();
    sb_fmt(&m, "only %s can say this", where);
    keyword_die(node, key, &m, (Str){0});
}

static void check_marked(L *l)
{
    for (const Marked *m = l->refs->marked; m; m = m->prev) {
        const struct JsObject *o        = m->node->object;
        bool                   property = str_eq(m->in, S("properties"));
        bool branch = str_eq(m->in, S("anyOf")) || str_eq(m->in, S("oneOf"));

        if (o->schemac_identifier) check_identifier(l, m);
        if (o->schemac_indirect && !property && !branch)
            misplaced(m->node, S("schemac-indirect"), "a property or a union branch");
        if (o->schemac_apply_default && !property)
            misplaced(m->node, S("schemac-apply-default"), "a property");
        if (!o->schemac_discard) continue;
        if (!property) misplaced(m->node, S("schemac-discard"), "a property");
        if (o->schemac_identifier || o->schemac_indirect || o->schemac_apply_default ||
            has_storage(o)) {
            Sb msg = diag_msg();
            sb_cstr(&msg, "nothing is stored, so no other keyword can say how");
            keyword_die(m->node, S("schemac-discard"), &msg, (Str){0});
        }
    }
}

static bool is_indirect(L *l, const struct JsSchema *node, TypeId id)
{
    if (!keywords(node)->schemac_indirect) return false;
    Pointed *p = New(l->a, Pointed, 1);
    *p         = (Pointed){l->pointed, id, node};
    l->pointed = p;
    return true;
}

static void check_pointed(L *l)
{
    for (const Pointed *p = l->pointed; p; p = p->prev) {
        const Type *t    = ir_at(l->ir, p->id);
        Sb          m    = diag_msg();
        Str         note = {0};
        switch (t->kind) {
        case T_STRUCT:
        case T_UNION:
        case T_TUPLE:
            if (ir_stores(l->ir, p->id)) continue;
            sb_cstr(&m, "this stores nothing to point at");
            break;
        case T_STR:
        case T_BYTES:
        case T_RAW:
        case T_ARRAY:
        case T_MAP:
            if (!t->cap) note = S("this value is behind one already");
            [[fallthrough]];
        default:
            sb_cstr(&m, "only a struct can be held by pointer");
        }
        keyword_die(p->node, S("schemac-indirect"), &m, note);
    }
}

// Deduplicate without keywords that describe the member.
static Str type_text(L *l, const struct JsSchema *node, Str base)
{
    struct JsObject o = *node->object;
    if (is_member(l, node)) o.schemac_identifier = nullptr;
    o.schemac_indirect = o.has.schemac_indirect = false;
    o.schemac_apply_default = o.has.schemac_apply_default = false;
    o.schemac_discard = o.has.schemac_discard = false;
    return canonical_text(l->a, &(struct JsSchema){.kind = JS_SCHEMA_OBJECT, .object = &o},
                          base);
}

// --- defaults ----------------------------------------------------------------

static bool is_number(struct Raw v) { return *v.p == '-' || (*v.p >= '0' && *v.p <= '9'); }

static bool same_scalar(Arena *a, struct Raw x, struct Raw y)
{
    if (*x.p == '"' && *y.p == '"') return str_eq(unquote(a, x), unquote(a, y));
    if (!is_number(x) || !is_number(y)) return *x.p == *y.p;
    Decimal n = decimal(x.p), m = decimal(y.p);
    return n.digits == m.digits && n.exp == m.exp;
}

// Distance to the nearest integer. Doubles past 2^53 have no fraction.
static double fraction(double v)
{
    if (v < 0) v = -v;
    if (v >= 0x1p53) return 0;
    double off = v - (double)(int64_t)(v + 0.5);
    return off < 0 ? -off : off;
}

static bool admits_number(const struct JsObject *o, double v)
{
    if (o->has.minimum && v < o->minimum) return false;
    if (o->has.maximum && v > o->maximum) return false;
    if (o->has.exclusiveMinimum && v <= o->exclusiveMinimum) return false;
    if (o->has.exclusiveMaximum && v >= o->exclusiveMaximum) return false;
    return !o->has.multipleOf || fraction(v / o->multipleOf) <= 1e-9;
}

// Ignores pattern, format, not and if.
static bool admits(L *l, struct JsSchema *node, Str base, struct Raw v, int depth)
{
    if (depth > 64) die("subschemas nested too deep");
    if (node->kind == JS_SCHEMA_BOOLEAN) return node->boolean;
    const struct JsObject *o = node->object;
    if (o->_id) base = uri_resolve(l->a, base, str_of(o->_id));

    Str inner = {0};
    if (o->_ref && !admits(l, refs_find(l->refs, str_of(o->_ref), base, &inner),
                           inner.n ? inner : base, v, depth + 1)) return false;
    for (uint32_t i = 0; i < o->allOf.n; i++)
        if (!admits(l, &o->allOf.v[i], base, v, depth + 1)) return false;
    uint32_t any = 0, one = 0;
    for (uint32_t i = 0; i < o->anyOf.n; i++)
        any += admits(l, &o->anyOf.v[i], base, v, depth + 1);
    for (uint32_t i = 0; i < o->oneOf.n; i++)
        one += admits(l, &o->oneOf.v[i], base, v, depth + 1);
    if ((o->anyOf.v && !any) || (o->oneOf.v && one != 1)) return false;

    if (*v.p == 'n' && o->nullable) return true;
    if (o->const_.p && !same_scalar(l->a, o->const_, v)) return false;
    bool listed = !o->enum_.n;
    for (uint32_t i = 0; i < o->enum_.n; i++)
        listed |= same_scalar(l->a, o->enum_.v[i], v);
    if (!listed) return false;

    if (is_number(v)) {
        double d = strtod(v.p, nullptr);
        return admits_number(o, d) &&
               (!o->type.kind || type_is(o, JS_SIMPLE_TYPES_NUMBER) ||
                (type_is(o, JS_SIMPLE_TYPES_INTEGER) && !fraction(d)));
    }
    if (*v.p == '"') {
        Str     s = unquote(l->a, v);
        int64_t n = 0;
        for (ptrdiff_t i = 0; i < s.n; i++) n += (s.p[i] & 0xC0) != 0x80;
        return (!o->has.minLength || n >= o->minLength) &&
               (!o->has.maxLength || n <= o->maxLength) &&
               (!o->type.kind || type_is(o, JS_SIMPLE_TYPES_STRING));
    }
    return !o->type.kind || type_is(o, *v.p == 'n' ? JS_SIMPLE_TYPES_NULL
                                                   : JS_SIMPLE_TYPES_BOOLEAN);
}

static bool integer_fits(NumRepr repr, struct Raw v)
{
    static const uint64_t top[] = {
        [NUM_I64] = INT64_MAX,  [NUM_I32] = INT32_MAX,  [NUM_I16] = INT16_MAX,
        [NUM_I8]  = INT8_MAX,   [NUM_U64] = UINT64_MAX, [NUM_U32] = UINT32_MAX,
        [NUM_U16] = UINT16_MAX, [NUM_U8]  = UINT8_MAX,
    };
    bool minus = *v.p == '-', is_int;
    const_num(v, &is_int);
    if (!is_int || (minus && num_is_unsigned(repr))) return false;
    errno = 0;
    uint64_t u = strtoull(v.p + minus, nullptr, 10);
    return !errno && u <= top[repr] + minus;
}

static void check_defaulted(L *l)
{
    for (const Defaulted *d = l->defaulted; d; d = d->prev) {
        struct Raw  v    = d->node->object->default_;
        Field      *f    = d->f;
        const Type *t    = ir_at(l->ir, f->type);
        Str         key  = S("schemac-apply-default");
        Str         note = {0};
        Sb          m    = diag_msg();
        if (f->required) {
            sb_cstr(&m, "a required member is never absent");
            keyword_die(d->node, key, &m, note);
        }
        if (!v.p) {
            sb_cstr(&m, "needs a default beside it");
            keyword_die(d->node, key, &m, note);
        }

        bool fits = false;
        switch (t->kind) {
        case T_BOOL: fits = *v.p == 't' || *v.p == 'f'; break;
        case T_INT:  fits = is_number(v) && integer_fits(t->num.repr, v); break;
        case T_NUM: {
            double x   = is_number(v) ? strtod(v.p, nullptr) : INFINITY;
            double top = t->num.repr == NUM_F32 ? FLT_MAX : DBL_MAX;
            fits       = x >= -top && x <= top;
            break;
        }
        case T_ENUM:
        case T_STR:
            if (*v.p != '"') break;
            f->default_str = unquote(l->a, v);
            fits           = !t->cap || f->default_str.n <= t->cap;
            break;
        default:
            sb_cstr(&m, "only a boolean, number, string or enum can hold its default");
            keyword_die(d->node, key, &m, note);
        }
        fits |= *v.p == 'n' && f->nullable;
        bool ok = fits;
        for (int32_t i = 0; i < d->n_decl; i++)
            ok &= d->decl[i].conditional ||
                  admits(l, d->decl[i].schema, d->decl[i].base, v, 0);
        if (ok) continue;
        sb_cstr(&m, fits ? "default: the schema does not admit this value"
                         : "default: the member cannot hold this value");
        diag_die(diag_at(v.p), &m, note);
    }
}

// --- member names ------------------------------------------------------------

// Number colliding names, except ones the schema gives.
static void number_fields(L *l, Field *fields, int32_t n)
{
    for (int32_t i = 0; i < n; i++) {
        for (int32_t j = 0; j < n; j++)
            if (fields[i].named && i != j && !fields[j].discard &&
                str_eq(fields[i].cname, fields[j].cname))
                identifier_die(fields[i].cname, "already names another member", (Str){0});

        for (int32_t j = 0; j < i; j++) {
            if (fields[i].named || fields[j].named || fields[j].discard ||
                !same_ident(fields[i].cname, fields[j].cname)) continue;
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
}

// --- object accumulation -----------------------------------------------------

typedef struct {
    Str     name;
    Decl   *decl;
    int32_t ndecl;
    Str     from; // of one only required names: the path of what types it
} Prop;

// Make room for one more than n, doubling whenever n is a power of two.
static void *grow(Arena *a, const void *v, int32_t n, size_t size)
{
    void *w = arena_alloc(a, (ptrdiff_t)size, alignof(max_align_t), n ? 2 * n : 1);
    return n ? memcpy(w, v, (size_t)n * size) : w;
}

#define GROW(a, v, n) \
    do if (!((n) & ((n) - 1))) (v) = grow((a), (v), (n), sizeof *(v)); while (0)

// Preserve all declarations in allOf order.
typedef struct {
    Prop      *props;
    int32_t    nprops;

    Str       *required;
    int32_t    nreq;

    // Each additionalProperties, and the object whose members it exempts.
    Decl                   *additional;
    const struct JsObject **additional_in;
    int32_t                 nadditional;

    // The names common to every propertyNames that lists some, and a pattern one gives;
    // vague if any asks for more.
    Str       *names;
    int32_t    nnames;
    Str        name_pat;
    bool       listed, vague;

    int64_t    min_props, max_props;
    bool       has_min_props, has_max_props;

    Dep       *deps;
    int32_t    ndeps;

    // patternProperties, in schema order; a pattern written twice keeps the
    // last schema, as a property does
    struct JsSchema **pat_schema;
    const char      **pat_at; // the key, so a caret lands on it
    Str              *pat_base;
    int32_t           npats;
} Acc;

static void acc_put(Arena *a, Acc *acc, Str name, struct JsSchema *schema, Str base,
                    bool conditional)
{
    int32_t i = 0;
    while (i < acc->nprops && !str_eq(acc->props[i].name, name)) i++;
    if (i == acc->nprops) {
        GROW(a, acc->props, acc->nprops);
        acc->props[acc->nprops++] = (Prop){.name = name};
    }
    Prop *p = &acc->props[i];
    for (int32_t k = 0; k < p->ndecl; k++) // a $ref reached twice
        if (p->decl[k].schema == schema && str_eq(p->decl[k].base, base)) {
            p->decl[k].conditional &= conditional;
            return;
        }
    GROW(a, p->decl, p->ndecl);
    p->decl[p->ndecl++] = (Decl){schema, base, conditional};
}

// The last declaration with member keywords wins.
static struct JsSchema *member_of(const Prop *p)
{
    struct JsSchema *last = p->decl[0].schema;
    for (int32_t k = 1; k < p->ndecl; k++)
        if (is_marked(keywords(p->decl[k].schema))) last = p->decl[k].schema;
    return last;
}

static int32_t find_pattern(const Acc *acc, const char *at)
{
    int32_t i = 0;
    while (i < acc->npats && !str_eq(str_of(acc->pat_at[i]), str_of(at))) i++;
    return i;
}

static void acc_pattern(Arena *a, Acc *acc, const char *at, struct JsSchema *schema,
                        Str base)
{
    int32_t i = find_pattern(acc, at);
    if (i == acc->npats) {
        GROW(a, acc->pat_at, i);
        GROW(a, acc->pat_schema, i);
        GROW(a, acc->pat_base, i);
        acc->npats++;
    }
    acc->pat_at[i] = at;
    acc->pat_schema[i] = schema;
    acc->pat_base[i]   = base;
}

static bool among(const Str *names, int32_t n, Str name)
{
    for (int32_t i = 0; i < n; i++)
        if (str_eq(names[i], name)) return true;
    return false;
}

static void acc_require(Arena *a, Acc *acc, Str name)
{
    if (among(acc->required, acc->nreq, name)) return;
    GROW(a, acc->required, acc->nreq);
    acc->required[acc->nreq++] = name;
}

static void acc_list(Arena *a, Acc *acc, const struct Raw *v, uint32_t n)
{
    Str    *both = New(a, Str, n ? n : 1);
    int32_t m    = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (*v[i].p != '"') continue;
        Str name    = unquote(a, v[i]);
        acc->vague |= tells_nul(name);
        if (!acc->listed || among(acc->names, acc->nnames, name)) both[m++] = name;
    }
    acc->names  = both;
    acc->nnames = m;
    acc->listed = true;
}

static void collect_names(L *l, const struct JsSchema *s, Acc *acc, int depth, Str base)
{
    if (depth > 64) die("subschemas nested too deep");
    if (s->kind == JS_SCHEMA_BOOLEAN) {
        if (!s->boolean) acc_list(l->a, acc, nullptr, 0);
        return;
    }
    const struct JsObject *o = s->object;
    base = refs_base(l->refs, o, base);

    Str              at = base;
    struct JsSchema *t  = follow(l, o, false, &at);
    if (t) collect_names(l, t, acc, depth + 1, at);
    for (uint32_t i = 0; i < o->allOf.n; i++)
        collect_names(l, &o->allOf.v[i], acc, depth + 1, base);

    if (o->enum_.v)  acc_list(l->a, acc, o->enum_.v, o->enum_.n);
    if (o->const_.p) acc_list(l->a, acc, &o->const_, 1);

    struct JsObject rest = *o;
    CLEAR(rest.allOf);
    CLEAR(rest.enum_);
    CLEAR(rest.const_);
    if (o->pattern && !acc->name_pat.n && !rx_check(l->a, str_of(o->pattern))) {
        acc->name_pat = str_of(o->pattern);
        rest.pattern  = nullptr;
    }
    if (type_is(o, JS_SIMPLE_TYPES_STRING)) CLEAR(rest.type);
    acc->vague |= constrains(&rest) || o->_dynamicRef || o->format;
}

// Collect conditional branch members as optional regardless of required declarations.
static void collect(L *l, struct JsSchema *schema, Acc *acc, int depth, Str base,
                    bool conditional)
{
    if (depth > 64) die("subschemas nested too deep");
    if (schema->kind != JS_SCHEMA_OBJECT) return;
    const struct JsObject *o = schema->object;

    base = refs_base(l->refs, o, base);

    for (int dyn = 0; dyn < 2; dyn++) {
        Str              at = base;
        struct JsSchema *t  = follow(l, o, dyn, &at);
        if (t) collect(l, t, acc, depth + 1, at, conditional);
    }

    for (uint32_t i = 0; i < o->allOf.n; i++) {
        reject_branch_storage(&o->allOf.v[i]);
        collect(l, &o->allOf.v[i], acc, depth + 1, base, conditional);
    }

    if (o->if_ && o->then)  collect(l, o->then,  acc, depth + 1, base, true);
    if (o->if_ && o->else_) collect(l, o->else_, acc, depth + 1, base, true);
    for (uint32_t i = 0; i < o->dependentSchemas.n; i++)
        collect(l, &o->dependentSchemas.v[i].v, acc, depth + 1, base, true);

    for (uint32_t i = 0; i < o->properties.n; i++)
        acc_put(l->a, acc, str_of(o->properties.v[i].k),
                &o->properties.v[i].v, base, conditional);

    if (conditional) return;

    for (uint32_t i = 0; i < o->required.n; i++)
        acc_require(l->a, acc, str_of(o->required.v[i]));

    if (o->additionalProperties) {
        GROW(l->a, acc->additional, acc->nadditional);
        GROW(l->a, acc->additional_in, acc->nadditional);
        acc->additional_in[acc->nadditional] = o;
        acc->additional[acc->nadditional++]  = (Decl){o->additionalProperties, base, false};
    }

    if (o->propertyNames) collect_names(l, o->propertyNames, acc, 0, base);

    // Compositions intersect, so the tightest bound of any member governs.
    if (o->has.minProperties && (!acc->has_min_props || o->minProperties > acc->min_props)) {
        acc->has_min_props = true;
        acc->min_props     = o->minProperties;
    }
    if (o->has.maxProperties && (!acc->has_max_props || o->maxProperties < acc->max_props)) {
        acc->has_max_props = true;
        acc->max_props     = o->maxProperties;
    }
    for (uint32_t i = 0; i < o->dependentRequired.n; i++) {
        struct JsStringArray names = o->dependentRequired.v[i].v;
        Str *need = New(l->a, Str, names.n ? names.n : 1);
        for (uint32_t j = 0; j < names.n; j++) need[j] = str_of(names.v[j]);
        GROW(l->a, acc->deps, acc->ndeps);
        acc->deps[acc->ndeps++] = (Dep){
            .on     = str_of(o->dependentRequired.v[i].k),
            .need   = need,
            .n_need = (int32_t)names.n,
        };
    }

    for (uint32_t i = 0; i < o->patternProperties.n; i++)
        acc_pattern(l->a, acc, o->patternProperties.v[i].k,
                    &o->patternProperties.v[i].v, base);
}

static bool is_required(const Acc *acc, Str name)
{
    return among(acc->required, acc->nreq, name);
}

static bool declares(const Acc *acc, Str name)
{
    for (int32_t i = 0; i < acc->nprops; i++)
        if (str_eq(acc->props[i].name, name)) return true;
    return false;
}

// Whether the object asks for members by name.
static bool names_members(const Acc *acc)
{
    return acc->nreq || acc->ndeps;
}

// Whether it asks anything of its members beyond their types.
static bool constrained(const Acc *acc)
{
    return names_members(acc) || acc->has_min_props || acc->has_max_props;
}

static void set_map(Type *t, TypeId val, const Acc *acc)
{
    t->kind          = T_MAP;
    t->map.val       = val;
    t->map.min_props = acc->has_min_props ? acc->min_props : 0;
    t->map.max_props = acc->has_max_props ? acc->max_props : -1;
}

static void set_rules(L *l, Type *t, const Acc *acc)
{
    t->st.min_props     = acc->min_props;
    t->st.max_props     = acc->max_props;
    t->st.has_min_props = acc->has_min_props;
    t->st.has_max_props = acc->has_max_props;
    t->st.n_deps        = acc->ndeps;
    if (acc->ndeps) {
        t->st.deps = New(l->a, Dep, acc->ndeps);
        for (int32_t i = 0; i < acc->ndeps; i++) t->st.deps[i] = acc->deps[i];
    }
    for (int32_t i = 0; i < acc->nreq; i++) {
        if (declares(acc, acc->required[i])) continue;
        if (!t->st.need) t->st.need = New(l->a, Str, acc->nreq);
        t->st.need[t->st.n_need++] = acc->required[i];
    }
}

// --- unions beside members ----------------------------------------------------

static bool is_closed(const Acc *acc)
{
    for (int32_t i = 0; i < acc->nadditional; i++)
        if (unevaluated(acc->additional[i].schema) == U_CLOSED) return true;
    return false;
}

// Whether a struct of what a collected stores all that b declares.
static bool covers(const Acc *a, const Acc *b)
{
    for (int32_t i = 0; i < b->nprops; i++)
        if (!declares(a, b->props[i].name)) return false;
    for (int32_t i = 0; i < b->npats; i++)
        if (find_pattern(a, b->pat_at[i]) == a->npats) return false;
    return !b->nadditional || is_closed(b) || (a->nadditional && !is_closed(a));
}

// Add the branches of the unions s holds to found.
static void find_branches(L *l, struct JsSchema *s, Str base, Acc *found, int depth)
{
    if (s->kind != JS_SCHEMA_OBJECT || depth > 64) return;
    const struct JsObject *o = s->object;
    base = refs_base(l->refs, o, base);
    for (int dyn = 0; dyn < 2; dyn++) {
        Str              at = base;
        struct JsSchema *t  = follow(l, o, dyn, &at);
        if (t) find_branches(l, t, at, found, depth + 1);
    }
    for (uint32_t i = 0; i < o->allOf.n; i++)
        find_branches(l, &o->allOf.v[i], base, found, depth + 1);
    if (o->if_ && o->then)  find_branches(l, o->then,  base, found, depth + 1);
    if (o->if_ && o->else_) find_branches(l, o->else_, base, found, depth + 1);
    for (uint32_t i = 0; i < o->dependentSchemas.n; i++)
        find_branches(l, &o->dependentSchemas.v[i].v, base, found, depth + 1);
    for (uint32_t i = 0; i < o->anyOf.n + o->oneOf.n; i++)
        acc_put(l->a, found, S(""), i < o->anyOf.n ? &o->anyOf.v[i]
                                                   : &o->oneOf.v[i - o->anyOf.n], base, false);
}

// Collect s, then the branches of every union in it, each on its own.
static Acc *collect_each(L *l, struct JsSchema *s, Str base, int32_t *n)
{
    Acc *each = nullptr, found = {0};
    acc_put(l->a, &found, S(""), s, base, false);
    for (*n = 0; *n < found.props->ndecl; ++*n) {
        Decl d = found.props->decl[*n];
        find_branches(l, d.schema, d.base, &found, 0);
        GROW(l->a, each, *n);
        each[*n] = (Acc){0};
        collect(l, d.schema, &each[*n], 0, d.base, false);
    }
    return each;
}

// What o asks beside alts, one of its unions, if a branch laid out alone would lose a
// member of it, or null. Collects it in mine.
static struct JsSchema *left_out(L *l, const struct JsObject *o, struct JsSchema *alts,
                                 uint32_t n, Str base, Acc *mine)
{
    struct JsSchema *own = object_schema(l->a, o);
    struct JsObject *k   = own->object;
    if (alts == o->anyOf.v) CLEAR(k->anyOf);
    else                    CLEAR(k->oneOf);
    CLEAR(k->_defs);
    CLEAR(k->definitions);
    k->_id = nullptr;
    k->unevaluatedProperties = k->unevaluatedItems = nullptr;
    set_storage(k, &empty);
    unmark(k);

    *mine = (Acc){0};
    collect(l, own, mine, 0, base, false);
    if (!mine->nprops && !mine->npats) return nullptr;
    for (uint32_t i = 0; i < n; i++) {
        int32_t m;
        Acc    *in = collect_each(l, &alts[i], base, &m);
        for (int32_t k = 0; k < m; k++)
            if ((in[k].nprops || in[k].npats) && !is_closed(&in[k]) && !covers(&in[k], mine))
                return own;
    }
    return nullptr;
}

// Whether s takes only strings that it lists, and perhaps null.
static bool lists_strings(L *l, struct JsSchema *s, Str base)
{
    for (int hops = 0; s && hops < MAX_HOPS; hops++) {
        const struct JsObject *o = keywords(s);
        const struct Raw      *v = o->const_.p ? &o->const_ : o->enum_.v;
        uint32_t               n = o->const_.p ? 1 : o->enum_.n;
        bool                 any = false;
        for (uint32_t i = 0; i < n; i++) {
            if (*v[i].p != '"' && *v[i].p != 'n') return false;
            any |= *v[i].p == '"';
        }
        if (n) return any;
        base = refs_base(l->refs, o, base);
        s    = follow(l, o, false, &base);
    }
    return false;
}

// Whether an anyOf or oneOf gives node its layout, or only checks what its type or its
// properties lay out. An enum among the branches is worth a union.
static bool lays_out(L *l, struct JsSchema *node, struct JsSchema *alts, uint32_t n, Str base)
{
    Acc mine;
    if (!alts) return false;
    // A closed object gains nothing from its branches.
    if (left_out(l, node->object, alts, n, base, &mine) && is_closed(&mine)) return false;
    const struct JsObject *o = node->object;
    if (!o->properties.v && (!o->type.kind || o->discriminator.kind)) return true;
    bool strings = !o->properties.v && type_kinds(o) & TOK_STR;
    for (uint32_t i = 0; i < n; i++)
        if (adds(l, node, base, &alts[i], base, 0) ||
            (strings && lists_strings(l, &alts[i], base))) return true;
    return false;
}

// What a reference calls its schema.
static Str ref_name(Str ref)
{
    for (ptrdiff_t at = ref.n; at > 0; at--)
        if (ref.p[at - 1] == '/') return (Str){ref.p + at, ref.n - at};
    return ref;
}

// Name a branch by its reference, its tag, or a member it requires that mine lacks.
static Str branch_cname(L *l, const struct JsObject *o, const Acc *theirs, const Acc *mine)
{
    if (o->_ref) return ref_name(str_of(o->_ref));
    for (int32_t i = 0; i < theirs->nprops; i++) {
        struct Raw c = keywords(theirs->props[i].decl->schema)->const_;
        if (c.p && *c.p == '"') return unquote(l->a, c);
    }
    for (int32_t i = 0; i < theirs->nreq; i++)
        if (!declares(mine, theirs->required[i])) return theirs->required[i];
    return (Str){0};
}

// Both own and alt, a branch of o.
static struct JsSchema *with_own(L *l, const struct JsObject *o, const struct JsSchema *own,
                                 const struct JsSchema *alt)
{
    struct JsSchema *both = object_schema(l->a, &empty), *all = New(l->a, struct JsSchema, 2);
    const struct JsSchema *up = o->unevaluatedProperties;
    all[0] = *own;
    all[1] = alt->kind == JS_SCHEMA_OBJECT ? *object_schema(l->a, alt->object) : *alt;
    if (alt->kind == JS_SCHEMA_OBJECT) unmark(all[1].object);
    both->object->allOf.v     = all;
    both->object->allOf.n     = 2;
    both->object->description = keywords(alt)->description;
    both->object->x_kubernetes_preserve_unknown_fields =
        o->x_kubernetes_preserve_unknown_fields || (up && unevaluated(up) != U_CLOSED);
    return both;
}

// Keep an object whole where a union in s declares members its struct lacks.
static void keep_hidden(L *l, TypeId id, struct JsSchema *s, Str base)
{
    Type *t = ir_at(l->ir, id);
    if (t->kind == T_UNION)
        for (int32_t i = 0; i < t->un.n; i++) keep_hidden(l, t->un.variants[i].type, s, base);
    if (t->kind != T_STRUCT || t->st.closed) return;

    int32_t n;
    Acc    *in = collect_each(l, s, base, &n);
    for (int32_t i = 1; i < n; i++) t->st.keep_raw |= !covers(&in[0], &in[i]);
}

// --- lowering ----------------------------------------------------------------

static bool all_bools(const struct JsObject *o)
{
    for (uint32_t i = 0; i < o->enum_.n; i++) {
        char c = o->enum_.v[i].p[0];
        if (c != 't' && c != 'f') return false;
    }
    return o->enum_.n > 0;
}

// Lower string enums to C enums; leave other enum constraints to validation.
static bool all_strings(const struct JsObject *o)
{
    for (uint32_t i = 0; i < o->enum_.n; i++)
        if (o->enum_.v[i].p[0] != '"') return false;
    return true;
}

static bool enum_name_taken(const Type *t, int32_t i)
{
    for (int32_t j = 0; j < i; j++)
        if (same_ident(t->en.names[j], t->en.names[i])) return true;
    return false;
}

static void lower_enum(L *l, Type *t, const struct JsObject *o)
{
    t->kind     = T_ENUM;
    t->en.n     = (int32_t)o->enum_.n;
    t->en.names = New(l->a, Str, t->en.n);
    t->en.values= New(l->a, Str, t->en.n);
    for (int32_t i = 0; i < t->en.n; i++) {
        t->en.values[i] = unquote(l->a, o->enum_.v[i]);
        Str bare = enum_member_name(l->a, t->en.values[i]);

        // Number identifier collisions, including the reserved NONE constant.
        t->en.names[i] = bare;
        for (int32_t suffix = 2; enum_name_taken(t, i); suffix++) {
            Sb b = sb_new(l->a);
            sb_str(&b, bare);
            sb_ch(&b, '_');
            sb_i64(&b, suffix);
            t->en.names[i] = sb_done(&b, l->a);
        }
    }
}

static void allow(L *l, Type *t, const struct Raw *v, uint32_t n)
{
    t->raw.n_allowed = (int32_t)n;
    t->raw.allowed   = New(l->a, Str, n);
    for (uint32_t i = 0; i < n; i++) t->raw.allowed[i] = (Str){(char *)v[i].p, v[i].n};
}

// Compare literals that tells_nul finds as JSON.
static void tell_nuls(L *l, TypeId id, const struct Raw *v, uint32_t n, Str path)
{
    const Type *t   = ir_at(l->ir, id);
    bool        nul = false;
    for (int32_t i = 0; i < t->en.n; i++) nul |= tells_nul(t->en.values[i]);
    if (!nul) return;
    TypeId on = lower_any(l, path);
    allow(l, ir_at(l->ir, on), v, n);
    add_assert(l, id, (Assert){.kind = A_ALL, .on = on});
}

// Fold unevaluatedItems into the tuple tail only if prefixItems is the sole
// evaluator.
static bool takes_items(L *l, const struct JsObject *o, Str base)
{
    if (o != l->node) return false;
    Walk w = walk_node(l, o, base, true);
    if (!walk_fixed(&w) || w.nested) return false;
    l->took_items = true;
    return true;
}

static void lower_tuple(L *l, TypeId id, const struct JsObject *o, Str path, Str base)
{
    int32_t n      = (int32_t)o->prefixItems.n;
    Field  *fields = New(l->a, Field, n);
    for (int32_t i = 0; i < n; i++) {
        struct JsSchema *at = &o->prefixItems.v[i];
        Sb b = sb_new(l->a);
        sb_ch(&b, '_');
        sb_i64(&b, i);
        Str name  = sb_done(&b, l->a);
        Str given = str_of(keywords(at)->schemac_identifier);
        fields[i] = (Field){
            .json     = name,
            .cname    = given.n ? given : name,
            .named    = given.n,
            .doc      = doc_of(at),
            .type     = lower(l, at,
                              path_index(l, path_child(l, path, S("prefixItems")), i),
                              base),
            .required = true,
        };
    }
    number_fields(l, fields, n);

    struct JsSchema *items = o->items;
    Str              tail  = S("items");
    if (!items && o->unevaluatedItems && takes_items(l, o, base)) {
        items = o->unevaluatedItems;
        tail  = S("unevaluatedItems");
    }
    TypeId rest   = NO_TYPE;
    bool   closed = items && items->kind == JS_SCHEMA_BOOLEAN && !items->boolean;
    if (items && !closed) rest = lower(l, items, path_child(l, path, tail), base);

    Type *t      = ir_at(l->ir, id);
    t->kind      = T_TUPLE;
    t->tup.fields = fields;
    t->tup.n     = n;
    t->tup.rest  = rest;
    t->tup.closed = closed;
    t->tup.unique = o->has.uniqueItems && o->uniqueItems;
    t->tup.min_items     = o->has.minItems ? o->minItems : 0;
    t->tup.has_max_items = o->has.maxItems;
    t->tup.max_items     = o->maxItems;
}

static void lower_array(L *l, TypeId id, const struct JsObject *o, Str path, Str base)
{
    if (o->prefixItems.n > 0) {
        lower_tuple(l, id, o, path, base);
        return;
    }

    // With nothing else to evaluate an element, unevaluatedItems is `items`.
    TypeId elem = o->items ? lower(l, o->items, path_child(l, path, S("items")), base)
                : o->unevaluatedItems && takes_items(l, o, base)
                    ? lower(l, o->unevaluatedItems,
                            path_child(l, path, S("unevaluatedItems")), base)
                    : NO_TYPE;
    if (elem == NO_TYPE) { // untyped array: keep the bytes
        elem = ir_add(l->ir, T_RAW);
        ir_at(l->ir, elem)->path = path_child(l, path, S("items"));
        ir_at(l->ir, elem)->uses = 1;
    }
    Type *t          = ir_at(l->ir, id);
    t->kind          = T_ARRAY;
    t->arr.elem      = elem;
    t->arr.min_items = o->has.minItems ? o->minItems : 0;
    t->arr.max_items = o->has.maxItems ? o->maxItems : -1;
    t->arr.unique    = o->has.uniqueItems && o->uniqueItems;
}

// Lower nullable two-branch member unions to a type plus a null bit.
static TypeId without_null(L *l, TypeId id)
{
    // A field holds the branch alone, and an assertion holds against null too.
    const Type *t = ir_at(l->ir, id);
    return t->name.n || t->n_asserts ? NO_TYPE : beside_null(l, id);
}

// Copy before adding assertions to a shared type. Lowered children are
// immutable.
static TypeId copy_type(L *l, TypeId src, Str path)
{
    TypeId id = ir_add(l->ir, T_RAW);
    Type  *t  = ir_at(l->ir, id);
    *t           = *ir_at(l->ir, src);
    t->name      = (Str){0};
    t->is_def    = false;
    t->is_named  = false;
    t->aliases   = nullptr;
    t->n_aliases = 0;
    t->path      = path;
    t->uses      = 1;
    for (const Stored *s = l->stored; s; s = s->prev) {
        if (s->id != src) continue;
        store(l, id, s->o, s->node);
        break;
    }
    return id;
}

static bool vacuous(const struct JsSchema *s)
{
    if (s->kind == JS_SCHEMA_BOOLEAN) return s->boolean;
    const struct JsObject *o = s->object;
    return !constrains(o) && !o->_ref && !o->_dynamicRef && !o->x_kubernetes_int_or_string;
}

// The last unconditional declaration with a layout sets *primary. Validate the
// others separately. If only conditional declarations exist and their layouts
// disagree, keep raw bytes.
static TypeId lower_member(L *l, const Decl *d, int32_t n, Str path,
                           const Decl **primary)
{
    const Decl **use  = New(l->a, const Decl *, n);
    Str         *text = New(l->a, Str, n);
    int32_t      k    = 0;
    bool         cond = true;
    for (int32_t i = 0; i < n; i++) cond &= d[i].conditional;
    for (int32_t i = 0; i < n; i++) {
        if (d[i].conditional != cond) continue;
        Str  t    = encode(l->a, d[i].schema);
        bool seen = false;
        for (int32_t j = 0; j < k; j++)
            seen |= str_eq(text[j], t) && str_eq(use[j]->base, d[i].base);
        if (seen) continue;
        text[k]  = t;
        use[k++] = &d[i];
    }
    if (k > 1 && cond) {
        for (int32_t i = 0; i < k; i++)
            reject_storage(use[i]->schema, "branches that differ keep the member raw",
                           (Str){0});
        *primary = use[0];
        return lower_any(l, path);
    }

    int32_t m = 0;
    for (int32_t i = 0; i < k; i++)
        if (!vacuous(use[i]->schema)) use[m++] = use[i];
    if (!m) use[m++] = use[k - 1];
    int32_t top = m - 1;
    TypeId  lay = lower(l, use[top]->schema, path, use[top]->base);
    while (top && ir_at(l->ir, lay)->kind == T_RAW) {
        top--;
        lay = lower(l, use[top]->schema, path, use[top]->base);
    }
    *primary = use[top];
    for (int32_t i = 0; i < n; i++) {
        const struct JsSchema *s = d[i].schema;
        if (has_storage(keywords(s)) &&
            !str_eq(encode(l->a, s), encode(l->a, use[top]->schema)))
            reject_storage(s, "another declaration of the member lays it out",
                           S("write it beside that one's type"));
    }

    unsigned shape = shape_kinds(l, lay);
    TypeId   f     = NO_TYPE;
    for (int32_t i = 0; i < m; i++) {
        if (i == top || only_type(l, use[i]->schema, use[i]->base, shape, 0)) continue;
        TypeId on = lower_checked(l, use[i]->schema, path, use[i]->base);
        if (f == NO_TYPE) f = copy_type(l, lay, path);
        add_assert(l, f, (Assert){.kind = A_ALL, .on = on});
    }
    return f ? f : lay;
}

// Declare the members that only propertyNames or required names, as the patterns they
// match type them, or else as additionalProperties does.
static void declare_named(L *l, Acc *acc, const Str *names, int32_t n, const Decl *typed,
                          int32_t n_typed, Str path)
{
    for (int32_t i = 0; i < n; i++) {
        Str from = {0};
        if (declares(acc, names[i])) continue;
        for (int32_t k = 0; k < acc->npats; k++) {
            Str pattern = str_of(acc->pat_at[k]);
            if (rx_check(l->a, pattern) || !rx_matches(l->a, pattern, names[i])) continue;
            from = path_child(l, path_child(l, path, S("patternProperties")), pattern);
            acc_put(l->a, acc, names[i], acc->pat_schema[k], acc->pat_base[k], false);
        }
        if (!from.n && n_typed) {
            from = path_child(l, path, S("additionalProperties"));
            for (int32_t k = 0; k < n_typed; k++)
                acc_put(l->a, acc, names[i], typed[k].schema, typed[k].base, false);
        }
        if (from.n) acc->props[acc->nprops - 1].from = from;
    }
}

static bool declares_all(const Acc *acc, const Str *names, int32_t n)
{
    for (int32_t i = 0; i < n; i++)
        if (!declares(acc, names[i])) return false;
    return true;
}

// Whether every key that can occur has a field, which checks all that patterns ask of it.
static bool is_full(Arena *a, const Acc *acc)
{
    if (!acc->nprops) return false;
    for (int32_t k = 0; k < acc->npats; k++) {
        Str pattern = str_of(acc->pat_at[k]);
        if (rx_check(a, pattern)) return false;
        for (int32_t i = 0; i < acc->nprops && !vacuous(acc->pat_schema[k]); i++)
            if (!acc->props[i].from.n && rx_matches(a, pattern, acc->props[i].name))
                return false;
    }

    if (acc->has_max_props && acc->max_props == acc->nreq &&
        declares_all(acc, acc->required, acc->nreq)) return true;
    if (acc->listed && (is_closed(acc) || declares_all(acc, acc->names, acc->nnames)))
        return true;

    Str *has = New(a, Str, acc->nprops);
    for (int32_t i = 0; i < acc->nprops; i++) has[i] = acc->props[i].name;
    if (acc->name_pat.n && rx_only(a, acc->name_pat, has, acc->nprops)) return true;
    if (!is_closed(acc) || !acc->npats) return false;
    for (int32_t k = 0; k < acc->npats; k++)
        if (!rx_only(a, str_of(acc->pat_at[k]), has, acc->nprops)) return false;
    return true;
}

// Whether propertyNames admits every field.
static bool admits_fields(Arena *a, const Acc *acc)
{
    for (int32_t i = 0; i < acc->nprops; i++) {
        Str name = acc->props[i].name;
        if (acc->listed && !among(acc->names, acc->nnames, name)) return false;
        if (acc->name_pat.n && !rx_matches(a, acc->name_pat, name)) return false;
    }
    return !acc->vague;
}

// Whether no value is of type id, as false or {"not": {}} says.
static bool is_never(L *l, TypeId id)
{
    const Type *t = ir_at(l->ir, id);
    for (int32_t i = 0; i < t->n_asserts; i++) {
        const Assert *a = &t->asserts[i];
        if (a->kind == A_NOT ? ir_accepts_any(l->ir, a->on)
                             : a->kind == A_ALL && is_never(l, a->on)) return true;
    }
    return false;
}

static void lower_object(L *l, TypeId id, struct JsSchema *schema, Str path, Str base)
{
    Acc acc = {0};
    collect(l, schema, &acc, 0, base, false);

    bool open_bag = false, closed = is_closed(&acc);
    TypeId extra  = NO_TYPE;

    Decl   *typed   = New(l->a, Decl, acc.nadditional ? acc.nadditional : 1);
    int32_t n_typed = 0;
    for (int32_t i = 0; i < acc.nadditional && !closed; i++)
        if (unevaluated(acc.additional[i].schema) == U_TYPED)
            typed[n_typed++] = acc.additional[i];
    // Only a map can be stored inline.
    if (acc.nprops || acc.nreq || !has_storage(keywords(schema)))
        declare_named(l, &acc, acc.names, acc.nnames, typed, n_typed, path);
    declare_named(l, &acc, acc.required, acc.nreq, typed, n_typed, path);
    if (is_full(l->a, &acc)) {
        closed             = true;
        acc.npats          = 0;
        acc.has_max_props &= acc.max_props < acc.nprops;
        acc.has_min_props &= acc.min_props > acc.nreq;
    }

    Route *routes = New(l->a, Route, acc.npats ? acc.npats : 1);
    for (int32_t i = 0; i < acc.npats; i++) {
        Str pattern = str_of(acc.pat_at[i]);
        routes[i] = (Route){
            .pattern = pattern,
            .type    = lower(l, acc.pat_schema[i],
                             path_child(l, path_child(l, path, S("patternProperties")),
                                        pattern),
                             acc.pat_base[i]),
        };
    }
    if (!closed && n_typed) {
        const Decl *primary;
        extra = lower_member(l, typed, n_typed,
                             path_child(l, path, S("additionalProperties")), &primary);
    }
    open_bag = acc.nadditional && !closed && !n_typed;
    struct JsSchema *up = keywords(schema)->unevaluatedProperties;
    if (up && !acc.nadditional && keywords(schema) == l->node) {
        Walk w = walk_node(l, l->node, base, false);
        if (walk_fixed(&w) && !walk_all(&w)) {
            l->took_props = true;
            switch (closed ? U_CLOSED : unevaluated(up)) {
            case U_OPEN:   open_bag = true; break;
            case U_CLOSED: closed = true;   break;
            case U_TYPED:
                extra = lower(l, up, path_child(l, path, S("unevaluatedProperties")), base);
                break;
            }
        }
    }
    l->took_names = closed && !acc.npats && admits_fields(l->a, &acc);
    bool keep_raw = open_bag || keywords(schema)->x_kubernetes_preserve_unknown_fields;

    // additionalProperties only sees adjacent properties and patterns.
    Str  typed_by = path_child(l, path, S("additionalProperties"));
    bool warned   = false;
    for (int32_t a = 0; a < acc.nadditional && !warned; a++) {
        const struct JsObject *in = acc.additional_in[a];
        if (vacuous(in->additionalProperties)) continue;
        for (int32_t i = 0; i < acc.nprops && !warned; i++) {
            Str  name   = acc.props[i].name;
            bool beside = str_eq(acc.props[i].from, typed_by);
            for (uint32_t k = 0; k < in->properties.n; k++)
                beside |= str_eq(str_of(in->properties.v[k].k), name);
            for (uint32_t k = 0; k < in->patternProperties.n && !beside; k++) {
                Str p  = str_of(in->patternProperties.v[k].k);
                beside = !rx_check(l->a, p) && rx_matches(l->a, p, name);
            }
            if (beside) continue;
            Sb m = diag_msg();
            sb_fmt(&m, "additionalProperties rejects %S, declared only by another "
                       "subschema; schemac admits it, as merging surely means, and "
                       "unevaluatedProperties says so to every validator",
                   name);
            diag_warn(diag_at(name.p), &m, (Str){0});
            warned = true;
        }
    }

    if (acc.nprops == 0 && acc.npats == 0 && extra == NO_TYPE) {
        if (closed) {
            Type *t      = ir_at(l->ir, id);
            t->kind      = T_STRUCT;
            t->st.closed = true;
            set_rules(l, t, &acc);
        } else {
            TypeId rules = NO_TYPE;
            if (constrained(&acc)) {
                rules = ir_add(l->ir, T_STRUCT);
                ir_at(l->ir, rules)->path = path;
                ir_at(l->ir, rules)->uses = 1;
                set_rules(l, ir_at(l->ir, rules), &acc);
            }
            Type *t             = ir_at(l->ir, id);
            t->kind             = T_RAW;
            t->raw.kinds        = TOK_OBJ;
            t->raw.as[K_OBJ]    = rules;
        }
        return;
    }

    if (acc.nprops == 0 && acc.npats == 0 && extra != NO_TYPE && !names_members(&acc)) {
        set_map(ir_at(l->ir, id), extra, &acc);
        return;
    }
    if (acc.nprops == 0 && acc.npats == 1 && extra == NO_TYPE && !keep_raw &&
        !names_members(&acc)) {
        Type *t       = ir_at(l->ir, id);
        set_map(t, routes[0].type, &acc);
        t->map.key    = routes[0].pattern;
        t->map.closed = closed;
        return;
    }

    Field *fields = New(l->a, Field, acc.nprops);
    for (int32_t i = 0; i < acc.nprops; i++) {
        Str         name = acc.props[i].name, at = acc.props[i].from;
        bool        own  = !at.n; // else what the schema calls itself is no member's name
        if (own) at = path_child(l, path_child(l, path, S("properties")), name);
        const Decl *primary;
        struct JsSchema *member  = own ? member_of(&acc.props[i]) : object_schema(l->a, &empty);
        Str              given   = str_of(keywords(member)->schemac_identifier);
        bool             discard = keywords(member)->schemac_discard;

        l->checking += discard;
        TypeId type  = lower_member(l, acc.props[i].decl, acc.props[i].ndecl, at, &primary);
        l->checking -= discard;
        struct JsSchema       *sub = primary->schema;
        const struct JsObject *so  = keywords(sub);
        fields[i] = (Field){
            .json         = name,
            .cname        = given.n ? given : cname_of(l->a, name),
            .named        = given.n,
            .doc          = own ? doc_of(sub) : (Str){0},
            .type         = type,
            .required     = is_required(&acc, name),
            .nullable     = takes_null(l, so, type),
            .deprecated   = so->deprecated,
            .read_only    = so->readOnly,
            .write_only   = so->writeOnly,
            .default_json = (Str){(char *)so->default_.p, so->default_.n},
        };

        TypeId bare = without_null(l, fields[i].type);
        if (bare != NO_TYPE) {
            const Type *folded = ir_at(l->ir, fields[i].type);
            for (int32_t v = 0; v < 2; v++)
                fields[i].boxed |= folded->un.variants[v].boxed;
            fields[i].type     = bare;
            fields[i].nullable = true;
            ir_at(l->ir, bare)->uses++;
        }
        fields[i].boxed |= is_indirect(l, member, fields[i].type);
        fields[i].discard = discard;
        if (fields[i].discard && fields[i].required) {
            Sb m = diag_msg();
            sb_cstr(&m, "a required member must be kept, to be written");
            keyword_die(member, S("schemac-discard"), &m, (Str){0});
        }
        if (keywords(member)->schemac_apply_default) {
            struct Raw v = keywords(member)->default_;
            fields[i].apply_default = true;
            fields[i].default_json  = (Str){(char *)v.p, v.n};

            Defaulted *def = New(l->a, Defaulted, 1);
            *def = (Defaulted){l->defaulted, &fields[i], member, acc.props[i].decl,
                               acc.props[i].ndecl};
            l->defaulted = def;
        }
        fields[i].discard |= is_never(l, fields[i].type) && !fields[i].required &&
                             !fields[i].nullable && !fields[i].apply_default;
    }

    number_fields(l, fields, acc.nprops);

    for (int32_t i = 0, number = 1; i < acc.npats; i++, number++) {
        for (;; number++) {
            Sb b = sb_new(l->a);
            sb_cstr(&b, "pattern");
            if (number > 1) sb_fmt(&b, "_%d", number);
            routes[i].cname = sb_done(&b, l->a);
            bool taken = false;
            for (int32_t k = 0; k < acc.nprops; k++)
                taken |= same_ident(fields[k].cname, routes[i].cname);
            if (!taken) break;
        }
    }

    Type *t = ir_at(l->ir, id);
    t->kind        = T_STRUCT;
    t->st.fields   = fields;
    t->st.n        = acc.nprops;
    t->st.routes   = routes;
    t->st.n_routes = acc.npats;
    t->st.extra    = extra;
    t->st.closed   = closed;
    set_rules(l, t, &acc);
    // Retain open objects verbatim to preserve undeclared members.
    t->st.keep_raw = keep_raw;
}

static void apply_discriminator(L *l, TypeId id, const struct JsObject *parent, Str base)
{
    const struct JsObject_Discriminator *d = &parent->discriminator;
    Type                         *t = ir_at(l->ir, id);

    if (d->kind == JS_OBJECT_DISCRIMINATOR_STRING) {
        t->un.disc_prop = str_of(d->string);
        return;
    }
    if (d->kind != JS_OBJECT_DISCRIMINATOR_OBJECT_DISCRIMINATOR_ALT) return;

    const struct JsObject_Discriminator_Alt *alt = &d->object_discriminator_alt;
    if (alt->propertyName) t->un.disc_prop = str_of(alt->propertyName);

    for (uint32_t i = 0; i < alt->mapping.n; i++) {
        Str    to    = str_of(alt->mapping.v[i].v), mbase;
        bool   named = false;
        for (int32_t v = 0; v < t->un.n; v++) named |= str_eq(t->un.variants[v].schema, to);
        TypeId want = NO_TYPE;
        if (!named) want = *cache_slot(l, refs_find(l->refs, to, base, &mbase));
        bool found = named;
        for (int32_t v = 0; v < t->un.n; v++) found |= t->un.variants[v].type == want;
        if (!found) to = ref_name(to), named = true; // its branch holds more than it
        if (!named && want == NO_TYPE) continue;
        for (int32_t v = 0; v < t->un.n; v++) {
            Variant *var = &t->un.variants[v];
            if (named ? !str_eq(var->schema, to) : var->type != want) continue;
            // Several mapping keys may name one branch.
            Str *vals = New(l->a, Str, var->n_disc + 1);
            for (int32_t k = 0; k < var->n_disc; k++) vals[k] = var->disc_values[k];
            vals[var->n_disc++] = str_of(alt->mapping.v[i].k);
            var->disc_values = vals;
        }
    }
}

// Whether v, a branch of an anyOf that alt gives, is a union that only it holds.
static bool is_nameless(L *l, const struct JsSchema *alt, const Variant *v)
{
    const struct JsObject *k = keywords(alt);
    const Type            *t = ir_at(l->ir, v->type);
    return t->kind == T_UNION && !t->un.one && !t->n_asserts && !v->cname.n && !v->boxed &&
           !k->_ref && !k->_dynamicRef && !k->discriminator.kind;
}

// Whether v can be w's sibling: not where both take objects, which keys would tell apart
// otherwise than now, nor where they would share a name, unless they are the same scalar.
static bool can_join(L *l, const Variant *v, const Variant *w, bool *same)
{
    const Type *t = ir_at(l->ir, v->type), *u = ir_at(l->ir, w->type);
    if (t->kind == T_STRUCT || t->kind == T_MAP || t->kind == T_UNION)
        return !(shape_kinds(l, w->type) & TOK_OBJ);
    if (t->kind != u->kind || t->kind == T_ENUM || t->kind == T_TUPLE || v->schema.n ||
        w->schema.n) return true;
    *same = t->kind <= T_NULL && !t->n_asserts && !u->n_asserts &&
            !memcmp(&t->num, &u->num, sizeof t->num);
    return *same;
}

// Put the branches of each nameless union among vs in its place, if all can join the
// others. Leave out what another already is.
static Variant *splice(L *l, const struct JsSchema *alts, Variant *vs, int32_t *n)
{
    int32_t room = 0, out = 0;
    for (int32_t i = 0; i < *n; i++)
        room += is_nameless(l, &alts[i], &vs[i]) ? ir_at(l->ir, vs[i].type)->un.n : 1;

    Variant *all = New(l->a, Variant, room);
    for (int32_t i = 0; i < *n; i++) {
        const Type *t      = ir_at(l->ir, vs[i].type);
        bool        joined = is_nameless(l, &alts[i], &vs[i]);
        int32_t     start  = out;
        for (int32_t j = 0; joined && j < t->un.n; j++) {
            Variant v    = t->un.variants[j];
            bool    same = false;
            if (ir_at(l->ir, v.type)->kind == T_ENUM) v.cname = (Str){0}; // no longer the string
            for (int32_t k = 0; joined && !same && k < start + *n - i - 1; k++)
                joined = can_join(l, &v, k < start ? &all[k] : &vs[i + 1 + k - start], &same);
            if (!same) all[out++] = v;
        }
        if (joined) continue;
        out        = start;
        all[out++] = vs[i];
    }
    *n = out;
    return all;
}

// Lay out alts, a union in o. Where a branch alone would lose members that o asks for
// beside them, each branch with room for those holds them too.
static void lower_union(L *l, TypeId id, const struct JsObject *o, struct JsSchema *alts,
                        uint32_t n_alts, Str path, Str base)
{
    int32_t  n  = (int32_t)n_alts;
    Variant *vs = New(l->a, Variant, n);
    Acc      mine;
    struct JsSchema *own = left_out(l, o, alts, n_alts, base, &mine);
    bool             all = own;
    for (int32_t i = 0; i < n; i++) {
        struct JsSchema       *s     = &alts[i];
        const struct JsObject *k     = keywords(s);
        Str                    given = str_of(k->schemac_identifier), cname = given;
        Str at = path_index(l, path_child(l, path, S("anyOf")), i);
        Acc theirs = {0};
        if (own) collect(l, s, &theirs, 0, base, false);
        if (own && !is_closed(&theirs) && !has_storage(k) &&
            member_kinds(l, s, base, 0) & TOK_OBJ) {
            if (!given.n) cname = branch_cname(l, k, &theirs, &mine);
            if (cname.n) at = path_child(l, path, cname);
            s = with_own(l, o, own, s);
        } else {
            all = false;
            if (o->type.kind && s->kind == JS_SCHEMA_OBJECT &&
                !array_keywords(k) && !k->prefixItems.v && !lists_strings(l, s, base) &&
                member_kinds(l, s, base, 0) == TOK_ALL) {
                s = with_type(l, k, type_kinds(o));
                unmark(s->object);
            }
        }
        TypeId bt = lower(l, s, at, base);
        if (s != &alts[i]) ir_at(l->ir, bt)->must_name |= k->schemac_indirect;
        vs[i] = (Variant){.cname = cname, .named = given.n, .type = bt,
                          .schema = ref_name(str_of(k->_ref)),
                          .boxed = is_indirect(l, &alts[i], bt),
                          .doc = doc_of(&alts[i])};
    }
    l->took_own = all;
    if (alts == o->anyOf.v && !o->discriminator.kind) vs = splice(l, alts, vs, &n);
    Type *t = ir_at(l->ir, id);
    t->kind        = T_UNION;
    t->un.variants = vs;
    t->un.n        = n;
}

// Lower type arrays to token-discriminated unions.

static bool lower_type_array(L *l, TypeId id, struct JsSchema *node, Str path, Str base)
{
    const struct JsObject *o = node->object;
    Variant        *vs = New(l->a, Variant, o->type.array.n);
    int32_t         n  = 0;
    for (uint32_t i = 0; i < o->type.array.n; i++) {
        Str ty = type_name(o->type.array.v[i]);

        Str    bpath = path_child(l, path, ty);
        TypeId bt    = ir_add(l->ir, T_RAW);
        ir_at(l->ir, bt)->path = bpath;
        ir_at(l->ir, bt)->uses = 1;

        // Lower object and array branches from the current schema node.
        switch (o->type.array.v[i]) {
        case JS_SIMPLE_TYPES_OBJECT:  lower_object(l, bt, node, bpath, base); break;
        case JS_SIMPLE_TYPES_ARRAY:   lower_array(l, bt, o, bpath, base);     break;
        case JS_SIMPLE_TYPES_NULL:    ir_at(l->ir, bt)->kind = T_NULL;        break;
        case JS_SIMPLE_TYPES_STRING:
            ir_at(l->ir, bt)->kind = str_eq(str_of(o->format), S("byte")) ? T_BYTES : T_STR;
            lower_str_bounds(ir_at(l->ir, bt), o);
            break;
        case JS_SIMPLE_TYPES_BOOLEAN: ir_at(l->ir, bt)->kind = T_BOOL;        break;
        case JS_SIMPLE_TYPES_INTEGER:
        case JS_SIMPLE_TYPES_NUMBER: {
            bool is_int = o->type.array.v[i] == JS_SIMPLE_TYPES_INTEGER;
            ir_at(l->ir, bt)->kind     = is_int ? T_INT : T_NUM;
            ir_at(l->ir, bt)->num.repr = num_repr_of(o, is_int);
            lower_num_bounds(l->a, ir_at(l->ir, bt), o);
            break;
        }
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
        t->is_named = keep.is_named;
        t->at       = keep.at;
        t->name     = keep.name;
        t->doc      = keep.doc;
        t->aliases  = keep.aliases;
        t->n_aliases = keep.n_aliases;
        return type_kinds(o) & TOK_OBJ;
    }
    Type *t        = ir_at(l->ir, id);
    t->kind        = T_UNION;
    t->un.variants = vs;
    t->un.n        = n;
    return type_kinds(o) & TOK_OBJ;
}

// The schema node refers to, if it refers to one, or null. *base becomes the base
// URI that schema resolves against.
static struct JsSchema *one_ref(L *l, struct JsSchema *node, Str *base, Str *ref)
{
    const struct JsObject *o   = keywords(node);
    bool                   dyn = o->_dynamicRef;
    *ref = str_of(dyn ? o->_dynamicRef : o->_ref);
    if (!ref->n || (dyn && o->_ref)) return nullptr;

    Str              at     = *base;
    struct JsSchema *target = follow(l, o, dyn, &at);
    if (target == node) return nullptr; // a self reference cannot be followed
    *base = at;
    return target;
}

enum { MAX_NEST = 2000 };

[[noreturn]] static void endless_ref(const struct JsObject *o)
{
    Str ref = str_of(o->_ref ? o->_ref : o->_dynamicRef);
    if (!ref.n) die("schemas nested more than %d deep", MAX_NEST);
    Sb m = diag_msg();
    sb_fmt(&m, "$ref %S leads back to itself, or over %d deep", ref, MAX_NEST);
    diag_die(diag_at(ref.p), &m, (Str){0});
}

static unsigned literal_kind(struct Raw v)
{
    switch (*v.p) {
    case '{':           return TOK_OBJ;
    case '[':           return TOK_ARR;
    case '"':           return TOK_STR;
    case 't': case 'f': return TOK_BOOL;
    case 'n':           return TOK_NULL;
    default:            return TOK_NUM;
    }
}

// The enum that a union of literals spells out, or null. *docs gets what the branches
// say of each value, if they say anything.
static struct JsSchema *as_enum(L *l, const struct JsObject *o, Str base, Str **docs)
{
    static const struct Raw null = {"null", 4};
    bool             one  = !o->anyOf.v;
    struct JsSchema *alts = one ? o->oneOf.v : o->anyOf.v;
    uint32_t         n    = one ? o->oneOf.n : o->anyOf.n, room = 1, kept = 0;
    if (!n || (!one && o->oneOf.v) || o->const_.p || o->enum_.v || describes_object(o))
        return nullptr;
    for (uint32_t i = 0; i < n; i++) room += 1 + keywords(&alts[i])->enum_.n;

    struct Raw *all  = New(l->a, struct Raw, room);
    Str        *says = New(l->a, Str, room);
    bool        told = false;
    unsigned    may  = type_kinds(o) | (o->nullable ? TOK_NULL : 0), kinds = 0;
    for (uint32_t i = 0; i < n; i++) {
        const struct JsObject *b    = keywords(&alts[i]);
        struct JsObject        rest = *b;
        rest.const_ = (struct Raw){0};
        CLEAR(rest.enum_);
        CLEAR(rest.type);
        if (constrains(&rest) || b->_ref || b->_dynamicRef || has_storage(b) || is_marked(b))
            return nullptr;

        const struct Raw *v   = b->const_.p ? &b->const_ : b->enum_.v;
        uint32_t          m   = b->const_.p ? 1 : b->enum_.n;
        Str               doc = str_of(b->description ? b->description : b->title);
        if (!v && type_kinds(b) == TOK_NULL) v = &null, m = 1;
        if (!m) return nullptr;
        for (uint32_t k = 0; k < m; k++) {
            unsigned kind = literal_kind(v[k]);
            Wide     w;
            if (kind & (TOK_OBJ | TOK_ARR) || !admits(l, &alts[i], base, v[k], 0) ||
                (kind == TOK_STR && tells_nul(unquote(l->a, v[k]))) ||
                (kind == TOK_NUM && whole(v[k], &w) && (w > 1ll << 53 || w < -(1ll << 53))))
                return nullptr;
            bool seen = kind & kinds & TOK_NULL;
            for (uint32_t j = 0; j < kept; j++) seen |= same_scalar(l->a, all[j], v[k]);
            if (seen && one) return nullptr;
            if (seen || !(kind & may)) continue;
            kinds |= kind;
            if (kind == TOK_NULL) continue;
            told        |= doc.n;
            says[kept]   = doc;
            all[kept++]  = v[k];
            doc          = (Str){0};
        }
    }
    unsigned some = kinds & ~(unsigned)TOK_NULL;
    if (some != TOK_STR && some != TOK_NUM && some != TOK_BOOL) return nullptr;
    if (kinds & TOK_NULL) all[kept++] = null; // last, so that says lines up without it

    struct JsSchema *s = object_schema(l->a, o);
    if (one) CLEAR(s->object->oneOf);
    else     CLEAR(s->object->anyOf);
    s->object->enum_.v = all;
    s->object->enum_.n = kept;
    if (told) *docs = says;
    return s;
}

// Beside a type, make one branch of those that only constrain it, after the others. Leave
// a union that tells them apart by type.
static struct JsSchema *pool(L *l, struct JsSchema *node, Str base)
{
    const struct JsObject *o    = node->object;
    bool                   one  = !o->anyOf.v;
    struct JsSchema       *alts = one ? o->oneOf.v : o->anyOf.v;
    uint32_t               n    = one ? o->oneOf.n : o->anyOf.n, n_all = 0, n_rest = 0;
    if (!o->type.kind || type_kinds(o) & TOK_OBJ || o->const_.p || o->enum_.v ||
        (!one && o->oneOf.v) || !lays_out(l, node, alts, n, base)) return node;

    struct JsSchema *all  = New(l->a, struct JsSchema, n);
    struct JsSchema *rest = New(l->a, struct JsSchema, n);
    unsigned         seen = 0;
    bool             vague = false;
    for (uint32_t i = 0; i < n; i++) {
        bool     lists = lists_strings(l, &alts[i], base);
        unsigned kinds = lists ? TOK_STR : member_kinds(l, &alts[i], base, 0);
        if (lists || adds(l, node, base, &alts[i], base, 0)) all[n_all++]   = alts[i];
        else                                                 rest[n_rest++] = alts[i];
        vague |= kinds == TOK_ALL || kinds & seen;
        seen  |= kinds;
    }
    if (!n_rest || !vague) return node;

    struct JsSchema *s    = object_schema(l->a, o);
    struct JsObject *to   = s->object, *any = New(l->a, struct JsObject, 1);
    if (n_rest > 1 && one) { // how many of them match, only the whole oneOf can tell
        struct JsSchema *also = New(l->a, struct JsSchema, o->allOf.n + 1);
        for (uint32_t i = 0; i < o->allOf.n; i++) also[i] = o->allOf.v[i];
        also[to->allOf.n++] = *object_schema(l->a, &(struct JsObject){.oneOf = o->oneOf});
        to->allOf.v         = also;
        CLEAR(to->oneOf);
        one = false;
    } else if (n_rest > 1) {
        any->anyOf.v = rest;
        any->anyOf.n = n_rest;
    }
    all[n_all++] = n_rest == 1 ? *rest
                               : (struct JsSchema){.kind = JS_SCHEMA_OBJECT, .object = any};
    if (one) to->oneOf.v = all, to->oneOf.n = n_all;
    else     to->anyOf.v = all, to->anyOf.n = n_all;
    return s;
}

static TypeId lower_type(L *l, struct JsSchema *node, Str path, Str base)
{
    if (node->kind == JS_SCHEMA_BOOLEAN) {
        TypeId id = lower_any(l, path);
        if (!node->boolean)
            add_assert(l, id, (Assert){.kind = A_NOT, .on = lower_any(l, path)});
        return id;
    }
    const struct JsObject *o = node->object;

    // An $id here rebases every reference below it.
    base = refs_base(l->refs, o, base);

    TypeId *slot = cache_slot(l, node);
    if (*slot != NO_TYPE) return used(l, *slot, path);

    // Follow lone references to preserve target identity, names and cycle membership.
    Str ref, inner = base;
    if (!constrains(o)) {
        struct JsSchema *target = one_ref(l, node, &inner, &ref);
        if (target) return *slot = used(l, lower(l, target, ref, inner), ref);
        if (ref.n && !(o->_ref && o->_dynamicRef)) endless_ref(o);
    }

    // Deduplicate using schema re-encoding in declaration order, independent of input
    // key order.
    Str canonical = type_text(l, node, base);
    TypeId existing = ir_lookup(l->ir, canonical);
    if (existing != NO_TYPE) {
        *slot = existing;
        return used(l, existing, path);
    }

    // Placeholder first: a $ref that cycles back finds this id and stops.
    TypeId id = ir_add(l->ir, T_RAW);
    *slot     = id;
    ir_intern(l->ir, canonical, id);
    {
        Type *t = ir_at(l->ir, id);
        t->path = path;
        t->doc        = doc_of(node);
        t->uses       = !l->checking;
        if (o->schemac_identifier && !is_member(l, node)) {
            t->is_named = true;
            t->name     = str_cat(l->a, l->ir->prefix, str_of(o->schemac_identifier));
            t->at       = o->schemac_identifier;
        }
    }

    Str             *docs = nullptr;
    struct JsSchema *flat = as_enum(l, o, base, &docs);
    node = flat ? flat : pool(l, node, base);
    o    = node->object;

    const struct JsObject *outer = l->node;
    bool                   props = l->took_props, items = l->took_items;
    bool                   names = l->took_names, own = l->took_own;
    l->node       = o;
    l->took_props = l->took_items = l->took_names = l->took_own = false;
    bool merged   = lower_shape(l, id, node, path, base);
    if (merged) keep_hidden(l, id, node, base);
    if (docs) {
        Type *t = ir_at(l->ir, id);
        if (t->kind == T_UNION) t = ir_at(l->ir, t->un.variants[0].type);
        if (t->kind == T_ENUM) t->en.docs = docs;
    }
    if (!l->took_own) {
        lower_beside(l, id, node, path, base);
        lower_members(l, id, node, path, base, merged);
        lower_asserts(l, id, o, path, base);
    }
    lower_unevaluated(l, id, o, path, base);
    l->took_own   = own;
    l->node       = outer;
    l->took_props = props;
    l->took_items = items;
    l->took_names = names;
    return id;
}

static bool lower_shape(L *l, TypeId id, struct JsSchema *node, Str path, Str base)
{
    const struct JsObject *o = node->object;

    // Handle Kubernetes shape extensions.
    if (o->x_kubernetes_int_or_string) {
        Variant *vs = New(l->a, Variant, 2);
        TypeId   si = ir_add(l->ir, T_STR);
        TypeId   ii = ir_add(l->ir, T_INT);
        ir_at(l->ir, si)->path = path;  ir_at(l->ir, si)->uses = 1;
        ir_at(l->ir, ii)->path = path;  ir_at(l->ir, ii)->uses = 1;
        ir_at(l->ir, ii)->num.repr = NUM_I64;
        lower_num_bounds(l->a, ir_at(l->ir, ii), &empty);
        vs[0] = (Variant){.type = si, .cname = S("string")};
        vs[1] = (Variant){.type = ii, .cname = S("integer")};
        Type *t        = ir_at(l->ir, id);
        t->kind        = T_UNION;
        t->un.variants = vs;
        t->un.n        = 2;
        return false;
    }

    if (o->const_.p) {
        Type *t = ir_at(l->ir, id);
        switch (o->const_.p[0]) {
        case '"':
            // Lower const strings to single-member enums for discriminator support.
            t->kind         = T_ENUM;
            t->en.n         = 1;
            t->en.values    = New(l->a, Str, 1);
            t->en.names     = New(l->a, Str, 1);
            t->en.values[0] = unquote(l->a, o->const_);
            t->en.names[0]  = enum_member_name(l->a, t->en.values[0]);
            tell_nuls(l, id, &o->const_, 1, path);
            return false;
        case 't':
        case 'f':
            t->kind         = T_BOOL;
            t->boo.has_only = true;
            t->boo.only     = o->const_.p[0] == 't';
            return false;
        case 'n':
            t->kind = T_NULL;
            return false;
        case '{':
        case '[':
            t->kind = T_RAW;
            allow(l, t, &o->const_, 1);
            return false;
        default: {
            bool   is_int;
            double v       = const_num(o->const_, &is_int);
            is_int |= whole(o->const_, &t->num.lo) && type_is(o, JS_SIMPLE_TYPES_INTEGER);
            t->kind        = is_int ? T_INT : T_NUM;
            t->num.repr    = num_repr_of(o, is_int);
            t->num.has_min = t->num.has_max = true;
            t->num.min = t->num.max = v;
            t->num.hi = t->num.lo;
            return false;
        }
        }
    }
    if (o->enum_.n > 0 && all_strings(o)) {
        lower_enum(l, ir_at(l->ir, id), o);
        tell_nuls(l, id, o->enum_.v, o->enum_.n, path);
        return false;
    }
    if (all_numbers(o)) {
        Type *t    = ir_at(l->ir, id);
        bool  ints = true;
        t->num.n_allowed = (int32_t)o->enum_.n;
        t->num.allowed   = New(l->a, double, o->enum_.n);
        t->num.ints      = New(l->a, Wide, o->enum_.n);
        for (uint32_t i = 0; i < o->enum_.n; i++) {
            bool is_int;
            t->num.allowed[i] = const_num(o->enum_.v[i], &is_int);
            ints &= is_int;
            Wide v;
            if (whole(o->enum_.v[i], &v)) t->num.ints[t->num.n_ints++] = v;
        }
        // A type declared alongside the enum still governs the width.
        bool is_int = !type_is(o, JS_SIMPLE_TYPES_NUMBER) &&
                      (type_is(o, JS_SIMPLE_TYPES_INTEGER) ? t->num.n_ints > 0 : ints);
        t->kind     = is_int ? T_INT : T_NUM;
        t->num.repr = num_repr_of(o, is_int);
        lower_num_bounds(l->a, t, o);
        return false;
    }
    if (all_bools(o)) {
        bool saw[2] = {false, false};
        for (uint32_t i = 0; i < o->enum_.n; i++) saw[o->enum_.v[i].p[0] == 't'] = true;
        Type *t         = ir_at(l->ir, id);
        t->kind         = T_BOOL;
        t->boo.has_only = saw[0] != saw[1];
        t->boo.only     = saw[1];
        return false;
    }
    uint32_t nulls = 0;
    for (uint32_t i = 0; i < o->enum_.n; i++) nulls += o->enum_.v[i].p[0] == 'n';
    if (nulls && nulls < o->enum_.n) {
        struct JsSchema *rest = object_schema(l->a, o);
        struct JsObject *some = rest->object;
        some->enum_.v = New(l->a, struct Raw, o->enum_.n);
        some->enum_.n = 0;
        for (uint32_t i = 0; i < o->enum_.n; i++)
            if (o->enum_.v[i].p[0] != 'n') some->enum_.v[some->enum_.n++] = o->enum_.v[i];
        if (all_strings(some) || all_numbers(some) || all_bools(some)) {
            Variant *vs = New(l->a, Variant, 2);
            TypeId   en = lower_any(l, path);
            TypeId   nu = lower_any(l, path_child(l, path, S("null")));
            lower_shape(l, en, rest, path, base);
            ir_at(l->ir, nu)->kind = T_NULL;
            vs[0] = (Variant){.type = en, .cname = all_strings(some) ? S("string") : S("")};
            vs[1] = (Variant){.type = nu, .cname = S("null")};
            Type *t        = ir_at(l->ir, id);
            t->kind        = T_UNION;
            t->un.variants = vs;
            t->un.n        = 2;
            return false;
        }
    }
    if (nulls && nulls == o->enum_.n) {
        ir_at(l->ir, id)->kind = T_NULL;
        return false;
    }
    // A mixed enum has no common C type: keep the bytes and test membership.
    if (o->enum_.n > 0) {
        Type *t = ir_at(l->ir, id);
        t->kind = T_RAW;
        allow(l, t, o->enum_.v, o->enum_.n);
        return false;
    }
    if (lays_out(l, node, o->anyOf.v, o->anyOf.n, base)) {
        lower_union(l, id, o, o->anyOf.v, o->anyOf.n, path, base);
        apply_discriminator(l, id, o, base);
        return false;
    }
    if (lays_out(l, node, o->oneOf.v, o->oneOf.n, base)) {
        lower_union(l, id, o, o->oneOf.v, o->oneOf.n, path, base);
        ir_at(l->ir, id)->un.one = true;
        apply_discriminator(l, id, o, base);
        return false;
    }

    if (!o->type.kind && !describes_object(o) && (o->allOf.v || o->_ref || o->_dynamicRef)) {
        unsigned kinds = member_kinds(l, node, base, 0);
        if (kinds && kinds != TOK_ALL) {
            node    = with_type(l, o, kinds);
            l->node = o = node->object;
        }
    }

    if (o->type.kind == JS_OBJECT_TYPE_ARRAY) {
        return lower_type_array(l, id, node, path, base);
    }
    if (describes_object(o)) {
        lower_object(l, id, node, path, base);
        return true;
    }

    if (type_is(o, JS_SIMPLE_TYPES_ARRAY) || o->prefixItems.v ||
        (!o->type.kind && array_keywords(o))) {
        lower_array(l, id, o, path, base);
        return false;
    }

    Type *t = ir_at(l->ir, id);
    if (type_is(o, JS_SIMPLE_TYPES_STRING)) {
        t->kind = str_eq(str_of(o->format), S("byte")) ? T_BYTES : T_STR;
        lower_str_bounds(t, o);
        return false;
    }
    if (type_is(o, JS_SIMPLE_TYPES_INTEGER) ||
        type_is(o, JS_SIMPLE_TYPES_NUMBER)) {
        bool is_int = type_is(o, JS_SIMPLE_TYPES_INTEGER);
        t->kind     = is_int ? T_INT : T_NUM;
        t->num.repr = num_repr_of(o, is_int);
        lower_num_bounds(l->a, t, o);
        return false;
    }
    if (type_is(o, JS_SIMPLE_TYPES_BOOLEAN)) {
        t->kind = T_BOOL;
        return false;
    }
    if (type_is(o, JS_SIMPLE_TYPES_NULL)) {
        t->kind = T_NULL;
        return false;
    }

    // Without a layout, keep raw bytes and dispatch constraints by JSON kind.
    t->kind = T_RAW;
    if (string_keywords(o)) {
        TypeId k = lower_kind(l, o, JS_SIMPLE_TYPES_STRING, path, base);
        ir_at(l->ir, id)->raw.as[K_STR] = k;
    }
    if (number_keywords(o)) {
        TypeId k = lower_kind(l, o, JS_SIMPLE_TYPES_NUMBER, path, base);
        ir_at(l->ir, id)->raw.as[K_NUM] = k;
    }
    return false;
}

// Whether what stands beside a reference leaves the layout to the schema it names.
static bool layout_referenced(L *l, struct JsSchema *node, Str base)
{
    const struct JsObject *o = keywords(node);
    if (!constrains(o) || o->const_.p || o->enum_.n || o->anyOf.v || o->oneOf.v ||
        (o->allOf.v && merges_object(l, node, base)) ||
        o->properties.v || o->additionalProperties || o->patternProperties.v)
        return false;

    bool elements = o->items || o->prefixItems.v;
    for (int hops = 0; hops < MAX_HOPS; hops++) {
        Str ref;
        base = refs_base(l->refs, keywords(node), base);
        if (!(node = one_ref(l, node, &base, &ref))) return false;
        const struct JsObject *t = keywords(node);
        if (entangled(t, o)) return false;
        if (has_storage(t)) return true;
        if (merges_object(l, node, base)) return false;
        if (t->items || t->prefixItems.v) elements = false;
        if (t->type.kind || t->const_.p || t->enum_.n || t->allOf.v || t->anyOf.v ||
            t->oneOf.v || t->prefixItems.v || array_keywords(t))
            return !elements;
    }
    return false;
}

// Write the reference among allOf that lays the value out beside the others.
static struct JsSchema *lift_ref(L *l, struct JsSchema *node, Str base)
{
    const struct JsObject *o = keywords(node);
    if (!o->allOf.n || o->_ref || o->_dynamicRef || o->items || o->prefixItems.v ||
        merges_object(l, node, base))
        return node;

    base = refs_base(l->refs, o, base);
    uint32_t pick = o->allOf.n;
    bool     rich = false;
    for (uint32_t i = 0; i < o->allOf.n && !rich; i++) {
        struct JsSchema *m = &o->allOf.v[i], *t = m;
        reject_branch_storage(m);
        if (constrains(keywords(m)) || keywords(m)->_id) continue;
        Str at = base, ref;
        for (int hops = 0; hops < MAX_HOPS && (m = one_ref(l, t, &at, &ref)); hops++) t = m;
        const struct JsObject *k = keywords(t);
        if (!constrains(k)) continue;
        rich = k->items || k->prefixItems.v || k->const_.p || k->enum_.n || k->anyOf.v ||
               k->oneOf.v || k->format;
        if (rich || pick == o->allOf.n) pick = i;
    }
    if (pick == o->allOf.n) return node;

    struct JsSchema *lifted = object_schema(l->a, o);
    struct JsObject *to     = lifted->object;
    to->_ref        = keywords(&o->allOf.v[pick])->_ref;
    to->_dynamicRef = keywords(&o->allOf.v[pick])->_dynamicRef;
    to->allOf.v     = --to->allOf.n ? New(l->a, struct JsSchema, to->allOf.n) : nullptr;
    for (uint32_t i = 0, n = 0; i < o->allOf.n; i++)
        if (i != pick) to->allOf.v[n++] = o->allOf.v[i];
    return lifted;
}

// The schema that node merely wraps, or node.
static struct JsSchema *unwrap(L *l, struct JsSchema *node, Str base)
{
    const struct JsObject *o = keywords(node);
    if (o->allOf.n + o->anyOf.n + o->oneOf.n != 1) return node;
    struct JsSchema *in   = o->allOf.n ? o->allOf.v : o->anyOf.n ? o->anyOf.v : o->oneOf.v;
    struct JsObject  rest = *o;
    CLEAR(rest.allOf);
    CLEAR(rest.anyOf);
    CLEAR(rest.oneOf);
    CLEAR(rest.type);
    unsigned kinds = o->type.kind ? member_kinds(l, in, base, 0) : TOK_ALL;
    if (constrains(&rest) || o->_ref || o->_dynamicRef || o->_id || o->nullable || o->format ||
        o->discriminator.kind || o->x_kubernetes_int_or_string ||
        o->x_kubernetes_preserve_unknown_fields || has_storage(o) || is_marked(o) ||
        is_marked(keywords(in)) ||
        kinds & ~type_kinds(o) || type_kinds(o) & ~kinds & TOK_FRAC)
        return node;
    if (o->allOf.n) reject_branch_storage(in);
    return in;
}

// Lay out a use of a reference as a copy of what it names, with the storage keywords
// and constraints beside it.
static TypeId lower(L *l, struct JsSchema *node, Str path, Str base)
{
    struct JsSchema *plain = unwrap(l, node, base);
    if (plain == node) plain = lift_ref(l, node, base);
    if (plain != node) {
        TypeId *slot = cache_slot(l, node);
        return *slot != NO_TYPE ? used(l, *slot, path) : (*slot = lower(l, plain, path, base));
    }

    const struct JsObject *use  = keywords(node);
    bool                   told = has_storage(use);
    if (!told && !layout_referenced(l, node, base)) {
        if (l->depth == MAX_NEST) endless_ref(use);
        l->depth++;
        TypeId id = lower_type(l, node, path, base);
        l->depth--;
        return id;
    }

    TypeId *slot = cache_slot(l, node);
    if (*slot != NO_TYPE) return used(l, *slot, path);

    if (use->has.schemac_inline && !use->schemac_inline &&
        use->has.schemac_inline_size) {
        Sb m = diag_msg();
        sb_cstr(&m, "false, though schemac-inline-size implies it");
        keyword_die(node, S("schemac-inline"), &m, (Str){0});
    }

    struct JsSchema *shape = node, *target, *rest = New(l->a, struct JsSchema, MAX_HOPS);
    uint32_t         n_rest = 0;
    Str              ref;
    TypeId           like = NO_TYPE;
    for (int hops = 0; !shape->object->properties.v; hops++) {
        const struct JsObject *by = shape->object;
        if (by->allOf.v && merges_object(l, shape, base)) break;
        base   = refs_base(l->refs, by, base);
        Str at = base;
        if (!(target = one_ref(l, shape, &base, &ref))) break;
        if (hops == MAX_HOPS) die("references nested too deep");
        // The target first, so that what is inside it is named after it.
        TypeId named = lower(l, target, ref, base);
        if (!hops) like = named;
        if (!has_storage(use)) node = target, use = keywords(target);
        struct JsSchema *copy = object_schema(l->a, keywords(target)), *beside;
        set_storage(copy->object, use);
        unmark(copy->object);
        if (entangled(copy->object, by)) {
            beside = object_schema(l->a, by);
            set_storage(beside->object, &empty);
            unmark(beside->object);
        } else {
            beside = tighten(l->a, copy->object, by, told || !has_storage(use));
        }
        if (constrains(beside->object)) {
            beside->object->_id = refs_id(l->refs, at);
            rest[n_rest++]      = *beside;
        }
        shape = copy;
    }
    if (n_rest) {
        struct JsObject *o = shape->object;
        for (uint32_t i = 0; i < o->allOf.n; i++) {
            if (n_rest == MAX_HOPS) die("references nested too deep");
            rest[n_rest++] = o->allOf.v[i];
        }
        o->allOf.v = rest;
        o->allOf.n = n_rest;
    }

    TypeId id = lower_type(l, shape, path, base);
    *slot     = id;
    if (like < id) ir_at(l->ir, id)->like = like;
    if (use->schemac_inline || use->has.schemac_inline_size) store(l, id, shape->object, node);
    return id;
}

// --- entry -------------------------------------------------------------------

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
    if (ir_reserved(bare)) bare = str_cat(a, bare, S("_"));
    return str_cat(a, prefix, bare);
}

void schema_lower(Ir *ir, struct JsSchema *root, Str base, Refs *refs)
{
    Arena *a = ir->a;
    L l = {
        .ir      = ir,
        .a       = a,
        .refs    = refs,
        .cache   = New(a, Cached *, CACHE_SLOTS),
    };
    const struct JsObject *o = keywords(root);
    check_marked(&l);

    for (int pass = 0; pass < 2; pass++) {
        // js.h names these identical pairs separately.
        struct JsPropertiesEntry *defs = pass
            ? (struct JsPropertiesEntry *)o->definitions.v
            : (struct JsPropertiesEntry *)o->_defs.v;
        uint32_t n = pass ? o->definitions.n : o->_defs.n;
        for (uint32_t i = 0; i < n; i++) {
            Str   name = str_of(defs[i].k);
            Str   path = str_cat(a, pass ? S("#/definitions/") : S("#/$defs/"), name);
            TypeId id  = lower(&l, &defs[i].v, path, base);
            Type  *t   = ir_at(ir, id);
            t->is_def  = true;

            Str given = str_of(keywords(&defs[i].v)->schemac_identifier);
            Str cname = given.n ? str_cat(a, ir->prefix, given)
                                : def_cname(a, ir->prefix, name);
            if (t->name.n == 0) {
                t->name = cname;
                t->at   = name.p;
            } else if (!str_eq(t->name, cname)) {
                if (str_eq(path, t->path)) {
                    ir_add_alias(ir, id, t->name, t->at);
                    t->name = cname;
                    t->at   = name.p;
                } else {
                    ir_add_alias(ir, id, cname, name.p);
                }
            }
        }
    }

    TypeId id = lower(&l, root, S("#"), base);
    Type  *t  = ir_at(ir, id);
    if (t->kind != T_RAW || o->type.kind) {
        t->is_def = true;
        if (o->schemac_identifier && t->name.n == 0) {
            t->name = str_cat(a, ir->prefix, str_of(o->schemac_identifier));
            t->at   = o->schemac_identifier;
        }
        if (t->name.n == 0) {
            Str leaf = str_stem(base);
            t->name = leaf.n ? def_cname(a, ir->prefix, leaf)
                             : str_cat(a, ir->prefix, S("Root"));
        }
    }

    for (const Stored *s = l.stored; s; s = s->prev) size_inline(&l, s);
    check_defaulted(&l);

    ir_mark_cycles(ir);
    ir_assign_names(ir);
    check_pointed(&l);
    ir_plan_dispatch(ir);
}
