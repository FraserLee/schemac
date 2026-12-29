#include "schemac.h"

#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

enum { MAX_SHARED = 128 };

// What the header is made from, and what has been written of it.
typedef struct {
    Ir     *ir;
    Arena  *a;
    Sb      b;
    int32_t in; // how many blocks put is inside

    // Only schema names take the optional -p prefix. Runtime symbols use the module
    // name.
    Str prefix;    // Mcp, or empty: the schema's types
    Str tag;       // MCP_, or empty: the schema's enumerators
    Str lower;     // mcp: public functions, mcp_member, and the file name
    Str hook;      // schemac_mcp: caller-defined hooks, schemac_mcp_fail_hook
    Str screaming; // MCP: public macros, which stay unique either way
    Str fn;        // schemac__mcp: internal functions, schemac__mcp_byte
    Str mac;       // SCHEMAC__MCP: internal macros, SCHEMAC__MCP_FAIL
    Str ty;        // Schemac__Mcp: internal types, Schemac__McpMark

    // The runtime names that every header spells alike.
    Str     shared[MAX_SHARED];
    int32_t n_shared;

    bool      *done; // the types defined
    struct Rx *rx;
    int32_t    n_rx;

    // Predicates on the value at a decoder's cursor, collected as decoders ask for them.
    Sb            tests;
    struct Known *of; // by TypeId
    TypeId       *looped;
    int32_t       n_looped;

    // The types whose decoding can call a CHOOSE hook on behalf of the object around
    // them, or for objects, of themselves.
    bool   *hooked;
    bool    keeps, bags; // whether any object leaves its input be, or has a bag
    int32_t needs;       // objects with required members
    int32_t loops;       // open loops over elements, whose indices must differ

    int32_t   uses[4]; // of the functions that encode a member
    // The last statement that write_json emitted, and what it writes.
    ptrdiff_t start, end;
    Sb        json;
} G;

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
static Str bare_name(const G *g, Str name)
{
    if (name.n > g->prefix.n && str_eq((Str){name.p, g->prefix.n}, g->prefix))
        return str_cut(name, g->prefix.n);
    return name;
}

static int32_t count_tags(const Type *t) { return t->kind == T_ENUM ? t->en.n : t->un.n; }

// What C calls an enum's member, or the kind of a union's branch.
static Str enumerator(const G *g, const Type *t, int32_t i)
{
    return str_fmt(g->a, "%S%S_%S", g->tag, to_screaming(g->a, bare_name(g, t->name)),
                   t->kind == T_ENUM ? t->en.names[i]
                                     : to_screaming(g->a, t->un.variants[i].cname));
}

// --- runtime names -----------------------------------------------------------
//
// The runtime, and the formats of the code that calls it, name everything schemac.

