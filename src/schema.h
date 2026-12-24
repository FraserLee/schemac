// Lower JSON Schema 2020-12 to IR: resolve references, flatten allOf, fold type arrays,
// and select object representations.
#ifndef SCHEMAC_SCHEMA_H
#define SCHEMAC_SCHEMA_H

#include "ir.h"
#include "refs.h"

// Decode the supported schema dialect through js.h; fail with a source location.
struct JsSchema *schema_read (Arena *a, Str text, const char *path);

// `refs` must already have every document indexed, including `root` itself.
void schema_lower (Ir *ir, struct JsSchema *root, Str base, Refs *refs);

#endif
