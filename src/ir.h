#ifndef SCHEMAC_IR_H
#define SCHEMAC_IR_H

#include "base.h"

typedef uint32_t TypeId;

// An integer that may be past 64 bits either way. One past WIDE_MAX is unbounded.
typedef signed _BitInt(128) Wide;
#define WIDE_MAX ((Wide)1 << 100)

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

// Derive numeric width only from format, keeping layout independent of bounds.
typedef enum : uint8_t {
    NUM_I64, // the default for `integer`
    NUM_I32,
    NUM_U32,
    NUM_U64,
    NUM_F64, // the default for `number`
    NUM_F32,
    NUM_I8,
    NUM_I16,
    NUM_U8,
    NUM_U16,
} NumRepr;

static inline bool num_is_unsigned(NumRepr r)
{
    return r == NUM_U8 || r == NUM_U16 || r == NUM_U32 || r == NUM_U64;
}

// Definition name and source offset for diagnostics.
typedef struct {
    Str         name;
    const char *at;
} Alias;

typedef struct {
    Str     json; // key as it appears in the document
    Str     cname; // sanitised C identifier
    bool    named; // by the schema, which cname points into
    Str     doc;
    TypeId  type;
    bool    required;
    bool    nullable; // may be JSON null, per the schema
    bool    deprecated;
    bool    read_only; // server may send it, clients must not
    bool    write_only; // clients may send it, never returned
    bool    boxed; // held by pointer, as asked or to close a cycle
    bool    discard; // checked but not stored
    Str     default_json; // verbatim JSON of `default`, or empty
    bool    apply_default; // when absent
    Str     default_str; // decoded default_json, if a string
} Field;

// Keep dependency names verbatim. They can refer to undeclared keys.
typedef struct {
    Str      on;
    Str     *need;
    int32_t  n_need;
} Dep;

// TOK_ bit k corresponds to JSON kind k.
enum { K_OBJ, K_ARR, K_STR, K_NUM, K_BOOL, K_NULL, N_KINDS };
enum {
    TOK_OBJ  = 1 << K_OBJ,  TOK_ARR  = 1 << K_ARR,  TOK_STR  = 1 << K_STR,
    TOK_NUM  = 1 << K_NUM,  TOK_BOOL = 1 << K_BOOL, TOK_NULL = 1 << K_NULL,
    TOK_ANY  = (1 << N_KINDS) - 1,
};

// Constraints checked against the entire JSON span.
typedef enum : uint8_t {
    A_NOT = 1,  // the value must not satisfy `on`
    A_ALL,      // the value must satisfy `on`: what the layout does not say
    A_IF,       // satisfying `on`, it must satisfy `then`, else `else_`
    A_CONTAINS, // between min and max of its elements satisfy `on`
    A_NAMES,    // each key of an object, as a JSON string, must satisfy `on`
    A_PROPS,    // each member no evaluator takes must satisfy `on`
    A_ITEMS,    // each element no evaluator takes must satisfy `on`
} AssertKind;

// An evaluator applies when all need bits and no deny bits match conds.
typedef enum : uint8_t {
    E_ANY,      // every member or element
    E_NAME,     // the member named s
    E_PATTERN,  // the members whose keys s matches
    E_PREFIX,   // the first n elements
    E_CONTAINS, // the elements that satisfy `on`
} EvalKind;

typedef struct {
    EvalKind kind;
    Str      s;
    int64_t  n;
    TypeId   on;
    uint64_t need, deny;
} Eval;

typedef struct {
    AssertKind kind;
    TypeId     on;
    TypeId     then, else_; // A_IF: NO_TYPE where the schema has none
    int64_t    min, max;    // A_CONTAINS: max < 0 is unbounded
    Eval      *evals;
    int32_t    n_evals;
    TypeId    *conds;
    int32_t    n_conds;
} Assert;

// Store each key under its first matching pattern.
typedef struct {
    Str    pattern; // ECMA-262 source: the key, where the schema wrote it
    Str    cname; // pattern, pattern_2, ...
    Str    entry; // pair struct's name; empty while inline
    TypeId type;
} Route;

// How a decoder tells a union's branches apart.
typedef enum : uint8_t {
    DISC_TOKEN, // by the JSON token that opens the value
    DISC_TAG, // by a property holding a constant
    DISC_KEYS, // by which keys are present
    DISC_BEST, // by which branch declares most of the keys present
    DISC_NONE, // not separable: the caller must dispatch
} DiscKind;

typedef struct {
    Str     cname; // variant tag suffix
    bool    named; // by the schema, which cname points into
    Str     doc;
    TypeId  type;
    bool    boxed; // held by pointer, as asked or to close a cycle
    // A const supplies one tag, a string enum can supply several.
    Str     *disc_values;
    int32_t  n_disc;
    unsigned tokens; // JSON tokens this branch can open with
    // DISC_KEYS masks over Type.un.keys: required keys present, undeclared keys absent.
    uint64_t need, deny;
} Variant;

