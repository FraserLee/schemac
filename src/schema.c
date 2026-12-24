// Schema documents are read through js.h, a header this generator produced from
// the dialect it accepts; this is that header's one implementation unit. The
// documents are written by hand, so they are checked rather than trusted.
#define JS_IMPLEMENTATION
#define JS_VALIDATE 1
#include "schema.h"

#include "diag.h"

#include <stdlib.h>
#include <string.h>

enum { CACHE_SLOTS = 1 << 16 }; // power of two, keyed by struct JsSchema address

typedef struct {
    Ir       *ir;
    Arena    *a; // persists for the run
    Arena     scratch; // per-object working space, LIFO
    Refs     *refs;

    // Cycle breaking. A node is entered here with a placeholder TypeId before
    // its body is lowered, so a $ref that comes back around finds the id
    // instead of recursing forever.
    struct { const struct JsSchema *node; TypeId id; } *cache;
} L;

static TypeId lower(L *l, struct JsSchema *node, Str path, Str base);
static void   lower_array(L *l, TypeId id, const struct JsObject *o, Str path, Str base);
static void   lower_object(L *l, TypeId id, struct JsSchema *schema, Str path, Str base);

// --- the schema reader -------------------------------------------------------

// The JSON type of what is written at the failure, which is all a decoder ever
// disagrees with the author about.
static Str found_kind(char c)
{
    switch (c) {
    case '{': return S("an object");
    case '[': return S("an array");
    case '"': return S("a string");
    case 't': return S("true");
    case 'f': return S("false");
    case 'n': return S("null");
    default:
        return c == '-' || (c >= '0' && c <= '9') ? S("a number") : S("this");
    }
}

// The two arrays the meta-schema requires to be non-empty: schemaArray, which
// allOf, anyOf, oneOf and prefixItems all $ref, and `type`'s own.
static Str empty_array(Str key)
{
    return str_eq(key, S("type")) ? S("needs at least one type name")
                                  : S("needs at least one subschema");
}

// A keyword whose type belongs to an older draft says which draft the author
// was writing, and that is worth saying: each of these is a real migration, and
// naming it is the difference between a fix and a search.
static Str older_draft(Where w)
{
    bool flag = w.found == 't' || w.found == 'f';
    if (str_eq(w.key, S("items")) && w.found == '[')
        return S("2020-12 spells a tuple prefixItems, and items is what "
                 "follows one");
    if (str_eq(w.key, S("required")) && flag)
        return S("draft-03 marked each property; 2020-12 lists the names on "
                 "the object that holds them");
    if (flag && (str_eq(w.key, S("exclusiveMaximum")) ||
                 str_eq(w.key, S("exclusiveMinimum"))))
        return S("draft-04 made it a flag beside maximum; 2020-12 makes it the "
                 "bound itself");
    if (str_eq(w.parent, S("dependencies")) && w.found == '{')
        return S("dependencies lists property names; dependentSchemas is the "
                 "one that takes a schema");
    return (Str){0};
}

static void named(Sb *b, Str key)
{
    if (key.n) sb_fmt(b, "%S: ", key);
}

// What went wrong, in the terms the schema was written in. The error code says
// which check failed and the document says what it was applied to; together
// they name a constraint. RANGE on an empty array under `oneOf` is the
// meta-schema's minItems on schemaArray, and reporting that as "a number out of
// range" was the whole of the problem.
static void explain(Sb *b, Where w, enum JsErr err)
{
    // The two codes disagree with the document about which of them applies. A
    // well-formed value of the wrong type reads as malformed JSON to a decoder
    // watching for another type's first byte; a byte that begins no value at
    // all reads as the wrong type to one that was expecting a digit. Each is
    // reported as what is written rather than as what was looked for.
    if (err == JS_ERR_SYNTAX && w.value_slot && w.is_value) err = JS_ERR_TYPE;
    else if (err == JS_ERR_TYPE && !w.is_value)             err = JS_ERR_SYNTAX;

    switch (err) {
    case JS_ERR_SYNTAX:
        if ((w.found == '}' || w.found == ']') && w.before == ',')
            sb_cstr(b, "a trailing comma");
        else
            sb_cstr(b, "malformed JSON");
        return;

    case JS_ERR_TYPE:
        // At the root there is no keyword to name, because the document itself
        // is not a schema -- these arrive as whole files that are something
        // else, and naming the dialect would not say which.
        if (!w.key.n && w.pointer.n <= 1) {
            sb_fmt(b, "a schema is an object or a boolean, and this document "
                      "is %S", found_kind(w.found));
            return;
        }
        named(b, w.key);
        // A number is quoted rather than called one. Most of the keywords that
        // refuse a number do take one, and the spelling is the whole
        // complaint: maxItems reads 2, and 2.0 is the same value written as a
        // fraction. "does not take a number" would deny what it does take.
        sb_fmt(b, "this dialect does not take %S here",
               w.found == '-' || (w.found >= '0' && w.found <= '9')
                   ? w.token : found_kind(w.found));
        return;

    case JS_ERR_RANGE:
        named(b, w.key);
        if (w.found == '[')      sb_str(b, empty_array(w.key));
        else if (w.found == '-') sb_cstr(b, "must not be negative");
        else                     sb_cstr(b, "does not fit in a 64-bit integer");
        return;

    case JS_ERR_ENUM:
        named(b, w.key);
        if (str_eq(w.key, S("type")))
            sb_cstr(b, "not one of the seven JSON type names");
        else
            sb_cstr(b, "not a value this keyword allows");
        return;

    case JS_ERR_AMBIGUOUS:
        named(b, w.key);
        sb_fmt(b, "a schema is an object or a boolean, and this is %S",
               found_kind(w.found));
        return;

    case JS_ERR_UTF8:
        sb_cstr(b, "invalid UTF-8");
        return;
    case JS_ERR_DEPTH:
        sb_cstr(b, "nested too deep");
        return;
    case JS_ERR_SPACE:
        sb_cstr(b, "the schema does not fit in memory");
        return;
    case JS_ERR_MISSING:
        named(b, w.key);
        sb_cstr(b, "missing a keyword it requires");
        return;
    case JS_ERR_UNKNOWN:
        named(b, w.key);
        sb_cstr(b, "not a keyword this dialect allows");
        return;
    case JS_ERR_DUPLICATE:
        named(b, w.key);
        sb_cstr(b, "written twice in one object");
        return;
    }
}

