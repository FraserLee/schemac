#include "schemac.h"

#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    Ir   *ir;
    Arena *a;
    Sb    b;
    Str   prefix; // the schema's own types, e.g. Mcp or nothing
    Str   tag; // its enumerators, e.g. MCP_ or nothing
    Str   screaming; // public macros, e.g. MCP
    Str   mac; // internal macros, e.g. SCHEMAC__MCP
    bool *done;
} E;

// --- names -------------------------------------------------------------------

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

// TextContent -> TEXT_CONTENT; JSONRPCRequest -> JSONRPC_REQUEST.
static Str to_screaming(Arena *a, Str s)
{
    Sb   b    = sb_new(a);
    bool gap  = false; // an underscore is owed before the next character
    for (ptrdiff_t i = 0; i < s.n; i++) {
        char c = s.p[i];
        bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                     (c >= '0' && c <= '9');
        if (!alnum) { gap = b.len > 0; continue; }

        if (c >= 'A' && c <= 'Z' && i > 0) {
            char prev = s.p[i - 1];
            bool prev_lower = (prev >= 'a' && prev <= 'z') ||
                              (prev >= '0' && prev <= '9');
            bool next_lower = i + 1 < s.n && s.p[i + 1] >= 'a' && s.p[i + 1] <= 'z';
            if (prev_lower || next_lower) gap = b.len > 0;
        }
        if (gap) { sb_ch(&b, '_'); gap = false; }
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        sb_ch(&b, c);
    }
    // Preserve collision-avoidance suffixes: Err_ must not become ERR.
    if (s.n && s.p[s.n - 1] == '_') sb_ch(&b, '_');
    return sb_done(&b, a);
}

// Escape C and C++ keywords in variant member names.
Str schemac_snake(Arena *a, Str s)
{
    Str up = to_screaming(a, s);
    for (ptrdiff_t i = 0; i < up.n; i++)
        if (up.p[i] >= 'A' && up.p[i] <= 'Z') up.p[i] = (char)(up.p[i] - 'A' + 'a');
    return is_c_keyword(up) ? str_cat(a, up, S("_")) : up;
}

// its union member
static Str branch_name(Arena *a, const Variant *v)
{
    if (v->named) return v->cname;
    Str low = schemac_snake(a, v->cname);
    return is_c_macro(low) ? str_cat(a, low, S("_")) : low;
}

// Capitalize after separators; preserve existing case within words.
Str schemac_pascal(Arena *a, Str s)
{
    Sb   b     = sb_new(a);
    bool upper = true;
    for (ptrdiff_t i = 0; i < s.n; i++) {
        char c = s.p[i];
        bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                     (c >= '0' && c <= '9');
        if (!alnum) { upper = true; continue; }
        if (upper && c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        sb_ch(&b, c);
        upper = false;
    }
    return sb_done(&b, a);
}

// without the prefix
static Str bare_name(Ir *ir, Str name)
{
    if (name.n > ir->prefix.n && str_eq((Str){name.p, ir->prefix.n}, ir->prefix))
        return str_cut(name, ir->prefix.n);
    return name;
}

static Names module_names(Ir *ir, Arena *a)
{
    Str screaming = to_screaming(a, ir->module);
    Str lower     = schemac_snake(a, ir->module);
    return (Names){
        .prefix    = ir->prefix,
        .tag       = ir->prefix.n ? str_cat(a, screaming, S("_")) : (Str){0},
        .module    = ir->module,
        .lower     = lower,
        .hook      = str_cat(a, S("schemac_"), lower),
        .screaming = screaming,
        .fn        = str_cat(a, S("schemac__"), lower),
        .mac       = str_cat(a, S("SCHEMAC__"), screaming),
        .ty        = str_cat(a, S("Schemac__"), ir->module),
    };
}

static Str entry_name(Ir *ir, Arena *a, const char *verb, Str what)
{
    if (!ir->prefix.n) return str_fmt(a, "%s_%S", verb, what);
    return str_fmt(a, "%S_%s_%S", schemac_snake(a, ir->module), verb, what);
}

// Entry points: mcp_decode_tool with a prefix, decode_Tool without one.
static Str codec_name(Ir *ir, Arena *a, const char *verb, Str name)
{
    Str bare = bare_name(ir, name);
    return entry_name(ir, a, verb, ir->prefix.n ? schemac_snake(a, bare) : bare);
}

// --- comments ----------------------------------------------------------------

static void spell_out(Sb *b, unsigned char c)
{
    static const char hex[] = "0123456789abcdef";
    sb_fmt(b, "\\x%c%c", hex[c >> 4], hex[c & 15]);
}

// Escape comment terminators, line breaks, and trailing backslashes.
static void emit_comment(Sb *b, Str text)
{
    char prev = 0;
    for (ptrdiff_t i = 0; i < text.n; i++) {
        unsigned char c = (unsigned char)text.p[i];
        if (c < 0x20 || c == 0x7f) { spell_out(b, c); prev = 0; continue; }

        // Clang also splices backslashes followed by trailing spaces.
        if (c == '\\') {
            ptrdiff_t j = i + 1;
            while (j < text.n && text.p[j] == ' ') j++;
            if (j == text.n) { spell_out(b, c); prev = 0; continue; }
        }
        if ((c == '/' && prev == '*') || (c == '*' && prev == '/'))
            sb_ch(b, ' ');
        sb_ch(b, (char)c);
        prev = (char)c;
    }
}

// JSON-escape before %Q applies C escaping. Compare decoded bytes directly.
static Str to_json(Arena *a, Str text)
{
    static const char hex[] = "0123456789abcdef";
    Sb b = sb_new(a);
    for (ptrdiff_t i = 0; i < text.n; i++) {
        unsigned char c = (unsigned char)text.p[i];
        // Preserve the six-byte \u0000 escape; neither parser decodes it.
        if (c == '\\' && text.n - i >= 6 &&
            memcmp(text.p + i + 1, "u0000", 5) == 0) {
            sb_str(&b, (Str){text.p + i, 6});
            i += 5;
            continue;
        }
        switch (c) {
        case '"':  sb_cstr(&b, "\\\""); continue;
        case '\\': sb_cstr(&b, "\\\\"); continue;
        case '\b': sb_cstr(&b, "\\b");  continue;
        case '\f': sb_cstr(&b, "\\f");  continue;
        case '\n': sb_cstr(&b, "\\n");  continue;
        case '\r': sb_cstr(&b, "\\r");  continue;
        case '\t': sb_cstr(&b, "\\t");  continue;
        }
        // Escape control bytes below 0x20; preserve DEL and UTF-8.
        if (c < 0x20) sb_fmt(&b, "\\u00%c%c", hex[c >> 4], hex[c & 15]);
        else          sb_ch(&b, (char)c);
    }
    return sb_done(&b, a);
}

static void emit_doc(E *e, Str doc, const char *indent)
{
    if (doc.n == 0) return;
    ptrdiff_t start = 0;
    for (ptrdiff_t i = 0; i <= doc.n; i++) {
        bool end = i == doc.n;
        if (!end && doc.p[i] != '\n' && doc.p[i] != '\r' &&
            !(i - start > 72 && doc.p[i] == ' ')) continue;
        if (end && i == start) break; // the text ended on a break of its own

        Str line = {doc.p + start, i - start};
        while (line.n && line.p[line.n - 1] == ' ') line.n--;
        sb_fmt(&e->b, line.n ? "%s// " : "%s//", indent);
        emit_comment(&e->b, line);
        sb_ch(&e->b, '\n');
        if (!end && doc.p[i] == '\r' && i + 1 < doc.n && doc.p[i + 1] == '\n') i++;
        start = i + 1;
    }
}

// --- type references ---------------------------------------------------------

static const char *num_ctype(NumRepr r)
{
    switch (r) {
    case NUM_I8:  return "int8_t";
    case NUM_I16: return "int16_t";
    case NUM_I32: return "int32_t";
    case NUM_U8:  return "uint8_t";
    case NUM_U16: return "uint16_t";
    case NUM_U32: return "uint32_t";
    case NUM_U64: return "uint64_t";
    case NUM_F64: return "double";
    case NUM_F32: return "float";
    case NUM_I64: break;
    }
    return "int64_t";
}

static void emit_def(E *e, TypeId id);
static void emit_dep(E *e, const Type *from, TypeId id, bool pointed_to);

// Named composites get definitions and codecs; other types are inline.
static bool has_fn(const Type *t)
{
    return t->name.n && (t->kind == T_STRUCT || t->kind == T_UNION ||
                         t->kind == T_TUPLE || t->kind == T_MAP ||
                         t->kind == T_ARRAY);
}

static void emit_digits(Sb *b, Wide v)
{
    char  tmp[48];
    char *end = tmp + sizeof tmp, *p = end;
    bool  neg = v < 0;
    if (neg) v = -v;
    do { *--p = (char)('0' + (int)(v % 10)); v /= 10; } while (v);
    if (neg) *--p = '-';
    sb_str(b, (Str){p, end - p});
}

// a C literal, of 64 bits at most
static void emit_int(Sb *b, Wide v)
{
    if (v == INT64_MIN) {
        sb_cstr(b, "INT64_MIN");
        return;
    }
    emit_digits(b, v);
    if (v > INT64_MAX) sb_ch(b, 'u');
}

// a tuple that counts its positions
static bool is_short(const Type *t) { return t->tup.min_items < t->tup.n; }

// Always write applied defaults: the reader's default can differ.
static bool is_always_written(const Field *f) { return f->required || f->apply_default; }

// Return the suffix ("", ".p", ".v" or ".kind") of what is zero in an absent member, or
// null if a presence bit is required.
// Null pointers mark absent spans; present empty spans have nonnull pointers.
// Inline structs, and members with no storage, need presence bits.
static const char *absent_at(Ir *ir, const Field *f)
{
    const Type *t = ir_at(ir, f->type);
    if (!ir_stores(ir, f->type)) return nullptr;
    if (f->boxed) return "";
    if (t->cap) return nullptr;
    switch (t->kind) {
    case T_STR:   return "";
    case T_BYTES:
    case T_RAW:   return ".p";
    case T_ARRAY: return ir_stores(ir, t->arr.elem) ? ".v" : nullptr;
    case T_MAP:   return ".v";
    // The encoder refuses zero itself where one must be written.
    case T_ENUM:  return is_always_written(f) ? nullptr : "";
    case T_UNION: return is_always_written(f) ? nullptr : ".kind";
    default:      return nullptr;
    }
}

static bool wants_has(Ir *ir, const Field *f)
{
    return !f->required && !f->apply_default && !f->discard && !absent_at(ir, f);
}

// Emit a member type. Return true if it ends in `*`.
static bool emit_ref(E *e, TypeId id, const char *indent);

// declared T x[N], not as a struct
static bool is_c_array(const Type *t)
{
    return t->cap && (t->kind == T_STR || (t->exact && !t->name.n));
}

static void emit_member(E *e, TypeId id, bool boxed, Str name, const char *indent);

// Declare name, itself a declarator such as *v.
static void emit_decl(E *e, TypeId id, Str name, const char *indent)
{
    Type *t = ir_at(e->ir, id);
    if (is_c_array(t)) {
        Sb b = sb_new(e->a);
        sb_fmt(&b, name.p[0] == '*' ? "(%S)[%l]" : "%S[%l]", name,
               t->kind == T_STR ? t->cap + 1 : t->cap); // and a NUL
        name = sb_done(&b, e->a);
        if (t->kind == T_ARRAY) {
            emit_member(e, t->arr.elem, t->boxed, name, indent);
            return;
        }
    }
    bool ptr = emit_ref(e, id, indent);
    sb_fmt(&e->b, "%s%S", ptr ? "" : " ", name);
}

static void emit_member(E *e, TypeId id, bool boxed, Str name, const char *indent)
{
    emit_decl(e, id, boxed ? str_cat(e->a, S("*"), name) : name, indent);
}

// The smallest count that holds cap, or a slice's.
static int32_t count_bits(int64_t cap)
{
    return !cap || cap > UINT16_MAX ? 32 : cap > UINT8_MAX ? 16 : 8;
}

// its count can exceed its capacity
static bool overfills(const Type *t)
{
    return t->cap && !t->exact && t->cap != UINT8_MAX && t->cap != UINT16_MAX &&
           t->cap != UINT32_MAX;
}

// Name a container's storage: v[N] in place, or *v.
static Str storage(E *e, const Type *t)
{
    if (!t->cap) return S("*v");
    Sb b = sb_new(e->a);
    sb_fmt(&b, "v[%l]", t->cap);
    return sb_done(&b, e->a);
}

static void emit_ctype(Ir *ir, Sb *b, TypeId id, const char *indent)
{
    E e = {.ir = ir, .a = b->a, .b = *b};
    emit_ref(&e, id, indent ? indent : "");
    *b = e.b;
}

static void emit_pairs(E *e, Str entry, TypeId val, bool boxed, Str name,
                       const char *indent)
{
    if (entry.n) {
        sb_fmt(&e->b, "struct %S %S;", entry, name);
        return;
    }
    sb_cstr(&e->b, "struct { const char *k; ");
    if (ir_stores(e->ir, val)) {
        emit_member(e, val, boxed, S("v"), indent);
        sb_cstr(&e->b, "; ");
    }
    sb_fmt(&e->b, "} %S;", name);
}

// Declare where an array's elements are, unless all are one fixed value.
static void emit_elems(E *e, const Type *t, const char *indent)
{
    if (!ir_stores(e->ir, t->arr.elem)) return;
    emit_member(e, t->arr.elem, t->boxed, storage(e, t), indent);
    sb_cstr(&e->b, "; ");
}

static bool emit_ref(E *e, TypeId id, const char *indent)
{
    Type *t = ir_at(e->ir, id);

    // Scalar definitions use their underlying type; retain the name in a comment.
    if (t->name.n) switch (t->kind) {
    case T_ENUM:  sb_fmt(&e->b, "enum %S", t->name);   return false;
    case T_STRUCT:
    case T_TUPLE:
    case T_MAP:
    case T_ARRAY:
    case T_UNION: sb_fmt(&e->b, "struct %S", t->name); return false;
    default: break;
    }

    switch (t->kind) {
    case T_BOOL:  sb_cstr(&e->b, "bool");                     return false;
    case T_NULL:  sb_cstr(&e->b, "char");                     return false;
    case T_INT:
    case T_NUM:   sb_cstr(&e->b, num_ctype(t->num.repr));     return false;
    case T_STR:
        sb_cstr(&e->b, t->cap ? "char" : "const char *");
        return !t->cap;
    case T_BYTES:
        if (t->cap)
            sb_fmt(&e->b, "struct { unsigned char v[%l]; uint%d_t n; }", t->cap,
                   (int)count_bits(t->cap));
        else
            sb_cstr(&e->b, "struct Bytes");
        return false;
    case T_RAW:   sb_cstr(&e->b, "struct Raw");               return false;
    case T_ARRAY:
        sb_cstr(&e->b, "struct { ");
        emit_elems(e, t, indent);
        sb_fmt(&e->b, "uint%d_t n; }", (int)count_bits(t->cap));
        return false;
    case T_MAP:
        sb_cstr(&e->b, "struct { ");
        emit_pairs(e, t->entry, t->map.val, t->boxed, storage(e, t), indent);
        sb_fmt(&e->b, " uint%d_t n; }", (int)count_bits(t->cap));
        return false;
    case T_STRUCT: {
        const char *deeper = str_fmt(e->a, "%s    ", indent).p;
        sb_cstr(&e->b, "struct {\n");
        for (int32_t i = 0; i < t->st.n; i++) {
            Field *f = &t->st.fields[i];
            if (f->discard || !ir_stores(e->ir, f->type)) continue;
            sb_cstr(&e->b, deeper);
            emit_member(e, f->type, f->boxed, f->cname, deeper);
            sb_cstr(&e->b, ";\n");
        }
        sb_fmt(&e->b, "%s}", indent);
        return false;
    }
    case T_TUPLE:
    case T_ENUM:
    case T_UNION:
        die("%s %.*s should have been named",
            t->kind == T_ENUM ? "enum" : t->kind == T_TUPLE ? "tuple" : "union",
            (int)t->path.n, t->path.p);
    }
    return false;
}

// --- definitions -------------------------------------------------------------

static void emit_aliases(E *e, const Type *t)
{
    for (int32_t i = 0; i < t->n_aliases; i++)
        sb_fmt(&e->b, "// %S: $defs alias.\n",
               t->aliases[i].name);
}

// Spell t's struct in a codec.
static Str codec_type(Arena *a, const Type *t)
{
    return str_fmt(a, t->nested_in ? "SCHEMAC__STRUCT %S" : "struct %S", t->name);
}

static bool wants_null(const Field *f) { return f->nullable && !f->discard; }

// Presence bitfields support designated initializers and more than 64 fields.
static void emit_bank(E *e, const Type *t, const char *name, bool nulls, bool apart,
                      const char *in)
{
    bool any = false;
    for (int32_t i = 0; i < t->st.n; i++)
        any |= nulls ? wants_null(&t->st.fields[i])
                     : wants_has(e->ir, &t->st.fields[i]);
    if (!any) return;

    sb_fmt(&e->b, "%s%sstruct {", apart ? "\n" : "", in);
    ptrdiff_t start = (ptrdiff_t)strlen(in) + 8, col = start;
    for (int32_t i = 0; i < t->st.n; i++) {
        Field *f = &t->st.fields[i];
        if (!(nulls ? wants_null(f) : wants_has(e->ir, f))) continue;
        if (col + 11 + f->cname.n > 78) { sb_fmt(&e->b, "\n%s        ", in); col = start; }
        sb_fmt(&e->b, " bool %S : 1;", f->cname);
        col += 11 + f->cname.n;
    }
    sb_fmt(&e->b, " } %s;\n", name);
}

static void emit_bag(E *e, Str entry, TypeId type, Str name, const char *in)
{
    sb_fmt(&e->b, "%sstruct { ", in);
    emit_pairs(e, entry, type, false, S("*v"), in);
    sb_fmt(&e->b, " uint32_t n; } %S;\n", name);
}

typedef enum { NOT_YET, LINE, BLOCK } Emitted;

static void emit_body(E *e, TypeId id, const char *indent);

// Declare a member. Blank lines set one that defines its type apart.
static void emit_field(E *e, const Field *f, Emitted *last, const char *in)
{
    const Type *t   = ir_at(e->ir, f->type);
    Str         doc = f->doc.n || !t->nested_in ? f->doc : t->doc;
    if (*last && (doc.n || *last == BLOCK || t->nested_in)) sb_ch(&e->b, '\n');
    emit_doc(e, doc, in);
    sb_cstr(&e->b, in);
    if (t->nested_in) {
        emit_body(e, f->type, in);
        sb_fmt(&e->b, f->boxed ? " *%S;" : " %S;", f->cname);
    } else {
        emit_member(e, f->type, f->boxed, f->cname, in);
        sb_ch(&e->b, ';');
    }
    *last = t->nested_in ? BLOCK : LINE;
}

// C has no empty struct.
static void emit_nothing(E *e, const char *in)
{
    sb_fmt(&e->b, "%schar none; // holds only constants\n", in);
}

static void emit_struct(E *e, TypeId id, const char *in)
{
    Type   *t     = ir_at(e->ir, id);
    Emitted last  = NOT_YET;
    // Set the bits apart, save in a nested struct that has no other blank line.
    bool    apart = !t->nested_in || t->st.n_routes || t->st.extra != NO_TYPE ||
                    t->st.keep_raw;
    for (int32_t i = 0; i < t->st.n; i++) {
        Field *f = &t->st.fields[i];
        if (f->discard || !ir_stores(e->ir, f->type)) continue;
        emit_field(e, f, &last, in);
        apart |= f->doc.n || last == BLOCK;
        if (f->deprecated)       sb_cstr(&e->b, " // deprecated");
        if (f->read_only)        sb_cstr(&e->b, " // readOnly");
        if (f->write_only)       sb_cstr(&e->b, " // writeOnly");
        if (f->default_json.n) {
            sb_cstr(&e->b, " // default ");
            emit_comment(&e->b, f->default_json);
            if (f->apply_default) sb_cstr(&e->b, ", applied");
        }
        sb_ch(&e->b, '\n');
    }
    if (last && (t->st.n_routes || t->st.extra != NO_TYPE)) sb_ch(&e->b, '\n');
    for (int32_t i = 0; i < t->st.n_routes; i++) {
        sb_fmt(&e->b, "%s// ", in);
        emit_comment(&e->b, t->st.routes[i].pattern);
        sb_ch(&e->b, '\n');
        emit_bag(e, t->st.routes[i].entry, t->st.routes[i].type,
                 t->st.routes[i].cname, in);
    }
    if (t->st.extra != NO_TYPE) emit_bag(e, t->entry, t->st.extra, S("extra"), in);
    if (t->st.keep_raw)
        sb_fmt(&e->b, "\n%s// original JSON object\n"
                      "%sstruct Raw raw;\n", in, in);

    if (!ir_stores(e->ir, id)) emit_nothing(e, in);

    // Required nullable members need null bits but no presence bits.
    emit_bank(e, t, "has", false, apart, in);
    emit_bank(e, t, "is_null", true, apart, in);
}

static void emit_union(E *e, const Type *t, const char *in)
{
    Str up = to_screaming(e->a, bare_name(e->ir, t->name));

    // Reserve tag 0 for uninitialized values; valid branches start at 1.
    sb_fmt(&e->b, "%senum %SKind : uint%d_t {\n", in, t->name,
           t->un.n + 1 <= 256 ? 8 : t->un.n + 1 <= 65536 ? 16 : 32);
    for (int32_t i = 0; i < t->un.n; i++)
        sb_fmt(&e->b, "%s    %S%S_%S%s,\n", in, e->tag, up,
               to_screaming(e->a, t->un.variants[i].cname),
               i ? "" : " = 1");
    sb_fmt(&e->b, "%s} kind;\n", in);
    const char *deeper = str_fmt(e->a, "%s    ", in).p;
    bool        any    = false;
    for (int32_t i = 0; i < t->un.n; i++) {
        const Variant *v = &t->un.variants[i];
        if (!ir_stores(e->ir, v->type)) continue;
        if (!any) sb_fmt(&e->b, "\n%sunion {\n", in);
        any = true;
        sb_cstr(&e->b, deeper);
        emit_member(e, v->type, v->boxed, branch_name(e->a, v), deeper);
        sb_cstr(&e->b, ";\n");
    }
    if (any) sb_fmt(&e->b, "%s};\n", in);
}

static void emit_enum(E *e, const Type *t, const char *in)
{
    Str up = to_screaming(e->a, bare_name(e->ir, t->name));
    for (int32_t i = 0; i < t->en.n; i++) {
        if (t->en.docs) {
            if (i && t->en.docs[i].n) sb_ch(&e->b, '\n');
            emit_doc(e, t->en.docs[i], in);
        }
        sb_fmt(&e->b, "%s%S%S_%S%s, // \"", in, e->tag, up, t->en.names[i],
               i ? "" : " = 1");
        emit_comment(&e->b, t->en.values[i]);
        sb_cstr(&e->b, "\"\n");
    }
}

static void emit_tuple(E *e, TypeId id, const char *in)
{
    Type   *t    = ir_at(e->ir, id);
    Emitted last = NOT_YET;
    for (int32_t i = 0; i < t->tup.n; i++) {
        Field *f = &t->tup.fields[i];
        if (!ir_stores(e->ir, f->type)) continue;
        emit_field(e, f, &last, in);
        sb_ch(&e->b, '\n');
    }
    if (t->tup.rest != NO_TYPE) {
        sb_fmt(&e->b, "\n%s// items after prefixItems\n%sstruct { ", in, in);
        if (ir_stores(e->ir, t->tup.rest)) {
            emit_decl(e, t->tup.rest, S("*v"), in);
            sb_cstr(&e->b, "; ");
        }
        sb_cstr(&e->b, "uint32_t n; } rest;\n");
    }
    if (is_short(t))
        sb_fmt(&e->b, "\n%suint%d_t n; // leading positions present\n", in,
               (int)count_bits(t->tup.n));
    if (!ir_stores(e->ir, id)) emit_nothing(e, in);
}

static void emit_slice(E *e, const Type *t, const char *in)
{
    if (t->kind == T_MAP) {
        sb_cstr(&e->b, in);
        if (t->map.key.n) {
            sb_cstr(&e->b, "// ");
            emit_comment(&e->b, t->map.key);
            sb_fmt(&e->b, "\n%s", in);
        }
        emit_pairs(e, t->entry, t->map.val, t->boxed, storage(e, t), in);
        sb_ch(&e->b, '\n');
    } else if (ir_stores(e->ir, t->arr.elem)) {
        sb_cstr(&e->b, in);
        emit_member(e, t->arr.elem, t->boxed, storage(e, t), in);
        sb_cstr(&e->b, ";\n");
    } else if (t->exact) {
        emit_nothing(e, in);
    }
    if (!t->exact) sb_fmt(&e->b, "%suint%d_t n;\n", in, (int)count_bits(t->cap));
}

// Define a named type, up to its closing brace.
static void emit_body(E *e, TypeId id, const char *indent)
{
    const Type *t  = ir_at(e->ir, id);
    const char *in = str_fmt(e->a, "%s    ", indent).p;
    if (t->kind == T_ENUM)
        // Choose a tag width that fits all values, reserving zero.
        sb_fmt(&e->b, "enum %S : uint%d_t {\n", t->name,
               t->en.n + 1 <= 256 ? 8 : t->en.n + 1 <= 65536 ? 16 : 32);
    else
        sb_fmt(&e->b, "struct %S {\n", t->name);
    switch (t->kind) {
    case T_ENUM:   emit_enum(e, t, in);    break;
    case T_STRUCT: emit_struct(e, id, in); break;
    case T_UNION:  emit_union(e, t, in);   break;
    case T_TUPLE:  emit_tuple(e, id, in);  break;
    default:       emit_slice(e, t, in);   break;
    }
    sb_fmt(&e->b, "%s}", indent);
}

static void emit_banner(E *e, const char *name)
{
    sb_fmt(&e->b, "\n// --- %s ", name);
    for (ptrdiff_t n = (ptrdiff_t)strlen(name) + 8; n < 80; n++) sb_ch(&e->b, '-');
    sb_ch(&e->b, '\n');
}

// Whether t declares a C type of its own, and of this kind.
static bool declares(const Type *t, TypeKind kind)
{
    return t->kind == kind && t->name.n && !t->like;
}

// How C++ names a type from outside.
static Str scoped(E *e, TypeId id)
{
    const Type *t = ir_at(e->ir, id);
    if (!t->nested_in) return t->name;
    return str_fmt(e->a, "%S::%S", scoped(e, t->nested_in), t->name);
}

// C++17 needs individual constants. C++20 supports using enum.
static void emit_cxx_names(E *e)
{
    Ir *ir = e->ir;
    struct Nested { Str in, name; const Type *of; }; // of: whose enumerators it has, if any
    struct Nested *at = New(e->a, struct Nested, 2 * ir->n);
    int32_t n = 0, n_enums = 0;
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        const Type *t = &ir->types[id];
        if (t->nested_in)
            at[n++] = (struct Nested){scoped(e, t->nested_in), t->name,
                                      t->kind == T_ENUM ? t : NULL};
        if (declares(t, T_UNION))
            at[n++] = (struct Nested){scoped(e, id), str_cat(e->a, t->name, S("Kind")), t};
        n_enums += t->kind == T_ENUM ? t->nested_in != NO_TYPE : declares(t, T_UNION);
    }
    if (!n) return;

    sb_cstr(&e->b, "\n// Expose nested types for C++.\n#ifdef __cplusplus\n");
    if (n_enums) sb_cstr(&e->b, "#  if 202002L <= __cplusplus\n");
    for (int32_t i = 0; i < n; i++)
        if (at[i].of) sb_fmt(&e->b, "using enum %S::%S;\n", at[i].in, at[i].name);

    if (n_enums) sb_cstr(&e->b, "#  else\n");
    for (int32_t i = 0; i < n; i++) {
        const Type *t = at[i].of;
        if (!t) continue;
        Str     up    = to_screaming(e->a, bare_name(ir, t->name));
        int32_t count = t->kind == T_ENUM ? t->en.n : t->un.n;
        sb_fmt(&e->b, "static constexpr %S::%S\n", at[i].in, at[i].name);
        for (int32_t k = 0; k < count; k++) {
            Str v = t->kind == T_ENUM ? t->en.names[k]
                                      : to_screaming(e->a, t->un.variants[k].cname);
            sb_fmt(&e->b, "    %S%S_%S = %S::%S%S_%S%s\n",
                   e->tag, up, v, at[i].in, e->tag, up, v, k + 1 < count ? "," : ";");
        }
    }
    if (n_enums) sb_cstr(&e->b, "#  endif\n");

    for (int32_t i = 0; i < n; i++)
        sb_fmt(&e->b, "using %S = %S::%S;\n", at[i].name, at[i].in, at[i].name);
    sb_cstr(&e->b, "#endif\n");
}

