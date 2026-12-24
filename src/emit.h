#ifndef SCHEMAC_EMIT_H
#define SCHEMAC_EMIT_H

// Bumped by hand; recorded in every generated header.
#define SCHEMAC_VERSION "0.2"

#include "ir.h"

// The whole module: declarations, and the implementation behind
// <MODULE>_IMPLEMENTATION.
Str emit_header (Ir *ir, Arena *a);

// How a generated name is spelled. The schema's own vocabulary -- its types,
// its enumerators, its entry points -- takes the prefix, which -p supplies and
// which is otherwise empty. The runtime underneath it takes the module name,
// which the header and its macros are named after and which is never empty.
typedef struct {
    Str prefix;    // Mcp, or empty: the schema's types
    Str tag;       // MCP_, or empty: the schema's enumerators
    Str module;    // Mcp: the runtime's internal types, Mcp__Dec
    Str lower;     // mcp: the runtime's functions, and the file name
    Str screaming; // MCP: the macros, which stay unique either way
} Names;

Names schemac_names (Ir *ir, Arena *a);

// A definition's public entry point: <verb> is "decode" or "encode".
Str schemac_entry (Ir *ir, Arena *a, const char *verb, Str name);

// Shared by the header and the body emitters, so their names agree.
Str  schemac_screaming (Arena *a, Str s);   // TextContent -> TEXT_CONTENT
Str  schemac_snake     (Arena *a, Str s);   // TextContent -> text_content
Str  schemac_pascal    (Arena *a, Str s);   // text_content -> TextContent
Str  schemac_bare      (Ir *ir, Str name);  // strips the prefix
bool schemac_indirect  (Ir *ir, TypeId id); // a pointer, to close a cycle
bool schemac_has_fn    (const Type *t);     // a named composite: gets a
                                            // definition and two functions
void schemac_emit_ref  (Ir *ir, Sb *b, TypeId id, Str prefix,
                        const char *indent);

// A member whose own value can say it was absent: a span, whose pointer is
// null exactly when the document carried nothing there. Returns what to append
// to the member's lvalue to reach that pointer -- "", ".p" or ".v" -- or null
// for a member that needs a presence bit of its own.
const char *schemac_absent_at (Ir *ir, TypeId id);

// Schema text on one comment line, with nothing left in it that ends a comment
// or continues a line.
void schemac_comment   (Sb *b, Str text);

// Schema text escaped to go inside JSON the encoder writes -- a key, an enum
// value. Only for text that is written; text compared against decoded input
// must not be escaped.
Str  schemac_json      (Arena *a, Str text);

void emit_decoders  (Ir *ir, Arena *a, Sb *b);
void emit_encoders  (Ir *ir, Arena *a, Sb *b);

#endif
