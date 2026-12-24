#ifndef SCHEMAC_EMIT_H
#define SCHEMAC_EMIT_H

// Bumped by hand; recorded in every generated header.
#define SCHEMAC_VERSION "0.1"

#include "ir.h"

// The whole module: declarations, and the implementation behind
// <PREFIX>_IMPLEMENTATION.
Str emit_header (Ir *ir, Arena *a);

// Shared between the header and body emitters so the names they generate agree.
Str  schemac_screaming (Arena *a, Str s); // TextContent -> TEXT_CONTENT
Str  schemac_snake     (Arena *a, Str s); // TextContent -> text_content
Str  schemac_bare      (Ir *ir, Str name); // strips the prefix
bool schemac_indirect  (Ir *ir, TypeId id); // stored as a pointer to close a cycle
bool schemac_has_fn    (const Type *t); // named composite: gets a definition and a pair of functions
void schemac_emit_ref  (Ir *ir, Sb *b, TypeId id, Str prefix, const char *indent);

// Schema text on one comment line, with nothing left in it that ends a comment
// or continues a line.
void schemac_comment   (Sb *b, Str text);

void emit_decoders  (Ir *ir, Arena *a, Sb *b, Str lower, Str screaming);
void emit_encoders  (Ir *ir, Arena *a, Sb *b, Str lower, Str screaming);

#endif