// The set of enumerators so far, by hash.
typedef struct { Str *at; uint64_t mask; } Taken;

static bool claim(Taken *u, Str name)
{
    uint64_t i = str_hash(name) & u->mask;
    for (; u->at[i].n; i = (i + 1) & u->mask)
        if (str_eq(u->at[i], name)) return false;
    u->at[i] = name;
    return true;
}

// Number the enumerators that two types would share: Foo's bar_x and FooBar's x are both
// FOO_BAR_X.
static void settle_enumerators(E *e)
{
    Ir      *ir  = e->ir;
    uint64_t n   = 1, cap = 16;
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        n += declares(t, T_ENUM) ? t->en.n : declares(t, T_UNION) ? t->un.n : 0;
    }
    while (cap < 2 * n) cap *= 2;
    Taken used = {New(e->a, Str, cap), cap - 1};
    claim(&used, str_cat(e->a, e->screaming, S("_IMPLEMENTATION")));

    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (!declares(t, T_ENUM) && !declares(t, T_UNION)) continue;
        Str up = str_cat(e->a, e->tag, to_screaming(e->a, bare_name(ir, t->name)));
        for (int32_t i = 0; i < (t->kind == T_ENUM ? t->en.n : t->un.n); i++) {
            Str *name = t->kind == T_ENUM ? &t->en.names[i] : &t->un.variants[i].cname;
            Str  bare = *name;
            for (int32_t suffix = 2;; suffix++) {
                Sb b = sb_new(e->a);
                sb_fmt(&b, "%S_%S", up,
                       t->kind == T_ENUM ? *name : to_screaming(e->a, *name));
                Str spelled = sb_done(&b, e->a);
                // With no prefix, a type may spell EXIT_SUCCESS.
                bool macro = suffix == 2 && is_c_macro(spelled);
                if (!macro && claim(&used, spelled)) break;
                b = sb_new(e->a);
                sb_fmt(&b, "%S_%d", bare, suffix);
                *name = sb_done(&b, e->a);
            }
        }
    }

    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id], *like = &ir->types[t->like];
        if (!t->like) continue;
        if (t->kind == T_ENUM) t->en.names = like->en.names;
        for (int32_t i = 0; t->kind == T_UNION && i < t->un.n; i++)
            t->un.variants[i].cname = like->un.variants[i].cname;
    }
}

static void emit_entry(E *e, const Type *t, Str entry, TypeId val)
{
    if (!entry.n) return;
    emit_dep(e, t, val, false);
    sb_fmt(&e->b, "struct %S {\n    const char *k;\n", entry);
    if (ir_stores(e->ir, val)) {
        sb_cstr(&e->b, "    ");
        emit_decl(e, val, S("v"), "    ");
        sb_cstr(&e->b, ";\n");
    }
    sb_cstr(&e->b, "};\n\n");
}

// Members held by value must be defined first.
static void emit_deps(E *e, TypeId id)
{
    Type *t = ir_at(e->ir, id);
    switch (t->kind) {
    case T_STRUCT:
        for (int32_t i = 0; i < t->st.n; i++)
            if (!t->st.fields[i].discard)
                emit_dep(e, t, t->st.fields[i].type, t->st.fields[i].boxed);
        for (int32_t i = 0; i < t->st.n_routes; i++)
            emit_dep(e, t, t->st.routes[i].type, true);
        emit_dep(e, t, t->st.extra, true);
        return;
    case T_TUPLE:
        for (int32_t i = 0; i < t->tup.n; i++)
            emit_dep(e, t, t->tup.fields[i].type, t->tup.fields[i].boxed);
        emit_dep(e, t, t->tup.rest, true);
        return;
    case T_UNION:
        for (int32_t i = 0; i < t->un.n; i++)
            emit_dep(e, t, t->un.variants[i].type, t->un.variants[i].boxed);
        return;
    case T_ARRAY: emit_dep(e, t, t->arr.elem, !t->cap || t->boxed); return;
    case T_MAP:   emit_dep(e, t, t->map.val, !t->cap || t->boxed);  return;
    default:      return;
    }
}

static void emit_dep(E *e, const Type *from, TypeId id, bool pointed_to)
{
    if (id == NO_TYPE) return;
    Type *t = ir_at(e->ir, id);
    if (pointed_to && t->in_cycle && t->in_cycle == from->in_cycle) return;
    if (t->name.n) emit_def(e, id);
    else           emit_deps(e, id);
}

static void emit_def(E *e, TypeId id)
{
    if (id == NO_TYPE || e->done[id]) return;
    Type *t = ir_at(e->ir, id);
    if (t->name.n == 0) return;
    e->done[id] = true;
    if (t->like) {
        emit_def(e, t->like);
        return;
    }
    emit_deps(e, id);
    if (t->nested_in) return;

    switch (t->kind) {
    case T_ENUM:
    case T_STRUCT:
    case T_UNION:
    case T_TUPLE:
    case T_MAP:
    case T_ARRAY:
        emit_doc(e, t->doc, "");
        emit_aliases(e, t);
        emit_body(e, id, "");
        sb_cstr(&e->b, ";\n\n");
        return;
    case T_RAW:
    case T_STR:
    case T_BYTES:
    case T_BOOL:
    case T_INT:
    case T_NUM:
        sb_fmt(&e->b, "\n// %S is ", t->name);
        emit_ref(e, id, "");
        if (is_c_array(t)) sb_fmt(&e->b, "[%l]", t->cap + 1);
        sb_cstr(&e->b, ".\n");
        emit_doc(e, t->doc, "");
        return;
    default:
        return;
    }
}

// --- patterns ----------------------------------------------------------------

// One matcher per distinct pattern, numbered in type-table order.
typedef struct {
    Str pattern; // ECMA-262 source, as the schema wrote it
    Str fn;      // the matcher: schemac__mcp_re_0
} Rx;

typedef struct {
    Rx      *at;
    int32_t  n;
} Patterns;

// The pattern's text lies in the schema document, so a diagnostic points at it.
static void add_pattern(Patterns *ps, Arena *a, Str fn, Str pattern)
{
    for (int32_t i = 0; i < ps->n; i++)
        if (str_eq(ps->at[i].pattern, pattern)) return;

    const char *why = rx_check(a, pattern);
    if (why) {
        Sb m = diag_msg();
        sb_fmt(&m, "pattern %S: %s", pattern, why);
        diag_die(diag_at(pattern.p), &m, (Str){0});
    }
    Sb nb = sb_new(a);
    sb_fmt(&nb, "%S_re_%d", fn, ps->n);
    ps->at[ps->n++] = (Rx){pattern, sb_done(&nb, a)};
}

static Patterns collect_patterns(Ir *ir, Arena *a)
{
    int32_t most = 0; // a pattern per type, route and evaluator
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        const Type *t = &ir->types[id];
        most += 1 + (t->kind == T_STRUCT ? t->st.n_routes : 0);
        for (int32_t i = 0; i < t->n_asserts; i++) most += t->asserts[i].n_evals;
    }
    Patterns ps = {.at = New(a, Rx, most)};
    Str      fn = module_names(ir, a).fn;
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if ((t->kind == T_STR || t->kind == T_BYTES) && t->str.pattern.n)
            add_pattern(&ps, a, fn, t->str.pattern);
        if (t->kind == T_MAP && t->map.key.n)
            add_pattern(&ps, a, fn, t->map.key);
        if (t->kind == T_STRUCT)
            for (int32_t i = 0; i < t->st.n_routes; i++)
                add_pattern(&ps, a, fn, t->st.routes[i].pattern);
        for (int32_t i = 0; i < t->n_asserts; i++)
            for (int32_t e = 0; e < t->asserts[i].n_evals; e++)
                if (t->asserts[i].evals[e].kind == E_PATTERN)
                    add_pattern(&ps, a, fn, t->asserts[i].evals[e].s);
    }
    return ps;
}

static int32_t field_index(const Type *t, Str name)
{
    for (int32_t i = 0; i < t->st.n; i++)
        if (str_eq(t->st.fields[i].json, name)) return i;
    return -1;
}

// Track undeclared keys referenced by constraints.
static void watch(Str *names, int32_t *n, const Type *t, Str name)
{
    if (field_index(t, name) >= 0) return;
    for (int32_t k = 0; k < *n; k++)
        if (str_eq(names[k], name)) return;
    if (*n == 64) die("more than 64 member names that no property declares");
    names[(*n)++] = name;
}

// Watch up to 64 undeclared keys referenced by constraints. Mask bit k
// corresponds to names[k].
static int32_t watched(Arena *a, const Type *t, Str **out)
{
    Str    *names = New(a, Str, 64);
    int32_t n     = 0;
    for (int32_t i = 0; i < t->st.n_deps; i++) {
        watch(names, &n, t, t->st.deps[i].on);
        for (int32_t j = 0; j < t->st.deps[i].n_need; j++)
            watch(names, &n, t, t->st.deps[i].need[j]);
    }
    for (int32_t i = 0; i < t->st.n_need; i++) watch(names, &n, t, t->st.need[i]);
    *out = names;
    return n;
}

static bool raw_checked(const Type *t)
{
    for (int32_t k = 0; k < N_KINDS; k++)
        if (t->raw.as[k] != NO_TYPE) return true;
    return false;
}

// Does this pattern constrain values stored in other fields or bags?
static bool route_held(Ir *ir, Arena *a, const Type *t, int32_t route)
{
    const Route *r = &t->st.routes[route];
    if (ir_accepts_any(ir, r->type)) return false;
    if (route) return true;
    for (int32_t i = 0; i < t->st.n; i++)
        if (rx_matches(a, r->pattern, t->st.fields[i].json)) return true;
    return false;
}

static Str matcher_of(Patterns ps, Str pattern)
{
    int32_t i = 0;
    while (i < ps.n && !str_eq(ps.at[i].pattern, pattern)) i++;
    assert(i < ps.n); // every pattern the table holds was compiled
    return ps.at[i].fn;
}

// --- validating --------------------------------------------------------------
//
// Predicates on the value at a decoder's cursor. Short ones are expressions. The others
// are functions, written when something first asks for them.

typedef enum { ATOM, COMPARE, BOTH, EITHER } Op; // what an expression needs () against

typedef struct {
    Str s;
    Op  op;
} Test;

typedef enum : uint8_t { NEW, OPENED, INLINE, CALLED } State;

typedef struct {
    State state;
    bool  loops;   // asked for while open
    bool  written; // INLINE, but some caller needs a pointer to it
    bool  held;    // the same for checks_held
    Test  test;    // INLINE
    Str   fn;
} Known;

// Predicates on the value at a decoder's cursor, collected as decoders ask for them.
typedef struct {
    Ir      *ir;
    Arena   *a;
    Sb       b;
    Patterns rx;
    Names    nm;
    Known   *of; // by TypeId
    TypeId  *loops;
    int32_t  n_loops;
} Checks;

enum { WRAP = 92, LONG = 72 }; // where to break lines, and an expression to name

static Test fits(Checks *c, TypeId id);

// --- validating: expressions -------------------------------------------------

static Test yes(void) { return (Test){S("true"), ATOM}; }
static Test no(void)  { return (Test){S("false"), ATOM}; }

static bool is_yes(Test t) { return str_eq(t.s, S("true")); }
static bool is_no(Test t)  { return str_eq(t.s, S("false")); }

#define TEST(c, op, ...) ((Test){str_fmt((c)->a, __VA_ARGS__), op})

static Str within(Checks *c, Test t, Op outer)
{
    return t.op >= BOTH && t.op != outer ? str_fmt(c->a, "(%S)", t.s) : t.s;
}

static Test both(Checks *c, Test a, Test b)
{
    if (is_no(a) || is_no(b)) return no();
    if (is_yes(a)) return b;
    if (is_yes(b)) return a;
    return TEST(c, BOTH, "%S && %S", within(c, a, BOTH), within(c, b, BOTH));
}

static Test either(Checks *c, Test a, Test b)
{
    if (is_yes(a) || is_yes(b)) return yes();
    if (is_no(a)) return b;
    if (is_no(b)) return a;
    return TEST(c, EITHER, "%S || %S", within(c, a, EITHER), within(c, b, EITHER));
}

static Test negate(Checks *c, Test t)
{
    if (is_yes(t)) return no();
    if (is_no(t)) return yes();
    return TEST(c, ATOM, t.op == ATOM ? "!%S" : "!(%S)", t.s);
}

// Break a long expression before the operators nothing encloses.
static Str wrap(Checks *c, Str s, ptrdiff_t col, const char *ind)
{
    if (col + s.n <= WRAP) return s;
    Sb        b      = sb_new(c->a);
    int32_t   depth  = 0;
    ptrdiff_t from   = 0, cut = 0;
    bool      quoted = false;
    for (ptrdiff_t i = 0; i <= s.n; i++) {
        bool op = !depth && !quoted && i + 2 < s.n && s.p[i] == ' ' &&
                  s.p[i + 1] == s.p[i + 2] && (s.p[i + 1] == '&' || s.p[i + 1] == '|');
        if (op || i == s.n) {
            if (cut > from && col + i - from > WRAP) {
                sb_fmt(&b, "%S\n%s   ", (Str){s.p + from, cut - from}, ind);
                from = cut;
                col  = (ptrdiff_t)strlen(ind) + 3;
            }
            cut = i;
        }
        if (i == s.n) break;
        char ch = s.p[i];
        if (quoted && ch == '\\') i++;
        else if (ch == '"')       quoted = !quoted;
        else if (quoted)          continue;
        else if (ch == '\'')      i += s.p[i + 1] == '\\' ? 3 : 2;
        else                      depth += (ch == '(') - (ch == ')');
    }
    sb_str(&b, (Str){s.p + from, s.n - from});
    return sb_done(&b, c->a);
}

static Str hex(Checks *c, uint64_t v)
{
    char    text[16];
    int32_t n = 0;
    do text[n++] = "0123456789abcdef"[v & 15]; while (v >>= 4);
    Sb b = sb_new(c->a);
    sb_cstr(&b, "0x");
    while (n) sb_ch(&b, text[--n]);
    return sb_done(&b, c->a);
}

// --- validating: functions ---------------------------------------------------

static Str name_of(Checks *c, const char *what, TypeId id)
{
    Str name = ir_at(c->ir, id)->fn;
    return name.n ? str_fmt(c->a, "%S_%s_%S", c->nm.fn, what, bare_name(c->ir, name))
                  : str_fmt(c->a, "%S_%s%d", c->nm.fn, what, (int)id);
}

static void define(Checks *c, Str fn, Str body, Test t)
{
    sb_fmt(&c->b, "static bool %S(struct Schemac__Dec *d)\n{\n%S    return %S;\n}\n\n",
           fn, body, wrap(c, t.s, 11, "    "));
}

// --- validating: scalars -----------------------------------------------------

// Whether the value is of one of the kinds, given as TOK_ bits.
static Test opens(Checks *c, unsigned kinds)
{
    static const char *const by[N_KINDS] = {
        [K_OBJ] = "{",           [K_ARR]  = "[",  [K_STR]  = "\\\"",
        [K_NUM] = "-0123456789", [K_BOOL] = "tf", [K_NULL] = "n",
    };
    if ((kinds & TOK_ANY) == TOK_ANY) return yes();
    if (kinds == TOK_BOOL) return (Test){S("*d->p == 't' || *d->p == 'f'"), EITHER};
    Sb      b = sb_new(c->a);
    int32_t n = 0;
    for (int32_t k = 0; k < N_KINDS; k++) {
        if (!(kinds & (1u << k))) continue;
        sb_cstr(&b, by[k]);
        n += k == K_NUM ? 11 : k == K_BOOL ? 2 : 1;
    }
    Str set = sb_done(&b, c->a);
    if (!n) return no();
    if (n > 1) return TEST(c, COMPARE, "memchr(\"%S\", *d->p, %d) != NULL", set, (int)n);
    return TEST(c, COMPARE, "*d->p == '%s'", kinds == TOK_STR ? "\"" : set.p);
}

static Test same(Checks *c, const char *what, Str s)
{
    return TEST(c, ATOM, "%S_same(d, %s, \"%Q\", %d)", c->nm.fn, what, s, (int)s.n);
}

static Test equals(Checks *c, Str json)
{
    return TEST(c, ATOM, "%S_is_json(d, \"%Q\", %d)", c->nm.fn, json, (int)json.n);
}

static Test number(Checks *c, const char *op, double v)
{
    return TEST(c, COMPARE, "%S_peek_f64(d) %s %f", c->nm.fn, op, v);
}

static Test whole(Checks *c, Wide lo, Wide hi)
{
    uint64_t below = lo < 0 && -lo <= UINT64_MAX ? (uint64_t)-lo : 0;
    uint64_t above = hi > 0 && hi <= UINT64_MAX ? (uint64_t)hi : 0;
    return TEST(c, ATOM, "%S_is_whole(d, %S, %S, %d)", c->nm.fn, hex(c, below), hex(c, above),
                (-lo > UINT64_MAX) + 2 * (hi > UINT64_MAX));
}

// is_whole takes bounds either side of 0, and of 64 bits.
static Test fits_int(Checks *c, const Type *t)
{
    Wide lo = t->num.lo, hi = t->num.hi;
    if (lo > hi) return no();
    Test all = whole(c, lo, hi);
    if (lo > UINT64_MAX || (-lo > UINT64_MAX && lo > -WIDE_MAX))
        all = both(c, all, number(c, ">=", (double)lo));
    else if (lo > 0)
        all = both(c, all, negate(c, whole(c, 0, lo - 1)));
    if (-hi > UINT64_MAX || (hi > UINT64_MAX && hi < WIDE_MAX))
        all = both(c, all, number(c, "<=", (double)hi));
    else if (hi < 0)
        all = both(c, all, negate(c, whole(c, hi + 1, 0)));
    if (!t->num.n_allowed) return all;
    Test any = no();
    for (int32_t i = 0; i < t->num.n_ints; i++) {
        Sb b = sb_new(c->a);
        emit_digits(&b, t->num.ints[i]);
        any = either(c, any, equals(c, sb_done(&b, c->a)));
    }
    return lo == -WIDE_MAX && hi == WIDE_MAX ? any : both(c, all, any);
}

static Test fits_number(Checks *c, const Type *t)
{
    Test all = t->kind == T_INT ? fits_int(c, t) : opens(c, TOK_NUM);
    if (t->kind == T_NUM) {
        if (t->num.has_min && t->num.has_max && t->num.min == t->num.max) {
            all = both(c, all, number(c, "==", t->num.min));
        } else {
            if (t->num.has_min) all = both(c, all, number(c, ">=", t->num.min));
            if (t->num.has_max) all = both(c, all, number(c, "<=", t->num.max));
        }
        if (t->num.has_emin) all = both(c, all, number(c, ">", t->num.emin));
        if (t->num.has_emax) all = both(c, all, number(c, "<", t->num.emax));
    }
    if (t->num.mult)
        all = both(c, all, TEST(c, ATOM, "%S_is_multiple(d, %l, %d)", c->nm.fn,
                                (int64_t)t->num.mult, (int)t->num.mult_exp));
    if (t->kind == T_INT || !t->num.n_allowed) return all;
    Test any = no();
    for (int32_t i = 0; i < t->num.n_allowed; i++)
        any = either(c, any, number(c, "==", t->num.allowed[i]));
    return both(c, all, any);
}

static Test fits_string(Checks *c, const Type *t)
{
    Test all = opens(c, TOK_STR);
    if (t->kind == T_BYTES) all = TEST(c, ATOM, "%S_is_b64(d)", c->nm.fn);
    if (t->str.min_len > 0)
        all = both(c, all, TEST(c, COMPARE, "%S_peek_len(d) >= %l", c->nm.fn, t->str.min_len));
    if (t->str.has_max_len)
        all = both(c, all, TEST(c, COMPARE, "%S_peek_len(d) <= %l", c->nm.fn, t->str.max_len));
    if (!t->str.pattern.n) return all;
    return both(c, all, TEST(c, ATOM, "%S_matches(d, %S)", c->nm.fn,
                             matcher_of(c->rx, t->str.pattern)));
}

static Test fits_enum(Checks *c, const Type *t, Sb *body)
{
    Test        any  = no();
    const char *what = str_fmt(c->a, "%S_peek_str(d)", c->nm.fn).p;
    if (t->en.n > 2) {
        sb_fmt(body, "    const char *s = %s;\n", what);
        what = "s";
    }
    for (int32_t i = 0; i < t->en.n; i++) any = either(c, any, same(c, what, t->en.values[i]));
    return any;
}

static Test fits_raw(Checks *c, const Type *t)
{
    unsigned plain = t->raw.kinds ? t->raw.kinds : TOK_ANY;
    Test     all   = no();
    for (int32_t k = 0; k < N_KINDS; k++) {
        if (!t->raw.as[k] || !(plain & (1u << k))) continue;
        all = either(c, all, fits(c, t->raw.as[k]));
        plain &= ~(1u << k);
    }
    all = either(c, opens(c, plain), all);
    if (!t->raw.n_allowed) return all;
    Test any = no();
    for (int32_t i = 0; i < t->raw.n_allowed; i++)
        any = either(c, any, equals(c, t->raw.allowed[i]));
    return both(c, all, any);
}

// --- validating: containers --------------------------------------------------

// Bound the member count, with hi < 0 for none.
static Test counts(Checks *c, int64_t lo, int64_t hi)
{
    Test all = yes();
    if (lo > 0)
        all = both(c, all, TEST(c, COMPARE, "%S_count(d) >= %l", c->nm.fn, lo));
    if (hi >= 0)
        all = both(c, all, TEST(c, COMPARE, "%S_count(d) <= %l", c->nm.fn, hi));
    return all;
}

static Test unique(Checks *c, bool asked)
{
    return asked ? TEST(c, ATOM, "%S_unique_items(d)", c->nm.fn) : yes();
}

static void open_loop(Checks *c, Sb *b, char open)
{
    sb_fmt(b, "    if (*d->p != '%c') return false;\n"
              "    struct %SMark at = %S_mark(d);\n"
              "    bool ok = true;\n", open, c->nm.ty, c->nm.fn);
    if (open == '[')
        sb_fmt(b, "    for (uint32_t i = 0; ok && %S_next_item(d, i); i++) {\n", c->nm.fn);
    else
        sb_fmt(b, "    for (const char *k = %S_first_key(d); ok && k;"
                  " k = %S_next_key(d)) {\n        schemac__ws(d);\n", c->nm.fn, c->nm.fn);
}

static Test close_loop(Checks *c, Sb *b, char open)
{
    if (open == '{') sb_fmt(b, "        %S_pass(d);\n", c->nm.fn);
    sb_fmt(b, "    }\n    %S_release(d, at);\n", c->nm.fn);
    return (Test){S("ok"), ATOM};
}

static Str     checks_fn(Checks *c, TypeId id);

static Test fits_array(Checks *c, const Type *t)
{
    Test all = both(c, opens(c, TOK_ARR), counts(c, t->arr.min_items, t->arr.max_items));
    all = both(c, all, unique(c, t->arr.unique));
    if (is_yes(fits(c, t->arr.elem))) return all;
    return both(c, all, TEST(c, ATOM, "%S_items_are(d, %S)", c->nm.fn,
                             checks_fn(c, t->arr.elem)));
}

static Test fits_tuple(Checks *c, const Type *t, Sb *body)
{
    int64_t max = t->tup.has_max_items ? t->tup.max_items : -1;
    if (t->tup.closed && (max < 0 || max > t->tup.n)) max = t->tup.n;
    Test all = both(c, counts(c, t->tup.min_items, max), unique(c, t->tup.unique));

    Sb in = sb_new(c->a);
    for (int32_t i = 0; i < t->tup.n; i++) {
        Test f = fits(c, t->tup.fields[i].type);
        if (is_yes(f)) continue;
        sb_fmt(&in, "        if (i == %d) ok = %S;\n", (int)i, wrap(c, f.s, 28, "            "));
    }
    Test rest = t->tup.rest ? fits(c, t->tup.rest) : yes();
    if (!is_yes(rest))
        sb_fmt(&in, "        if (i >= %d) ok = %S;\n", (int)t->tup.n,
               wrap(c, rest.s, 28, "            "));
    if (!in.len) return both(c, opens(c, TOK_ARR), all);

    open_loop(c, body, '[');
    sb_str(body, sb_done(&in, c->a));
    return both(c, close_loop(c, body, '['), all);
}

static Test matches_key(Checks *c, Str pattern, const char *len)
{
    return TEST(c, ATOM, "%S(k, %s)", matcher_of(c->rx, pattern), len);
}

static Test fits_map(Checks *c, const Type *t, Sb *body)
{
    Test all = counts(c, t->map.min_props, t->map.max_props);
    Test val = fits(c, t->map.val);
    if (t->map.key.n) {
        Test key = matches_key(c, t->map.key, "d->len");
        val = t->map.closed ? both(c, key, val) : either(c, negate(c, key), val);
    }
    if (is_yes(val)) return both(c, opens(c, TOK_OBJ), all);

    open_loop(c, body, '{');
    sb_fmt(body, "        ok = %S;\n", wrap(c, val.s, 13, "        "));
    return both(c, close_loop(c, body, '{'), all);
}