// A malformed schema is the author's mistake, and the generator has nothing to
// carry on with, so it says where it gave up and stops.
void js_fail(const char *at, enum JsErr err)
{
    // One encode site still reports through this hook, and passes no position
    // because it has none: js_enc_f64 on a value JSON cannot write. A schema is
    // only ever re-encoded after being decoded, so the value arrived as a
    // literal like 1e400 and overflowed on the way in.
    if (!at) die("a number in the schema is outside what a double can hold");

    Where w = diag_at(at);
    Sb    b = diag_msg();
    explain(&b, w, err);
    diag_die(w, &b, older_draft(w));
}

// The generator never encodes a schema, but js.h's public entry points are
// declared whether or not anything calls them, so the hook has to exist. Being
// reached at all is a bug in the generator, not in a schema.
void js_enc_fail(const char *what, enum JsErr err)
{
    die("encoding %s: error %d", what, (int)err);
}

// The decoder rewrites `text` in place and points into it, so `text` has to
// outlive the result. Both its arenas chain onto `a`, which hands out zeroed
// memory: a decoded struct needs it, because the decoder writes only the
// keywords a document mentions and leaves the rest as it found them.
static int arena_grow(struct JsArena *ja, size_t need)
{
    size_t n = need < (1 << 20) ? (1 << 20) : need;
    ja->beg  = New((Arena *)ja->grow_ctx, char, (ptrdiff_t)n);
    ja->end  = ja->beg + n;
    return 1;
}

struct JsSchema *schema_read(Arena *a, Str text, const char *path)
{
    struct JsArena   perm    = {.grow = arena_grow, .grow_ctx = a};
    struct JsArena   scratch = {.grow = arena_grow, .grow_ctx = a};
    struct JsSchema *doc     = New(a, struct JsSchema, 1);

    // The decoder unescapes strings over the buffer it is handed, so what the
    // author wrote is copied first: every diagnostic quotes and re-walks that
    // copy. Unescaping only shortens a string within its own quotes, so an
    // offset into one buffer is the same offset in the other.
    Str pristine = {New(a, char, text.n), text.n};
    memcpy(pristine.p, text.p, (size_t)text.n);
    diag_document(a, path, text, pristine);

    js_decode_schema(text.p, (size_t)text.n, &perm, &scratch, doc);
    return doc;
}

// A `true`/`false` schema holds no keywords, so reading one reads an empty
// object and the callers below need no second path for it.
static const struct JsObject empty;

static const struct JsObject *keywords(const struct JsSchema *s)
{
    return s->kind == JS_SCHEMA_OBJECT ? s->object : &empty;
}

// `{}` as a subschema: every keyword absent, so nothing is constrained. A
// decode zeroes the whole struct and every keyword it then writes leaves
// something non-zero behind -- a pointer, a presence bit, a tag -- so one
// comparison reads all seventy keywords at once.
static bool no_keywords(const struct JsObject *o)
{
    return memcmp(o, &empty, sizeof *o) == 0;
}

// The schema written back out, minified. Measuring first costs a second walk
// and saves guessing at a buffer size.
static Str encode(Arena *a, const struct JsSchema *node)
{
    ptrdiff_t n   = (ptrdiff_t)js_encode_schema(node, nullptr, 0);
    char     *out = New(a, char, n);
    js_encode_schema(node, out, (size_t)n);
    return (Str){out, n};
}

// --- identifiers -------------------------------------------------------------

