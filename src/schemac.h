// What the generator's files share, each section building on those above it.
#ifndef SCHEMAC_H
#define SCHEMAC_H

#include <stddef.h>
#include <stdint.h>

// --- arenas and strings ------------------------------------------------------

// Arena: contiguous bump allocation; abort on allocation failure.

typedef struct {
    char *beg, *end;
} Arena;

Arena  arena_new   (size_t cap);
void  *arena_alloc (Arena *a, ptrdiff_t size, ptrdiff_t align, ptrdiff_t count);

#define New(a, T, n) ((T *)arena_alloc((a), sizeof(T), alignof(T), (n)))

// Slices borrow input or arena storage. Assume no NUL terminator.

typedef struct {
    char      *p;
    ptrdiff_t  n;
} Str;

// Use S_INIT for static initializers.
#define S_INIT(lit) {(char *)(lit), (ptrdiff_t)sizeof(lit) - 1}
#define S(lit)      ((Str)S_INIT(lit))

Str       str_from       (const char *cstr);
bool      str_eq         (Str a, Str b);
Str       str_cut        (Str s, ptrdiff_t from); // s[from..]
Str       str_stem       (Str path);              // a/tool.schema.json -> tool
Str       str_cat        (Arena *a, Str x, Str y);
uint64_t  str_hash       (Str s);

// --- C identifiers -----------------------------------------------------------

// Shared C23/C++ keyword table. Callers first rewrite reserved _Uppercase and __ names,
// which are omitted here.
bool is_c_keyword (Str s);

// Whether a header that generated code includes defines this as a macro.
bool is_c_macro (Str s);

// Case and underscore differences can collide in generated enum or macro names.
bool same_ident (Str a, Str b);

// Append-only builder.

typedef struct {
    Arena     *a;
    char      *p;
    ptrdiff_t  len, cap;
} Sb;

Sb   sb_new  (Arena *a);
void sb_str  (Sb *b, Str s);
void sb_cstr (Sb *b, const char *s);
void sb_ch   (Sb *b, char c);
void sb_i64  (Sb *b, int64_t v);
void sb_f64  (Sb *b, double v);
Str  sb_done (Sb *b, Arena *a); // copies, with a NUL

// Formats: %s char*, %S Str, %d int, %l int64_t, %f double, %c char, %% percent. %Q
// escapes Str for C string or character literals.
void sb_fmt  (Sb *b, const char *fmt, ...);
Str  str_fmt (Arena *a, const char *fmt, ...);

// --- files -------------------------------------------------------------------

// Read a writable, NUL-terminated file into the arena; abort on read failure.
Str read_file (Arena *a, const char *path);

// --- diagnostics -------------------------------------------------------------

[[noreturn]] void die(const char *fmt, ...);

// Decode in live. Keep original bytes for diagnostics and JSON Pointer lookup.
void diag_document (Arena *a, const char *path, Str live, Str pristine);

typedef struct {
    Str       file;      // empty when the pointer lay outside every document
    int32_t   line;      // 1-based, of the quoted line
    Str       line_text; // that line, its newline excluded
    ptrdiff_t span;      // the offending token, as an index into line_text
    ptrdiff_t span_n;    // its length, clipped to the line; 0 if there is none
    Str       token;     // the offending token itself, however many lines long
    Str       pointer;   // "#/properties/a/oneOf"; "#" at the document root
    Str       key;       // innermost member name, out past any array index
    Str       parent;    // the member name outside that one
    char      found;     // the token's first byte, so its JSON type
    char      before;    // last non-space byte ahead of it, 0 if there is none
    bool      is_value;   // a JSON value rather than punctuation
    bool      value_slot; // a value belonged where the walk stopped
} Where;

Where diag_at (const char *at);

Sb                diag_msg  (void);
Str               diag_text (Sb *b); // for a note, which is not the message
             void diag_warn (Where w, Sb *msg, Str note);
[[noreturn]] void diag_die  (Where w, Sb *msg, Str note);

// Return the nearest plausible typo by edit distance, or an empty string.
Str diag_nearest (Str want, const Str *names, int32_t n);

// --- types -------------------------------------------------------------------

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
    DISC_RANK, // by which branch declares most of the keys present, checked where in doubt
} DiscKind;

typedef struct {
    Str     cname; // variant tag suffix
    bool    named; // by the schema, which cname points into
    Str     doc;
    TypeId  type;
    bool    boxed; // held by pointer, as asked or to close a cycle
    Str     schema; // what its $ref calls it: an OpenAPI tag, if nothing else gives one
    // A const supplies one tag, a string enum can supply several.
    Str     *disc_values;
    int32_t  n_disc;
    unsigned tokens; // JSON tokens this branch can open with
    // Masks over Type.un.keys: which it requires, refuses, and has a schema for.
    uint64_t need, deny, decl;
    // DISC_RANK: bits above the keys, for its constants and its JSON type.
    uint64_t of_tag, of_type;
    bool     doubt; // a later branch might accept what this one refuses
} Variant;

