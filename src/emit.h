#ifndef SCHEMAC_EMIT_H
#define SCHEMAC_EMIT_H

// Bumped by hand; recorded in every generated header.
#define SCHEMAC_VERSION "0.4"

#include "ir.h"

// Emit declarations and implementation guarded by <MODULE>_IMPLEMENTATION.
Str emit_header (Ir *ir, Arena *a);

// Fit file-scope function signatures to 80 columns.
Str layout_signatures (Arena *a, Str text);

// Align trailing comments on nearby lines. Runs last, on the finished layout.
Str align_comments (Arena *a, Str text);

// Only schema names take the optional -p prefix. Runtime symbols use the module
// name.
typedef struct {
    Str prefix;    // Mcp, or empty: the schema's types
    Str tag;       // MCP_, or empty: the schema's enumerators
    Str module;    // Mcp
    Str lower;     // mcp: public functions, mcp_member, and the file name
    Str hook;      // schemac_mcp: caller-defined hooks, schemac_mcp_fail_hook
    Str screaming; // MCP: public macros, which stay unique either way
    Str fn;        // schemac__mcp: internal functions, schemac__mcp_byte
    Str mac;       // SCHEMAC__MCP: internal macros, SCHEMAC__MCP_FAIL
    Str ty;        // Schemac__Mcp: internal types, Schemac__McpMark
} Names;

Names schemac_names (Ir *ir, Arena *a);

// A definition's public entry point: <verb> is "decode" or "encode".
Str schemac_entry (Ir *ir, Arena *a, const char *verb, Str name);

// Shared by the header and the body emitters, so their names agree.
Str  schemac_screaming (Arena *a, Str s);   // TextContent -> TEXT_CONTENT
Str  schemac_snake     (Arena *a, Str s);   // TextContent -> text_content
Str  schemac_branch    (Arena *a, const Variant *v); // its union member
Str  schemac_pascal    (Arena *a, Str s);   // text_content -> TextContent
Str  schemac_bare      (Ir *ir, Str name);  // strips the prefix
bool schemac_has_fn    (const Type *t);     // a named composite: gets a
                                            // definition and two functions
void schemac_digits    (Sb *b, Wide v);
void schemac_int       (Sb *b, Wide v);     // a C literal, of 64 bits at most
bool schemac_short     (const Type *t);     // a tuple that counts its positions
void schemac_emit_ref  (Ir *ir, Sb *b, TypeId id, const char *indent);
bool schemac_c_array   (const Type *t);     // declared T x[N], not as a struct
bool schemac_overfills (const Type *t);     // its count can exceed its capacity

// Return the nullable-pointer suffix ("", ".p", or ".v") for self-tracking members, or
// null if a presence bit is required.
const char *schemac_absent_at (Ir *ir, const Field *f);
bool        schemac_wants_has (Ir *ir, const Field *f);

// Sanitize schema text for a single comment line.
void schemac_comment   (Sb *b, Str text);

// Escape JSON keys and enum values for output only.
Str  schemac_json      (Arena *a, Str text);

// The pointer p of a "(*p)" lvalue, or an empty Str for any other lvalue.
Str  schemac_deref (Str lv);

// What to write before a member of lv: p-> for a "(*p)" lvalue, or lv.
Str  schemac_dot   (Arena *a, Str lv);

// Copy f with x for each $ and y for each @.
Str  schemac_fill  (Arena *a, const char *f, Str x, Str y);

// The index of a new loop, inside those already open.
Str  schemac_loop_index (Arena *a, int32_t loops);

// Callees first. proto marks forward declarations and chosen marks decoders
// reachable only through a union chooser.
typedef struct {
    TypeId *ids;
    int32_t n;
    bool   *proto, *chosen;
} CodecOrder;

CodecOrder schemac_codec_order (Ir *ir, Arena *a);

// One matcher per distinct pattern, numbered in type-table order.
typedef struct {
    Str pattern; // ECMA-262 source, as the schema wrote it
    Str fn;      // the matcher: schemac__mcp_re_0
} Rx;

typedef struct {
    Rx      *at;
    int32_t  n;
} Patterns;

Patterns schemac_patterns (Ir *ir, Arena *a);
Str      schemac_matcher  (Patterns ps, Str pattern);

void emit_decoders  (Ir *ir, Arena *a, Sb *b, Patterns rx);
void emit_encoders  (Ir *ir, Arena *a, Sb *b, Patterns rx);

// Validators for want[id] preserve input and release scratch space.
void emit_validators   (Ir *ir, Arena *a, Sb *b, Patterns rx, const bool *want);
Str  schemac_validator (Arena *a, Str fn, TypeId id);
Str  schemac_span_fn   (Arena *a, Str fn, TypeId id);

// Mark types needed for assertions and overlapping patterns. Return NULL if
// none.
bool *schemac_validated (Ir *ir, Arena *a);

bool  schemac_raw_checked (const Type *t);

// Watch up to 64 undeclared keys referenced by constraints. Mask bit k
// corresponds to names[k].
int32_t schemac_field_index (const Type *t, Str name);
int32_t schemac_watched     (Arena *a, const Type *t, Str **out);

// Does this pattern constrain values stored in other fields or bags?
bool  schemac_held (Ir *ir, Arena *a, const Type *t, int32_t route);

#endif