// Names differing only in case or underscores collide once they become enum
// members or macro names.
static bool same_ident(Str a, Str b)
{
    ptrdiff_t i = 0, j = 0;
    for (;;) {
        while (i < a.n && a.p[i] == '_') i++;
        while (j < b.n && b.p[j] == '_') j++;
        if (i == a.n || j == b.n) return i == a.n && j == b.n;
        char x = a.p[i], y = b.p[j];
        if (x >= 'A' && x <= 'Z') x = (char)(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = (char)(y - 'A' + 'a');
        if (x != y) return false;
        i++;
        j++;
    }
}

static bool is_c_keyword(Str s)
{
    static const char *kw[] = {
        // C++ as well: the header is declared extern "C" and so has to parse
        // as C++, where these are keywords too.
        "and", "and_eq", "asm", "bitand", "bitor", "catch", "class", "compl",
        "const_cast", "decltype", "delete", "dynamic_cast", "explicit",
        "export", "friend", "mutable", "namespace", "new", "not", "not_eq",
        "operator", "or", "or_eq", "private", "protected", "public",
        "reinterpret_cast", "static_cast", "template", "this", "throw", "try",
        "typeid", "typename", "using", "virtual", "wchar_t", "xor", "xor_eq",
        "alignas","alignof","auto","bool","break","case","char","const",
        "constexpr","continue","default","do","double","else","enum","extern",
        "false","float","for","goto","if","inline","int","long","nullptr",
        "register","restrict","return","short","signed","sizeof","static",
        "static_assert","struct","switch","thread_local","true","typedef",
        "typeof","union","unsigned","void","volatile","while",
    };
    for (size_t i = 0; i < sizeof kw / sizeof *kw; i++)
        if (str_eq(s, str_from(kw[i]))) return true;
    return false;
}

// MCP carries keys like "io.modelcontextprotocol/serverInfo", and "enum" is
// both a property name in its elicitation schemas and a C keyword.
static Str cname_of(Arena *a, Str json)
{
    Sb b = sb_new(a);
    for (ptrdiff_t i = 0; i < json.n; i++) {
        char c = json.p[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_';
        sb_ch(&b, ok ? c : '_');
    }
    Str out = sb_done(&b, a);
    if (out.n == 0) return S("_");
    // C reserves __x and _X everywhere, so those need a letter in front. A
    // single underscore then lowercase is reserved only at file scope, and
    // these are struct members, so _meta and its like are left alone -- MCP
    // uses them throughout. A digit cannot lead an identifier at all.
    bool reserved = out.p[0] == '_' && out.n > 1 &&
                    (out.p[1] == '_' || (out.p[1] >= 'A' && out.p[1] <= 'Z'));
    if (reserved) out = str_cat(a, S("m"), out);
    else if (out.p[0] >= '0' && out.p[0] <= '9') out = str_cat(a, S("_"), out);
    if (is_c_keyword(out)) out = str_cat(a, out, S("_"));

    // Members a generated struct or tuple declares itself, and the handful of
    // macro names a system header is most likely to have claimed.
    static const char *taken[] = {
        "has", "is_null", "extra", "raw", "rest",
        "NULL", "EOF", "errno", "stdin", "stdout", "stderr", "I", "complex",
        "INT_MAX", "INT_MIN", "SEEK_SET", "SEEK_CUR", "SEEK_END", "BUFSIZ",
    };
    for (size_t i = 0; i < sizeof taken / sizeof *taken; i++)
        if (str_eq(out, str_from(taken[i]))) return str_cat(a, out, S("_"));
    return out;
}

// SCREAMING_SNAKE for enum members, from an arbitrary JSON string value.
static Str enum_member_name(Arena *a, Str value)
{
    Sb   b    = sb_new(a);
    bool last_us = true;
    for (ptrdiff_t i = 0; i < value.n; i++) {
        char c = value.p[i];
        if (c >= 'a' && c <= 'z')      { sb_ch(&b, (char)(c - 'a' + 'A')); last_us = false; }
        else if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
                                       { sb_ch(&b, c); last_us = false; }
        else if (!last_us)             { sb_ch(&b, '_'); last_us = true; }
    }
    Str out = sb_done(&b, a);
    if (out.n == 0) return S("EMPTY");
    if (out.p[0] >= '0' && out.p[0] <= '9') out = str_cat(a, S("N"), out);
    return out;
}

// --- $ref --------------------------------------------------------------------

// --- cache -------------------------------------------------------------------

static TypeId *cache_slot(L *l, const struct JsSchema *node)
{
    uint64_t h = (uint64_t)(uintptr_t)node * 0x9E3779B97F4A7C15u;
    int32_t  i = (int32_t)((h >> 32) & (CACHE_SLOTS - 1));
    for (;;) {
        if (!l->cache[i].node || l->cache[i].node == node) {
            l->cache[i].node = node;
            return &l->cache[i].id;
        }
        i = (i + 1) & (CACHE_SLOTS - 1);
    }
}

// --- helpers -----------------------------------------------------------------

static Str path_child(L *l, Str path, Str seg)
{
    return str_cat(l->a, str_cat(l->a, path, S("/")), seg);
}

static Str path_index(L *l, Str path, int32_t i)
{
    Sb b = sb_new(l->a);
    sb_str(&b, path);
    sb_ch(&b, '/');
    sb_i64(&b, i);
    return sb_done(&b, l->a);
}

static bool type_is(const struct JsObject *o, enum JsSimpleTypes want)
{
    if (o->type.kind == JS_OBJECT_TYPE_SIMPLE_TYPES)
        return o->type.simple_types == want;
    if (o->type.kind != JS_OBJECT_TYPE_ARRAY) return false;
    for (uint32_t i = 0; i < o->type.array.n; i++)
        if (o->type.array.v[i] == want) return true;
    return false;
}

// How each member of `type` is spelled, for the paths and branch names a type
// array turns into. In declaration order, which is the order js.h assigns.
static Str type_name(enum JsSimpleTypes t)
{
    // Designated, not positional: the generated enum reserves 0 for unset, and
    // a table keyed by order silently shifts the next time one is renumbered.
    static const Str names[] = {
        [JS_SIMPLE_TYPES_ARRAY]   = S("array"),
        [JS_SIMPLE_TYPES_BOOLEAN] = S("boolean"),
        [JS_SIMPLE_TYPES_INTEGER] = S("integer"),
        [JS_SIMPLE_TYPES_NULL]    = S("null"),
        [JS_SIMPLE_TYPES_NUMBER]  = S("number"),
        [JS_SIMPLE_TYPES_OBJECT]  = S("object"),
        [JS_SIMPLE_TYPES_STRING]  = S("string"),
    };
    return names[t];
}

static bool schema_is_nullable(const struct JsSchema *schema)
{
    // A null inside anyOf/oneOf is kept as a branch of the union, so it needs
    // no bit on the field.
    const struct JsObject *o = keywords(schema);
    return o->nullable /* OpenAPI 3.0 */ || type_is(o, JS_SIMPLE_TYPES_NULL);
}

static uint32_t hex4(const char *p)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i];
        v = v * 16 + (uint32_t)(c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10);
    }
    return v;
}