// --- validating: objects -----------------------------------------------------

// The keys whose presence matters, as bits of seen.
typedef struct {
    Str    *names;
    int32_t n;
} Noted;

static int32_t noted(Noted *k, Str name)
{
    for (int32_t i = 0; i < k->n; i++)
        if (str_eq(k->names[i], name)) return i;
    k->names[k->n] = name;
    return k->n++;
}

static Str seen(Checks *c, const Noted *k, int32_t word)
{
    return k->n <= 64 ? S("seen") : str_fmt(c->a, "seen[%d]", (int)word);
}

static Test has_all(Checks *c, const Noted *k, const uint64_t *want)
{
    Test all = yes();
    for (int32_t w = 0; w * 64 < k->n; w++) {
        if (!want[w]) continue;
        Str mask = hex(c, want[w]);
        all = both(c, all, TEST(c, COMPARE, "(%S & %S) == %S", seen(c, k, w), mask, mask));
    }
    return all;
}

// Every matching pattern constrains the value, wherever it is stored.
static Test held(Checks *c, const Type *t, Str name)
{
    Test all = yes();
    for (int32_t i = 0; i < t->st.n_routes; i++)
        if (rx_matches(c->a, t->st.routes[i].pattern, name))
            all = both(c, all, fits(c, t->st.routes[i].type));
    return all;
}

static Test fits_struct(Checks *c, const Type *t, Sb *body)
{
    int32_t most = 1 + t->st.n + t->st.n_need;
    for (int32_t i = 0; i < t->st.n_deps; i++) most += 1 + t->st.deps[i].n_need;
    Noted     k     = {.names = New(c->a, Str, most)};
    int32_t   words = (most + 63) / 64;
    uint64_t *want  = New(c->a, uint64_t, words);
    for (int32_t i = 0; i < t->st.n; i++)
        if (t->st.fields[i].required) noted(&k, t->st.fields[i].json);
    for (int32_t i = 0; i < t->st.n_need; i++) noted(&k, t->st.need[i]);
    for (int32_t i = 0; i < k.n; i++) want[i / 64] |= UINT64_C(1) << i % 64;
    for (int32_t i = 0; i < t->st.n_deps; i++) {
        noted(&k, t->st.deps[i].on);
        for (int32_t j = 0; j < t->st.deps[i].n_need; j++) noted(&k, t->st.deps[i].need[j]);
    }

    Test all = has_all(c, &k, want);
    for (int32_t i = 0; i < t->st.n_deps; i++) {
        uint64_t *need = New(c->a, uint64_t, words);
        for (int32_t j = 0; j < t->st.deps[i].n_need; j++) {
            int32_t at = noted(&k, t->st.deps[i].need[j]);
            need[at / 64] |= UINT64_C(1) << at % 64;
        }
        int32_t on  = noted(&k, t->st.deps[i].on);
        Test    has = TEST(c, COMPARE, "%S & %S", seen(c, &k, on / 64),
                           hex(c, UINT64_C(1) << on % 64));
        all = both(c, all, either(c, negate(c, has), has_all(c, &k, need)));
    }
    all = both(c, all, counts(c, t->st.has_min_props ? t->st.min_props : 0,
                              t->st.has_max_props ? t->st.max_props : -1));

    // What becomes of a key no property declares.
    Test extra = t->st.extra ? fits(c, t->st.extra) : t->st.closed ? no() : yes();
    bool open  = is_yes(extra) && !t->st.n_routes;

    Sb   in    = sb_new(c->a);
    bool chain = false;
    for (int32_t i = 0; i < k.n; i++)
        if (field_index(t, k.names[i]) < 0)
            sb_fmt(&in, "        if (%S) %S |= %S;\n", same(c, "k", k.names[i]).s,
                   seen(c, &k, i / 64), hex(c, UINT64_C(1) << i % 64));
    for (int32_t i = 0; i < t->st.n; i++) {
        const Field *f   = &t->st.fields[i];
        Test         val = fits(c, f->type);
        if (f->nullable) val = either(c, opens(c, TOK_NULL), val);
        val = both(c, val, held(c, t, f->json));

        int32_t bit = 0;
        while (bit < k.n && !str_eq(k.names[bit], f->json)) bit++;
        if (open && bit == k.n && is_yes(val)) continue;

        Sb say = sb_new(c->a);
        if (bit < k.n)
            sb_fmt(&say, "%S |= %S", seen(c, &k, bit / 64), hex(c, UINT64_C(1) << bit % 64));
        if (bit == k.n || !is_yes(val)) sb_fmt(&say, "%sok = %S", say.len ? ", " : "", val.s);
        Str lead = str_fmt(c->a, "        %sif (%S) ", chain ? "else " : "",
                           same(c, "k", f->json).s);
        sb_fmt(&in, "%S%S;\n", lead, wrap(c, sb_done(&say, c->a), lead.n, "            "));
        chain = true;
    }
    if (t->st.n_routes) {
        Sb by = sb_new(c->a);
        for (int32_t i = 0; i < t->st.n_routes; i++) {
            Test val = fits(c, t->st.routes[i].type);
            if (is_yes(val) && is_yes(extra)) continue;
            sb_fmt(&by, "            if (ok && %S) %sok = %S;\n",
                   matches_key(c, t->st.routes[i].pattern, "len").s,
                   is_yes(extra) ? "" : "routed = true, ",
                   wrap(c, val.s, 60, "                "));
        }
        if (!is_yes(extra))
            sb_fmt(&by, "            if (ok && !routed) ok = %S;\n",
                   wrap(c, extra.s, 36, "                "));
        if (by.len)
            sb_fmt(&in, "        %s{\n            uint32_t len = d->len;\n%s%S        }\n",
                   chain ? "else " : "",
                   is_yes(extra) ? "" : "            bool routed = false;\n", sb_done(&by, c->a));
    } else if (!open) {
        sb_fmt(&in, "        %sok = %S;\n", chain ? "else " : "",
               wrap(c, extra.s, 18, "            "));
    }
    if (!in.len) return both(c, opens(c, TOK_OBJ), all);

    if (k.n > 64) sb_fmt(body, "    uint64_t seen[%d] = {0};\n", (int)(k.n + 63) / 64);
    else if (k.n) sb_cstr(body, "    uint64_t seen = 0;\n");
    open_loop(c, body, '{');
    sb_str(body, sb_done(&in, c->a));
    return both(c, close_loop(c, body, '{'), all);
}

// --- validating: unions ------------------------------------------------------

static Test fits_union(Checks *c, const Type *t)
{
    bool    rivals = false;
    int32_t always = 0; // branches that accept anything
    Test    any = no(), others = no();
    Sb      sum = sb_new(c->a);
    for (int32_t i = 0; i < t->un.n; i++) {
        Test b = fits(c, t->un.variants[i].type);
        any    = either(c, any, b);
        if (is_yes(b)) always++;
        else           others = either(c, others, b);
        sb_fmt(&sum, b.op == ATOM ? "%s%S" : "%s(%S)", i ? " + " : "", b.s);
        for (int32_t j = 0; j < i; j++) rivals |= ir_rivals(c->ir, t, i, j);
    }
    if (!rivals) return any;
    if (always) return always == 1 ? negate(c, others) : no();
    return TEST(c, COMPARE, "%S == 1", sb_done(&sum, c->a));
}

// --- validating: assertions --------------------------------------------------

// Whether evaluator e covers the member or element at hand.
static Test covers(Checks *c, const Eval *e)
{
    Test when = yes();
    if (e->need | e->deny)
        when = TEST(c, COMPARE, "(took & %S) == %S", hex(c, e->need | e->deny),
                    hex(c, e->need));
    switch (e->kind) {
    case E_ANY:      return when;
    case E_NAME:     return both(c, when, same(c, "k", e->s));
    case E_PATTERN:  return both(c, when, matches_key(c, e->s, "d->len"));
    case E_PREFIX:   return both(c, when, TEST(c, COMPARE, "i < %l", e->n));
    case E_CONTAINS: return both(c, when, fits(c, e->on));
    }
    return no();
}

// Members or elements nothing covers must satisfy a->on.
static Test covered(Checks *c, TypeId id, int32_t nth, const Assert *a)
{
    char open = a->kind == A_ITEMS ? '[' : '{';
    Test ok   = no();
    for (int32_t i = 0; i < a->n_evals; i++) ok = either(c, ok, covers(c, &a->evals[i]));
    ok = either(c, ok, fits(c, a->on));
    if (is_yes(ok)) return yes();

    Sb body = sb_new(c->a);
    if (a->n_conds) sb_cstr(&body, "    uint64_t took = 0;\n");
    for (int32_t i = 0; i < a->n_conds; i++)
        sb_fmt(&body, "    if (%S) took |= %S;\n", fits(c, a->conds[i]).s,
               hex(c, UINT64_C(1) << i));
    open_loop(c, &body, open);
    sb_fmt(&body, "        ok = %S;\n", wrap(c, ok.s, 13, "        "));
    Test done = close_loop(c, &body, open);

    Str fn = str_fmt(c->a, "%S_%s%d_%d", c->nm.fn, open == '[' ? "items" : "props", (int)id,
                     (int)nth);
    define(c, fn, sb_done(&body, c->a), done);
    return either(c, negate(c, opens(c, open == '[' ? TOK_ARR : TOK_OBJ)),
                  TEST(c, ATOM, "%S(d)", fn));
}

static Test holds(Checks *c, TypeId id, int32_t nth)
{
    const Assert *a = &ir_at(c->ir, id)->asserts[nth];
    switch (a->kind) {
    case A_NOT: return negate(c, fits(c, a->on));
    case A_ALL: return fits(c, a->on);
    case A_IF: {
        Test on = fits(c, a->on);
        return both(c, a->then ? either(c, negate(c, on), fits(c, a->then)) : yes(),
                    a->else_ ? either(c, on, fits(c, a->else_)) : yes());
    }
    case A_CONTAINS: {
        Str max = a->max < 0 ? S("UINT32_MAX") : str_fmt(c->a, "%l", a->max);
        return either(c, negate(c, opens(c, TOK_ARR)),
                      TEST(c, ATOM, "%S_contains(d, %S, %l, %S)", c->nm.fn,
                           checks_fn(c, a->on), a->min, max));
    }
    case A_NAMES:
        if (is_yes(fits(c, a->on))) return yes();
        return either(c, negate(c, opens(c, TOK_OBJ)),
                      TEST(c, ATOM, "%S_names_are(d, %S)", c->nm.fn, checks_fn(c, a->on)));
    case A_PROPS:
    case A_ITEMS: return covered(c, id, nth, a);
    }
    return no();
}

// --- validating: types -------------------------------------------------------

static Test fits_shape(Checks *c, const Type *t, Sb *body)
{
    switch (t->kind) {
    case T_BOOL:
        if (!t->boo.has_only) return opens(c, TOK_BOOL);
        return TEST(c, COMPARE, "*d->p == '%c'", t->boo.only ? 't' : 'f');
    case T_NULL:   return opens(c, TOK_NULL);
    case T_INT:
    case T_NUM:    return fits_number(c, t);
    case T_STR:
    case T_BYTES:  return fits_string(c, t);
    case T_ENUM:   return fits_enum(c, t, body);
    case T_RAW:    return fits_raw(c, t);
    case T_ARRAY:  return fits_array(c, t);
    case T_TUPLE:  return fits_tuple(c, t, body);
    case T_MAP:    return fits_map(c, t, body);
    case T_STRUCT: return fits_struct(c, t, body);
    case T_UNION:  return fits_union(c, t);
    }
    return no();
}

// Whether the value at the cursor satisfies type id. Every cycle comes back to a type
// still open, so it is enough to remember what those say about each container.
static Test fits(Checks *c, TypeId id)
{
    Known *k = &c->of[id];
    if (k->state == INLINE) return k->test;
    if (k->state == NEW) {
        const Type *t = ir_at(c->ir, id);
        k->state = OPENED;
        k->fn    = name_of(c, "fits", id);
        Sb   b   = sb_new(c->a);
        Test all = fits_shape(c, t, &b);
        for (int32_t i = 0; i < t->n_asserts; i++) all = both(c, all, holds(c, id, i));
        Str body = sb_done(&b, c->a);
        if (!k->loops && !body.n && all.s.n <= LONG) {
            k->state = INLINE;
            k->test  = all;
            return all;
        }
        if (k->loops) c->loops[c->n_loops++] = id;
        define(c, k->loops ? name_of(c, "shape", id) : k->fn, body, all);
        k->state = CALLED;
    }
    k->loops |= k->state == OPENED;
    return TEST(c, ATOM, "%S(d)", k->fn);
}

// Each reader checks its type's range, so only tighter bounds need code.
static const struct { const char *call; Wide min, max; } num_reader[] = {
    [NUM_I8]  = {"i8(d)",  INT8_MIN,  INT8_MAX},
    [NUM_I16] = {"i16(d)", INT16_MIN, INT16_MAX},
    [NUM_I32] = {"i32(d)", INT32_MIN, INT32_MAX},
    [NUM_I64] = {"i64(d)", INT64_MIN, INT64_MAX},
    [NUM_U8]  = {"u8(d)",  0,         UINT8_MAX},
    [NUM_U16] = {"u16(d)", 0,         UINT16_MAX},
    [NUM_U32] = {"u32(d)", 0,         UINT32_MAX},
    [NUM_U64] = {"u64(d)", 0,         UINT64_MAX},
    [NUM_F32] = {"real(d, 32)", 0, 0},
    [NUM_F64] = {"real(d, 64)", 0, 0},
};

// a function of the decoder
static Str checks_fn(Checks *c, TypeId id)
{
    Test   t = fits(c, id);
    Known *k = &c->of[id];
    if (k->state == INLINE && !k->written) {
        define(c, k->fn, is_yes(t) || is_no(t) ? S("    (void)d;\n") : (Str){0}, t);
        k->written = true;
    }
    return k->fn;
}

static Checks *checks_new(Ir *ir, Arena *a, Patterns rx)
{
    Checks *c = New(a, Checks, 1);
    *c = (Checks){.ir = ir, .a = a, .b = sb_new(a), .rx = rx, .nm = module_names(ir, a),
                  .of = New(a, Known, ir->n), .loops = New(a, TypeId, ir->n)};
    return c;
}

// C for: the value is not of type id
// As checks_fn, but an integer must also fit its C type.
static Str checks_held(Checks *c, TypeId id)
{
    Type   t = *ir_at(c->ir, id);
    Known *k = &c->of[id];
    if (t.kind != T_INT) return checks_fn(c, id);
    Wide min = num_reader[t.num.repr].min, max = num_reader[t.num.repr].max;
    if (t.num.lo >= min && t.num.hi <= max) return checks_fn(c, id);
    if (t.num.lo < min) t.num.lo = min;
    if (t.num.hi > max) t.num.hi = max;
    Str  fn  = name_of(c, "held", id);
    Test all = fits_number(c, &t);
    if (!k->held) define(c, fn, (Str){0}, t.n_asserts ? both(c, all, fits(c, id)) : all);
    k->held = true;
    return fn;
}

static Str checks_unfit(Checks *c, TypeId id)
{
    return negate(c, fits(c, id)).s;
}

// Of a raw value, only what its kind and its allowed values leave to check.
static Str checks_raw_unfit(Checks *c, TypeId id)
{
    const Type *t   = ir_at(c->ir, id);
    Test        any = no();
    for (int32_t k = 0; k < N_KINDS; k++)
        if (t->raw.as[k])
            any = either(c, any, both(c, opens(c, 1u << k), negate(c, fits(c, t->raw.as[k]))));
    return any.s;
}

// or breaks its nth assertion
static Str checks_broken(Checks *c, TypeId id, int32_t nth)
{
    return negate(c, holds(c, id, nth)).s;
}

static void checks_emit(Checks *c, Sb *b)
{
    for (int32_t i = 0; i < c->n_loops; i++)
        sb_fmt(b, "static bool %S(struct Schemac__Dec *d);\n", c->of[c->loops[i]].fn);
    if (c->n_loops) sb_ch(b, '\n');
    sb_str(b, sb_done(&c->b, c->a));
    for (int32_t i = 0; i < c->n_loops; i++)
        sb_fmt(b, "static bool %S(struct Schemac__Dec *d)\n{\n"
                  "    return %S_once(d, %d, %d, %S);\n}\n\n",
               c->of[c->loops[i]].fn, c->nm.fn, (int)i, (int)c->n_loops,
               name_of(c, "shape", c->loops[i]));
}

enum { FEW = 3 }; // uses past which a runtime function is worth its definition

// --- decoding ----------------------------------------------------------------
//
// Emit one decoder per named type; decode unnamed types inline.

typedef struct {
    Ir      *ir;
    Arena   *a;
    Sb      *b;
    Patterns rx;
    Checks  *checks;
    Str      tag, screaming, fn, mac, ty, lower;
    // The types whose decoding can call a CHOOSE hook on behalf of the object around
    // them, or for objects, of themselves.
    bool    *hooked;
    bool     keeps, bags; // whether any object leaves its input be, or has a bag
    int32_t  needs; // objects with required members
    // Number labels per function because a function can inline the same type twice.
    int32_t label;
    int32_t loops; // open loops over elements, whose indices must differ
} D;

static void decode_into(D *d, TypeId id, Str lv, const char *ind, bool fresh);
static void decode_member(D *d, TypeId id, bool boxed, Str lv, const char *ind,
                          bool fresh);

// --- decoding: helpers -------------------------------------------------------

// The pointer p of a "(*p)" lvalue, or an empty Str for any other lvalue.
static Str deref(Str lv)
{
    if (lv.n < 4 || lv.p[0] != '(' || lv.p[1] != '*') return (Str){0};
    int32_t depth = 0;
    for (ptrdiff_t i = 0; i < lv.n; i++) {
        depth += (lv.p[i] == '(') - (lv.p[i] == ')');
        if (!depth) return i == lv.n - 1 ? (Str){lv.p + 2, lv.n - 3} : (Str){0};
    }
    return (Str){0};
}

// Copy f with x for each $ and y for each @.
static Str fill(Arena *a, const char *f, Str x, Str y)
{
    Sb b = sb_new(a);
    for (const char *p = f; *p; p++) {
        if (*p == '$')      sb_str(&b, x);
        else if (*p == '@') sb_str(&b, y);
        else                sb_ch(&b, *p);
    }
    return sb_done(&b, a);
}

// What to write before a member of lv: p-> for a "(*p)" lvalue, or lv.
static Str member_of(Arena *a, Str lv)
{
    Str p = deref(lv);
    return p.n ? fill(a, "$->", p, (Str){0}) : fill(a, "$.", lv, (Str){0});
}

// The index of a new loop, inside those already open.
static Str index_name(Arena *a, int32_t loops)
{
    if (!loops) return S("i");
    Sb b = sb_new(a);
    sb_fmt(&b, "i%d", (int)loops);
    return sb_done(&b, a);
}

static Str fmt(D *d, const char *f, Str x, Str y) { return fill(d->a, f, x, y); }
static Str dot(D *d, Str lv)                      { return member_of(d->a, lv); }
static Str loop_index(D *d)                       { return index_name(d->a, d->loops); }

// Format masks as hexadecimal, whose literals take an unsigned type as needed.
static Str hex64(D *d, uint64_t v)
{
    Sb b = sb_new(d->a);
    sb_cstr(&b, "0x");
    for (int32_t shift = 60; shift >= 0; shift -= 4) {
        uint64_t nibble = (v >> shift) & 15;
        if (!nibble && shift && b.len == 2) continue; // no leading zeroes
        sb_ch(&b, "0123456789abcdef"[nibble]);
    }
    return sb_done(&b, d->a);
}

static Str dec_fn(D *d, TypeId id)
{
    Type *t = ir_at(d->ir, id);
    return fmt(d, "$_dec_@", d->fn, bare_name(d->ir, t->fn));
}

static Str addr(D *d, Str lv)
{
    Str p = deref(lv);
    return p.n ? p : fmt(d, "&$", lv, (Str){0});
}

// Fail at `at` unless validation is off or `bad` is false.
static void check(D *d, const char *ind, Str bad, Str at, const char *err)
{
    bool any = false; // of several tests
    for (ptrdiff_t i = 0; i + 1 < bad.n; i++)
        any |= bad.p[i] == '|' && bad.p[i + 1] == '|';
    sb_fmt(d->b, "%sif (SCHEMAC_VALIDATE && %s%S%s)\n%s    %S_FAIL(%S, %S_ERR_%s);\n",
           ind, any ? "(" : "", bad, any ? ")" : "", ind, d->mac, at, d->screaming, err);
}

// --- decoding: scalars -------------------------------------------------------

// Keep the string s, whose text lies in the input, NUL-terminated.
static void store_text(D *d, const Type *t, Str lv, Str s, const char *ind)
{
    if (t->kind == T_BYTES && t->cap)
        sb_fmt(d->b, "%s%S.n = %S_bytes_into(d, %S, %S.v, sizeof %S.v);\n", ind, lv,
               d->fn, s, lv, lv);
    else if (t->kind == T_BYTES)
        sb_fmt(d->b, "%s%S = %S_b64(d, %S);\n", ind, lv, d->fn, s);
    else if (t->cap)
        sb_fmt(d->b, "%s%S_str_into(d, %S, %S, sizeof %S);\n", ind, d->fn, s, lv, lv);
    else
        sb_fmt(d->b, "%s%S = %S;\n", ind, lv, s);
}

static bool num_checked(const Type *t)
{
    return t->num.has_min || t->num.has_max || t->num.has_emin || t->num.has_emax ||
           t->num.mult || t->num.n_allowed;
}

static void or_int(Sb *c, Str v, const char *op, Wide n)
{
    sb_fmt(c, "%s%S %s ", c->len ? " || " : "", v, op);
    emit_int(c, n);
}

static void check_int(D *d, const Type *t, Str v, const char *ind)
{
    Wide min = num_reader[t->num.repr].min, max = num_reader[t->num.repr].max;
    Wide lo = t->num.lo, hi = t->num.hi, step = t->num.step;
    Sb   c  = sb_new(d->a);
    if (lo > hi || lo > max || hi < min) {
        sb_cstr(&c, "true");
    } else if (lo == hi) {
        or_int(&c, v, "!=", lo);
    } else {
        if (lo > min) or_int(&c, v, "<", lo);
        if (hi < max) or_int(&c, v, ">", hi);
    }
    if (step > (min ? INT64_MAX : UINT64_MAX)) {
        or_int(&c, v, "!=", 0);
    } else if (step > 1) {
        or_int(&c, v, "%", step);
        sb_cstr(&c, " != 0");
    }
    if (c.len) check(d, ind, sb_done(&c, d->a), S("d->p"), "RANGE");

    if (!t->num.n_allowed) return;
    c = sb_new(d->a);
    for (int32_t i = 0; i < t->num.n_ints; i++) {
        if (t->num.ints[i] < min || t->num.ints[i] > max) continue;
        sb_fmt(&c, "%s%S != ", c.len ? " && " : "", v);
        emit_int(&c, t->num.ints[i]);
    }
    check(d, ind, c.len ? sb_done(&c, d->a) : S("true"), S("d->p"), "ENUM");
}

// Check the original text of a value, before in-place unescaping.
static void hold(D *d, Str key, Str unfit, const char *ind)
{
    if (key.p) sb_fmt(d->b, "%sif (SCHEMAC_VALIDATE && %S(k, d->len)) {\n"
                            "%s    uint32_t len = d->len;\n", ind, key, ind);
    else       sb_fmt(d->b, "%sif (SCHEMAC_VALIDATE) {\n", ind);
    sb_fmt(d->b, "%s    %S_vet(d);\n%s    if (%S)\n%s        %S_FAIL(d->p, %S_ERR_SCHEMA);\n",
           ind, d->fn, ind, unfit, ind, d->mac, d->screaming);
    sb_fmt(d->b, key.p ? "%s    d->len = len;\n%s}\n" : "%s%s}\n", key.p ? ind : "", ind);
}

