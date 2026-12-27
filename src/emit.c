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

// TextContent -> TEXT_CONTENT; JSONRPCRequest -> JSONRPC_REQUEST.
static Str schemac_screaming(Arena *a, Str s)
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
    Str up = schemac_screaming(a, s);
    for (ptrdiff_t i = 0; i < up.n; i++)
        if (up.p[i] >= 'A' && up.p[i] <= 'Z') up.p[i] = (char)(up.p[i] - 'A' + 'a');
    return is_c_keyword(up) ? str_cat(a, up, S("_")) : up;
}

// its union member
static Str schemac_branch(Arena *a, const Variant *v)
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

Str schemac_bare(Ir *ir, Str name)
{
    if (name.n > ir->prefix.n && str_eq((Str){name.p, ir->prefix.n}, ir->prefix))
        return str_cut(name, ir->prefix.n);
    return name;
}

Names schemac_names(Ir *ir, Arena *a)
{
    Str screaming = schemac_screaming(a, ir->module);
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

// Entry points: mcp_decode_tool with a prefix, decode_Tool without one.
Str schemac_entry(Ir *ir, Arena *a, const char *verb, Str name)
{
    Str bare = schemac_bare(ir, name);
    Sb  b    = sb_new(a);
    if (ir->prefix.n)
        sb_fmt(&b, "%S_%s_%S", schemac_snake(a, ir->module), verb,
               schemac_snake(a, bare));
    else
        sb_fmt(&b, "%s_%S", verb, bare);
    return sb_done(&b, a);
}

// --- comments ----------------------------------------------------------------

static void spell_out(Sb *b, unsigned char c)
{
    static const char hex[] = "0123456789abcdef";
    sb_fmt(b, "\\x%c%c", hex[c >> 4], hex[c & 15]);
}

// Escape comment terminators, line breaks, and trailing backslashes.
static void schemac_comment(Sb *b, Str text)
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
static Str schemac_json(Arena *a, Str text)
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

        sb_fmt(&e->b, "%s// ", indent);
        schemac_comment(&e->b, (Str){doc.p + start, i - start});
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
bool schemac_has_fn(const Type *t)
{
    return t->name.n && (t->kind == T_STRUCT || t->kind == T_UNION ||
                         t->kind == T_TUPLE || t->kind == T_MAP ||
                         t->kind == T_ARRAY);
}

static void schemac_digits(Sb *b, Wide v)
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
static void schemac_int(Sb *b, Wide v)
{
    if (v == INT64_MIN) {
        sb_cstr(b, "INT64_MIN");
        return;
    }
    schemac_digits(b, v);
    if (v > INT64_MAX) sb_ch(b, 'u');
}

// a tuple that counts its positions
static bool schemac_short(const Type *t) { return t->tup.min_items < t->tup.n; }

// Return the nullable-pointer suffix ("", ".p", or ".v") for self-tracking members, or
// null if a presence bit is required.
// Null pointers mark absent spans; present empty spans have nonnull pointers.
// Inline structs, and members with no storage, need presence bits.
static const char *schemac_absent_at(Ir *ir, const Field *f)
{
    const Type *t = ir_at(ir, f->type);
    if (!ir_stores(ir, f->type)) return nullptr;
    if (f->boxed) return "";
    if (t->cap) return nullptr;
    switch (t->kind) {
    case T_STR:   return "";
    case T_BYTES:
    case T_RAW:   return ".p";
    case T_ARRAY:
    case T_MAP:   return ".v";
    default:      return nullptr;
    }
}

static bool schemac_wants_has(Ir *ir, const Field *f)
{
    return !f->required && !f->apply_default && !f->discard && !schemac_absent_at(ir, f);
}

// Emit a member type. Return true if it ends in `*`.
static bool emit_ref(E *e, TypeId id, const char *indent);

// declared T x[N], not as a struct
static bool schemac_c_array(const Type *t)
{
    return t->cap && (t->kind == T_STR || (t->exact && !t->name.n));
}

static void emit_member(E *e, TypeId id, bool boxed, Str name, const char *indent);

// Declare name, itself a declarator such as *v.
static void emit_decl(E *e, TypeId id, Str name, const char *indent)
{
    Type *t = ir_at(e->ir, id);
    if (schemac_c_array(t)) {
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
static bool schemac_overfills(const Type *t)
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

static void schemac_emit_ref(Ir *ir, Sb *b, TypeId id, const char *indent)
{
    E e = {.ir = ir, .a = b->a, .b = *b};
    emit_ref(&e, id, indent ? indent : "");
    *b = e.b;
}

void schemac_emit_decl(Ir *ir, Sb *b, TypeId id, Str name, const char *indent)
{
    E e = {.ir = ir, .a = b->a, .b = *b};
    emit_decl(&e, id, name, indent);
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
    emit_member(e, val, boxed, S("v"), indent);
    sb_fmt(&e->b, "; } %S;", name);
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
        emit_member(e, t->arr.elem, t->boxed, storage(e, t), indent);
        sb_fmt(&e->b, "; uint%d_t n; }", (int)count_bits(t->cap));
        return false;
    case T_MAP:
        sb_cstr(&e->b, "struct { ");
        emit_pairs(e, t->entry, t->map.val, t->boxed, storage(e, t), indent);
        sb_fmt(&e->b, " uint%d_t n; }", (int)count_bits(t->cap));
        return false;
    case T_STRUCT:
        sb_cstr(&e->b, "struct {\n");
        for (int32_t i = 0; i < t->st.n; i++) {
            Field *f = &t->st.fields[i];
            if (f->discard || !ir_stores(e->ir, f->type)) continue;
            sb_fmt(&e->b, "%s    ", indent);
            emit_member(e, f->type, f->boxed, f->cname, indent);
            sb_cstr(&e->b, ";\n");
        }
        sb_fmt(&e->b, "%s}", indent);
        return false;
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

static bool wants_null(const Field *f) { return f->nullable && !f->discard; }

// Presence bitfields support designated initializers and more than 64 fields.
static void emit_bank(E *e, const Type *t, const char *name, bool nulls)
{
    bool any = false;
    for (int32_t i = 0; i < t->st.n; i++)
        any |= nulls ? wants_null(&t->st.fields[i])
                     : schemac_wants_has(e->ir, &t->st.fields[i]);
    if (!any) return;

    sb_cstr(&e->b, "\n    struct {");
    ptrdiff_t col = 12;
    for (int32_t i = 0; i < t->st.n; i++) {
        Field *f = &t->st.fields[i];
        if (!(nulls ? wants_null(f) : schemac_wants_has(e->ir, f))) continue;
        if (col + 11 + f->cname.n > 78) { sb_cstr(&e->b, "\n            "); col = 12; }
        sb_fmt(&e->b, " bool %S : 1;", f->cname);
        col += 11 + f->cname.n;
    }
    sb_fmt(&e->b, " } %s;\n", name);
}

static void emit_bag(E *e, Str entry, TypeId type, Str name)
{
    sb_cstr(&e->b, "    struct { ");
    emit_pairs(e, entry, type, false, S("*v"), "    ");
    sb_fmt(&e->b, " uint32_t n; } %S;\n", name);
}

// C has no empty struct.
#define NOTHING "    char none; // holds only constants\n"

static void emit_struct(E *e, TypeId id)
{
    Type *t = ir_at(e->ir, id);

    emit_doc(e, t->doc, "");
    emit_aliases(e, t);
    sb_fmt(&e->b, "struct %S {\n", t->name);

    bool any = false;
    for (int32_t i = 0; i < t->st.n; i++) {
        Field *f = &t->st.fields[i];
        if (f->discard || !ir_stores(e->ir, f->type)) continue;
        any = true;
        if (f->doc.n) { sb_ch(&e->b, '\n'); emit_doc(e, f->doc, "    "); }
        sb_cstr(&e->b, "    ");
        emit_member(e, f->type, f->boxed, f->cname, "    ");
        sb_ch(&e->b, ';');
        if (f->deprecated)       sb_cstr(&e->b, " // deprecated");
        if (f->read_only)        sb_cstr(&e->b, " // readOnly");
        if (f->write_only)       sb_cstr(&e->b, " // writeOnly");
        if (f->default_json.n) {
            sb_cstr(&e->b, " // default ");
            schemac_comment(&e->b, f->default_json);
            if (f->apply_default) sb_cstr(&e->b, ", applied");
        }
        sb_ch(&e->b, '\n');
    }
    if (any && (t->st.n_routes || t->st.extra != NO_TYPE)) sb_ch(&e->b, '\n');
    for (int32_t i = 0; i < t->st.n_routes; i++) {
        sb_cstr(&e->b, "    // ");
        schemac_comment(&e->b, t->st.routes[i].pattern);
        sb_ch(&e->b, '\n');
        emit_bag(e, t->st.routes[i].entry, t->st.routes[i].type,
                 t->st.routes[i].cname);
    }
    if (t->st.extra != NO_TYPE) emit_bag(e, t->entry, t->st.extra, S("extra"));
    if (t->st.keep_raw)
        sb_cstr(&e->b, "\n    // original JSON object\n"
                       "    struct Raw raw;\n");

    if (!ir_stores(e->ir, id)) sb_cstr(&e->b, NOTHING);

    // Required nullable members need null bits but no presence bits.
    emit_bank(e, t, "has", false);
    emit_bank(e, t, "is_null", true);
    sb_cstr(&e->b, "};\n\n");
}

static void emit_banner(E *e, const char *name)
{
    sb_fmt(&e->b, "\n// --- %s ", name);
    for (ptrdiff_t n = (ptrdiff_t)strlen(name) + 8; n < 80; n++) sb_ch(&e->b, '-');
    sb_ch(&e->b, '\n');
}

static void emit_union(E *e, TypeId id)
{
    Type *t  = ir_at(e->ir, id);
    Str   up = schemac_screaming(e->a, schemac_bare(e->ir, t->name));

    emit_doc(e, t->doc, "");
    emit_aliases(e, t);
    sb_fmt(&e->b, "struct %S {\n", t->name);
    // Reserve tag 0 for uninitialized values; valid branches start at 1.
    sb_fmt(&e->b, "    enum %SKind : uint%d_t {\n", t->name,
           t->un.n + 1 <= 256 ? 8 : t->un.n + 1 <= 65536 ? 16 : 32);
    for (int32_t i = 0; i < t->un.n; i++)
        sb_fmt(&e->b, "        %S%S_%S%s,\n", e->tag, up,
               schemac_screaming(e->a, t->un.variants[i].cname),
               i ? "" : " = 1");
    sb_cstr(&e->b, "    } kind;\n");
    bool any = false;
    for (int32_t i = 0; i < t->un.n; i++) {
        Variant *v = &t->un.variants[i];
        if (!ir_stores(e->ir, v->type)) continue;
        if (!any) sb_cstr(&e->b, "\n    union {\n");
        any = true;
        sb_cstr(&e->b, "        ");
        emit_member(e, v->type, v->boxed, schemac_branch(e->a, v), "        ");
        sb_cstr(&e->b, ";\n");
    }
    sb_cstr(&e->b, any ? "    };\n};\n\n" : "};\n\n");
}

// C++17 needs individual constants. C++20 supports using enum.
static void emit_cxx_tags(E *e)
{
    Ir     *ir = e->ir;
    int32_t n  = 0;
    for (TypeId id = 1; id < (TypeId)ir->n; id++)
        n += ir->types[id].kind == T_UNION && ir->types[id].name.n;
    if (!n) return;

    sb_cstr(&e->b,
        "\n// Expose nested enum tags for C++.\n"
        "#ifdef __cplusplus\n"
        "#  if 202002L <= __cplusplus\n");
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (t->kind != T_UNION || !t->name.n) continue;
        sb_fmt(&e->b, "using enum %S::%SKind;\n", t->name, t->name);
    }

    sb_cstr(&e->b, "#  else\n");
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (t->kind != T_UNION || !t->name.n) continue;
        Str up = schemac_screaming(e->a, schemac_bare(ir, t->name));
        sb_fmt(&e->b, "static constexpr %S::%SKind\n", t->name, t->name);
        for (int32_t i = 0; i < t->un.n; i++) {
            Str v = schemac_screaming(e->a, t->un.variants[i].cname);
            sb_fmt(&e->b, "    %S%S_%S = %S::%S%S_%S%s\n",
                   e->tag, up, v, t->name, e->tag, up, v,
                   i + 1 < t->un.n ? "," : ";");
        }
    }
    sb_cstr(&e->b, "#  endif\n");

    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (t->kind != T_UNION || !t->name.n) continue;
        sb_fmt(&e->b, "using %SKind = %S::%SKind;\n", t->name, t->name, t->name);
    }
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
        if (t->name.n) n += t->kind == T_ENUM ? t->en.n : t->kind == T_UNION ? t->un.n : 0;
    }
    while (cap < 2 * n) cap *= 2;
    Taken used = {New(e->a, Str, cap), cap - 1};
    claim(&used, str_cat(e->a, e->screaming, S("_IMPLEMENTATION")));

    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (!t->name.n || (t->kind != T_ENUM && t->kind != T_UNION)) continue;
        Str up = str_cat(e->a, e->tag, schemac_screaming(e->a, schemac_bare(ir, t->name)));
        for (int32_t i = 0; i < (t->kind == T_ENUM ? t->en.n : t->un.n); i++) {
            Str *name = t->kind == T_ENUM ? &t->en.names[i] : &t->un.variants[i].cname;
            Str  bare = *name;
            for (int32_t suffix = 2;; suffix++) {
                Sb b = sb_new(e->a);
                sb_fmt(&b, "%S_%S", up,
                       t->kind == T_ENUM ? *name : schemac_screaming(e->a, *name));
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
}

static void emit_enum(E *e, TypeId id)
{
    Type *t  = ir_at(e->ir, id);
    Str   up = schemac_screaming(e->a, schemac_bare(e->ir, t->name));

    emit_doc(e, t->doc, "");
    emit_aliases(e, t);
    // Choose a tag width that fits all values, reserving zero.
    sb_fmt(&e->b, "enum %S : uint%d_t {\n", t->name,
           t->en.n + 1 <= 256 ? 8 : t->en.n + 1 <= 65536 ? 16 : 32);
    for (int32_t i = 0; i < t->en.n; i++) {
        sb_fmt(&e->b, "    %S%S_%S%s, // \"", e->tag, up, t->en.names[i],
               i ? "" : " = 1");
        schemac_comment(&e->b, t->en.values[i]);
        sb_cstr(&e->b, "\"\n");
    }
    sb_cstr(&e->b, "};\n\n");
}

static void emit_tuple(E *e, TypeId id)
{
    Type *t = ir_at(e->ir, id);
    emit_doc(e, t->doc, "");
    emit_aliases(e, t);
    sb_fmt(&e->b, "struct %S {\n", t->name);
    for (int32_t i = 0; i < t->tup.n; i++) {
        Field *f = &t->tup.fields[i];
        if (!ir_stores(e->ir, f->type)) continue;
        if (f->doc.n) {
            sb_ch(&e->b, '\n');
            emit_doc(e, f->doc, "    ");
        }
        sb_cstr(&e->b, "    ");
        emit_member(e, f->type, f->boxed, f->cname, "    ");
        sb_cstr(&e->b, ";\n");
    }
    if (t->tup.rest != NO_TYPE) {
        sb_cstr(&e->b, "\n    // items after prefixItems\n    struct { ");
        emit_decl(e, t->tup.rest, S("*v"), "    ");
        sb_cstr(&e->b, "; uint32_t n; } rest;\n");
    }
    if (schemac_short(t))
        sb_fmt(&e->b, "\n    uint%d_t n; // leading positions present\n",
               (int)count_bits(t->tup.n));
    if (!ir_stores(e->ir, id)) sb_cstr(&e->b, NOTHING);
    sb_cstr(&e->b, "};\n\n");
}

static void emit_slice(E *e, TypeId id)
{
    Type *t = ir_at(e->ir, id);
    emit_doc(e, t->doc, "");
    emit_aliases(e, t);
    sb_fmt(&e->b, "struct %S {\n", t->name);
    sb_cstr(&e->b, "    ");
    if (t->kind == T_MAP) {
        if (t->map.key.n) {
            sb_cstr(&e->b, "// ");
            schemac_comment(&e->b, t->map.key);
            sb_cstr(&e->b, "\n    ");
        }
        emit_pairs(e, t->entry, t->map.val, t->boxed, storage(e, t), "    ");
        sb_ch(&e->b, '\n');
    } else {
        emit_member(e, t->arr.elem, t->boxed, storage(e, t), "    ");
        sb_cstr(&e->b, ";\n");
    }
    if (!t->exact) sb_fmt(&e->b, "    uint%d_t n;\n", (int)count_bits(t->cap));
    sb_cstr(&e->b, "};\n\n");
}

static void emit_entry(E *e, const Type *t, Str entry, TypeId val)
{
    if (!entry.n) return;
    emit_dep(e, t, val, false);
    sb_fmt(&e->b, "struct %S {\n    const char *k;\n    ", entry);
    emit_decl(e, val, S("v"), "    ");
    sb_cstr(&e->b, ";\n};\n\n");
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
    emit_deps(e, id);

    switch (t->kind) {
    case T_ENUM:   emit_enum(e, id);   return;
    case T_STRUCT: emit_struct(e, id); return;
    case T_UNION:  emit_union(e, id);  return;
    case T_TUPLE:  emit_tuple(e, id);  return;
    case T_MAP:
    case T_ARRAY:  emit_slice(e, id);  return;
    case T_RAW:
    case T_STR:
    case T_BYTES:
    case T_BOOL:
    case T_INT:
    case T_NUM:
        sb_fmt(&e->b, "\n// %S is ", t->name);
        emit_ref(e, id, "");
        if (schemac_c_array(t)) sb_fmt(&e->b, "[%l]", t->cap + 1);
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

static Patterns schemac_patterns(Ir *ir, Arena *a)
{
    int32_t most = 0; // a pattern per type, route and evaluator
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        const Type *t = &ir->types[id];
        most += 1 + (t->kind == T_STRUCT ? t->st.n_routes : 0);
        for (int32_t i = 0; i < t->n_asserts; i++) most += t->asserts[i].n_evals;
    }
    Patterns ps = {.at = New(a, Rx, most)};
    Str      fn = schemac_names(ir, a).fn;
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

static int32_t schemac_field_index(const Type *t, Str name)
{
    for (int32_t i = 0; i < t->st.n; i++)
        if (str_eq(t->st.fields[i].json, name)) return i;
    return -1;
}

// Track undeclared keys referenced by constraints.
static void watch(Str *names, int32_t *n, const Type *t, Str name)
{
    if (schemac_field_index(t, name) >= 0) return;
    for (int32_t k = 0; k < *n; k++)
        if (str_eq(names[k], name)) return;
    if (*n == 64) die("more than 64 member names that no property declares");
    names[(*n)++] = name;
}

// Watch up to 64 undeclared keys referenced by constraints. Mask bit k
// corresponds to names[k].
static int32_t schemac_watched(Arena *a, const Type *t, Str **out)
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

static bool schemac_raw_checked(const Type *t)
{
    for (int32_t k = 0; k < N_KINDS; k++)
        if (t->raw.as[k] != NO_TYPE) return true;
    return false;
}

// Does this pattern constrain values stored in other fields or bags?
static bool schemac_held(Ir *ir, Arena *a, const Type *t, int32_t route)
{
    const Route *r = &t->st.routes[route];
    if (ir_accepts_any(ir, r->type)) return false;
    if (route) return true;
    for (int32_t i = 0; i < t->st.n; i++)
        if (rx_matches(a, r->pattern, t->st.fields[i].json)) return true;
    return false;
}

// Mark types needed for assertions and overlapping patterns. Return NULL if
// none.
static bool *schemac_validated(Ir *ir, Arena *a)
{
    bool *want = ir->validate;
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        const Type *t = &ir->types[id];
        if (t->kind == T_RAW && schemac_raw_checked(t)) {
            if (!want) want = New(a, bool, ir->n);
            want[id] = true;
        }
        for (int32_t i = 0; i < t->n_asserts; i++) {
            if (!want) want = New(a, bool, ir->n);
            want[t->asserts[i].on]    = true;
            want[t->asserts[i].then]  = true;
            want[t->asserts[i].else_] = true;
        }
        for (int32_t i = 0; t->kind == T_UNION && i < t->un.n; i++)
            for (int32_t j = 0; j < t->un.n; j++) {
                if (!ir_rivals(ir, t, i, j)) continue;
                if (!want) want = New(a, bool, ir->n);
                want[t->un.variants[j].type] = true;
            }
        if (t->kind != T_STRUCT) continue;
        for (int32_t i = 0; i < t->st.n; i++) {
            const Field *f = &t->st.fields[i];
            if (!f->discard || ir_accepts_any(ir, f->type)) continue;
            if (!want) want = New(a, bool, ir->n);
            want[f->type] = true;
        }
        for (int32_t i = 0; i < t->st.n_routes; i++) {
            if (!schemac_held(ir, a, t, i)) continue;
            if (!want) want = New(a, bool, ir->n);
            want[t->st.routes[i].type] = true;
        }
    }
    return want;
}

static Str schemac_matcher(Patterns ps, Str pattern)
{
    int32_t i = 0;
    while (i < ps.n && !str_eq(ps.at[i].pattern, pattern)) i++;
    assert(i < ps.n); // every pattern the table holds was compiled
    return ps.at[i].fn;
}

// --- validating --------------------------------------------------------------
//
// Span validators return the end of the value or NULL. They leave input intact
// so other branches can retry. Forward declarations allow recursive types.

typedef struct {
    Ir      *ir;
    Arena   *a;
    Sb      *b;
    Patterns rx; // the matchers the decoders emit, shared by name
    Str      fn;
    bool    *seen;  // by TypeId
    TypeId  *order; // reached, in the order bodies are emitted
    int32_t  n;
} V;

// --- validating: helpers -----------------------------------------------------

// Format masks as hexadecimal to avoid signed decimal output.
static Str val_hex64(V *v, uint64_t x)
{
    Sb b = sb_new(v->a);
    sb_cstr(&b, "0x");
    for (int32_t shift = 60; shift >= 0; shift -= 4) {
        uint64_t nibble = (x >> shift) & 15;
        if (!nibble && shift && b.len == 2) continue; // no leading zeroes
        sb_ch(&b, "0123456789abcdef"[nibble]);
    }
    return sb_done(&b, v->a);
}

static Str schemac_span_fn(Arena *a, Str fn, TypeId id)
{
    Sb b = sb_new(a);
    sb_fmt(&b, "%S_span_%d", fn, (int)id);
    return sb_done(&b, a);
}

static Str fn_of(V *v, TypeId id) { return schemac_span_fn(v->a, v->fn, id); }

static Str shape_of(V *v, TypeId id)
{
    Sb b = sb_new(v->a);
    sb_fmt(&b, "%S_shape_%d", v->fn, (int)id);
    return sb_done(&b, v->a);
}

Str schemac_validator(Arena *a, Str fn, TypeId id)
{
    Sb b = sb_new(a);
    sb_fmt(&b, "%S_valid_%d", fn, (int)id);
    return sb_done(&b, a);
}

// Declare reachable types before emitting bodies.
static void reach(V *v, TypeId id)
{
    if (id == NO_TYPE || v->seen[id]) return;
    v->seen[id]       = true;
    v->order[v->n++] = id;

    Type *t = ir_at(v->ir, id);
    for (int32_t i = 0; i < t->n_asserts; i++) {
        Assert *a = &t->asserts[i];
        reach(v, a->on);
        reach(v, a->then);
        reach(v, a->else_);
        for (int32_t c = 0; c < a->n_conds; c++) reach(v, a->conds[c]);
        for (int32_t e = 0; e < a->n_evals; e++)
            if (a->evals[e].kind == E_CONTAINS) reach(v, a->evals[e].on);
    }
    switch (t->kind) {
    case T_STRUCT:
        for (int32_t i = 0; i < t->st.n; i++) reach(v, t->st.fields[i].type);
        for (int32_t i = 0; i < t->st.n_routes; i++) reach(v, t->st.routes[i].type);
        reach(v, t->st.extra);
        return;
    case T_UNION:
        for (int32_t i = 0; i < t->un.n; i++) reach(v, t->un.variants[i].type);
        return;
    case T_TUPLE:
        for (int32_t i = 0; i < t->tup.n; i++) reach(v, t->tup.fields[i].type);
        reach(v, t->tup.rest);
        return;
    case T_ARRAY: reach(v, t->arr.elem); return;
    case T_MAP:   reach(v, t->map.val);  return;
    case T_RAW:
        for (int32_t k = 0; k < N_KINDS; k++) reach(v, t->raw.as[k]);
        return;
    default:      return;
    }
}

// --- validating: scalars -----------------------------------------------------

// Keep numeric checks in sync with the decoder.
static void emit_bounds(V *v, const Type *t)
{
    Sb  c   = sb_new(v->a);
    int any = 0;
    if (t->num.has_min && t->num.has_max && t->num.min == t->num.max) {
        sb_fmt(&c, "n != %f", t->num.min);
        any++;
    } else {
        if (t->num.has_min) {
            sb_fmt(&c, "n < %f", t->num.min);
            any++;
        }
        if (t->num.has_max)
            sb_fmt(&c, "%sn > %f", any++ ? " || " : "", t->num.max);
    }
    if (t->num.has_emin)
        sb_fmt(&c, "%sn <= %f", any++ ? " || " : "", t->num.emin);
    if (t->num.has_emax)
        sb_fmt(&c, "%sn >= %f", any++ ? " || " : "", t->num.emax);
    if (t->num.mult)
        sb_fmt(&c, "%s!%S_multiple_of(p, q, %l, %d)", any++ ? " || " : "",
               v->fn, (int64_t)t->num.mult, (int)t->num.mult_exp);
    if (any) sb_fmt(v->b, "    if (%S) return NULL;\n", sb_done(&c, v->a));

    if (t->num.n_allowed) {
        Sb e = sb_new(v->a);
        for (int32_t i = 0; i < t->num.n_allowed; i++)
            sb_fmt(&e, "%sn != %f", i ? " && " : "", t->num.allowed[i]);
        sb_fmt(v->b, "    if (%S) return NULL;\n", sb_done(&e, v->a));
    }
}

static bool needs_value(const Type *t)
{
    return t->num.has_min || t->num.has_max || t->num.has_emin ||
           t->num.has_emax || t->num.n_allowed;
}

// Fail an integer, mag negated where neg, that is op n: '<', '>' or '!'.
static void cmp_int(V *v, Sb *c, char op, Wide n)
{
    if (c->len) sb_cstr(c, op == '!' ? " && " : " || ");
    if (n > UINT64_MAX || -n > UINT64_MAX) {
        sb_fmt(c, "%S_val_f64(p, q) %s %f", v->fn, op == '<' ? "<" : ">", (double)n);
        return;
    }
    if (op == '!')      sb_cstr(c, n < 0 ? "(!neg || mag != " : "(neg || mag != ");
    else if (op == '<') sb_cstr(c, n > 0 ? "(neg || mag < " : "(neg && mag > ");
    else                sb_cstr(c, n < 0 ? "(!neg || mag < " : "(!neg && mag > ");
    schemac_int(c, n < 0 ? -n : n);
    sb_ch(c, ')');
}

// A format's range is the decoder's, for its type. The schema admits any integer.
static void validate_int(V *v, TypeId id)
{
    Type *t  = ir_at(v->ir, id);
    Wide  lo = t->num.lo, hi = t->num.hi;

    sb_cstr(v->b, "    uint64_t mag;\n    bool     neg;\n");
    sb_fmt(v->b, "    const char *q = %S_val_int(p, end, %s, %s, &mag, &neg);\n", v->fn,
           -lo > UINT64_MAX && !t->num.n_allowed ? "true" : "false",
           hi > UINT64_MAX && !t->num.n_allowed ? "true" : "false");
    sb_cstr(v->b, "    if (!q) return NULL;\n");

    Sb c = sb_new(v->a);
    if (lo == hi) {
        cmp_int(v, &c, '!', lo);
    } else {
        if (lo > -WIDE_MAX) cmp_int(v, &c, '<', lo);
        if (hi < WIDE_MAX)  cmp_int(v, &c, '>', hi);
    }
    if (t->num.mult)
        sb_fmt(&c, "%s!%S_multiple_of(p, q, %l, %d)", c.len ? " || " : "", v->fn,
               (int64_t)t->num.mult, (int)t->num.mult_exp);
    if (c.len) sb_fmt(v->b, "    if (%S) return NULL;\n", sb_done(&c, v->a));

    c = sb_new(v->a);
    for (int32_t i = 0; i < t->num.n_ints; i++) cmp_int(v, &c, '!', t->num.ints[i]);
    if (c.len) sb_fmt(v->b, "    if (%S) return NULL;\n", sb_done(&c, v->a));
    sb_cstr(v->b, "    return q;\n");
}

static void validate_num(V *v, TypeId id)
{
    Type *t = ir_at(v->ir, id);

    sb_fmt(v->b, "    const char *q = %S_val_num_end(p, end);\n", v->fn);
    sb_cstr(v->b, "    if (!q) return NULL;\n");
    if (needs_value(t)) sb_fmt(v->b, "    double n = %S_val_f64(p, q);\n", v->fn);
    emit_bounds(v, t);
    sb_cstr(v->b, "    return q;\n");
}

// Lengths are in code points, counted no further than the bound.
static void emit_lens(V *v, const Type *t, Sb *c, int *any)
{
    if (t->str.min_len > 0)
        sb_fmt(c, "%s%S_val_cps(p, q, %l) < %l", (*any)++ ? " || " : "",
               v->fn, t->str.min_len, t->str.min_len);
    if (t->str.has_max_len)
        sb_fmt(c, "%s%S_val_cps(p, q, %l) > %l", (*any)++ ? " || " : "",
               v->fn, t->str.max_len + 1, t->str.max_len);
}

static void validate_str(V *v, TypeId id)
{
    Type *t   = ir_at(v->ir, id);
    Sb    c   = sb_new(v->a);
    int   any = 0;

    sb_fmt(v->b, "    const char *q = %S_val_str_end(p, end);\n", v->fn);
    sb_cstr(v->b, "    if (!q) return NULL;\n");

    // Apply length and pattern checks to the encoded base64 text.
    if (t->kind == T_BYTES) sb_fmt(&c, "%s!%S_val_b64(p, q)", any++ ? " || " : "", v->fn);
    emit_lens(v, t, &c, &any);
    if (t->str.pattern.n)
        sb_fmt(&c, "%s!%S_val_match(p, q, %S, s)", any++ ? " || " : "", v->fn,
               schemac_matcher(v->rx, t->str.pattern));
    if (any) sb_fmt(v->b, "    if (%S) return NULL;\n", sb_done(&c, v->a));
    sb_cstr(v->b, "    return q;\n");
}

static void validate_enum(V *v, TypeId id)
{
    Type *t = ir_at(v->ir, id);

    sb_fmt(v->b, "    const char *q = %S_val_str_end(p, end);\n", v->fn);
    sb_cstr(v->b, "    if (!q) return NULL;\n");
    for (int32_t i = 0; i < t->en.n; i++)
        sb_fmt(v->b, "    if (%S_val_is(p, q, \"%Q\", %d)) return q;\n",
               v->fn, t->en.values[i], (int)t->en.values[i].n);
    sb_cstr(v->b, "    return NULL;\n");
}

static bool kinded(const Type *t)
{
    bool any = t->raw.kinds;
    for (int32_t k = 0; k < N_KINDS; k++) any |= t->raw.as[k] != NO_TYPE;
    return any;
}

static void validate_raw(V *v, TypeId id)
{
    Type *t = ir_at(v->ir, id);

    if (kinded(t)) {
        assert(!t->raw.n_allowed); // literals lower before kinds are considered
        static const char *const opens[N_KINDS] = {
            [K_OBJ]  = "case '{':",
            [K_ARR]  = "case '[':",
            [K_STR]  = "case '\"':",
            [K_NUM]  = ("case '-': case '0': case '1': case '2': case '3': case '4':\n"
                        "    case '5': case '6': case '7': case '8': case '9':"),
            [K_BOOL] = "case 't': case 'f':",
            [K_NULL] = "case 'n':",
        };
        sb_cstr(v->b, "    if (p == end) return NULL;\n    switch (*p) {\n");
        for (int32_t k = 0; k < N_KINDS; k++) {
            bool ok = !t->raw.kinds || t->raw.kinds & (1u << k);
            sb_fmt(v->b, "    %s ", opens[k]);
            if (!ok)                          sb_cstr(v->b, "return NULL;\n");
            else if (t->raw.as[k] != NO_TYPE) sb_fmt(v->b, "return %S(p, end, depth, s);\n",
                                                     fn_of(v, t->raw.as[k]));
            else                              sb_cstr(v->b, "break;\n");
        }
        sb_cstr(v->b, "    }\n");
    }

    if (!t->raw.n_allowed) {
        sb_fmt(v->b, "    return %S_val_end(p, end, depth);\n", v->fn);
        return;
    }
    sb_fmt(v->b, "    const char *q = %S_val_end(p, end, depth);\n", v->fn);
    sb_cstr(v->b, "    if (!q) return NULL;\n");

    Sb c = sb_new(v->a);
    for (int32_t i = 0; i < t->raw.n_allowed; i++)
        sb_fmt(&c, "%s!%S_json_eq(p, (uint32_t)(q - p), \"%Q\", %d)",
               i ? " && " : "", v->fn, t->raw.allowed[i],
               (int)t->raw.allowed[i].n);
    sb_fmt(v->b, "    if (%S) return NULL;\n", sb_done(&c, v->a));
    sb_cstr(v->b, "    return q;\n");
}

// --- validating: containers --------------------------------------------------

// Hold the count n to its bounds, hi < 0 for none.
static void emit_count(V *v, int64_t lo, int64_t hi)
{
    if (lo <= 0 && hi < 0) return;
    sb_cstr(v->b, "    if (");
    if (lo > 0) sb_fmt(v->b, "n < %l", lo);
    if (hi >= 0) sb_fmt(v->b, "%sn > %l", lo > 0 ? " || " : "", hi);
    sb_cstr(v->b, ") return NULL;\n");
}

static void validate_array(V *v, TypeId id)
{
    Type *t = ir_at(v->ir, id);
    bool  count = t->arr.min_items > 0 || t->arr.max_items >= 0;

    sb_cstr(v->b, "    if (p == end || *p != '[') return NULL;\n");
    sb_cstr(v->b, "    if (depth >= SCHEMAC_MAX_DEPTH) return NULL;\n");
    // Check uniqueness before unescaping.
    if (t->arr.unique)
        sb_fmt(v->b, "    if (!%S_val_unique(p, end, depth, s))"
                     " return NULL;\n", v->fn);
    if (count) sb_cstr(v->b, "    uint32_t n = 0;\n");
    sb_fmt(v->b, "    p = %S_val_ws(p + 1, end);\n", v->fn);
    sb_cstr(v->b, "    while (p < end && *p != ']') {\n");
    sb_fmt(v->b, "        p = %S(p, end, depth + 1, s);\n", fn_of(v, t->arr.elem));
    sb_cstr(v->b, "        if (!p) return NULL;\n");
    if (count) sb_cstr(v->b, "        n++;\n");
    sb_fmt(v->b, "        p = %S_val_ws(p, end);\n", v->fn);
    sb_cstr(v->b, "        if (p == end || *p != ',') break;\n");
    sb_fmt(v->b, "        p = %S_val_ws(p + 1, end);\n", v->fn);
    sb_cstr(v->b, "        if (p < end && *p == ']') return NULL;"
                  " // a trailing comma\n");
    sb_cstr(v->b, "    }\n");
    sb_cstr(v->b, "    if (p == end || *p != ']') return NULL;\n");
    emit_count(v, t->arr.min_items, t->arr.max_items);
    sb_cstr(v->b, "    return p + 1;\n");
}

// prefixItems hold the fixed positions; `items` takes whatever follows.
static void validate_tuple(V *v, TypeId id)
{
    Type *t = ir_at(v->ir, id);
    bool  min = t->tup.min_items > t->tup.n;
    bool  max = t->tup.has_max_items && !(t->tup.closed && t->tup.max_items >= t->tup.n);
    Sb tb = sb_new(v->a);
    if (t->tup.rest != NO_TYPE) sb_fmt(&tb, "%S(p, end, depth + 1, s)", fn_of(v, t->tup.rest));
    else if (!t->tup.closed)    sb_fmt(&tb, "%S_val_end(p, end, depth + 1)", v->fn);
    Str tail = sb_done(&tb, v->a);

    sb_cstr(v->b, "    if (p == end || *p != '[') return NULL;\n");
    sb_cstr(v->b, "    if (depth >= SCHEMAC_MAX_DEPTH) return NULL;\n");
    // prefixItems does not excuse uniqueItems.
    if (t->tup.unique)
        sb_fmt(v->b, "    if (!%S_val_unique(p, end, depth, s))"
                     " return NULL;\n", v->fn);
    if (min || max)
        sb_fmt(v->b, "    uint32_t n = %d;\n", (int)t->tup.n);
    sb_fmt(v->b, "    p = %S_val_ws(p + 1, end);\n", v->fn);

    for (int32_t i = 0; i < t->tup.n; i++) {
        if (i >= t->tup.min_items && (!t->tup.has_max_items || i <= t->tup.max_items))
            sb_cstr(v->b, "    if (p < end && *p == ']') return p + 1;\n");
        if (i) {
            sb_cstr(v->b, "    if (p == end || *p != ',') return NULL;\n");
            sb_fmt(v->b, "    p = %S_val_ws(p + 1, end);\n", v->fn);
        }
        sb_fmt(v->b, "    p = %S(p, end, depth + 1, s);\n",
               fn_of(v, t->tup.fields[i].type));
        sb_cstr(v->b, "    if (!p) return NULL;\n");
        sb_fmt(v->b, "    p = %S_val_ws(p, end);\n", v->fn);
    }

    if (tail.n) {
        // Every further member follows a comma: a fixed position precedes it.
        sb_cstr(v->b, "    while (p < end && *p == ',') {\n");
        sb_fmt(v->b, "        p = %S_val_ws(p + 1, end);\n", v->fn);
        sb_fmt(v->b, "        p = %S;\n", tail);
        sb_cstr(v->b, "        if (!p) return NULL;\n");
        if (min || max) sb_cstr(v->b, "        n++;\n");
        sb_fmt(v->b, "        p = %S_val_ws(p, end);\n", v->fn);
        sb_cstr(v->b, "    }\n");
    }
    sb_cstr(v->b, "    if (p == end || *p != ']') return NULL;\n");
    if (min || max) {
        Sb  c   = sb_new(v->a);
        int any = 0;
        if (min) {
            sb_fmt(&c, "n < %l", t->tup.min_items);
            any++;
        }
        if (max) sb_fmt(&c, "%sn > %l", any++ ? " || " : "", t->tup.max_items);
        sb_fmt(v->b, "    if (%S) return NULL;\n", sb_done(&c, v->a));
    }
    sb_cstr(v->b, "    return p + 1;\n");
}

static void validate_map(V *v, TypeId id)
{
    Type *t = ir_at(v->ir, id);
    bool  count = t->map.min_props > 0 || t->map.max_props >= 0;

    sb_cstr(v->b, "    if (p == end || *p != '{') return NULL;\n");
    sb_cstr(v->b, "    if (depth >= SCHEMAC_MAX_DEPTH) return NULL;\n");
    if (count) sb_cstr(v->b, "    uint32_t n = 0;\n");
    sb_fmt(v->b, "    p = %S_val_ws(p + 1, end);\n", v->fn);
    sb_cstr(v->b, "    while (p < end && *p != '}') {\n");
    sb_fmt(v->b, "        const char *%s = %S_val_str_end(p, end);\n",
           t->map.key.n ? "k = p, *ke" : "ke", v->fn);
    sb_cstr(v->b, "        if (!ke) return NULL;\n");
    sb_fmt(v->b, "        p = %S_val_ws(ke, end);\n", v->fn);
    sb_cstr(v->b, "        if (p == end || *p != ':') return NULL;\n");
    sb_fmt(v->b, "        p = %S_val_ws(p + 1, end);\n", v->fn);
    if (!t->map.key.n)
        sb_fmt(v->b, "        p = %S(p, end, depth + 1, s);\n", fn_of(v, t->map.val));
    else if (t->map.closed)
        sb_fmt(v->b, "        p = %S_val_match(k, ke, %S, s) ? %S(p, end, depth + 1, s)"
                     " : NULL;\n",
               v->fn, schemac_matcher(v->rx, t->map.key), fn_of(v, t->map.val));
    else
        sb_fmt(v->b, "        p = %S_val_match(k, ke, %S, s) ? %S(p, end, depth + 1, s)\n"
                     "              : %S_val_end(p, end, depth + 1);\n",
               v->fn, schemac_matcher(v->rx, t->map.key), fn_of(v, t->map.val),
               v->fn);
    sb_cstr(v->b, "        if (!p) return NULL;\n");
    if (count) sb_cstr(v->b, "        n++;\n");
    sb_fmt(v->b, "        p = %S_val_ws(p, end);\n", v->fn);
    sb_cstr(v->b, "        if (p == end || *p != ',') break;\n");
    sb_fmt(v->b, "        p = %S_val_ws(p + 1, end);\n", v->fn);
    sb_cstr(v->b, "        if (p < end && *p == '}') return NULL;"
                  " // a trailing comma\n");
    sb_cstr(v->b, "    }\n");
    sb_cstr(v->b, "    if (p == end || *p != '}') return NULL;\n");
    emit_count(v, t->map.min_props, t->map.max_props);
    sb_cstr(v->b, "    return p + 1;\n");
}

// --- validating: objects -----------------------------------------------------

// The first match determines storage. Every matching pattern still constrains
// the value, including declared fields.
static void emit_held(V *v, const Type *t, int32_t from, Str name, const char *ind)
{
    for (int32_t j = from; j < t->st.n_routes; j++) {
        if (!schemac_held(v->ir, v->a, t, j)) continue;
        Str re = schemac_matcher(v->rx, t->st.routes[j].pattern);
        if (name.p && !rx_matches(v->a, t->st.routes[j].pattern, name)) continue;
        if (name.p) sb_fmt(v->b, "%sif (p &&\n", ind);
        else        sb_fmt(v->b, "%sif (p && %S_val_match(k, ke, %S, s) &&\n", ind,
                           v->fn, re);
        sb_fmt(v->b, "%s    %S(at, p, depth + 1, s) != p) return NULL;\n", ind,
               fn_of(v, t->st.routes[j].type));
    }
}

static bool any_held(V *v, const Type *t)
{
    for (int32_t j = 0; j < t->st.n_routes; j++)
        if (schemac_held(v->ir, v->a, t, j)) return true;
    return false;
}

static void validate_struct(V *v, TypeId id)
{
    Type   *t           = ir_at(v->ir, id);
    int32_t seen_words  = (t->st.n + 63) / 64;
    Str    *dep_names   = NULL;
    int32_t n_dep_names = schemac_watched(v->a, t, &dep_names);
    bool    counts      = t->st.has_min_props || t->st.has_max_props;

    int32_t n_required = 0;
    for (int32_t i = 0; i < t->st.n; i++) n_required += t->st.fields[i].required;

    sb_cstr(v->b, "    if (p == end || *p != '{') return NULL;\n");
    sb_cstr(v->b, "    if (depth >= SCHEMAC_MAX_DEPTH) return NULL;\n");
    if (t->st.n)
        sb_fmt(v->b, "    uint64_t seen[%d] = {0};\n", (int)seen_words);
    if (n_dep_names) sb_cstr(v->b, "    uint64_t dep_seen = 0;\n");
    if (counts)      sb_cstr(v->b, "    uint32_t n_props = 0;\n");
    sb_fmt(v->b, "    p = %S_val_ws(p + 1, end);\n", v->fn);
    sb_cstr(v->b, "    while (p < end && *p != '}') {\n");
    // Keys are compared decoded, the way the decoder reads them.
    if (t->st.n || t->st.n_routes || n_dep_names)
        sb_fmt(v->b, "        const char *k = p, *ke = %S_val_str_end(p, end);\n",
               v->fn);
    else
        sb_fmt(v->b, "        const char *ke = %S_val_str_end(p, end);\n", v->fn);
    sb_cstr(v->b, "        if (!ke) return NULL;\n");
    sb_fmt(v->b, "        p = %S_val_ws(ke, end);\n", v->fn);
    sb_cstr(v->b, "        if (p == end || *p != ':') return NULL;\n");
    sb_fmt(v->b, "        p = %S_val_ws(p + 1, end);\n", v->fn);
    if (counts) sb_cstr(v->b, "        n_props++;\n");
    if (any_held(v, t)) sb_cstr(v->b, "        const char *at = p;\n");

    for (int32_t i = 0; i < t->st.n; i++) {
        Field *f = &t->st.fields[i];
        sb_fmt(v->b, "        %sif (%S_val_is(k, ke, \"%Q\", %d)) {\n",
               i ? "} else " : "", v->fn, f->json, (int)f->json.n);
        Str bit = val_hex64(v, UINT64_C(1) << (i % 64));
        sb_fmt(v->b, "            if (seen[%d] & UINT64_C(%S)) return NULL;\n",
               (int)(i / 64), bit);
        sb_fmt(v->b, "            seen[%d] |= UINT64_C(%S);\n", (int)(i / 64),
               bit);
        if (f->nullable)
            sb_cstr(v->b, "            if (end - p >= 4 &&"
                          " memcmp(p, \"null\", 4) == 0) p += 4;\n"
                          "            else ");
        else
            sb_cstr(v->b, "            ");
        sb_fmt(v->b, "p = %S(p, end, depth + 1, s);\n", fn_of(v, f->type));
        emit_held(v, t, 0, f->json, "            ");
    }

    sb_fmt(v->b, "        %s{\n", t->st.n ? "} else " : "");
    for (int32_t i = 0; i < n_dep_names; i++)
        sb_fmt(v->b, "            if (%S_val_is(k, ke, \"%Q\", %d))"
                     " dep_seen |= UINT64_C(%S);\n",
               v->fn, dep_names[i], (int)dep_names[i].n,
               val_hex64(v, UINT64_C(1) << i));
    sb_cstr(v->b, "            ");
    for (int32_t i = 0; i < t->st.n_routes; i++) {
        sb_fmt(v->b, "if (%S_val_match(k, ke, %S, s)) {\n"
                     "                p = %S(p, end, depth + 1, s);\n",
               v->fn, schemac_matcher(v->rx, t->st.routes[i].pattern),
               fn_of(v, t->st.routes[i].type));
        emit_held(v, t, i + 1, (Str){0}, "                ");
        sb_cstr(v->b, "            } else ");
    }
    if (t->st.extra != NO_TYPE)
        sb_fmt(v->b, "p = %S(p, end, depth + 1, s);\n", fn_of(v, t->st.extra));
    else if (t->st.closed)
        sb_cstr(v->b, "return NULL; // additionalProperties: false\n");
    else
        sb_fmt(v->b, "p = %S_val_end(p, end, depth + 1);\n", v->fn);
    sb_cstr(v->b, "        }\n");

    sb_cstr(v->b, "        if (!p) return NULL;\n");
    sb_fmt(v->b, "        p = %S_val_ws(p, end);\n", v->fn);
    sb_cstr(v->b, "        if (p == end || *p != ',') break;\n");
    sb_fmt(v->b, "        p = %S_val_ws(p + 1, end);\n", v->fn);
    sb_cstr(v->b, "        if (p < end && *p == '}') return NULL;"
                  " // a trailing comma\n");
    sb_cstr(v->b, "    }\n");
    sb_cstr(v->b, "    if (p == end || *p != '}') return NULL;\n");

    if (n_required) {
        uint64_t *want = New(v->a, uint64_t, seen_words);
        for (int32_t i = 0; i < t->st.n; i++)
            if (t->st.fields[i].required) want[i / 64] |= UINT64_C(1) << (i % 64);

        sb_cstr(v->b, "    //");
        for (int32_t i = 0; i < t->st.n; i++) {
            if (!t->st.fields[i].required) continue;
            sb_ch(v->b, ' ');
            schemac_comment(v->b, t->st.fields[i].json);
        }
        sb_ch(v->b, '\n');
        for (int32_t w = 0; w < seen_words; w++) {
            if (!want[w]) continue;
            Str mask = val_hex64(v, want[w]);
            sb_fmt(v->b, "    if ((seen[%d] & UINT64_C(%S)) != UINT64_C(%S))"
                         " return NULL;\n",
                   w, mask, mask);
        }
    }
    if (t->st.has_min_props)
        sb_fmt(v->b, "    if (n_props < %l) return NULL;\n", t->st.min_props);
    if (t->st.has_max_props)
        sb_fmt(v->b, "    if (n_props > %l) return NULL;\n", t->st.max_props);

    for (int32_t i = 0; i < t->st.n_deps; i++) {
        Dep *dep = &t->st.deps[i];
        if (!dep->n_need) continue; // a dependency on nothing constrains nothing

        uint64_t *want = New(v->a, uint64_t, seen_words ? seen_words : 1);
        uint64_t  want_extra = 0;
        for (int32_t j = 0; j < dep->n_need; j++) {
            int32_t at = schemac_field_index(t, dep->need[j]);
            if (at >= 0) {
                want[at / 64] |= UINT64_C(1) << (at % 64);
                continue;
            }
            for (int32_t k = 0; k < n_dep_names; k++)
                if (str_eq(dep_names[k], dep->need[j]))
                    want_extra |= UINT64_C(1) << k;
        }

        int32_t on = schemac_field_index(t, dep->on);
        Str     on_bit;
        if (on >= 0) {
            Sb b = sb_new(v->a);
            sb_fmt(&b, "seen[%d] & UINT64_C(%S)", on / 64,
                   val_hex64(v, UINT64_C(1) << (on % 64)));
            on_bit = sb_done(&b, v->a);
        } else {
            int32_t at = 0;
            for (int32_t k = 0; k < n_dep_names; k++)
                if (str_eq(dep_names[k], dep->on)) at = k;
            Sb b = sb_new(v->a);
            sb_fmt(&b, "dep_seen & UINT64_C(%S)", val_hex64(v, UINT64_C(1) << at));
            on_bit = sb_done(&b, v->a);
        }

        sb_cstr(v->b, "    // ");
        schemac_comment(v->b, dep->on);
        sb_cstr(v->b, " needs");
        for (int32_t j = 0; j < dep->n_need; j++) {
            sb_ch(v->b, ' ');
            schemac_comment(v->b, dep->need[j]);
        }
        sb_ch(v->b, '\n');
        sb_fmt(v->b, "    if (%S) {\n", on_bit);
        for (int32_t w = 0; w < seen_words; w++) {
            if (!want[w]) continue;
            Str mask = val_hex64(v, want[w]);
            sb_fmt(v->b, "        if ((seen[%d] & UINT64_C(%S)) !="
                         " UINT64_C(%S)) return NULL;\n",
                   w, mask, mask);
        }
        if (want_extra) {
            Str mask = val_hex64(v, want_extra);
            sb_fmt(v->b, "        if ((dep_seen & UINT64_C(%S)) !="
                         " UINT64_C(%S)) return NULL;\n",
                   mask, mask);
        }
        sb_cstr(v->b, "    }\n");
    }
    if (t->st.n_need) {
        uint64_t need = 0;
        for (int32_t i = 0; i < t->st.n_need; i++)
            for (int32_t k = 0; k < n_dep_names; k++)
                if (str_eq(dep_names[k], t->st.need[i])) need |= UINT64_C(1) << k;
        Str mask = val_hex64(v, need);
        sb_fmt(v->b, "    if ((dep_seen & UINT64_C(%S)) != UINT64_C(%S)) return NULL;\n",
               mask, mask);
    }
    sb_cstr(v->b, "    return p + 1;\n");
}

// --- validating: unions ------------------------------------------------------

// Try each branch unless a unique constant selects one. That shortcut keeps
// recursive tagged unions linear.
static void validate_union(V *v, TypeId id)
{
    Type *t   = ir_at(v->ir, id);
    bool  tag = t->un.disc == DISC_TAG && !t->un.mapped;
    for (int32_t i = 0; i < t->un.n; i++)
        for (int32_t j = 0; j < i; j++) tag &= !ir_rivals(v->ir, t, i, j);
    if (tag) {
        sb_cstr(v->b, "    if (p < end && *p == '{') {\n"
                      "        const char *te, *in = p;\n");
        if (t->un.nest_key.n) // the branches share the member holding it
            sb_fmt(v->b, "        in = %S_val_enter(p, end, \"%Q\", %d);\n",
                   v->fn, t->un.nest_key, (int)t->un.nest_key.n);
        sb_fmt(v->b, "        const char *tag = %S_val_tag(in, end, \"%Q\", %d, &te);\n"
                     "        if (!tag) return NULL;\n",
               v->fn, t->un.disc_prop, (int)t->un.disc_prop.n);
        for (int32_t i = 0; i < t->un.n; i++) {
            Variant *b = &t->un.variants[i];
            for (int32_t k = 0; k < b->n_disc; k++)
                sb_fmt(v->b, "        if (%S_val_is(tag, te, \"%Q\", %d))"
                             " return %S(p, end, depth, s);\n",
                       v->fn, b->disc_values[k], (int)b->disc_values[k].n,
                       fn_of(v, b->type));
        }
        sb_cstr(v->b, "        return NULL;\n    }\n");
    }
    bool any = false;
    for (int32_t i = 0; i < t->un.n; i++) {
        if (tag && t->un.variants[i].tokens == TOK_OBJ) continue;
        if (!any) sb_cstr(v->b, "    const char *q;\n");
        any = true;
        sb_fmt(v->b, "    if ((q = %S(p, end, depth, s)))", fn_of(v, t->un.variants[i].type));
        bool rival = false;
        for (int32_t j = i + 1; j < t->un.n; j++) {
            if (!ir_rivals(v->ir, t, i, j)) continue;
            sb_fmt(v->b, "%s%S(p, q, depth, s) == q",
                   rival ? " ||\n               " : "\n        return ",
                   fn_of(v, t->un.variants[j].type));
            rival = true;
        }
        sb_cstr(v->b, rival ? " ? NULL : q;\n" : " return q;\n");
    }
    sb_cstr(v->b, "    return NULL;\n");
}

// --- validating: dispatch ----------------------------------------------------

static const char *fmt_max(Arena *a, int64_t max)
{
    Sb b = sb_new(a);
    sb_fmt(&b, " || n > %l", max);
    return sb_done(&b, a).p;
}

// Emit the condition under which evaluator e covers this key or index.
static Str evaluates(V *v, const Eval *e)
{
    Sb b = sb_new(v->a);
    if (e->need)
        sb_fmt(&b, "(took & UINT64_C(%S)) == UINT64_C(%S)", val_hex64(v, e->need),
               val_hex64(v, e->need));
    if (e->deny) sb_fmt(&b, "%s!(took & UINT64_C(%S))", b.len ? " && " : "", val_hex64(v, e->deny));
    const char *and = b.len ? " && " : "";
    switch (e->kind) {
    case E_ANY:
        if (!b.len) sb_cstr(&b, "true");
        break;
    case E_NAME:
        sb_fmt(&b, "%s%S_val_is(k, ke, \"%Q\", %d)", and, v->fn, e->s, (int)e->s.n);
        break;
    case E_PATTERN:
        sb_fmt(&b, "%s%S_val_match(k, ke, %S, s)", and, v->fn,
               schemac_matcher(v->rx, e->s));
        break;
    case E_PREFIX:
        sb_fmt(&b, "%si < %l", and, e->n);
        break;
    case E_CONTAINS:
        sb_fmt(&b, "%s%S(a, ae, depth + 1, s) == ae", and, fn_of(v, e->on));
        break;
    }
    return sb_done(&b, v->a);
}

// Evaluate conditions on the whole value before checking uncovered members or
// elements. The first pass already verified JSON syntax.
static void emit_unevaluated(V *v, const Assert *a)
{
    bool items = a->kind == A_ITEMS;
    sb_fmt(v->b, "    if (*%S_val_ws(p, q) == '%c') { // %s\n", v->fn, items ? '[' : '{',
           items ? "unevaluatedItems" : "unevaluatedProperties");
    if (a->n_conds) sb_cstr(v->b, "        uint64_t took = 0;\n");
    for (int32_t c = 0; c < a->n_conds; c++)
        sb_fmt(v->b, "        if (%S(p, q, depth, s) == q) took |= UINT64_C(%S);\n",
               fn_of(v, a->conds[c]), val_hex64(v, UINT64_C(1) << c));
    if (items)
        sb_fmt(v->b, "        int64_t i = 0;\n"
                     "        for (const char *a = %S_val_ws(%S_val_ws(p, q) + 1, q);"
                     " *a != ']'; i++) {\n",
               v->fn, v->fn);
    else
        sb_fmt(v->b, "        for (const char *k = %S_val_ws(%S_val_ws(p, q) + 1, q);"
                     " *k == '\"'; ) {\n"
                     "            const char *ke = %S_val_str_end(k, q);\n"
                     "            const char *a  = %S_val_ws(%S_val_ws(ke, q) + 1, q);\n",
               v->fn, v->fn, v->fn, v->fn, v->fn);
    sb_fmt(v->b, "            const char *ae = %S_val_end(a, q, depth + 1);\n", v->fn);
    if (a->n_evals) {
        sb_cstr(v->b, "            if (!(");
        for (int32_t i = 0; i < a->n_evals; i++)
            sb_fmt(v->b, "%s(%S)", i ? " ||\n                  " : "",
                   evaluates(v, &a->evals[i]));
        sb_cstr(v->b, ") &&\n                ");
    } else {
        sb_cstr(v->b, "            if (");
    }
    sb_fmt(v->b, "%S(a, ae, depth + 1, s) != ae) return NULL;\n", fn_of(v, a->on));
    sb_fmt(v->b, "            %s = %S_val_ws(ae, q);\n"
                 "            if (*%s == ',') %s = %S_val_ws(%s + 1, q);\n"
                 "        }\n    }\n",
           items ? "a" : "k", v->fn, items ? "a" : "k", items ? "a" : "k", v->fn,
           items ? "a" : "k");
}

// Reuse the span delimited by the shape check for every assertion.
static void emit_asserts(V *v, TypeId id)
{
    Type *t = ir_at(v->ir, id);

    sb_fmt(v->b, "static const char *%S(const char *p, const char *end,"
                 " int depth, struct Arena *s)\n{\n", fn_of(v, id));
    sb_fmt(v->b, "    const char *q = %S(p, end, depth, s);\n", shape_of(v, id));
    sb_cstr(v->b, "    if (!q) return NULL;\n");
    for (int32_t i = 0; i < t->n_asserts; i++) {
        Assert *a = &t->asserts[i];
        switch (a->kind) {
        case A_NOT:
            sb_fmt(v->b, "    if (%S(p, q, depth, s) == q) return NULL; // not\n",
                   fn_of(v, a->on));
            break;
        case A_ALL:
            sb_fmt(v->b, "    if (%S(p, q, depth, s) != q) return NULL; // allOf\n",
                   fn_of(v, a->on));
            break;
        case A_IF: {
            Sb c = sb_new(v->a);
            sb_fmt(&c, "%S(p, q, depth, s) == q", fn_of(v, a->on));
            Str cond = sb_done(&c, v->a);
            if (a->then && a->else_)
                sb_fmt(v->b, "    if (%S ? %S(p, q, depth, s) != q : %S(p, q, depth, s) != q)"
                             " return NULL; // if\n",
                       cond, fn_of(v, a->then), fn_of(v, a->else_));
            else
                sb_fmt(v->b, "    if (%s(%S) && %S(p, q, depth, s) != q) return NULL; // if\n",
                       a->then ? "" : "!", cond, fn_of(v, a->then ? a->then : a->else_));
            break;
        }
        case A_CONTAINS:
            sb_fmt(v->b, "    if (*%S_val_ws(p, q) == '[') { // contains\n"
                         "        int64_t n = %S_val_count(%S_val_ws(p, q), q, depth + 1, s, %S);\n"
                         "        if (n < %l%s) return NULL;\n    }\n",
                   v->fn, v->fn, v->fn, fn_of(v, a->on), a->min,
                   a->max < 0 ? "" : fmt_max(v->a, a->max));
            break;
        case A_NAMES:
            sb_fmt(v->b, "    if (!%S_val_names(p, q, depth, %S, s)) return NULL;"
                         " // propertyNames\n",
                   v->fn, fn_of(v, a->on));
            break;
        case A_PROPS:
        case A_ITEMS:
            emit_unevaluated(v, a);
            break;
        }
    }
    sb_cstr(v->b, "    return q;\n}\n\n");
}

static void validate_body(V *v, TypeId id)
{
    Type *t = ir_at(v->ir, id);

    sb_fmt(v->b, "static const char *%S(const char *p, const char *end,"
                 " int depth, struct Arena *s)\n{\n",
           t->n_asserts ? shape_of(v, id) : fn_of(v, id));
    switch (t->kind) {
    case T_BOOL:
    case T_NULL:
    case T_INT:
    case T_NUM:
    case T_STR:
    case T_BYTES:
    case T_ENUM:
        sb_cstr(v->b, "    (void)depth, (void)s;\n");
        break;
    case T_RAW:
        sb_cstr(v->b, "    (void)s;\n");
        break;
    case T_STRUCT: // a struct of rules alone reaches no helper
        if (!t->st.n && !t->st.n_routes && t->st.extra == NO_TYPE)
            sb_cstr(v->b, "    (void)s;\n");
        break;
    default:
        break;
    }
    sb_fmt(v->b, "    p = %S_val_ws(p, end);\n", v->fn);

    switch (t->kind) {
    case T_BOOL:
        if (t->boo.has_only) {
            int n = t->boo.only ? 4 : 5;
            sb_fmt(v->b, "    return end - p >= %d && memcmp(p, \"%s\", %d)"
                         " == 0 ? p + %d : NULL;\n",
                   n, t->boo.only ? "true" : "false", n, n);
            break;
        }
        sb_cstr(v->b, "    if (end - p >= 4 && memcmp(p, \"true\", 4) == 0)"
                      " return p + 4;\n");
        sb_cstr(v->b, "    if (end - p >= 5 && memcmp(p, \"false\", 5) == 0)"
                      " return p + 5;\n");
        sb_cstr(v->b, "    return NULL;\n");
        break;
    case T_NULL:
        sb_cstr(v->b, "    return end - p >= 4 && memcmp(p, \"null\", 4) == 0"
                      " ? p + 4 : NULL;\n");
        break;
    case T_INT:   validate_int(v, id);    break;
    case T_NUM:   validate_num(v, id);    break;
    case T_STR:
    case T_BYTES: validate_str(v, id);    break;
    case T_ENUM:  validate_enum(v, id);   break;
    case T_RAW:    validate_raw(v, id);    break;
    case T_ARRAY:  validate_array(v, id);  break;
    case T_TUPLE:  validate_tuple(v, id);  break;
    case T_MAP:    validate_map(v, id);    break;
    case T_STRUCT: validate_struct(v, id); break;
    case T_UNION:  validate_union(v, id);  break;
    }
    sb_cstr(v->b, "}\n\n");
    if (t->n_asserts) emit_asserts(v, id);
}

// Validators for want[id] preserve input and release scratch space.
static void emit_validators(Ir *ir, Arena *a, Sb *b, Patterns rx, const bool *want)
{
    V v = {
        .ir    = ir, .a = a, .b = b,
        .fn    = schemac_names(ir, a).fn,
        .rx    = rx,
        .seen  = New(a, bool, ir->n),
        .order = New(a, TypeId, ir->n),
    };
    for (TypeId id = 1; id < (TypeId)ir->n; id++)
        if (want[id]) reach(&v, id);
    if (!v.n) return;

    sb_cstr(b, "// Span validators\n\n");
    for (int32_t k = 0; k < v.n; k++) {
        TypeId id = v.order[k];
        sb_fmt(b, "static const char *%S(const char *p, const char *end, int depth,"
                  " struct Arena *s);\n", fn_of(&v, id));
        if (ir_at(ir, id)->n_asserts)
            sb_fmt(b, "static const char *%S(const char *p, const char *end,"
                      " int depth, struct Arena *s);\n", shape_of(&v, id));
    }
    sb_ch(b, '\n');
    for (int32_t k = 0; k < v.n; k++) validate_body(&v, v.order[k]);

    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        if (!want[id]) continue;
        Type *t = ir_at(ir, id);
        sb_fmt(b, "// Validate %s%S.\n", t->name.n ? "a " : "",
               t->name.n ? t->name : t->path);
        sb_fmt(b, "[[maybe_unused]] static bool %S(const char *p, uint32_t n,"
                  " struct Arena *s)\n{\n", schemac_validator(a, v.fn, id));
        sb_fmt(b, "    const char *end = p + n, *q = %S(p, end, 0, s);\n",
               fn_of(&v, id));
        sb_fmt(b, "    return q && %S_val_ws(q, end) == end;\n}\n\n", v.fn);
    }
}

// --- decoding ----------------------------------------------------------------
//
// Emit one decoder per named type; decode unnamed types inline.

typedef struct {
    Ir      *ir;
    Arena   *a;
    Sb      *b;
    Patterns rx;
    Str      tag, screaming, fn, mac, ty, lower;
    // Track enclosing objects only if a union chooser can read siblings.
    bool   choosers;
    // Number labels per function because a function can inline the same type twice.
    int32_t label;
    int32_t loops; // open loops over elements, whose indices must differ
} D;

static void decode_into(D *d, TypeId id, Str lv, const char *ind, bool fresh);
static void decode_member(D *d, TypeId id, bool boxed, Str lv, const char *ind,
                          bool fresh);

// --- decoding: helpers -------------------------------------------------------

// The pointer p of a "(*p)" lvalue, or an empty Str for any other lvalue.
static Str schemac_deref(Str lv)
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
static Str schemac_fill(Arena *a, const char *f, Str x, Str y)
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
static Str schemac_dot(Arena *a, Str lv)
{
    Str p = schemac_deref(lv);
    return p.n ? schemac_fill(a, "$->", p, (Str){0}) : schemac_fill(a, "$.", lv, (Str){0});
}

// The index of a new loop, inside those already open.
static Str schemac_loop_index(Arena *a, int32_t loops)
{
    if (!loops) return S("i");
    Sb b = sb_new(a);
    sb_fmt(&b, "i%d", (int)loops);
    return sb_done(&b, a);
}

static Str fmt(D *d, const char *f, Str x, Str y) { return schemac_fill(d->a, f, x, y); }
static Str dot(D *d, Str lv)                      { return schemac_dot(d->a, lv); }
static Str loop_index(D *d)                       { return schemac_loop_index(d->a, d->loops); }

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
    return fmt(d, "$_dec_@", d->fn, schemac_bare(d->ir, t->name));
}

static Str addr(D *d, Str lv)
{
    Str p = schemac_deref(lv);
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

// Keep the string s, whose text lies in the input, NUL-terminated.
static void store_text(D *d, const Type *t, Str lv, Str s, const char *ind)
{
    if (t->kind == T_BYTES && t->cap)
        sb_fmt(d->b, "%s%S.n = %S_bytes_into(%S, %S.v, sizeof %S.v);\n", ind, lv,
               d->fn, s, lv, lv);
    else if (t->kind == T_BYTES)
        sb_fmt(d->b, "%s%S = %S_b64(%S);\n", ind, lv, d->fn, s);
    else if (t->cap)
        sb_fmt(d->b, "%s%S_str_into(%S, %S, sizeof %S);\n", ind, d->fn, s, lv, lv);
    else
        sb_fmt(d->b, "%s%S = %S.p;\n", ind, lv, s);
}

static bool num_checked(const Type *t)
{
    return t->num.has_min || t->num.has_max || t->num.has_emin || t->num.has_emax ||
           t->num.mult || t->num.n_allowed;
}

static void or_int(Sb *c, Str v, const char *op, Wide n)
{
    sb_fmt(c, "%s%S %s ", c->len ? " || " : "", v, op);
    schemac_int(c, n);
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
        schemac_int(&c, t->num.ints[i]);
    }
    check(d, ind, c.len ? sb_done(&c, d->a) : S("true"), S("d->p"), "ENUM");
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
        sb_fmt(d->b, "%s{\n%sstruct Schemac__Str s = %S_str(d);\n", ind, in, d->fn);
        Sb c = sb_new(d->a);
        if (t->str.min_len > 0)
            sb_fmt(&c, "s.n < %l || %S_cp_count(d, s, %l) < %l",
                   t->str.min_len, d->fn, t->str.min_len, t->str.min_len);
        if (max)
            sb_fmt(&c, "%s(s.n > %l && %S_cp_count(d, s, %l) > %l)",
                   t->str.min_len > 0 ? " || " : "", t->str.max_len, d->fn,
                   t->str.max_len + 1, t->str.max_len);
        if (c.len) check(d, in, sb_done(&c, d->a), S("s.p"), "RANGE");
        if (t->str.pattern.n)
            check(d, in, fmt(d, "!$(s.p, s.n)", schemac_matcher(d->rx, t->str.pattern),
                             (Str){0}), S("s.p"), "PATTERN");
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
        sb_fmt(d->b, "%s{\n%sstruct Schemac__Str s = %S_str(d);\n", ind, in, d->fn);
        Sb c = sb_new(d->a);
        if (t->str.min_len > 0) sb_fmt(&c, "s.n < %l", t->str.min_len);
        if (t->str.has_max_len)
            sb_fmt(&c, "%ss.n > %l", c.len ? " || " : "", t->str.max_len);
        if (c.len) check(d, in, sb_done(&c, d->a), S("s.p"), "RANGE");
        if (t->str.pattern.n)
            check(d, in, fmt(d, "!$(s.p, s.n)", schemac_matcher(d->rx, t->str.pattern),
                             (Str){0}), S("s.p"), "PATTERN");
        store_text(d, t, lv, S("s"), in);
        sb_fmt(d->b, "%s}\n", ind);
        return;
    }
    case T_RAW:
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
        if (schemac_raw_checked(t))
            check(d, ind, fmt(d, "!$(@.p, @.n, d->scratch)",
                              schemac_validator(d->a, d->fn, id), lv),
                  fmt(d, "$.p", lv, (Str){0}), "SCHEMA");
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
        sb_fmt(d->b, "%s%s.n == %d", n > 1 ? "(" : "", s, (int)v.n);
        if (byte >= 0) sb_fmt(d->b, " && %s.p[%d] == '%Q'", s, (int)byte, (Str){&v.p[byte], 1});
        sb_fmt(d->b, byte == -2 ? " && memcmp(%s.p, \"%Q\", %d) == 0"
                                : " && schemac__spells(%s.p, \"%Q\", %d)", s, v, (int)v.n);
        if (n > 1) sb_ch(d->b, ')');
    }
    sb_ch(d->b, ')');
}