// UTF-8 for one code point, returning how many bytes it took.
static ptrdiff_t utf8_put(char *w, uint32_t cp)
{
    if (cp < 0x80) {
        w[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        w[0] = (char)(0xC0 | cp >> 6);
        w[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        w[0] = (char)(0xE0 | cp >> 12);
        w[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        w[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    w[0] = (char)(0xF0 | cp >> 18);
    w[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    w[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    w[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

// An `enum` value or a `const` arrives as the bytes of a JSON string: checked
// by the decoder, but neither unquoted nor unescaped. No escape is shorter than
// what it stands for, so the text it decodes to fits in the span it came from.
static Str unquote(Arena *a, struct JsRaw raw)
{
    Str in = {(char *)raw.p + 1, (ptrdiff_t)raw.n - 2};
    if (!memchr(in.p, '\\', (size_t)in.n)) return in;

    char     *out = New(a, char, in.n);
    ptrdiff_t w   = 0;
    for (ptrdiff_t i = 0; i < in.n; i++) {
        if (in.p[i] != '\\') { out[w++] = in.p[i]; continue; }
        switch (in.p[++i]) {
        case 'b': out[w++] = '\b'; break;
        case 'f': out[w++] = '\f'; break;
        case 'n': out[w++] = '\n'; break;
        case 'r': out[w++] = '\r'; break;
        case 't': out[w++] = '\t'; break;
        case 'u': {
            uint32_t cp = hex4(in.p + i + 1);
            i += 4;
            if (cp >= 0xD800 && cp <= 0xDBFF) { // surrogate pair
                cp = 0x10000 + ((cp - 0xD800) << 10)
                   + (hex4(in.p + i + 3) - 0xDC00);
                i += 6;
            }
            w += utf8_put(out + w, cp);
            break;
        }
        default: out[w++] = in.p[i]; break; // a quote, backslash or solidus
        }
    }
    return (Str){out, w};
}

// A `const` number, from its bytes: the value, and whether it was written as an
// integer, which is what decides between a C integer and a double.
static double const_num(struct JsRaw raw, bool *is_int)
{
    *is_int = true;
    for (uint32_t i = 0; i < raw.n; i++)
        if (raw.p[i] == '.' || raw.p[i] == 'e' || raw.p[i] == 'E')
            *is_int = false;
    return strtod(raw.p, nullptr);
}

// OpenAPI spells integer and float widths as `format`, and it is the only
// trustworthy source for them: 7,500+ occurrences across the GitHub, Stripe and
// Kubernetes schemas, against which inferring a width from minimum/maximum
// would silently change struct layout whenever a bound moved.
static NumRepr num_repr_of(const struct JsObject *o, bool is_integer)
{
    Str f = str_of(o->format);
    if (str_eq(f, S("int32")))     return NUM_I32;
    if (str_eq(f, S("int64")))     return NUM_I64;
    if (str_eq(f, S("uint32")))    return NUM_U32;
    if (str_eq(f, S("uint64")))    return NUM_U64;
    if (str_eq(f, S("float")))     return NUM_F32;
    if (str_eq(f, S("double")))    return NUM_F64;
    // Stripe timestamps: seconds since the epoch, and they must not land in a
    // double.
    if (str_eq(f, S("unix-time"))) return NUM_I64;
    return is_integer ? NUM_I64 : NUM_F64;
}

static Str doc_of(const struct JsSchema *schema)
{
    return str_of(keywords(schema)->description);
}

// --- object accumulation -----------------------------------------------------

// allOf in the wild is refinement: a $ref to a base plus a narrowing overlay.
// Flattening it means walking every branch and letting later ones win.
typedef struct {
    struct JsSchema **prop_schema;
    Str       *prop_name;
    // The base URI in force where each property was found. A member collected
    // from another document resolves its own references against that
    // document, not against whichever schema pulled it in.
    Str       *prop_base;
    int32_t    nprops, cap;

    Str       *required;
    int32_t    nreq, reqcap;

    struct JsSchema  *additional; // last additionalProperties seen

    struct JsSchema  *pattern_value; // the first patternProperties value schema
    Str        pattern_base;
    int32_t    n_patterns;
} Acc;

static void acc_put(Acc *acc, Str name, struct JsSchema *schema, Str base)
{
    for (int32_t i = 0; i < acc->nprops; i++) {
        if (!str_eq(acc->prop_name[i], name)) continue;
        acc->prop_schema[i] = schema;
        acc->prop_base[i]   = base;
        return;
    }
    if (acc->nprops == acc->cap) die("object with more than %d properties", acc->cap);
    acc->prop_name[acc->nprops]   = name;
    acc->prop_schema[acc->nprops] = schema;
    acc->prop_base[acc->nprops]   = base;
    acc->nprops++;
}

static void acc_require(Acc *acc, Str name)
{
    for (int32_t i = 0; i < acc->nreq; i++)
        if (str_eq(acc->required[i], name)) return;
    if (acc->nreq == acc->reqcap) die("object with more than %d required keys", acc->reqcap);
    acc->required[acc->nreq++] = name;
}

// `conditional` means the members found here belong to a branch that may not
// apply, so they join as optional however that branch marks them.
static void collect(L *l, struct JsSchema *schema, Acc *acc, int depth, Str base,
                    bool conditional)
{
    if (depth > 64) die("subschemas nested too deep");
    if (schema->kind != JS_SCHEMA_OBJECT) return;
    const struct JsObject *o = schema->object;

    Str id = str_of(o->_id);
    if (id.n) base = uri_resolve(l->a, base, id);

    Str ref = str_of(o->_ref);
    if (ref.n) {
        Str       inner;
        struct JsSchema *target = refs_find(l->refs, ref, base, &inner);
        collect(l, target, acc, depth + 1, inner, conditional);
    }
    Str dref = str_of(o->_dynamicRef);
    if (dref.n) {
        Str       inner;
        struct JsSchema *target = refs_find_dynamic(l->refs, dref, &inner);
        collect(l, target, acc, depth + 1, inner.n ? inner : base, conditional);
    }

    if (o->allOf)
        for (uint32_t i = 0; i < o->allOf->n; i++)
            collect(l, o->allOf->v[i], acc, depth + 1, base, conditional);

    // then/else and dependentSchemas describe shapes a document may also have.
    // A generated struct cannot be conditional, so their members are merged in
    // as optional -- the condition itself stays a validation matter.
    if (o->then)  collect(l, o->then,  acc, depth + 1, base, true);
    if (o->else_) collect(l, o->else_, acc, depth + 1, base, true);
    if (o->dependentSchemas)
        for (uint32_t i = 0; i < o->dependentSchemas->n; i++)
            collect(l, o->dependentSchemas->v[i].v, acc, depth + 1, base, true);

    if (o->properties)
        for (uint32_t i = 0; i < o->properties->n; i++)
            acc_put(acc, str_of(o->properties->v[i].k),
                    o->properties->v[i].v, base);

    if (!conditional)
        for (uint32_t i = 0; i < o->required.n; i++)
            acc_require(acc, str_of(o->required.v[i]));

    if (o->additionalProperties) acc->additional = o->additionalProperties;

    // patternProperties types members the schema does not name individually.
    // Matching the pattern needs a regex, which this does not have, so the
    // members land with the undeclared ones and keep their declared value type.
    if (o->patternProperties && o->patternProperties->n > 0) {
        acc->pattern_value = o->patternProperties->v[0].v;
        acc->pattern_base  = base;
        acc->n_patterns   += (int32_t)o->patternProperties->n;
    }
}

static bool is_required(const Acc *acc, Str name)
{
    for (int32_t i = 0; i < acc->nreq; i++)
        if (str_eq(acc->required[i], name)) return true;
    return false;
}

// --- lowering ----------------------------------------------------------------

// An enum of strings becomes a C enum. Anything else -- numbers, mixed kinds --
// leaves the type to `type` and stays a validation matter, because there is no
// C type whose values are "1, 2 or 3".
static bool all_strings(const struct JsObject *o)
{
    for (uint32_t i = 0; i < o->enum_.n; i++)
        if (o->enum_.v[i].p[0] != '"') return false;
    return true;
}

// Whether names[i] collides with an earlier one.
static bool enum_name_taken(const Type *t, int32_t i)
{
    for (int32_t j = 0; j < i; j++)
        if (same_ident(t->en.names[j], t->en.names[i])) return true;
    return false;
}

static void lower_enum(L *l, Type *t, const struct JsObject *o)
{
    t->kind     = T_ENUM;
    t->en.n     = (int32_t)o->enum_.n;
    t->en.names = New(l->a, Str, t->en.n);
    t->en.values= New(l->a, Str, t->en.n);
    for (int32_t i = 0; i < t->en.n; i++) {
        t->en.values[i] = unquote(l->a, o->enum_.v[i]);
        Str bare = enum_member_name(l->a, t->en.values[i]);

        // Distinct values can reduce to the same identifier, and NONE is spoken
        // for by the reserved zero, so a name already taken is numbered.
        t->en.names[i] = bare;
        for (int32_t suffix = 2; enum_name_taken(t, i); suffix++) {
            Sb b = sb_new(l->a);
            sb_str(&b, bare);
            sb_ch(&b, '_');
            sb_i64(&b, suffix);
            t->en.names[i] = sb_done(&b, l->a);
        }
    }
}

static void lower_tuple(L *l, TypeId id, const struct JsObject *o,
                        const struct JsSchemaArray *prefix, Str path, Str base)
{
    Field *fields = New(l->a, Field, prefix->n);
    for (int32_t i = 0; i < (int32_t)prefix->n; i++) {
        Sb b = sb_new(l->a);
        sb_ch(&b, '_');
        sb_i64(&b, i);
        Str name = sb_done(&b, l->a);
        fields[i] = (Field){
            .json     = name,
            .cname    = name,
            .doc      = doc_of(prefix->v[i]),
            .type     = lower(l, prefix->v[i],
                              path_index(l, path_child(l, path, S("prefixItems")), i),
                              base),
            .required = true,
        };
    }

    // `items` applies to whatever follows the prefix; `false` there means the
    // tuple is exactly this long.
    struct JsSchema *items = o->items;
    TypeId    rest  = NO_TYPE;
    if (items && !(items->kind == JS_SCHEMA_BOOLEAN && !items->boolean))
        rest = lower(l, items, path_child(l, path, S("items")), base);

    Type *t      = ir_at(l->ir, id);
    t->kind      = T_TUPLE;
    t->tup.fields = fields;
    t->tup.n     = (int32_t)prefix->n;
    t->tup.rest  = rest;
}

static void lower_array(L *l, TypeId id, const struct JsObject *o, Str path, Str base)
{
    if (o->prefixItems && o->prefixItems->n > 0) {
        lower_tuple(l, id, o, o->prefixItems, path, base);
        return;
    }

    TypeId elem = o->items
                      ? lower(l, o->items, path_child(l, path, S("items")), base)
                      : NO_TYPE;
    if (elem == NO_TYPE) { // untyped array: keep the bytes
        elem = ir_add(l->ir, T_RAW);
        ir_at(l->ir, elem)->path = path_child(l, path, S("items"));
        ir_at(l->ir, elem)->uses = 1;
    }
    Type *t          = ir_at(l->ir, id);
    t->kind          = T_ARRAY;
    t->arr.elem      = elem;
    t->arr.min_items = o->has.minItems ? o->minItems : 0;
    t->arr.max_items = o->has.maxItems ? o->maxItems : -1;
}

// A two-branch union of some type and null, on a member, is better spelled as
// that type plus the member's null bit.
static TypeId without_null(L *l, TypeId id)
{
    Type *t = ir_at(l->ir, id);
    if (t->kind != T_UNION || t->un.n != 2 || t->name.n) return NO_TYPE;

    TypeId other = NO_TYPE;
    bool   saw_null = false;
    for (int32_t i = 0; i < 2; i++) {
        if (ir_at(l->ir, t->un.variants[i].type)->kind == T_NULL) saw_null = true;
        else other = t->un.variants[i].type;
    }
    return saw_null ? other : NO_TYPE;
}

static void lower_object(L *l, TypeId id, struct JsSchema *schema, Str path, Str base)
{
    // Scratch must be its own arena, not a copy of the persistent one: the
    // property walk below allocates types, names and paths that have to
    // outlive this call, and those would land on top of the accumulator.
    // Save and restore gives the recursion a stack discipline.
    Arena saved = l->scratch;
    Acc   acc = {
        .cap          = 256,
        .reqcap       = 256,
        .prop_schema  = New(&l->scratch, struct JsSchema *, 256),
        .prop_name    = New(&l->scratch, Str,    256),
        .prop_base    = New(&l->scratch, Str,    256),
        .required     = New(&l->scratch, Str,    256),
    };
    collect(l, schema, &acc, 0, base, false);

    bool open_bag = false, closed = false;
    TypeId extra  = NO_TYPE;

    if (acc.pattern_value) {
        if (acc.n_patterns > 1)
            warn("%.*s: %d patternProperties, so undeclared members take the "
                 "first one's type", (int)path.n, path.p, acc.n_patterns);
        extra = lower(l, acc.pattern_value,
                      path_child(l, path, S("patternProperties")),
                      acc.pattern_base);
    }
    if (acc.additional) {
        struct JsSchema *ap = acc.additional;
        if (ap->kind == JS_SCHEMA_BOOLEAN) {
            open_bag = ap->boolean;
            closed   = !ap->boolean;
        } else if (no_keywords(ap->object)) {
            open_bag = true; // an object with no keywords constrains nothing
        } else {
            extra = lower(l, ap, path_child(l, path, S("additionalProperties")),
                          base);
        }
    }

    // No declared properties and nothing to type the values with: an opaque
    // bag. k8s RawExtension, DAP `body`, MCP `_meta` all land here, and a span
    // of the original bytes serves them better than a parse would.
    if (acc.nprops == 0 && extra == NO_TYPE) {
        Type *t = ir_at(l->ir, id);
        t->kind = closed ? T_STRUCT : T_RAW;
        if (closed) t->st.closed = true;
        l->scratch = saved;
        return;
    }

    // Values typed but no declared properties: a real dictionary.
    if (acc.nprops == 0 && extra != NO_TYPE) {
        Type *t    = ir_at(l->ir, id);
        t->kind    = T_MAP;
        t->map.val = extra;
        l->scratch = saved;
        return;
    }

    Field *fields = New(l->a, Field, acc.nprops);
    for (int32_t i = 0; i < acc.nprops; i++) {
        Str                    name = acc.prop_name[i];
        struct JsSchema       *sub  = acc.prop_schema[i];
        const struct JsObject *so   = keywords(sub);
        fields[i] = (Field){
            .json         = name,
            .cname        = cname_of(l->a, name),
            .doc          = doc_of(sub),
            .type         = lower(l, sub, path_child(l, path_child(l, path, S("properties")), name),
                                  acc.prop_base[i]),
            .required     = is_required(&acc, name),
            .nullable     = schema_is_nullable(sub),
            .deprecated   = so->deprecated,
            .read_only    = so->readOnly,
            .write_only   = so->writeOnly,
            .default_json = (Str){(char *)so->default_.p, so->default_.n},
        };

        TypeId bare = without_null(l, fields[i].type);
        if (bare != NO_TYPE) {
            fields[i].type     = bare;
            fields[i].nullable = true;
            ir_at(l->ir, bare)->uses++;
        }
    }

    // Two members can sanitise to the same identifier, so later collisions
    // are numbered.
    for (int32_t i = 0; i < acc.nprops; i++) {
        for (int32_t j = 0; j < i; j++) {
            if (!same_ident(fields[i].cname, fields[j].cname)) continue;
            for (int32_t suffix = 2;; suffix++) {
                Sb b = sb_new(l->a);
                sb_str(&b, fields[i].cname);
                sb_ch(&b, '_');
                sb_i64(&b, suffix);
                Str candidate = sb_done(&b, l->a);
                bool taken = false;
                for (int32_t k = 0; k < i; k++)
                    if (same_ident(fields[k].cname, candidate)) taken = true;
                if (!taken) {
                    fields[i].cname = candidate;
                    break;
                }
            }
            break;
        }
    }

    Type *t = ir_at(l->ir, id);
    t->kind        = T_STRUCT;
    t->st.fields   = fields;
    t->st.n        = acc.nprops;
    t->st.extra    = extra;
    t->st.closed   = closed;
    // Properties *and* an open bag: keep the whole object so a proxy can echo
    // what it did not understand. Kubernetes says the same thing its own way.
    t->st.keep_raw = open_bag ||
                     keywords(schema)->x_kubernetes_preserve_unknown_fields;
    l->scratch     = saved;
}

// OpenAPI `discriminator`, in both spellings seen in the wild: the Swagger 2
// bare string (Kubernetes) and the OpenAPI 3 object with an optional mapping
// from tag value to branch (GitHub). Rare -- about 25 occurrences across the
// surveyed schemas -- but decisive, because it settles unions that no amount of
// structural reasoning can.
static void apply_discriminator(L *l, TypeId id, const struct JsObject *parent, Str base)
{
    const struct JsObject_Discriminator *d = &parent->discriminator;
    Type                         *t = ir_at(l->ir, id);

    if (d->kind == JS_OBJECT_DISCRIMINATOR_STRING) {
        t->un.disc_prop = str_of(d->string);
        return;
    }
    if (d->kind != JS_OBJECT_DISCRIMINATOR_OBJECT_DISCRIMINATOR_ALT) return;

    const struct JsObject_Discriminator_Alt *alt = &d->object_discriminator_alt;
    if (alt->propertyName) t->un.disc_prop = str_of(alt->propertyName);

    for (uint32_t i = 0; i < alt->mapping.n; i++) {
        Str    mbase;
        TypeId want = *cache_slot(
            l, refs_find(l->refs, str_of(alt->mapping.v[i].v), base, &mbase));
        if (want == NO_TYPE) continue;
        for (int32_t v = 0; v < t->un.n; v++)
            if (t->un.variants[v].type == want)
                t->un.variants[v].disc_value = str_of(alt->mapping.v[i].k);
    }
}

static void lower_union(L *l, TypeId id, const struct JsSchemaArray *alts, Str path,
                        Str base)
{
    Variant *vs = New(l->a, Variant, alts->n);
    int32_t  n  = 0;
    for (int32_t i = 0; i < (int32_t)alts->n; i++) {
        struct JsSchema *branch = alts->v[i];
        TypeId bt = lower(l, branch, path_index(l, path_child(l, path, S("anyOf")), i), base);
        vs[n++] = (Variant){.type = bt, .doc = doc_of(branch)};
    }
    Type *t = ir_at(l->ir, id);
    t->kind        = T_UNION;
    t->un.variants = vs;
    t->un.n        = n;
}

// A bare `type` array like ["string","integer"] is a union over scalars,
// discriminated at decode time by the JSON token itself.
static void lower_type_array(L *l, TypeId id, struct JsSchema *node, Str path, Str base)
{
    const struct JsObject *o = node->object;
    Variant        *vs = New(l->a, Variant, o->type.array.n);
    int32_t         n  = 0;
    for (uint32_t i = 0; i < o->type.array.n; i++) {
        Str ty = type_name(o->type.array.v[i]);

        Str    bpath = path_child(l, path, ty);
        TypeId bt    = ir_add(l->ir, T_RAW);
        ir_at(l->ir, bt)->path = bpath;
        ir_at(l->ir, bt)->uses = 1;

        // "object" and "array" mean this same node read as that kind. The
        // 2020-12 meta-schema says ["object","boolean"]: a schema is either an
        // object with schema members or a bare true/false.
        switch (o->type.array.v[i]) {
        case JS_SIMPLE_TYPES_OBJECT:
            lower_object(l, bt, node, bpath, base);
            break;
        case JS_SIMPLE_TYPES_ARRAY:
            lower_array(l, bt, o, bpath, base);
            break;
        case JS_SIMPLE_TYPES_NULL:
            ir_at(l->ir, bt)->kind = T_NULL;
            break;
        case JS_SIMPLE_TYPES_STRING:
            ir_at(l->ir, bt)->kind = T_STR;
            break;
        case JS_SIMPLE_TYPES_BOOLEAN:
            ir_at(l->ir, bt)->kind = T_BOOL;
            break;
        case JS_SIMPLE_TYPES_INTEGER:
        case JS_SIMPLE_TYPES_NUMBER: {
            bool is_int = o->type.array.v[i] == JS_SIMPLE_TYPES_INTEGER;
            ir_at(l->ir, bt)->kind     = is_int ? T_INT : T_NUM;
            ir_at(l->ir, bt)->num.repr = num_repr_of(o, is_int);
            break;
        }
        }
        vs[n++] = (Variant){.type = bt, .cname = ty};
    }
    if (n == 1) { // e.g. ["string","null"], or ["object"]
        Type *only = ir_at(l->ir, vs[0].type);
        Type *t    = ir_at(l->ir, id);
        Type  keep = *t;
        *t          = *only;
        t->path     = keep.path;
        t->uses     = keep.uses;
        t->is_def   = keep.is_def;
        t->name     = keep.name;
        t->doc      = keep.doc;
        t->aliases  = keep.aliases;
        t->n_aliases = keep.n_aliases;
        return;
    }
    Type *t        = ir_at(l->ir, id);
    t->kind        = T_UNION;
    t->un.variants = vs;
    t->un.n        = n;
}

static TypeId lower(L *l, struct JsSchema *node, Str path, Str base)
{
    if (node->kind == JS_SCHEMA_BOOLEAN) {
        // `true`/`false` as a schema: accept anything / accept nothing.
        TypeId id = ir_add(l->ir, T_RAW);
        ir_at(l->ir, id)->path = path;
        ir_at(l->ir, id)->uses = 1;
        return id;
    }
    const struct JsObject *o = node->object;

    // An $id here rebases every reference below it.
    Str self = str_of(o->_id);
    if (self.n) base = uri_resolve(l->a, base, self);

    // A lone reference is followed to its target, so that the target's own
    // identity, name and cycle membership are what get recorded.
    for (int dyn = 0; dyn < 2; dyn++) {
        Str rn = dyn ? str_of(o->_dynamicRef) : str_of(o->_ref);
        if (!rn.n) continue;
        if (o->allOf || o->properties) break;

        Str       inner;
        struct JsSchema *target = dyn ? refs_find_dynamic(l->refs, rn, &inner)
                               : refs_find(l->refs, rn, base, &inner);
        if (target == node) break; // a self reference cannot be followed
        TypeId got = lower(l, target, rn, inner.n ? inner : base);
        ir_at(l->ir, got)->uses++;
        return got;
    }

    TypeId *slot = cache_slot(l, node);
    if (*slot != NO_TYPE) { ir_at(l->ir, *slot)->uses++; return *slot; }

    // Structural dedup, so the same inline shape in twenty places is one type.
    // Re-encoding through the generated encoder keys it on what the dialect
    // describes, in declaration order, whatever order the document wrote.
    Str canonical = encode(l->a, node);
    TypeId existing = ir_lookup(l->ir, canonical);
    if (existing != NO_TYPE) {
        *slot = existing;
        ir_at(l->ir, existing)->uses++;
        return existing;
    }

    // Placeholder first: a $ref that cycles back finds this id and stops.
    TypeId id = ir_add(l->ir, T_RAW);
    *slot     = id;
    ir_intern(l->ir, canonical, id);
    {
        Type *t = ir_at(l->ir, id);
        t->path = path;
        t->doc        = doc_of(node);
        t->uses       = 1;
    }

    // Kubernetes marks these two shapes with extensions rather than with
    // schema keywords, and a CRD-derived schema is full of them.
    if (o->x_kubernetes_int_or_string) {
        Variant *vs = New(l->a, Variant, 2);
        TypeId   si = ir_add(l->ir, T_STR);
        TypeId   ii = ir_add(l->ir, T_INT);
        ir_at(l->ir, si)->path = path;  ir_at(l->ir, si)->uses = 1;
        ir_at(l->ir, ii)->path = path;  ir_at(l->ir, ii)->uses = 1;
        ir_at(l->ir, ii)->num.repr = NUM_I64;
        vs[0] = (Variant){.type = si, .cname = S("string")};
        vs[1] = (Variant){.type = ii, .cname = S("integer")};
        Type *t        = ir_at(l->ir, id);
        t->kind        = T_UNION;
        t->un.variants = vs;
        t->un.n        = 2;
        return id;
    }

    if (o->const_.p) {
        Type *t = ir_at(l->ir, id);
        switch (o->const_.p[0]) {
        case '"':
            // A const string is a one-member enum, which keeps it usable as a
            // discriminator rather than erasing it to a plain string.
            t->kind         = T_ENUM;
            t->en.n         = 1;
            t->en.values    = New(l->a, Str, 1);
            t->en.names     = New(l->a, Str, 1);
            t->en.values[0] = unquote(l->a, o->const_);
            t->en.names[0]  = enum_member_name(l->a, t->en.values[0]);
            return id;
        case 't':
        case 'f':
            t->kind = T_BOOL;
            return id;
        case 'n':
        case '{':
        case '[':
            // A const object, array or null carries no information worth a
            // field of its own; the bytes are kept so it can be echoed.
            t->kind = T_RAW;
            return id;
        default: {
            bool   is_int;
            double v       = const_num(o->const_, &is_int);
            t->kind        = is_int ? T_INT : T_NUM;
            t->num.repr    = num_repr_of(o, is_int);
            t->num.has_min = t->num.has_max = true;
            t->num.min = t->num.max = v;
            return id;
        }
        }
    }
    if (o->enum_.n > 0 && all_strings(o)) {
        lower_enum(l, ir_at(l->ir, id), o);
        return id;
    }
    if (o->anyOf) {
        lower_union(l, id, o->anyOf, path, base);
        apply_discriminator(l, id, o, base);
        return id;
    }
    if (o->oneOf) {
        lower_union(l, id, o->oneOf, path, base);
        apply_discriminator(l, id, o, base);
        return id;
    }

    if (o->type.kind == JS_OBJECT_TYPE_ARRAY) {
        lower_type_array(l, id, node, path, base);
        return id;
    }

    if (o->allOf || o->properties || type_is(o, JS_SIMPLE_TYPES_OBJECT) ||
        o->additionalProperties) {
        lower_object(l, id, node, path, base);
        return id;
    }

    if (type_is(o, JS_SIMPLE_TYPES_ARRAY) || o->prefixItems) {
        lower_array(l, id, o, path, base);
        return id;
    }

    Type *t = ir_at(l->ir, id);
    if (type_is(o, JS_SIMPLE_TYPES_STRING)) {
        t->kind = str_eq(str_of(o->format), S("byte")) ? T_BYTES : T_STR;
        return id;
    }
    if (type_is(o, JS_SIMPLE_TYPES_INTEGER) ||
        type_is(o, JS_SIMPLE_TYPES_NUMBER)) {
        bool is_int = type_is(o, JS_SIMPLE_TYPES_INTEGER);
        t->kind     = is_int ? T_INT : T_NUM;
        t->num.repr = num_repr_of(o, is_int);
        if (o->has.minimum) { t->num.has_min = true; t->num.min = o->minimum; }
        if (o->has.maximum) { t->num.has_max = true; t->num.max = o->maximum; }
        return id;
    }
    if (type_is(o, JS_SIMPLE_TYPES_BOOLEAN)) {
        t->kind = T_BOOL;
        return id;
    }
    if (type_is(o, JS_SIMPLE_TYPES_NULL)) {
        t->kind = T_NULL;
        return id;
    }

    t->kind = T_RAW; // no `type`, no shape: opaque
    return id;
}

// --- entry -------------------------------------------------------------------

// Type names the runtime defines under the same prefix. A definition called
// Str or Arena would generate a header that does not compile.
static bool runtime_owns(Str bare)
{
    static const char *mine[] = {"Str", "Bytes", "Raw", "Arena", "Err", "Heap",
                                 "Dec", "Enc", "Count", "Mark", "Block"};
    for (size_t i = 0; i < sizeof mine / sizeof *mine; i++)
        if (str_eq(bare, str_from(mine[i]))) return true;
    return false;
}

static Str def_cname(Arena *a, Str prefix, Str name)
{
    Sb   b     = sb_new(a);
    bool upper = true;
    for (ptrdiff_t k = 0; k < name.n; k++) {
        char c = name.p[k];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9');
        if (!ok) {
            upper = true;
            continue;
        }
        if (upper && c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        sb_ch(&b, c);
        upper = false;
    }

    Str bare = sb_done(&b, a);
    if (runtime_owns(bare)) bare = str_cat(a, bare, S("_"));
    return str_cat(a, prefix, bare);
}


void schema_lower(Ir *ir, struct JsSchema *root, Str base, Refs *refs)
{
    Arena *a = ir->a;
    L l = {
        .ir      = ir,
        .a       = a,
        .refs    = refs,
        .cache   = New(a, typeof(*l.cache), CACHE_SLOTS),
        .scratch = arena_new(1 << 22),
    };
    const struct JsObject *o = keywords(root);

    // Named definitions first, so they own their names and so later $refs hit
    // an already-lowered type. $defs and definitions decode to the same two
    // arrays under two names.
    for (int pass = 0; pass < 2; pass++) {
        const struct JsProperties *defs = pass ? (const struct JsProperties *)o->definitions
                                        : (const struct JsProperties *)o->_defs;
        if (!defs) continue;
        for (uint32_t i = 0; i < defs->n; i++) {
            Str   name = str_of(defs->v[i].k);
            Str   path = str_cat(a, pass ? S("#/definitions/") : S("#/$defs/"), name);
            TypeId id  = lower(&l, defs->v[i].v, path, base);
            Type  *t   = ir_at(ir, id);
            t->is_def  = true;

            Str cname = def_cname(a, ir->prefix, name);
            // Identical definitions share one type; the extra names become
            // typedefs. The type's own path picks the real name, so a
            // definition that is only a $ref to another does not claim it by
            // appearing earlier.
            if (t->name.n == 0) {
                t->name = cname;
            } else if (!str_eq(t->name, cname)) {
                if (str_eq(path, t->path)) {
                    ir_add_alias(ir, id, t->name);
                    t->name = cname;
                } else {
                    ir_add_alias(ir, id, cname);
                }
            }
        }
    }

    // A root schema that is itself a type, named from the last segment of its
    // $id: .../2020-12/schema becomes <prefix>Schema. A union tag of zero is no
    // branch at all, so `type` is present exactly when the tag is set.
    if (o->type.kind || o->properties || o->anyOf ||
        o->allOf) {
        TypeId id = lower(&l, root, S("#"), base);
        Type  *t  = ir_at(ir, id);
        t->is_def = true;
        if (t->name.n == 0) {
            ptrdiff_t cut = base.n;
            while (cut > 0 && base.p[cut - 1] != '/' && base.p[cut - 1] != ':') cut--;
            Str leaf = str_cut(base, cut);
            t->name = leaf.n ? def_cname(a, ir->prefix, leaf)
                             : str_cat(a, ir->prefix, S("Root"));
        }
    }

    ir_mark_cycles(ir);
    ir_assign_names(ir);
    ir_plan_dispatch(ir);
}
