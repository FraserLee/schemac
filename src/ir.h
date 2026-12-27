// Schema type IR: a flat, index-addressed table supporting recursive TypeIds and hash-
// based deduplication.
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

// Derive numeric width only from format, keeping layout independent of bounds.
typedef enum : uint8_t {
    NUM_I64, // the default for `integer`
    NUM_I32,
    NUM_U32,
    NUM_U64,
    NUM_F64, // the default for `number`
    NUM_F32,
} NumRepr;

// Definition name and source offset for diagnostics.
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

// dependentRequired: when `on` is present, every name in `need` must be too.
// Names are kept as written, because a dependency may name a member the object
// never declares, which only an undeclared-key check can settle.
typedef struct {
    Str      on;
    Str     *need;
    int32_t  n_need;
} Dep;

// The JSON kinds, as a value's first byte tells them apart. Bit k of a TOK_
// mask stands for the kind with index k.
enum { K_OBJ, K_ARR, K_STR, K_NUM, K_BOOL, K_NULL, N_KINDS };
enum {
    TOK_OBJ  = 1 << K_OBJ,  TOK_ARR  = 1 << K_ARR,  TOK_STR  = 1 << K_STR,
    TOK_NUM  = 1 << K_NUM,  TOK_BOOL = 1 << K_BOOL, TOK_NULL = 1 << K_NULL,
    TOK_ANY  = (1 << N_KINDS) - 1,
};

// A subschema held against a whole value by a span validator: what a keyword
// asks of the value that no layout can say.
typedef enum : uint8_t {
    A_NOT = 1,  // the value must not satisfy `on`
    A_ALL,      // the value must satisfy `on`: what the layout does not say
    A_IF,       // satisfying `on`, it must satisfy `then`, else `else_`
    A_CONTAINS, // between min and max of its elements satisfy `on`
    A_NAMES,    // each key of an object, as a JSON string, must satisfy `on`
    A_PROPS,    // each member no evaluator takes must satisfy `on`
    A_ITEMS,    // each element no evaluator takes must satisfy `on`
} AssertKind;

// What evaluates a member, for unevaluatedProperties, or an element, for
// unevaluatedItems, and when: the conditions in `need` hold and those in
// `deny` do not, as bits over the assertion's conds.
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
    // A_PROPS, A_ITEMS: the evaluators, and the subschemas whose verdicts on
    // the whole value their conditions are.
    Eval      *evals;
    int32_t    n_evals;
    TypeId    *conds;
    int32_t    n_conds;
} Assert;

// patternProperties: members whose keys the pattern matches, in a bag of their
// own. A key several patterns match lands in the first one's.
typedef struct {
    Str    pattern; // ECMA-262 source: the key, where the schema wrote it
    Str    cname; // pattern, pattern_2, ...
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
    Str     doc;
    TypeId  type;
    // DISC_TAG: the constants that select it. A const property gives one, an
    // enum of strings several.
    Str     *disc_values;
    int32_t  n_disc;
    unsigned tokens; // JSON tokens this branch can open with
    // DISC_KEYS masks over Type.un.keys: required keys present, undeclared keys absent.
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

    // Alias name and source location for collision diagnostics.
    Alias    *aliases;
    int32_t   n_aliases;

    // Checked against the value before it is decoded; empty for nearly all.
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
            // required names no property declares, which only the keys as they
            // arrive can show present
            Str     *need;
            int32_t  n_need;
        } st;

        struct { // T_UNION
            Variant *variants;
            int32_t  n;
            // OpenAPI discriminator property for selecting union branches.
            Str      disc_prop;
            bool     mapped; // the schema's discriminator, which asserts nothing
            DiscKind disc;
            Str     *keys; // the branches' combined key universe
            int32_t  n_keys;
            // Where branches are alike at this level, the member whose
            // contents the rule reads instead. Empty to read the object itself.
            Str      nest_key;
        } un;

        struct { // T_TUPLE
            Field   *fields; // one per prefixItems entry, positional
            int32_t  n;
            TypeId   rest; // `items` beyond the prefix, or NO_TYPE
            bool     closed; // items: false; with no items, the rest is skipped
            bool     unique; // uniqueItems, which prefixItems does not excuse
            // minItems and maxItems bound the whole array, tail included, and
            // so say more than the prefix length alone.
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
            // A lone patternProperties: only keys it matches are members, and
            // the rest are rejected if closed, else skipped. Empty for every key.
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
            double   mult; // multipleOf
            bool     has_min, has_max, has_emin, has_emax, has_mult;
            NumRepr  repr;
            // enum over numbers, which stays a number rather than becoming a C
            // enum: the values need not be identifiers and callers compare them
            // as numbers.
            double  *allowed;
            int32_t  n_allowed;
        } num;

        struct { // T_RAW
            // const or enum literals, as the schema wrote them. Membership is
            // JSON equality, so the spelling here need not match the document's.
            Str     *allowed;
            int32_t  n_allowed;
            // The bytes are kept whatever the schema says, but it may still
            // say something: the kinds a value may take (TOK_ bits; 0 for any),
            // and by K_ index what a value of that kind must satisfy.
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

    // Optional -p prefix for schema names. The nonempty module names the header, macros
    // and runtime; duplicate modules share an include guard.
    Str         prefix;
    Str         module;
    Str         command; // the argv that produced it, for the header

    // By TypeId: give the header a validator for it beside the ones its
    // assertions need. Null for every caller but tests/val_emit.c.
    bool       *validate;
} Ir;

Ir      ir_new      (Arena *a, Str prefix, Str module);
TypeId  ir_add      (Ir *ir, TypeKind kind);
Type   *ir_at       (Ir *ir, TypeId id);

// Look up canonical text; on NO_TYPE, lower the schema and call ir_intern.
TypeId  ir_lookup   (Ir *ir, Str canonical);
void    ir_intern   (Ir *ir, Str canonical, TypeId id);

// Mark types reachable from cycles for named, pointer-based emission.
void    ir_mark_cycles (Ir *ir);

// Choose named definitions versus single-use inline types. Run after ir_mark_cycles.
void    ir_assign_names (Ir *ir);

void    ir_add_alias (Ir *ir, TypeId id, Str name, const char *at);

// Whether a value needs storage. Null, a value a const or a one-member enum pins,
// and an object of only required such members need none: a member of such a type
// is checked when decoded and written as its literal when encoded.
bool    ir_stores   (Ir *ir, TypeId id);

// Plan union dispatch; report inseparable unions.
void    ir_plan_dispatch (Ir *ir);

// String dispatch: -1 for distinct lengths, byte offset to break ties, -2 for full
// comparison.
int8_t  ir_min_byte (const Str *values, int32_t n);

// Object-key dispatch: the byte offset that best splits n distinct keys of one
// length.
int32_t ir_split_byte (const Str *keys, int32_t n);

void    ir_dump     (Ir *ir, Sb *out);

// Whether every value satisfies the type: a raw span with nothing asked of
// it, of any kind. Every string, for ir_any_string: that, or a string unconstrained.
bool    ir_accepts_any (Ir *ir, TypeId id);
bool    ir_any_string  (Ir *ir, TypeId id);

#endif
