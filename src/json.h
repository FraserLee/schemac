// Generic JSON reader, used by the generator to read schema documents.
// Strict RFC 8259. Unescapes strings in place in the caller's buffer, which is
// the same trick the generated decoders use -- so the generator exercises it on
// every run.
#ifndef JSHG_JSON_H
#define JSHG_JSON_H

#include "base.h"

typedef enum : uint8_t {
    JSON_NULL,
    JSON_BOOL,
    JSON_NUM,
    JSON_STR,
    JSON_ARR,
    JSON_OBJ,
} JsonKind;

typedef struct Json Json;
struct Json {
    JsonKind kind;
    bool     is_int;                  // JSON_NUM written without '.', 'e', 'E'
    union {
        bool   boolean;
        struct { double f; int64_t i; } num;
        Str    str;
        struct { Json *v; int32_t n; } arr;
        // Parallel arrays: key lookup scans keys without striding over
        // values, and insertion order is preserved for deterministic output.
        struct { Str *k; Json *v; int32_t n; } obj;
    };
};

// Parses in place: `text` is mutated (strings unescaped, NUL-terminated) and
// must outlive the returned tree. Dies with file:offset on malformed input.
Json *json_parse (Arena *a, Str text, const char *filename);

// Null when absent or when `v` is not an object.
Json *json_get   (const Json *v, Str key);
bool  json_has   (const Json *v, Str key);

// Die if the node is the wrong kind: the schema either has the shape we require
// or the generator has no business guessing.
Str      json_want_str (const Json *v, const char *what);
int64_t  json_want_int (const Json *v, const char *what);

// Re-serialises minified; keys structural dedup of inline subschemas.
Str      json_canonical (Arena *a, const Json *v);

#endif