typedef struct {
    TypeKind  kind;
    Str       name; // C type name; empty while inline
    Str       entry; // pair struct's name; empty while inline
    Str       doc;
    Str       path; // where it was first found
    const char *at; // the document byte that path's last key starts at
    int32_t   uses; // how many places reference it
    bool      is_def; // came from $defs, so always named
    bool      is_named; // by schemac-identifier
    int32_t   in_cycle; // cycle number, or 0
    bool      must_name; // an array element or map value, so never nested

    // Stored in place, with room for this many bytes, items or members; 0 by pointer.
    int64_t   cap;
    bool      boxed; // inline elements held by pointer
    bool      exact; // an array that always holds cap items, so needs no count

    // Alias name and source location for collision diagnostics.
    Alias    *aliases;
    int32_t   n_aliases;

    Assert   *asserts;
    int32_t   n_asserts;

    union {
        struct { // T_STRUCT
            Field   *fields;
            int32_t  n;
            Route   *routes;
            int32_t  n_routes;
            TypeId   extra; // additionalProperties' typed bag, or NO_TYPE
            bool     keep_raw; // also keep the whole object verbatim
            bool     closed; // additionalProperties: false
            int64_t  min_props, max_props;
            bool     has_min_props, has_max_props;
            Dep     *deps;
            int32_t  n_deps;
            // Required keys without field declarations.
            Str     *need;
            int32_t  n_need;
        } st;

        struct { // T_UNION
            Variant *variants;
            int32_t  n;
            // OpenAPI discriminator property for selecting union branches.
            Str      disc_prop;
            bool     mapped; // the schema's discriminator, which asserts nothing
            bool     one; // oneOf
            DiscKind disc;
            Str     *keys; // the branches' combined key universe
            int32_t  n_keys;
            // Empty for a top-level discriminator.
            Str      nest_key;
        } un;

        struct { // T_TUPLE
            Field   *fields; // one per prefixItems entry, positional
            int32_t  n;
            TypeId   rest; // `items` beyond the prefix, or NO_TYPE
            bool     closed; // items: false; with no items, the rest is skipped
            bool     unique; // uniqueItems, which prefixItems does not excuse
            // Array bounds include the tail.
            int64_t  min_items, max_items;
            bool     has_max_items;
        } tup;

        struct { // T_ARRAY
            TypeId   elem;
            int64_t  min_items, max_items; // max_items < 0 when unbounded
            bool     unique; // uniqueItems; absent reads as no constraint
        } arr;

        struct { // T_MAP
            TypeId   val;
            int64_t  min_props, max_props; // max_props < 0 when unbounded
            // Empty matches all keys. Skip unmatched keys unless closed.
            Str      key;
            bool     closed;
        } map;

        struct { // T_ENUM
            Str     *names; // C identifier per member
            Str     *values; // the JSON string each stands for
            int32_t  n;
        } en;

        struct { // T_INT, T_NUM
            double   min, max; // inclusive bounds
            double   emin, emax; // exclusive bounds, which may accompany them
            bool     has_min, has_max, has_emin, has_emax;
            NumRepr  repr;
            // Numeric enums retain their numeric type.
            double  *allowed;
            int32_t  n_allowed;
            // Of T_INT, exactly: every bound, and what allowed holds of integers.
            Wide     lo, hi;
            Wide    *ints;
            int32_t  n_ints;
            // multipleOf is mult * 10^mult_exp, or absent where mult is 0. An integer
            // is one where it is a multiple of step.
            uint64_t mult;
            int32_t  mult_exp;
            Wide     step;
        } num;

        struct { // T_RAW
            // Compare literals by JSON equality.
            Str     *allowed;
            int32_t  n_allowed;
            // TOK_ mask (zero allows all kinds) and constraints indexed by K_.
            uint8_t  kinds;
            TypeId   as[N_KINDS];
        } raw;

        struct { // T_BOOL
            bool     only; // the value const or a one-member enum pins it to
            bool     has_only;
        } boo;

        struct { // T_STR, T_BYTES
            int64_t  min_len, max_len; // code points
            bool     has_max_len; // zeroed types are unbounded, and 0 is a real bound
            Str      pattern; // ECMA-262 source, or empty
        } str;
    };
} Type;

// Append-only type table; TypeIds remain valid throughout the run.
typedef struct {
    Type     *types;
    int32_t   n;
    Arena    *a;

    // Structural dedup: canonical subschema text -> TypeId.
    struct DedupSlot *slots;

    // The module determines the include guard even without -p.
    Str         prefix;
    Str         module;
    Str         command; // the argv that produced it, for the header

    // Extra validators requested by tests/val_emit.c, indexed by TypeId.
    bool       *validate;
} Ir;

Ir      ir_new      (Arena *a, Str prefix, Str module);
TypeId  ir_add      (Ir *ir, TypeKind kind);
Type   *ir_at       (Ir *ir, TypeId id);

// Look up canonical text; on NO_TYPE, lower the schema and call ir_intern.
TypeId  ir_lookup   (Ir *ir, Str canonical);
void    ir_intern   (Ir *ir, Str canonical, TypeId id);

// Mark cycles and box the members that close them.
void    ir_mark_cycles (Ir *ir);

// Choose named definitions versus single-use inline types. Run after ir_mark_cycles.
void    ir_assign_names (Ir *ir);

void    ir_add_alias (Ir *ir, TypeId id, Str name, const char *at);

// Fixed values need no storage. Check on decode and emit literals on encode.
bool    ir_stores   (Ir *ir, TypeId id);
bool    ir_reserved (Str bare); // is this the name of a runtime type?

// Plan union dispatch; report inseparable unions.
void    ir_plan_dispatch (Ir *ir);

// Whether a oneOf's branch j may also accept what branch i does.
bool    ir_rivals   (Ir *ir, const Type *u, int32_t i, int32_t j);

// String dispatch: -1 for distinct lengths, byte offset to break ties, -2 for full
// comparison.
int32_t ir_min_byte (const Str *values, int32_t n);

// Best split byte for equal-length keys.
int32_t ir_split_byte (const Str *keys, int32_t n);

void    ir_dump     (Ir *ir, Sb *out);

bool    ir_accepts_any (Ir *ir, TypeId id);
bool    ir_any_string  (Ir *ir, TypeId id);

#endif