static void decode_scalar(D *d, TypeId id, Str lv, const char *ind)
{
    Type *t = ir_at(d->ir, id);
    switch (t->kind) {
    case T_BOOL:
        sb_fmt(d->b, "%s%S = %S_bool(d);\n", ind, lv, d->fn);
        if (t->boo.has_only)
            check(d, ind, fmt(d, t->boo.only ? "!$" : "$", lv, (Str){0}), S("d->p"),
                  "ENUM");
        return;
    case T_INT:
        sb_fmt(d->b, "%s%S = %S_%s;\n", ind, lv, d->fn, num_reader[t->num.repr].call);
        check_int(d, t, lv, ind);
        return;
    case T_NUM: {
        // Bounds apply to a float before it is rounded, and multipleOf to the text.
        bool wide = t->num.repr == NUM_F32 && num_checked(t);
        Str  out  = lv;
        if (wide) lv = S("real");
        if (t->num.mult)
            sb_fmt(d->b, "%sschemac__ws(d);\n%sconst char *text = d->p;\n", ind, ind);
        sb_fmt(d->b, "%s%s%S = %s%S_%s;\n", ind, wide ? "double " : "", lv,
               t->num.repr == NUM_F32 && !wide ? "(float)" : "", d->fn,
               num_reader[t->num.repr].call);

        Sb c = sb_new(d->a);
        if (t->num.has_min && t->num.has_max && t->num.min == t->num.max) {
            sb_fmt(&c, "%S != %f", lv, t->num.min);
        } else {
            if (t->num.has_min) sb_fmt(&c, "%S < %f", lv, t->num.min);
            if (t->num.has_max)
                sb_fmt(&c, "%s%S > %f", c.len ? " || " : "", lv, t->num.max);
        }
        if (t->num.has_emin)
            sb_fmt(&c, "%s%S <= %f", c.len ? " || " : "", lv, t->num.emin);
        if (t->num.has_emax)
            sb_fmt(&c, "%s%S >= %f", c.len ? " || " : "", lv, t->num.emax);
        if (t->num.mult)
            sb_fmt(&c, "%s!%S_multiple_of(text, d->p, %l, %d)", c.len ? " || " : "",
                   d->fn, (int64_t)t->num.mult, (int)t->num.mult_exp);
        if (c.len) check(d, ind, sb_done(&c, d->a), S("d->p"), "RANGE");

        if (t->num.n_allowed) {
            c = sb_new(d->a);
            for (int32_t i = 0; i < t->num.n_allowed; i++)
                sb_fmt(&c, "%s%S != %f", i ? " && " : "", lv, t->num.allowed[i]);
            check(d, ind, sb_done(&c, d->a), S("d->p"), "ENUM");
        }
        if (wide) sb_fmt(d->b, "%s%S = (float)real;\n", ind, out);
        return;
    }
    case T_STR: {
        // A capacity counts bytes, so one no larger than the maximum leaves that
        // nothing to reject.
        bool max = t->str.has_max_len && !(t->cap && t->cap <= t->str.max_len);
        if (t->str.min_len <= 0 && !max && !t->str.pattern.n) {
            store_text(d, t, lv, fmt(d, "$_str(d)", d->fn, (Str){0}), ind);
            return;
        }
        // Byte count bounds code point count.
        const char *in = fmt(d, "$    ", str_from(ind), (Str){0}).p;
        sb_fmt(d->b, "%s{\n%schar *s = %S_str(d);\n", ind, in, d->fn);
        Sb c = sb_new(d->a);
        if (t->str.min_len > 0)
            sb_fmt(&c, "d->len < %l || %S_cp_count(d, s, %l) < %l",
                   t->str.min_len, d->fn, t->str.min_len, t->str.min_len);
        if (max)
            sb_fmt(&c, "%s(d->len > %l && %S_cp_count(d, s, %l) > %l)",
                   t->str.min_len > 0 ? " || " : "", t->str.max_len, d->fn,
                   t->str.max_len + 1, t->str.max_len);
        if (c.len) check(d, in, sb_done(&c, d->a), S("s"), "RANGE");
        if (t->str.pattern.n)
            check(d, in, fmt(d, "!$(s, d->len)", matcher_of(d->rx, t->str.pattern),
                             (Str){0}), S("s"), "PATTERN");
        store_text(d, t, lv, S("s"), in);
        sb_fmt(d->b, "%s}\n", ind);
        return;
    }
    case T_BYTES: {
        if (t->str.min_len <= 0 && !t->str.has_max_len && !t->str.pattern.n) {
            store_text(d, t, lv, fmt(d, "$_str(d)", d->fn, (Str){0}), ind);
            return;
        }
        // Apply constraints before decoding base64.
        const char *in = fmt(d, "$    ", str_from(ind), (Str){0}).p;
        sb_fmt(d->b, "%s{\n%schar *s = %S_str(d);\n", ind, in, d->fn);
        Sb c = sb_new(d->a);
        if (t->str.min_len > 0) sb_fmt(&c, "d->len < %l", t->str.min_len);
        if (t->str.has_max_len)
            sb_fmt(&c, "%sd->len > %l", c.len ? " || " : "", t->str.max_len);
        if (c.len) check(d, in, sb_done(&c, d->a), S("s"), "RANGE");
        if (t->str.pattern.n)
            check(d, in, fmt(d, "!$(s, d->len)", matcher_of(d->rx, t->str.pattern),
                             (Str){0}), S("s"), "PATTERN");
        store_text(d, t, lv, S("s"), in);
        sb_fmt(d->b, "%s}\n", ind);
        return;
    }
    case T_RAW:
        if (raw_checked(t)) hold(d, (Str){0}, checks_raw_unfit(d->checks, id), ind);
        sb_fmt(d->b, "%s%S = %S_raw(d);\n", ind, lv, d->fn);
        if (t->raw.n_allowed) {
            Sb c = sb_new(d->a);
            for (int32_t i = 0; i < t->raw.n_allowed; i++)
                sb_fmt(&c, "%s!%S_json_eq(%S.p, %S.n, \"%Q\", %d)",
                       i ? " && " : "", d->fn, lv, lv, t->raw.allowed[i],
                       (int)t->raw.allowed[i].n);
            check(d, ind, sb_done(&c, d->a), S("d->p"), "ENUM");
        }
        if (t->raw.kinds) {
            static const char *const is[N_KINDS] = {
                [K_OBJ]  = "$ == '{'",
                [K_ARR]  = "$ == '['",
                [K_STR]  = "$ == '\"'",
                [K_NUM]  = "$ == '-' || ($ >= '0' && $ <= '9')",
                [K_BOOL] = "$ == 't' || $ == 'f'",
                [K_NULL] = "$ == 'n'",
            };
            Str c0 = fmt(d, "$.p[0]", lv, (Str){0});
            Sb  c  = sb_new(d->a);
            for (int32_t k = 0; k < N_KINDS; k++)
                if (t->raw.kinds & (1u << k))
                    sb_fmt(&c, "%s%S", c.len ? " || " : "", fmt(d, is[k], c0, (Str){0}));
            check(d, ind, fmt(d, "!($)", sb_done(&c, d->a), (Str){0}),
                  fmt(d, "$.p", lv, (Str){0}), "TYPE");
        }
        return;
    case T_NULL:
        sb_fmt(d->b, "%s%S_null(d);\n", ind, d->fn);
        return;
    default:
        die("not a scalar");
    }
}

static void spells(D *d, const char *s, const Str *vs, int32_t n, int32_t byte,
                   const char *ind)
{
    for (int32_t i = 0; i < n; i++) {
        Str v = vs[i];
        if (i) sb_fmt(d->b, " ||\n%s    ", ind);
        sb_fmt(d->b, "%sd->len == %d", n > 1 ? "(" : "", (int)v.n);
        if (byte >= 0) sb_fmt(d->b, " && %s[%d] == '%Q'", s, (int)byte, (Str){&v.p[byte], 1});
        sb_fmt(d->b, byte == -2 ? " && memcmp(%s, \"%Q\", %d) == 0"
                                : " && schemac__spells(%s, \"%Q\", %d)", s, v, (int)v.n);
        if (n > 1) sb_ch(d->b, ')');
    }
    sb_ch(d->b, ')');
}

static void decode_enum(D *d, TypeId id, Str lv, const char *ind)
{
    Type *t  = ir_at(d->ir, id);
    Str   up = to_screaming(d->a, bare_name(d->ir, t->name));

    sb_fmt(d->b, "%schar *s = %S_str(d);\n", ind, d->fn);

    // Use object-key dispatch planning for enum constants.
    int32_t byte = ir_min_byte(t->en.values, t->en.n);
    for (int32_t i = 0; i < t->en.n; i++) {
        Str v = t->en.values[i];
        sb_fmt(d->b, "%s%sif (", ind, i ? "else " : "");
        spells(d, "s", &v, 1, byte, ind);
        sb_fmt(d->b, "\n%s    %S = %S%S_%S;\n", ind, lv, d->tag, up, t->en.names[i]);
    }
    sb_fmt(d->b, "%selse\n%s    %S_FAIL(s, %S_ERR_ENUM);\n", ind, ind, d->mac,
           d->screaming);
}

// --- decoding: containers ----------------------------------------------------

// Hold the count n to the schema's bounds, hi < 0 for none, less what the
// capacity has checked.
static void check_bounds(D *d, Str n, int64_t lo, int64_t hi, int64_t cap, const char *ind)
{
    if (cap && hi == cap) hi = -1;
    if (lo <= 0 && hi < 0) return;
    Sb c = sb_new(d->a);
    if (lo == hi) {
        sb_fmt(&c, "%S != %l", n, lo);
    } else if (hi >= 0 && lo > hi) {
        sb_cstr(&c, "true");
    } else {
        if (lo > 0)            sb_fmt(&c, "%S < %l", n, lo);
        if (lo > 0 && hi >= 0) sb_cstr(&c, " || ");
        if (hi >= 0)           sb_fmt(&c, "%S > %l", n, hi);
    }
    check(d, ind, sb_done(&c, d->a), S("d->p"), "RANGE");
}

// Whether decoding a value may allocate from the data arena.
static bool allocates(D *d, TypeId id)
{
    Type *t = ir_at(d->ir, id);
    if (t->in_cycle) return true;
    switch (t->kind) {
    case T_STR: case T_BYTES: case T_ENUM:
        return d->keeps;
    case T_ARRAY:
        return (!t->cap && ir_stores(d->ir, t->arr.elem)) || t->boxed ||
               allocates(d, t->arr.elem);
    case T_MAP:
        return !t->cap || t->boxed || d->keeps || allocates(d, t->map.val);
    case T_TUPLE:
        for (int32_t i = 0; i < t->tup.n; i++)
            if (t->tup.fields[i].boxed || allocates(d, t->tup.fields[i].type)) return true;
        return t->tup.rest != NO_TYPE &&
               (ir_stores(d->ir, t->tup.rest) || allocates(d, t->tup.rest));
    case T_STRUCT: // with bags, their arena is also where keys are unescaped
        for (int32_t i = 0; i < t->st.n; i++) {
            Field *f = &t->st.fields[i];
            if (!f->discard && (f->boxed || allocates(d, f->type))) return true;
        }
        return d->keeps || d->bags;
    case T_UNION:
        for (int32_t i = 0; i < t->un.n; i++)
            if (t->un.variants[i].boxed || allocates(d, t->un.variants[i].type)) return true;
        return d->keeps || d->bags;
    default:
        return false;
    }
}

// Whether to count a container's elements before decoding them. Those stored in
// place, and those nothing else is allocated between, need no count.
static bool counted(D *d, const Type *t)
{
    if (t->cap) return false;
    switch (t->kind) {
    case T_ARRAY: return t->boxed || (ir_stores(d->ir, t->arr.elem) &&
                                      allocates(d, t->arr.elem));
    case T_MAP:   return t->boxed || d->keeps || allocates(d, t->map.val);
    case T_TUPLE: return t->tup.rest != NO_TYPE && ir_stores(d->ir, t->tup.rest) &&
                         allocates(d, t->tup.rest);
    default:      return false;
    }
}

// Whether decoding a value reads what is inside it ahead of time.
static bool scans(D *d, const Type *t)
{
    switch (t->kind) {
    case T_ARRAY:  return counted(d, t) || t->arr.unique;
    case T_TUPLE:  return counted(d, t) || t->tup.unique;
    case T_MAP:    return counted(d, t);
    case T_STRUCT: return t->st.keep_raw || t->st.n_routes || t->st.extra != NO_TYPE;
    case T_UNION: {
        int32_t objs = 0;
        for (int32_t i = 0; i < t->un.n; i++) objs += t->un.variants[i].tokens == (1u << 0);
        return objs > 1 || t->un.disc == DISC_RANK;
    }
    default:       return false;
    }
}

// Limit recursion as deep as the input goes, unless something here has scanned it.
static void depth_open(D *d, const Type *t, const char *ind)
{
    if (t->in_cycle && !scans(d, t))
        sb_fmt(d->b, "%sif (d->depth++ == SCHEMAC_MAX_DEPTH) %S_FAIL(d->p, %S_ERR_DEPTH);\n",
               ind, d->mac, d->screaming);
}

static void depth_close(D *d, const Type *t, const char *ind)
{
    if (t->in_cycle && !scans(d, t)) sb_fmt(d->b, "%sd->depth--;\n", ind);
}

// Compare the raw elements, before any of them is unescaped.
static void check_unique(D *d, bool unique, const char *ind)
{
    if (unique)
        check(d, ind, fmt(d, "!$_unique_items(d)", d->fn, (Str){0}), S("d->p"),
              "DUPLICATE");
}

// Make room in the slice v for element i. The count holds even trusted input to the
// room there is, as a capacity does.
static void make_room(D *d, const Type *t, Str v, Str i, const char *ind)
{
    if (t->cap)
        sb_fmt(d->b, "%sif (%S == %l) %S_FAIL(d->p, %S_ERR_RANGE);\n", ind, i, t->cap,
               d->mac, d->screaming);
    else if (counted(d, t))
        sb_fmt(d->b, "%sif (%S == n) %S_FAIL(d->p, %S_ERR_SYNTAX);\n", ind, i, d->mac,
               d->screaming);
    else
        sb_fmt(d->b, "%s%S = %S_PUSH(d->data, %S, %S);\n", ind, v, d->mac, v, i);
}

static void decode_array(D *d, TypeId id, Str lv, const char *ind)
{
    Type *t    = ir_at(d->ir, id);
    Str   m    = dot(d, lv), i = loop_index(d);
    Str   v    = is_c_array(t) ? lv : fmt(d, "$v", m, (Str){0});
    Str   deep = fmt(d, "$    ", str_from(ind), (Str){0});
    bool  many = counted(d, t), stores = ir_stores(d->ir, t->arr.elem);

    if (many) {
        sb_fmt(d->b, "%suint32_t n = %S_count(d);\n", ind, d->fn);
        check_bounds(d, S("n"), t->arr.min_items, t->arr.max_items, 0, ind);
    }
    check_unique(d, t->arr.unique, ind);
    depth_open(d, t, ind);
    // Allocate even empty arrays to distinguish [] from absence.
    if (!t->cap && stores) {
        Type *e = ir_at(d->ir, t->arr.elem);
        sb_fmt(d->b, "%s%S = %S_NEW(d->data, ", ind, v, d->mac);
        if (is_c_array(e)) sb_fmt(d->b, "__typeof__(*%S)", v);
        else emit_ctype(d->ir, d->b, t->arr.elem, ind);
        sb_cstr(d->b, many ? ", n);\n" : ", 0);\n");
    }
    if (t->exact) {
        sb_fmt(d->b, "%sfor (uint32_t %S = 0; %S < %l; %S++) {\n", ind, i, i, t->cap, i);
        sb_fmt(d->b, "%sif (!%S_more(d, %S, ']'))\n%s    %S_FAIL(d->p, %S_ERR_RANGE);\n",
               deep.p, d->fn, i, deep.p, d->mac, d->screaming);
    } else {
        sb_fmt(d->b, "%suint32_t %S = 0;\n", ind, i);
        sb_fmt(d->b, "%sfor (; %S_more(d, %S, ']'); %S++) {\n", ind, d->fn, i, i);
        if (t->cap || stores) make_room(d, t, v, i, deep.p);
    }
    d->loops++;
    decode_member(d, t->arr.elem, t->boxed, fmt(d, "$[@]", v, i), deep.p, true);
    d->loops--;
    sb_fmt(d->b, "%s}\n", ind);
    depth_close(d, t, ind);
    if (t->exact) {
        sb_fmt(d->b, "%sif (%S_more(d, %l, ']'))\n%s    %S_FAIL(d->p, %S_ERR_RANGE);\n", ind,
               d->fn, t->cap, ind, d->mac, d->screaming);
        return;
    }
    if (!many) check_bounds(d, i, t->arr.min_items, t->arr.max_items, t->cap, ind);
    sb_fmt(d->b, "%s%Sn = %S;\n", ind, m, i);
}

// Decode prefixItems positionally and remaining items into the permitted tail.
static void decode_tuple(D *d, TypeId id, Str lv, const char *ind)
{
    Type *t    = ir_at(d->ir, id);
    Str   m    = dot(d, lv);
    Str   p    = deref(lv), i = loop_index(d);
    Str   deep = fmt(d, "$    ", str_from(ind), (Str){0});

    bool    rest = t->tup.rest != NO_TYPE, brief = is_short(t), many = counted(d, t);
    int32_t must = t->tup.min_items < t->tup.n ? (int32_t)t->tup.min_items : t->tup.n;
    int64_t lo   = t->tup.min_items > t->tup.n ? t->tup.min_items : 0;
    int64_t hi   = t->tup.has_max_items ? t->tup.max_items : -1;
    if (must < 0) must = 0;
    if (t->tup.closed && hi >= t->tup.n) hi = -1;

    if (brief) sb_fmt(d->b, "%smemset(%S, 0, sizeof *%S);\n", ind, p, p);
    if (many) sb_fmt(d->b, "%suint32_t n = %S_count(d);\n", ind, d->fn);
    check_unique(d, t->tup.unique, ind);
    depth_open(d, t, ind);

    for (int32_t j = 0; j < must; j++) {
        Field *f = &t->tup.fields[j];
        sb_fmt(d->b, "%sif (!%S_more(d, %d, ']'))\n%s    %S_FAIL(d->p, %S_ERR_%s);\n", ind,
               d->fn, (int)j, ind, d->mac, d->screaming, brief ? "RANGE" : "MISSING");
        decode_member(d, f->type, f->boxed, fmt(d, "$@", m, f->cname), ind, false);
    }
    // i counts the elements, and stops short of n where the tuple does.
    if (brief || !t->tup.closed || lo || hi >= 0)
        sb_fmt(d->b, "%suint32_t %S = %d;\n", ind, i, (int)must);
    for (int32_t j = must; j < t->tup.n; j++) {
        Field *f = &t->tup.fields[j];
        if (j == must) sb_fmt(d->b, "%sif (", ind);
        else           sb_fmt(d->b, "%sif (%S == %d && ", ind, i, (int)j);
        sb_fmt(d->b, "%S_more(d, %d, ']')) {\n", d->fn, (int)j);
        d->loops++;
        decode_member(d, f->type, f->boxed, fmt(d, "$@", m, f->cname), deep.p, true);
        d->loops--;
        sb_fmt(d->b, "%s    %S++;\n%s}\n", ind, i, ind);
    }

    Str full = !brief ? S("") : str_fmt(d->a, "%S >= %d && ", i, (int)t->tup.n);
    if (t->tup.closed) {
        sb_fmt(d->b, "%sif (%S%S_more(d, %d, ']'))\n%s    %S_FAIL(d->p, %S_ERR_RANGE);\n", ind,
               full, d->fn, (int)t->tup.n, ind, d->mac, d->screaming);
    } else {
        Str  v      = fmt(d, "$rest.v", m, (Str){0});
        bool stores = rest && ir_stores(d->ir, t->tup.rest);
        if (stores)
            sb_fmt(d->b, "%s%S = %S_NEW(d->data, __typeof__(*%S), ", ind, v, d->mac, v);
        if (many) sb_fmt(d->b, "n > %d ? n - %d : 0);\n", (int)t->tup.n, (int)t->tup.n);
        else if (stores) sb_cstr(d->b, "0);\n");
        sb_fmt(d->b, "%sfor (; %S%S_more(d, %S, ']'); %S++) {\n", ind, full, d->fn, i, i);
        if (rest) {
            Str at = str_fmt(d->a, "%S - %d", i, (int)t->tup.n);
            if (stores) make_room(d, t, v, many ? i : at, deep.p);
            d->loops++;
            decode_into(d, t->tup.rest, fmt(d, "$[@]", v, at), deep.p, true);
            d->loops--;
        } else { // with no items, anything may follow
            sb_fmt(d->b, "%s    %S_skip(d);\n", ind, d->fn);
        }
        sb_fmt(d->b, "%s}\n", ind);
        if (rest)
            sb_fmt(d->b, brief ? "%s%Srest.n = %S > %d ? %S - %d : 0;\n"
                               : "%s%Srest.n = %S - %d;\n",
                   ind, m, i, (int)t->tup.n, i, (int)t->tup.n);
    }
    check_bounds(d, i, lo, hi, 0, ind);
    if (brief && t->tup.closed)
        sb_fmt(d->b, "%s%Sn = %S;\n", ind, m, i);
    else if (brief)
        sb_fmt(d->b, "%s%Sn = %S < %d ? %S : %d;\n", ind, m, i, (int)t->tup.n, i,
               (int)t->tup.n);
    depth_close(d, t, ind);
}

// Open maps skip unmatched keys, so count only matches.
static void decode_map(D *d, TypeId id, Str lv, const char *ind)
{
    Type *t     = ir_at(d->ir, id);
    Str   m     = dot(d, lv);
    Str   v     = fmt(d, "$v", m, (Str){0});
    Str   deep  = fmt(d, "$    ", str_from(ind), (Str){0});
    bool  sieve = t->map.key.n && !t->map.closed, many = counted(d, t);
    Str   i     = loop_index(d);
    Str   to    = sieve ? fmt(d, "$n", m, (Str){0}) : i;
    Str   at    = fmt(d, "$[@]", v, to);

    if (many) {
        sb_fmt(d->b, "%suint32_t n = %S_count(d);\n", ind, d->fn);
        check_bounds(d, S("n"), t->map.min_props, t->map.max_props, 0, ind);
    }
    depth_open(d, t, ind);
    if (sieve) sb_fmt(d->b, "%s%S = 0;\n", ind, to);
    if (!t->cap)
        sb_fmt(d->b, "%s%S = %S_NEW(d->data, __typeof__(*%S), %s);\n", ind, v, d->mac, v,
               many ? "n" : "0");
    sb_fmt(d->b, "%suint32_t %S = 0;\n", ind, i);
    sb_fmt(d->b, "%sfor (; %S_more(d, %S, '}'); %S++) {\n", ind, d->fn, i, i);
    if (!t->map.key.n) {
        make_room(d, t, v, to, deep.p);
        sb_fmt(d->b, "%s    %S.k = %S_str(d);\n", ind, at, d->fn);
    } else {
        Str re = matcher_of(d->rx, t->map.key);
        sb_fmt(d->b, "%s    char *k = %S_str(d);\n", ind, d->fn);
        if (sieve) {
            sb_fmt(d->b, "%s    if (!%S(k, d->len)) {\n", ind, re);
            sb_fmt(d->b, "%s        schemac__ws(d);\n", ind);
            sb_fmt(d->b, "%s        %S_byte(d, ':');\n", ind, d->fn);
            sb_fmt(d->b, "%s        %S_skip(d);\n", ind, d->fn);
            sb_fmt(d->b, "%s        continue;\n%s    }\n", ind, ind);
        } else {
            check(d, deep.p, fmt(d, "!$(k, d->len)", re, (Str){0}), S("k"), "UNKNOWN");
        }
        make_room(d, t, v, to, deep.p);
        sb_fmt(d->b, "%s    %S.k = k;\n", ind, at);
    }
    sb_fmt(d->b, "%s    schemac__ws(d);\n", ind);
    sb_fmt(d->b, "%s    %S_byte(d, ':');\n", ind, d->fn);
    d->loops++;
    decode_member(d, t->map.val, t->boxed, fmt(d, "$.v", at, (Str){0}), deep.p, true);
    d->loops--;
    if (sieve) sb_fmt(d->b, "%s    %S++;\n", ind, to);
    sb_fmt(d->b, "%s}\n", ind);
    depth_close(d, t, ind);
    if (!many)
        check_bounds(d, i, t->map.min_props, t->map.max_props, sieve ? 0 : t->cap, ind);
    if (!sieve) sb_fmt(d->b, "%s%Sn = %S;\n", ind, m, i);
}

// --- decoding: objects -------------------------------------------------------

// Even trusted input can contain undeclared keys with the same hash.
static bool admits_undeclared(const Type *t)
{
    return !t->st.closed || t->st.n_routes;
}

static bool any_required(const Type *t)
{
    for (int32_t i = 0; i < t->st.n; i++)
        if (t->st.fields[i].required) return true;
    return false;
}

// The mask of the members seen, in one variable or in an array of them.
static Str seen_word(Arena *a, const Type *t, int32_t word)
{
    return t->st.n <= 64 ? S("seen") : str_fmt(a, "seen[%d]", word);
}

// Check every matching pattern before decoding overwrites the value.
static void decode_held(D *d, const Type *t, int32_t from, Str name, const char *ind)
{
    for (int32_t j = from; j < t->st.n_routes; j++) {
        Route *r = &t->st.routes[j];
        if (!route_held(d->ir, d->a, t, j)) continue;
        if (name.p && !rx_matches(d->a, r->pattern, name)) continue;
        hold(d, name.p ? (Str){0} : matcher_of(d->rx, r->pattern),
             checks_unfit(d->checks, r->type), ind);
    }
}

static void skip_checked(D *d, const Field *f, const char *ind)
{
    if (!ir_accepts_any(d->ir, f->type)) {
        Str unfit = checks_unfit(d->checks, f->type);
        hold(d, (Str){0}, f->nullable ? str_fmt(d->a, "*d->p != 'n' && %S", unfit) : unfit, ind);
    }
    sb_fmt(d->b, "%s%S_skip(d);\n", ind, d->fn);
}

static void key_arm(D *d, Type *t, Str m, Str unknown, int32_t j,
                    const char *in, bool fresh)
{
    Field *f    = &t->st.fields[j];
    Str    seen = seen_word(d->a, t, j / 64);
    if (admits_undeclared(t))
        sb_fmt(d->b, "%sif (!%S_is(k, \"%Q\", %d, &%S, %d)) goto %S;\n", in, d->fn, f->json,
               (int)f->json.n, seen, j % 64, unknown);
    else
        sb_fmt(d->b, "%s%S_must_be(k, \"%Q\", %d, &%S, %d);\n", in, d->fn, f->json,
               (int)f->json.n, seen, j % 64);
    decode_held(d, t, 0, f->json, in);

    Str target = fmt(d, "$@", m, f->cname);
    if (f->discard) {
        skip_checked(d, f, in);
    } else if (f->nullable) {
        // Required nullable fields need a null bit to distinguish null from
        // zero.
        sb_fmt(d->b, "%s%Sis_null.%S = %S_is_null(d);\n", in, m, f->cname, d->fn);
        sb_fmt(d->b, "%sif (!%Sis_null.%S) {\n", in, m, f->cname);
        decode_member(d, f->type, f->boxed, target,
                      fmt(d, "$    ", str_from(in), (Str){0}).p, true);
        sb_fmt(d->b, "%s}\n", in);
    } else {
        decode_member(d, f->type, f->boxed, target, in, fresh);
    }

    if (wants_has(d->ir, f))
        sb_fmt(d->b, "%s%Shas.%S = true;\n", in, m, f->cname);
    sb_fmt(d->b, "%sbreak;\n", in);
}

// Split equal-length keys by byte. The last group is the default.
static void key_split(D *d, Type *t, Str m, Str unknown, const int32_t *ix,
                      int32_t n, const char *in, bool fresh)
{
    if (n == 1) {
        key_arm(d, t, m, unknown, ix[0], in, fresh);
        return;
    }
    Str *keys = New(d->a, Str, n);
    for (int32_t i = 0; i < n; i++) keys[i] = t->st.fields[ix[i]].json;
    int32_t     at   = ir_split_byte(keys, n);
    const char *deep = fmt(d, "$    ", str_from(in), (Str){0}).p;
    bool       *done = New(d->a, bool, n);
    for (int32_t i = 0, left = n; i < n; i++) {
        if (done[i]) continue;
        int32_t *group = New(d->a, int32_t, n), n_group = 0;
        for (int32_t j = i; j < n; j++)
            if (keys[j].p[at] == keys[i].p[at]) {
                done[j]          = true;
                group[n_group++] = ix[j];
            }
        left -= n_group;
        if (!left) {
            key_split(d, t, m, unknown, group, n_group, in, fresh);
            break;
        }
        sb_fmt(d->b, "%sif (k[%d] == '%Q') {\n", in, (int)at,
               (Str){&keys[i].p[at], 1});
        key_split(d, t, m, unknown, group, n_group, deep, true);
        sb_fmt(d->b, "%s}\n", in);
    }
}

static void bag_new(D *d, Str m, Str bag, const char *ind)
{
    sb_fmt(d->b, "%s%S%S.v = %S_NEW(d->data, __typeof__(*%S%S.v), %S_count(d));\n",
           ind, m, bag, d->mac, m, bag, d->fn);
}