static void decode_enum(D *d, TypeId id, Str lv, const char *ind)
{
    Type *t  = ir_at(d->ir, id);
    Str   up = schemac_screaming(d->a, schemac_bare(d->ir, t->name));

    sb_fmt(d->b, "%sstruct Schemac__Str s = %S_str(d);\n", ind, d->fn);

    // Use object-key dispatch planning for enum constants.
    int32_t byte = ir_min_byte(t->en.values, t->en.n);
    for (int32_t i = 0; i < t->en.n; i++) {
        Str v = t->en.values[i];
        sb_fmt(d->b, "%s%sif (", ind, i ? "else " : "");
        spells(d, "s", &v, 1, byte, ind);
        sb_fmt(d->b, "\n%s    %S = %S%S_%S;\n", ind, lv, d->tag, up, t->en.names[i]);
    }
    sb_fmt(d->b, "%selse\n%s    %S_FAIL(s.p, %S_ERR_ENUM);\n", ind, ind, d->mac,
           d->screaming);
}

// --- decoding: containers ----------------------------------------------------

// Reject what storage in place cannot hold, even in trusted input: it would be
// written past the end.
static void check_capacity(D *d, const Type *t, const char *ind)
{
    if (t->cap)
        sb_fmt(d->b, "%sif (n > %l) %S_FAIL(d->p, %S_ERR_RANGE);\n", ind, t->cap,
               d->mac, d->screaming);
}

