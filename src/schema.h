// JSON Schema 2020-12 -> IR.
//
// Resolves $ref (RFC 6901 pointers), flattens allOf, folds `type` arrays, and
// decides for each object whether it is a struct, a typed map, or an opaque
// span. Everything the generator does afterwards reads only the IR.
#ifndef SCHEMAC_SCHEMA_H
#define SCHEMAC_SCHEMA_H

#include "ir.h"
#include "json.h"
#include "refs.h"

typedef struct {
    // Collapse JSON null into absence. Lossy for any API that distinguishes
    // them -- RFC 7396 merge-patch makes null mean "delete this member" -- so
    // it is opt-in, and it costs nothing to leave off for a schema with no
    // field that is both optional and nullable.
    bool null_as_absent;
} LowerOpts;

// `refs` must already have every document indexed, including `root` itself.
void schema_lower (Ir *ir, Json *root, Str base, Refs *refs, LowerOpts opts);

#endif
