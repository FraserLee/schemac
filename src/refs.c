#include "refs.h"

#include "diag.h"

#include <assert.h>
#include <string.h>

static const char dialect[] = {
#embed "dialect/schemac-dialect.json"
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

const char *refs_id(Refs *r, Str uri)
{
    char *id = str_cat(r->a, uri, S("")).p;
    rebase(r, id, uri);
    return id;
}

Str refs_base(Refs *r, const struct JsObject *o, Str base)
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

static void index_node(Refs *r, struct JsSchema *node, Str base, Str in)
{
    if (node->kind != JS_SCHEMA_OBJECT) return;
    struct JsObject *o = node->object;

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

struct JsSchema *refs_find(Refs *r, Str ref, Str base, Str *base_out)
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

struct JsSchema *refs_find_dynamic(Refs *r, Str ref, Str *base_out)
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

const char *refs_keyword(const char *text, struct JsSchema *root,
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

void refs_bounds(Arena *a, const char *text, struct JsSchema *root)
{
    walk_text(text, root, see_bounds, a);
}