// Hold the count n to the schema's bounds, hi < 0 for none, less what the
// capacity has checked.
static void check_bounds(D *d, int64_t lo, int64_t hi, int64_t cap, const char *ind)
{
    if (cap && hi == cap) hi = -1;
    if (lo <= 0 && hi < 0) return;
    Sb c = sb_new(d->a);
    if (lo == hi) {
        sb_fmt(&c, "n != %l", lo);
    } else if (hi >= 0 && lo > hi) {
        sb_cstr(&c, "true");
    } else {
        if (lo > 0)            sb_fmt(&c, "n < %l", lo);
        if (lo > 0 && hi >= 0) sb_cstr(&c, " || ");
        if (hi >= 0)           sb_fmt(&c, "n > %l", hi);
    }
    check(d, ind, sb_done(&c, d->a), S("d->p"), "RANGE");
}

// Compare the raw elements, before any of them is unescaped.
static void check_unique(D *d, const Type *t, const char *ind)
{
    if (t->arr.unique)
        check(d, ind, fmt(d, "!$_unique_items(d)", d->fn, (Str){0}), S("d->p"),
              "DUPLICATE");
}

// The elements, once their count is known and there is room for them.
static void decode_elements(D *d, const Type *t, Str v, Str count, const char *ind)
{
    Str i    = loop_index(d);
    Str deep = fmt(d, "$    ", str_from(ind), (Str){0});
    sb_fmt(d->b, "%s%S_byte(d, '[');\n", ind, d->fn);
    sb_fmt(d->b, "%sfor (uint32_t %S = 0; %S < %S; %S++) {\n", ind, i, i, count, i);
    sb_fmt(d->b, "%s    if (%S) %S_byte(d, ',');\n", ind, i, d->fn);
    d->loops++;
    decode_member(d, t->arr.elem, t->boxed, fmt(d, "$[@]", v, i), deep.p, true);
    d->loops--;
    sb_fmt(d->b, "%s    schemac__ws(d);\n", ind);
    sb_fmt(d->b, "%s}\n", ind);
    sb_fmt(d->b, "%sschemac__ws(d);\n", ind);
    sb_fmt(d->b, "%s%S_byte(d, ']');\n", ind, d->fn);
}