// Union probes need the original input, so copy retained keys.
static void bag_put(D *d, TypeId type, Str m, Str bag, const char *ind, bool fresh)
{
    Sb b = sb_new(d->a);
    sb_fmt(&b, "%S%S.v[%S%S.n]", m, bag, m, bag);
    Str at = sb_done(&b, d->a);
    sb_fmt(d->b, "%s%S.k = %S_key_cstr(d, k);\n", ind, at, d->fn);
    decode_into(d, type, fmt(d, "$.v", at, (Str){0}), ind, fresh);
    sb_fmt(d->b, "%s%S%S.n++;\n", ind, m, bag);
}

static void apply_default(D *d, const Field *f, Str m, const char *ind)
{
    Type *t    = ir_at(d->ir, f->type);
    Str   json = f->default_json, s = f->default_str;
    if (json.p[0] == 'n') {
        sb_fmt(d->b, "%s%Sis_null.%S = true;\n", ind, m, f->cname);
        return;
    }
    if (!ir_stores(d->ir, f->type)) return;

    if (t->cap) {
        sb_fmt(d->b, "%smemcpy(%S%S, \"%Q\", %d);\n", ind, m, f->cname, s,
               (int)s.n + 1);
        return;
    }
    sb_fmt(d->b, "%s%S%S = ", ind, m, f->cname);
    switch (t->kind) {
    case T_STR:
        sb_fmt(d->b, "\"%Q\"", s);
        break;
    case T_ENUM: {
        int32_t i = 0;
        while (!str_eq(t->en.values[i], s)) i++;
        sb_fmt(d->b, "%S%S_%S", d->tag,
               to_screaming(d->a, bare_name(d->ir, t->name)), t->en.names[i]);
        break;
    }
    case T_INT:
        if (str_eq(json, S("-9223372036854775808"))) { // C has no negative literals
            sb_cstr(d->b, "INT64_MIN");
            break;
        }
        sb_str(d->b, json);
        if (strtoull(json.p, nullptr, 10) > INT64_MAX && json.p[0] != '-')
            sb_ch(d->b, 'u');
        break;
    case T_NUM: {
        bool point = false;
        for (ptrdiff_t i = 0; i < json.n; i++)
            point |= json.p[i] == '.' || json.p[i] == 'e' || json.p[i] == 'E';
        sb_fmt(d->b, "%S%s%s", json, point ? "" : ".0",
               t->num.repr == NUM_F32 ? "f" : "");
        break;
    }
    default:
        sb_str(d->b, json);
    }
    sb_cstr(d->b, ";\n");
}

// Dispatches on key length, then on the bytes that settle the ties.
static void decode_struct_body(D *d, TypeId id, Str lv, const char *ind)
{
    Type   *t     = ir_at(d->ir, id);
    Str     m     = dot(d, lv);
    Str     p     = deref(lv);
    int32_t label   = d->label++;
    Str     unknown = S("unknown");
    if (label) {
        Sb b = sb_new(d->a);
        sb_fmt(&b, "unknown_%d", (int)label);
        unknown = sb_done(&b, d->a);
    }

    // Track each declared member for both presence and duplicate detection.
    int32_t seen_words = (t->st.n + 63) / 64;

    // Arena memory is uninitialized and absent fields are never written.
    if (p.n)       sb_fmt(d->b, "%smemset(%S, 0, sizeof *%S);\n", ind, p, p);
    else if (lv.n) sb_fmt(d->b, "%smemset(&%S, 0, sizeof %S);\n", ind, lv, lv);

    for (int32_t i = 0; i < t->st.n; i++)
        if (t->st.fields[i].apply_default) apply_default(d, &t->st.fields[i], m, ind);

    if (t->st.keep_raw)
        sb_fmt(d->b, "%s%Sraw = %S_keep(d);\n", ind, m, d->fn);

    // The input's member count bounds every bag.
    for (int32_t i = 0; i < t->st.n_routes; i++) bag_new(d, m, t->st.routes[i].cname, ind);
    if (t->st.extra != NO_TYPE) bag_new(d, m, S("extra"), ind);
    depth_open(d, t, ind);
    if (t->st.n)
        sb_fmt(d->b, seen_words > 1 ? "%suint64_t seen[%d] = {0};\n"
                                    : "%suint64_t seen = 0;\n", ind, seen_words);
    Str    *dep_names   = NULL;
    int32_t n_dep_names = watched(d->a, t, &dep_names);
    if (n_dep_names) sb_fmt(d->b, "%suint64_t dep_seen = 0;\n", ind);
    if (t->st.has_min_props || t->st.has_max_props)
        sb_fmt(d->b, "%suint32_t n_props = 0;\n", ind);
    // Save the enclosing object for union choosers.
    if (d->hooked[id]) {
        sb_fmt(d->b, "%sconst char *outer = d->obj;\n", ind);
        sb_fmt(d->b, "%sschemac__ws(d);\n%sd->obj = d->p;\n", ind, ind);
        sb_fmt(d->b, "%sd->keep_depth += %S_HOOK;\n", ind, d->mac);
    }
    sb_fmt(d->b, "%sfor (char *k = %S_first_key(d); k; k = %S_next_key(d)) {\n",
           ind, d->fn, d->fn);
    // Read keys even without declared fields if dependencies reference them.
    bool keyless = !t->st.n && !t->st.n_routes && t->st.extra == NO_TYPE;
    if (keyless && t->st.closed)
        sb_fmt(d->b, "%s    if (SCHEMAC_VALIDATE) %S_FAIL(k, %S_ERR_UNKNOWN);\n",
               ind, d->mac, d->screaming);
    if (t->st.has_min_props || t->st.has_max_props)
        sb_fmt(d->b, "%s    n_props++;\n", ind);
    for (int32_t i = 0; i < n_dep_names; i++)
        sb_fmt(d->b, "%s    if (SCHEMAC_VALIDATE && d->len == %d && memcmp(k, \"%Q\", %d) == 0)\n"
                     "%s        dep_seen |= %S;\n",
               ind, (int)dep_names[i].n, dep_names[i], (int)dep_names[i].n, ind,
               hex64(d, UINT64_C(1) << i));
    const char *body = fmt(d, t->st.n ? "$        " : "$    ", str_from(ind),
                           (Str){0}).p;
    if (t->st.n) sb_fmt(d->b, "%s    switch (d->len) {\n", ind);
    bool    *emitted = New(d->a, bool, t->st.n ? t->st.n : 1);
    int32_t *same    = New(d->a, int32_t, t->st.n ? t->st.n : 1);
    for (int32_t i = 0; i < t->st.n; i++) {
        if (emitted[i]) continue;
        ptrdiff_t len    = t->st.fields[i].json.n;
        int32_t   n_same = 0;
        for (int32_t j = i; j < t->st.n; j++)
            if (t->st.fields[j].json.n == len) {
                emitted[j]     = true;
                same[n_same++] = j;
            }
        sb_fmt(d->b, "%s    case %d:\n", ind, (int)len);
        key_split(d, t, m, unknown, same, n_same, body, false);
    }
    if (t->st.n) sb_fmt(d->b, "%s    default:\n", ind);
    if (t->st.n && admits_undeclared(t)) sb_fmt(d->b, "%s    %S:\n", ind, unknown);

    // Store in the first matching pattern bag, then fall back to
    // additionalProperties. Routing also runs on trusted input.
    const char *tail = body;
    if (t->st.n_routes) {
        tail = fmt(d, "$    ", str_from(body), (Str){0}).p;
        for (int32_t i = 0; i < t->st.n_routes; i++) {
            Route *r = &t->st.routes[i];
            sb_fmt(d->b, "%s%sif (%S(k, d->len)) {\n", body, i ? "} else " : "",
                   matcher_of(d->rx, r->pattern));
            decode_held(d, t, i + 1, (Str){0}, tail);
            bag_put(d, r->type, m, r->cname, tail, true);
        }
        sb_fmt(d->b, "%s} else {\n", body);
    }
    if (t->st.extra != NO_TYPE) {
        bag_put(d, t->st.extra, m, S("extra"), tail, t->st.n_routes || !t->st.n);
    } else if (t->st.closed && !keyless) {
        sb_fmt(d->b, "%sif (SCHEMAC_VALIDATE) %S_FAIL(k, %S_ERR_UNKNOWN);\n",
               tail, d->mac, d->screaming);
        sb_fmt(d->b, "%s%S_skip(d);\n", tail, d->fn);
    } else {
        sb_fmt(d->b, "%s%S_skip(d);\n", tail, d->fn);
    }
    if (t->st.n_routes) sb_fmt(d->b, "%s}\n", body);
    if (t->st.n) sb_fmt(d->b, "%s    }\n", ind);

    sb_fmt(d->b, "%s}\n", ind);

    // Check required members at object close using the presence mask.
    if (any_required(t)) {
        uint64_t *want = New(d->a, uint64_t, seen_words);
        for (int32_t i = 0; i < t->st.n; i++)
            if (t->st.fields[i].required) want[i / 64] |= UINT64_C(1) << (i % 64);

        sb_fmt(d->b, "%s//", ind);
        for (int32_t i = 0; i < t->st.n; i++) {
            if (!t->st.fields[i].required) continue;
            sb_ch(d->b, ' ');
            emit_comment(d->b, t->st.fields[i].json);
        }
        sb_ch(d->b, '\n');
        for (int32_t w = 0; w < seen_words; w++) {
            if (!want[w]) continue;
            Str seen = seen_word(d->a, t, w), mask = hex64(d, want[w]);
            if (d->needs > FEW)
                sb_fmt(d->b, "%s%S_need(d, %S, %S);\n", ind, d->fn, seen, mask);
            else
                check(d, ind, str_fmt(d->a, "(%S & %S) != %S", seen, mask, mask), S("d->p"),
                      "MISSING");
        }
    }
    if (t->st.has_min_props || t->st.has_max_props) {
        Sb c = sb_new(d->a);
        if (t->st.has_min_props) sb_fmt(&c, "n_props < %l", t->st.min_props);
        if (t->st.has_max_props)
            sb_fmt(&c, "%sn_props > %l", t->st.has_min_props ? " || " : "",
                   t->st.max_props);
        check(d, ind, sb_done(&c, d->a), S("d->p"), "RANGE");
    }

    for (int32_t i = 0; i < t->st.n_deps; i++) {
        Dep *dep = &t->st.deps[i];
        if (!dep->n_need) continue; // a dependency on nothing constrains nothing

        uint64_t *want = New(d->a, uint64_t, seen_words ? seen_words : 1);
        uint64_t  want_extra = 0;
        for (int32_t j = 0; j < dep->n_need; j++) {
            int32_t at = field_index(t, dep->need[j]);
            if (at >= 0) {
                want[at / 64] |= UINT64_C(1) << (at % 64);
                continue;
            }
            for (int32_t k = 0; k < n_dep_names; k++)
                if (str_eq(dep_names[k], dep->need[j]))
                    want_extra |= UINT64_C(1) << k;
        }

        int32_t on = field_index(t, dep->on);
        Sb      b  = sb_new(d->a);
        if (on >= 0) {
            sb_fmt(&b, "%S & %S", seen_word(d->a, t, on / 64), hex64(d, UINT64_C(1) << (on % 64)));
        } else {
            int32_t at = 0;
            for (int32_t k = 0; k < n_dep_names; k++)
                if (str_eq(dep_names[k], dep->on)) at = k;
            sb_fmt(&b, "dep_seen & %S", hex64(d, UINT64_C(1) << at));
        }
        Str on_bit = sb_done(&b, d->a);

        sb_fmt(d->b, "%s// ", ind);
        emit_comment(d->b, dep->on);
        sb_cstr(d->b, " needs");
        for (int32_t j = 0; j < dep->n_need; j++) {
            sb_ch(d->b, ' ');
            emit_comment(d->b, dep->need[j]);
        }
        sb_ch(d->b, '\n');
        sb_fmt(d->b, "%sif (SCHEMAC_VALIDATE && %S) {\n", ind, on_bit);
        for (int32_t w = 0; w < seen_words; w++) {
            if (!want[w]) continue;
            Str mask = hex64(d, want[w]);
            sb_fmt(d->b, "%s    if ((%S & %S) != %S)"
                         " %S_FAIL(d->p, %S_ERR_MISSING);\n",
                   ind, seen_word(d->a, t, w), mask, mask, d->mac, d->screaming);
        }
        if (want_extra) {
            Str mask = hex64(d, want_extra);
            sb_fmt(d->b, "%s    if ((dep_seen & %S) != %S)"
                         " %S_FAIL(d->p, %S_ERR_MISSING);\n",
                   ind, mask, mask, d->mac, d->screaming);
        }
        sb_fmt(d->b, "%s}\n", ind);
    }

    // Required names no property declares, seen only as keys went by.
    if (t->st.n_need) {
        uint64_t need = 0;
        sb_fmt(d->b, "%s//", ind);
        for (int32_t i = 0; i < t->st.n_need; i++) {
            for (int32_t k = 0; k < n_dep_names; k++)
                if (str_eq(dep_names[k], t->st.need[i])) need |= UINT64_C(1) << k;
            sb_ch(d->b, ' ');
            emit_comment(d->b, t->st.need[i]);
        }
        sb_ch(d->b, '\n');
        check(d, ind, fmt(d, "(dep_seen & $) != $", hex64(d, need), (Str){0}), S("d->p"),
              "MISSING");
    }

    if (t->st.keep_raw) sb_fmt(d->b, "%s%S_keep_end(d);\n", ind, d->fn);
    if (d->hooked[id])
        sb_fmt(d->b, "%sd->keep_depth -= %S_HOOK;\n%sd->obj = outer;\n", ind, d->mac, ind);
    depth_close(d, t, ind);
}

// --- decoding: unions --------------------------------------------------------

// Emits the case labels for the tokens a branch can open with, filling lines.
static void token_cases(D *d, unsigned tk, const char *ind)
{
    char    labels[17];
    int32_t n = 0;
    if (tk & (1u << 0)) labels[n++] = '{';
    if (tk & (1u << 1)) labels[n++] = '[';
    if (tk & (1u << 2)) labels[n++] = '"';
    if (tk & (1u << 3)) {
        labels[n++] = '-';
        for (char c = '0'; c <= '9'; c++) labels[n++] = c;
    }
    if (tk & (1u << 4)) {
        labels[n++] = 't';
        labels[n++] = 'f';
    }
    if (tk & (1u << 5)) labels[n++] = 'n';

    ptrdiff_t start = (ptrdiff_t)strlen(ind), col = start;
    sb_cstr(d->b, ind);
    for (int32_t i = 0; i < n; i++) {
        if (i && col + 10 > 80) {
            sb_fmt(d->b, "\n%s", ind);
            col = start;
        } else if (i) {
            sb_ch(d->b, ' ');
            col++;
        }
        sb_fmt(d->b, "case '%c':", labels[i]);
        col += 9;
    }
    sb_ch(d->b, '\n');
}

static void decode_rivals(D *d, const Type *t, int32_t i, const char *ind)
{
    Str any = {0};
    for (int32_t j = 0; j < t->un.n; j++) {
        if (!ir_rivals(d->ir, t, i, j)) continue;
        Str is = str_fmt(d->a, "%S(d)", checks_fn(d->checks, t->un.variants[j].type));
        any    = any.n ? str_fmt(d->a, "%S || %S", any, is) : is;
    }
    if (any.n) hold(d, (Str){0}, any, ind);
}

static void decode_branch(D *d, TypeId id, int32_t i, Str lv, const char *ind,
                          bool fresh)
{
    Type    *t  = ir_at(d->ir, id);
    Variant *v  = &t->un.variants[i];
    Str      up = to_screaming(d->a, bare_name(d->ir, t->name));
    Str      m  = dot(d, lv);

    decode_rivals(d, t, i, ind);
    sb_fmt(d->b, "%s%Skind = %S%S_%S;\n", ind, m, d->tag, up,
           to_screaming(d->a, v->cname));
    decode_member(d, v->type, v->boxed,
                  fmt(d, "$@", m, branch_name(d->a, v)), ind, fresh);
}

// The branch the opening token alone settles, or -1 when objects need evidence.
static int32_t only_object(Type *t)
{
    int32_t only = -1, n_objs = 0;
    for (int32_t i = 0; i < t->un.n; i++)
        if (t->un.variants[i].tokens == (1u << 0)) {
            only = i;
            n_objs++;
        }
    return n_objs == 1 ? only : -1;
}

static void key_tables(D *d, const Type *t, const char *ind)
{
    sb_fmt(d->b, "%sstatic const char *const keys[] = {", ind);
    for (int32_t k = 0; k < t->un.n_keys; k++)
        sb_fmt(d->b, "%s\"%Q\"", k ? ", " : "", t->un.keys[k]);
    sb_fmt(d->b, "};\n%sstatic const uint32_t lens[] = {", ind);
    for (int32_t k = 0; k < t->un.n_keys; k++)
        sb_fmt(d->b, "%s%d", k ? ", " : "", (int)t->un.keys[k].n);
    sb_cstr(d->b, "};\n");
}

static void decode_object_branches(D *d, TypeId id, Str lv, const char *ind)
{
    Type *t    = ir_at(d->ir, id);
    Str   deep = fmt(d, "$    ", str_from(ind), (Str){0});

    if (t->un.disc == DISC_TAG) {
        // Probe the shared member for a nested tag, then rewind.
        if (t->un.nest_key.n) {
            sb_fmt(d->b, "%sconst char *tag = NULL;\n%s{\n", ind, ind);
            sb_fmt(d->b, "%s    struct %SMark here = %S_mark(d);\n", ind,
                   d->ty, d->fn);
            sb_fmt(d->b, "%s    if (%S_enter(d, \"%Q\", %d))\n"
                         "%s        tag = %S_peek_tag(d, \"%Q\", %d);\n"
                         "%s    else\n%s        d->len = 0;\n",
                   ind, d->fn, t->un.nest_key, (int)t->un.nest_key.n,
                   ind, d->fn, t->un.disc_prop, (int)t->un.disc_prop.n, ind, ind);
            sb_fmt(d->b, "%s    %S_release(d, here);\n%s}\n", ind, d->fn, ind);
        } else {
            sb_fmt(d->b, "%sconst char *tag = %S_peek_tag(d, \"%Q\", %d);\n",
                   ind, d->fn, t->un.disc_prop,
                   (int)t->un.disc_prop.n);
        }
        int32_t n_tags = 0;
        for (int32_t i = 0; i < t->un.n; i++)
            if (t->un.variants[i].tokens == (1u << 0))
                n_tags += t->un.variants[i].n_disc;
        Str *tags = New(d->a, Str, n_tags);
        n_tags = 0;
        for (int32_t i = 0; i < t->un.n; i++)
            if (t->un.variants[i].tokens == (1u << 0))
                for (int32_t k = 0; k < t->un.variants[i].n_disc; k++)
                    tags[n_tags++] = t->un.variants[i].disc_values[k];
        int32_t tbyte = ir_min_byte(tags, n_tags);

        for (int32_t i = 0; i < t->un.n; i++) {
            Variant *v = &t->un.variants[i];
            if (v->tokens != (1u << 0) || v->n_disc == 0) continue;
            sb_fmt(d->b, "%sif (", ind);
            spells(d, "tag", v->disc_values, v->n_disc, tbyte, ind);
            sb_cstr(d->b, " {\n");
            decode_branch(d, id, i, lv, deep.p, true);
            sb_fmt(d->b, "%s    return;\n%s}\n", ind, ind);
        }
        sb_fmt(d->b, "%s%S_FAIL(d->p, %S_ERR_AMBIGUOUS);\n", ind, d->mac, d->screaming);
        return;
    }

    // Required and refused keys are disjoint, so one mask tests both.
    key_tables(d, t, ind);
    if (t->un.nest_key.n) {
        sb_fmt(d->b, "%suint64_t have = 0;\n%s{\n", ind, ind);
        sb_fmt(d->b, "%s    struct %SMark here = %S_mark(d);\n", ind, d->ty,
               d->fn);
        sb_fmt(d->b, "%s    if (%S_enter(d, \"%Q\", %d))\n"
                     "%s        have = %S_peek_keys(d, keys, lens, %d);\n",
               ind, d->fn, t->un.nest_key, (int)t->un.nest_key.n,
               ind, d->fn, (int)t->un.n_keys);
        sb_fmt(d->b, "%s    %S_release(d, here);\n%s}\n", ind, d->fn, ind);
    } else {
        sb_fmt(d->b, "%suint64_t have = %S_peek_keys(d, keys, lens, %d);\n", ind,
               d->fn, (int)t->un.n_keys);
    }

    int32_t n_objs = 0;
    for (int32_t i = 0; i < t->un.n; i++) n_objs += t->un.variants[i].tokens == (1u << 0);
    for (int32_t at = 0; at < n_objs; at++) {
        int32_t  i = t->un.order[at];
        Variant *v = &t->un.variants[i];
        sb_fmt(d->b, "%sif ((have & %S) == %S) {\n", ind,
               hex64(d, v->need | v->deny), hex64(d, v->need));
        decode_branch(d, id, i, lv, deep.p, true);
        sb_fmt(d->b, "%s    return;\n%s}\n", ind, ind);
    }
    sb_fmt(d->b, "%s%S_FAIL(d->p, %S_ERR_AMBIGUOUS);\n", ind, d->mac, d->screaming);
}

static void decode_ranked(D *d, TypeId id, Str lv, const char *ind)
{
    Type *t    = ir_at(d->ir, id);
    Str   deep = fmt(d, "$    ", str_from(ind), (Str){0});
    Str   up   = to_screaming(d->a, bare_name(d->ir, t->name));
    Str   hook = fmt(d, "$_CHOOSE_@", d->screaming, up);

    // Of those that declare equally much of a value, the first goes first.
    sb_fmt(d->b, "%sstatic const struct %SBranch of[] = {", ind, d->ty);
    ptrdiff_t col = WRAP;
    for (int32_t at = 0; at < t->un.n; at++) {
        int32_t        i = t->un.order[at];
        const Variant *v = &t->un.variants[i];
        Str row = str_fmt(d->a, " {%d, %S, %S, %S, %S},", (int)i + 1,
                          hex64(d, v->need | v->of_tag | v->of_type), hex64(d, v->deny),
                          hex64(d, v->decl),
                          v->doubt ? checks_held(d->checks, v->type) : S("NULL"));
        if (col + row.n > WRAP) {
            sb_fmt(d->b, "\n%s   ", ind);
            col = (ptrdiff_t)strlen(ind) + 3;
        }
        sb_str(d->b, row);
        col += row.n;
    }
    sb_fmt(d->b, "\n%s};\n", ind);

    // Keep the helper name in the generated comment. Runtime pruning depends on it.
    sb_fmt(d->b, "#ifdef %S\n"
                 "%s// %S(span, d) selects a branch from the raw value.\n"
                 "%s// %S_member(d, \"k\", 1) reads sibling k.\n"
                 "%sstruct Raw span = %S_peek_raw(d);\n"
                 "%s(void)span; (void)of;\n"
                 "%sint pick = %S(span, d);\n#else\n",
           hook, ind, hook, ind, d->lower, ind, d->fn, ind, ind, hook);
    if (t->un.n_keys) {
        key_tables(d, t, ind);
        sb_fmt(d->b, "%suint64_t have = %S_peek_keys(d, keys, lens, %d);\n", ind, d->fn,
               (int)t->un.n_keys);
    } else {
        sb_fmt(d->b, "%sschemac__ws(d);\n%suint64_t have = 0;\n", ind, ind);
    }
    if (t->un.disc_prop.n)
        sb_fmt(d->b, "%sconst char *tag = %S_peek_tag(d, \"%Q\", %d);\n", ind, d->fn,
               t->un.disc_prop, (int)t->un.disc_prop.n);
    uint64_t done = 0;
    for (int32_t i = 0; i < t->un.n; i++) {
        const Variant *v = &t->un.variants[i];
        if (v->of_type & ~done)
            sb_fmt(d->b, "%sif (%S) have |= %S;\n", ind,
                   opens(d->checks, v->tokens).s, hex64(d, v->of_type));
        if (v->of_tag & ~done) {
            sb_fmt(d->b, "%sif (tag && (", ind);
            spells(d, "tag", v->disc_values, v->n_disc, -2, ind);
            sb_fmt(d->b, ") have |= %S;\n", hex64(d, v->of_tag));
        }
        done |= v->of_type | v->of_tag;
    }
    sb_fmt(d->b, "%sint pick = %S_choose(d, of, %d, have);\n#endif\n", ind, d->fn,
           (int)t->un.n);

    sb_fmt(d->b, "%sswitch (pick) {\n", ind);
    for (int32_t i = 0; i < t->un.n; i++) {
        sb_fmt(d->b, "%scase %S%S_%S:\n", ind, d->tag, up,
               to_screaming(d->a, t->un.variants[i].cname));
        decode_branch(d, id, i, lv, deep.p, false);
        sb_fmt(d->b, "%s    break;\n", ind);
    }
    sb_fmt(d->b, "%sdefault: %S_FAIL(d->p, %S_ERR_AMBIGUOUS);\n%s}\n", ind, d->mac,
           d->screaming, ind);
}

// Unions are always named, so this is the whole body of their decoder.
static void decode_union(D *d, TypeId id, Str lv, const char *ind)
{
    Type *t    = ir_at(d->ir, id);
    Str   deep = fmt(d, "$    ", str_from(ind), (Str){0});

    if (t->un.disc == DISC_RANK) {
        decode_ranked(d, id, lv, ind);
        return;
    }

    sb_fmt(d->b, "%sschemac__ws(d);\n", ind);

    int32_t objs = 0, others = 0;
    for (int32_t i = 0; i < t->un.n; i++) {
        if (t->un.variants[i].tokens == (1u << 0)) objs++;
        else                                       others++;
    }
    int32_t only = only_object(t);

    if (others == 0) {
        if (only >= 0) decode_branch(d, id, only, lv, ind, true);
        else           decode_object_branches(d, id, lv, ind);
        return;
    }

    sb_fmt(d->b, "%sswitch (*d->p) {\n", ind);
    for (int32_t i = 0; i < t->un.n; i++) {
        Variant *v = &t->un.variants[i];
        if (v->tokens == (1u << 0)) continue;
        token_cases(d, objs ? v->tokens & ~(unsigned)(1u << 0) : v->tokens, ind);
        decode_branch(d, id, i, lv, deep.p, false);
        sb_fmt(d->b, "%s    break;\n", ind);
    }
    if (only >= 0) {
        sb_fmt(d->b, "%sdefault:\n", ind);
        decode_branch(d, id, only, lv, deep.p, false);
    } else if (objs) {
        sb_fmt(d->b, "%sdefault: {\n", ind);
        decode_object_branches(d, id, lv, deep.p);
        sb_fmt(d->b, "%s}\n", ind);
    } else {
        sb_fmt(d->b, "%sdefault: %S_FAIL(d->p, %S_ERR_TYPE);\n", ind,
               d->mac, d->screaming);
    }
    sb_fmt(d->b, "%s}\n", ind);
}

// --- decoding: dispatch ------------------------------------------------------

