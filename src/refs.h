// Resolve IDs, anchors and references across loaded documents.
#ifndef SCHEMAC_REFS_H
#define SCHEMAC_REFS_H

#include "base.h"
#include "js.h"

// Map null keywords to empty slices.
static inline Str str_of(const char *s) { return s ? str_from(s) : (Str){0}; }

typedef struct {
    Str              uri;  // absolute, with any fragment
    struct JsSchema *node;
    Str              base; // for the references in node
} Target;

// A schema with member keywords.
typedef struct Marked Marked;
struct Marked {
    Marked                *prev;
    const struct JsSchema *node;
    Str                    in; // parent keyword; empty at the root
};

static inline bool is_marked(const struct JsObject *o)
{
    return o->schemac_identifier || o->has.schemac_indirect ||
           o->has.schemac_apply_default || o->has.schemac_discard;
}

typedef struct {
    Arena  *a;

    Marked *marked;

    Target *ids; // $id and $anchor, by absolute URI
    int32_t n_ids, cap_ids;

    // Outermost anchor first so #meta resolves to the root schema.
    Target *dynamic;
    int32_t n_dynamic, cap_dynamic;

    struct Rebase *bases;
} Refs;

Refs  refs_new  (Arena *a, int32_t cap);

// Index IDs and anchors with their active base URI, visiting only schema positions.
void  refs_index (Refs *r, struct JsSchema *root, Str base);

// The base URI inside o. Each $id resolves once, against the first base given.
Str   refs_base (Refs *r, const struct JsObject *o, Str base);

// An $id that refs_base takes to mean uri.
const char *refs_id (Refs *r, Str uri);

// RFC 3986 section 5: resolve `ref` against `base`.
Str   uri_resolve (Arena *a, Str base, Str ref);

// Resolve a reference to its node and base URI; fail with the reference text on error.
struct JsSchema *refs_find (Refs *r, Str ref, Str base, Str *base_out);

// $dynamicRef must be a bare "#name".
struct JsSchema *refs_find_dynamic (Refs *r, Str ref, Str *base_out);

// Where text, the source root was decoded from, spells keyword key of a schema below
// root: for keywords whose decoded values point at no text. Null if it does not.
const char *refs_keyword (const char *text, struct JsSchema *root,
                          const struct JsSchema *node, Str key);

// Keep the text of each numeric bound below root, which a double can round, among the
// unknown keywords: maximum's as "=maximum".
void refs_bounds (Arena *a, const char *text, struct JsSchema *root);

#endif
