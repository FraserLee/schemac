// JSON Schema 2020-12 -> IR.
//
// Resolves $ref (RFC 6901 pointers), flattens allOf, folds `type` arrays, and
// decides for each object whether it is a struct, a typed map, or an opaque
// span. Everything the generator does afterwards reads only the IR.
#ifndef SCHEMAC_SCHEMA_H
#define SCHEMAC_SCHEMA_H

#include "ir.h"
#include "refs.h"

// Reads one schema document, which js.h decodes against the dialect schemac
// accepts. Dies with file:offset on anything it cannot read.
struct JsSchema *schema_read (Arena *a, Str text, const char *path);

// `refs` must already have every document indexed, including `root` itself.
void schema_lower (Ir *ir, struct JsSchema *root, Str base, Refs *refs);

#endif