static void decode_array(D *d, TypeId id, Str lv, const char *ind)
{
    Type *t = ir_at(d->ir, id);
    Str   m = dot(d, lv);

    if (t->exact) {
        Sb n = sb_new(d->a);
        sb_i64(&n, t->cap);
        sb_fmt(d->b, "%sif (%S_count(d) != %l) %S_FAIL(d->p, %S_ERR_RANGE);\n", ind,
               d->fn, t->cap, d->mac, d->screaming);
        check_unique(d, t, ind);
        decode_elements(d, t, schemac_c_array(t) ? lv : fmt(d, "$v", m, (Str){0}),
                        sb_done(&n, d->a), ind);
        return;
    }

    sb_fmt(d->b, "%suint32_t n = %S_count(d);\n", ind, d->fn);
    check_capacity(d, t, ind);
    check_bounds(d, t->arr.min_items, t->arr.max_items, t->cap, ind);
    check_unique(d, t, ind);
    sb_fmt(d->b, "%s%Sn = n;\n", ind, m);
    // Allocate even empty arrays to distinguish [] from absence.
    if (!t->cap) {
        Type *e = ir_at(d->ir, t->arr.elem);
        sb_fmt(d->b, "%s%Sv = %S_NEW(d->data, ", ind, m, d->mac);
        if (schemac_c_array(e)) sb_fmt(d->b, "__typeof__(*%Sv)", m);
        else schemac_emit_ref(d->ir, d->b, t->arr.elem, ind);
        sb_cstr(d->b, ", n);\n");
    }
    decode_elements(d, t, fmt(d, "$v", m, (Str){0}), S("n"), ind);
}

