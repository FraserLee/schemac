// The type IR: what a schema means, stripped of how it was spelled.
//
// Types live in one flat table addressed by index, so recursion is a TypeId
// pointing backwards and needs no special case, and dedup is a hash lookup.
#ifndef SCHEMAC_IR_H
#define SCHEMAC_IR_H

#include "base.h"

typedef uint32_t TypeId;

enum { NO_TYPE = 0 }; // index 0 is never a real type

typedef enum : uint8_t {
    T_BOOL,
    T_INT,
    T_NUM,
    T_STR,
    T_BYTES, // string, format: byte (base64)
    T_NULL, // the literal null, which carries nothing
    T_RAW, // opaque JSON, kept as a byte span
    T_ENUM, // closed set of string values
    T_ARRAY,
    T_TUPLE, // prefixItems: fixed positions, then an optional tail
    T_MAP, // additionalProperties: {schema}
    T_STRUCT,
    T_UNION, // anyOf
} TypeKind;

// Taken from an explicit `format` only: a bound that moves should not change
// a struct's layout.
typedef enum : uint8_t {
    NUM_I64, // the default for `integer`
    NUM_I32,
    NUM_U32,
    NUM_U64,
    NUM_F64, // the default for `number`
    NUM_F32,
} NumRepr;

// A definition's C name, with the document byte its key starts at. Only a
// diagnostic reads `at`; it is what diag_at wants to place a caret.
typedef struct {
    Str         name;
    const char *at;
} Alias;

typedef struct {
    Str     json; // key as it appears in the document
    Str     cname; // sanitised C identifier
    Str     doc;
    TypeId  type;
    bool    required;
    bool    nullable; // may be JSON null, per the schema
    bool    deprecated;
    bool    read_only; // server may send it, clients must not
    bool    write_only; // clients may send it, never returned
    Str     default_json; // verbatim JSON of `default`, or empty
} Field;

// How a decoder tells a union's branches apart.
typedef enum : uint8_t {
    DISC_TOKEN, // by the JSON token that opens the value
    DISC_TAG, // by a property holding a constant
    DISC_KEYS, // by which keys are present
    DISC_NONE, // not separable: the caller must dispatch
} DiscKind;

typedef struct {
    Str     cname; // variant tag suffix
    Str     doc;
    TypeId  type;
    Str      disc_value; // DISC_TAG: the constant that selects it
    unsigned tokens; // JSON tokens this branch can open with
    // DISC_KEYS: the branch whose required keys are all present and whose
    // undeclared keys are all absent, as bits over Type.un.keys.
    uint64_t need, deny;
} Variant;

typedef struct {
    TypeKind  kind;
    Str       name; // C type name; empty while inline
    Str       doc;
    Str       path; // where it was first found
    const char *at; // the document byte that path's last key starts at
    int32_t   uses; // how many places reference it
    bool      is_def; // came from $defs, so always named
    bool      in_cycle; // must be named: cannot nest forever
    bool      must_name; // an array element or map value, so never nested

    // Another definition's name for this same type, kept with where it was
    // written so a collision between two of them can be placed.
    Alias    *aliases;
    int32_t   n_aliases;

    union {
        struct { // T_STRUCT
            Field   *fields;
            int32_t  n;
            TypeId   extra; // typed map tail, or NO_TYPE
            bool     keep_raw; // also keep the whole object verbatim
            bool     closed; // additionalProperties: false
            // Cheapest key dispatch: -1 if length alone separates the keys,
            // else the one byte offset that settles the ties, or -2 if they
            // must be compared in full.
            int8_t   key_byte;
        } st;

        struct { // T_UNION
            Variant *variants;
            int32_t  n;
            // OpenAPI `discriminator`: the property that names the branch.
            // Worth honouring because it settles unions that no amount of
            // structural reasoning can.
            Str      disc_prop;
            DiscKind disc;
            Str     *keys; // the branches' combined key universe
            int32_t  n_keys;
        } un;

        struct { // T_TUPLE
            Field   *fields; // one per prefixItems entry, positional
            int32_t  n;
            TypeId   rest; // `items` beyond the prefix, or NO_TYPE
        } tup;

        struct { // T_ARRAY
            TypeId   elem;
            int64_t  min_items, max_items; // max_items < 0 when unbounded
        } arr;

        struct { // T_MAP
            TypeId   val;
        } map;

        struct { // T_ENUM
            Str     *names; // C identifier per member
            Str     *values; // the JSON string each stands for
            int32_t  n;
        } en;

        struct { // T_INT, T_NUM
            double   min, max;
            bool     has_min, has_max;
            NumRepr  repr;
        } num;
    };
} Type;

// The table. Types are appended and never moved, so a TypeId stays valid for
// the life of the run.
typedef struct {
    Type     *types;
    int32_t   n;
    Arena    *a;

    // Structural dedup: canonical subschema text -> TypeId.
    struct DedupSlot *slots;

    // What -p asked for, pasted onto every name the schema itself spells, and
    // empty when it asked for nothing. The module names the header, its macros
    // and the runtime inside it, and is never empty: two headers that share a
    // module name share an include guard.
    Str         prefix;
    Str         module;
    Str         command; // the argv that produced it, for the header
} Ir;

Ir      ir_new      (Arena *a, Str prefix, Str module);
TypeId  ir_add      (Ir *ir, TypeKind kind);
Type   *ir_at       (Ir *ir, TypeId id);

// Returns an existing TypeId for this canonical text, or NO_TYPE. On a miss the
// caller lowers the schema and calls ir_intern to record the result.
TypeId  ir_lookup   (Ir *ir, Str canonical);
void    ir_intern   (Ir *ir, Str canonical, TypeId id);

// Marks every type reachable from a cycle, so the emitter knows which ones must
// be named and referenced by pointer rather than nested inline.
void    ir_mark_cycles (Ir *ir);

// Decides which types get a name and a top-level definition, and which stay
// inline at their single use site. Must run after ir_mark_cycles.
void    ir_assign_names (Ir *ir);

void    ir_add_alias (Ir *ir, TypeId id, Str name, const char *at);

// Works out how each union is told apart and how each object's keys are
// dispatched. Reports the unions it could not separate.
void    ir_plan_dispatch (Ir *ir);

// The cheapest test that tells a set of constant strings apart: -1 when their
// lengths already differ, otherwise the one byte offset that settles the ties,
// or -2 when they must be compared in full.
int8_t  ir_min_byte (const Str *values, int32_t n);

void    ir_dump     (Ir *ir, Sb *out);

#endif
