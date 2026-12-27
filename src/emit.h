#ifndef SCHEMAC_EMIT_H
#define SCHEMAC_EMIT_H

// Bumped by hand; recorded in every generated header.
#define SCHEMAC_VERSION "0.3"

#include "ir.h"

// Emit declarations and implementation guarded by <MODULE>_IMPLEMENTATION.
Str emit_header (Ir *ir, Arena *a);

// Fit file-scope function signatures to 80 columns.
Str layout_signatures (Arena *a, Str text);

// Align trailing comments on nearby lines. Runs last, on the finished layout.
Str align_comments (Arena *a, Str text);

// Schema identifiers use the optional -p prefix; runtime identifiers and macros use the
// nonempty module name. Internals also carry schemac, out of the user's way.
// Runtime names no schema can change are spelled alike in every header instead.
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
Str  schemac_pascal    (Arena *a, Str s);   // text_content -> TextContent
Str  schemac_bare      (Ir *ir, Str name);  // strips the prefix
bool schemac_indirect  (Ir *ir, TypeId id); // a pointer, to close a cycle
bool schemac_has_fn    (const Type *t);     // a named composite: gets a
                                            // definition and two functions
void schemac_emit_ref  (Ir *ir, Sb *b, TypeId id, const char *indent);

// Return the nullable-pointer suffix ("", ".p", or ".v") for self-tracking members, or
// null if a presence bit is required.
const char *schemac_absent_at (Ir *ir, TypeId id);

// Sanitize schema text for a single comment line.
void schemac_comment   (Sb *b, Str text);

// Escape schema keys and enum values for JSON output; do not escape decoded comparison
// values.
Str  schemac_json      (Arena *a, Str text);

// The pointer p of a "(*p)" lvalue, or an empty Str for any other lvalue.
Str  schemac_deref (Str lv);

// The codecs the entry points reach, callees first. proto marks those called
// before their definition, which only mutual recursion needs; chosen, the
// decoders only an undecided union calls, and then only through its chooser.
typedef struct {
    TypeId *ids;
    int32_t n;
    bool   *proto, *chosen;
} CodecOrder;

CodecOrder schemac_codec_order (Ir *ir, Arena *a);

// Every distinct pattern the schema holds against a string or a member's key,
// with the matcher emitted for it, numbered in type-table order so the
// numbering is the schema's. Dies on a pattern src/rx.c refuses: a wrong "no match" would
// quietly accept bad input.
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

// Emit, for every type `want` marks by TypeId, a validator named by
// schemac_validator: `static bool v(const char *p, uint32_t n, struct Arena *s)`,
// whether the JSON value in the span satisfies the type. Reports rather than
// fails, leaves the span unmodified, and gives scratch back.
void emit_validators   (Ir *ir, Arena *a, Sb *b, Patterns rx, const bool *want);
Str  schemac_validator (Arena *a, Str fn, TypeId id);
// The helper behind a validator, which callers pass where a function is wanted:
// `const char *h(const char *p, const char *end, int depth, struct Arena *s)`.
Str  schemac_span_fn   (Arena *a, Str fn, TypeId id);

// Mark what the header must validate rather than decode: every subschema an
// assertion holds against a value, and every pattern held against members a
// struct stores by another route. Null when there is none.
bool *schemac_validated (Ir *ir, Arena *a);

// Whether a raw value's kind decides something more it must satisfy, which
// the decoder asks the type's own validator.
bool  schemac_raw_checked (const Type *t);

// The struct member named `name`, or -1. Then the names its rules mention that
// no property declares, which a decoder and a validator watch the keys for: at
// most 64, in a fixed order, so bit k of a mask stands for names[k].
int32_t schemac_field_index (const Type *t, Str name);
int32_t schemac_watched     (Arena *a, const Type *t, Str **out);

// Whether a struct's route is held against members it does not store: those
// a declared name it matches takes, or an earlier pattern does. Not a schema
// every value satisfies.
bool  schemac_held (Ir *ir, Arena *a, const Type *t, int32_t route);

#endif