// Decode prefixItems positionally and remaining items into the permitted tail.
static void decode_tuple(D *d, TypeId id, Str lv, const char *ind)
{
    Type *t    = ir_at(d->ir, id);
    Str   m    = dot(d, lv);
    Str   p    = schemac_deref(lv);
    Str   deep = fmt(d, "$    ", str_from(ind), (Str){0});

    // Without validation, only the tail and a short prefix need the count, and a
    // recursive tuple the scan's limit on depth.
    bool rest = t->tup.rest != NO_TYPE, brief = schemac_short(t);
    if (brief) sb_fmt(d->b, "%smemset(%S, 0, sizeof *%S);\n", ind, p, p);
    sb_fmt(d->b, rest || brief || t->in_cycle
                               ? "%suint32_t n = %S_count(d);\n"
                               : "%suint32_t n = SCHEMAC_VALIDATE ? %S_count(d) : 0;\n",
           ind, d->fn);
    int64_t lo = t->tup.min_items == t->tup.n ? 0 : t->tup.min_items;
    int64_t hi = t->tup.has_max_items ? t->tup.max_items : -1;
    if (t->tup.closed && (hi < 0 || hi > t->tup.n)) hi = t->tup.n;
    if (!brief) {
        Sb c = sb_new(d->a);
        sb_fmt(&c, "n < %d", (int)t->tup.n);
        check(d, ind, sb_done(&c, d->a), S("d->p"), "MISSING");
    }
    check_bounds(d, lo, hi, 0, ind);
    if (t->tup.unique)
        check(d, ind, fmt(d, "!$_unique_items(d)", d->fn, (Str){0}), S("d->p"),
              "DUPLICATE");
    if (brief && t->tup.closed)
        sb_fmt(d->b, "%s%Sn = n;\n", ind, m);
    else if (brief)
        sb_fmt(d->b, "%s%Sn = n < %d ? n : %d;\n", ind, m, (int)t->tup.n, (int)t->tup.n);
    sb_fmt(d->b, "%sschemac__ws(d);\n", ind);
    sb_fmt(d->b, "%s%S_byte(d, '[');\n", ind, d->fn);
    if (t->tup.min_items <= 0) sb_fmt(d->b, "%sschemac__ws(d);\n", ind);

    for (int32_t i = 0; i < t->tup.n; i++) {
        bool        maybe = i >= t->tup.min_items;
        const char *in    = maybe ? deep.p : ind;
        if (maybe) sb_fmt(d->b, "%sif (n > %d) {\n", ind, (int)i);
        if (i) sb_fmt(d->b, "%s%S_byte(d, ',');\n", in, d->fn);
        Field *f = &t->tup.fields[i];
        decode_member(d, f->type, f->boxed, fmt(d, "$@", m, f->cname), in, maybe);
        sb_fmt(d->b, "%sschemac__ws(d);\n", in);
        if (maybe) sb_fmt(d->b, "%s}\n", ind);
    }

    if (rest) {
        if (brief) sb_fmt(d->b, "%s%Srest.n = n > %d ? n - %d : 0;\n", ind, m,
                          (int)t->tup.n, (int)t->tup.n);
        else       sb_fmt(d->b, "%s%Srest.n = n - %d;\n", ind, m, (int)t->tup.n);
        sb_fmt(d->b, "%s%Srest.v = %S_NEW(d->data, __typeof__(*%Srest.v), %Srest.n);\n",
               ind, m, d->mac, m, m);
        sb_fmt(d->b, "%sfor (uint32_t i = 0; i < %Srest.n; i++) {\n", ind, m);
        sb_fmt(d->b, "%s    %S_byte(d, ',');\n", ind, d->fn);
        d->loops++;
        decode_into(d, t->tup.rest, fmt(d, "$rest.v[i]", m, (Str){0}), deep.p, true);
        d->loops--;
        sb_fmt(d->b, "%s    schemac__ws(d);\n", ind);
        sb_fmt(d->b, "%s}\n", ind);
    } else if (!t->tup.closed) { // with no items, anything may follow
        sb_fmt(d->b, "%swhile (d->p < d->end && *d->p == ',') {\n", ind);
        sb_fmt(d->b, "%s    d->p++;\n%s    %S_skip(d);\n%s    schemac__ws(d);\n%s}\n",
               ind, ind, d->fn, ind, ind);
    }

    sb_fmt(d->b, "%s%S_byte(d, ']');\n", ind, d->fn);
}

// Open maps skip unmatched keys, so count only matches.
static void decode_map(D *d, TypeId id, Str lv, const char *ind)
{
    Type *t     = ir_at(d->ir, id);
    Str   m     = dot(d, lv);
    Str   deep  = fmt(d, "$    ", str_from(ind), (Str){0});
    bool  sieve = t->map.key.n && !t->map.closed;
    Str   i     = loop_index(d);
    Str   at    = fmt(d, sieve ? "$v[@n]" : "$v[@]", m, sieve ? m : i);

    sb_fmt(d->b, "%suint32_t n = %S_count(d);\n", ind, d->fn);
    if (!sieve) check_capacity(d, t, ind);
    check_bounds(d, t->map.min_props, t->map.max_props, sieve ? 0 : t->cap, ind);
    sb_fmt(d->b, "%s%Sn = %s;\n", ind, m, sieve ? "0" : "n");
    if (!t->cap)
        sb_fmt(d->b, "%s%Sv = %S_NEW(d->data, __typeof__(*%Sv), n);\n",
               ind, m, d->mac, m);
    sb_fmt(d->b, "%s%S_byte(d, '{');\n", ind, d->fn);
    sb_fmt(d->b, "%sfor (uint32_t %S = 0; %S < n; %S++) {\n", ind, i, i, i);
    sb_fmt(d->b, "%s    if (%S) %S_byte(d, ',');\n", ind, i, d->fn);
    if (!t->map.key.n) {
        sb_fmt(d->b, "%s    %S.k = %S_str(d).p;\n", ind, at, d->fn);
    } else {
        Str re = schemac_matcher(d->rx, t->map.key);
        sb_fmt(d->b, "%s    struct Schemac__Str k = %S_str(d);\n", ind, d->fn);
        if (sieve) {
            sb_fmt(d->b, "%s    schemac__ws(d);\n", ind);
            sb_fmt(d->b, "%s    %S_byte(d, ':');\n", ind, d->fn);
            sb_fmt(d->b, "%s    if (!%S(k.p, k.n)) {\n", ind, re);
            sb_fmt(d->b, "%s        %S_skip(d);\n", ind, d->fn);
            sb_fmt(d->b, "%s        schemac__ws(d);\n", ind);
            sb_fmt(d->b, "%s        continue;\n%s    }\n", ind, ind);
            if (t->cap)
                sb_fmt(d->b, "%s    if (%Sn == %l) %S_FAIL(k.p, %S_ERR_RANGE);\n", ind, m,
                       t->cap, d->mac, d->screaming);
        } else {
            check(d, deep.p, fmt(d, "!$(k.p, k.n)", re, (Str){0}), S("k.p"), "UNKNOWN");
        }
        sb_fmt(d->b, "%s    %S.k = k.p;\n", ind, at);
    }
    if (!sieve) {
        sb_fmt(d->b, "%s    schemac__ws(d);\n", ind);
        sb_fmt(d->b, "%s    %S_byte(d, ':');\n", ind, d->fn);
    }
    d->loops++;
    decode_member(d, t->map.val, t->boxed, fmt(d, "$.v", at, (Str){0}), deep.p, true);
    d->loops--;
    if (sieve) sb_fmt(d->b, "%s    %Sn++;\n", ind, m);
    sb_fmt(d->b, "%s    schemac__ws(d);\n", ind);
    sb_fmt(d->b, "%s}\n", ind);
    sb_fmt(d->b, "%sschemac__ws(d);\n", ind);
    sb_fmt(d->b, "%s%S_byte(d, '}');\n", ind, d->fn);
}

// --- decoding: objects -------------------------------------------------------

// Even trusted input can contain undeclared keys with the same hash.
static bool admits_undeclared(const Type *t)
{
    return !t->st.closed || t->st.n_routes;
}

// Check every matching pattern before decoding overwrites the value.
static void decode_held(D *d, const Type *t, int32_t from, Str name, const char *ind)
{
    for (int32_t j = from; j < t->st.n_routes; j++) {
        Route *r = &t->st.routes[j];
        if (!schemac_held(d->ir, d->a, t, j)) continue;
        if (name.p && !rx_matches(d->a, r->pattern, name)) continue;
        if (name.p) sb_fmt(d->b, "%sif (SCHEMAC_VALIDATE) {\n", ind);
        else        sb_fmt(d->b, "%sif (SCHEMAC_VALIDATE && %S(k.p, k.n)) {\n", ind,
                           schemac_matcher(d->rx, r->pattern));
        sb_fmt(d->b, "%s    struct %SMark here = %S_mark(d);\n", ind, d->ty, d->fn);
        sb_fmt(d->b, "%s    struct Raw span = %S_raw(d);\n", ind, d->fn);
        sb_fmt(d->b, "%s    %S_release(d, here);\n", ind, d->fn);
        sb_fmt(d->b, "%s    if (!%S(span.p, span.n, d->scratch))"
                     " %S_FAIL(span.p, %S_ERR_SCHEMA);\n",
               ind, schemac_validator(d->a, d->fn, r->type), d->mac, d->screaming);
        sb_fmt(d->b, "%s}\n", ind);
    }
}

