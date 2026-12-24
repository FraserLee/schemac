// Reference resolution: $id, $anchor, $dynamicAnchor, $ref, $dynamicRef,
// across however many documents were loaded.
#ifndef SCHEMAC_REFS_H
#define SCHEMAC_REFS_H

#include "base.h"
#include "js.h"

// The schema reader hands back NUL-terminated strings into the document buffer;
// the generator works in slices. A keyword that was absent is a null pointer,
// and reads here as the empty slice.
static inline Str str_of(const char *s) { return s ? str_from(s) : (Str){0}; }

typedef struct {
    Str       uri; // absolute, with any fragment
    struct JsSchema *node;
} Target;

typedef struct {
    Arena  *a;

    Target *ids; // $id and $anchor, by absolute URI
    int32_t n_ids, cap_ids;

    // $dynamicAnchor, outermost first. Dynamic scope is a validation-time
    // notion and a generator has no validation to be in the middle of, so a
    // $dynamicRef resolves to the outermost anchor of that name. For the
    // 2020-12 meta-schema that makes "#meta" the root schema, which is the
    // recursion the types need.
    Target *dynamic;
    int32_t n_dynamic, cap_dynamic;
} Refs;

Refs  refs_new  (Arena *a, int32_t cap);

// Walks a document recording every $id, $anchor and $dynamicAnchor against the
// base URI in force where it appears. Only genuine schema positions are
// visited, so an $id string sitting inside an `enum` array is not an $id.
void  refs_index (Refs *r, struct JsSchema *root, Str base);

// RFC 3986 section 5: resolve `ref` against `base`.
Str   uri_resolve (Arena *a, Str base, Str ref);

// Resolves a $ref, returning the node and the base URI in force there. Dies
// with the reference text if it cannot be resolved.
struct JsSchema *refs_find (Refs *r, Str ref, Str base, Str *base_out);

// Resolves a $dynamicRef, which must be a bare "#name".
struct JsSchema *refs_find_dynamic (Refs *r, Str ref, Str *base_out);

#endif