static void decode_asserts(D *d, TypeId id, const char *ind)
{
    static const char *const what[] = {
        [A_NOT]      = "not",      [A_ALL]   = "allOf",         [A_IF]    = "if",
        [A_CONTAINS] = "contains", [A_NAMES] = "propertyNames",
        [A_PROPS]    = "unevaluatedProperties", [A_ITEMS] = "unevaluatedItems",
    };
    Type *t = ir_at(d->ir, id);
    sb_fmt(d->b, "%sif (SCHEMAC_VALIDATE) {\n%s    %S_vet(d);\n", ind, ind, d->fn);
    for (int32_t i = 0; i < t->n_asserts; i++)
        sb_fmt(d->b, "%s    if (%S)\n%s        %S_FAIL(d->p, %S_ERR_SCHEMA); // %s\n", ind,
               checks_broken(d->checks, id, i), ind, d->mac, d->screaming,
               what[t->asserts[i].kind]);
    sb_fmt(d->b, "%s}\n", ind);
}

static void decode_body(D *d, TypeId id, Str lv, const char *ind)
{
    if (ir_at(d->ir, id)->n_asserts) decode_asserts(d, id, ind);
    switch (ir_at(d->ir, id)->kind) {
    case T_ENUM:
        decode_enum(d, id, lv, ind);
        return;
    case T_ARRAY:
        decode_array(d, id, lv, ind);
        return;
    case T_MAP:
        decode_map(d, id, lv, ind);
        return;
    case T_TUPLE:
        decode_tuple(d, id, lv, ind);
        return;
    case T_STRUCT:
        decode_struct_body(d, id, lv, ind);
        return;
    case T_UNION:
        decode_union(d, id, lv, ind);
        return;
    default:
        decode_scalar(d, id, lv, ind);
        return;
    }
}

static bool has_locals(const D *d, TypeId id)
{
    const Type *t = ir_at(d->ir, id);
    switch (t->kind) {
    case T_ENUM: case T_MAP: case T_TUPLE: case T_UNION:
        return true;
    case T_ARRAY:
        return !t->exact;
    case T_STRUCT:
        return t->st.n || d->hooked[id];
    case T_NUM:
        return t->num.mult || (t->num.repr == NUM_F32 && num_checked(t));
    default:
        return false;
    }
}

static void decode_pinned(D *d, TypeId id, const char *ind)
{
    Type *t = ir_at(d->ir, id);
    if (t->n_asserts) decode_asserts(d, id, ind);
    if (t->kind == T_NULL) {
        decode_scalar(d, id, (Str){0}, ind);
        return;
    }
    if (t->kind == T_ENUM) {
        Str v = t->en.values[0];
        sb_fmt(d->b, "%s%S_const(d, \"%Q\", %d);\n", ind, d->fn, v, (int)v.n);
        return;
    }
    const char *in = fmt(d, "$    ", str_from(ind), (Str){0}).p;
    sb_fmt(d->b, "%sif (!SCHEMAC_VALIDATE) {\n%s%S_skip(d);\n%s} else ", ind, in, d->fn, ind);
    switch (t->kind) {
    case T_INT: {
        Wide v = t->num.n_ints ? t->num.ints[0] : t->num.lo;
        Sb   c = sb_new(d->a);
        if (v < INT64_MIN)
            sb_fmt(&c, "%S_real(d, 64) != %f", d->fn, (double)v);
        else
            or_int(&c, fmt(d, v > INT64_MAX ? "$_u64(d)" : "$_i64(d)", d->fn, (Str){0}), "!=", v);
        sb_fmt(d->b, "if (%S) {\n%s%S_FAIL(d->p, %S_ERR_RANGE);\n", sb_done(&c, d->a), in,
               d->mac, d->screaming);
        break;
    }
    case T_NUM:
        sb_fmt(d->b, "if (%S_%s != %f) {\n%s%S_FAIL(d->p, %S_ERR_RANGE);\n",
               d->fn, num_reader[t->num.repr].call,
               t->num.n_allowed ? t->num.allowed[0] : t->num.min, in, d->mac,
               d->screaming);
        break;
    case T_BOOL:
        sb_fmt(d->b, "if (%S_bool(d) != %s) {\n%s%S_FAIL(d->p, %S_ERR_ENUM);\n", d->fn,
               t->boo.only ? "true" : "false", in, d->mac, d->screaming);
        break;
    case T_RAW: {
        Str v = t->raw.allowed[0];
        sb_fmt(d->b, "{\n%sstruct Raw r = %S_raw(d);\n"
                     "%sif (!%S_json_eq(r.p, r.n, \"%Q\", %d))"
                     " %S_FAIL(r.p, %S_ERR_ENUM);\n",
               in, d->fn, in, d->fn, v, (int)v.n, d->mac, d->screaming);
        break;
    }
    case T_STRUCT:
        sb_cstr(d->b, "{\n");
        decode_struct_body(d, id, (Str){0}, in);
        break;
    case T_TUPLE:
        sb_cstr(d->b, "{\n");
        decode_tuple(d, id, (Str){0}, in);
        break;
    case T_ARRAY:
        sb_cstr(d->b, "{\n");
        decode_array(d, id, (Str){0}, in);
        break;
    default:
        die("no pinned decoder for %.*s", (int)t->path.n, t->path.p);
    }
    sb_fmt(d->b, "%s}\n", ind);
}

// Scope locals to avoid name collisions and case labels that bypass
// initialization.
static void decode_into(D *d, TypeId id, Str lv, const char *ind, bool fresh)
{
    Type *t = ir_at(d->ir, id);
    if (!ir_stores(d->ir, id)) {
        decode_pinned(d, id, ind);
        return;
    }

    if (has_fn(t)) {
        sb_fmt(d->b, "%s%S(d, %S);\n", ind, dec_fn(d, id), addr(d, lv));
        return;
    }
    if (fresh || !has_locals(d, id)) {
        decode_body(d, id, lv, ind);
        return;
    }
    sb_fmt(d->b, "%s{\n", ind);
    decode_body(d, id, lv, fmt(d, "$    ", str_from(ind), (Str){0}).p);
    sb_fmt(d->b, "%s}\n", ind);
}

static void decode_member(D *d, TypeId id, bool boxed, Str lv, const char *ind,
                          bool fresh)
{
    if (boxed) {
        sb_fmt(d->b, "%s%S = %S_NEW(d->data, %S, 1);\n", ind, lv, d->mac,
               codec_type(d->a, ir_at(d->ir, id)));
        lv = fmt(d, "(*$)", lv, (Str){0});
    }
    decode_into(d, id, lv, ind, fresh);
}

// --- codec order -------------------------------------------------------------

enum { UNSEEN, OPEN, DONE };

// Callees first. proto marks forward declarations.
typedef struct {
    TypeId *ids;
    int32_t n;
    bool   *proto;
} CodecOrder;

typedef struct {
    CodecOrder o;
    uint8_t   *st;
} Walk;

static void order_visit(Ir *ir, TypeId id, Walk *w);

// Follow calls through inline types.
static void order_kids(Ir *ir, TypeId from, TypeId id, Walk *w);

static void order_edge(Ir *ir, TypeId from, TypeId to, Walk *w)
{
    if (!has_fn(ir_at(ir, to)) || !ir_stores(ir, to)) {
        order_kids(ir, from, to, w);
        return;
    }
    if (w->st[to] == UNSEEN)                  order_visit(ir, to, w);
    else if (w->st[to] == OPEN && to != from) w->o.proto[to] = true;
}

static void order_kids(Ir *ir, TypeId from, TypeId id, Walk *w)
{
    Type *t = ir_at(ir, id);
    switch (t->kind) {
    case T_ARRAY:
        order_edge(ir, from, t->arr.elem, w);
        return;
    case T_MAP:
        order_edge(ir, from, t->map.val, w);
        return;
    case T_TUPLE:
        for (int32_t i = 0; i < t->tup.n; i++)
            order_edge(ir, from, t->tup.fields[i].type, w);
        if (t->tup.rest != NO_TYPE) order_edge(ir, from, t->tup.rest, w);
        return;
    case T_STRUCT:
        for (int32_t i = 0; i < t->st.n; i++)
            if (!t->st.fields[i].discard)
                order_edge(ir, from, t->st.fields[i].type, w);
        for (int32_t i = 0; i < t->st.n_routes; i++)
            order_edge(ir, from, t->st.routes[i].type, w);
        if (t->st.extra != NO_TYPE) order_edge(ir, from, t->st.extra, w);
        return;
    case T_UNION:
        for (int32_t i = 0; i < t->un.n; i++)
            order_edge(ir, from, t->un.variants[i].type, w);
        return;
    default:
        return;
    }
}

static void order_visit(Ir *ir, TypeId id, Walk *w)
{
    w->st[id] = OPEN;
    order_kids(ir, id, id, w);
    w->st[id] = DONE;
    w->o.ids[w->o.n++] = id;
}

static CodecOrder codec_order(Ir *ir, Arena *a)
{
    Walk w = {
        .o  = {.ids = New(a, TypeId, ir->n), .proto = New(a, bool, ir->n)},
        .st = New(a, uint8_t, ir->n),
    };
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (t->is_def && has_fn(t) && w.st[id] == UNSEEN)
            order_visit(ir, id, &w);
    }
    return w.o;
}

// --- decoding: entry ---------------------------------------------------------

// An object answers for the hooks inside it, so they stop there.
static bool passes_hook(const D *d, TypeId id)
{
    return ir_at(d->ir, id)->kind != T_STRUCT && d->hooked[id];
}

static bool calls_hook(const D *d, TypeId id)
{
    const Type *t = ir_at(d->ir, id);
    switch (t->kind) {
    case T_ARRAY: return passes_hook(d, t->arr.elem);
    case T_MAP:   return passes_hook(d, t->map.val);
    case T_TUPLE:
        for (int32_t i = 0; i < t->tup.n; i++)
            if (passes_hook(d, t->tup.fields[i].type)) return true;
        return t->tup.rest != NO_TYPE && passes_hook(d, t->tup.rest);
    case T_STRUCT:
        for (int32_t i = 0; i < t->st.n; i++)
            if (passes_hook(d, t->st.fields[i].type)) return true;
        for (int32_t i = 0; i < t->st.n_routes; i++)
            if (passes_hook(d, t->st.routes[i].type)) return true;
        return t->st.extra != NO_TYPE && passes_hook(d, t->st.extra);
    case T_UNION:
        if (t->un.disc == DISC_RANK) return true;
        for (int32_t i = 0; i < t->un.n; i++)
            if (passes_hook(d, t->un.variants[i].type)) return true;
        return false;
    default: return false;
    }
}

// Whether one container read ahead of time may be inside another. Reading either
// again would take time quadratic in their depth, so what is inside is recorded.
static bool scans_nest(D *d)
{
    Ir   *ir   = d->ir;
    bool *scan = New(d->a, bool, ir->n), *below = New(d->a, bool, ir->n);
    for (TypeId id = 1; id < (TypeId)ir->n; id++) scan[id] = scans(d, &ir->types[id]);
    for (bool again = true; again; ) {
        again = false;
        for (TypeId id = 1; id < (TypeId)ir->n; id++)
            for (int32_t i = 0; i < ir_child_count(ir, id) && !below[id]; i++) {
                TypeId kid = ir_child(ir, id, i);
                if (kid == NO_TYPE || !(scan[kid] || below[kid])) continue;
                if (scan[id]) return true;
                below[id] = again = true;
            }
    }
    return false;
}

static ptrdiff_t longest(ptrdiff_t n, const Str *s, int32_t n_s)
{
    for (int32_t i = 0; i < n_s; i++) n = s[i].n > n ? s[i].n : n;
    return n;
}

typedef struct {
    bool      nest; // what they scan may be scanned again
    bool      bags; // they keep names the schema does not have
    ptrdiff_t name; // the longest name or tag they look for
} Reads;

// A hook may read siblings already decoded, so it needs them left as they came.
static void emit_hook_test(D *d)
{
    const char *sep = "#if ";
    for (TypeId id = 1; id < (TypeId)d->ir->n; id++) {
        const Type *t = &d->ir->types[id];
        if (t->kind != T_UNION || t->un.disc != DISC_RANK) continue;
        sb_fmt(d->b, "%sdefined(%S_CHOOSE_%S)", sep, d->screaming,
               to_screaming(d->a, bare_name(d->ir, t->name)));
        sep = " || \\\n    ";
    }
    sb_fmt(d->b, "\n#  define %S_HOOK 1 // keep the input of objects it can read\n"
                 "#else\n#  define %S_HOOK 0\n#endif\n\n", d->mac, d->mac);
}

static Reads emit_decoders(Ir *ir, Arena *a, Sb *b, Patterns rx, Checks *checks)
{
    Names nm = module_names(ir, a);
    D     d  = {
        .ir = ir, .a = a, .b = b, .rx = rx, .checks = checks, .tag = nm.tag,
        .screaming = nm.screaming, .fn = nm.fn, .mac = nm.mac, .ty = nm.ty,
        .lower = nm.lower,
    };

    d.hooked = New(a, bool, ir->n);
    for (bool more = true; more;) { // a type can hold itself
        more = false;
        for (TypeId id = 1; id < (TypeId)ir->n; id++)
            if (!d.hooked[id] && calls_hook(&d, id)) more = d.hooked[id] = true;
    }

    ptrdiff_t name = 0;
    bool      hook = false;
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        const Type *t = &ir->types[id];
        d.keeps |= t->kind == T_STRUCT && (t->st.keep_raw || d.hooked[id]);
        hook    |= t->kind == T_STRUCT && d.hooked[id];
        d.bags  |= t->kind == T_STRUCT && (t->st.n_routes || t->st.extra != NO_TYPE);
        d.needs += t->kind == T_STRUCT && any_required(t);
        if (t->kind == T_STRUCT) {
            Str    *names = NULL;
            int32_t n     = watched(a, t, &names);
            name = longest(name, names, n);
            for (int32_t i = 0; i < t->st.n; i++) name = longest(name, &t->st.fields[i].json, 1);
        } else if (t->kind == T_UNION) {
            name = longest(name, t->un.keys, t->un.n_keys);
            name = longest(name, &t->un.nest_key, 1);
            name = longest(name, &t->un.disc_prop, 1);
            for (int32_t i = 0; i < t->un.n; i++)
                name = longest(name, t->un.variants[i].disc_values, t->un.variants[i].n_disc);
        }
    }

    if (hook) emit_hook_test(&d);

    CodecOrder o = codec_order(ir, a);
    for (int32_t i = 0; i < o.n; i++) {
        TypeId id = o.ids[i];
        Type  *t  = &ir->types[id];
        if (!o.proto[id]) continue;
        sb_fmt(b, "static void %S(struct Schemac__Dec *d, %S *out);\n",
               dec_fn(&d, id), codec_type(a, t));
    }
    sb_ch(b, '\n');

    for (int32_t i = 0; i < o.n; i++) {
        TypeId id = o.ids[i];
        Type  *t  = &ir->types[id];
        d.label = 0;
        sb_fmt(b, "static void %S(struct Schemac__Dec *d, %S *out)\n{\n",
               dec_fn(&d, id), codec_type(a, t));
        if (t->kind == T_TUPLE && !ir_stores(ir, id)) sb_cstr(b, "    (void)out;\n");
        decode_body(&d, id, S("(*out)"), "    ");
        sb_cstr(b, "}\n\n");
    }
    return (Reads){scans_nest(&d), d.bags, name};
}

// --- encoding ----------------------------------------------------------------
//
// Encoders return the full length even on truncation. Caller checks run
// independently of SCHEMAC_VALIDATE.

typedef struct {
    Ir      *ir;
    Arena   *a;
    Sb      *b;
    Patterns rx; // the matchers the decoders emit
    Str      tag, screaming, fn, mac, ty;
    int32_t  loops; // open loops over elements, whose indices must differ
    int32_t  uses[4]; // of the member writers
    // The last statement that write_json emitted, and what it writes.
    ptrdiff_t start, end;
    Sb        json;
} N;

static void encode_value(N *n, TypeId id, Str v, const char *ind);

static Str join(N *n, const char *f, Str x, Str y) { return fill(n->a, f, x, y); }
static Str enc_dot(N *n, Str v)                        { return member_of(n->a, v); }
static Str enc_loop_index(N *n)                        { return index_name(n->a, n->loops); }

static Str member(N *n, Str m, Str cname, bool boxed)
{
    Str v = join(n, "$@", m, cname);
    return boxed ? join(n, "(*$)", v, (Str){0}) : v;
}

static void check_boxed(N *n, const Type *t, Str m, Str cname, const char *ind)
{
    sb_fmt(n->b, "%sif (!%S%S) %S_ENC_FAIL(\"%Q.%Q\", %S_ERR_MISSING);\n", ind, m, cname,
           n->mac, bare_name(n->ir, t->name), cname, n->screaming);
}

// Write compact JSON text, in one statement with any just before it. A lone comma
// after a bracket stays apart: dropped or not, it says that a value follows.
static void write_json(N *n, const char *ind, Str text)
{
    bool joins = n->b->len == n->end;
    bool first = joins && text.p[0] == ',' && strchr("{[", n->json.p[n->json.len - 1]);
    if (!joins || (first && text.n == 1)) {
        n->start    = n->b->len;
        n->json.len = 0;
    } else if (first) {
        text = str_cut(text, 1);
    }
    sb_str(&n->json, text);
    n->b->len = n->start;
    sb_fmt(n->b, "%sschemac__json(e, \"%Q\", %d);\n", ind,
           (Str){n->json.p, n->json.len}, (int)n->json.len);
    n->end = n->b->len;
}

static Str enc_fn(N *n, TypeId id)
{
    return join(n, "$_enc_@", n->fn, bare_name(n->ir, ir_at(n->ir, id)->fn));
}

// --- encoding: leaves --------------------------------------------------------

static void encode_enum(N *n, TypeId id, Str v, const char *ind)
{
    Type *t  = ir_at(n->ir, id);
    Str   up = to_screaming(n->a, bare_name(n->ir, t->name));

    // Reject unset or invalid enum values to avoid emitting a key without a value.
    Sb d = sb_new(n->a);
    sb_fmt(&d, "%S_ENC_FAIL(\"%Q\", %S_ERR_MISSING);", n->mac,
           bare_name(n->ir, t->name), n->screaming);
    Str fail = sb_done(&d, n->a);

    Str      *body  = New(n->a, Str, t->en.n ? t->en.n : 1);
    ptrdiff_t label = 0, widest = 0;
    for (int32_t i = 0; i < t->en.n; i++) {
        Str json = to_json(n->a, t->en.values[i]);
        Sb  b    = sb_new(n->a);
        sb_fmt(&b, "schemac__put(e, \"\\\"%Q\\\"\", %d); break;", json,
               (int)json.n + 2);
        body[i] = sb_done(&b, n->a);

        ptrdiff_t w = n->tag.n + up.n + t->en.names[i].n + 2;
        if (w > label)         label = w;
        if (body[i].n > widest) widest = body[i].n;
    }
    ptrdiff_t lead = (ptrdiff_t)strlen(ind) + 5;
    ptrdiff_t own  = 0; // widest line with each label paying only its own width
    for (int32_t i = 0; i < t->en.n; i++) {
        ptrdiff_t w = n->tag.n + up.n + t->en.names[i].n + 2 + 1 + body[i].n;
        if (w > own) own = w;
    }
    bool pad   = lead + label + 1 + widest <= 80;
    bool split = !pad && lead + own > 80;

    sb_fmt(n->b, "%sswitch (%S) {\n", ind, v);
    for (int32_t i = 0; i < t->en.n; i++) {
        ptrdiff_t w = n->tag.n + up.n + t->en.names[i].n + 2;
        sb_fmt(n->b, "%scase %S%S_%S:", ind, n->tag, up, t->en.names[i]);
        // Leave indivisible labels and bodies over the line limit.
        if (split) sb_fmt(n->b, "\n%s    ", ind);
        else
            for (ptrdiff_t s = pad ? label - w : 0; s >= 0; s--)
                sb_ch(n->b, ' ');
        sb_fmt(n->b, "%S\n", body[i]);
    }

    sb_fmt(n->b, "%sdefault:", ind);
    if (split || (ptrdiff_t)strlen(ind) + 9 + fail.n > 80)
        sb_fmt(n->b, "\n%s    ", ind);
    else
        sb_ch(n->b, ' ');
    sb_fmt(n->b, "%S\n", fail);

    sb_fmt(n->b, "%s}\n", ind);
}

// Reject a count past the end of storage in place.
static void check_count(N *n, const Type *t, Str m, const char *ind)
{
    if (overfills(t))
        sb_fmt(n->b, "%sif (%Sn > %l)\n%s    %S_ENC_FAIL(\"a count past its capacity\", "
                     "%S_ERR_RANGE);\n",
               ind, m, t->cap, ind, n->mac, n->screaming);
}

static void encode_leaf(N *n, TypeId id, Str v, const char *ind)
{
    Type *t = ir_at(n->ir, id);
    switch (t->kind) {
    case T_BOOL:
        sb_fmt(n->b, "%s%S_enc_bool(e, %S);\n", ind, n->fn, v);
        return;
    case T_INT:
        sb_fmt(n->b, "%s%S_enc_%s(e, %S);\n", ind, n->fn,
               num_is_unsigned(t->num.repr) ? "u64" : "i64", v);
        return;
    case T_NUM:
        sb_fmt(n->b, "%s%S_enc_real(e, %S, %d);\n", ind, n->fn, v,
               t->num.repr == NUM_F32 ? 32 : 64);
        return;
    case T_STR:
        if (t->cap)
            sb_fmt(n->b, "%s%S_enc_inline(e, %S, sizeof %S);\n", ind, n->fn, v, v);
        else
            sb_fmt(n->b, "%sschemac__enc_cstr(e, %S);\n", ind, v);
        return;
    case T_BYTES:
        if (t->cap) {
            check_count(n, t, enc_dot(n, v), ind);
            sb_fmt(n->b, "%s{\n%s    struct Bytes b = {(unsigned char *)%S.v, %S.n};\n", ind,
                   ind, v, v);
            sb_fmt(n->b, "%s    %S_enc_bytes(e, b);\n%s}\n", ind, n->fn, ind);
            return;
        }
        sb_fmt(n->b, "%s%S_enc_bytes(e, %S);\n", ind, n->fn, v);
        return;
    case T_RAW:   sb_fmt(n->b, "%s%S_enc_raw(e, %S);\n",   ind, n->fn, v); return;
    case T_NULL:  write_json(n, ind, S("null")); return;
    default:      die("not a leaf");
    }
}

// --- encoding: containers ----------------------------------------------------

static void encode_array(N *n, TypeId id, Str v, const char *ind)
{
    Type *t    = ir_at(n->ir, id);
    Str   m    = enc_dot(n, v);
    Str   deep = join(n, "$    ", str_from(ind), (Str){0});
    Str   i    = enc_loop_index(n);
    Str   list = is_c_array(t) ? v : join(n, "$v", m, (Str){0});

    Sb count = sb_new(n->a);
    if (t->exact) sb_i64(&count, t->cap);
    else          sb_fmt(&count, "%Sn", m);

    check_count(n, t, m, ind);
    write_json(n, ind, S("["));
    sb_fmt(n->b, "%sfor (uint32_t %S = 0; %S < %S; %S++) {\n", ind, i, i,
           sb_done(&count, n->a), i);
    write_json(n, deep.p, S(","));
    n->loops++;
    encode_value(n, t->arr.elem, member(n, join(n, "$[@]", list, i), (Str){0}, t->boxed),
                 deep.p);
    n->loops--;
    sb_fmt(n->b, "%s}\n", ind);
    write_json(n, ind, S("]"));
}

static void encode_map(N *n, TypeId id, Str v, const char *ind)
{
    Type *t    = ir_at(n->ir, id);
    Str   m    = enc_dot(n, v);
    Str   deep = join(n, "$    ", str_from(ind), (Str){0});
    Str   i    = enc_loop_index(n);

    check_count(n, t, m, ind);
    write_json(n, ind, S("{"));
    sb_fmt(n->b, "%sfor (uint32_t %S = 0; %S < %Sn; %S++) {\n", ind, i, i, m, i);
    write_json(n, deep.p, S(","));
    sb_fmt(n->b, "%s    schemac__enc_cstr(e, %Sv[%S].k);\n", ind, m, i);
    write_json(n, deep.p, S(":"));
    n->loops++;
    encode_value(n, t->map.val,
                 member(n, m, join(n, "v[$].v", i, (Str){0}), t->boxed), deep.p);
    n->loops--;
    sb_fmt(n->b, "%s}\n", ind);
    write_json(n, ind, S("}"));
}

static void encode_tuple(N *n, TypeId id, Str v, const char *ind)
{
    Type *t    = ir_at(n->ir, id);
    Str   m    = enc_dot(n, v);
    Str   deep = join(n, "$    ", str_from(ind), (Str){0});

    if (is_short(t)) {
        int64_t lo = t->tup.min_items, hi = t->tup.n;
        if (t->tup.has_max_items && t->tup.max_items < hi) hi = t->tup.max_items;
        sb_fmt(n->b, "%sif (", ind);
        if (lo > 0) sb_fmt(n->b, "%Sn < %l || ", m, lo);
        sb_fmt(n->b, "%Sn > %l", m, hi);
        if (t->tup.rest != NO_TYPE)
            sb_fmt(n->b, " || (%Sn < %d && %Srest.n)", m, (int)t->tup.n, m);
        sb_fmt(n->b, ")\n%s    %S_ENC_FAIL(\"%Q\", %S_ERR_RANGE);\n", ind,
               n->mac, bare_name(n->ir, t->name), n->screaming);
    }
    write_json(n, ind, S("["));
    for (int32_t i = 0; i < t->tup.n; i++) {
        bool        maybe = i >= t->tup.min_items;
        const char *in    = maybe ? deep.p : ind;
        if (maybe) sb_fmt(n->b, "%sif (%Sn > %d) {\n", ind, m, (int)i);
        write_json(n, in, S(","));
        Field *f = &t->tup.fields[i];
        if (f->boxed) check_boxed(n, t, m, f->cname, in);
        encode_value(n, f->type, member(n, m, f->cname, f->boxed), in);
        if (maybe) sb_fmt(n->b, "%s}\n", ind);
    }
    if (t->tup.rest != NO_TYPE) {
        sb_fmt(n->b, "%sfor (uint32_t i = 0; i < %Srest.n; i++) {\n", ind, m);
        write_json(n, deep.p, S(","));
        n->loops++;
        encode_value(n, t->tup.rest, join(n, "$rest.v[i]", m, (Str){0}), deep.p);
        n->loops--;
        sb_fmt(n->b, "%s}\n", ind);
    }
    write_json(n, ind, S("]"));
}