typedef struct {
    TypeKind  kind;
    Str       name; // C type name; empty while inline
    Str       fn; // names its functions: name, unless that is borrowed
    TypeId    like; // the earlier type whose C type serves this one too, or NO_TYPE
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
            int32_t *order; // of the branches told apart by keys, stricter ones first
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
    Str         command; // what produced it, for the header
    Str         source;  // the schema text, if the header is to show it
} Ir;

Ir      ir_new      (Arena *a, Str prefix, Str module);
TypeId  ir_add      (Ir *ir, TypeKind kind);
Type   *ir_at       (Ir *ir, TypeId id);

// Look up canonical text; on NO_TYPE, lower the schema and call ir_intern.
TypeId  ir_lookup   (Ir *ir, Str canonical);
void    ir_intern   (Ir *ir, Str canonical, TypeId id);

// The types a type refers to, NO_TYPE for a discarded member.
int32_t ir_child_count (Ir *ir, TypeId id);
TypeId  ir_child       (Ir *ir, TypeId id, int32_t i);

// Mark cycles and box the members that close them.
void    ir_mark_cycles (Ir *ir);

// Choose named definitions versus single-use inline types. Run after ir_mark_cycles.
void    ir_assign_names (Ir *ir);

void    ir_add_alias (Ir *ir, TypeId id, Str name, const char *at);

// Fixed values need no storage. Check on decode and emit literals on encode.
bool    ir_stores   (Ir *ir, TypeId id);
bool    ir_reserved (Str bare); // is this the name of a runtime type?

// Plan union dispatch.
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

// --- references --------------------------------------------------------------

// Resolve IDs, anchors and references across loaded documents.

struct JsSchema; // in meta/js.h

// Map null keywords to empty slices.
static inline Str str_of(const char *s) { return s ? str_from(s) : (Str){0}; }

typedef struct {
    Str              uri;  // absolute, with any fragment
    struct JsSchema *node;
    Str              base; // for the references in node
} Target;

// A schema with member keywords.
typedef struct Marked Marked;
struct Marked {
    Marked                *prev;
    const struct JsSchema *node;
    Str                    in; // parent keyword; empty at the root
};

typedef struct {
    Arena  *a;

    Marked *marked;

    Target *ids; // $id and $anchor, by absolute URI
    int32_t n_ids, cap_ids;

    // Outermost anchor first so #meta resolves to the root schema.
    Target *dynamic;
    int32_t n_dynamic, cap_dynamic;

    struct Rebase *bases;
} Refs;

Refs  refs_new  (Arena *a, int32_t cap);

// Index IDs and anchors with their active base URI, visiting only schema positions.
void  refs_index (Refs *r, struct JsSchema *root, Str base);

// RFC 3986 section 5: resolve `ref` against `base`.
Str   uri_resolve (Arena *a, Str base, Str ref);

// --- patterns ----------------------------------------------------------------

// Return NULL on success, or a diagnostic for unsupported or oversized
// patterns.
const char *rx_check (Arena *a, Str pat);

// Share Unicode tables across patterns in one header. Initialize *tabs to NULL.
typedef struct RxTable RxTable;

// After rx_check, emit static bool fn_name(const char *p, uint32_t n) to search
// n bytes. Large patterns use NFA simulation with up to 32 KiB of stack.
void rx_emit (Arena *a, Sb *b, RxTable **tabs, Str fn_name, Str pat);

// Run a checked pattern at generation time.
bool rx_matches (Arena *a, Str pat, Str text);

// --- lowering ----------------------------------------------------------------

// Decode the supported schema dialect through js.h; fail with a source location.
struct JsSchema *schema_read (Arena *a, Str text, const char *path);

// `refs` must already have every document indexed, including `root` itself.
void schema_lower (Ir *ir, struct JsSchema *root, Str base, Refs *refs);

// --- the header --------------------------------------------------------------

// Bumped by hand; recorded in every generated header.
#define SCHEMAC_VERSION "0.5"

// Emit declarations and implementation guarded by <MODULE>_IMPLEMENTATION.
Str emit_header (Ir *ir, Arena *a);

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

Str  schemac_snake     (Arena *a, Str s);   // TextContent -> text_content
Str  schemac_pascal    (Arena *a, Str s);   // text_content -> TextContent
Str  schemac_bare      (Ir *ir, Str name);  // strips the prefix
bool schemac_has_fn    (const Type *t);     // a named composite: gets a
                                            // definition and two functions

// Predicates on the value at a decoder's cursor, collected as decoders ask for them.
typedef struct Checks Checks;

#endif
