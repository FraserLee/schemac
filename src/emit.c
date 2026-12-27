#include "emit.h"
#include "diag.h"
#include "rx.h"

#include <assert.h>
#include <string.h>

// Only external-linkage prototypes need C linkage.
#define EXTERN_C_BEGIN "#ifdef __cplusplus\nextern \"C\" {\n#endif\n"
#define EXTERN_C_END   "#ifdef __cplusplus\n}\n#endif\n"

// Embed the standalone runtime sources.
static const char values_h[] = {
#embed "../runtime/values.h"
    , 0
};
static const char err_h[] = {
#embed "../runtime/err.h"
    , 0
};
static const char hooks_h[] = {
#embed "../runtime/hooks.h"
    , 0
};
static const char arena_h[] = {
#embed "../runtime/arena.h"
    , 0
};
static const char shared_h[] = {
#embed "../runtime/shared.h"
    , 0
};
static const char shared_c[] = {
#embed "../runtime/shared.c"
    , 0
};
static const char runtime_h[] = {
#embed "../runtime/schemac.h"
    , 0
};
static const char runtime_c[] = {
#embed "../runtime/schemac.c"
    , 0
};
static const char defaults_h[] = {
#embed "../runtime/defaults.h"
    , 0
};
static const char defaults_c[] = {
#embed "../runtime/defaults.c"
    , 0
};
static const char defaults_enc_c[] = {
#embed "../runtime/defaults_enc.c"
    , 0
};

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

// --- runtime -----------------------------------------------------------------
//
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
        if (name.n > 7 && !is_shared(sp, name)) { // not "schemac.h"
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
        if ((src == runtime_h || src == shared_h) && past_prototype(p) != p) {
            p = past_prototype(p);
            continue;
        }
        // Omit runtime maintenance notes and markers.
        if (starts(p, "//#")) p = line_end(p);
        else if (starts(p, "#include \"")) {
            p = line_end(p);
            if (*p == '\n') p++;
        }
        // emit_header places these where the header first needs them.
        else if (starts(p, "#include <stddef.h>\n") ||
                 starts(p, "#include <stdint.h>\n")) p = line_end(p);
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

// --- names -------------------------------------------------------------------

// TextContent -> TEXT_CONTENT; JSONRPCRequest -> JSONRPC_REQUEST.
Str schemac_screaming(Arena *a, Str s)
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

Str schemac_branch(Arena *a, const Variant *v)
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
void schemac_comment(Sb *b, Str text)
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
Str schemac_json(Arena *a, Str text)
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

void schemac_digits(Sb *b, Wide v)
{
    char  tmp[48];
    char *end = tmp + sizeof tmp, *p = end;
    bool  neg = v < 0;
    if (neg) v = -v;
    do { *--p = (char)('0' + (int)(v % 10)); v /= 10; } while (v);
    if (neg) *--p = '-';
    sb_str(b, (Str){p, end - p});
}

void schemac_int(Sb *b, Wide v)
{
    if (v == INT64_MIN) {
        sb_cstr(b, "INT64_MIN");
        return;
    }
    schemac_digits(b, v);
    if (v > INT64_MAX) sb_ch(b, 'u');
}

bool schemac_short(const Type *t) { return t->tup.min_items < t->tup.n; }

// Null pointers mark absent spans; present empty spans have nonnull pointers.
// Inline structs, and members with no storage, need presence bits.
const char *schemac_absent_at(Ir *ir, const Field *f)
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

bool schemac_wants_has(Ir *ir, const Field *f)
{
    return !f->required && !f->apply_default && !f->discard && !schemac_absent_at(ir, f);
}

// Emit a member type. Return true if it ends in `*`.
static bool emit_ref(E *e, TypeId id, const char *indent);

bool schemac_c_array(const Type *t)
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

bool schemac_overfills(const Type *t)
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

void schemac_emit_ref(Ir *ir, Sb *b, TypeId id, const char *indent)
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

Patterns schemac_patterns(Ir *ir, Arena *a)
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

int32_t schemac_field_index(const Type *t, Str name)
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

int32_t schemac_watched(Arena *a, const Type *t, Str **out)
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

bool schemac_raw_checked(const Type *t)
{
    for (int32_t k = 0; k < N_KINDS; k++)
        if (t->raw.as[k] != NO_TYPE) return true;
    return false;
}

bool schemac_held(Ir *ir, Arena *a, const Type *t, int32_t route)
{
    const Route *r = &t->st.routes[route];
    if (ir_accepts_any(ir, r->type)) return false;
    if (route) return true;
    for (int32_t i = 0; i < t->st.n; i++)
        if (rx_matches(a, r->pattern, t->st.fields[i].json)) return true;
    return false;
}

bool *schemac_validated(Ir *ir, Arena *a)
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

Str schemac_matcher(Patterns ps, Str pattern)
{
    int32_t i = 0;
    while (i < ps.n && !str_eq(ps.at[i].pattern, pattern)) i++;
    assert(i < ps.n); // every pattern the table holds was compiled
    return ps.at[i].fn;
}

// --- header ------------------------------------------------------------------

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
    n_opt = runtime_opts(runtime_c, opts, n_opt);
    n_opt = runtime_opts(err_h, opts, n_opt);
    n_opt = runtime_opts(hooks_h, opts, n_opt);
    n_opt = runtime_opts(defaults_enc_c, opts, n_opt);
    const char *srcs[] = {values_h,  arena_h, shared_h,   shared_c,  runtime_h,
                          runtime_c, err_h,   hooks_h,   defaults_h, defaults_c,
                          defaults_enc_c};
    runtime_keep(a, opts, n_opt, code, &sp, srcs, 11);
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
        sb_fmt(&e.b, "void %S(char *buf, size_t n, struct Arena *perm, "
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
    sb_cstr(&e.b, "#ifdef SCHEMAC_DEFAULTS\n");
    emit_runtime(&e.b, defaults_h, &sp, opts, 0);
    sb_cstr(&e.b, "#endif\n\n");

    // Keep private static declarations in the implementation unit.
    sb_fmt(&e.b, "\n#ifdef %S_IMPLEMENTATION\n", e.screaming);
    emit_banner(&e, "runtime");
    if (!ints) sb_cstr(&e.b, "#include <stdint.h>\n\n");
    for (int32_t i = 0; i < n_val; i++) opts[i].want = below[i];
    emit_runtime(&e.b, values_h, &sp, opts, n_opt);
    emit_runtime(&e.b, shared_h, &sp, opts, n_opt);
    sb_ch(&e.b, '\n');
    emit_runtime(&e.b, runtime_h, &sp, opts, n_opt);
    sb_ch(&e.b, '\n');
    emit_runtime(&e.b, shared_c, &sp, opts, n_opt);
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

