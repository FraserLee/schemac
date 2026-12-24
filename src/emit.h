#ifndef JSHG_EMIT_H
#define JSHG_EMIT_H

#include "ir.h"

// The whole module: declarations, and the implementation behind
// <PREFIX>_IMPLEMENTATION.
Str emit_header (Ir *ir, Arena *a);

// Shared between the header and body emitters so the names they generate agree.
Str  jshg_screaming (Arena *a, Str s); // McpTextContent -> MCP_TEXT_CONTENT
Str  jshg_snake     (Arena *a, Str s); // McpTextContent -> mcp_text_content
Str  jshg_bare      (Ir *ir, Str name); // McpTool -> Tool
bool jshg_indirect  (Ir *ir, TypeId id); // stored as a pointer to close a cycle
void jshg_emit_ref  (Ir *ir, Sb *b, TypeId id, Str prefix, const char *indent);

void emit_decoders  (Ir *ir, Arena *a, Sb *b, Str lower, Str screaming);
void emit_encoders  (Ir *ir, Arena *a, Sb *b, Str lower, Str screaming);

#endif