// A bag's members after the declared ones. Under validation, a key that repeats
// a declared one is refused: it costs O(members * declared keys), where
// enc_raw_except skips declared keys for keep_raw instead.
static void encode_bag(N *n, const Type *t, Str m, Str bag, TypeId type,
                       const char *ind)
{
    Str at   = join(n, "$@", m, bag);
    Str deep = join(n, "$    ", str_from(ind), (Str){0});
    sb_fmt(n->b, "%sfor (uint32_t i = 0; i < %S.n; i++) {\n", ind, at);
    for (int32_t f = 0; f < t->st.n; f++)
        sb_fmt(n->b, "%s    if (SCHEMAC_VALIDATE && strcmp(%S.v[i].k, \"%Q\") == 0)\n"
                     "%s        %S_ENC_FAIL(%S.v[i].k, %S_ERR_DUPLICATE);\n",
               ind, at, t->st.fields[f].json, ind, n->mac, at, n->screaming);
    write_json(n, deep.p, S(","));
    sb_fmt(n->b, "%s    schemac__enc_cstr(e, %S.v[i].k);\n", ind, at);
    write_json(n, deep.p, S(":"));
    n->loops++;
    encode_value(n, type, join(n, "$.v[i].v", at, (Str){0}), deep.p);
    n->loops--;
    sb_fmt(n->b, "%s}\n", ind);
}

static Str routed_fn(N *n, TypeId id)
{
    return join(n, "$_routed", enc_fn(n, id), (Str){0});
}

static void emit_routed(N *n, TypeId id)
{
    Type *t = ir_at(n->ir, id);
    sb_fmt(n->b, "static bool %S(const void *self, const char *k, const char *end)\n"
                 "{\n", routed_fn(n, id));
    sb_cstr(n->b, "    uint32_t n = (uint32_t)(end - k - 2);\n");
    for (int32_t i = 0; i < t->st.n; i++) {
        const Field *f = &t->st.fields[i];
        if (f->discard)
            sb_fmt(n->b, "    if (n == %d && memcmp(k + 1, \"%Q\", n) == 0) return false;\n",
                   (int)f->json.n, f->json);
    }
    sb_cstr(n->b, "    if (!memchr(k + 1, '\\\\', n))\n        return ");
    for (int32_t i = 0; i < t->st.n_routes; i++)
        sb_fmt(n->b, "%s%S(k + 1, n)", i ? " ||\n               " : "",
               matcher_of(n->rx, t->st.routes[i].pattern));
    sb_cstr(n->b, ";\n");
    Str type = codec_type(n->a, t);
    sb_fmt(n->b, "    const %S *v = (const %S *)self;\n", type, type);
    for (int32_t i = 0; i < t->st.n_routes; i++) {
        Str bag = t->st.routes[i].cname;
        sb_fmt(n->b, "    for (uint32_t i = 0; i < v->%S.n; i++)\n"
                     "        if (%S_val_is(k, end, v->%S.v[i].k,"
                     " (uint32_t)strlen(v->%S.v[i].k)))\n"
                     "            return true;\n",
               bag, n->fn, bag, bag);
    }
    sb_cstr(n->b, "    return false;\n}\n\n");
}

// Runtime functions that write a member and test for its absence.
static const char *const writers[] = {"enc_opt_str", "enc_req_str", "enc_opt_raw", "enc_req_raw"};

static int member_writer(Ir *ir, const Field *f)
{
    if (f->discard || f->nullable || f->boxed || !absent_at(ir, f)) return -1;
    switch (ir_at(ir, f->type)->kind) {
    case T_STR: return is_always_written(f);
    case T_RAW: return 2 + is_always_written(f);
    default:    return -1;
    }
}

static void encode_struct(N *n, TypeId id, Str v, const char *ind)
{
    Type *t = ir_at(n->ir, id);
    Str   m = enc_dot(n, v);

    // Each level of a recursive value has the levels inside it in its kept text. Walking
    // the longest of those again would take time in depth times size.
    bool nests = t->in_cycle && t->st.keep_raw;
    if (nests) sb_fmt(n->b, "%sconst char *seen = e->seen, *seen_end = e->seen_end;\n"
                             "%se->seen = e->seen_end = 0;\n", ind, ind);

    write_json(n, ind, S("{"));

    for (int32_t i = 0; i < t->st.n; i++) {
        Field      *f     = &t->st.fields[i];
        if (f->discard) continue;
        bool        always = is_always_written(f);
        Str         inner = always ? str_from(ind)
                                        : join(n, "$    ", str_from(ind), (Str){0});
        const char *at    = absent_at(n->ir, f);
        Str         key   = join(n, ",\"$\":", to_json(n->a, f->json), (Str){0});
        Str         value = member(n, m, f->cname, f->boxed);
        // Unnamed inline structs report the key alone.
        Str         what  = str_fmt(n->a, t->name.n ? "%Q.%Q" : "%Q%Q",
                                    bare_name(n->ir, t->name), f->json);

        int w = member_writer(n->ir, f);
        if (w >= 0 && n->uses[w] > FEW) {
            if (always) {
                write_json(n, ind, key);
                sb_fmt(n->b, "%s%S_%s(e, \"%S\", %S);\n", ind, n->fn, writers[w], what, value);
            } else {
                sb_fmt(n->b, "%s%S_%s(e, \"%Q\", %d, %S);\n", ind, n->fn, writers[w], key,
                       (int)key.n, value);
            }
            continue;
        }

        // Zero means absent. A present empty span has a nonnull pointer.
        if (!always && !at)
            sb_fmt(n->b, "%sif (%Shas.%S) {\n", ind, m, f->cname);
        else if (!always && f->nullable)
            sb_fmt(n->b, "%sif (%S%S%s || %Sis_null.%S) {\n", ind, m,
                   f->cname, at, m, f->cname);
        else if (!always)
            sb_fmt(n->b, "%sif (%S%S%s) {\n", ind, m, f->cname, at);

        // Reject null required values rather than emitting empty strings.
        if (always && at) {
            sb_fmt(n->b, "%sif (!%S%S%s", ind, m, f->cname, at);
            if (f->nullable) sb_fmt(n->b, " && !%Sis_null.%S", m, f->cname);
            sb_fmt(n->b, ")\n%s    %S_ENC_FAIL(\"%S\", %S_ERR_MISSING);\n", ind, n->mac,
                   what, n->screaming);
        }

        write_json(n, inner.p, key);
        if (f->nullable) {
            // Brace composite encoders so else guards every emitted statement.
            sb_fmt(n->b, "%Sif (%Sis_null.%S) {\n", inner, m, f->cname);
            sb_fmt(n->b, "%S    schemac__put(e, \"null\", 4);\n", inner);
            sb_fmt(n->b, "%S} else {\n", inner);
            encode_value(n, f->type, value, join(n, "$    ", inner, (Str){0}).p);
            sb_fmt(n->b, "%S}\n", inner);
        } else {
            encode_value(n, f->type, value, inner.p);
        }

        if (!always) sb_fmt(n->b, "%s}\n", ind);
    }

    for (int32_t i = 0; i < t->st.n_routes; i++)
        encode_bag(n, t, m, t->st.routes[i].cname, t->st.routes[i].type, ind);
    if (t->st.extra != NO_TYPE)
        encode_bag(n, t, m, S("extra"), t->st.extra, ind);

    // Merge retained undeclared members for round-trip preservation.
    if (t->st.keep_raw) {
        Field  *kept   = New(n->a, Field, t->st.n);
        int32_t n_kept = 0;
        for (int32_t i = 0; i < t->st.n; i++)
            if (!t->st.fields[i].discard) kept[n_kept++] = t->st.fields[i];
        sb_fmt(n->b, "%sstatic const char *const declared[] = {", ind);
        for (int32_t i = 0; i < n_kept; i++)
            sb_fmt(n->b, "%s\"%Q\"", i ? ", " : "", kept[i].json);
        sb_fmt(n->b, "%s};\n", n_kept ? "" : "0");
        sb_fmt(n->b, "%sstatic const uint32_t declared_n[] = {", ind);
        for (int32_t i = 0; i < n_kept; i++)
            sb_fmt(n->b, "%s%d", i ? ", " : "", (int)kept[i].json.n);
        sb_fmt(n->b, "%s};\n", n_kept ? "" : "0");
        // The raw keys the bags hold are theirs to write.
        sb_fmt(n->b, "%s%S_enc_raw_except(e, %Sraw, declared, declared_n, %d, %S, %S);\n",
               ind, n->fn, m, (int)n_kept,
               t->st.n_routes ? routed_fn(n, id) : S("0"),
               t->st.n_routes ? deref(v) : S("0"));
    }
    if (nests)
        sb_fmt(n->b, "%sif (%Sraw.n > seen_end - seen) {\n"
                     "%s    seen     = %Sraw.p;\n%s    seen_end = seen + %Sraw.n;\n%s}\n"
                     "%se->seen     = seen;\n%se->seen_end = seen_end;\n",
               ind, m, ind, m, ind, m, ind, ind, ind);

    write_json(n, ind, S("}"));
}

// Unions are always named, so this is the whole body of their encoder.
static void encode_union(N *n, TypeId id, Str v, const char *ind)
{
    Type *t    = ir_at(n->ir, id);
    Str   m    = enc_dot(n, v);
    Str   up   = to_screaming(n->a, bare_name(n->ir, t->name));
    Str   deep = join(n, "$    ", str_from(ind), (Str){0});

    sb_fmt(n->b, "%sswitch (%Skind) {\n", ind, m);
    for (int32_t i = 0; i < t->un.n; i++) {
        Variant *var = &t->un.variants[i];
        sb_fmt(n->b, "%scase %S%S_%S:\n", ind, n->tag, up,
               to_screaming(n->a, var->cname));
        Str branch = branch_name(n->a, var);
        if (var->boxed) check_boxed(n, t, m, branch, deep.p);
        encode_value(n, var->type, member(n, m, branch, var->boxed), deep.p);
        sb_fmt(n->b, "%s    break;\n", ind);
    }
    // Name the union type in diagnostics: shared types have no unique root path.
    sb_fmt(n->b, "%sdefault:\n", ind);
    sb_fmt(n->b, "%s    %S_ENC_FAIL(\"%Q\", %S_ERR_MISSING);\n",
           ind, n->mac, bare_name(n->ir, t->name), n->screaming);
    sb_fmt(n->b, "%s}\n", ind);
}

// --- encoding: dispatch ------------------------------------------------------

static void encode_body(N *n, TypeId id, Str v, const char *ind)
{
    switch (ir_at(n->ir, id)->kind) {
    case T_ENUM:   encode_enum(n, id, v, ind);   return;
    case T_ARRAY:  encode_array(n, id, v, ind);  return;
    case T_MAP:    encode_map(n, id, v, ind);    return;
    case T_TUPLE:  encode_tuple(n, id, v, ind);  return;
    case T_STRUCT: encode_struct(n, id, v, ind); return;
    case T_UNION:  encode_union(n, id, v, ind);  return;
    default:       encode_leaf(n, id, v, ind);   return;
    }
}

// A value with no storage is the one the schema allows.
static void encode_pinned(N *n, TypeId id, const char *ind)
{
    Type *t   = ir_at(n->ir, id);
    Sb    lit = sb_new(n->a);
    switch (t->kind) {
    case T_STRUCT:
        encode_struct(n, id, (Str){0}, ind);
        return;
    case T_TUPLE:
        encode_tuple(n, id, (Str){0}, ind);
        return;
    case T_ARRAY:
        encode_array(n, id, (Str){0}, ind);
        return;
    case T_NULL: sb_cstr(&lit, "null"); break;
    case T_ENUM:
        sb_fmt(&lit, "\"%S\"", to_json(n->a, t->en.values[0]));
        break;
    case T_INT:  emit_digits(&lit, t->num.n_ints ? t->num.ints[0] : t->num.lo); break;
    case T_NUM:  sb_f64(&lit, t->num.n_allowed ? t->num.allowed[0] : t->num.min); break;
    case T_BOOL: sb_cstr(&lit, t->boo.only ? "true" : "false"); break;
    case T_RAW: // the literal as the schema wrote it, less its whitespace, on one line
        for (ptrdiff_t i = 0, str = 0; i < t->raw.allowed[0].n; i++) {
            char c = t->raw.allowed[0].p[i];
            if (str || (c != ' ' && c != '\t' && c != '\n' && c != '\r')) sb_ch(&lit, c);
            if (str && c == '\\') sb_ch(&lit, t->raw.allowed[0].p[++i]);
            else if (c == '"') str = !str;
        }
        sb_fmt(n->b, "%sschemac__put(e, \"%Q\", %d);\n", ind,
               (Str){lit.p, lit.len}, (int)lit.len);
        return;
    default:     die("no pinned encoder for %.*s", (int)t->path.n, t->path.p);
    }
    write_json(n, ind, (Str){lit.p, lit.len});
}

static void encode_value(N *n, TypeId id, Str v, const char *ind)
{
    Type *t = ir_at(n->ir, id);
    if (!ir_stores(n->ir, id)) {
        encode_pinned(n, id, ind);
        return;
    }

    if (has_fn(t)) {
        Str p = deref(v);
        sb_fmt(n->b, "%s%S(e, %S);\n", ind, enc_fn(n, id),
               p.n ? p : join(n, "&$", v, (Str){0}));
        return;
    }
    encode_body(n, id, v, ind);
}

static void emit_encoders(Ir *ir, Arena *a, Sb *b, Patterns rx)
{
    Names nm = module_names(ir, a);
    N     n  = {
        .ir = ir, .a = a, .b = b, .rx = rx, .tag = nm.tag,
        .screaming = nm.screaming, .fn = nm.fn, .mac = nm.mac, .ty = nm.ty,
        .end = -1, .json = sb_new(a),
    };
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        const Type *t = &ir->types[id];
        for (int32_t i = 0; t->kind == T_STRUCT && i < t->st.n; i++) {
            int w = member_writer(ir, &t->st.fields[i]);
            if (w >= 0) n.uses[w]++;
        }
    }

    CodecOrder o = codec_order(ir, a);
    for (int32_t i = 0; i < o.n; i++)
        if (o.proto[o.ids[i]])
            sb_fmt(b, "static void %S(struct Schemac__Enc *e, "
                      "const %S *v);\n",
                   enc_fn(&n, o.ids[i]), codec_type(a, &ir->types[o.ids[i]]));
    sb_ch(b, '\n');

    for (int32_t i = 0; i < o.n; i++) {
        TypeId id = o.ids[i];
        Type  *t  = &ir->types[id];
        if (t->kind == T_STRUCT && t->st.keep_raw && t->st.n_routes)
            emit_routed(&n, id);
        sb_fmt(b, "static void %S(struct Schemac__Enc *e, "
                  "const %S *v)\n{\n", enc_fn(&n, id), codec_type(a, t));
        // The decoder bounds how deep a recursive value nests, a caller need not. A
        // union opens nothing itself.
        if (!ir_stores(ir, id)) sb_cstr(b, "    (void)v;\n");
        bool nests = t->in_cycle && t->kind != T_UNION;
        if (nests)
            sb_fmt(b, "    if (++e->nest > SCHEMAC_MAX_DEPTH)\n"
                      "        %S_ENC_FAIL(\"%Q\", %S_ERR_DEPTH);\n",
                   n.mac, bare_name(ir, t->name), n.screaming);
        encode_body(&n, id, S("(*v)"), "    ");
        if (nests) sb_cstr(b, "    e->nest--;\n");
        sb_cstr(b, "}\n\n");
    }
}

// --- entry points ------------------------------------------------------------

typedef struct { bool data, scratch; } Arenas;

// tall writes each parameter on a line of its own.
static void decode_proto(Sb *b, Str fn, Str type, Arenas use, bool tall)
{
    const char *open = tall ? "\n    " : "", *sep = tall ? "\n    " : " ";
    sb_fmt(b, "size_t %S(%schar *buf,%s", fn, open, sep);
    if (use.data) sb_fmt(b, "struct Arena *data,%s", sep);
    if (use.scratch) sb_fmt(b, "struct Arena *scratch,%s", sep);
    sb_fmt(b, "struct %S *out%s)", type, tall ? "\n" : "");
}

static void encode_proto(Sb *b, Str fn, Str type)
{
    sb_fmt(b, "size_t %S(char *out, size_t cap, const struct %S *v)", fn, type);
}

static void define_pair(Sb *b, Names nm, Str decode, Str encode, Str type, Str codec,
                        Arenas use, ptrdiff_t peek, bool tall)
{
    decode_proto(b, decode, type, use, tall);
    sb_fmt(b, " {\n"
              "    struct Schemac__Dec d = schemac__dec(buf, %s, %s);\n",
           use.data ? "data" : "NULL", use.scratch ? "scratch" : "NULL");
    if (peek) sb_fmt(b, "    char peek[%d];\n    d.peek = peek;\n", (int)peek);
    sb_fmt(b, "    %S_dec_%S(&d, out);\n"
              "    schemac__ws(&d);\n"
              "    return (size_t)(d.p - d.base);\n"
              "}\n\n", nm.fn, codec);
    encode_proto(b, encode, type);
    sb_fmt(b, " {\n"
              "    struct Schemac__Enc e = schemac__enc(out, cap);\n"
              "    %S_enc_%S(&e, v);\n"
              "    return schemac__enc_end(&e);\n"
              "}", nm.fn, codec);
}

static bool is_entry(const Type *t)
{
    return t->is_def && has_fn(t);
}

// One macro defines the functions of every type, if there are several.
static void emit_entries(Ir *ir, Arena *a, Sb *b, Arenas use, ptrdiff_t peek)
{
    Names   nm    = module_names(ir, a);
    int32_t pairs = 0;
    for (TypeId id = 1; id < (TypeId)ir->n; id++) pairs += is_entry(&ir->types[id]);

    if (pairs > 1) {
        Str name = ir->prefix.n ? S("##name") : S("##T");
        Str type = ir->prefix.n ? str_cat(a, ir->prefix, S("##T")) : S("T");
        Str fn   = entry_name(ir, a, "decode", name);
        Sb  line = sb_new(a), body = sb_new(a);
        decode_proto(&line, fn, type, use, false);
        define_pair(&body, nm, fn, entry_name(ir, a, "encode", name), type, S("##T"), use,
                    peek, line.len > 72); // with its indent, brace and backslash, 80
        sb_fmt(b, "#define %S_CODEC(T%s) \\\n    ", nm.mac, ir->prefix.n ? ", name" : "");
        for (ptrdiff_t i = 0; i < body.len; i++)
            if (body.p[i] == '\n') sb_cstr(b, body.p[i + 1] == '\n' ? " \\\n" : " \\\n    ");
            else                    sb_ch(b, body.p[i]);
        sb_cstr(b, "\n\n");
    }
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        const Type *t = &ir->types[id];
        if (!is_entry(t)) continue;
        Str bare = bare_name(ir, t->name);
        if (pairs == 1)
            define_pair(b, nm, codec_name(ir, a, "decode", t->name),
                        codec_name(ir, a, "encode", t->name), t->name, bare, use, peek,
                        false);
        else if (ir->prefix.n)
            sb_fmt(b, "%S_CODEC(%S, %S)\n", nm.mac, bare, schemac_snake(a, bare));
        else
            sb_fmt(b, "%S_CODEC(%S)\n", nm.mac, bare);
    }
    sb_ch(b, '\n');
}

// --- runtime -----------------------------------------------------------------

static const char schemac_h[] = {
#embed "runtime.h"
    , 0
};
static const char schemac_c[] = {
#embed "runtime.c"
    , 0
};

// Emit //#opt ... //#end blocks, which nest, only when their symbol is referenced.
// Start with generated code and unconditional runtime text, then follow
// references transitively. Matching includes comments, so avoid mentioning
// optional symbols in unconditional comments.
#define MAX_OPT 192

typedef struct {
    const char *mark;  // the //#opt line
    const char *beg;   // body, past that line
    const char *end;   // the //#end line
    const char *after; // past that line
    Str         sym;   // as the runtime spells it, e.g. schemac__i64
    bool        want;
} Opt;