static bool ident_char(char c)
{
    return c == '_' || (c >= '0' && c <= '9') ||
           (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static bool is_own(const char *p)
{
    return strncmp(p, "schemac", 7) == 0 || strncmp(p, "SCHEMAC", 7) == 0 ||
           strncmp(p, "Schemac", 7) == 0;
}

static Str ident_at(const char *p)
{
    const char *q = p;
    while (ident_char(*q)) q++;
    return (Str){(char *)p, q - p};
}

static bool is_option(Str name)
{
    static const char *const opt[] = {"SCHEMAC_VALIDATE", "SCHEMAC_PRETTY",
                                      "SCHEMAC_DEFAULTS", "SCHEMAC_MAX_DEPTH"};
    for (size_t i = 0; i < sizeof opt / sizeof *opt; i++)
        if (str_eq(name, str_from(opt[i]))) return true;
    return false;
}

static bool is_shared(const G *g, Str name)
{
    for (int32_t i = 0; i < g->n_shared; i++)
        if (str_eq(g->shared[i], name)) return true;
    return false;
}

// Spell the name at p, whose first len characters the result replaces.
static Str own_name(const G *g, const char *p, ptrdiff_t *len)
{
    Str  name     = ident_at(p);
    char k        = p[0] == 's' ? 's' : p[1] == 'C' ? 'S' : 'P';
    bool internal = strncmp(p + 7, "__", 2) == 0;
    *len = 7;
    if (is_option(name) || is_shared(g, name)) return (Str){(char *)p, 7};
    if (name.n > 5 && str_eq(str_cut(name, name.n - 5), S("_hook"))) return g->hook;
    if (!internal) return k == 's' ? g->lower : k == 'S' ? g->screaming : g->prefix;
    *len = k == 'P' ? 9 : 8;
    return k == 's' ? g->fn : k == 'S' ? g->mac : g->ty;
}

// Format to b, spelling names and indenting each line but the preprocessor's.
static void spell(const G *g, Sb *b, int32_t in, const char *f, va_list *ap)
{
    bool line = !b->len || b->p[b->len - 1] == '\n';
    while (*f) {
        for (int32_t i = 0; line && !strchr("\n#", *f) && i < in; i++) sb_cstr(b, "    ");
        line = *f == '\n';
        if (is_own(f)) {
            ptrdiff_t len;
            sb_str(b, own_name(g, f, &len));
            f += len;
        }
        else if (*f == '%') { sb_verb(b, f[1], ap); f += 2; }
        else sb_ch(b, *f++);
    }
}

// Write code where g has got to.
static void put(G *g, const char *f, ...)
{
    va_list ap;
    va_start(ap, f);
    spell(g, &g->b, g->in, f, &ap);
    va_end(ap);
}

static Str say(const G *g, const char *f, ...)
{
    Sb      b = sb_new(g->a);
    va_list ap;
    va_start(ap, f);
    spell(g, &b, 0, f, &ap);
    va_end(ap);
    return sb_done(&b, g->a);
}

// Append to b, after sep unless b is empty.
static void also(const G *g, Sb *b, const char *sep, const char *f, ...)
{
    if (b->len) sb_cstr(b, sep);
    va_list ap;
    va_start(ap, f);
    spell(g, b, 0, f, &ap);
    va_end(ap);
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

static void emit_doc(G *g, Str doc)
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
        put(g, line.n ? "// " : "//");
        emit_comment(&g->b, line);
        put(g, "\n");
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

static void emit_def(G *g, TypeId id);
static void emit_dep(G *g, const Type *from, TypeId id, bool pointed_to);

// Named composites get definitions and codecs, and enums used twice only codecs; other
// types are inline.
static bool has_fn(const Type *t)
{
    return t->name.n && (t->kind == T_STRUCT || t->kind == T_UNION ||
                         t->kind == T_TUPLE || t->kind == T_MAP ||
                         t->kind == T_ARRAY || (t->kind == T_ENUM && t->uses > 1));
}

static bool is_entry(const Type *t)
{
    return t->is_def && t->kind != T_ENUM && has_fn(t);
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
static bool emit_ref(G *g, TypeId id);

// declared T x[N], not as a struct
static bool is_c_array(const Type *t)
{
    return t->cap && (t->kind == T_STR || (t->exact && !t->name.n));
}

static void emit_member(G *g, TypeId id, bool boxed, Str name);

// Declare name, itself a declarator such as *v.
static void emit_decl(G *g, TypeId id, Str name)
{
    Type *t = ir_at(g->ir, id);
    if (is_c_array(t)) {
        name = say(g, name.p[0] == '*' ? "(%S)[%l]" : "%S[%l]", name,
                   t->kind == T_STR ? t->cap + 1 : t->cap); // and a NUL
        if (t->kind == T_ARRAY) {
            emit_member(g, t->arr.elem, t->boxed, name);
            return;
        }
    }
    bool ptr = emit_ref(g, id);
    put(g, "%s%S", ptr ? "" : " ", name);
}

static void emit_member(G *g, TypeId id, bool boxed, Str name)
{
    emit_decl(g, id, boxed ? str_cat(g->a, S("*"), name) : name);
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
static Str storage(G *g, const Type *t)
{
    return t->cap ? say(g, "v[%l]", t->cap) : S("*v");
}

static void emit_pairs(G *g, Str entry, TypeId val, bool boxed, Str name)
{
    if (entry.n) {
        put(g, "struct %S %S;", entry, name);
        return;
    }
    put(g, "struct { const char *k; ");
    if (ir_stores(g->ir, val)) {
        emit_member(g, val, boxed, S("v"));
        put(g, "; ");
    }
    put(g, "} %S;", name);
}

// Declare where an array's elements are, unless all are one fixed value.
static void emit_elems(G *g, const Type *t)
{
    if (!ir_stores(g->ir, t->arr.elem)) return;
    emit_member(g, t->arr.elem, t->boxed, storage(g, t));
    put(g, "; ");
}

static bool emit_ref(G *g, TypeId id)
{
    Type *t = ir_at(g->ir, id);

    // Scalar definitions use their underlying type; retain the name in a comment.
    if (t->name.n && (t->kind == T_ENUM || has_fn(t))) {
        put(g, t->kind == T_ENUM ? "enum %S" : "struct %S", t->name);
        return false;
    }

    switch (t->kind) {
    case T_BOOL:  put(g, "bool");                     return false;
    case T_INT:
    case T_NUM:   put(g, "%s", num_ctype(t->num.repr));     return false;
    case T_STR:
        put(g, "%s", t->cap ? "char" : "const char *");
        return !t->cap;
    case T_BYTES:
        if (t->cap)
            put(g, "struct { unsigned char v[%l]; uint%d_t n; }", t->cap,
                (int)count_bits(t->cap));
        else
            put(g, "struct Bytes");
        return false;
    case T_RAW:   put(g, "struct Raw");               return false;
    case T_ARRAY:
        put(g, "struct { ");
        emit_elems(g, t);
        put(g, "uint%d_t n; }", (int)count_bits(t->cap));
        return false;
    case T_MAP:
        put(g, "struct { ");
        emit_pairs(g, t->entry, t->map.val, t->boxed, storage(g, t));
        put(g, " uint%d_t n; }", (int)count_bits(t->cap));
        return false;
    case T_STRUCT: {
        put(g, "struct {\n");
        g->in++;
        for (int32_t i = 0; i < t->st.n; i++) {
            Field *f = &t->st.fields[i];
            if (f->discard || !ir_stores(g->ir, f->type)) continue;
            emit_member(g, f->type, f->boxed, f->cname);
            put(g, ";\n");
        }
        g->in--;
        put(g, "}");
        return false;
    }
    default:
        die("%s %.*s should have been named",
            t->kind == T_ENUM ? "enum" : t->kind == T_TUPLE ? "tuple" : "union",
            (int)t->path.n, t->path.p);
    }
}

// --- definitions -------------------------------------------------------------

static void emit_aliases(G *g, const Type *t)
{
    for (int32_t i = 0; i < t->n_aliases; i++)
        put(g, "// %S: $defs alias.\n", t->aliases[i].name);
}

// Spell t's type in a codec.
static Str codec_type(Arena *a, const Type *t)
{
    if (t->kind == T_ENUM) return str_fmt(a, "enum %S", t->name);
    return str_fmt(a, t->nested_in ? "SCHEMAC__STRUCT %S" : "struct %S", t->name);
}

static bool wants_null(const Field *f) { return f->nullable && !f->discard; }

// Presence bitfields support designated initializers and more than 64 fields.
static void emit_bank(G *g, const Type *t, const char *name, bool nulls, bool apart)
{
    bool any = false;
    for (int32_t i = 0; i < t->st.n; i++)
        any |= nulls ? wants_null(&t->st.fields[i])
                     : wants_has(g->ir, &t->st.fields[i]);
    if (!any) return;

    if (apart) put(g, "\n");
    put(g, "struct {");
    ptrdiff_t start = 4 * g->in + 8, col = start;
    for (int32_t i = 0; i < t->st.n; i++) {
        Field *f = &t->st.fields[i];
        if (!(nulls ? wants_null(f) : wants_has(g->ir, f))) continue;
        if (col + 11 + f->cname.n > 78) { put(g, "\n        "); col = start; }
        put(g, " bool %S : 1;", f->cname);
        col += 11 + f->cname.n;
    }
    put(g, " } %s;\n", name);
}

static void emit_bag(G *g, Str entry, TypeId type, Str name)
{
    put(g, "struct { ");
    emit_pairs(g, entry, type, false, S("*v"));
    put(g, " uint32_t n; } %S;\n", name);
}

typedef enum { NOT_YET, LINE, BLOCK } Emitted;

static void emit_body(G *g, TypeId id);

// Declare a member. Blank lines set one that defines its type apart.
static void emit_field(G *g, const Field *f, Emitted *last)
{
    const Type *t   = ir_at(g->ir, f->type);
    Str         doc = f->doc.n || !t->nested_in ? f->doc : t->doc;
    if (*last && (doc.n || *last == BLOCK || t->nested_in)) put(g, "\n");
    emit_doc(g, doc);
    if (t->nested_in) {
        emit_body(g, f->type);
        put(g, f->boxed ? " *%S;" : " %S;", f->cname);
    } else {
        emit_member(g, f->type, f->boxed, f->cname);
        put(g, ";");
    }
    *last = t->nested_in ? BLOCK : LINE;
}

// C has no empty struct.
static void emit_nothing(G *g)
{
    put(g, "char none; // holds only constants\n");
}

static void emit_struct(G *g, TypeId id)
{
    Type   *t     = ir_at(g->ir, id);
    Emitted last  = NOT_YET;
    // Set the bits apart, save in a nested struct that has no other blank line.
    bool    apart = !t->nested_in || t->st.n_routes || t->st.extra != NO_TYPE ||
                    t->st.keep_raw;
    for (int32_t i = 0; i < t->st.n; i++) {
        Field *f = &t->st.fields[i];
        if (f->discard || !ir_stores(g->ir, f->type)) continue;
        emit_field(g, f, &last);
        apart |= f->doc.n || last == BLOCK;
        if (f->deprecated)       put(g, " // deprecated");
        if (f->read_only)        put(g, " // readOnly");
        if (f->write_only)       put(g, " // writeOnly");
        if (f->default_json.n) {
            put(g, " // default ");
            emit_comment(&g->b, f->default_json);
            if (f->apply_default) put(g, ", applied");
        }
        put(g, "\n");
    }
    if (last && (t->st.n_routes || t->st.extra != NO_TYPE)) put(g, "\n");
    for (int32_t i = 0; i < t->st.n_routes; i++) {
        put(g, "// ");
        emit_comment(&g->b, t->st.routes[i].pattern);
        put(g, "\n");
        emit_bag(g, t->st.routes[i].entry, t->st.routes[i].type,
                 t->st.routes[i].cname);
    }
    if (t->st.extra != NO_TYPE) emit_bag(g, t->entry, t->st.extra, S("extra"));
    if (t->st.keep_raw)
        put(g, "\n// original JSON object\n"
               "struct Raw raw;\n");

    if (!ir_stores(g->ir, id)) emit_nothing(g);

    // Required nullable members need null bits but no presence bits.
    emit_bank(g, t, "has", false, apart);
    emit_bank(g, t, "is_null", true, apart);
}

static void emit_union(G *g, const Type *t)
{
    // Reserve tag 0 for uninitialized values; valid branches start at 1.
    put(g, "enum %SKind : uint%d_t {\n", t->name, (int)count_bits(t->un.n)); // and 0
    for (int32_t i = 0; i < t->un.n; i++)
        put(g, "    %S%s,\n", enumerator(g, t, i), i ? "" : " = 1");
    put(g, "} kind;\n");
    bool any = false;
    for (int32_t i = 0; i < t->un.n; i++) any |= ir_stores(g->ir, t->un.variants[i].type);
    if (!any) return;

    put(g, "\nunion {\n");
    g->in++;
    for (int32_t i = 0; i < t->un.n; i++) {
        const Variant *v = &t->un.variants[i];
        if (ir_stores(g->ir, v->type)) {
            emit_member(g, v->type, v->boxed, branch_name(g->a, v));
            put(g, ";\n");
        } else {
            put(g, "// case '%S' has no additional data\n", branch_name(g->a, v));
        }
    }
    g->in--;
    put(g, "};\n");
}

static void emit_enum(G *g, const Type *t)
{
    for (int32_t i = 0; i < t->en.n; i++) {
        if (t->en.docs) {
            if (i && t->en.docs[i].n) put(g, "\n");
            emit_doc(g, t->en.docs[i]);
        }
        put(g, "%S%s, // \"", enumerator(g, t, i), i ? "" : " = 1");
        emit_comment(&g->b, t->en.values[i]);
        put(g, "\"\n");
    }
}

static void emit_tuple(G *g, TypeId id)
{
    Type   *t    = ir_at(g->ir, id);
    Emitted last = NOT_YET;
    for (int32_t i = 0; i < t->tup.n; i++) {
        Field *f = &t->tup.fields[i];
        if (!ir_stores(g->ir, f->type)) continue;
        emit_field(g, f, &last);
        put(g, "\n");
    }
    if (t->tup.rest != NO_TYPE) {
        put(g, "\n// items after prefixItems\nstruct { ");
        if (ir_stores(g->ir, t->tup.rest)) {
            emit_decl(g, t->tup.rest, S("*v"));
            put(g, "; ");
        }
        put(g, "uint32_t n; } rest;\n");
    }
    if (is_short(t))
        put(g, "\nuint%d_t n; // leading positions present\n", (int)count_bits(t->tup.n));
    if (!ir_stores(g->ir, id)) emit_nothing(g);
}

static void emit_slice(G *g, const Type *t)
{
    if (t->kind == T_MAP) {
        if (t->map.key.n) {
            put(g, "// ");
            emit_comment(&g->b, t->map.key);
            put(g, "\n");
        }
        emit_pairs(g, t->entry, t->map.val, t->boxed, storage(g, t));
        put(g, "\n");
    } else if (ir_stores(g->ir, t->arr.elem)) {
        emit_member(g, t->arr.elem, t->boxed, storage(g, t));
        put(g, ";\n");
    } else if (t->exact) {
        emit_nothing(g);
    }
    if (!t->exact) put(g, "uint%d_t n;\n", (int)count_bits(t->cap));
}

// Define a named type, up to its closing brace.
static void emit_body(G *g, TypeId id)
{
    const Type *t = ir_at(g->ir, id);
    if (t->kind == T_ENUM)
        // The count bounds the values, which start at 1.
        put(g, "enum %S : uint%d_t {\n", t->name, (int)count_bits(t->en.n));
    else
        put(g, "struct %S {\n", t->name);
    g->in++;
    switch (t->kind) {
    case T_ENUM:   emit_enum(g, t);    break;
    case T_STRUCT: emit_struct(g, id); break;
    case T_UNION:  emit_union(g, t);   break;
    case T_TUPLE:  emit_tuple(g, id);  break;
    default:       emit_slice(g, t);   break;
    }
    g->in--;
    put(g, "}");
}

static void emit_banner(G *g, const char *name)
{
    put(g, "\n// --- %s ", name);
    for (ptrdiff_t n = (ptrdiff_t)strlen(name) + 8; n < 80; n++) put(g, "-");
    put(g, "\n");
}

// Whether t declares a C type of its own, and of this kind.
static bool declares(const Type *t, TypeKind kind)
{
    return t->kind == kind && t->name.n && !t->like;
}

// How C++ names a type from outside.
static Str scoped(G *g, TypeId id)
{
    const Type *t = ir_at(g->ir, id);
    if (!t->nested_in) return t->name;
    return say(g, "%S::%S", scoped(g, t->nested_in), t->name);
}

// C++17 needs individual constants. C++20 supports using enum.
static void emit_cxx_names(G *g)
{
    Ir *ir = g->ir;
    struct Nested { Str in, name; const Type *of; }; // of: whose enumerators it has, if any
    struct Nested *at = New(g->a, struct Nested, 2 * ir->n);
    int32_t n = 0, n_enums = 0;
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        const Type *t = &ir->types[id];
        if (t->nested_in)
            at[n++] = (struct Nested){scoped(g, t->nested_in), t->name,
                                      t->kind == T_ENUM ? t : NULL};
        if (declares(t, T_UNION))
            at[n++] = (struct Nested){scoped(g, id), str_cat(g->a, t->name, S("Kind")), t};
        n_enums += t->kind == T_ENUM ? t->nested_in != NO_TYPE : declares(t, T_UNION);
    }
    if (!n) return;

    put(g, "\n// Expose nested types for C++.\n#ifdef __cplusplus\n");
    if (n_enums) put(g, "#  if 202002L <= __cplusplus\n");
    for (int32_t i = 0; i < n; i++)
        if (at[i].of) put(g, "using enum %S::%S;\n", at[i].in, at[i].name);

    if (n_enums) put(g, "#  else\n");
    for (int32_t i = 0; i < n; i++) {
        const Type *t = at[i].of;
        if (!t) continue;
        put(g, "static constexpr %S::%S\n", at[i].in, at[i].name);
        for (int32_t k = 0; k < count_tags(t); k++) {
            Str v = enumerator(g, t, k);
            put(g, "    %S = %S::%S%s\n", v, at[i].in, v,
                k + 1 < count_tags(t) ? "," : ";");
        }
    }
    if (n_enums) put(g, "#  endif\n");

    for (int32_t i = 0; i < n; i++)
        put(g, "using %S = %S::%S;\n", at[i].name, at[i].in, at[i].name);
    put(g, "#endif\n");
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
static void settle_enumerators(G *g)
{
    Ir      *ir  = g->ir;
    uint64_t n   = 1, cap = 16;
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (declares(t, T_ENUM) || declares(t, T_UNION)) n += count_tags(t);
    }
    while (cap < 2 * n) cap *= 2;
    Taken used = {New(g->a, Str, cap), cap - 1};
    claim(&used, str_cat(g->a, g->screaming, S("_IMPLEMENTATION")));

    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (!declares(t, T_ENUM) && !declares(t, T_UNION)) continue;
        for (int32_t i = 0; i < count_tags(t); i++) {
            Str *name = t->kind == T_ENUM ? &t->en.names[i] : &t->un.variants[i].cname;
            Str  bare = *name;
            for (int32_t suffix = 2;; suffix++) {
                Str spelled = enumerator(g, t, i);
                // With no prefix, a type may spell EXIT_SUCCESS.
                bool macro = suffix == 2 && is_c_macro(spelled);
                if (!macro && claim(&used, spelled)) break;
                *name = say(g, "%S_%d", bare, suffix);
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

static void emit_entry(G *g, const Type *t, Str entry, TypeId val)
{
    if (!entry.n) return;
    emit_dep(g, t, val, false);
    put(g, "struct %S {\n    const char *k;\n", entry);
    if (ir_stores(g->ir, val)) {
        g->in++;
        emit_decl(g, val, S("v"));
        g->in--;
        put(g, ";\n");
    }
    put(g, "};\n\n");
}

// Members held by value must be defined first.
static void emit_deps(G *g, TypeId id)
{
    Type *t = ir_at(g->ir, id);
    switch (t->kind) {
    case T_STRUCT:
        for (int32_t i = 0; i < t->st.n; i++)
            if (!t->st.fields[i].discard)
                emit_dep(g, t, t->st.fields[i].type, t->st.fields[i].boxed);
        for (int32_t i = 0; i < t->st.n_routes; i++)
            emit_dep(g, t, t->st.routes[i].type, true);
        emit_dep(g, t, t->st.extra, true);
        return;
    case T_TUPLE:
        for (int32_t i = 0; i < t->tup.n; i++)
            emit_dep(g, t, t->tup.fields[i].type, t->tup.fields[i].boxed);
        emit_dep(g, t, t->tup.rest, true);
        return;
    case T_UNION:
        for (int32_t i = 0; i < t->un.n; i++)
            emit_dep(g, t, t->un.variants[i].type, t->un.variants[i].boxed);
        return;
    case T_ARRAY: emit_dep(g, t, t->arr.elem, !t->cap || t->boxed); return;
    case T_MAP:   emit_dep(g, t, t->map.val, !t->cap || t->boxed);  return;
    default:      return;
    }
}

static void emit_dep(G *g, const Type *from, TypeId id, bool pointed_to)
{
    if (id == NO_TYPE) return;
    Type *t = ir_at(g->ir, id);
    if (pointed_to && t->in_cycle && t->in_cycle == from->in_cycle) return;
    if (t->name.n) emit_def(g, id);
    else           emit_deps(g, id);
}

static void emit_def(G *g, TypeId id)
{
    if (id == NO_TYPE || g->done[id]) return;
    Type *t = ir_at(g->ir, id);
    if (t->name.n == 0) return;
    g->done[id] = true;
    if (t->like) {
        emit_def(g, t->like);
        return;
    }
    emit_deps(g, id);
    if (t->nested_in) return;

    if (t->kind == T_NULL) return;
    if (t->kind == T_ENUM || has_fn(t)) {
        emit_doc(g, t->doc);
        emit_aliases(g, t);
        emit_body(g, id);
        put(g, ";\n\n");
        return;
    }
    put(g, "\n// %S is ", t->name);
    emit_ref(g, id);
    if (is_c_array(t)) put(g, "[%l]", t->cap + 1);
    put(g, ".\n");
    emit_doc(g, t->doc);
}

// --- patterns ----------------------------------------------------------------

// One matcher per distinct pattern, numbered in type-table order.
typedef struct Rx {
    Str pattern; // ECMA-262 source, as the schema wrote it
    Str fn;      // the matcher: schemac__mcp_re_0
} Rx;

// The pattern's text lies in the schema document, so a diagnostic points at it.
static void add_pattern(G *g, Str pattern)
{
    for (int32_t i = 0; i < g->n_rx; i++)
        if (str_eq(g->rx[i].pattern, pattern)) return;

    const char *why = rx_check(g->a, pattern);
    if (why) diag_fail(pattern.p, diag_fmt("pattern %S: %s", pattern, why), (Str){0});
    g->rx[g->n_rx] = (Rx){pattern, say(g, "schemac__re_%d", g->n_rx)};
    g->n_rx++;
}

static void collect_patterns(G *g)
{
    Ir     *ir   = g->ir;
    int32_t most = 0; // a pattern per type, route and evaluator
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        const Type *t = &ir->types[id];
        most += 1 + (t->kind == T_STRUCT ? t->st.n_routes : 0);
        for (int32_t i = 0; i < t->n_asserts; i++) most += t->asserts[i].n_evals;
    }
    g->rx = New(g->a, Rx, most);
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if ((t->kind == T_STR || t->kind == T_BYTES) && t->str.pattern.n)
            add_pattern(g, t->str.pattern);
        if (t->kind == T_MAP && t->map.key.n)
            add_pattern(g, t->map.key);
        if (t->kind == T_STRUCT)
            for (int32_t i = 0; i < t->st.n_routes; i++)
                add_pattern(g, t->st.routes[i].pattern);
        for (int32_t i = 0; i < t->n_asserts; i++)
            for (int32_t e = 0; e < t->asserts[i].n_evals; e++)
                if (t->asserts[i].evals[e].kind == E_PATTERN)
                    add_pattern(g, t->asserts[i].evals[e].s);
    }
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

static uint64_t bit(int32_t i) { return UINT64_C(1) << i % 64; }

static void set_bit(uint64_t *mask, int32_t i) { mask[i / 64] |= bit(i); }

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

static Str matcher_of(const G *g, Str pattern)
{
    int32_t i = 0;
    while (i < g->n_rx && !str_eq(g->rx[i].pattern, pattern)) i++;
    assert(i < g->n_rx); // every pattern the table holds was compiled
    return g->rx[i].fn;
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

typedef struct Known {
    State state;
    bool  loops;   // asked for while open
    bool  written; // INLINE, but some caller needs a pointer to it
    bool  held;    // the same for checks_held
    Test  test;    // INLINE
    Str   fn;
} Known;

enum { WRAP = 92, LONG = 72 }; // where to break lines, and an expression to name

static Test fits(G *g, TypeId id);

// --- validating: expressions -------------------------------------------------

static Test yes(void) { return (Test){S("true"), ATOM}; }
static Test no(void)  { return (Test){S("false"), ATOM}; }

static bool is_yes(Test t) { return str_eq(t.s, S("true")); }
static bool is_no(Test t)  { return str_eq(t.s, S("false")); }

#define TEST(g, op, ...) ((Test){say(g, __VA_ARGS__), op})

static Str within(G *g, Test t, Op outer)
{
    return t.op >= BOTH && t.op != outer ? say(g, "(%S)", t.s) : t.s;
}

static Test both(G *g, Test a, Test b)
{
    if (is_no(a) || is_no(b)) return no();
    if (is_yes(a)) return b;
    if (is_yes(b)) return a;
    return TEST(g, BOTH, "%S && %S", within(g, a, BOTH), within(g, b, BOTH));
}

static Test either(G *g, Test a, Test b)
{
    if (is_yes(a) || is_yes(b)) return yes();
    if (is_no(a)) return b;
    if (is_no(b)) return a;
    return TEST(g, EITHER, "%S || %S", within(g, a, EITHER), within(g, b, EITHER));
}

static Test negate(G *g, Test t)
{
    if (is_yes(t)) return no();
    if (is_no(t)) return yes();
    return TEST(g, ATOM, t.op == ATOM ? "!%S" : "!(%S)", t.s);
}

// Break a long expression before the operators nothing encloses.
static Str wrap(G *g, Str s, ptrdiff_t col, const char *ind)
{
    if (col + s.n <= WRAP) return s;
    Sb        b      = sb_new(g->a);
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
    return sb_done(&b, g->a);
}

static Str hex(Arena *a, uint64_t v)
{
    char    text[16];
    int32_t n = 0;
    do text[n++] = "0123456789abcdef"[v & 15]; while (v >>= 4);
    Sb b = sb_new(a);
    sb_cstr(&b, "0x");
    while (n) sb_ch(&b, text[--n]);
    return sb_done(&b, a);
}

// --- validating: functions ---------------------------------------------------

static Str name_of(G *g, const char *what, TypeId id)
{
    Str name = ir_at(g->ir, id)->fn;
    return name.n ? say(g, "schemac__%s_%S", what, bare_name(g, name))
                  : say(g, "schemac__%s%d", what, (int)id);
}

static void define(G *g, Str fn, Str body, Test t)
{
    sb_fmt(&g->tests, "static bool %S(struct Schemac__Dec *d)\n{\n%S    return %S;\n}\n\n",
           fn, body, wrap(g, t.s, 11, "    "));
}

// --- validating: scalars -----------------------------------------------------

// The bytes that can open a value of the kinds, given as TOK_ bits.
static Str openers(Arena *a, unsigned kinds)
{
    static const char *const by[N_KINDS] = {
        [K_OBJ] = "{",           [K_ARR]  = "[",  [K_STR]  = "\"",
        [K_NUM] = "-0123456789", [K_BOOL] = "tf", [K_NULL] = "n",
    };
    Sb b = sb_new(a);
    for (int32_t k = 0; k < N_KINDS; k++)
        if (kinds & (1u << k)) sb_cstr(&b, by[k]);
    return sb_done(&b, a);
}

// Whether the value is of one of the kinds.
static Test opens(G *g, unsigned kinds)
{
    if ((kinds & TOK_ANY) == TOK_ANY) return yes();
    if (kinds == TOK_BOOL) return (Test){S("*d->p == 't' || *d->p == 'f'"), EITHER};
    Str set = openers(g->a, kinds);
    if (!set.n) return no();
    if (set.n == 1) return TEST(g, COMPARE, "*d->p == '%S'", set);
    return TEST(g, COMPARE, "memchr(\"%Q\", *d->p, %d) != NULL", set, (int)set.n);
}

static Test same(G *g, const char *what, Str s)
{
    return TEST(g, ATOM, "schemac__same(d, %s, \"%Q\")", what, s);
}

static Test equals(G *g, Str json)
{
    return TEST(g, ATOM, "schemac__is_json(d, \"%Q\", %d)", json, (int)json.n);
}

static Test number(G *g, const char *op, double v)
{
    return TEST(g, COMPARE, "schemac__peek_f64(d) %s %f", op, v);
}

static Test whole(G *g, Wide lo, Wide hi)
{
    uint64_t below = lo < 0 && -lo <= UINT64_MAX ? (uint64_t)-lo : 0;
    uint64_t above = hi > 0 && hi <= UINT64_MAX ? (uint64_t)hi : 0;
    return TEST(g, ATOM, "schemac__is_whole(d, %S, %S, %d)", hex(g->a, below), hex(g->a, above),
                (-lo > UINT64_MAX) + 2 * (hi > UINT64_MAX));
}

// is_whole takes bounds either side of 0, and of 64 bits.
static Test fits_int(G *g, const Type *t)
{
    Wide lo = t->num.lo, hi = t->num.hi;
    if (lo > hi) return no();
    Test all = whole(g, lo, hi);
    if (lo > UINT64_MAX || (-lo > UINT64_MAX && lo > -WIDE_MAX))
        all = both(g, all, number(g, ">=", (double)lo));
    else if (lo > 0)
        all = both(g, all, negate(g, whole(g, 0, lo - 1)));
    if (-hi > UINT64_MAX || (hi > UINT64_MAX && hi < WIDE_MAX))
        all = both(g, all, number(g, "<=", (double)hi));
    else if (hi < 0)
        all = both(g, all, negate(g, whole(g, hi + 1, 0)));
    if (!t->num.n_allowed) return all;
    Test any = no();
    for (int32_t i = 0; i < t->num.n_ints; i++) {
        Sb b = sb_new(g->a);
        emit_digits(&b, t->num.ints[i]);
        any = either(g, any, equals(g, sb_done(&b, g->a)));
    }
    return lo == -WIDE_MAX && hi == WIDE_MAX ? any : both(g, all, any);
}

static Test fits_number(G *g, const Type *t)
{
    Test all = t->kind == T_INT ? fits_int(g, t) : opens(g, TOK_NUM);
    if (t->kind == T_NUM) {
        if (t->num.has_min && t->num.has_max && t->num.min == t->num.max) {
            all = both(g, all, number(g, "==", t->num.min));
        } else {
            if (t->num.has_min) all = both(g, all, number(g, ">=", t->num.min));
            if (t->num.has_max) all = both(g, all, number(g, "<=", t->num.max));
        }
        if (t->num.has_emin) all = both(g, all, number(g, ">", t->num.emin));
        if (t->num.has_emax) all = both(g, all, number(g, "<", t->num.emax));
    }
    if (t->num.mult)
        all = both(g, all, TEST(g, ATOM, "schemac__is_multiple(d, %l, %d)",
                                (int64_t)t->num.mult, (int)t->num.mult_exp));
    if (t->kind == T_INT || !t->num.n_allowed) return all;
    Test any = no();
    for (int32_t i = 0; i < t->num.n_allowed; i++)
        any = either(g, any, number(g, "==", t->num.allowed[i]));
    return both(g, all, any);
}

static Test fits_string(G *g, const Type *t)
{
    Test all = opens(g, TOK_STR);
    if (t->kind == T_BYTES) all = TEST(g, ATOM, "schemac__is_b64(d)");
    if (t->str.min_len > 0)
        all = both(g, all, TEST(g, COMPARE, "schemac__peek_len(d) >= %l", t->str.min_len));
    if (t->str.has_max_len)
        all = both(g, all, TEST(g, COMPARE, "schemac__peek_len(d) <= %l", t->str.max_len));
    if (!t->str.pattern.n) return all;
    return both(g, all, TEST(g, ATOM, "schemac__matches(d, %S)",
                             matcher_of(g, t->str.pattern)));
}

static Test fits_enum(G *g, const Type *t, Sb *body)
{
    Test        any  = no();
    const char *what = say(g, "schemac__peek_str(d)").p;
    if (t->en.n > 2) {
        sb_fmt(body, "    const char *s = %s;\n", what);
        what = "s";
    }
    for (int32_t i = 0; i < t->en.n; i++) any = either(g, any, same(g, what, t->en.values[i]));
    return any;
}

static Test fits_raw(G *g, const Type *t)
{
    unsigned plain = t->raw.kinds ? t->raw.kinds : TOK_ANY;
    Test     all   = no();
    for (int32_t k = 0; k < N_KINDS; k++) {
        if (!t->raw.as[k] || !(plain & (1u << k))) continue;
        all = either(g, all, fits(g, t->raw.as[k]));
        plain &= ~(1u << k);
    }
    all = either(g, opens(g, plain), all);
    if (!t->raw.n_allowed) return all;
    Test any = no();
    for (int32_t i = 0; i < t->raw.n_allowed; i++)
        any = either(g, any, equals(g, t->raw.allowed[i]));
    return both(g, all, any);
}

// --- validating: containers --------------------------------------------------

// Bound the member count, with hi < 0 for none.
static Test counts(G *g, int64_t lo, int64_t hi)
{
    Test all = yes();
    if (lo > 0)
        all = both(g, all, TEST(g, COMPARE, "schemac__count(d) >= %l", lo));
    if (hi >= 0)
        all = both(g, all, TEST(g, COMPARE, "schemac__count(d) <= %l", hi));
    return all;
}

static Test unique(G *g, bool asked)
{
    return asked ? TEST(g, ATOM, "schemac__unique_items(d)") : yes();
}

static void open_loop(G *g, Sb *b, char open)
{
    also(g, b, "", "    if (*d->p != '%c') return false;\n"
                   "    struct Schemac__Mark at = schemac__mark(d);\n"
                   "    bool ok = true;\n", open);
    if (open == '[')
        also(g, b, "", "    for (uint32_t i = 0; ok && schemac__next_item(d, i); i++) {\n");
    else
        also(g, b, "", "    for (const char *k = schemac__first_key(d); ok && k;"
                       " k = schemac__next_key(d)) {\n        schemac__ws(d);\n");
}

static Test close_loop(G *g, Sb *b, char open)
{
    if (open == '{') also(g, b, "", "        schemac__pass(d);\n");
    also(g, b, "", "    }\n    schemac__release(d, at);\n");
    return (Test){S("ok"), ATOM};
}

static Str     checks_fn(G *g, TypeId id);

static Test fits_array(G *g, const Type *t)
{
    Test all = both(g, opens(g, TOK_ARR), counts(g, t->arr.min_items, t->arr.max_items));
    all = both(g, all, unique(g, t->arr.unique));
    if (is_yes(fits(g, t->arr.elem))) return all;
    return both(g, all, TEST(g, ATOM, "schemac__items_are(d, %S)",
                             checks_fn(g, t->arr.elem)));
}

static Test fits_tuple(G *g, const Type *t, Sb *body)
{
    int64_t max = t->tup.has_max_items ? t->tup.max_items : -1;
    if (t->tup.closed && (max < 0 || max > t->tup.n)) max = t->tup.n;
    Test all = both(g, counts(g, t->tup.min_items, max), unique(g, t->tup.unique));

    Sb in = sb_new(g->a);
    for (int32_t i = 0; i < t->tup.n; i++) {
        Test f = fits(g, t->tup.fields[i].type);
        if (is_yes(f)) continue;
        sb_fmt(&in, "        if (i == %d) ok = %S;\n", (int)i,
               wrap(g, f.s, 28, "            "));
    }
    Test rest = t->tup.rest ? fits(g, t->tup.rest) : yes();
    if (!is_yes(rest))
        sb_fmt(&in, "        if (i >= %d) ok = %S;\n", (int)t->tup.n,
               wrap(g, rest.s, 28, "            "));
    if (!in.len) return both(g, opens(g, TOK_ARR), all);

    open_loop(g, body, '[');
    sb_str(body, sb_done(&in, g->a));
    return both(g, close_loop(g, body, '['), all);
}

static Test matches_key(G *g, Str pattern, const char *len)
{
    return TEST(g, ATOM, "%S(k, %s)", matcher_of(g, pattern), len);
}

static Test fits_map(G *g, const Type *t, Sb *body)
{
    Test all = counts(g, t->map.min_props, t->map.max_props);
    Test val = fits(g, t->map.val);
    if (t->map.key.n) {
        Test key = matches_key(g, t->map.key, "d->len");
        val = t->map.closed ? both(g, key, val) : either(g, negate(g, key), val);
    }
    if (is_yes(val)) return both(g, opens(g, TOK_OBJ), all);

    open_loop(g, body, '{');
    sb_fmt(body, "        ok = %S;\n", wrap(g, val.s, 13, "        "));
    return both(g, close_loop(g, body, '{'), all);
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

static Str seen(G *g, const Noted *k, int32_t word)
{
    return k->n <= 64 ? S("seen") : say(g, "seen[%d]", (int)word);
}

static Test has_all(G *g, const Noted *k, const uint64_t *want)
{
    Test all = yes();
    for (int32_t w = 0; w * 64 < k->n; w++) {
        if (!want[w]) continue;
        Str mask = hex(g->a, want[w]);
        all = both(g, all, TEST(g, COMPARE, "(%S & %S) == %S", seen(g, k, w), mask, mask));
    }
    return all;
}

// Every matching pattern constrains the value, wherever it is stored.
static Test held(G *g, const Type *t, Str name)
{
    Test all = yes();
    for (int32_t i = 0; i < t->st.n_routes; i++)
        if (rx_matches(g->a, t->st.routes[i].pattern, name))
            all = both(g, all, fits(g, t->st.routes[i].type));
    return all;
}

static Test fits_struct(G *g, const Type *t, Sb *body)
{
    int32_t most = 1 + t->st.n + t->st.n_need;
    for (int32_t i = 0; i < t->st.n_deps; i++) most += 1 + t->st.deps[i].n_need;
    Noted     k     = {.names = New(g->a, Str, most)};
    int32_t   words = (most + 63) / 64;
    uint64_t *want  = New(g->a, uint64_t, words);
    for (int32_t i = 0; i < t->st.n; i++)
        if (t->st.fields[i].required) noted(&k, t->st.fields[i].json);
    for (int32_t i = 0; i < t->st.n_need; i++) noted(&k, t->st.need[i]);
    for (int32_t i = 0; i < k.n; i++) set_bit(want, i);
    for (int32_t i = 0; i < t->st.n_deps; i++) {
        noted(&k, t->st.deps[i].on);
        for (int32_t j = 0; j < t->st.deps[i].n_need; j++) noted(&k, t->st.deps[i].need[j]);
    }

    Test all = has_all(g, &k, want);
    for (int32_t i = 0; i < t->st.n_deps; i++) {
        uint64_t *need = New(g->a, uint64_t, words);
        for (int32_t j = 0; j < t->st.deps[i].n_need; j++)
            set_bit(need, noted(&k, t->st.deps[i].need[j]));
        int32_t on  = noted(&k, t->st.deps[i].on);
        Test    has = TEST(g, COMPARE, "%S & %S", seen(g, &k, on / 64), hex(g->a, bit(on)));
        all = both(g, all, either(g, negate(g, has), has_all(g, &k, need)));
    }
    all = both(g, all, counts(g, t->st.has_min_props ? t->st.min_props : 0,
                              t->st.has_max_props ? t->st.max_props : -1));

    // What becomes of a key no property declares.
    Test extra = t->st.extra ? fits(g, t->st.extra) : t->st.closed ? no() : yes();
    bool open  = is_yes(extra) && !t->st.n_routes;

    Sb   in    = sb_new(g->a);
    bool chain = false;
    for (int32_t i = 0; i < k.n; i++)
        if (field_index(t, k.names[i]) < 0)
            sb_fmt(&in, "        if (%S) %S |= %S;\n", same(g, "k", k.names[i]).s,
                   seen(g, &k, i / 64), hex(g->a, bit(i)));
    for (int32_t i = 0; i < t->st.n; i++) {
        const Field *f   = &t->st.fields[i];
        Test         val = fits(g, f->type);
        if (f->nullable) val = either(g, opens(g, TOK_NULL), val);
        val = both(g, val, held(g, t, f->json));

        int32_t at = 0;
        while (at < k.n && !str_eq(k.names[at], f->json)) at++;
        if (open && at == k.n && is_yes(val)) continue;

        Sb act = sb_new(g->a);
        if (at < k.n) also(g, &act, "", "%S |= %S", seen(g, &k, at / 64),
                           hex(g->a, bit(at)));
        if (at == k.n || !is_yes(val)) also(g, &act, ", ", "ok = %S", val.s);
        Str lead = say(g, "        %sif (%S) ", chain ? "else " : "",
                       same(g, "k", f->json).s);
        sb_fmt(&in, "%S%S;\n", lead, wrap(g, sb_done(&act, g->a), lead.n, "            "));
        chain = true;
    }
    if (t->st.n_routes) {
        Sb by = sb_new(g->a);
        for (int32_t i = 0; i < t->st.n_routes; i++) {
            Test val = fits(g, t->st.routes[i].type);
            if (is_yes(val) && is_yes(extra)) continue;
            sb_fmt(&by, "            if (ok && %S) %sok = %S;\n",
                   matches_key(g, t->st.routes[i].pattern, "len").s,
                   is_yes(extra) ? "" : "routed = true, ",
                   wrap(g, val.s, 60, "                "));
        }
        if (!is_yes(extra))
            sb_fmt(&by, "            if (ok && !routed) ok = %S;\n",
                   wrap(g, extra.s, 36, "                "));
        if (by.len)
            sb_fmt(&in, "        %s{\n            uint32_t len = d->len;\n%s%S        }\n",
                   chain ? "else " : "",
                   is_yes(extra) ? "" : "            bool routed = false;\n",
                   sb_done(&by, g->a));
    } else if (!open) {
        sb_fmt(&in, "        %sok = %S;\n", chain ? "else " : "",
               wrap(g, extra.s, 18, "            "));
    }
    if (!in.len) return both(g, opens(g, TOK_OBJ), all);

    if (k.n > 64) sb_fmt(body, "    uint64_t seen[%d] = {0};\n", (int)(k.n + 63) / 64);
    else if (k.n) sb_cstr(body, "    uint64_t seen = 0;\n");
    open_loop(g, body, '{');
    sb_str(body, sb_done(&in, g->a));
    return both(g, close_loop(g, body, '{'), all);
}

// --- validating: unions ------------------------------------------------------

static Test fits_union(G *g, const Type *t)
{
    bool    rivals = false;
    int32_t always = 0; // branches that accept anything
    Test    any = no(), others = no();
    Sb      sum = sb_new(g->a);
    for (int32_t i = 0; i < t->un.n; i++) {
        Test b = fits(g, t->un.variants[i].type);
        any    = either(g, any, b);
        if (is_yes(b)) always++;
        else           others = either(g, others, b);
        sb_fmt(&sum, b.op == ATOM ? "%s%S" : "%s(%S)", i ? " + " : "", b.s);
        for (int32_t j = 0; j < i; j++) rivals |= ir_rivals(g->ir, t, i, j);
    }
    if (!rivals) return any;
    if (always) return always == 1 ? negate(g, others) : no();
    return TEST(g, COMPARE, "%S == 1", sb_done(&sum, g->a));
}

// --- validating: assertions --------------------------------------------------

// Whether evaluator e covers the member or element at hand.
static Test covers(G *g, const Eval *e)
{
    Test when = yes();
    if (e->need | e->deny)
        when = TEST(g, COMPARE, "(took & %S) == %S", hex(g->a, e->need | e->deny),
                    hex(g->a, e->need));
    switch (e->kind) {
    case E_ANY:      return when;
    case E_NAME:     return both(g, when, same(g, "k", e->s));
    case E_PATTERN:  return both(g, when, matches_key(g, e->s, "d->len"));
    case E_PREFIX:   return both(g, when, TEST(g, COMPARE, "i < %l", e->n));
    case E_CONTAINS: return both(g, when, fits(g, e->on));
    }
    return no();
}

// Members or elements nothing covers must satisfy a->on.
static Test covered(G *g, TypeId id, int32_t nth, const Assert *a)
{
    char open = a->kind == A_ITEMS ? '[' : '{';
    Test ok   = no();
    for (int32_t i = 0; i < a->n_evals; i++) ok = either(g, ok, covers(g, &a->evals[i]));
    ok = either(g, ok, fits(g, a->on));
    if (is_yes(ok)) return yes();

    Sb body = sb_new(g->a);
    if (a->n_conds) sb_cstr(&body, "    uint64_t took = 0;\n");
    for (int32_t i = 0; i < a->n_conds; i++)
        sb_fmt(&body, "    if (%S) took |= %S;\n", fits(g, a->conds[i]).s,
               hex(g->a, bit(i)));
    open_loop(g, &body, open);
    sb_fmt(&body, "        ok = %S;\n", wrap(g, ok.s, 13, "        "));
    Test done = close_loop(g, &body, open);

    Str fn = say(g, "schemac__%s%d_%d", open == '[' ? "items" : "props", (int)id, (int)nth);
    define(g, fn, sb_done(&body, g->a), done);
    return either(g, negate(g, opens(g, open == '[' ? TOK_ARR : TOK_OBJ)),
                  TEST(g, ATOM, "%S(d)", fn));
}

static Test holds(G *g, TypeId id, int32_t nth)
{
    const Assert *a = &ir_at(g->ir, id)->asserts[nth];
    switch (a->kind) {
    case A_NOT: return negate(g, fits(g, a->on));
    case A_ALL: return fits(g, a->on);
    case A_IF: {
        Test on = fits(g, a->on);
        return both(g, a->then ? either(g, negate(g, on), fits(g, a->then)) : yes(),
                    a->else_ ? either(g, on, fits(g, a->else_)) : yes());
    }
    case A_CONTAINS: {
        Str max = a->max < 0 ? S("UINT32_MAX") : say(g, "%l", a->max);
        return either(g, negate(g, opens(g, TOK_ARR)),
                      TEST(g, ATOM, "schemac__contains(d, %S, %l, %S)",
                           checks_fn(g, a->on), a->min, max));
    }
    case A_NAMES:
        if (is_yes(fits(g, a->on))) return yes();
        return either(g, negate(g, opens(g, TOK_OBJ)),
                      TEST(g, ATOM, "schemac__names_are(d, %S)", checks_fn(g, a->on)));
    case A_PROPS:
    case A_ITEMS: return covered(g, id, nth, a);
    }
    return no();
}

// --- validating: types -------------------------------------------------------

static Test fits_shape(G *g, const Type *t, Sb *body)
{
    switch (t->kind) {
    case T_BOOL:
        if (!t->boo.has_only) return opens(g, TOK_BOOL);
        return TEST(g, COMPARE, "*d->p == '%c'", t->boo.only ? 't' : 'f');
    case T_NULL:   return opens(g, TOK_NULL);
    case T_INT:
    case T_NUM:    return fits_number(g, t);
    case T_STR:
    case T_BYTES:  return fits_string(g, t);
    case T_ENUM:   return fits_enum(g, t, body);
    case T_RAW:    return fits_raw(g, t);
    case T_ARRAY:  return fits_array(g, t);
    case T_TUPLE:  return fits_tuple(g, t, body);
    case T_MAP:    return fits_map(g, t, body);
    case T_STRUCT: return fits_struct(g, t, body);
    case T_UNION:  return fits_union(g, t);
    }
    return no();
}

// Whether the value at the cursor satisfies type id. Every cycle comes back to a type
// still open, so it is enough to remember what those say about each container.
static Test fits(G *g, TypeId id)
{
    Known *k = &g->of[id];
    if (k->state == INLINE) return k->test;
    if (k->state == NEW) {
        const Type *t = ir_at(g->ir, id);
        k->state = OPENED;
        k->fn    = name_of(g, "fits", id);
        Sb   b   = sb_new(g->a);
        Test all = fits_shape(g, t, &b);
        for (int32_t i = 0; i < t->n_asserts; i++) all = both(g, all, holds(g, id, i));
        Str body = sb_done(&b, g->a);
        if (!k->loops && !body.n && all.s.n <= LONG) {
            k->state = INLINE;
            k->test  = all;
            return all;
        }
        if (k->loops) g->looped[g->n_looped++] = id;
        define(g, k->loops ? name_of(g, "shape", id) : k->fn, body, all);
        k->state = CALLED;
    }
    k->loops |= k->state == OPENED;
    return TEST(g, ATOM, "%S(d)", k->fn);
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
static Str checks_fn(G *g, TypeId id)
{
    Test   t = fits(g, id);
    Known *k = &g->of[id];
    if (k->state == INLINE && !k->written) {
        define(g, k->fn, is_yes(t) || is_no(t) ? S("    (void)d;\n") : (Str){0}, t);
        k->written = true;
    }
    return k->fn;
}

// As checks_fn, but an integer must also fit its C type.
static Str checks_held(G *g, TypeId id)
{
    Type   t = *ir_at(g->ir, id);
    Known *k = &g->of[id];
    if (t.kind != T_INT) return checks_fn(g, id);
    Wide min = num_reader[t.num.repr].min, max = num_reader[t.num.repr].max;
    if (t.num.lo >= min && t.num.hi <= max) return checks_fn(g, id);
    if (t.num.lo < min) t.num.lo = min;
    if (t.num.hi > max) t.num.hi = max;
    Str  fn  = name_of(g, "held", id);
    Test all = fits_number(g, &t);
    if (!k->held) define(g, fn, (Str){0}, t.n_asserts ? both(g, all, fits(g, id)) : all);
    k->held = true;
    return fn;
}

// Of a raw value, only what its kind and its allowed values leave to check.
static Str checks_raw_unfit(G *g, TypeId id)
{
    const Type *t   = ir_at(g->ir, id);
    Test        any = no();
    for (int32_t k = 0; k < N_KINDS; k++)
        if (t->raw.as[k])
            any = either(g, any, both(g, opens(g, 1u << k), negate(g, fits(g, t->raw.as[k]))));
    return any.s;
}

static void emit_checks(G *g)
{
    for (int32_t i = 0; i < g->n_looped; i++)
        put(g, "static bool %S(struct Schemac__Dec *d);\n", g->of[g->looped[i]].fn);
    if (g->n_looped) put(g, "\n");
    sb_str(&g->b, sb_done(&g->tests, g->a));
    for (int32_t i = 0; i < g->n_looped; i++)
        put(g, "static bool %S(struct Schemac__Dec *d)\n{\n"
               "    return schemac__once(d, %d, %d, %S);\n}\n\n", g->of[g->looped[i]].fn,
            (int)i, (int)g->n_looped, name_of(g, "shape", g->looped[i]));
}

enum { FEW = 3 }; // uses past which a runtime function is worth its definition

// --- decoding ----------------------------------------------------------------
//
// Emit one decoder per named type; decode unnamed types inline.

static void decode_into(G *g, TypeId id, Str lv, bool fresh);
static void decode_member(G *g, TypeId id, bool boxed, Str lv,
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

// What to write before a member of lv: p-> for a "(*p)" lvalue, or lv.
static Str dot(const G *g, Str lv)
{
    Str p = deref(lv);
    return p.n ? say(g, "%S->", p) : say(g, "%S.", lv);
}

// The index of a new loop, inside those already open.
static Str loop_index(const G *g)
{
    return g->loops ? say(g, "i%d", (int)g->loops) : S("i");
}

static Str dec_fn(G *g, TypeId id)
{
    Type *t = ir_at(g->ir, id);
    return say(g, "schemac__dec_%S", bare_name(g, t->fn));
}

static Str addr(G *g, Str lv)
{
    Str p = deref(lv);
    return p.n ? p : say(g, "&%S", lv);
}

// Fail at `at` unless validation is off or `bad` is false.
static void check(G *g, Str bad, Str at, const char *err)
{
    bool any = false; // of several tests
    for (ptrdiff_t i = 0; i + 1 < bad.n; i++)
        any |= bad.p[i] == '|' && bad.p[i + 1] == '|';
    put(g, "if (SCHEMAC_VALIDATE && %s%S%s)\n    SCHEMAC__FAIL(%S, SCHEMAC_ERR_%s);\n",
        any ? "(" : "", bad, any ? ")" : "", at, err);
}

// --- decoding: scalars -------------------------------------------------------

// Keep the string s, whose text lies in the input, NUL-terminated.
static void store_text(G *g, const Type *t, Str lv, Str s)
{
    if (t->kind == T_BYTES && t->cap)
        put(g, "%S.n = schemac__bytes_into(d, %S, %S.v, sizeof %S.v);\n", lv, s, lv, lv);
    else if (t->kind == T_BYTES)
        put(g, "%S = schemac__b64(d, %S);\n", lv, s);
    else if (t->cap)
        put(g, "schemac__str_into(d, %S, %S, sizeof %S);\n", s, lv, lv);
    else
        put(g, "%S = %S;\n", lv, s);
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

static void check_int(G *g, const Type *t, Str v)
{
    Wide min = num_reader[t->num.repr].min, max = num_reader[t->num.repr].max;
    Wide lo = t->num.lo, hi = t->num.hi, step = t->num.step;
    Sb   c  = sb_new(g->a);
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
    if (c.len) check(g, sb_done(&c, g->a), S("d->p"), "RANGE");

    if (!t->num.n_allowed) return;
    c = sb_new(g->a);
    for (int32_t i = 0; i < t->num.n_ints; i++) {
        if (t->num.ints[i] < min || t->num.ints[i] > max) continue;
        sb_fmt(&c, "%s%S != ", c.len ? " && " : "", v);
        emit_int(&c, t->num.ints[i]);
    }
    check(g, c.len ? sb_done(&c, g->a) : S("true"), S("d->p"), "ENUM");
}

// Check the original text of a value, before in-place unescaping.
static void hold(G *g, Str key, Str unfit)
{
    if (key.p) put(g, "if (SCHEMAC_VALIDATE && %S(k, d->len)) {\n"
                      "    uint32_t len = d->len;\n", key);
    else       put(g, "if (SCHEMAC_VALIDATE) {\n");
    put(g, "    schemac__vet(d);\n"
           "    if (%S)\n"
           "        SCHEMAC__FAIL(d->p, SCHEMAC_ERR_SCHEMA);\n", unfit);
    put(g, key.p ? "    d->len = len;\n}\n" : "}\n");
}

static void decode_scalar(G *g, TypeId id, Str lv)
{
    Type *t = ir_at(g->ir, id);
    switch (t->kind) {
    case T_BOOL:
        put(g, "%S = schemac__bool(d);\n", lv);
        return;
    case T_INT:
        put(g, "%S = schemac__%s;\n", lv, num_reader[t->num.repr].call);
        check_int(g, t, lv);
        return;
    case T_NUM: {
        // Bounds apply to a float before it is rounded, and multipleOf to the text.
        bool wide = t->num.repr == NUM_F32 && num_checked(t);
        Str  out  = lv;
        if (wide) lv = S("real");
        if (t->num.mult)
            put(g, "schemac__ws(d);\nconst char *text = d->p;\n");
        put(g, "%s%S = %sschemac__%s;\n", wide ? "double " : "", lv,
            t->num.repr == NUM_F32 && !wide ? "(float)" : "", num_reader[t->num.repr].call);

        Sb c = sb_new(g->a);
        if (t->num.has_min)  also(g, &c, " || ", "%S < %f", lv, t->num.min);
        if (t->num.has_max)  also(g, &c, " || ", "%S > %f", lv, t->num.max);
        if (t->num.has_emin) also(g, &c, " || ", "%S <= %f", lv, t->num.emin);
        if (t->num.has_emax) also(g, &c, " || ", "%S >= %f", lv, t->num.emax);
        if (t->num.mult)
            also(g, &c, " || ", "!schemac__multiple_of(text, d->p, %l, %d)",
                 (int64_t)t->num.mult, (int)t->num.mult_exp);
        if (c.len) check(g, sb_done(&c, g->a), S("d->p"), "RANGE");

        if (t->num.n_allowed) {
            c = sb_new(g->a);
            for (int32_t i = 0; i < t->num.n_allowed; i++)
                also(g, &c, " && ", "%S != %f", lv, t->num.allowed[i]);
            check(g, sb_done(&c, g->a), S("d->p"), "ENUM");
        }
        if (wide) put(g, "%S = (float)real;\n", out);
        return;
    }
    case T_STR:
    case T_BYTES: {
        // A capacity counts bytes, so one no larger than the maximum leaves that
        // nothing to reject. Base64 has its bounds applied before it is decoded.
        bool text = t->kind == T_STR;
        bool max  = t->str.has_max_len && !(text && t->cap && t->cap <= t->str.max_len);
        if (t->str.min_len <= 0 && !max && !t->str.pattern.n) {
            store_text(g, t, lv, say(g, "schemac__str(d)"));
            return;
        }
        put(g, "{\n");
        g->in++;
        put(g, "char *s = schemac__str(d);\n");
        Sb c = sb_new(g->a);
        if (t->str.min_len > 0) also(g, &c, "", "d->len < %l", t->str.min_len);
        // Byte count bounds code point count.
        if (t->str.min_len > 0 && text)
            also(g, &c, " || ", "schemac__cp_count(d, s, %l) < %l", t->str.min_len,
                 t->str.min_len);
        if (max)
            also(g, &c, " || ",
                 text ? "(d->len > %l && schemac__cp_count(d, s, %l) > %l)" : "d->len > %l",
                 t->str.max_len, t->str.max_len + 1, t->str.max_len);
        if (c.len) check(g, sb_done(&c, g->a), S("s"), "RANGE");
        if (t->str.pattern.n)
            check(g, say(g, "!%S(s, d->len)", matcher_of(g, t->str.pattern)), S("s"),
                  "PATTERN");
        store_text(g, t, lv, S("s"));
        g->in--;
        put(g, "}\n");
        return;
    }
    case T_RAW:
        if (raw_checked(t)) hold(g, (Str){0}, checks_raw_unfit(g, id));
        put(g, "%S = schemac__raw(d);\n", lv);
        if (t->raw.n_allowed) {
            Sb c = sb_new(g->a);
            for (int32_t i = 0; i < t->raw.n_allowed; i++)
                also(g, &c, " && ", "!schemac__json_eq(%S.p, %S.n, \"%Q\", %d)", lv, lv,
                     t->raw.allowed[i], (int)t->raw.allowed[i].n);
            check(g, sb_done(&c, g->a), S("d->p"), "ENUM");
        }
        if (t->raw.kinds) {
            static const char *const first[N_KINDS] = {
                [K_OBJ] = "{", [K_ARR]  = "[",  [K_STR]  = "\\\"", [K_NUM] = "-0123456789",
                [K_BOOL] = "tf", [K_NULL] = "n",
            };
            put(g, "schemac__raw_opens(%S, \"", lv);
            for (int32_t k = 0; k < N_KINDS; k++)
                if (t->raw.kinds & (1u << k)) put(g, first[k]);
            put(g, "\");\n");
        }
        return;
    default:
        die("not a scalar");
    }
}

// Whether the string s, just read, is one of vs.
static void spells(G *g, const char *s, const Str *vs, int32_t n)
{
    for (int32_t i = 0; i < n; i++) {
        if (i) put(g, " ||\n    ");
        put(g, "schemac__same(d, %s, \"%Q\")", s, vs[i]);
    }
}

static void decode_enum(G *g, TypeId id, Str lv)
{
    Type *t = ir_at(g->ir, id);
    Str   p = deref(lv);
    if (p.n) lv = say(g, "*%S", p);

    put(g, "char *s = schemac__str(d);\n");

    for (int32_t i = 0; i < t->en.n; i++) {
        put(g, "%sif (", i ? "else " : "");
        spells(g, "s", &t->en.values[i], 1);
        put(g, ")\n    %S = %S;\n", lv, enumerator(g, t, i));
    }
    put(g, "else\n    SCHEMAC__FAIL(s, SCHEMAC_ERR_ENUM);\n");
}

// --- decoding: containers ----------------------------------------------------

// Hold the count n to the schema's bounds, hi < 0 for none, less what the
// capacity has checked.
static void check_bounds(G *g, Str n, int64_t lo, int64_t hi, int64_t cap)
{
    if (cap && hi == cap) hi = -1;
    if (lo <= 0 && hi < 0) return;
    Sb c = sb_new(g->a);
    if (lo == hi) {
        sb_fmt(&c, "%S != %l", n, lo);
    } else if (hi >= 0 && lo > hi) {
        sb_cstr(&c, "true");
    } else {
        if (lo > 0)            sb_fmt(&c, "%S < %l", n, lo);
        if (lo > 0 && hi >= 0) sb_cstr(&c, " || ");
        if (hi >= 0)           sb_fmt(&c, "%S > %l", n, hi);
    }
    check(g, sb_done(&c, g->a), S("d->p"), "RANGE");
}

// Whether decoding a value may allocate from the data arena.
static bool allocates(G *g, TypeId id)
{
    Type *t = ir_at(g->ir, id);
    if (t->in_cycle) return true;
    switch (t->kind) {
    case T_STR: case T_BYTES: case T_ENUM:
        return g->keeps;
    case T_ARRAY:
        return (!t->cap && ir_stores(g->ir, t->arr.elem)) || t->boxed ||
               allocates(g, t->arr.elem);
    case T_MAP:
        return !t->cap || t->boxed || g->keeps || allocates(g, t->map.val);
    case T_TUPLE:
        for (int32_t i = 0; i < t->tup.n; i++)
            if (t->tup.fields[i].boxed || allocates(g, t->tup.fields[i].type)) return true;
        return t->tup.rest != NO_TYPE &&
               (ir_stores(g->ir, t->tup.rest) || allocates(g, t->tup.rest));
    case T_STRUCT: // with bags, their arena is also where keys are unescaped
        for (int32_t i = 0; i < t->st.n; i++) {
            Field *f = &t->st.fields[i];
            if (!f->discard && (f->boxed || allocates(g, f->type))) return true;
        }
        return g->keeps || g->bags;
    case T_UNION:
        for (int32_t i = 0; i < t->un.n; i++)
            if (t->un.variants[i].boxed || allocates(g, t->un.variants[i].type)) return true;
        return g->keeps || g->bags;
    default:
        return false;
    }
}

// Whether to count a container's elements before decoding them. Those stored in
// place, and those nothing else is allocated between, need no count.
static bool counted(G *g, const Type *t)
{
    if (t->cap) return false;
    switch (t->kind) {
    case T_ARRAY: return t->boxed || (ir_stores(g->ir, t->arr.elem) &&
                                      allocates(g, t->arr.elem));
    case T_MAP:   return t->boxed || g->keeps || allocates(g, t->map.val);
    case T_TUPLE: return t->tup.rest != NO_TYPE && ir_stores(g->ir, t->tup.rest) &&
                         allocates(g, t->tup.rest);
    default:      return false;
    }
}

static bool is_object(const Variant *v) { return v->tokens == TOK_OBJ; }

static int32_t object_branches(const Type *t)
{
    int32_t n = 0;
    for (int32_t i = 0; i < t->un.n; i++) n += is_object(&t->un.variants[i]);
    return n;
}

// Whether decoding a value reads what is inside it ahead of time.
static bool scans(G *g, const Type *t)
{
    switch (t->kind) {
    case T_ARRAY:  return counted(g, t) || t->arr.unique;
    case T_TUPLE:  return counted(g, t) || t->tup.unique;
    case T_MAP:    return counted(g, t);
    case T_STRUCT: return t->st.keep_raw || t->st.n_routes || t->st.extra != NO_TYPE;
    case T_UNION:  return object_branches(t) > 1 || t->un.disc == DISC_RANK;
    default:       return false;
    }
}

// Limit recursion as deep as the input goes, unless something here has scanned it.
static void depth_open(G *g, const Type *t)
{
    if (t->in_cycle && !scans(g, t))
        put(g, "if (d->depth++ == SCHEMAC_MAX_DEPTH) SCHEMAC__FAIL(d->p, SCHEMAC_ERR_DEPTH);\n");
}

static void depth_close(G *g, const Type *t)
{
    if (t->in_cycle && !scans(g, t)) put(g, "d->depth--;\n");
}

// Compare the raw elements, before any of them is unescaped.
static void check_unique(G *g, bool unique)
{
    if (unique)
        check(g, say(g, "!schemac__unique_items(d)"), S("d->p"), "DUPLICATE");
}

// The test for element i. A count holds even trusted input to the room there is.
static Str more(G *g, const Type *t, Str i, char close)
{
    return say(g, counted(g, t) ? "schemac__more_of(d, %S, n, '%c')"
                                : "schemac__more(d, %S, '%c')", i, close);
}

// Make room in the slice v for element i. A capacity holds even trusted input to it.
static void make_room(G *g, const Type *t, Str v, Str i)
{
    if (t->cap)
        put(g, "if (%S == %l) SCHEMAC__FAIL(d->p, SCHEMAC_ERR_RANGE);\n", i, t->cap);
    else if (!counted(g, t))
        put(g, "%S = SCHEMAC__PUSH(d->data, %S, %S);\n", v, v, i);
}

static void decode_array(G *g, TypeId id, Str lv)
{
    Type *t    = ir_at(g->ir, id);
    Str   m    = dot(g, lv), i = loop_index(g);
    Str   v    = is_c_array(t) ? lv : say(g, "%Sv", m);
    bool  many = counted(g, t), stores = ir_stores(g->ir, t->arr.elem);

    if (many) {
        put(g, "uint32_t n = schemac__count(d), %S = 0;\n", i);
        check_bounds(g, S("n"), t->arr.min_items, t->arr.max_items, 0);
    }
    check_unique(g, t->arr.unique);
    depth_open(g, t);
    // Allocate even empty arrays to distinguish [] from absence.
    if (!t->cap && stores) {
        Type *e = ir_at(g->ir, t->arr.elem);
        put(g, "%S = SCHEMAC__NEW(d->data, ", v);
        if (is_c_array(e)) put(g, "__typeof__(*%S)", v);
        else               emit_ref(g, t->arr.elem);
        put(g, many ? ", n);\n" : ", 0);\n");
    }
    if (t->exact) {
        put(g, "for (uint32_t %S = 0; %S < %l; %S++) {\n", i, i, t->cap, i);
        put(g, "    if (!schemac__more(d, %S, ']'))\n"
               "        SCHEMAC__FAIL(d->p, SCHEMAC_ERR_RANGE);\n", i);
    } else {
        if (!many) put(g, "uint32_t %S = 0;\n", i);
        put(g, "for (; %S; %S++) {\n", more(g, t, i, ']'), i);
    }
    g->in++;
    g->loops++;
    if (!t->exact && (t->cap || stores)) make_room(g, t, v, i);
    decode_member(g, t->arr.elem, t->boxed, say(g, "%S[%S]", v, i), true);
    g->loops--;
    g->in--;
    put(g, "}\n");
    depth_close(g, t);
    if (t->exact) {
        put(g, "if (schemac__more(d, %l, ']'))\n"
               "    SCHEMAC__FAIL(d->p, SCHEMAC_ERR_RANGE);\n", t->cap);
        return;
    }
    if (!many) check_bounds(g, i, t->arr.min_items, t->arr.max_items, t->cap);
    put(g, "%Sn = %S;\n", m, i);
}

// Decode prefixItems positionally and remaining items into the permitted tail.
static void decode_tuple(G *g, TypeId id, Str lv)
{
    Type *t    = ir_at(g->ir, id);
    Str   m    = dot(g, lv);
    Str   p    = deref(lv), i = loop_index(g);

    bool    rest = t->tup.rest != NO_TYPE, brief = is_short(t), many = counted(g, t);
    int32_t must = t->tup.min_items < t->tup.n ? (int32_t)t->tup.min_items : t->tup.n;
    int64_t lo   = t->tup.min_items > t->tup.n ? t->tup.min_items : 0;
    int64_t hi   = t->tup.has_max_items ? t->tup.max_items : -1;
    if (must < 0) must = 0;
    if (t->tup.closed && hi >= t->tup.n) hi = -1;

    if (brief) put(g, "memset(%S, 0, sizeof *%S);\n", p, p);
    if (many) put(g, "uint32_t n = schemac__count(d);\n");
    check_unique(g, t->tup.unique);
    depth_open(g, t);

    for (int32_t j = 0; j < must; j++) {
        Field *f = &t->tup.fields[j];
        put(g, "if (!schemac__more(d, %d, ']'))\n"
               "    SCHEMAC__FAIL(d->p, SCHEMAC_ERR_%s);\n", (int)j,
            brief ? "RANGE" : "MISSING");
        decode_member(g, f->type, f->boxed, say(g, "%S%S", m, f->cname), false);
    }
    // i counts the elements, and stops short of n where the tuple does.
    if (brief || !t->tup.closed || lo || hi >= 0)
        put(g, "uint32_t %S = %d;\n", i, (int)must);
    for (int32_t j = must; j < t->tup.n; j++) {
        Field *f = &t->tup.fields[j];
        if (j == must) put(g, "if (");
        else           put(g, "if (%S == %d && ", i, (int)j);
        put(g, "schemac__more(d, %d, ']')) {\n", (int)j);
        g->in++;
        g->loops++;
        decode_member(g, f->type, f->boxed, say(g, "%S%S", m, f->cname), true);
        g->loops--;
        g->in--;
        put(g, "    %S++;\n}\n", i);
    }

    Str full = !brief ? S("") : say(g, "%S >= %d && ", i, (int)t->tup.n);
    if (t->tup.closed) {
        put(g, "if (%Sschemac__more(d, %d, ']'))\n"
               "    SCHEMAC__FAIL(d->p, SCHEMAC_ERR_RANGE);\n", full, (int)t->tup.n);
    } else {
        Str  v      = say(g, "%Srest.v", m);
        bool stores = rest && ir_stores(g->ir, t->tup.rest);
        if (stores)
            put(g, "%S = SCHEMAC__NEW(d->data, __typeof__(*%S), ", v, v);
        if (many) put(g, "n > %d ? n - %d : 0);\n", (int)t->tup.n, (int)t->tup.n);
        else if (stores) put(g, "0);\n");
        put(g, "for (; %S%S; %S++) {\n", full, more(g, t, i, ']'), i);
        if (rest) {
            Str at = say(g, "%S - %d", i, (int)t->tup.n);
            g->in++;
            g->loops++;
            if (stores) make_room(g, t, v, at);
            decode_into(g, t->tup.rest, say(g, "%S[%S]", v, at), true);
            g->loops--;
            g->in--;
        } else { // with no items, anything may follow
            put(g, "    schemac__skip(d);\n");
        }
        put(g, "}\n");
        if (rest)
            put(g, brief ? "%Srest.n = %S > %d ? %S - %d : 0;\n" : "%Srest.n = %S - %d;\n",
                m, i, (int)t->tup.n, i, (int)t->tup.n);
    }
    check_bounds(g, i, lo, hi, 0);
    if (brief && t->tup.closed)
        put(g, "%Sn = %S;\n", m, i);
    else if (brief)
        put(g, "%Sn = %S < %d ? %S : %d;\n", m, i, (int)t->tup.n, i, (int)t->tup.n);
    depth_close(g, t);
}

// Open maps skip unmatched keys, so count only matches.
static void decode_map(G *g, TypeId id, Str lv)
{
    Type *t     = ir_at(g->ir, id);
    Str   m     = dot(g, lv);
    Str   v     = say(g, "%Sv", m);
    bool  sieve = t->map.key.n && !t->map.closed, many = counted(g, t);
    Str   i     = loop_index(g);
    Str   to    = sieve ? say(g, "%Sn", m) : i;
    Str   at    = say(g, "%S[%S]", v, to);

    if (many) {
        put(g, "uint32_t n = schemac__count(d), %S = 0;\n", i);
        check_bounds(g, S("n"), t->map.min_props, t->map.max_props, 0);
    }
    depth_open(g, t);
    if (sieve) put(g, "%S = 0;\n", to);
    if (!t->cap)
        put(g, "%S = SCHEMAC__NEW(d->data, __typeof__(*%S), %s);\n", v, v, many ? "n" : "0");
    if (!many) put(g, "uint32_t %S = 0;\n", i);
    put(g, "for (; %S; %S++) {\n", more(g, t, i, '}'), i);
    g->in++;
    if (!t->map.key.n) {
        make_room(g, t, v, to);
        put(g, "%S.k = schemac__str(d);\n", at);
    } else {
        Str re = matcher_of(g, t->map.key);
        put(g, "char *k = schemac__str(d);\n");
        if (sieve)
            put(g, "if (!%S(k, d->len)) {\n"
                   "    schemac__ws(d);\n"
                   "    schemac__byte(d, ':');\n"
                   "    schemac__skip(d);\n"
                   "    continue;\n"
                   "}\n", re);
        else
            check(g, say(g, "!%S(k, d->len)", re), S("k"), "UNKNOWN");
        make_room(g, t, v, to);
        put(g, "%S.k = k;\n", at);
    }
    put(g, "schemac__ws(d);\nschemac__byte(d, ':');\n");
    g->loops++;
    decode_member(g, t->map.val, t->boxed, say(g, "%S.v", at), true);
    g->loops--;
    if (sieve) put(g, "%S++;\n", to);
    g->in--;
    put(g, "}\n");
    depth_close(g, t);
    if (!many)
        check_bounds(g, i, t->map.min_props, t->map.max_props, sieve ? 0 : t->cap);
    if (!sieve) put(g, "%Sn = %S;\n", m, i);
}

// --- decoding: objects -------------------------------------------------------

static bool any_required(const Type *t)
{
    for (int32_t i = 0; i < t->st.n; i++)
        if (t->st.fields[i].required) return true;
    return false;
}

// A bit for each declared member, in one variable or in an array of them, then for each
// other name watched.
static int32_t seen_words(const Type *t) { return (t->st.n + 63) / 64; }

static Str seen_word(Arena *a, const Type *t, int32_t word)
{
    if (word == seen_words(t)) return S("dep_seen");
    return t->st.n <= 64 ? S("seen") : str_fmt(a, "seen[%d]", word);
}

static int32_t seen_bit(const Type *t, const Str *watching, Str name)
{
    int32_t at = field_index(t, name), k = 0;
    if (at >= 0) return at;
    while (!str_eq(watching[k], name)) k++;
    return 64 * seen_words(t) + k;
}

// C for: some member of this word of want was not seen
static Str lacks(Arena *a, const Type *t, int32_t word, uint64_t want)
{
    Str mask = hex(a, want);
    return str_fmt(a, "(%S & %S) != %S", seen_word(a, t, word), mask, mask);
}

// Check every matching pattern before decoding overwrites the value.
static void decode_held(G *g, const Type *t, int32_t from, Str name)
{
    for (int32_t j = from; j < t->st.n_routes; j++) {
        Route *r = &t->st.routes[j];
        if (!route_held(g->ir, g->a, t, j)) continue;
        if (name.p && !rx_matches(g->a, r->pattern, name)) continue;
        hold(g, name.p ? (Str){0} : matcher_of(g, r->pattern),
             negate(g, fits(g, r->type)).s);
    }
}

static void skip_checked(G *g, const Field *f)
{
    if (!ir_accepts_any(g->ir, f->type)) {
        Str unfit = negate(g, fits(g, f->type)).s;
        hold(g, (Str){0}, f->nullable ? say(g, "*d->p != 'n' && %S", unfit) : unfit);
    }
    put(g, "schemac__skip(d);\n");
}

// Decode member j if the key is its name, and otherwise go on with what follows.
static void key_arm(G *g, Type *t, Str m, int32_t j)
{
    Field *f    = &t->st.fields[j];
    Str    seen = seen_word(g->a, t, j / 64);
    Sb     out  = g->b;
    g->b = sb_new(g->a);
    g->in++;
    decode_held(g, t, 0, f->json);

    Str target = say(g, "%S%S", m, f->cname);
    if (f->discard) {
        skip_checked(g, f);
    } else if (f->nullable) {
        // Required nullable fields need a null bit to distinguish null from
        // zero.
        put(g, "%Sis_null.%S = schemac__is_null(d);\n", m, f->cname);
        put(g, "if (!%Sis_null.%S) {\n", m, f->cname);
        g->in++;
        decode_member(g, f->type, f->boxed, target, true);
        g->in--;
        put(g, "}\n");
    } else {
        decode_member(g, f->type, f->boxed, target, true);
    }
    if (wants_has(g->ir, f)) put(g, "%Shas.%S = true;\n", m, f->cname);
    g->in--;
    Str body = sb_done(&g->b, g->a);
    g->b = out;

    bool one = memchr(body.p, '\n', (size_t)body.n) == body.p + body.n - 1;
    put(g, "%sif (schemac__is(d, k, \"%Q\", &%S, %d))%s\n", j ? " " : "", f->json, seen,
        j % 64, one ? "" : " {");
    sb_str(&g->b, body);
    put(g, one ? "else" : "} else");
}

static void bag_new(G *g, Str m, Str bag)
{
    put(g, "%S%S.v = SCHEMAC__NEW(d->data, __typeof__(*%S%S.v), schemac__count(d));\n", m,
        bag, m, bag);
}

// Union probes need the original input, so copy retained keys.
static void bag_put(G *g, TypeId type, Str m, Str bag, bool fresh)
{
    Str at = say(g, "%S%S.v[%S%S.n]", m, bag, m, bag);
    put(g, "%S.k = schemac__key_cstr(d, k);\n", at);
    decode_into(g, type, say(g, "%S.v", at), fresh);
    put(g, "%S%S.n++;\n", m, bag);
}

static void apply_default(G *g, const Field *f, Str m)
{
    Type *t    = ir_at(g->ir, f->type);
    Str   json = f->default_json, s = f->default_str;
    if (json.p[0] == 'n') {
        put(g, "%Sis_null.%S = true;\n", m, f->cname);
        return;
    }
    if (!ir_stores(g->ir, f->type)) return;

    if (t->cap) {
        put(g, "memcpy(%S%S, \"%Q\", %d);\n", m, f->cname, s, (int)s.n + 1);
        return;
    }
    put(g, "%S%S = ", m, f->cname);
    switch (t->kind) {
    case T_STR:
        put(g, "\"%Q\"", s);
        break;
    case T_ENUM: {
        int32_t i = 0;
        while (!str_eq(t->en.values[i], s)) i++;
        put(g, "%S", enumerator(g, t, i));
        break;
    }
    case T_INT:
        if (str_eq(json, S("-9223372036854775808"))) { // C has no negative literals
            put(g, "INT64_MIN");
            break;
        }
        sb_str(&g->b, json);
        if (strtoull(json.p, nullptr, 10) > INT64_MAX && json.p[0] != '-')
            put(g, "u");
        break;
    case T_NUM: {
        bool point = false;
        for (ptrdiff_t i = 0; i < json.n; i++)
            point |= json.p[i] == '.' || json.p[i] == 'e' || json.p[i] == 'E';
        put(g, "%S%s%s", json, point ? "" : ".0", t->num.repr == NUM_F32 ? "f" : "");
        break;
    }
    default:
        sb_str(&g->b, json);
    }
    put(g, ";\n");
}

static void decode_struct_body(G *g, TypeId id, Str lv)
{
    Type   *t     = ir_at(g->ir, id);
    Str     m     = dot(g, lv);
    Str     p     = deref(lv);

    // Arena memory is uninitialized and absent fields are never written.
    if (p.n)       put(g, "memset(%S, 0, sizeof *%S);\n", p, p);
    else if (lv.n) put(g, "memset(&%S, 0, sizeof %S);\n", lv, lv);

    for (int32_t i = 0; i < t->st.n; i++)
        if (t->st.fields[i].apply_default) apply_default(g, &t->st.fields[i], m);

    if (t->st.keep_raw)
        put(g, "%Sraw = schemac__keep(d);\n", m);

    // The input's member count bounds every bag.
    for (int32_t i = 0; i < t->st.n_routes; i++) bag_new(g, m, t->st.routes[i].cname);
    if (t->st.extra != NO_TYPE) bag_new(g, m, S("extra"));
    depth_open(g, t);
    // Track each declared member for both presence and duplicate detection.
    int32_t words = seen_words(t);
    if (words)
        put(g, words > 1 ? "uint64_t seen[%d] = {0};\n" : "uint64_t seen = 0;\n", words);
    Str    *dep_names   = NULL;
    int32_t n_dep_names = watched(g->a, t, &dep_names);
    if (n_dep_names) put(g, "uint64_t dep_seen = 0;\n");
    if (t->st.has_min_props || t->st.has_max_props)
        put(g, "uint32_t n_props = 0;\n");
    // Save the enclosing object for union choosers.
    if (g->hooked[id]) {
        put(g, "const char *outer = d->obj;\n");
        put(g, "schemac__ws(d);\nd->obj = d->p;\n");
        put(g, "d->keep_depth += SCHEMAC__HOOK;\n");
    }
    put(g, "for (char *k = schemac__first_key(d); k; k = schemac__next_key(d)) {\n");
    if (t->st.has_min_props || t->st.has_max_props)
        put(g, "    n_props++;\n");
    for (int32_t i = 0; i < n_dep_names; i++)
        put(g, "    if (SCHEMAC_VALIDATE && d->len == %d && memcmp(k, \"%Q\", %d) == 0)\n"
               "        dep_seen |= %S;\n", (int)dep_names[i].n, dep_names[i],
            (int)dep_names[i].n, hex(g->a, bit(i)));
    bool one = !t->st.n_routes && t->st.extra == NO_TYPE && !t->st.closed;
    g->in++;
    if (t->st.n) {
        for (int32_t i = 0; i < t->st.n; i++) key_arm(g, t, m, i);
        put(g, one ? "\n" : " {\n");
        g->in++;
    }

    // Store in the first matching pattern bag, then fall back to
    // additionalProperties. Routing also runs on trusted input.
    for (int32_t i = 0; i < t->st.n_routes; i++) {
        Route *r = &t->st.routes[i];
        put(g, "%sif (%S(k, d->len)) {\n", i ? "} else " : "", matcher_of(g, r->pattern));
        g->in++;
        decode_held(g, t, i + 1, (Str){0});
        bag_put(g, r->type, m, r->cname, true);
        g->in--;
    }
    if (t->st.n_routes) {
        put(g, "} else {\n");
        g->in++;
    }
    if (t->st.extra != NO_TYPE) {
        bag_put(g, t->st.extra, m, S("extra"), t->st.n_routes || !t->st.n);
    } else {
        put(g, t->st.closed ? "SCHEMAC__FAIL(k, SCHEMAC_ERR_UNKNOWN);\n"
                            : "schemac__skip(d);\n");
    }
    if (t->st.n_routes) {
        g->in--;
        put(g, "}\n");
    }
    if (t->st.n) {
        g->in--;
        if (!one) put(g, "}\n");
    }
    g->in--;

    put(g, "}\n");

    // Check required members at object close using the presence mask.
    if (any_required(t)) {
        uint64_t *want = New(g->a, uint64_t, words);
        put(g, "//");
        for (int32_t i = 0; i < t->st.n; i++) {
            if (!t->st.fields[i].required) continue;
            set_bit(want, i);
            put(g, " ");
            emit_comment(&g->b, t->st.fields[i].json);
        }
        put(g, "\n");
        for (int32_t w = 0; w < words; w++) {
            if (!want[w]) continue;
            if (g->needs > FEW)
                put(g, "schemac__need(d, %S, %S);\n", seen_word(g->a, t, w),
                    hex(g->a, want[w]));
            else
                check(g, lacks(g->a, t, w, want[w]), S("d->p"), "MISSING");
        }
    }
    if (t->st.has_min_props || t->st.has_max_props) {
        Sb c = sb_new(g->a);
        if (t->st.has_min_props) also(g, &c, "", "n_props < %l", t->st.min_props);
        if (t->st.has_max_props) also(g, &c, " || ", "n_props > %l", t->st.max_props);
        check(g, sb_done(&c, g->a), S("d->p"), "RANGE");
    }

    for (int32_t i = 0; i < t->st.n_deps; i++) {
        Dep *dep = &t->st.deps[i];
        if (!dep->n_need) continue; // a dependency on nothing constrains nothing

        int32_t   on   = seen_bit(t, dep_names, dep->on);
        uint64_t *want = New(g->a, uint64_t, words + 1);
        put(g, "// ");
        emit_comment(&g->b, dep->on);
        put(g, " needs");
        for (int32_t j = 0; j < dep->n_need; j++) {
            set_bit(want, seen_bit(t, dep_names, dep->need[j]));
            put(g, " ");
            emit_comment(&g->b, dep->need[j]);
        }
        put(g, "\n");
        put(g, "if (SCHEMAC_VALIDATE && %S & %S) {\n", seen_word(g->a, t, on / 64),
            hex(g->a, bit(on)));
        for (int32_t w = 0; w <= words; w++)
            if (want[w])
                put(g, "    if (%S) SCHEMAC__FAIL(d->p, SCHEMAC_ERR_MISSING);\n",
                    lacks(g->a, t, w, want[w]));
        put(g, "}\n");
    }

    // Required names no property declares, seen only as keys went by.
    if (t->st.n_need) {
        uint64_t want = 0;
        put(g, "//");
        for (int32_t i = 0; i < t->st.n_need; i++) {
            want |= bit(seen_bit(t, dep_names, t->st.need[i]));
            put(g, " ");
            emit_comment(&g->b, t->st.need[i]);
        }
        put(g, "\n");
        check(g, lacks(g->a, t, words, want), S("d->p"), "MISSING");
    }

    if (t->st.keep_raw) put(g, "schemac__keep_end(d);\n");
    if (g->hooked[id])
        put(g, "d->keep_depth -= SCHEMAC__HOOK;\nd->obj = outer;\n");
    depth_close(g, t);
}

// --- decoding: unions --------------------------------------------------------

// Emits the case labels for the tokens a branch can open with, filling lines.
static void token_cases(G *g, unsigned tk)
{
    Str       labels = openers(g->a, tk);
    ptrdiff_t start  = 4 * g->in, col = start;
    for (ptrdiff_t i = 0; i < labels.n; i++) {
        if (i && col + 10 > 80) {
            put(g, "\n");
            col = start;
        } else if (i) {
            put(g, " ");
            col++;
        }
        put(g, "case '%c':", labels.p[i]);
        col += 9;
    }
    put(g, "\n");
}

static void decode_rivals(G *g, const Type *t, int32_t i)
{
    Str any = {0};
    for (int32_t j = 0; j < t->un.n; j++) {
        if (!ir_rivals(g->ir, t, i, j)) continue;
        Str is = say(g, "%S(d)", checks_fn(g, t->un.variants[j].type));
        any    = any.n ? say(g, "%S || %S", any, is) : is;
    }
    if (any.n) hold(g, (Str){0}, any);
}

static void decode_branch(G *g, TypeId id, int32_t i, Str lv,
                          bool fresh)
{
    Type    *t = ir_at(g->ir, id);
    Variant *v = &t->un.variants[i];
    Str      m = dot(g, lv);

    decode_rivals(g, t, i);
    put(g, "%Skind = %S;\n", m, enumerator(g, t, i));
    decode_member(g, v->type, v->boxed, say(g, "%S%S", m, branch_name(g->a, v)), fresh);
}

static void key_tables(G *g, const Type *t)
{
    put(g, "static const char *const keys[] = {");
    for (int32_t k = 0; k < t->un.n_keys; k++)
        put(g, "%s\"%Q\"", k ? ", " : "", t->un.keys[k]);
    put(g, "};\nstatic const uint32_t lens[] = {");
    for (int32_t k = 0; k < t->un.n_keys; k++)
        put(g, "%s%d", k ? ", " : "", (int)t->un.keys[k].n);
    put(g, "};\n");
}

static void decode_object_branches(G *g, TypeId id, Str lv)
{
    Type *t = ir_at(g->ir, id);

    if (t->un.disc == DISC_TAG) {
        // Probe the shared member for a nested tag, then rewind.
        if (t->un.nest_key.n) {
            put(g, "const char *tag = NULL;\n{\n");
            put(g, "    struct Schemac__Mark here = schemac__mark(d);\n");
            put(g, "    if (schemac__enter(d, \"%Q\", %d))\n"
                   "        tag = schemac__peek_tag(d, \"%Q\", %d);\n"
                   "    else\n        d->len = UINT32_MAX;\n",
                t->un.nest_key, (int)t->un.nest_key.n, t->un.disc_prop,
                (int)t->un.disc_prop.n);
            put(g, "    schemac__release(d, here);\n}\n");
        } else {
            put(g, "const char *tag = schemac__peek_tag(d, \"%Q\", %d);\n", t->un.disc_prop,
                (int)t->un.disc_prop.n);
        }
        for (int32_t i = 0; i < t->un.n; i++) {
            Variant *v = &t->un.variants[i];
            if (!is_object(v) || v->n_disc == 0) continue;
            put(g, "if (");
            spells(g, "tag", v->disc_values, v->n_disc);
            put(g, ") {\n");
            g->in++;
            decode_branch(g, id, i, lv, true);
            g->in--;
            put(g, "    return;\n}\n");
        }
        put(g, "SCHEMAC__FAIL(d->p, SCHEMAC_ERR_AMBIGUOUS);\n");
        return;
    }

    // Required and refused keys are disjoint, so one mask tests both.
    key_tables(g, t);
    if (t->un.nest_key.n) {
        put(g, "uint64_t have = 0;\n{\n");
        put(g, "    struct Schemac__Mark here = schemac__mark(d);\n");
        put(g, "    if (schemac__enter(d, \"%Q\", %d))\n"
               "        have = schemac__peek_keys(d, keys, lens, %d);\n", t->un.nest_key,
            (int)t->un.nest_key.n, (int)t->un.n_keys);
        put(g, "    schemac__release(d, here);\n}\n");
    } else {
        put(g, "uint64_t have = schemac__peek_keys(d, keys, lens, %d);\n",
            (int)t->un.n_keys);
    }

    for (int32_t at = 0; at < object_branches(t); at++) {
        int32_t  i = t->un.order[at];
        Variant *v = &t->un.variants[i];
        put(g, "if ((have & %S) == %S) {\n", hex(g->a, v->need | v->deny),
            hex(g->a, v->need));
        g->in++;
        decode_branch(g, id, i, lv, true);
        g->in--;
        put(g, "    return;\n}\n");
    }
    put(g, "SCHEMAC__FAIL(d->p, SCHEMAC_ERR_AMBIGUOUS);\n");
}

static Str choose_hook(const G *g, const Type *t)
{
    return say(g, "SCHEMAC_CHOOSE_%S", to_screaming(g->a, bare_name(g, t->name)));
}

static void decode_ranked(G *g, TypeId id, Str lv)
{
    Type *t    = ir_at(g->ir, id);
    Str   hook = choose_hook(g, t);

    // Of those that declare equally much of a value, the first goes first.
    put(g, "static const struct Schemac__Branch of[] = {");
    ptrdiff_t col = WRAP;
    for (int32_t at = 0; at < t->un.n; at++) {
        int32_t        i = t->un.order[at];
        const Variant *v = &t->un.variants[i];
        Str row = say(g, " {%d, %S, %S, %S, %S},", (int)i + 1,
                      hex(g->a, v->need | v->of_tag | v->of_type), hex(g->a, v->deny),
                      hex(g->a, v->decl), v->doubt ? checks_held(g, v->type) : S("NULL"));
        if (col + row.n > WRAP) {
            put(g, "\n   ");
            col = 4 * g->in + 3;
        }
        sb_str(&g->b, row);
        col += row.n;
    }
    put(g, "\n};\n");

    // Keep the helper name in the generated comment. Runtime pruning depends on it.
    put(g, "#ifdef %S\n"
           "// %S(span, d) selects a branch from the raw value.\n"
           "// schemac_member(d, \"k\", 1) reads sibling k.\n"
           "struct Raw span = schemac__peek_raw(d);\n"
           "(void)span; (void)of;\n"
           "int pick = %S(span, d);\n#else\n", hook, hook, hook);
    if (t->un.n_keys) {
        key_tables(g, t);
        put(g, "uint64_t have = schemac__peek_keys(d, keys, lens, %d);\n",
            (int)t->un.n_keys);
    } else {
        put(g, "schemac__ws(d);\nuint64_t have = 0;\n");
    }
    if (t->un.disc_prop.n)
        put(g, "const char *tag = schemac__peek_tag(d, \"%Q\", %d);\n", t->un.disc_prop,
            (int)t->un.disc_prop.n);
    uint64_t done = 0;
    for (int32_t i = 0; i < t->un.n; i++) {
        const Variant *v = &t->un.variants[i];
        if (v->of_type & ~done)
            put(g, "if (%S) have |= %S;\n", opens(g, v->tokens).s, hex(g->a, v->of_type));
        if (v->of_tag & ~done) {
            put(g, "if (");
            spells(g, "tag", v->disc_values, v->n_disc);
            put(g, ") have |= %S;\n", hex(g->a, v->of_tag));
        }
        done |= v->of_type | v->of_tag;
    }
    put(g, "int pick = schemac__choose(d, of, %d, have);\n#endif\n", (int)t->un.n);

    put(g, "switch (pick) {\n");
    for (int32_t i = 0; i < t->un.n; i++) {
        put(g, "case %S:\n", enumerator(g, t, i));
        g->in++;
        decode_branch(g, id, i, lv, false);
        put(g, "break;\n");
        g->in--;
    }
    put(g, "default: SCHEMAC__FAIL(d->p, SCHEMAC_ERR_AMBIGUOUS);\n}\n");
}

// Unions are always named, so this is the whole body of their decoder.
static void decode_union(G *g, TypeId id, Str lv)
{
    Type *t = ir_at(g->ir, id);

    if (t->un.disc == DISC_RANK) {
        decode_ranked(g, id, lv);
        return;
    }

    put(g, "schemac__ws(d);\n");

    int32_t objs = object_branches(t), only = 0; // the last, which one alone settles
    for (int32_t i = 0; i < t->un.n; i++)
        if (is_object(&t->un.variants[i])) only = i;

    if (objs == t->un.n) {
        if (objs == 1) decode_branch(g, id, only, lv, true);
        else           decode_object_branches(g, id, lv);
        return;
    }

    put(g, "switch (*d->p) {\n");
    for (int32_t i = 0; i < t->un.n; i++) {
        Variant *v = &t->un.variants[i];
        if (is_object(v)) continue;
        token_cases(g, objs ? v->tokens & ~(unsigned)TOK_OBJ : v->tokens);
        g->in++;
        decode_branch(g, id, i, lv, false);
        put(g, "break;\n");
        g->in--;
    }
    put(g, objs == 1 ? "default:\n"
           : objs    ? "default: {\n"
                     : "default: SCHEMAC__FAIL(d->p, SCHEMAC_ERR_TYPE);\n");
    g->in++;
    if (objs == 1) decode_branch(g, id, only, lv, false);
    else if (objs) decode_object_branches(g, id, lv);
    g->in--;
    if (objs > 1) put(g, "}\n");
    put(g, "}\n");
}

// --- decoding: dispatch ------------------------------------------------------

static void decode_asserts(G *g, TypeId id)
{
    static const char *const what[] = {
        [A_NOT]      = "not",      [A_ALL]   = "allOf",         [A_IF]    = "if",
        [A_CONTAINS] = "contains", [A_NAMES] = "propertyNames",
        [A_PROPS]    = "unevaluatedProperties", [A_ITEMS] = "unevaluatedItems",
    };
    Type *t = ir_at(g->ir, id);
    put(g, "if (SCHEMAC_VALIDATE) {\n    schemac__vet(d);\n");
    for (int32_t i = 0; i < t->n_asserts; i++)
        put(g, "    if (%S)\n        SCHEMAC__FAIL(d->p, SCHEMAC_ERR_SCHEMA); // %s\n",
            negate(g, holds(g, id, i)).s, what[t->asserts[i].kind]);
    put(g, "}\n");
}

static void decode_shape(G *g, TypeId id, Str lv)
{
    switch (ir_at(g->ir, id)->kind) {
    case T_ENUM:   decode_enum(g, id, lv);        return;
    case T_ARRAY:  decode_array(g, id, lv);       return;
    case T_MAP:    decode_map(g, id, lv);         return;
    case T_TUPLE:  decode_tuple(g, id, lv);       return;
    case T_STRUCT: decode_struct_body(g, id, lv); return;
    case T_UNION:  decode_union(g, id, lv);       return;
    default:       decode_scalar(g, id, lv);      return;
    }
}

static bool has_locals(const G *g, TypeId id)
{
    const Type *t = ir_at(g->ir, id);
    switch (t->kind) {
    case T_ENUM: case T_MAP: case T_TUPLE: case T_UNION:
        return true;
    case T_ARRAY:
        return !t->exact;
    case T_STRUCT:
        return t->st.n || g->hooked[id];
    case T_NUM:
        return t->num.mult || (t->num.repr == NUM_F32 && num_checked(t));
    default:
        return false;
    }
}

static void decode_pinned(G *g, TypeId id)
{
    Type *t = ir_at(g->ir, id);
    if (t->kind == T_NULL) {
        put(g, "schemac__null(d);\n");
        return;
    }
    if (t->kind == T_ENUM) {
        Str v = t->en.values[0];
        put(g, "schemac__const(d, \"%Q\");\n", v);
        return;
    }
    put(g, "if (!SCHEMAC_VALIDATE) {\n    schemac__skip(d);\n} else ");
    switch (t->kind) {
    case T_INT: {
        Wide v = t->num.n_ints ? t->num.ints[0] : t->num.lo;
        Sb   c = sb_new(g->a);
        if (v < INT64_MIN)
            also(g, &c, "", "schemac__real(d, 64) != %f", (double)v);
        else
            or_int(&c, say(g,
                           v > INT64_MAX ? "schemac__u64(d)" : "schemac__i64(d)"), "!=", v);
        put(g, "if (%S) {\n    SCHEMAC__FAIL(d->p, SCHEMAC_ERR_RANGE);\n",
            sb_done(&c, g->a));
        break;
    }
    case T_NUM:
        put(g, "if (schemac__%s != %f) {\n    SCHEMAC__FAIL(d->p, SCHEMAC_ERR_RANGE);\n",
            num_reader[t->num.repr].call,
            t->num.n_allowed ? t->num.allowed[0] : t->num.min);
        break;
    case T_BOOL:
        put(g, "if (schemac__bool(d) != %s) {\n"
               "    SCHEMAC__FAIL(d->p, SCHEMAC_ERR_ENUM);\n",
            t->boo.only ? "true" : "false");
        break;
    case T_RAW: {
        Str v = t->raw.allowed[0];
        put(g, "{\n    struct Raw r = schemac__raw(d);\n"
               "    if (!schemac__json_eq(r.p, r.n, \"%Q\", %d))"
               " SCHEMAC__FAIL(r.p, SCHEMAC_ERR_ENUM);\n", v, (int)v.n);
        break;
    }
    case T_STRUCT:
    case T_TUPLE:
    case T_ARRAY:
        put(g, "{\n");
        g->in++;
        decode_shape(g, id, (Str){0});
        g->in--;
        break;
    default:
        die("no pinned decoder for %.*s", (int)t->path.n, t->path.p);
    }
    put(g, "}\n");
}

// Scope locals to avoid name collisions and case labels that bypass
// initialization.
static void decode_into(G *g, TypeId id, Str lv, bool fresh)
{
    Type *t = ir_at(g->ir, id);
    bool  stores = ir_stores(g->ir, id);
    if (stores && has_fn(t)) {
        put(g, "%S(d, %S);\n", dec_fn(g, id), addr(g, lv));
        return;
    }
    bool scope = stores && !fresh && has_locals(g, id);
    if (scope) {
        put(g, "{\n");
        g->in++;
    }
    if (t->n_asserts) decode_asserts(g, id);
    if (stores) decode_shape(g, id, lv);
    else        decode_pinned(g, id);
    if (scope) {
        g->in--;
        put(g, "}\n");
    }
}

static void decode_member(G *g, TypeId id, bool boxed, Str lv,
                          bool fresh)
{
    if (boxed) {
        put(g, "%S = SCHEMAC__NEW(d->data, %S, 1);\n", lv,
            codec_type(g->a, ir_at(g->ir, id)));
        lv = say(g, "(*%S)", lv);
    }
    decode_into(g, id, lv, fresh);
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
    for (int32_t i = 0; i < ir_child_count(ir, id); i++) {
        TypeId kid = ir_child(ir, id, i);
        if (kid != NO_TYPE) order_edge(ir, from, kid, w);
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
        if (is_entry(t) && w.st[id] == UNSEEN)
            order_visit(ir, id, &w);
    }
    return w.o;
}

// --- decoding: entry ---------------------------------------------------------

// An object answers for the hooks inside it, so they stop there.
static bool passes_hook(const G *g, TypeId id)
{
    return ir_at(g->ir, id)->kind != T_STRUCT && g->hooked[id];
}

static bool calls_hook(const G *g, TypeId id)
{
    const Type *t = ir_at(g->ir, id);
    switch (t->kind) {
    case T_ARRAY: return passes_hook(g, t->arr.elem);
    case T_MAP:   return passes_hook(g, t->map.val);
    case T_TUPLE:
        for (int32_t i = 0; i < t->tup.n; i++)
            if (passes_hook(g, t->tup.fields[i].type)) return true;
        return t->tup.rest != NO_TYPE && passes_hook(g, t->tup.rest);
    case T_STRUCT:
        for (int32_t i = 0; i < t->st.n; i++)
            if (passes_hook(g, t->st.fields[i].type)) return true;
        for (int32_t i = 0; i < t->st.n_routes; i++)
            if (passes_hook(g, t->st.routes[i].type)) return true;
        return t->st.extra != NO_TYPE && passes_hook(g, t->st.extra);
    case T_UNION:
        if (t->un.disc == DISC_RANK) return true;
        for (int32_t i = 0; i < t->un.n; i++)
            if (passes_hook(g, t->un.variants[i].type)) return true;
        return false;
    default: return false;
    }
}

// Whether one container read ahead of time may be inside another. Reading either
// again would take time quadratic in their depth, so what is inside is recorded.
static bool scans_nest(G *g)
{
    Ir   *ir   = g->ir;
    bool *scan = New(g->a, bool, ir->n), *below = New(g->a, bool, ir->n);
    for (TypeId id = 1; id < (TypeId)ir->n; id++) scan[id] = scans(g, &ir->types[id]);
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
static void emit_hook_test(G *g)
{
    const char *sep = "#if ";
    for (TypeId id = 1; id < (TypeId)g->ir->n; id++) {
        const Type *t = &g->ir->types[id];
        if (t->kind != T_UNION || t->un.disc != DISC_RANK) continue;
        put(g, "%sdefined(%S)", sep, choose_hook(g, t));
        sep = " || \\\n    ";
    }
    put(g, "\n#  define SCHEMAC__HOOK 1 // keep the input of objects it can read\n"
           "#else\n#  define SCHEMAC__HOOK 0\n#endif\n\n");
}

static Reads emit_decoders(G *g, CodecOrder o)
{
    Ir *ir = g->ir;
    for (bool more = true; more;) { // a type can hold itself
        more = false;
        for (TypeId id = 1; id < (TypeId)ir->n; id++)
            if (!g->hooked[id] && calls_hook(g, id)) more = g->hooked[id] = true;
    }

    ptrdiff_t name = 0;
    bool      hook = false;
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        const Type *t = &ir->types[id];
        if (t->kind == T_STRUCT) {
            g->keeps |= t->st.keep_raw || g->hooked[id];
            hook     |= g->hooked[id];
            g->bags  |= t->st.n_routes || t->st.extra != NO_TYPE;
            g->needs += any_required(t);
            Str    *names = NULL;
            int32_t n     = watched(g->a, t, &names);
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

    if (hook) emit_hook_test(g);

    for (int32_t i = 0; i < o.n; i++)
        if (o.proto[o.ids[i]])
            put(g, "static void %S(struct Schemac__Dec *d, %S *out);\n",
                dec_fn(g, o.ids[i]), codec_type(g->a, ir_at(ir, o.ids[i])));
    put(g, "\n");

    for (int32_t i = 0; i < o.n; i++) {
        TypeId id = o.ids[i];
        Type  *t  = ir_at(ir, id);
        put(g, "static void %S(struct Schemac__Dec *d, %S *out)\n{\n", dec_fn(g, id),
            codec_type(g->a, t));
        g->in++;
        if (t->kind == T_TUPLE && !ir_stores(ir, id)) put(g, "(void)out;\n");
        if (t->n_asserts) decode_asserts(g, id);
        decode_shape(g, id, S("(*out)"));
        g->in--;
        put(g, "}\n\n");
    }
    return (Reads){scans_nest(g), g->bags, name};
}

// --- encoding ----------------------------------------------------------------
//
// Encoders return the full length even on truncation. Caller checks run
// independently of SCHEMAC_VALIDATE.

static void encode_value(G *g, TypeId id, Str v);

static Str member(G *g, Str m, Str cname, bool boxed)
{
    Str v = say(g, "%S%S", m, cname);
    return boxed ? say(g, "(*%S)", v) : v;
}

static void check_boxed(G *g, const Type *t, Str m, Str cname)
{
    put(g, "if (!%S%S) SCHEMAC__ENC_FAIL(\"%Q.%Q\", SCHEMAC_ERR_MISSING);\n", m, cname,
        bare_name(g, t->name), cname);
}

// Write compact JSON text, in one statement with any just before it. A lone comma
// after a bracket stays apart: dropped or not, it says that a value follows.
static void write_json(G *g, Str text)
{
    bool joins = g->b.len == g->end;
    bool first = joins && text.p[0] == ',' && strchr("{[", g->json.p[g->json.len - 1]);
    if (!joins || (first && text.n == 1)) {
        g->start    = g->b.len;
        g->json.len = 0;
    } else if (first) {
        text = str_cut(text, 1);
    }
    sb_str(&g->json, text);
    g->b.len = g->start;
    put(g, "schemac__json(e, \"%Q\");\n", (Str){g->json.p, g->json.len});
    g->end = g->b.len;
}

static Str enc_fn(G *g, TypeId id)
{
    return say(g, "schemac__enc_%S", bare_name(g, ir_at(g->ir, id)->fn));
}

// --- encoding: leaves --------------------------------------------------------

static void encode_enum(G *g, TypeId id, Str v)
{
    Type *t = ir_at(g->ir, id);
    Str   p = deref(v);
    if (p.n) v = say(g, "*%S", p);

    // Reject unset or invalid enum values to avoid emitting a key without a value.
    Str fail = say(g, "SCHEMAC__ENC_FAIL(\"%Q\", SCHEMAC_ERR_MISSING);",
                   bare_name(g, t->name));

    Str      *body  = New(g->a, Str, t->en.n);
    ptrdiff_t label = 0, widest = 0;
    ptrdiff_t own   = 0; // widest line with each label paying only its own width
    for (int32_t i = 0; i < t->en.n; i++) {
        body[i] = say(g, "schemac__json(e, \"\\\"%Q\\\"\"); break;",
                      to_json(g->a, t->en.values[i]));

        ptrdiff_t w = enumerator(g, t, i).n + 1;
        if (w > label)               label  = w;
        if (body[i].n > widest)      widest = body[i].n;
        if (w + 1 + body[i].n > own) own    = w + 1 + body[i].n;
    }
    ptrdiff_t lead  = 4 * g->in + 5;
    bool      pad   = lead + label + 1 + widest <= 80;
    bool      split = !pad && lead + own > 80;

    put(g, "switch (%S) {\n", v);
    for (int32_t i = 0; i < t->en.n; i++) {
        Str name = enumerator(g, t, i);
        put(g, "case %S:", name);
        // Leave indivisible labels and bodies over the line limit.
        for (ptrdiff_t s = pad ? label - name.n - 1 : 0; !split && s >= 0; s--) put(g, " ");
        put(g, split ? "\n    %S\n" : "%S\n", body[i]);
    }
    put(g, split || lead + 4 + fail.n > 80 ? "default:\n    %S\n}\n" : "default: %S\n}\n",
        fail);
}

// Reject a count past the end of storage in place.
static void check_count(G *g, const Type *t, Str m)
{
    if (overfills(t))
        put(g, "if (%Sn > %l)\n    SCHEMAC__ENC_FAIL(\"a count past its capacity\", "
               "SCHEMAC_ERR_RANGE);\n", m, t->cap);
}

static void encode_leaf(G *g, TypeId id, Str v)
{
    Type *t = ir_at(g->ir, id);
    switch (t->kind) {
    case T_BOOL:
        put(g, "schemac__enc_bool(e, %S);\n", v);
        return;
    case T_INT:
        put(g, "schemac__enc_%s(e, %S);\n", num_is_unsigned(t->num.repr) ? "u64" : "i64",
            v);
        return;
    case T_NUM:
        put(g, "schemac__enc_real(e, %S, %d);\n", v, t->num.repr == NUM_F32 ? 32 : 64);
        return;
    case T_STR:
        if (t->cap)
            put(g, "schemac__enc_inline(e, %S, sizeof %S);\n", v, v);
        else
            put(g, "schemac__enc_cstr(e, %S);\n", v);
        return;
    case T_BYTES:
        if (t->cap) {
            check_count(g, t, dot(g, v));
            put(g, "{\n    struct Bytes b = {(unsigned char *)%S.v, %S.n};\n", v, v);
            put(g, "    schemac__enc_bytes(e, b);\n}\n");
            return;
        }
        put(g, "schemac__enc_bytes(e, %S);\n", v);
        return;
    case T_RAW:   put(g, "schemac__enc_raw(e, %S);\n", v); return;
    default:      die("not a leaf");
    }
}

// --- encoding: containers ----------------------------------------------------

static void encode_array(G *g, TypeId id, Str v)
{
    Type *t    = ir_at(g->ir, id);
    Str   m    = dot(g, v);
    Str   i    = loop_index(g);
    Str   list = is_c_array(t) ? v : say(g, "%Sv", m);

    check_count(g, t, m);
    write_json(g, S("["));
    put(g, "for (uint32_t %S = 0; %S < %S; %S++) {\n", i, i,
        t->exact ? say(g, "%l", t->cap) : say(g, "%Sn", m), i);
    g->in++;
    g->loops++;
    write_json(g, S(","));
    encode_value(g, t->arr.elem, member(g, say(g, "%S[%S]", list, i), (Str){0}, t->boxed));
    g->loops--;
    g->in--;
    put(g, "}\n");
    write_json(g, S("]"));
}

static void encode_map(G *g, TypeId id, Str v)
{
    Type *t    = ir_at(g->ir, id);
    Str   m    = dot(g, v);
    Str   i    = loop_index(g);

    check_count(g, t, m);
    write_json(g, S("{"));
    put(g, "for (uint32_t %S = 0; %S < %Sn; %S++) {\n", i, i, m, i);
    g->in++;
    g->loops++;
    write_json(g, S(","));
    put(g, "schemac__enc_cstr(e, %Sv[%S].k);\n", m, i);
    write_json(g, S(":"));
    encode_value(g, t->map.val, member(g, m, say(g, "v[%S].v", i), t->boxed));
    g->loops--;
    g->in--;
    put(g, "}\n");
    write_json(g, S("}"));
}

static void encode_tuple(G *g, TypeId id, Str v)
{
    Type *t    = ir_at(g->ir, id);
    Str   m    = dot(g, v);

    if (is_short(t)) {
        int64_t lo = t->tup.min_items, hi = t->tup.n;
        if (t->tup.has_max_items && t->tup.max_items < hi) hi = t->tup.max_items;
        put(g, "if (");
        if (lo > 0) put(g, "%Sn < %l || ", m, lo);
        put(g, "%Sn > %l", m, hi);
        if (t->tup.rest != NO_TYPE)
            put(g, " || (%Sn < %d && %Srest.n)", m, (int)t->tup.n, m);
        put(g, ")\n    SCHEMAC__ENC_FAIL(\"%Q\", SCHEMAC_ERR_RANGE);\n",
            bare_name(g, t->name));
    }
    write_json(g, S("["));
    for (int32_t i = 0; i < t->tup.n; i++) {
        bool maybe = i >= t->tup.min_items;
        if (maybe) put(g, "if (%Sn > %d) {\n", m, (int)i);
        g->in += maybe;
        write_json(g, S(","));
        Field *f = &t->tup.fields[i];
        if (f->boxed) check_boxed(g, t, m, f->cname);
        encode_value(g, f->type, member(g, m, f->cname, f->boxed));
        g->in -= maybe;
        if (maybe) put(g, "}\n");
    }
    if (t->tup.rest != NO_TYPE) {
        put(g, "for (uint32_t i = 0; i < %Srest.n; i++) {\n", m);
        g->in++;
        g->loops++;
        write_json(g, S(","));
        encode_value(g, t->tup.rest, say(g, "%Srest.v[i]", m));
        g->loops--;
        g->in--;
        put(g, "}\n");
    }
    write_json(g, S("]"));
}

// A bag's members after the declared ones.
static void encode_bag(G *g, const Type *t, Str m, Str bag, TypeId type)
{
    Str at = say(g, "%S%S", m, bag);
    put(g, "for (uint32_t i = 0; i < %S.n; i++) {\n", at);
    g->in++;
    g->loops++;
    put(g, "schemac__enc_key(e, %S.v[i].k, %s, %d);\n", at, t->st.n ? "declared" : "NULL",
        (int)t->st.n);
    encode_value(g, type, say(g, "%S.v[i].v", at));
    g->loops--;
    g->in--;
    put(g, "}\n");
}

// The names of the declared members, those that are stored first. Return how many are.
static int32_t encode_declared(G *g, const Type *t)
{
    int32_t stored = 0;
    Sb      names = sb_new(g->a), others = sb_new(g->a);
    for (int32_t i = 0; i < t->st.n; i++) {
        const Field *f = &t->st.fields[i];
        also(g, f->discard ? &others : &names, ", ", "\"%Q\"", f->json);
        stored += !f->discard;
    }
    if (others.len) also(g, &names, ", ", "%S", sb_done(&others, g->a));
    if (names.len)
        put(g, "static const char *const declared[] = {%S};\n", sb_done(&names, g->a));
    return stored;
}

static Str routed_fn(G *g, TypeId id)
{
    return say(g, "%S_routed", enc_fn(g, id));
}

static void emit_routed(G *g, TypeId id)
{
    Type *t = ir_at(g->ir, id);
    put(g, "static bool %S(const void *self, const char *k, const char *end)\n"
           "{\n", routed_fn(g, id));
    put(g, "    uint32_t n = (uint32_t)(end - k - 2);\n");
    for (int32_t i = 0; i < t->st.n; i++) {
        const Field *f = &t->st.fields[i];
        if (f->discard)
            put(g, "    if (n == %d && memcmp(k + 1, \"%Q\", n) == 0) return false;\n",
                (int)f->json.n, f->json);
    }
    put(g, "    if (!memchr(k + 1, '\\\\', n))\n        return ");
    for (int32_t i = 0; i < t->st.n_routes; i++)
        put(g, "%s%S(k + 1, n)", i ? " ||\n               " : "",
            matcher_of(g, t->st.routes[i].pattern));
    put(g, ";\n");
    Str type = codec_type(g->a, t);
    put(g, "    const %S *v = (const %S *)self;\n", type, type);
    for (int32_t i = 0; i < t->st.n_routes; i++) {
        Str bag = t->st.routes[i].cname;
        put(g, "    for (uint32_t i = 0; i < v->%S.n; i++)\n"
               "        if (schemac__val_is(k, v->%S.v[i].k,"
               " (uint32_t)strlen(v->%S.v[i].k)))\n"
               "            return true;\n", bag, bag, bag);
    }
    put(g, "    return false;\n}\n\n");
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

static void encode_struct(G *g, TypeId id, Str v)
{
    Type *t = ir_at(g->ir, id);
    Str   m = dot(g, v);

    // Each level of a recursive value has the levels inside it in its kept text. Walking
    // the longest of those again would take time in depth times size.
    bool nests = t->in_cycle && t->st.keep_raw;
    if (nests) put(g, "const char *seen = e->seen, *seen_end = e->seen_end;\n"
                      "e->seen = e->seen_end = 0;\n");

    write_json(g, S("{"));

    for (int32_t i = 0; i < t->st.n; i++) {
        Field      *f      = &t->st.fields[i];
        if (f->discard) continue;
        bool        always = is_always_written(f);
        const char *at     = absent_at(g->ir, f);
        Str         key   = say(g, ",\"%S\":", to_json(g->a, f->json));
        Str         value = member(g, m, f->cname, f->boxed);
        // Unnamed inline structs report the key alone.
        Str         what  = say(g, t->name.n ? "%Q.%Q" : "%Q%Q", bare_name(g, t->name),
                                f->json);

        int w = member_writer(g->ir, f);
        if (w >= 0 && g->uses[w] > FEW) {
            if (always) {
                write_json(g, key);
                put(g, "schemac__%s(e, \"%S\", %S);\n", writers[w], what, value);
            } else {
                put(g, "schemac__%s(e, \"%Q\", %S);\n", writers[w], key, value);
            }
            continue;
        }

        // Zero means absent. A present empty span has a nonnull pointer.
        if (!always && !at)
            put(g, "if (%Shas.%S) {\n", m, f->cname);
        else if (!always && f->nullable)
            put(g, "if (%S%S%s || %Sis_null.%S) {\n", m, f->cname, at, m, f->cname);
        else if (!always)
            put(g, "if (%S%S%s) {\n", m, f->cname, at);

        // Reject null required values rather than emitting empty strings.
        if (always && at) {
            put(g, "if (!%S%S%s", m, f->cname, at);
            if (f->nullable) put(g, " && !%Sis_null.%S", m, f->cname);
            put(g, ")\n    SCHEMAC__ENC_FAIL(\"%S\", SCHEMAC_ERR_MISSING);\n", what);
        }

        g->in += !always;
        write_json(g, key);
        // Brace composite encoders so else guards every emitted statement.
        if (f->nullable)
            put(g, "if (%Sis_null.%S) {\n    schemac__json(e, \"null\");\n} else {\n", m,
                f->cname);
        g->in += f->nullable;
        encode_value(g, f->type, value);
        g->in -= f->nullable;
        if (f->nullable) put(g, "}\n");
        g->in -= !always;
        if (!always) put(g, "}\n");
    }

    int32_t stored = 0;
    if (t->st.n_routes || t->st.extra != NO_TYPE || t->st.keep_raw)
        stored = encode_declared(g, t);
    for (int32_t i = 0; i < t->st.n_routes; i++)
        encode_bag(g, t, m, t->st.routes[i].cname, t->st.routes[i].type);
    if (t->st.extra != NO_TYPE)
        encode_bag(g, t, m, S("extra"), t->st.extra);

    // Merge retained undeclared members for round-trip preservation.
    if (t->st.keep_raw)
        // The raw keys the bags hold are theirs to write.
        put(g, "schemac__enc_raw_except(e, %Sraw, %s, %d, %S, %S);\n", m,
            t->st.n ? "declared" : "NULL", (int)stored,
            t->st.n_routes ? routed_fn(g, id) : S("0"), t->st.n_routes ? deref(v) : S("0"));
    if (nests)
        put(g, "if (%Sraw.n > seen_end - seen) {\n"
               "    seen     = %Sraw.p;\n    seen_end = seen + %Sraw.n;\n}\n"
               "e->seen     = seen;\ne->seen_end = seen_end;\n", m, m, m);

    write_json(g, S("}"));
}

// Unions are always named, so this is the whole body of their encoder.
static void encode_union(G *g, TypeId id, Str v)
{
    Type *t = ir_at(g->ir, id);
    Str   m = dot(g, v);

    put(g, "switch (%Skind) {\n", m);
    for (int32_t i = 0; i < t->un.n; i++) {
        Variant *var = &t->un.variants[i];
        put(g, "case %S:\n", enumerator(g, t, i));
        Str branch = branch_name(g->a, var);
        g->in++;
        if (var->boxed) check_boxed(g, t, m, branch);
        encode_value(g, var->type, member(g, m, branch, var->boxed));
        put(g, "break;\n");
        g->in--;
    }
    // Name the union type in diagnostics: shared types have no unique root path.
    put(g, "default:\n");
    put(g, "    SCHEMAC__ENC_FAIL(\"%Q\", SCHEMAC_ERR_MISSING);\n", bare_name(g, t->name));
    put(g, "}\n");
}

// --- encoding: dispatch ------------------------------------------------------

static void encode_body(G *g, TypeId id, Str v)
{
    switch (ir_at(g->ir, id)->kind) {
    case T_ENUM:   encode_enum(g, id, v);   return;
    case T_ARRAY:  encode_array(g, id, v);  return;
    case T_MAP:    encode_map(g, id, v);    return;
    case T_TUPLE:  encode_tuple(g, id, v);  return;
    case T_STRUCT: encode_struct(g, id, v); return;
    case T_UNION:  encode_union(g, id, v);  return;
    default:       encode_leaf(g, id, v);   return;
    }
}

// A value with no storage is the one the schema allows.
static void encode_pinned(G *g, TypeId id)
{
    Type *t   = ir_at(g->ir, id);
    Sb    lit = sb_new(g->a);
    switch (t->kind) {
    case T_STRUCT:
    case T_TUPLE:
    case T_ARRAY: encode_body(g, id, (Str){0}); return;
    case T_NULL: sb_cstr(&lit, "null"); break;
    case T_ENUM:
        sb_fmt(&lit, "\"%S\"", to_json(g->a, t->en.values[0]));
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
        put(g, "schemac__put(e, \"%Q\", %d);\n", (Str){lit.p, lit.len}, (int)lit.len);
        return;
    default:     die("no pinned encoder for %.*s", (int)t->path.n, t->path.p);
    }
    write_json(g, (Str){lit.p, lit.len});
}

static void encode_value(G *g, TypeId id, Str v)
{
    Type *t = ir_at(g->ir, id);
    if (!ir_stores(g->ir, id)) {
        encode_pinned(g, id);
        return;
    }

    if (has_fn(t)) {
        put(g, "%S(e, %S);\n", enc_fn(g, id), addr(g, v));
        return;
    }
    encode_body(g, id, v);
}

static void emit_encoders(G *g, CodecOrder o)
{
    Ir *ir = g->ir;
    g->json = sb_new(g->a);
    g->end  = -1;
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        const Type *t = &ir->types[id];
        for (int32_t i = 0; t->kind == T_STRUCT && i < t->st.n; i++) {
            int w = member_writer(ir, &t->st.fields[i]);
            if (w >= 0) g->uses[w]++;
        }
    }

    for (int32_t i = 0; i < o.n; i++)
        if (o.proto[o.ids[i]])
            put(g, "static void %S(struct Schemac__Enc *e, const %S *v);\n",
                enc_fn(g, o.ids[i]), codec_type(g->a, ir_at(ir, o.ids[i])));
    put(g, "\n");

    for (int32_t i = 0; i < o.n; i++) {
        TypeId id = o.ids[i];
        Type  *t  = ir_at(ir, id);
        if (t->kind == T_STRUCT && t->st.keep_raw && t->st.n_routes) emit_routed(g, id);
        put(g, "static void %S(struct Schemac__Enc *e, const %S *v)\n{\n", enc_fn(g, id),
            codec_type(g->a, t));
        g->in++;
        // The decoder bounds how deep a recursive value nests, a caller need not. A
        // union opens nothing itself.
        if (!ir_stores(ir, id)) put(g, "(void)v;\n");
        bool nests = t->in_cycle && t->kind != T_UNION;
        if (nests)
            put(g, "if (++e->nest > SCHEMAC_MAX_DEPTH)\n"
                   "    SCHEMAC__ENC_FAIL(\"%Q\", SCHEMAC_ERR_DEPTH);\n",
                bare_name(g, t->name));
        encode_body(g, id, S("(*v)"));
        if (nests) put(g, "e->nest--;\n");
        g->in--;
        put(g, "}\n\n");
    }
}

// --- entry points ------------------------------------------------------------

// Entry points: mcp_decode_tool with a prefix, decode_Tool without one.
static Str entry_name(const G *g, const char *verb, Str what)
{
    if (!g->prefix.n) return say(g, "%s_%S", verb, what);
    return say(g, "%S_%s_%S", g->lower, verb, what);
}

static Str codec_name(const G *g, const char *verb, const Type *t)
{
    Str bare = bare_name(g, t->name);
    return entry_name(g, verb, g->prefix.n ? schemac_snake(g->a, bare) : bare);
}

typedef struct { bool data, scratch; } Arenas;

// tall writes each parameter on a line of its own.
static Str decode_proto(const G *g, Str fn, Str type, Arenas use, bool tall)
{
    const char *sep = tall ? "\n    " : " ";
    Sb          b   = sb_new(g->a);
    also(g, &b, "", "size_t %S(%schar *buf,%s", fn, tall ? "\n    " : "", sep);
    if (use.data) also(g, &b, "", "struct Arena *data,%s", sep);
    if (use.scratch) also(g, &b, "", "struct Arena *scratch,%s", sep);
    also(g, &b, "", "struct %S *out%s)", type, tall ? "\n" : "");
    return sb_done(&b, g->a);
}

static Str encode_proto(const G *g, Str fn, Str type)
{
    return say(g, "size_t %S(char *out, size_t cap, const struct %S *v)", fn, type);
}

static Str define_pair(const G *g, Str decode, Str encode, Str type, Str codec, Arenas use,
                       ptrdiff_t peek, bool tall)
{
    return say(g, "%S {\n"
                  "    struct Schemac__Dec d = schemac__dec(buf, %s, %s);\n"
                  "%S"
                  "    schemac__dec_%S(&d, out);\n"
                  "    schemac__ws(&d);\n"
                  "    return (size_t)(d.p - d.base);\n"
                  "}\n\n"
                  "%S {\n"
                  "    struct Schemac__Enc e = schemac__enc(out, cap);\n"
                  "    schemac__enc_%S(&e, v);\n"
                  "    return schemac__enc_end(&e);\n"
                  "}", decode_proto(g, decode, type, use, tall), use.data ? "data" : "NULL",
               use.scratch ? "scratch" : "NULL",
               peek ? say(g, "    char peek[%d];\n    d.peek = peek;\n", (int)peek) : S(""),
               codec, encode_proto(g, encode, type), codec);
}

// One macro defines the functions of every type, if there are several.
static void emit_entries(G *g, Arenas use, ptrdiff_t peek)
{
    Ir     *ir    = g->ir;
    bool    named = g->prefix.n;
    int32_t pairs = 0;
    for (TypeId id = 1; id < (TypeId)ir->n; id++) pairs += is_entry(&ir->types[id]);

    if (pairs > 1) {
        Str name = named ? S("##name") : S("##T");
        Str type = named ? say(g, "%S##T", g->prefix) : S("T");
        Str fn   = entry_name(g, "decode", name);
        // With its indent, brace and backslash, 80.
        bool tall = decode_proto(g, fn, type, use, false).n > 72;
        Str  body = define_pair(g, fn, entry_name(g, "encode", name), type, S("##T"), use, peek,
                                tall);
        put(g, "#define SCHEMAC__CODEC(T%s) \\\n    ", named ? ", name" : "");
        for (ptrdiff_t i = 0; i < body.n; i++)
            if (body.p[i] == '\n') put(g, body.p[i + 1] == '\n' ? " \\\n" : " \\\n    ");
            else                   sb_ch(&g->b, body.p[i]);
        put(g, "\n\n");
    }
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        const Type *t = &ir->types[id];
        if (!is_entry(t)) continue;
        Str bare = bare_name(g, t->name);
        if (pairs == 1)
            sb_str(&g->b, define_pair(g, codec_name(g, "decode", t), codec_name(g, "encode", t),
                                      t->name, bare, use, peek, false));
        else if (named)
            put(g, "SCHEMAC__CODEC(%S, %S)\n", bare, schemac_snake(g->a, bare));
        else
            put(g, "SCHEMAC__CODEC(%S)\n", bare);
    }
    put(g, "\n");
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
static const char licence[] = {
#embed "../LICENSE"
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

static void add_shared(G *g, const char *src)
{
    for (const char *p = src; *p;) {
        if (strncmp(p, "//#", 3) == 0) { p = line_end(p); continue; }
        if (!is_own(p) || (p > src && ident_char(p[-1]))) { p++; continue; }
        Str name = ident_at(p);
        if (!is_shared(g, name)) {
            if (g->n_shared == MAX_SHARED)
                die("runtime: more than %d shared names", MAX_SHARED);
            g->shared[g->n_shared++] = name;
        }
        p += name.n;
    }
}

// Symbols without the placeholder, like DBL_MAX for <float.h>, stay as they are.
static Str opt_emitted(const G *g, Str sym)
{
    if (!is_own(sym.p)) return sym;
    ptrdiff_t len;
    Str       own = own_name(g, sym.p, &len);
    return str_cat(g->a, own, str_cut(sym, len));
}

static bool kept(const Opt *opts, int32_t n, Str sym)
{
    for (int32_t i = 0; i < n; i++)
        if (opts[i].want && str_eq(opts[i].sym, sym)) return true;
    return false;
}

// Want the blocks that code uses, on top of those already wanted.
static void runtime_keep(const G *g, Opt *opts, int32_t n, Str code,
                         const char *const *srcs, int32_t n_src)
{
    // Seed from generated code and unconditional runtime text.
    Arena *a     = g->a;
    Sb     fixed = sb_new(a);
    for (int32_t k = 0; k < n_src; k++)
        sb_str(&fixed, outside_opts(a, opts, n, srcs[k], srcs[k] + strlen(srcs[k])));
    Str always = sb_done(&fixed, a);

    for (int32_t i = 0; i < n; i++) {
        Str want = opt_emitted(g, opts[i].sym);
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
    for (int32_t i = 0; i < n; i++)
        if (*opts[i].sym.p == '!') opts[i].want = !kept(opts, n, str_cut(opts[i].sym, 1));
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
static void emit_runtime(const G *g, Sb *b, const char *src, const Opt *opts, int32_t n_opt)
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
            sb_str(b, own_name(g, p, &len));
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

static ptrdiff_t eol(Str s, ptrdiff_t i)
{
    while (i < s.n && s.p[i] != '\n') i++;
    return i;
}

// Where a comment to the end of the line begins, or -1. block tells whether a comment of
// the other kind is open. Literals end with the line.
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
    if (!ident_char(s.p[i]) && s.p[i] != '[') return false;
    ptrdiff_t at    = i;
    int32_t   words = 0;
    for (; at < s.n && s.p[at] != '('; at++) {
        char c = s.p[at];
        if (ident_char(c)) words += at == i || !ident_char(s.p[at - 1]);
        else if (!c || !strchr(" *[]", c)) return false;
    }
    ptrdiff_t name = at;
    while (name > i && s.p[name - 1] == ' ') name--;
    if (at == s.n || words < 2 || !ident_char(s.p[name - 1])) return false;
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
            Str line = {s.p + i, e - i};
            sb_str(&b, line);
            comment_at(line, &comment);
            cont = e > i && s.p[e - 1] == '\\';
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

// Decoders take the arenas that anything they may call allocates from.
static Arenas arenas_used(const G *g, Str decoders, const char *runtime_h, const char *runtime_c,
                          const Opt *opts, int32_t n)
{
    Sb b = sb_new(g->a);
    sb_str(&b, decoders);
    emit_runtime(g, &b, runtime_h, opts, n);
    emit_runtime(g, &b, runtime_c, opts, n);
    Str s = sb_done(&b, g->a);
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

    Str screaming = to_screaming(a, ir->module), lower = schemac_snake(a, ir->module);
    G   g = {
        .ir        = ir,
        .a         = a,
        .b         = sb_new(a),
        .prefix    = ir->prefix,
        .tag       = ir->prefix.n ? str_cat(a, screaming, S("_")) : (Str){0},
        .lower     = lower,
        .hook      = str_cat(a, S("schemac_"), lower),
        .screaming = screaming,
        .fn        = str_cat(a, S("schemac__"), lower),
        .mac       = str_cat(a, S("SCHEMAC__"), screaming),
        .ty        = str_cat(a, S("Schemac__"), ir->module),
        .done      = New(a, bool, ir->n),
        .tests     = sb_new(a),
        .of        = New(a, Known, ir->n),
        .looped    = New(a, TypeId, ir->n),
        .hooked    = New(a, bool, ir->n),
    };
    add_shared(&g, values_h);
    add_shared(&g, arena_h);
    add_shared(&g, shared_h);
    add_shared(&g, shared_c);
    add_shared(&g, defaults_h);
    settle_enumerators(&g);
    collect_patterns(&g);

    // Emit codecs first to determine runtime dependencies.
    CodecOrder order = codec_order(ir, a);
    Reads      reads = emit_decoders(&g, order);
    Str        dec   = sb_done(&g.b, a);
    g.b = sb_new(a);
    RxTable *tables = NULL;
    for (int32_t i = 0; i < g.n_rx; i++) {
        rx_emit(a, &g.b, &tables, g.rx[i].fn, g.rx[i].pattern);
        put(&g, "\n");
    }
    emit_checks(&g);
    sb_str(&g.b, dec);
    Str decoders = sb_done(&g.b, a);
    g.b = sb_new(a);
    emit_encoders(&g, order);
    Str encoders = sb_done(&g.b, a), code = str_cat(a, decoders, encoders);
    g.b = sb_new(a);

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
    runtime_keep(&g, opts, n_opt, code, srcs, 12);
    Arenas use = arenas_used(&g, decoders, runtime_h, runtime_c, opts, n_opt);

    // Where names spelled with escapes are read. A name to keep may have any length, but
    // one to look for has six bytes for each of its own at most, and its quotes.
    ptrdiff_t peek  = 0;
    Str       spare = {0};
    if (kept(opts, n_opt, S("schemac__text"))) {
        const char *arena = use.scratch || kept(opts, n_opt, S("schemac__peek_str")) ? "scratch"
                          : reads.bags                                               ? "data"
                                                                                     : NULL;
        if (!arena) peek = 6 * reads.name + 2;
        spare = arena ? say(&g,
                            "#define SCHEMAC__SPARE(n) SCHEMAC__NEW(d->%s, char, (n))\n",
                            arena)
                      : say(&g, "// No longer text spells a name looked for.\n"
                                "#define SCHEMAC__SPARE(n) ((n) <= %d ? d->peek : NULL)\n",
                            (int)peek);
        runtime_keep(&g, opts, n_opt, spare, srcs, 12);
        use = arenas_used(&g, str_cat(a, decoders, spare), runtime_h, runtime_c, opts, n_opt);
    }
    bool enc_fails = kept(opts, n_opt, S("SCHEMAC__ENC_FAIL"));
    bool arenas    = use.data || use.scratch;

    Sb cmd = sb_new(a);
    emit_comment(&cmd, ir->command);
    Str command = sb_done(&cmd, a);

    sb_fmt(&g.b, "// %S.h - generated by schemac %s. Do not edit; regenerate with:\n"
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
           lower, SCHEMAC_VERSION, command, g.screaming, lower,
           arenas ? "heap arenas and " : "", g.hook, g.prefix);
    if (enc_fails)
        sb_fmt(&g.b, "//     [[noreturn]] void %S_enc_fail_hook(const char *what, "
                     "enum %SErr err);\n", g.hook, g.prefix);
    if (ir->source.n) embed_schema(&g.b, ir->source);

    sb_fmt(&g.b, "#ifndef SCHEMAC_%S_H\n#define SCHEMAC_%S_H\n\n", g.screaming,
           g.screaming);

    // Build public declarations first to find which span types they need.
    Sb outer = g.b;
    g.b = sb_new(a);

    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        emit_def(&g, id);
        const Type *t = &ir->types[id];
        emit_entry(&g, t, t->entry, t->kind == T_MAP ? t->map.val : t->st.extra);
        if (t->kind != T_STRUCT) continue;
        for (int32_t i = 0; i < t->st.n_routes; i++)
            emit_entry(&g, t, t->st.routes[i].entry, t->st.routes[i].type);
    }
    emit_cxx_names(&g);
    Str defs = sb_done(&g.b, a);

    g.b = sb_new(a);
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (!is_entry(t)) continue;
        put(&g, "%S;\n",
            decode_proto(&g, codec_name(&g, "decode", t), t->name, use, false));
    }

    sb_ch(&g.b, '\n');
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (!is_entry(t)) continue;
        put(&g, "%S;\n", encode_proto(&g, codec_name(&g, "encode", t), t->name));
    }

    Str protos = sb_done(&g.b, a);
    g.b = outer;

    bool want[MAX_OPT], mid[MAX_OPT], below[MAX_OPT];
    for (int32_t i = 0; i < n_val; i++) {
        Str s = opt_emitted(&g, opts[i].sym);
        want[i]  = opts[i].want;
        opts[i].want = want[i] && find(defs.p, defs.p + defs.n, s);
        mid[i]   = want[i] && !opts[i].want && find(protos.p, protos.p + protos.n, s);
        below[i] = want[i] && !opts[i].want && !mid[i];
    }
    Sb pub = sb_new(a);
    emit_runtime(&g, &pub, values_h, opts, n_opt);
    sb_str(&pub, defs);
    Str  types = sb_done(&pub, a);
    bool ints  = uses_stdint(types);
    emit_banner(&g, "types");
    if (ints) sb_cstr(&g.b, "#include <stdint.h>\n\n");
    sb_str(&g.b, types);

    emit_banner(&g, "decode and encode");
    sb_cstr(&g.b, "#include <stddef.h>\n\n");
    for (int32_t i = 0; i < n_val; i++) opts[i].want = mid[i];
    emit_runtime(&g, &g.b, values_h, opts, n_opt);
    if (arenas) {
        emit_runtime(&g, &g.b, arena_h, opts, 0);
        sb_ch(&g.b, '\n');
    }
    emit_runtime(&g, &g.b, err_h, opts, n_opt);
    sb_cstr(&g.b, "\n" EXTERN_C_BEGIN "\n");
    if (find(protos.p, protos.p + protos.n, S("char *buf")))
        sb_cstr(&g.b, "// buf ends with a NUL, is changed by decoding, and must outlive the result. Returns\n"
                      "// the length of the first value, with any whitespace around it.\n");
    sb_str(&g.b, protos);
    sb_ch(&g.b, '\n');
    emit_runtime(&g, &g.b, hooks_h, opts, n_opt);
    sb_cstr(&g.b, "\n" EXTERN_C_END);

    sb_fmt(&g.b, "\n#endif // SCHEMAC_%S_H\n\n", g.screaming);
    if (arenas) emit_runtime(&g, &g.b, defaults_h, opts, 0);

    // Keep private static declarations in the implementation unit.
    sb_fmt(&g.b, "\n#ifdef %S_IMPLEMENTATION\n", g.screaming);
    emit_banner(&g, "runtime");
    if (!ints) sb_cstr(&g.b, "#include <stdint.h>\n\n");
    for (int32_t i = 0; i < n_val; i++) opts[i].want = below[i];
    emit_runtime(&g, &g.b, values_h, opts, n_opt);
    sb_cstr(&g.b, "\n#include <string.h>\n\n");
    emit_runtime(&g, &g.b, shared_h, opts, n_opt);
    sb_cstr(&g.b, "\n#include <stdlib.h>\n\n");
    emit_runtime(&g, &g.b, runtime_h, opts, n_opt);
    sb_fmt(&g.b, "\n%S\n", spare);
    emit_runtime(&g, &g.b, shared_c, opts, n_opt);
    sb_ch(&g.b, '\n');
    emit_runtime(&g, &g.b, includes_c, opts, n_opt);
    sb_ch(&g.b, '\n');
    emit_runtime(&g, &g.b, runtime_c, opts, n_opt);
    sb_ch(&g.b, '\n');
    sb_cstr(&g.b, "#ifdef SCHEMAC_DEFAULTS\n");
    emit_runtime(&g, &g.b, defaults_c, opts, n_opt);
    if (enc_fails) emit_runtime(&g, &g.b, defaults_enc_c, opts, n_opt);
    sb_cstr(&g.b, "#endif\n\n");

    sb_str(&g.b, decoders);
    sb_str(&g.b, encoders);
    emit_entries(&g, use, peek);
    sb_fmt(&g.b, "\n#endif // %S_IMPLEMENTATION\n", g.screaming);

    sb_cstr(&g.b, "\n/*\n");
    sb_cstr(&g.b, licence);
    sb_cstr(&g.b, "*/\n");

    Str out = squeeze_blanks(a, sb_done(&g.b, a));
    return align_comments(a, layout_signatures(a, out));
}
