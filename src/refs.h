// Resolve IDs, anchors and references across loaded documents.
#ifndef SCHEMAC_REFS_H
#define SCHEMAC_REFS_H

#include "base.h"
#include "js.h"

// Convert decoder strings to slices; null keywords become empty slices.
static inline Str str_of(const char *s) { return s ? str_from(s) : (Str){0}; }

typedef struct {
    Str              uri;  // absolute, with any fragment
    struct JsSchema *node;
} Target;

typedef struct {
    Arena  *a;

    Target *ids; // $id and $anchor, by absolute URI
    int32_t n_ids, cap_ids;

    // Store dynamic anchors outermost first. Generation resolves dynamic references to
    // the outermost matching anchor, making meta-schema #meta recursive to the root.
    Target *dynamic;
    int32_t n_dynamic, cap_dynamic;
} Refs;

Refs  refs_new  (Arena *a, int32_t cap);

// Index IDs and anchors with their active base URI, visiting only schema positions.
void  refs_index (Refs *r, struct JsSchema *root, Str base);

// RFC 3986 section 5: resolve `ref` against `base`.
Str   uri_resolve (Arena *a, Str base, Str ref);

// Resolve a reference to its node and base URI; fail with the reference text on error.
struct JsSchema *refs_find (Refs *r, Str ref, Str base, Str *base_out);

// Resolves a $dynamicRef, which must be a bare "#name".
struct JsSchema *refs_find_dynamic (Refs *r, Str ref, Str *base_out);

#endif