static void skip_checked(D *d, const Field *f, const char *ind)
{
    if (ir_accepts_any(d->ir, f->type)) {
        sb_fmt(d->b, "%s%S_skip(d);\n", ind, d->fn);
        return;
    }
    if (f->nullable) sb_fmt(d->b, "%sif (!%S_is_null(d)) {\n", ind, d->fn);
    else             sb_fmt(d->b, "%s{\n", ind);
    const char *in = fmt(d, "$    ", str_from(ind), (Str){0}).p;
    sb_fmt(d->b, "%sstruct Raw span = %S_raw(d);\n", in, d->fn);
    check(d, in, fmt(d, "!$(span.p, span.n, d->scratch)",
                     schemac_validator(d->a, d->fn, f->type), (Str){0}),
          S("span.p"), "SCHEMA");
    sb_fmt(d->b, "%s}\n", ind);
}

static void key_arm(D *d, Type *t, Str m, Str unknown, int32_t j,
                    const char *in, bool fresh)
{
    Field *f = &t->st.fields[j];
    sb_fmt(d->b, admits_undeclared(t)
                     ? "%sif (memcmp(k.p, \"%Q\", %d) != 0) goto %S;\n"
                     : "%sif (!schemac__spells(k.p, \"%Q\", %d)) goto %S;\n",
           in, f->json, (int)f->json.n, unknown);
    sb_fmt(d->b, "%s%S_ONCE(seen, %d, %d, k.p);\n", in, d->mac, j / 64, j % 64);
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

    if (schemac_wants_has(d->ir, f))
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
        sb_fmt(d->b, "%sif (k.p[%d] == '%Q') {\n", in, (int)at,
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
               schemac_screaming(d->a, schemac_bare(d->ir, t->name)), t->en.names[i]);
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
    Str     p     = schemac_deref(lv);
    int32_t label   = d->label++;
    Str     unknown = S("unknown");
    if (label) {
        Sb b = sb_new(d->a);
        sb_fmt(&b, "unknown_%d", (int)label);
        unknown = sb_done(&b, d->a);
    }

    int32_t n_required = 0;
    for (int32_t i = 0; i < t->st.n; i++) n_required += t->st.fields[i].required;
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
    // A chain of objects recurses as deep as its input goes, unless something
    // here has scanned it.
    if (t->in_cycle && !t->st.keep_raw && !t->st.n_routes && t->st.extra == NO_TYPE &&
        !d->choosers)
        sb_fmt(d->b, "%s%S_count(d); // no deeper than SCHEMAC_MAX_DEPTH\n", ind, d->fn);
    if (t->st.n)
        sb_fmt(d->b, "%suint64_t seen[%d] = {0};\n", ind, seen_words);
    Str    *dep_names   = NULL;
    int32_t n_dep_names = schemac_watched(d->a, t, &dep_names);
    if (n_dep_names) sb_fmt(d->b, "%suint64_t dep_seen = 0;\n", ind);
    if (t->st.has_min_props || t->st.has_max_props)
        sb_fmt(d->b, "%suint32_t n_props = 0;\n", ind);
    // Save the enclosing object for union choosers.
    if (d->choosers) {
        sb_fmt(d->b, "%sstruct Raw outer = d->obj;\n", ind);
        sb_fmt(d->b, "%sd->obj = %S_extent(d);\n", ind, d->fn);
    }
    sb_fmt(d->b, "%sfor (struct Schemac__Str k = %S_first_key(d); k.p; k = %S_next_key(d)) {\n",
           ind, d->fn, d->fn);
    // Read keys even without declared fields if dependencies reference them.
    bool keyless = !t->st.n && !t->st.n_routes && t->st.extra == NO_TYPE;
    if (keyless && t->st.closed)
        sb_fmt(d->b, "%s    if (SCHEMAC_VALIDATE) %S_FAIL(k.p, %S_ERR_UNKNOWN);\n",
               ind, d->mac, d->screaming);
    if (t->st.has_min_props || t->st.has_max_props)
        sb_fmt(d->b, "%s    n_props++;\n", ind);
    for (int32_t i = 0; i < n_dep_names; i++)
        sb_fmt(d->b, "%s    if (SCHEMAC_VALIDATE && k.n == %d && memcmp(k.p, \"%Q\", %d) == 0)\n"
                     "%s        dep_seen |= %S;\n",
               ind, (int)dep_names[i].n, dep_names[i], (int)dep_names[i].n, ind,
               hex64(d, UINT64_C(1) << i));
    const char *body = fmt(d, t->st.n ? "$        " : "$    ", str_from(ind),
                           (Str){0}).p;
    if (t->st.n) sb_fmt(d->b, "%s    switch (k.n) {\n", ind);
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
    if (t->st.n) sb_fmt(d->b, "%s    %S:\n", ind, unknown);

    // Store in the first matching pattern bag, then fall back to
    // additionalProperties. Routing also runs on trusted input.
    const char *tail = body;
    if (t->st.n_routes) {
        tail = fmt(d, "$    ", str_from(body), (Str){0}).p;
        for (int32_t i = 0; i < t->st.n_routes; i++) {
            Route *r = &t->st.routes[i];
            sb_fmt(d->b, "%s%sif (%S(k.p, k.n)) {\n", body, i ? "} else " : "",
                   schemac_matcher(d->rx, r->pattern));
            decode_held(d, t, i + 1, (Str){0}, tail);
            bag_put(d, r->type, m, r->cname, tail, true);
        }
        sb_fmt(d->b, "%s} else {\n", body);
    }
    if (t->st.extra != NO_TYPE) {
        bag_put(d, t->st.extra, m, S("extra"), tail, t->st.n_routes || !t->st.n);
    } else if (t->st.closed && !keyless) {
        sb_fmt(d->b, "%sif (SCHEMAC_VALIDATE) %S_FAIL(k.p, %S_ERR_UNKNOWN);\n",
               tail, d->mac, d->screaming);
        sb_fmt(d->b, "%s%S_skip(d);\n", tail, d->fn);
    } else {
        sb_fmt(d->b, "%s%S_skip(d);\n", tail, d->fn);
    }
    if (t->st.n_routes) sb_fmt(d->b, "%s}\n", body);
    if (t->st.n) sb_fmt(d->b, "%s    }\n", ind);

    sb_fmt(d->b, "%s}\n", ind);

    // Check required members at object close using the presence mask.
    if (n_required) {
        uint64_t *want = New(d->a, uint64_t, seen_words);
        for (int32_t i = 0; i < t->st.n; i++)
            if (t->st.fields[i].required) want[i / 64] |= UINT64_C(1) << (i % 64);

        sb_fmt(d->b, "%s//", ind);
        for (int32_t i = 0; i < t->st.n; i++) {
            if (!t->st.fields[i].required) continue;
            sb_ch(d->b, ' ');
            schemac_comment(d->b, t->st.fields[i].json);
        }
        sb_ch(d->b, '\n');
        for (int32_t w = 0; w < seen_words; w++) {
            if (!want[w]) continue;
            Sb c = sb_new(d->a);
            sb_fmt(&c, "(seen[%d] & %S) != %S", w, hex64(d, want[w]), hex64(d, want[w]));
            check(d, ind, sb_done(&c, d->a), S("d->p"), "MISSING");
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
            int32_t at = schemac_field_index(t, dep->need[j]);
            if (at >= 0) {
                want[at / 64] |= UINT64_C(1) << (at % 64);
                continue;
            }
            for (int32_t k = 0; k < n_dep_names; k++)
                if (str_eq(dep_names[k], dep->need[j]))
                    want_extra |= UINT64_C(1) << k;
        }

        int32_t on = schemac_field_index(t, dep->on);
        Sb      b  = sb_new(d->a);
        if (on >= 0) {
            sb_fmt(&b, "seen[%d] & %S", on / 64, hex64(d, UINT64_C(1) << (on % 64)));
        } else {
            int32_t at = 0;
            for (int32_t k = 0; k < n_dep_names; k++)
                if (str_eq(dep_names[k], dep->on)) at = k;
            sb_fmt(&b, "dep_seen & %S", hex64(d, UINT64_C(1) << at));
        }
        Str on_bit = sb_done(&b, d->a);

        sb_fmt(d->b, "%s// ", ind);
        schemac_comment(d->b, dep->on);
        sb_cstr(d->b, " needs");
        for (int32_t j = 0; j < dep->n_need; j++) {
            sb_ch(d->b, ' ');
            schemac_comment(d->b, dep->need[j]);
        }
        sb_ch(d->b, '\n');
        sb_fmt(d->b, "%sif (SCHEMAC_VALIDATE && %S) {\n", ind, on_bit);
        for (int32_t w = 0; w < seen_words; w++) {
            if (!want[w]) continue;
            Str mask = hex64(d, want[w]);
            sb_fmt(d->b, "%s    if ((seen[%d] & %S) != %S)"
                         " %S_FAIL(d->p, %S_ERR_MISSING);\n",
                   ind, w, mask, mask, d->mac, d->screaming);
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
            schemac_comment(d->b, t->st.need[i]);
        }
        sb_ch(d->b, '\n');
        check(d, ind, fmt(d, "(dep_seen & $) != $", hex64(d, need), (Str){0}), S("d->p"),
              "MISSING");
    }

    if (t->st.keep_raw) sb_fmt(d->b, "%s%S_keep_end(d);\n", ind, d->fn);
    if (d->choosers) sb_fmt(d->b, "%sd->obj = outer;\n", ind);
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

// Open a block that validates the original span, before in-place unescaping.
static void open_check(D *d, const char *ind)
{
    sb_fmt(d->b, "%sif (SCHEMAC_VALIDATE) {\n", ind);
    sb_fmt(d->b, "%s    struct %SMark here = %S_mark(d);\n", ind, d->ty, d->fn);
    sb_fmt(d->b, "%s    struct Raw span = %S_raw(d);\n", ind, d->fn);
    sb_fmt(d->b, "%s    %S_release(d, here);\n", ind, d->fn);
}

static void decode_rivals(D *d, const Type *t, int32_t i, const char *ind)
{
    bool any = false;
    for (int32_t j = 0; j < t->un.n; j++) {
        if (!ir_rivals(d->ir, t, i, j)) continue;
        if (!any) open_check(d, ind);
        if (any) sb_fmt(d->b, " ||\n%s        ", ind);
        else     sb_fmt(d->b, "%s    if (", ind);
        any = true;
        sb_fmt(d->b, "%S(span.p, span.n, d->scratch)",
               schemac_validator(d->a, d->fn, t->un.variants[j].type));
    }
    if (any)
        sb_fmt(d->b, ") %S_FAIL(span.p, %S_ERR_SCHEMA); // oneOf\n%s}\n",
               d->mac, d->screaming, ind);
}

static void decode_branch(D *d, TypeId id, int32_t i, Str lv, const char *ind,
                          bool fresh)
{
    Type    *t  = ir_at(d->ir, id);
    Variant *v  = &t->un.variants[i];
    Str      up = schemac_screaming(d->a, schemac_bare(d->ir, t->name));
    Str      m  = dot(d, lv);

    decode_rivals(d, t, i, ind);
    sb_fmt(d->b, "%s%Skind = %S%S_%S;\n", ind, m, d->tag, up,
           schemac_screaming(d->a, v->cname));
    decode_member(d, v->type, v->boxed,
                  fmt(d, "$@", m, schemac_branch(d->a, v)), ind, fresh);
}

// Among branches with all required keys, choose the unique one with the most
// matching declared keys.
static void emit_best_dispatch(D *d, TypeId id, Str lv, const char *ind,
                               const char *deep)
{
    Type *t = ir_at(d->ir, id);

    int32_t n_objs = 0;
    for (int32_t i = 0; i < t->un.n; i++)
        if (t->un.variants[i].tokens == (1u << 0)) n_objs++;

    for (int32_t pass = 0; pass < 2; pass++) {
        sb_fmt(d->b, "%sstatic const uint64_t %s[] = {", ind,
               pass ? "decl" : "need");
        int32_t at = 0;
        for (int32_t i = 0; i < t->un.n; i++) {
            Variant *v = &t->un.variants[i];
            if (v->tokens != (1u << 0)) continue;
            uint64_t all  = t->un.n_keys == 64 ? ~UINT64_C(0)
                                               : (UINT64_C(1) << t->un.n_keys) - 1;
            uint64_t mask = pass ? ~v->deny & all : v->need;
            sb_fmt(d->b, "%sUINT64_C(%l)", at++ ? ", " : "", (int64_t)mask);
        }
        sb_cstr(d->b, "};\n");
    }

    sb_fmt(d->b, "%suint32_t best = %d, score = 0, ties = 0;\n", ind, n_objs);
    sb_fmt(d->b, "%sfor (uint32_t i = 0; i < %d; i++) {\n", ind, n_objs);
    sb_fmt(d->b, "%s    if ((need[i] & ~have) != 0) continue;\n", ind);
    sb_fmt(d->b, "%s    uint32_t s = %S_bits(have & decl[i]);\n", ind, d->fn);
    sb_fmt(d->b, "%s    if (best == %d || s > score) {\n"
                 "%s        best = i, score = s, ties = 0;\n"
                 "%s    } else if (s == score) ties++;\n%s}\n",
           ind, n_objs, ind, ind, ind);

    sb_fmt(d->b, "%sif (ties) %S_FAIL(d->p, %S_ERR_AMBIGUOUS);\n", ind, d->mac,
           d->screaming);
    sb_fmt(d->b, "%sswitch (best) {\n", ind);
    int32_t at = 0;
    for (int32_t i = 0; i < t->un.n; i++) {
        if (t->un.variants[i].tokens != (1u << 0)) continue;
        sb_fmt(d->b, "%scase %d:\n", ind, at++);
        decode_branch(d, id, i, lv, deep, false);
        sb_fmt(d->b, "%s    break;\n", ind);
    }
    sb_fmt(d->b, "%sdefault: %S_FAIL(d->p, %S_ERR_AMBIGUOUS);\n%s}\n", ind,
           d->mac, d->screaming, ind);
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

static void decode_object_branches(D *d, TypeId id, Str lv, const char *ind)
{
    Type *t    = ir_at(d->ir, id);
    Str   deep = fmt(d, "$    ", str_from(ind), (Str){0});

    if (t->un.disc == DISC_TAG) {
        // Probe the shared member for a nested tag, then rewind.
        if (t->un.nest_key.n) {
            sb_fmt(d->b, "%sstruct Schemac__Str tag = {};\n%s{\n", ind, ind);
            sb_fmt(d->b, "%s    struct %SMark here = %S_mark(d);\n", ind,
                   d->ty, d->fn);
            sb_fmt(d->b, "%s    if (%S_enter(d, \"%Q\", %d))\n"
                         "%s        tag = %S_peek_tag(d, \"%Q\", %d);\n",
                   ind, d->fn, t->un.nest_key, (int)t->un.nest_key.n,
                   ind, d->fn, t->un.disc_prop, (int)t->un.disc_prop.n);
            sb_fmt(d->b, "%s    %S_release(d, here);\n%s}\n", ind, d->fn, ind);
        } else {
            sb_fmt(d->b, "%sstruct Schemac__Str tag = %S_peek_tag(d, \"%Q\", %d);\n",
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

    // Required and forbidden keys are disjoint, so one mask tests both.
    sb_fmt(d->b, "%sstatic const char *const keys[] = {", ind);
    for (int32_t k = 0; k < t->un.n_keys; k++)
        sb_fmt(d->b, "%s\"%Q\"", k ? ", " : "", t->un.keys[k]);
    sb_cstr(d->b, "};\n");
    sb_fmt(d->b, "%sstatic const uint32_t lens[] = {", ind);
    for (int32_t k = 0; k < t->un.n_keys; k++)
        sb_fmt(d->b, "%s%d", k ? ", " : "", (int)t->un.keys[k].n);
    sb_cstr(d->b, "};\n");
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

    if (t->un.disc == DISC_BEST) {
        emit_best_dispatch(d, id, lv, ind, deep.p);
        return;
    }

    for (int32_t i = 0; i < t->un.n; i++) {
        Variant *v = &t->un.variants[i];
        if (v->tokens != (1u << 0)) continue;
        sb_fmt(d->b, "%sif ((have & %S) == %S) {\n", ind,
               hex64(d, v->need | v->deny), hex64(d, v->need));
        decode_branch(d, id, i, lv, deep.p, true);
        sb_fmt(d->b, "%s    return;\n%s}\n", ind, ind);
    }
    sb_fmt(d->b, "%s%S_FAIL(d->p, %S_ERR_AMBIGUOUS);\n", ind, d->mac, d->screaming);
}

static Str chooser_name(D *d, const Type *t)
{
    return fmt(d, "$_CHOOSE_@", d->screaming,
               schemac_screaming(d->a, schemac_bare(d->ir, t->name)));
}

// Rewind after probing so the chosen decoder can reread the value.
static void emit_chooser(D *d, TypeId id, Str lv, const char *ind, Str chooser)
{
    Type *t    = ir_at(d->ir, id);
    Str   deep = fmt(d, "$    ", str_from(ind), (Str){0});

    // Keep the helper name in the generated comment. Runtime pruning depends on
    // it.
    sb_fmt(d->b, "%s// %S(span, d) selects a branch from the raw value.\n"
                 "%s// %S_member(d, \"k\", 1) reads sibling k.\n",
           ind, chooser, ind, d->lower);
    sb_fmt(d->b, "%sstruct %SMark here = %S_mark(d);\n", ind, d->ty, d->fn);
    sb_fmt(d->b, "%sstruct Raw span = %S_raw(d);\n", ind, d->fn);
    sb_fmt(d->b, "%s(void)span;\n", ind);
    sb_fmt(d->b, "%s%S_release(d, here);\n", ind, d->fn);
    sb_fmt(d->b, "%sswitch (%S(span, d)) {\n", ind, chooser);
    for (int32_t i = 0; i < t->un.n; i++) {
        sb_fmt(d->b, "%scase %S%S_%S:\n", ind, d->tag,
               schemac_screaming(d->a, schemac_bare(d->ir, t->name)),
               schemac_screaming(d->a, t->un.variants[i].cname));
        decode_branch(d, id, i, lv, deep.p, false);
        sb_fmt(d->b, "%s    return;\n", ind);
    }
    sb_fmt(d->b, "%s}\n", ind);
}

static void decode_union_dispatch(D *d, TypeId id, Str lv, const char *ind);

// Unions are always named, so this is the whole body of their decoder.
static void decode_union(D *d, TypeId id, Str lv, const char *ind)
{
    Type *t = ir_at(d->ir, id);

    // Allow callers to override heuristic choices.
    if (t->un.disc == DISC_BEST) {
        Str chooser = chooser_name(d, t);
        sb_fmt(d->b, "#ifdef %S\n", chooser);
        emit_chooser(d, id, lv, ind, chooser);
        sb_fmt(d->b, "%s%S_FAIL(d->p, %S_ERR_AMBIGUOUS);\n", ind, d->mac, d->screaming);
        sb_cstr(d->b, "#else\n");
        decode_union_dispatch(d, id, lv, ind);
        sb_cstr(d->b, "#endif\n");
        return;
    }

    decode_union_dispatch(d, id, lv, ind);
}

static void decode_union_dispatch(D *d, TypeId id, Str lv, const char *ind)
{
    Type *t    = ir_at(d->ir, id);
    Str   deep = fmt(d, "$    ", str_from(ind), (Str){0});

    if (t->un.disc == DISC_NONE) {
        // Identical key sets require a caller-supplied chooser.
        Str chooser = chooser_name(d, t);
        sb_fmt(d->b, "#ifdef %S\n", chooser);
        emit_chooser(d, id, lv, ind, chooser);
        sb_fmt(d->b, "%s%S_FAIL(d->p, %S_ERR_AMBIGUOUS);\n", ind, d->mac, d->screaming);
        sb_cstr(d->b, "#else\n");
        sb_fmt(d->b, "%s(void)d; (void)%S;\n", ind, addr(d, lv));
        sb_fmt(d->b, "%s%S_undecided();\n", ind, d->fn);
        sb_cstr(d->b, "#endif\n");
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

    sb_fmt(d->b, "%sswitch (d->p < d->end ? *d->p : 0) {\n", ind);
    for (int32_t i = 0; i < t->un.n; i++) {
        Variant *v = &t->un.variants[i];
        if (v->tokens == (1u << 0)) continue;
        token_cases(d, v->tokens & ~(unsigned)(1u << 0), ind);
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
    Type *t = ir_at(d->ir, id);
    open_check(d, ind);
    for (int32_t i = 0; i < t->n_asserts; i++) {
        Assert *a = &t->asserts[i];
        switch (a->kind) {
        case A_NOT:
            sb_fmt(d->b, "%s    if (%S(span.p, span.n, d->scratch))"
                         " %S_FAIL(span.p, %S_ERR_SCHEMA); // not\n",
                   ind, schemac_validator(d->a, d->fn, a->on), d->mac,
                   d->screaming);
            break;
        case A_ALL:
            sb_fmt(d->b, "%s    if (!%S(span.p, span.n, d->scratch))"
                         " %S_FAIL(span.p, %S_ERR_SCHEMA); // allOf\n",
                   ind, schemac_validator(d->a, d->fn, a->on), d->mac,
                   d->screaming);
            break;
        case A_IF: {
            Str c = fmt(d, "$(span.p, span.n, d->scratch)",
                        schemac_validator(d->a, d->fn, a->on), (Str){0});
            Str t = a->then ? fmt(d, "$(span.p, span.n, d->scratch)",
                                  schemac_validator(d->a, d->fn, a->then), (Str){0})
                            : (Str){0};
            Str e = a->else_ ? fmt(d, "$(span.p, span.n, d->scratch)",
                                   schemac_validator(d->a, d->fn, a->else_), (Str){0})
                             : (Str){0};
            if (t.n && e.n)
                sb_fmt(d->b, "%s    if (%S ? !%S : !%S)", ind, c, t, e);
            else
                sb_fmt(d->b, "%s    if (%s%S && !%S)", ind, t.n ? "" : "!", c,
                       t.n ? t : e);
            sb_fmt(d->b, " %S_FAIL(span.p, %S_ERR_SCHEMA); // if\n", d->mac,
                   d->screaming);
            break;
        }
        case A_CONTAINS:
            sb_fmt(d->b, "%s    if (span.p[0] == '[') { // contains\n"
                         "%s        int64_t n = %S_val_count(span.p, span.p + span.n, 1,"
                         " d->scratch, %S);\n",
                   ind, ind, d->fn, schemac_span_fn(d->a, d->fn, a->on));
            sb_fmt(d->b, "%s        if (n < %l", ind, a->min);
            if (a->max >= 0) sb_fmt(d->b, " || n > %l", a->max);
            sb_fmt(d->b, ") %S_FAIL(span.p, %S_ERR_SCHEMA);\n%s    }\n", d->mac,
                   d->screaming, ind);
            break;
        case A_PROPS:
        case A_ITEMS:
            assert(!"held through A_ALL, by a validator");
            break;
        case A_NAMES:
            sb_fmt(d->b, "%s    if (!%S_val_names(span.p, span.p + span.n, 0, %S,"
                         " d->scratch))\n"
                         "%s        %S_FAIL(span.p, %S_ERR_SCHEMA); // propertyNames\n",
                   ind, d->fn, schemac_span_fn(d->a, d->fn, a->on), ind, d->mac,
                   d->screaming);
            break;
        }
    }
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

static bool has_locals(const D *d, const Type *t)
{
    switch (t->kind) {
    case T_ENUM: case T_MAP: case T_TUPLE: case T_UNION:
        return true;
    case T_ARRAY:
        return !t->exact;
    case T_STRUCT:
        return t->st.n || d->choosers;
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

    if (schemac_has_fn(t)) {
        sb_fmt(d->b, "%s%S(d, %S);\n", ind, dec_fn(d, id), addr(d, lv));
        return;
    }
    if (fresh || !has_locals(d, t)) {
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
        sb_fmt(d->b, "%s%S = %S_NEW(d->data, struct %S, 1);\n", ind, lv, d->mac,
               ir_at(d->ir, id)->name);
        lv = fmt(d, "(*$)", lv, (Str){0});
    }
    decode_into(d, id, lv, ind, fresh);
}

// --- codec order -------------------------------------------------------------

enum { UNSEEN, OPEN, DONE };

// Callees first. proto marks forward declarations and chosen marks decoders
// reachable only through a union chooser.
typedef struct {
    TypeId *ids;
    int32_t n;
    bool   *proto, *chosen;
} CodecOrder;

typedef struct {
    CodecOrder o;
    uint8_t   *st;
    bool      *called; // by a codec other than an undecided union's
} Walk;

static void order_visit(Ir *ir, TypeId id, Walk *w);

// Follow calls through inline types.
static void order_kids(Ir *ir, TypeId from, TypeId id, Walk *w);

static void order_edge(Ir *ir, TypeId from, TypeId to, Walk *w)
{
    Type *f = ir_at(ir, from);
    if (!schemac_has_fn(ir_at(ir, to)) || !ir_stores(ir, to)) {
        order_kids(ir, from, to, w);
        return;
    }
    if (f->kind != T_UNION || f->un.disc != DISC_NONE) w->called[to] = true;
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

static CodecOrder schemac_codec_order(Ir *ir, Arena *a)
{
    Walk w = {
        .o      = {.ids    = New(a, TypeId, ir->n),
                   .proto  = New(a, bool, ir->n),
                   .chosen = New(a, bool, ir->n)},
        .st     = New(a, uint8_t, ir->n),
        .called = New(a, bool, ir->n),
    };
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (t->is_def && schemac_has_fn(t) && w.st[id] == UNSEEN)
            order_visit(ir, id, &w);
    }
    for (int32_t i = 0; i < w.o.n; i++) {
        TypeId id = w.o.ids[i];
        w.o.chosen[id] = !ir->types[id].is_def && !w.called[id];
    }
    return w.o;
}

// --- decoding: entry ---------------------------------------------------------

static void emit_decoders(Ir *ir, Arena *a, Sb *b, Patterns rx)
{
    Names nm = schemac_names(ir, a);
    D     d  = {
        .ir = ir, .a = a, .b = b, .rx = rx, .tag = nm.tag,
        .screaming = nm.screaming, .fn = nm.fn, .mac = nm.mac, .ty = nm.ty,
        .lower = nm.lower,
    };

    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        const Type *t = &ir->types[id];
        if (t->kind == T_UNION && t->name.n &&
            (t->un.disc == DISC_BEST || t->un.disc == DISC_NONE))
            d.choosers = true;
    }

    CodecOrder o = schemac_codec_order(ir, a);
    for (int32_t i = 0; i < o.n; i++) {
        TypeId id = o.ids[i];
        Type  *t  = &ir->types[id];
        if (!o.proto[id]) continue;
        sb_fmt(b, "%sstatic void %S(struct Schemac__Dec *d, "
                  "struct %S *out);\n",
               o.chosen[id] ? "[[maybe_unused]] " : "",
               dec_fn(&d, id), t->name);
    }
    sb_ch(b, '\n');

    for (int32_t i = 0; i < o.n; i++) {
        TypeId id = o.ids[i];
        Type  *t  = &ir->types[id];
        d.label = 0;
        sb_fmt(b, "%sstatic void %S(struct Schemac__Dec *d, "
                  "struct %S *out)\n{\n",
               o.chosen[id] ? "[[maybe_unused]] " : "",
               dec_fn(&d, id), t->name);
        if (t->kind == T_TUPLE && !ir_stores(ir, id)) sb_cstr(b, "    (void)out;\n");
        decode_body(&d, id, S("(*out)"), "    ");
        sb_cstr(b, "}\n\n");
    }

    // Emit one public entry per definition; report failures through the hook.
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (!t->is_def || !schemac_has_fn(t)) continue;
        sb_fmt(b, "void %S(char *buf, size_t n, struct Arena *data, "
                  "struct Arena *scratch, struct %S *out)\n{\n",
               schemac_entry(ir, a, "decode", t->name), t->name);
        sb_cstr(b, "    struct Schemac__Dec d = schemac__dec(buf, n, data, scratch);\n");
        sb_fmt(b, "    %S(&d, out);\n    %S_dec_finish(&d);\n}\n\n",
               dec_fn(&d, id), d.fn);
    }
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
} N;

static void encode_value(N *n, TypeId id, Str v, const char *ind);

static Str join(N *n, const char *f, Str x, Str y) { return schemac_fill(n->a, f, x, y); }
static Str enc_dot(N *n, Str v)                        { return schemac_dot(n->a, v); }
static Str enc_loop_index(N *n)                        { return schemac_loop_index(n->a, n->loops); }

static Str member(N *n, Str m, Str cname, bool boxed)
{
    Str v = join(n, "$@", m, cname);
    return boxed ? join(n, "(*$)", v, (Str){0}) : v;
}

static void check_boxed(N *n, const Type *t, Str m, Str cname, const char *ind)
{
    sb_fmt(n->b, "%sif (!%S%S) %S_ENC_FAIL(\"%Q.%Q\", %S_ERR_MISSING);\n", ind, m, cname,
           n->mac, schemac_bare(n->ir, t->name), cname, n->screaming);
}

static Str enc_fn(N *n, TypeId id)
{
    return join(n, "$_enc_@", n->fn, schemac_bare(n->ir, ir_at(n->ir, id)->name));
}

// --- encoding: leaves --------------------------------------------------------

static void encode_enum(N *n, TypeId id, Str v, const char *ind)
{
    Type *t  = ir_at(n->ir, id);
    Str   up = schemac_screaming(n->a, schemac_bare(n->ir, t->name));

    // Reject unset or invalid enum values to avoid emitting a key without a value.
    Sb d = sb_new(n->a);
    sb_fmt(&d, "%S_ENC_FAIL(\"%Q\", %S_ERR_MISSING);", n->mac,
           schemac_bare(n->ir, t->name), n->screaming);
    Str fail = sb_done(&d, n->a);

    // A constant has one spelling to write.
    if (t->en.n == 1) {
        Str json = schemac_json(n->a, t->en.values[0]);
        sb_fmt(n->b, "%sif (%S != %S%S_%S)\n%s    %S\n", ind, v, n->tag, up,
               t->en.names[0], ind, fail);
        sb_fmt(n->b, "%sschemac__put(e, \"\\\"%Q\\\"\", %d);\n", ind, json,
               (int)json.n + 2);
        return;
    }

    Str      *body  = New(n->a, Str, t->en.n ? t->en.n : 1);
    ptrdiff_t label = 0, widest = 0;
    for (int32_t i = 0; i < t->en.n; i++) {
        Str json = schemac_json(n->a, t->en.values[i]);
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
    if (schemac_overfills(t))
        sb_fmt(n->b, "%sif (%Sn > %l)\n%s    %S_ENC_FAIL(\"a count past its capacity\", "
                     "%S_ERR_RANGE);\n",
               ind, m, t->cap, ind, n->mac, n->screaming);
}

static void encode_leaf(N *n, TypeId id, Str v, const char *ind)
{
    Type *t = ir_at(n->ir, id);
    switch (t->kind) {
    case T_BOOL:
        sb_fmt(n->b, "%sschemac__put(e, %S ? \"true\" : \"false\", %S ? 4 : 5);"
                     "\n", ind, v, v);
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
    case T_NULL:  sb_fmt(n->b, "%sschemac__put(e, \"null\", 4);\n", ind); return;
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
    Str   list = schemac_c_array(t) ? v : join(n, "$v", m, (Str){0});

    Sb count = sb_new(n->a);
    if (t->exact) sb_i64(&count, t->cap);
    else          sb_fmt(&count, "%Sn", m);

    check_count(n, t, m, ind);
    sb_fmt(n->b, "%sschemac__enc_open(e, '[');\n", ind);
    sb_fmt(n->b, "%sfor (uint32_t %S = 0; %S < %S; %S++) {\n", ind, i, i,
           sb_done(&count, n->a), i);
    sb_fmt(n->b, "%s    schemac__enc_next(e);\n", ind);
    n->loops++;
    encode_value(n, t->arr.elem, member(n, join(n, "$[@]", list, i), (Str){0}, t->boxed),
                 deep.p);
    n->loops--;
    sb_fmt(n->b, "%s}\n", ind);
    sb_fmt(n->b, "%sschemac__enc_close(e, ']');\n", ind);
}

static void encode_map(N *n, TypeId id, Str v, const char *ind)
{
    Type *t    = ir_at(n->ir, id);
    Str   m    = enc_dot(n, v);
    Str   deep = join(n, "$    ", str_from(ind), (Str){0});
    Str   i    = enc_loop_index(n);

    check_count(n, t, m, ind);
    sb_fmt(n->b, "%sschemac__enc_open(e, '{');\n", ind);
    sb_fmt(n->b, "%sfor (uint32_t %S = 0; %S < %Sn; %S++) {\n", ind, i, i, m, i);
    sb_fmt(n->b, "%s    schemac__enc_next(e);\n", ind);
    sb_fmt(n->b, "%s    schemac__enc_cstr(e, %Sv[%S].k);\n", ind, m, i);
    sb_fmt(n->b, "%s    schemac__enc_colon(e);\n", ind);
    n->loops++;
    encode_value(n, t->map.val,
                 member(n, m, join(n, "v[$].v", i, (Str){0}), t->boxed), deep.p);
    n->loops--;
    sb_fmt(n->b, "%s}\n", ind);
    sb_fmt(n->b, "%sschemac__enc_close(e, '}');\n", ind);
}

static void encode_tuple(N *n, TypeId id, Str v, const char *ind)
{
    Type *t    = ir_at(n->ir, id);
    Str   m    = enc_dot(n, v);
    Str   deep = join(n, "$    ", str_from(ind), (Str){0});

    if (schemac_short(t)) {
        int64_t lo = t->tup.min_items, hi = t->tup.n;
        if (t->tup.has_max_items && t->tup.max_items < hi) hi = t->tup.max_items;
        sb_fmt(n->b, "%sif (", ind);
        if (lo > 0) sb_fmt(n->b, "%Sn < %l || ", m, lo);
        sb_fmt(n->b, "%Sn > %l", m, hi);
        if (t->tup.rest != NO_TYPE)
            sb_fmt(n->b, " || (%Sn < %d && %Srest.n)", m, (int)t->tup.n, m);
        sb_fmt(n->b, ")\n%s    %S_ENC_FAIL(\"%Q\", %S_ERR_RANGE);\n", ind,
               n->mac, schemac_bare(n->ir, t->name), n->screaming);
    }
    sb_fmt(n->b, "%sschemac__enc_open(e, '[');\n", ind);
    for (int32_t i = 0; i < t->tup.n; i++) {
        bool        maybe = i >= t->tup.min_items;
        const char *in    = maybe ? deep.p : ind;
        if (maybe) sb_fmt(n->b, "%sif (%Sn > %d) {\n", ind, m, (int)i);
        sb_fmt(n->b, "%sschemac__enc_next(e);\n", in);
        Field *f = &t->tup.fields[i];
        if (f->boxed) check_boxed(n, t, m, f->cname, in);
        encode_value(n, f->type, member(n, m, f->cname, f->boxed), in);
        if (maybe) sb_fmt(n->b, "%s}\n", ind);
    }
    if (t->tup.rest != NO_TYPE) {
        sb_fmt(n->b, "%sfor (uint32_t i = 0; i < %Srest.n; i++) {\n", ind, m);
        sb_fmt(n->b, "%s    schemac__enc_next(e);\n", ind);
        n->loops++;
        encode_value(n, t->tup.rest, join(n, "$rest.v[i]", m, (Str){0}), deep.p);
        n->loops--;
        sb_fmt(n->b, "%s}\n", ind);
    }
    sb_fmt(n->b, "%sschemac__enc_close(e, ']');\n", ind);
}

// A bag's members after the declared ones. Under validation, a key that repeats
// a declared one is refused: it costs O(members * declared keys), where
// enc_raw_except skips declared keys for keep_raw instead.
static void encode_bag(N *n, const Type *t, Str m, Str bag, TypeId type,
                       const char *ind)
{
    Str at = join(n, "$@", m, bag);
    sb_fmt(n->b, "%sfor (uint32_t i = 0; i < %S.n; i++) {\n", ind, at);
    for (int32_t f = 0; f < t->st.n; f++)
        sb_fmt(n->b, "%s    if (SCHEMAC_VALIDATE && strcmp(%S.v[i].k, \"%Q\") == 0)\n"
                     "%s        %S_ENC_FAIL(%S.v[i].k, %S_ERR_DUPLICATE);\n",
               ind, at, t->st.fields[f].json, ind, n->mac, at, n->screaming);
    sb_fmt(n->b, "%s    schemac__enc_next(e);\n", ind);
    sb_fmt(n->b, "%s    schemac__enc_cstr(e, %S.v[i].k);\n", ind, at);
    sb_fmt(n->b, "%s    schemac__enc_colon(e);\n", ind);
    n->loops++;
    encode_value(n, type, join(n, "$.v[i].v", at, (Str){0}),
                 join(n, "$    ", str_from(ind), (Str){0}).p);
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
               schemac_matcher(n->rx, t->st.routes[i].pattern));
    sb_cstr(n->b, ";\n");
    sb_fmt(n->b, "    const struct %S *v = (const struct %S *)self;\n", t->name,
           t->name);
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

// Always write applied defaults: the reader's default can differ.
static bool is_always_written(const Field *f) { return f->required || f->apply_default; }

static void encode_struct(N *n, TypeId id, Str v, const char *ind)
{
    Type *t = ir_at(n->ir, id);
    Str   m = enc_dot(n, v);

    // Each level of a recursive value has the levels inside it in its kept text. Walking
    // the longest of those again would take time in depth times size.
    bool nests = t->in_cycle && t->st.keep_raw;
    if (nests) sb_fmt(n->b, "%sconst char *seen = e->seen, *seen_end = e->seen_end;\n"
                             "%se->seen = e->seen_end = 0;\n", ind, ind);

    sb_fmt(n->b, "%sschemac__enc_open(e, '{');\n", ind);

    for (int32_t i = 0; i < t->st.n; i++) {
        Field      *f     = &t->st.fields[i];
        if (f->discard) continue;
        bool        always = is_always_written(f);
        Str         inner = always ? str_from(ind)
                                        : join(n, "$    ", str_from(ind), (Str){0});
        const char *at    = schemac_absent_at(n->ir, f);

        // NULL means absent. A present empty span has a nonnull pointer.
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
            sb_fmt(n->b, ")\n%s    %S_ENC_FAIL(\"", ind, n->mac);
            // Report the key alone for unnamed inline structs.
            if (t->name.n) sb_fmt(n->b, "%Q.", schemac_bare(n->ir, t->name));
            sb_fmt(n->b, "%Q\", %S_ERR_MISSING);\n", f->json, n->screaming);
        }

        Str key = schemac_json(n->a, f->json);
        sb_fmt(n->b, "%Sschemac__enc_key(e, \"\\\"%Q\\\"\", %d);\n", inner, key,
               (int)key.n + 2);

        Str value = member(n, m, f->cname, f->boxed);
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
               t->st.n_routes ? schemac_deref(v) : S("0"));
    }
    if (nests)
        sb_fmt(n->b, "%sif (%Sraw.n > seen_end - seen) {\n"
                     "%s    seen     = %Sraw.p;\n%s    seen_end = seen + %Sraw.n;\n%s}\n"
                     "%se->seen     = seen;\n%se->seen_end = seen_end;\n",
               ind, m, ind, m, ind, m, ind, ind, ind);

    sb_fmt(n->b, "%sschemac__enc_close(e, '}');\n", ind);
}

// Unions are always named, so this is the whole body of their encoder.
static void encode_union(N *n, TypeId id, Str v, const char *ind)
{
    Type *t    = ir_at(n->ir, id);
    Str   m    = enc_dot(n, v);
    Str   up   = schemac_screaming(n->a, schemac_bare(n->ir, t->name));
    Str   deep = join(n, "$    ", str_from(ind), (Str){0});

    sb_fmt(n->b, "%sswitch (%Skind) {\n", ind, m);
    for (int32_t i = 0; i < t->un.n; i++) {
        Variant *var = &t->un.variants[i];
        sb_fmt(n->b, "%scase %S%S_%S:\n", ind, n->tag, up,
               schemac_screaming(n->a, var->cname));
        Str branch = schemac_branch(n->a, var);
        if (var->boxed) check_boxed(n, t, m, branch, deep.p);
        encode_value(n, var->type, member(n, m, branch, var->boxed), deep.p);
        sb_fmt(n->b, "%s    break;\n", ind);
    }
    // Name the union type in diagnostics: shared types have no unique root path.
    sb_fmt(n->b, "%sdefault:\n", ind);
    sb_fmt(n->b, "%s    %S_ENC_FAIL(\"%Q\", %S_ERR_MISSING);\n",
           ind, n->mac, schemac_bare(n->ir, t->name), n->screaming);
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
    case T_NULL: sb_cstr(&lit, "null"); break;
    case T_ENUM:
        sb_fmt(&lit, "\"%S\"", schemac_json(n->a, t->en.values[0]));
        break;
    case T_INT:  schemac_digits(&lit, t->num.n_ints ? t->num.ints[0] : t->num.lo); break;
    case T_NUM:  sb_f64(&lit, t->num.n_allowed ? t->num.allowed[0] : t->num.min); break;
    case T_BOOL: sb_cstr(&lit, t->boo.only ? "true" : "false"); break;
    case T_RAW: // the literal as the schema wrote it, less its whitespace
        for (ptrdiff_t i = 0, str = 0; i < t->raw.allowed[0].n; i++) {
            char c = t->raw.allowed[0].p[i];
            if (str || (c != ' ' && c != '\t' && c != '\n' && c != '\r')) sb_ch(&lit, c);
            if (str && c == '\\') sb_ch(&lit, t->raw.allowed[0].p[++i]);
            else if (c == '"') str = !str;
        }
        break;
    default:     die("no pinned encoder for %.*s", (int)t->path.n, t->path.p);
    }
    Str l = sb_done(&lit, n->a);
    sb_fmt(n->b, "%sschemac__put(e, \"%Q\", %d);\n", ind, l, (int)l.n);
}

static void encode_value(N *n, TypeId id, Str v, const char *ind)
{
    Type *t = ir_at(n->ir, id);
    if (!ir_stores(n->ir, id)) {
        encode_pinned(n, id, ind);
        return;
    }

    if (schemac_has_fn(t)) {
        Str p = schemac_deref(v);
        sb_fmt(n->b, "%s%S(e, %S);\n", ind, enc_fn(n, id),
               p.n ? p : join(n, "&$", v, (Str){0}));
        return;
    }
    encode_body(n, id, v, ind);
}

static void emit_encoders(Ir *ir, Arena *a, Sb *b, Patterns rx)
{
    Names nm = schemac_names(ir, a);
    N     n  = {
        .ir = ir, .a = a, .b = b, .rx = rx, .tag = nm.tag,
        .screaming = nm.screaming, .fn = nm.fn, .mac = nm.mac, .ty = nm.ty,
    };

    CodecOrder o = schemac_codec_order(ir, a);
    for (int32_t i = 0; i < o.n; i++)
        if (o.proto[o.ids[i]])
            sb_fmt(b, "static void %S(struct Schemac__Enc *e, "
                      "const struct %S *v);\n",
                   enc_fn(&n, o.ids[i]), ir->types[o.ids[i]].name);
    sb_ch(b, '\n');

    for (int32_t i = 0; i < o.n; i++) {
        TypeId id = o.ids[i];
        Type  *t  = &ir->types[id];
        if (t->kind == T_STRUCT && t->st.keep_raw && t->st.n_routes)
            emit_routed(&n, id);
        sb_fmt(b, "static void %S(struct Schemac__Enc *e, "
                  "const struct %S *v)\n{\n", enc_fn(&n, id), t->name);
        // The decoder bounds how deep a recursive value nests, a caller need not. A
        // union opens nothing itself.
        if (!ir_stores(ir, id)) sb_cstr(b, "    (void)v;\n");
        bool nests = t->in_cycle && t->kind != T_UNION;
        if (nests)
            sb_fmt(b, "    if (++e->nest > SCHEMAC_MAX_DEPTH)\n"
                      "        %S_ENC_FAIL(\"%Q\", %S_ERR_DEPTH);\n",
                   n.mac, schemac_bare(ir, t->name), n.screaming);
        encode_body(&n, id, S("(*v)"), "    ");
        if (nests) sb_cstr(b, "    e->nest--;\n");
        sb_cstr(b, "}\n\n");
    }

    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (!t->is_def || !schemac_has_fn(t)) continue;
        sb_fmt(b, "size_t %S(const struct %S *v, char *out, size_t cap)\n{\n",
               schemac_entry(ir, a, "encode", t->name), t->name);
        sb_cstr(b, "    struct Schemac__Enc e = schemac__enc(out, cap);\n");
        sb_fmt(b, "    %S(&e, v);\n    return e.len;\n}\n\n", enc_fn(&n, id));
    }
}

// --- runtime -----------------------------------------------------------------

static const char schemac_h[] = {
#embed "../runtime/schemac.h"
    , 0
};
static const char schemac_c[] = {
#embed "../runtime/schemac.c"
    , 0
};

// Emit //#opt ... //#end blocks only when their symbol is referenced.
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
    for (const char *p = beg; end - p >= needle.n; p++) {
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
        o->end  = at_line_start(src, nl, "//#end");
        if (!o->end)
            die("runtime: //#opt %.*s has no //#end", (int)o->sym.n, o->sym.p);
        o->after = line_end(o->end);
        o->want  = false;
        p = o->after;
    }
    return n;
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

static void runtime_keep(Arena *a, Opt *opts, int32_t n, Str code,
                         const Spell *sp, const char *const *srcs,
                         int32_t n_src)
{
    // Seed from generated code and unconditional runtime text.
    Sb fixed = sb_new(a);
    for (int32_t k = 0; k < n_src; k++)
        for (const char *p = srcs[k]; *p;) {
            const Opt *o = NULL;
            for (int32_t i = 0; i < n; i++) if (opts[i].mark == p) o = &opts[i];
            if (o) { p = o->after; continue; }
            sb_ch(&fixed, *p++);
        }
    Str always = sb_done(&fixed, a);

    for (int32_t i = 0; i < n; i++) {
        Str want = opt_emitted(a, sp, opts[i].sym);
        opts[i].want = find(code.p, code.p + code.n, want) ||
                       find(always.p, always.p + always.n, opts[i].sym);
    }
    for (bool again = true; again; ) {
        again = false;
        for (int32_t i = 0; i < n; i++) {
            if (!opts[i].want) continue;
            for (int32_t j = 0; j < n; j++)
                if (!opts[j].want && find(opts[i].beg, opts[i].end, opts[j].sym))
                    opts[j].want = again = true;
        }
    }
}

static bool starts(const char *p, const char *lit)
{
    return strncmp(p, lit, strlen(lit)) == 0;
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
        const char *jump = NULL;
        for (int32_t i = 0; i < n_opt; i++) {
            if (opts[i].mark == p) jump = opts[i].want ? opts[i].beg : opts[i].after;
            if (opts[i].end  == p) jump = opts[i].after;
        }
        if (jump) { p = jump; continue; }
        if (past_prototype(p) != p) {
            p = past_prototype(p);
            continue;
        }
        // Omit runtime maintenance notes and markers.
        if (starts(p, "//#")) p = line_end(p);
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

    Spell sp = {.nm = schemac_names(ir, a)};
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
    Patterns rx  = schemac_patterns(ir, a);
    RxTable *tables = NULL;
    for (int32_t i = 0; i < rx.n; i++) {
        rx_emit(a, &gen, &tables, rx.at[i].fn, rx.at[i].pattern);
        sb_ch(&gen, '\n');
    }
    bool *validated = schemac_validated(ir, a);
    if (validated) emit_validators(ir, a, &gen, rx, validated);
    emit_decoders(ir, a, &gen, rx);
    emit_encoders(ir, a, &gen, rx);
    Str code = sb_done(&gen, a);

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
    runtime_keep(a, opts, n_opt, code, &sp, srcs, 12);
    bool enc_fails = false;
    for (int32_t i = 0; i < n_opt; i++)
        enc_fails |= opts[i].want && str_eq(opts[i].sym, S("SCHEMAC__ENC_FAIL"));

    Sb cmd = sb_new(a);
    schemac_comment(&cmd, ir->command);
    Str command = sb_done(&cmd, a);

    sb_fmt(&e.b,
        "/* %S.h - generated by schemac %s. Do not edit; regenerate with:\n"
        "\n"
        "       %S\n"
        "\n"
        "   In one C file, define any options, then:\n"
        "\n"
        "       #define %S_IMPLEMENTATION\n"
        "       #include \"%S.h\"\n"
        "\n"
        "   Options, shared by every schemac header:\n"
        "\n"
        "       SCHEMAC_VALIDATE 0|1  validate decoded input; 0 under NDEBUG, else 1\n"
        "       SCHEMAC_PRETTY        multiline encoded output\n"
        "       SCHEMAC_DEFAULTS      heap arenas and aborting failure hooks\n"
        "\n"
        "   Without SCHEMAC_DEFAULTS, define:\n"
        "\n"
        "       [[noreturn]] void %S_fail_hook(const char *at, enum %SErr err);\n",
        lower, SCHEMAC_VERSION, command, e.screaming, lower, nm.hook, e.prefix);
    if (enc_fails)
        sb_fmt(&e.b, "       [[noreturn]] void %S_enc_fail_hook(const char *what, "
                     "enum %SErr err);\n", nm.hook, e.prefix);
    sb_cstr(&e.b, "*/\n");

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
    emit_cxx_tags(&e);
    Str defs = sb_done(&e.b, a);

    e.b = sb_new(a);
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (!t->is_def || !schemac_has_fn(t)) continue;
        sb_fmt(&e.b, "void %S(char *buf, size_t n, struct Arena *data, "
                     "struct Arena *scratch, struct %S *out);\n",
               schemac_entry(ir, a, "decode", t->name), t->name);
    }

    sb_ch(&e.b, '\n');
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (!t->is_def || !schemac_has_fn(t)) continue;
        sb_fmt(&e.b, "size_t %S(const struct %S *v, char *out, size_t cap);\n",
               schemac_entry(ir, a, "encode", t->name), t->name);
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
    emit_runtime(&e.b, arena_h, &sp, opts, 0);
    sb_ch(&e.b, '\n');
    emit_runtime(&e.b, err_h, &sp, opts, n_opt);
    sb_cstr(&e.b, "\n" EXTERN_C_BEGIN "\n");
    sb_str(&e.b, protos);
    sb_ch(&e.b, '\n');
    emit_runtime(&e.b, hooks_h, &sp, opts, n_opt);
    sb_cstr(&e.b, "\n" EXTERN_C_END);

    sb_fmt(&e.b, "\n#endif // SCHEMAC_%S_H\n\n", e.screaming);
    emit_runtime(&e.b, defaults_h, &sp, opts, 0);
    sb_ch(&e.b, '\n');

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
    sb_ch(&e.b, '\n');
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

    sb_str(&e.b, code);
    sb_fmt(&e.b, "\n#endif // %S_IMPLEMENTATION\n", e.screaming);

    sb_cstr(&e.b,
        "\n/* LICENCE\n"
        "\n"
        "   Copyright (c) 2026 the schemac authors.\n"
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