static bool ident_char(char c)
{
    return c == '_' || (c >= '0' && c <= '9') ||
           (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

// Match whole identifiers: schemac_keep_end must not retain schemac_keep.
static const char *find(const char *beg, const char *end, Str needle)
{
    for (const char *p = beg; (p = memchr(p, *needle.p, (size_t)(end - p))); p++) {
        if (end - p < needle.n) return NULL;
        if (memcmp(p, needle.p, (size_t)needle.n) != 0) continue;
        if (p > beg && ident_char(p[-1])) continue;
        if (end - p > needle.n && ident_char(p[needle.n])) continue;
        return p;
    }
    return NULL;
}

static const char *line_end(const char *p)
{
    while (*p && *p != '\n') p++;
    return *p ? p + 1 : p;
}

static bool starts(const char *p, const char *lit)
{
    return strncmp(p, lit, strlen(lit)) == 0;
}

// Match markers only at the start of a line.
static const char *at_line_start(const char *src, const char *p, const char *lit)
{
    for (; (p = strstr(p, lit)); p++)
        if (p == src || p[-1] == '\n') return p;
    return NULL;
}

// The lines from "//#part name" to the next part, less the blank ones that end them.
static const char *runtime_part(Arena *a, const char *src, const char *name)
{
    static const char open[] = "//#part ";
    enum { OPEN = sizeof open - 1 };

    size_t n = strlen(name);
    for (const char *p = src; (p = at_line_start(src, p, open)); p++) {
        if (strncmp(p + OPEN, name, n) != 0 || p[OPEN + n] != ' ') continue;
        const char *beg = line_end(p);
        const char *end = at_line_start(src, beg, open);
        if (!end) end = beg + strlen(beg);
        while (end - beg > 1 && end[-2] == '\n') end--;
        char *text = New(a, char, end - beg + 1);
        memcpy(text, beg, (size_t)(end - beg));
        return text;
    }
    die("runtime: no //#part %s", name);
}

static int32_t runtime_opts(const char *src, Opt *opts, int32_t n)
{
    static const char open[] = "//#opt ";
    enum { OPEN = sizeof open - 1 };

    for (const char *p = src; (p = at_line_start(src, p, open)); ) {
        if (n == MAX_OPT) die("runtime: more than %d optional blocks", MAX_OPT);
        const char *name = p + OPEN;
        const char *nl   = line_end(name);
        Opt *o = &opts[n++];
        o->mark = p;
        o->sym  = (Str){(char *)name, (nl > name && nl[-1] == '\n' ? nl - 1 : nl) - name};
        o->beg  = nl;
        o->end  = nl;
        for (int32_t open = 1; open; ) {
            o->end = at_line_start(src, o->end, "//#");
            if (!o->end)
                die("runtime: //#opt %.*s has no //#end", (int)o->sym.n, o->sym.p);
            open += starts(o->end, "//#opt ") - starts(o->end, "//#end");
            if (open) o->end++;
        }
        o->after = line_end(o->end);
        o->want  = false;
        p = nl;
    }
    return n;
}

// [beg, end) less the blocks inside it.
static Str outside_opts(Arena *a, const Opt *opts, int32_t n, const char *beg,
                        const char *end)
{
    Sb b = sb_new(a);
    for (const char *p = beg; p < end; ) {
        const char *q = at_line_start(beg, p, "//#opt ");
        if (!q || q > end) q = end;
        sb_str(&b, (Str){(char *)p, q - p});
        p = q;
        for (int32_t i = 0; i < n; i++) if (opts[i].mark == q) p = opts[i].after;
    }
    return sb_done(&b, a);
}

static bool is_own(const char *p)
{
    return strncmp(p, "schemac", 7) == 0 || strncmp(p, "SCHEMAC", 7) == 0 ||
           strncmp(p, "Schemac", 7) == 0;
}

static bool is_hook(const char *p)
{
    const char *q = p;
    while (ident_char(*q)) q++;
    return q - p > 5 && strncmp(q - 5, "_hook", 5) == 0;
}

static bool is_option(const char *p)
{
    static const char *const opt[] = {"VALIDATE", "PRETTY", "DEFAULTS", "MAX_DEPTH"};
    for (size_t i = 0; i < sizeof opt / sizeof *opt; i++) {
        size_t n = strlen(opt[i]);
        if (p[7] == '_' && strncmp(p + 8, opt[i], n) == 0 && !ident_char(p[8 + n]))
            return true;
    }
    return false;
}

#define MAX_SHARED 128

typedef struct {
    Names   nm;
    Str     shared[MAX_SHARED];
    int32_t n_shared;
} Spell;

static Str ident_at(const char *p)
{
    const char *q = p;
    while (ident_char(*q)) q++;
    return (Str){(char *)p, q - p};
}

static bool is_shared(const Spell *sp, Str name)
{
    for (int32_t i = 0; i < sp->n_shared; i++)
        if (str_eq(sp->shared[i], name)) return true;
    return false;
}

static void add_shared(Spell *sp, const char *src)
{
    for (const char *p = src; *p;) {
        if (strncmp(p, "//#", 3) == 0) { p = line_end(p); continue; }
        if (!is_own(p) || (p > src && ident_char(p[-1]))) { p++; continue; }
        Str name = ident_at(p);
        if (!is_shared(sp, name)) {
            if (sp->n_shared == MAX_SHARED)
                die("runtime: more than %d shared names", MAX_SHARED);
            sp->shared[sp->n_shared++] = name;
        }
        p += name.n;
    }
}

static Str own_name(const Spell *sp, const char *p, ptrdiff_t *len)
{
    const Names *nm = &sp->nm;
    char k        = p[0] == 's' ? 's' : p[1] == 'C' ? 'S' : 'P';
    bool internal = strncmp(p + 7, "__", 2) == 0;
    *len = 7;
    if (k == 'S' && is_option(p)) return (Str){(char *)p, 7};
    if (is_shared(sp, ident_at(p))) {
        assert(internal);
        return (Str){(char *)p, 7};
    }
    if (k == 's' && is_hook(p)) return nm->hook;
    if (!internal)
        return k == 's' ? nm->lower : k == 'S' ? nm->screaming : nm->prefix;
    *len = k == 'P' ? 9 : 8;
    return k == 's' ? nm->fn : k == 'S' ? nm->mac : nm->ty;
}

// Symbols without the placeholder, like DBL_MAX for <float.h>, stay as they are.
static Str opt_emitted(Arena *a, const Spell *sp, Str sym)
{
    if (!is_own(sym.p)) return sym;
    ptrdiff_t len;
    Str       own = own_name(sp, sym.p, &len);
    return str_cat(a, own, str_cut(sym, len));
}

// Want the blocks that code uses, on top of those already wanted.
static void runtime_keep(Arena *a, Opt *opts, int32_t n, Str code,
                         const Spell *sp, const char *const *srcs,
                         int32_t n_src)
{
    // Seed from generated code and unconditional runtime text.
    Sb fixed = sb_new(a);
    for (int32_t k = 0; k < n_src; k++)
        sb_str(&fixed, outside_opts(a, opts, n, srcs[k], srcs[k] + strlen(srcs[k])));
    Str always = sb_done(&fixed, a);

    for (int32_t i = 0; i < n; i++) {
        Str want = opt_emitted(a, sp, opts[i].sym);
        opts[i].want = opts[i].want || find(code.p, code.p + code.n, want) ||
                       find(always.p, always.p + always.n, opts[i].sym);
    }
    // A block inside one that is left out seeds nothing, as it is not emitted either.
    bool *read = New(a, bool, n);
    for (bool again = true; again; ) {
        again = false;
        for (int32_t i = 0; i < n; i++) {
            bool out = !opts[i].want || read[i];
            for (int32_t j = 0; j < i && !out; j++)
                out = !opts[j].want && opts[j].beg <= opts[i].mark &&
                      opts[i].mark < opts[j].end;
            if (out) continue;
            read[i] = again = true;
            Str body = outside_opts(a, opts, n, opts[i].beg, opts[i].end);
            for (int32_t j = 0; j < n; j++)
                opts[j].want |= find(body.p, body.p + body.n, opts[j].sym) != NULL;
        }
    }
}

// Past the prototype at p, or p itself. A header defines its functions in order,
// each where it is described.
static const char *past_prototype(const char *p)
{
    const char *q = p + (starts(p, "[[noreturn]] ") ? 13 : 0);
    if (!starts(q, "SCHEMAC__API ")) return p;
    q += strcspn(q, ";{");
    return *q == ';' ? line_end(q) : p;
}

// Replace runtime prefixes token by token.
static void emit_runtime(Sb *b, const char *src, const Spell *sp,
                         const Opt *opts, int32_t n_opt)
{
    static const char api[] = "SCHEMAC__API";
    enum { API = sizeof api - 1 };

    for (const char *p = src; *p;) {
        // Everything replaced starts with one of these.
        size_t plain = strcspn(p, "/[Ss");
        sb_str(b, (Str){(char *)p, (ptrdiff_t)plain});
        p += plain;
        if (!*p) break;

        // Omit runtime maintenance notes and markers.
        if (starts(p, "//#")) {
            const char *next = line_end(p);
            for (int32_t i = 0; i < n_opt; i++)
                if (opts[i].mark == p && !opts[i].want) next = opts[i].after;
            p = next;
        }
        else if (past_prototype(p) != p) p = past_prototype(p);
        // The runtime is private to the implementing unit.
        else if (starts(p, api) && !ident_char(p[API])) {
            sb_cstr(b, "[[maybe_unused]] static");
            p += API;
        }
        else if (is_own(p)) {
            ptrdiff_t len;
            sb_str(b, own_name(sp, p, &len));
            p += len;
        }
        else sb_ch(b, *p++);
    }
}

// --- signatures --------------------------------------------------------------
//
// Format after runtime renaming changes line lengths.

enum { COLS = 80, MAX_PARAMS = 64 };

typedef struct {
    Str       head;            // through the '('
    Str       par[MAX_PARAMS]; // whitespace collapsed
    int32_t   n;
    bool      body;            // a definition, whose '{' joins the ')'
    ptrdiff_t end;             // the newline ending the signature, '{' included
} Sig;

static bool ident_ch(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

static ptrdiff_t eol(Str s, ptrdiff_t i)
{
    while (i < s.n && s.p[i] != '\n') i++;
    return i;
}

// Whether a block comment is still open after s[i..end). Literals end with the line.
static bool in_comment(Str s, ptrdiff_t i, ptrdiff_t end, bool open)
{
    for (; i < end; i++) {
        char c = s.p[i], d = i + 1 < end ? s.p[i + 1] : 0;
        if (open) {
            if (c == '*' && d == '/') open = false, i++;
        } else if (c == '/' && d == '/') {
            return false;
        } else if (c == '/' && d == '*') {
            open = true, i++;
        } else if (c == '"' || c == '\'') {
            for (i++; i < end && s.p[i] != c; i++) i += s.p[i] == '\\';
        }
    }
    return open;
}

// Append c, collapsing whitespace runs to one space and dropping leading ones.
static void squash(Sb *b, bool *gap, char c)
{
    if (c == ' ' || c == '\n') {
        *gap = b->len > 0;
        return;
    }
    if (*gap) sb_ch(b, ' ');
    *gap = false;
    sb_ch(b, c);
}

static bool parse(Arena *a, Str s, ptrdiff_t i, Sig *g)
{
    if (!ident_ch(s.p[i]) && s.p[i] != '[') return false;
    ptrdiff_t at    = i;
    int32_t   words = 0;
    for (; at < s.n && s.p[at] != '('; at++) {
        char c = s.p[at];
        if (ident_ch(c)) words += at == i || !ident_ch(s.p[at - 1]);
        else if (!c || !strchr(" *[]", c)) return false;
    }
    ptrdiff_t name = at;
    while (name > i && s.p[name - 1] == ' ') name--;
    if (at == s.n || words < 2 || !ident_ch(s.p[name - 1])) return false;
    // Runtime declarations align names for placeholder lengths; renaming breaks it.
    Sb   p   = sb_new(a);
    bool gap = false;
    for (ptrdiff_t k = i; k < name; k++) squash(&p, &gap, s.p[k]);
    sb_ch(&p, '(');
    g->head = sb_done(&p, a);

    g->n = 0;
    p   = sb_new(a);
    gap = false;
    int depth = 0;
    for (at++;; at++) {
        if (at == s.n) return false;
        char c = s.p[at], d = at + 1 < s.n ? s.p[at + 1] : 0;
        if (c == '"' || c == '\'' || (c == '/' && (d == '/' || d == '*')))
            return false;
        if (c == '\n') {
            ptrdiff_t k = at + 1;
            while (k < s.n && s.p[k] == ' ') k++;
            if (k < s.n && s.p[k] == '#') return false;
        }
        if (depth == 0 && (c == ',' || c == ')')) {
            Str q = sb_done(&p, a);
            if (q.n || c == ',' || g->n) {
                assert(g->n < MAX_PARAMS);
                g->par[g->n++] = q;
            }
            if (c == ')') break;
            p   = sb_new(a);
            gap = false;
            continue;
        }
        squash(&p, &gap, c);
        depth += (c == '(' || c == '[') - (c == ')' || c == ']');
    }

    g->end    = eol(s, at);
    Str tail  = {s.p + at + 1, g->end - at - 1};
    g->body   = !str_eq(tail, S(";"));
    if (!g->body || str_eq(tail, S(" {"))) return true;
    if (tail.n || g->end + 2 >= s.n || s.p[g->end + 1] != '{') return false;
    g->end += 2;
    return g->end == s.n || s.p[g->end] == '\n';
}

static void params(Sb *b, Sig *g, const char *sep)
{
    for (int32_t k = 0; k < g->n; k++) {
        if (k) sb_cstr(b, sep);
        sb_str(b, g->par[k]);
    }
}

static void layout(Sb *b, Arena *a, Sig *g)
{
    const char *close = g->body ? " {" : ";";
    ptrdiff_t   tail  = 1 + (ptrdiff_t)strlen(close);
    ptrdiff_t   all = 0, widest = 0; // the joined parameters; the widest aligned
    for (int32_t k = 0; k < g->n; k++) {
        bool      end = k == g->n - 1;
        ptrdiff_t w   = g->par[k].n + (end ? tail : 1);
        all += g->par[k].n + 2 * !end;
        if (w > widest) widest = w;
    }

    sb_str(b, g->head);
    if (g->head.n + all + tail <= COLS) {
        params(b, g, ", ");
        sb_ch(b, ')');
        sb_cstr(b, close);
    } else if (g->head.n <= COLS && 4 + all <= COLS) {
        sb_cstr(b, "\n    ");
        params(b, g, ", ");
        sb_fmt(b, "\n)%s", close);
    } else if (g->head.n + widest <= COLS) {
        Sb pad = sb_new(a);
        sb_cstr(&pad, ",\n");
        for (ptrdiff_t k = 0; k < g->head.n; k++) sb_ch(&pad, ' ');
        params(b, g, sb_done(&pad, a).p);
        sb_fmt(b, ")%s", close);
    } else {
        sb_cstr(b, "\n    ");
        params(b, g, ",\n    ");
        sb_fmt(b, "\n)%s", close);
    }
}

static Str layout_signatures(Arena *a, Str s)
{
    Sb   b       = sb_new(a);
    bool comment = false, cont = false;
    for (ptrdiff_t i = 0; i < s.n;) {
        ptrdiff_t e = eol(s, i);
        Sig       g;
        if (!comment && !cont && e > i && parse(a, s, i, &g)) {
            layout(&b, a, &g);
            e = g.end;
        } else {
            sb_str(&b, (Str){s.p + i, e - i});
            comment = in_comment(s, i, e, comment);
            cont    = e > i && s.p[e - 1] == '\\';
        }
        if (e < s.n) sb_ch(&b, '\n');
        i = e + 1;
    }
    return sb_done(&b, a);
}

// --- trailing comments -------------------------------------------------------

// Allow one uncommented line between aligned comments.
enum { SPREAD = 24, WIDTH = 80 };

typedef struct {
    Str       s;      // without its newline
    ptrdiff_t indent;
    ptrdiff_t code;   // end of the code, before the spaces that precede the comment
    ptrdiff_t at;     // start of a trailing comment, or -1
    ptrdiff_t col;    // column to move it to, or -1 to leave the line alone
} Line;

static ptrdiff_t comment_at(Str s, bool *block)
{
    char q = 0;
    for (ptrdiff_t i = 0; i < s.n; i++) {
        char c = s.p[i], d = i + 1 < s.n ? s.p[i + 1] : 0;
        if (*block) {
            if (c == '*' && d == '/') *block = false, i++;
        } else if (q) {
            if (c == '\\') i++;
            else if (c == q) q = 0;
        } else if (c == '"' || c == '\'') {
            q = c;
        } else if (c == '/' && d == '*') {
            *block = true, i++;
        } else if (c == '/' && d == '/') {
            return i;
        }
    }
    return -1;
}

static void align(Line *l, ptrdiff_t from, ptrdiff_t to, ptrdiff_t col)
{
    if (from == to) return; // a lone comment stays where it is
    for (ptrdiff_t i = from; i <= to; i++)
        if (l[i].at >= 0) l[i].col = col;
}

static Str align_comments(Arena *a, Str text)
{
    ptrdiff_t n = 0;
    for (ptrdiff_t i = 0; i < text.n; i++) n += text.p[i] == '\n';
    Line *l = New(a, Line, n + 1);

    bool block = false;
    char *p = text.p, *end = text.p + text.n;
    for (ptrdiff_t i = 0; i <= n; i++) {
        char *e = p;
        while (e < end && *e != '\n') e++;
        Line *x = &l[i];
        *x = (Line){.s = {p, e - p}, .at = -1, .col = -1};
        while (x->indent < x->s.n && x->s.p[x->indent] == ' ') x->indent++;
        ptrdiff_t at = comment_at(x->s, &block);
        if (at > x->indent) {
            x->at = x->code = at;
            while (x->s.p[x->code - 1] == ' ') x->code--;
        }
        p = e + 1;
    }

    ptrdiff_t first = -1, last = -1, lo = 0, hi = 0, tail = 0;
    for (ptrdiff_t i = 0; i <= n; i++) {
        Line *x = &l[i];
        if (x->at < 0) continue;
        ptrdiff_t nlo = x->code < lo ? x->code : lo, nhi = x->code > hi ? x->code : hi;
        ptrdiff_t ntail = x->s.n - x->at > tail ? x->s.n - x->at : tail;
        bool near = first >= 0 && i - last <= 2 && l[i - 1].s.n > 0 &&
                    x->indent == l[last].indent;
        if (near && nhi - nlo <= SPREAD && nhi + 1 + ntail <= WIDTH) {
            last = i, lo = nlo, hi = nhi, tail = ntail;
            continue;
        }
        if (first >= 0) align(l, first, last, hi + 1);
        first = last = i, lo = hi = x->code, tail = x->s.n - x->at;
    }
    if (first >= 0) align(l, first, last, hi + 1);

    Sb b = sb_new(a);
    for (ptrdiff_t i = 0; i <= n; i++) {
        Line *x = &l[i];
        if (x->col < 0) {
            sb_str(&b, x->s);
        } else {
            sb_str(&b, (Str){x->s.p, x->code});
            for (ptrdiff_t c = x->code; c < x->col; c++) sb_ch(&b, ' ');
            sb_str(&b, str_cut(x->s, x->at));
        }
        if (i < n) sb_ch(&b, '\n');
    }
    return sb_done(&b, a);
}

// --- header ------------------------------------------------------------------

static bool kept(const Opt *opts, int32_t n, Str sym)
{
    for (int32_t i = 0; i < n; i++)
        if (opts[i].want && str_eq(opts[i].sym, sym)) return true;
    return false;
}

// Decoders take the arenas that anything they may call allocates from.
static Arenas arenas_used(Arena *a, Str decoders, const char *runtime_h, const char *runtime_c,
                          const Spell *sp, const Opt *opts, int32_t n)
{
    Sb b = sb_new(a);
    sb_str(&b, decoders);
    emit_runtime(&b, runtime_h, sp, opts, n);
    emit_runtime(&b, runtime_c, sp, opts, n);
    Str s = sb_done(&b, a);
    return (Arenas){find(s.p, s.p + s.n, S("d->data")), find(s.p, s.p + s.n, S("d->scratch"))};
}

// Only external-linkage prototypes need C linkage.
#define EXTERN_C_BEGIN "#ifdef __cplusplus\nextern \"C\" {\n#endif\n"
#define EXTERN_C_END   "#ifdef __cplusplus\n}\n#endif\n"

// Whether the public types need <stdint.h>.
static bool uses_stdint(Str s)
{
    static const char *const ty[] = {"int8_t",  "int16_t",  "int32_t",  "int64_t",
                                     "uint8_t", "uint16_t", "uint32_t", "uint64_t"};
    for (size_t i = 0; i < sizeof ty / sizeof *ty; i++)
        if (find(s.p, s.p + s.n, str_from(ty[i]))) return true;
    return false;
}

// Collapse blank lines left by pruned runtime blocks.
static Str squeeze_blanks(Arena *a, Str s)
{
    Sb        b  = sb_new(a);
    ptrdiff_t nl = 0;
    for (ptrdiff_t i = 0; i < s.n; i++) {
        nl = s.p[i] == '\n' ? nl + 1 : 0;
        if (nl < 3) sb_ch(&b, s.p[i]);
    }
    return sb_done(&b, a);
}

// Where the text would open or close a comment, use an escape JSON reads the same.
static void embed_schema(Sb *b, Str json)
{
    while (json.n && json.p[json.n - 1] <= ' ') json.n--;
    sb_cstr(b, "\n/* Generated from:\n");
    char prev = 0;
    for (ptrdiff_t i = 0; i < json.n; i++) {
        char c = json.p[i];
        if (prev == '*' && c == '/')      sb_ch(b, '\\');
        if (prev == '/' && c == '*')      sb_cstr(b, "\\u002a"), prev = 0;
        else                              sb_ch(b, c), prev = c;
    }
    sb_cstr(b, "\n*/\n");
}

Str emit_header(Ir *ir, Arena *a)
{
    const char *values_h   = runtime_part(a, schemac_h, "values");
    const char *err_h      = runtime_part(a, schemac_h, "err");
    const char *hooks_h    = runtime_part(a, schemac_h, "hooks");
    const char *arena_h    = runtime_part(a, schemac_h, "arena");
    const char *shared_h   = runtime_part(a, schemac_h, "shared");
    const char *runtime_h  = runtime_part(a, schemac_h, "runtime");
    const char *defaults_h = runtime_part(a, schemac_h, "defaults");
    const char *includes_c = runtime_part(a, schemac_c, "includes");
    const char *shared_c   = runtime_part(a, schemac_c, "shared");
    const char *runtime_c  = runtime_part(a, schemac_c, "runtime");
    const char *defaults_c = runtime_part(a, schemac_c, "defaults");
    const char *defaults_enc_c = runtime_part(a, schemac_c, "defaults_enc");

    Spell sp = {.nm = module_names(ir, a)};
    add_shared(&sp, values_h);
    add_shared(&sp, arena_h);
    add_shared(&sp, shared_h);
    add_shared(&sp, shared_c);
    add_shared(&sp, defaults_h);
    Names nm = sp.nm;
    E     e  = {
        .ir        = ir,
        .a         = a,
        .b         = sb_new(a),
        .prefix    = nm.prefix,
        .tag       = nm.tag,
        .screaming = nm.screaming,
        .mac       = nm.mac,
        .done      = New(a, bool, ir->n),
    };
    Str lower = nm.lower;
    settle_enumerators(&e);

    // Emit codecs first to determine runtime dependencies.
    Sb       gen = sb_new(a);
    Patterns rx  = collect_patterns(ir, a);
    RxTable *tables = NULL;
    for (int32_t i = 0; i < rx.n; i++) {
        rx_emit(a, &gen, &tables, rx.at[i].fn, rx.at[i].pattern);
        sb_ch(&gen, '\n');
    }
    Checks *checks = checks_new(ir, a, rx);
    Sb      dec    = sb_new(a);
    Reads    reads = emit_decoders(ir, a, &dec, rx, checks);
    checks_emit(checks, &gen);
    sb_str(&gen, sb_done(&dec, a));
    Str decoders = sb_done(&gen, a);
    gen = sb_new(a);
    emit_encoders(ir, a, &gen, rx);
    Str encoders = sb_done(&gen, a), code = str_cat(a, decoders, encoders);

    Opt     opts[MAX_OPT];
    int32_t n_val = runtime_opts(values_h, opts, 0);
    int32_t n_opt = runtime_opts(shared_h, opts, n_val);
    n_opt = runtime_opts(runtime_h, opts, n_opt);
    n_opt = runtime_opts(includes_c, opts, n_opt);
    n_opt = runtime_opts(runtime_c, opts, n_opt);
    n_opt = runtime_opts(err_h, opts, n_opt);
    n_opt = runtime_opts(hooks_h, opts, n_opt);
    n_opt = runtime_opts(defaults_enc_c, opts, n_opt);
    const char *srcs[] = {values_h,   arena_h,   shared_h, shared_c, runtime_h,  includes_c,
                          runtime_c,  err_h,     hooks_h,  defaults_h, defaults_c, defaults_enc_c};
    if (reads.nest) code = str_cat(a, code, S(" d->counts"));
    runtime_keep(a, opts, n_opt, code, &sp, srcs, 12);
    Arenas use = arenas_used(a, decoders, runtime_h, runtime_c, &sp, opts, n_opt);

    // Where names spelled with escapes are read. A name to keep may have any length, but
    // one to look for has six bytes for each of its own at most, and its quotes.
    ptrdiff_t peek  = 0;
    Str       spare = {0};
    if (kept(opts, n_opt, S("schemac__text"))) {
        const char *arena = use.scratch || kept(opts, n_opt, S("schemac__peek_str")) ? "scratch"
                          : reads.bags                                               ? "data"
                                                                                     : NULL;
        if (!arena) peek = 6 * reads.name + 2;
        spare = arena ? str_fmt(a, "#define %S_SPARE(n) %S_NEW(d->%s, char, (n))\n", nm.mac,
                                nm.mac, arena)
                      : str_fmt(a, "// No longer text spells a name looked for.\n"
                                   "#define %S_SPARE(n) ((n) <= %d ? d->peek : NULL)\n", nm.mac,
                                (int)peek);
        runtime_keep(a, opts, n_opt, spare, &sp, srcs, 12);
        use = arenas_used(a, str_cat(a, decoders, spare), runtime_h, runtime_c, &sp, opts, n_opt);
    }
    bool enc_fails = kept(opts, n_opt, S("SCHEMAC__ENC_FAIL"));
    bool arenas    = use.data || use.scratch;

    Sb cmd = sb_new(a);
    emit_comment(&cmd, ir->command);
    Str command = sb_done(&cmd, a);

    sb_fmt(&e.b,
        "// %S.h - generated by schemac %s. Do not edit; regenerate with:\n"
        "//\n"
        "//     %S\n"
        "//\n"
        "// In one C file, define any options, then:\n"
        "//\n"
        "//     #define %S_IMPLEMENTATION\n"
        "//     #include \"%S.h\"\n"
        "//\n"
        "// Options, shared by every schemac header:\n"
        "//\n"
        "//     SCHEMAC_VALIDATE 0|1  validate decoded input; 0 under NDEBUG, else 1\n"
        "//     SCHEMAC_PRETTY        multiline encoded output\n"
        "//     SCHEMAC_DEFAULTS      %saborting failure hooks\n"
        "//\n"
        "// Without SCHEMAC_DEFAULTS, define:\n"
        "//\n"
        "//     [[noreturn]] void %S_fail_hook(const char *at, enum %SErr err);\n",
        lower, SCHEMAC_VERSION, command, e.screaming, lower,
        arenas ? "heap arenas and " : "", nm.hook, e.prefix);
    if (enc_fails)
        sb_fmt(&e.b, "//     [[noreturn]] void %S_enc_fail_hook(const char *what, "
                     "enum %SErr err);\n", nm.hook, e.prefix);
    if (ir->source.n) embed_schema(&e.b, ir->source);

    sb_fmt(&e.b, "#ifndef SCHEMAC_%S_H\n#define SCHEMAC_%S_H\n\n",
           e.screaming, e.screaming);

    // Build public declarations first to find which span types they need.
    Sb outer = e.b;
    e.b = sb_new(a);

    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        emit_def(&e, id);
        const Type *t = &ir->types[id];
        emit_entry(&e, t, t->entry, t->kind == T_MAP ? t->map.val : t->st.extra);
        if (t->kind != T_STRUCT) continue;
        for (int32_t i = 0; i < t->st.n_routes; i++)
            emit_entry(&e, t, t->st.routes[i].entry, t->st.routes[i].type);
    }
    emit_cxx_names(&e);
    Str defs = sb_done(&e.b, a);

    e.b = sb_new(a);
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (!is_entry(t)) continue;
        decode_proto(&e.b, codec_name(ir, a, "decode", t->name), t->name, use, false);
        sb_cstr(&e.b, ";\n");
    }

    sb_ch(&e.b, '\n');
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (!is_entry(t)) continue;
        encode_proto(&e.b, codec_name(ir, a, "encode", t->name), t->name);
        sb_cstr(&e.b, ";\n");
    }

    Str protos = sb_done(&e.b, a);
    e.b = outer;

    bool want[MAX_OPT], mid[MAX_OPT], below[MAX_OPT];
    for (int32_t i = 0; i < n_val; i++) {
        Str s = opt_emitted(a, &sp, opts[i].sym);
        want[i]  = opts[i].want;
        opts[i].want = want[i] && find(defs.p, defs.p + defs.n, s);
        mid[i]   = want[i] && !opts[i].want && find(protos.p, protos.p + protos.n, s);
        below[i] = want[i] && !opts[i].want && !mid[i];
    }
    Sb pub = sb_new(a);
    emit_runtime(&pub, values_h, &sp, opts, n_opt);
    sb_str(&pub, defs);
    Str  types = sb_done(&pub, a);
    bool ints  = uses_stdint(types);
    emit_banner(&e, "types");
    if (ints) sb_cstr(&e.b, "#include <stdint.h>\n\n");
    sb_str(&e.b, types);

    emit_banner(&e, "decode and encode");
    sb_cstr(&e.b, "#include <stddef.h>\n\n");
    for (int32_t i = 0; i < n_val; i++) opts[i].want = mid[i];
    emit_runtime(&e.b, values_h, &sp, opts, n_opt);
    if (arenas) {
        emit_runtime(&e.b, arena_h, &sp, opts, 0);
        sb_ch(&e.b, '\n');
    }
    emit_runtime(&e.b, err_h, &sp, opts, n_opt);
    sb_cstr(&e.b, "\n" EXTERN_C_BEGIN "\n");
    if (find(protos.p, protos.p + protos.n, S("char *buf")))
        sb_cstr(&e.b, "// buf ends with a NUL, is changed by decoding, and must outlive the result. Returns\n"
                      "// the length of the first value, with any whitespace around it.\n");
    sb_str(&e.b, protos);
    sb_ch(&e.b, '\n');
    emit_runtime(&e.b, hooks_h, &sp, opts, n_opt);
    sb_cstr(&e.b, "\n" EXTERN_C_END);

    sb_fmt(&e.b, "\n#endif // SCHEMAC_%S_H\n\n", e.screaming);
    if (arenas) emit_runtime(&e.b, defaults_h, &sp, opts, 0);

    // Keep private static declarations in the implementation unit.
    sb_fmt(&e.b, "\n#ifdef %S_IMPLEMENTATION\n", e.screaming);
    emit_banner(&e, "runtime");
    if (!ints) sb_cstr(&e.b, "#include <stdint.h>\n\n");
    for (int32_t i = 0; i < n_val; i++) opts[i].want = below[i];
    emit_runtime(&e.b, values_h, &sp, opts, n_opt);
    sb_cstr(&e.b, "\n#include <string.h>\n\n");
    emit_runtime(&e.b, shared_h, &sp, opts, n_opt);
    sb_cstr(&e.b, "\n#include <stdlib.h>\n\n");
    emit_runtime(&e.b, runtime_h, &sp, opts, n_opt);
    sb_fmt(&e.b, "\n%S\n", spare);
    emit_runtime(&e.b, shared_c, &sp, opts, n_opt);
    sb_ch(&e.b, '\n');
    emit_runtime(&e.b, includes_c, &sp, opts, n_opt);
    sb_ch(&e.b, '\n');
    emit_runtime(&e.b, runtime_c, &sp, opts, n_opt);
    sb_ch(&e.b, '\n');
    sb_cstr(&e.b, "#ifdef SCHEMAC_DEFAULTS\n");
    emit_runtime(&e.b, defaults_c, &sp, opts, n_opt);
    if (enc_fails) emit_runtime(&e.b, defaults_enc_c, &sp, opts, n_opt);
    sb_cstr(&e.b, "#endif\n\n");

    sb_str(&e.b, decoders);
    sb_str(&e.b, encoders);
    emit_entries(ir, a, &e.b, use, peek);
    sb_fmt(&e.b, "\n#endif // %S_IMPLEMENTATION\n", e.screaming);

    sb_cstr(&e.b,
        "\n/* LICENCE\n"
        "\n"
        "   Copyright (c) 2026 Fraser Ross Lee.\n"
        "\n"
        "   Permission is hereby granted, free of charge, to any person\n"
        "   obtaining a copy of this software and associated documentation\n"
        "   files (the \"Software\"), to deal in the Software without\n"
        "   restriction, including without limitation the rights to use, copy,\n"
        "   modify, merge, publish, distribute, sublicense, and/or sell copies\n"
        "   of the Software, and to permit persons to whom the Software is\n"
        "   furnished to do so, subject to the following conditions:\n"
        "\n"
        "   The above copyright notice and this permission notice shall be\n"
        "   included in all copies or substantial portions of the Software.\n"
        "\n"
        "   THE SOFTWARE IS PROVIDED \"AS IS\", WITHOUT WARRANTY OF ANY KIND,\n"
        "   EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF\n"
        "   MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND\n"
        "   NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT\n"
        "   HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,\n"
        "   WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING\n"
        "   FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR\n"
        "   OTHER DEALINGS IN THE SOFTWARE.\n"
        "*/\n");

    Str out = squeeze_blanks(a, sb_done(&e.b, a));
    return align_comments(a, layout_signatures(a, out));
}
