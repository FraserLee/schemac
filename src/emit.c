// Emits the generated header: enums, structs, tagged unions, presence bits.
#include "emit.h"

#include <string.h>

// The runtime is kept as ordinary source under runtime/, so that it compiles
// and is tested standalone, and is pulled in here at compile time rather than
// being generated.
static const char values_h[] = {
#embed "../runtime/values.h"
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

typedef struct {
    Ir   *ir;
    Arena *a;
    Sb    b;
    Str   prefix; // the schema's own types, e.g. Mcp or nothing
    Str   tag; // its enumerators, e.g. MCP_ or nothing
    Str   module; // the runtime's internal types, e.g. Mcp
    Str   screaming; // the macros, e.g. MCP
    bool *done;
} E;

// --- runtime -----------------------------------------------------------------
//
// A schema that never reads a float needs neither the float reader, nor the
// pow10 table only it uses, nor the 17-digit formatter -- and a header is read
// far more often than it is written. So the runtime brackets its optional parts
// in its own source:
//
//     //#opt schemac_f64
//     ... the reader, and whatever only the reader uses ...
//     //#end
//
// and a block is emitted only if text already going into this header names the
// symbol its marker names. The generated decoders and encoders are the seed,
// and a block's body may name another block's symbol, so this closes
// transitively instead of from a dependency list kept by hand. There is no such
// list to fall out of step with the emitters, and none to forget to update.
//
// It errs toward emitting too much: a symbol named in a comment pulls its block
// in. That is the harmless direction, but it is not what makes this safe --
// under-inclusion is a missing symbol, so it is a compile error rather than a
// silent miscompile, and the corpus compiles ten thousand real schemas.
#define MAX_OPT 64

typedef struct {
    const char *mark;  // the //#opt line
    const char *beg;   // body, past that line
    const char *end;   // the //#end line
    const char *after; // past that line
    Str         sym;   // as the runtime spells it, e.g. schemac_f64
    bool        want;
} Opt;

static bool ident_char(char c)
{
    return c == '_' || (c >= '0' && c <= '9') ||
           (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

// A whole identifier, not a substring of one: schemac_keep_end must not count
// as a mention of schemac_keep, or the keep block is never pruned.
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

// Past the newline, or at the NUL if the line is the last.
static const char *line_end(const char *p)
{
    while (*p && *p != '\n') p++;
    return *p ? p + 1 : p;
}

// A marker is a line of its own, so that prose about the markers -- the note at
// the head of runtime/schemac.h, for one -- is not mistaken for one.
static const char *at_line_start(const char *src, const char *p, const char *lit)
{
    for (; (p = strstr(p, lit)); p++)
        if (p == src || p[-1] == '\n') return p;
    return NULL;
}

// Collects one source's optional blocks, appending to opts.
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
        // die() is plain printf, so a Str goes out the long way.
        if (!o->end)
            die("runtime: //#opt %.*s has no //#end", (int)o->sym.n, o->sym.p);
        o->after = line_end(o->end);
        o->want  = false;
        p = o->after;
    }
    return n;
}

// How a block's symbol is spelled once emitted: schemac_f64 is mcp_f64 by the
// time the generated code calls it, and SchemacRaw is McpRaw -- the same split
// between the module's functions and the schema's types that emit_runtime
// rewrites by.
static Str opt_emitted(Arena *a, const Names *nm, Str sym)
{
    Str lead = nm->lower;                                    // schemac_f64
    if (sym.p[0] == 'S') lead = sym.p[1] == 'C' ? nm->screaming  // SCHEMAC__ONCE
                                                : nm->prefix;    // SchemacRaw
    return str_cat(a, lead, str_cut(sym, S("schemac").n));
}

// Whether a named block reached this header. Dies on a name no block carries,
// so a block renamed in the runtime cannot leave a caller silently guessing.
static bool opt_kept(const Opt *opts, int32_t n, Str sym)
{
    for (int32_t i = 0; i < n; i++)
        if (str_eq(opts[i].sym, sym)) return opts[i].want;
    die("runtime: no //#opt %.*s", (int)sym.n, sym.p);
}

// Which blocks this schema reaches, from the generated code outwards.
static void runtime_keep(Arena *a, Opt *opts, int32_t n, Str code,
                         const Names *nm, const char *const *srcs,
                         int32_t n_src)
{
    // The seed is the generated code and every part of the runtime that is not
    // itself optional: enc_i64 is always emitted and calls enc_u64, so that
    // call counts even though no generated line names it.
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
        Str want = opt_emitted(a, nm, opts[i].sym);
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

// Rewrites the runtime's own prefix to this schema's. Doing it by token keeps
// one copy of the runtime rather than a generated one that nothing can test.
static void emit_runtime(Sb *b, const char *src, const Names *nm,
                         const Opt *opts, int32_t n_opt)
{
    static const char own[] = "schemac";
    enum { OWN = sizeof own - 1 };
    Str up = nm->screaming, mod = nm->module, pre = nm->prefix, low = nm->lower;
    // A quoted include names another runtime file, which is emitted here too.
    static const char include[] = "#include \"";
    enum { INCLUDE = sizeof include - 1 };

    for (const char *p = src; *p;) {
        // The marker lines never reach the header: a kept block arrives as
        // ordinary text, and a dropped one leaves no hole where it was.
        const char *jump = NULL;
        for (int32_t i = 0; i < n_opt; i++) {
            if (opts[i].mark == p) jump = opts[i].want ? opts[i].beg : opts[i].after;
            if (opts[i].end  == p) jump = opts[i].after;
        }
        if (jump) { p = jump; continue; }
        // A `//#` line is a note to whoever maintains the runtime, the markers
        // among them, and is no business of the header's reader.
        if (strncmp(p, "//#", 3) == 0)              { p = line_end(p); }
        else if (strncmp(p, include, INCLUDE) == 0) { while (*p && *p != '\n') p++; }
        else if (strncmp(p, "SCHEMAC", OWN) == 0)   { sb_str(b, up);  p += OWN; }
        else if (strncmp(p, own, OWN) == 0)         { sb_str(b, low); p += OWN; }
        else if (strncmp(p, "Schemac", OWN) == 0) {
            // Schemac__Dec and its kind take the module name rather than the
            // prefix: unprefixed they would lead with the two underscores
            // reserved to the implementation, which nothing may declare.
            sb_str(b, strncmp(p + OWN, "__", 2) == 0 ? mod : pre);
            p += OWN;
        }
        else sb_ch(b, *p++);
    }
}

// --- names -------------------------------------------------------------------

// TextContent -> TEXT_CONTENT, breaking on case transitions and on runs of
// capitals so that JSONRPCRequest comes out as JSONRPC_REQUEST.
Str schemac_screaming(Arena *a, Str s)
{
    Sb   b    = sb_new(a);
    bool gap  = false; // an underscore is owed before the next character
    for (ptrdiff_t i = 0; i < s.n; i++) {
        char c = s.p[i];
        bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                     (c >= '0' && c <= '9');
        if (!alnum) { gap = b.len > 0; continue; }

        // Break before a capital that starts a word, so that JSONRPCRequest
        // reads as JSONRPC_REQUEST rather than J_S_O_N_R_P_C_REQUEST.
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
    // A name suffixed to get out of the runtime's way keeps that suffix here,
    // or Err_ screams back to ERR and collides all over again.
    if (s.n && s.p[s.n - 1] == '_') sb_ch(&b, '_');
    return sb_done(&b, a);
}

// A union's variant members come through here, so this is where a name that
// lands on a C or C++ keyword gets out of its way.
Str schemac_snake(Arena *a, Str s)
{
    Str up = schemac_screaming(a, s);
    for (ptrdiff_t i = 0; i < up.n; i++)
        if (up.p[i] >= 'A' && up.p[i] <= 'Z') up.p[i] = (char)(up.p[i] - 'A' + 'a');
    return is_c_keyword(up) ? str_cat(a, up, S("_")) : up;
}

// A file name, a $defs key or an $id's last segment to a type name: every
// separator breaks a word and the letter after it leads one. The rest is left
// as it was written, so JSONRPCRequest survives.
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

// Name without the prefix, for building member and tag names.
Str schemac_bare(Ir *ir, Str name)
{
    if (name.n > ir->prefix.n && str_eq((Str){name.p, ir->prefix.n}, ir->prefix))
        return str_cut(name, ir->prefix.n);
    return name;
}

Names schemac_names(Ir *ir, Arena *a)
{
    Str screaming = schemac_screaming(a, ir->module);
    return (Names){
        .prefix    = ir->prefix,
        .tag       = ir->prefix.n ? str_cat(a, screaming, S("_")) : (Str){0},
        .module    = ir->module,
        .lower     = schemac_snake(a, ir->module),
        .screaming = screaming,
    };
}

// Prefixed, an entry point joins the runtime's own functions and is spelled
// like them: mcp_decode_tool. Bare, it is spelled after the struct it fills,
// so that the two are read off one another: decode_Tool fills a struct Tool.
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
//
// A comment is where the compiler stops reading, not where a terminal stops
// rendering. A carriage return ends the line mid-comment and whatever follows
// is code again; a line ending on a backslash splices the next one in; `*/`
// closes a block comment. Schema text reaches a comment through here and
// nowhere else.

static void spell_out(Sb *b, unsigned char c)
{
    static const char hex[] = "0123456789abcdef";
    sb_fmt(b, "\\x%c%c", hex[c >> 4], hex[c & 15]);
}

// One comment line's worth, for either comment form, with no terminator left
// in it and no line continuation at the end of it.
void schemac_comment(Sb *b, Str text)
{
    char prev = 0;
    for (ptrdiff_t i = 0; i < text.n; i++) {
        unsigned char c = (unsigned char)text.p[i];
        if (c < 0x20 || c == 0x7f) { spell_out(b, c); prev = 0; continue; }

        // A backslash last on the line takes the next line into the comment,
        // and clang splices it across trailing spaces too.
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

// --- JSON text ---------------------------------------------------------------
//
// Schema text the encoder writes out as JSON rather than compares against
// input: a member's key, an enum's value. A quote in a key or a newline in a
// value is legal schema and illegal JSON unescaped, so it is escaped here,
// once, at generation time. The result still passes through %Q on its way into
// a C literal, and the two escapes compose -- a quote becomes \" here and \\\"
// there.
//
// Text that is compared rather than written does not come through here. Those
// bytes are matched against what the decoder has already unescaped, so
// escaping them would be the same bug pointing the other way.
Str schemac_json(Arena *a, Str text)
{
    static const char hex[] = "0123456789abcdef";
    Sb b = sb_new(a);
    for (ptrdiff_t i = 0; i < text.n; i++) {
        unsigned char c = (unsigned char)text.p[i];
        // \u0000 is here as its six literal bytes, the one escape neither this
        // generator nor the runtime decodes, and it goes back out as those six.
        // Escaping the backslash instead would write \\u0000, which is a
        // backslash and five characters, not a NUL.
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
        // RFC 8259 requires an escape below 0x20 and allows a literal byte
        // everywhere above it, DEL included. What is above 0x7f is the
        // schema's own UTF-8 and goes out as it came in.
        if (c < 0x20) sb_fmt(&b, "\\u00%c%c", hex[c >> 4], hex[c & 15]);
        else          sb_ch(&b, (char)c);
    }
    return sb_done(&b, a);
}

// Schema descriptions are prose, often several paragraphs. Line comments keep
// each paragraph a line of its own, and a `*/` in the text ends nothing.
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
        // CRLF is one line ending, not an empty line after every line.
        if (!end && doc.p[i] == '\r' && i + 1 < doc.n && doc.p[i + 1] == '\n') i++;
        start = i + 1;
    }
}

// --- type references ---------------------------------------------------------

static const char *num_ctype(NumRepr r)
{
    switch (r) {
    case NUM_I32: return "int32_t";
    case NUM_U32: return "uint32_t";
    case NUM_U64: return "uint64_t";
    case NUM_F64: return "double";
    case NUM_F32: return "float";
    case NUM_I64: break;
    }
    return "int64_t";
}

static void emit_def(E *e, TypeId id);

// A named composite: it gets a definition of its own, a decoder and an encoder.
// Everything else is written out inline where it is used, since an anonymous
// struct can be neither a parameter nor a typedef.
bool schemac_has_fn(const Type *t)
{
    return t->name.n && (t->kind == T_STRUCT || t->kind == T_UNION ||
                         t->kind == T_TUPLE || t->kind == T_MAP ||
                         t->kind == T_ARRAY);
}

// A member whose type closes a cycle is stored as a pointer; otherwise the two
// definitions would each need the other complete.
bool schemac_indirect(Ir *ir, TypeId id)
{
    Type *t = ir_at(ir, id);
    return t->in_cycle && t->name.n > 0;
}

// Every span already tells absent from present-and-empty, so none of them needs
// a presence bit: the decoder leaves the pointer null for a member that was not
// there, and sets it for one that was, however empty.
//
// This does not reach an inline sub-struct. No value of one can mean absent,
// and that is a real distinction rather than a gap -- for a capability object,
// `{}` and nothing at all are different messages.
const char *schemac_absent_at(Ir *ir, TypeId id)
{
    if (schemac_indirect(ir, id)) return ""; // the member is the pointer
    switch (ir_at(ir, id)->kind) {
    case T_STR:   return "";    // so is a string
    case T_BYTES:
    case T_RAW:   return ".p";
    case T_ARRAY:
    case T_MAP:   return ".v";
    default:      return nullptr;
    }
}


// Writes the type of one member, up to but not including its name. True when
// it ended in `*`, which is where the name follows with no space between.
static bool emit_ref(E *e, TypeId id, const char *indent);

// A member name follows its type across a space, unless the type was a
// pointer and already ends in the `*` that binds to the name.
#define GAP(ptr) ((ptr) ? "" : " ")

void schemac_emit_ref(Ir *ir, Sb *b, TypeId id, Str prefix, const char *indent)
{
    E e = {.ir = ir, .b = *b, .prefix = prefix};
    emit_ref(&e, id, indent ? indent : "");
    *b = e.b;
}

static bool emit_ref(E *e, TypeId id, const char *indent)
{
    Type *t = ir_at(e->ir, id);

    // A name is a tag, and C tags only name composites. A $defs entry that
    // lowered to a scalar therefore has no name to use here: its uses get the
    // underlying type, and the doc comment carries what the name said.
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
    case T_STR:   sb_cstr(&e->b, "const char *");             return true;
    case T_BYTES: sb_fmt(&e->b, "struct %SBytes", e->prefix); return false;
    case T_RAW:   sb_fmt(&e->b, "struct %SRaw", e->prefix);   return false;
    case T_ARRAY: {
        sb_cstr(&e->b, "struct { ");
        bool ptr = emit_ref(e, t->arr.elem, indent);
        sb_fmt(&e->b, "%s%s*v; uint32_t n; }", GAP(ptr),
               schemac_indirect(e->ir, t->arr.elem) ? "*" : "");
        return false;
    }
    case T_MAP: {
        sb_cstr(&e->b, "struct { struct { const char *k; ");
        bool ptr = emit_ref(e, t->map.val, indent);
        sb_fmt(&e->b, "%s%sv; } *v; uint32_t n; }", GAP(ptr),
               schemac_indirect(e->ir, t->map.val) ? "*" : "");
        return false;
    }
    case T_STRUCT: {
        sb_cstr(&e->b, "struct {\n");
        for (int32_t i = 0; i < t->st.n; i++) {
            sb_fmt(&e->b, "%s    ", indent);
            bool ptr = emit_ref(e, t->st.fields[i].type, indent);
            sb_fmt(&e->b, "%s%s%S;\n", GAP(ptr),
                   schemac_indirect(e->ir, t->st.fields[i].type) ? "*" : "",
                   t->st.fields[i].cname);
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

// Optional, and with no way of its own to say so.
static bool wants_has(Ir *ir, const Field *f)
{
    return !f->required && !schemac_absent_at(ir, f->type);
}

// Several $defs can lower to one type, and C has no way to give a tag a second
// name. A #define would do it and is worse than no alias at all, so the names
// that were dropped are left here, where whoever goes looking for one lands on
// the type it was a name for.
static void emit_aliases(E *e, const Type *t)
{
    for (int32_t i = 0; i < t->n_aliases; i++)
        sb_fmt(&e->b, "// %S: another $defs name for this same type.\n",
               t->aliases[i].name);
}

// A bank of one-bit bools rather than a word of flags behind macros: a bitfield
// member is assignable and, the point of it, can sit in the same designated
// initializer as the value it guards. The flags also pack to the bytes they
// need and keep working past 64 members, which a single word does not.
static void emit_bank(E *e, const Type *t, const char *name, bool nulls)
{
    bool any = false;
    for (int32_t i = 0; i < t->st.n; i++)
        any |= nulls ? t->st.fields[i].nullable
                     : wants_has(e->ir, &t->st.fields[i]);
    if (!any) return;

    sb_cstr(&e->b, "\n    struct {");
    ptrdiff_t col = 12;
    for (int32_t i = 0; i < t->st.n; i++) {
        Field *f = &t->st.fields[i];
        if (!(nulls ? f->nullable : wants_has(e->ir, f))) continue;
        if (col + 11 + f->cname.n > 78) { sb_cstr(&e->b, "\n            "); col = 12; }
        sb_fmt(&e->b, " bool %S : 1;", f->cname);
        col += 11 + f->cname.n;
    }
    sb_fmt(&e->b, " } %s;\n", name);
}

static void emit_struct(E *e, TypeId id)
{
    Type *t = ir_at(e->ir, id);

    emit_doc(e, t->doc, "");
    emit_aliases(e, t);
    sb_fmt(&e->b, "struct %S {\n", t->name);

    for (int32_t i = 0; i < t->st.n; i++) {
        Field *f = &t->st.fields[i];
        if (f->doc.n) { sb_ch(&e->b, '\n'); emit_doc(e, f->doc, "    "); }
        sb_cstr(&e->b, "    ");
        bool ptr = emit_ref(e, f->type, "    ");
        sb_fmt(&e->b, "%s%s%S;", GAP(ptr),
               schemac_indirect(e->ir, f->type) ? "*" : "", f->cname);
        if (f->deprecated)       sb_cstr(&e->b, " // deprecated");
        if (f->read_only)        sb_cstr(&e->b, " // readOnly: never send this");
        if (f->write_only)       sb_cstr(&e->b, " // writeOnly: never returned");
        if (f->default_json.n) {
            sb_cstr(&e->b, " // default ");
            schemac_comment(&e->b, f->default_json);
        }
        sb_ch(&e->b, '\n');
    }
    if (t->st.extra != NO_TYPE) {
        // Members the schema did not name, typed by additionalProperties.
        sb_cstr(&e->b, "\n    struct { struct { const char *k; ");
        bool ptr = emit_ref(e, t->st.extra, "    ");
        sb_fmt(&e->b, "%s%sv; } *v; uint32_t n; } extra;\n", GAP(ptr),
               schemac_indirect(e->ir, t->st.extra) ? "*" : "");
    }
    if (t->st.keep_raw)
        sb_fmt(&e->b, "\n    // the whole object, for lossless echo\n"
                      "    struct %SRaw raw;\n", e->prefix);

    // A required member needs no presence bit but can still need a null bit, so
    // a struct can want the second bank without the first.
    emit_bank(e, t, "has", false);
    emit_bank(e, t, "is_null", true);
    sb_cstr(&e->b, "};\n\n");
}

// The runtime's sections are all banner-marked; the schema's own types are the
// one section a reader came for, so they get the same treatment.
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

    // The description is of the value, not of its tag.
    emit_doc(e, t->doc, "");
    emit_aliases(e, t);
    sb_fmt(&e->b, "struct %S {\n", t->name);
    // Tag 0 is no branch at all, so a zeroed value reads as undecided rather
    // than as the first branch -- which the encoder would then write out by
    // reading a member that was never filled in. Reserved, not named: a decode
    // that succeeds always sets a real branch, so a name for zero would put a
    // case in every caller's switch that cannot occur.
    sb_fmt(&e->b, "    enum %SKind : uint%d_t {\n", t->name,
           t->un.n + 1 <= 256 ? 8 : t->un.n + 1 <= 65536 ? 16 : 32);
    for (int32_t i = 0; i < t->un.n; i++)
        sb_fmt(&e->b, "        %S%S_%S%s,\n", e->tag, up,
               schemac_screaming(e->a, t->un.variants[i].cname),
               i ? "" : " = 1");
    sb_cstr(&e->b, "    } kind;\n\n    union {\n");
    for (int32_t i = 0; i < t->un.n; i++) {
        Variant *v = &t->un.variants[i];
        // A null branch has no payload, so the tag is the whole of it.
        if (ir_at(e->ir, v->type)->kind == T_NULL) continue;
        sb_cstr(&e->b, "        ");
        bool ptr = emit_ref(e, v->type, "        ");
        sb_fmt(&e->b, "%s%s%S;\n", GAP(ptr),
               schemac_indirect(e->ir, v->type) ? "*" : "",
               schemac_snake(e->a, v->cname));
    }
    if (t->un.disc == DISC_NONE) {
        sb_fmt(&e->b,
            "\n        // These branches cannot be told apart from the document\n"
            "        // alone. Define %S_CHOOSE_%S(span) to name one while it is\n"
            "        // read -- your context knows what the document does not --\n"
            "        // or decode these bytes later with a branch decoder.\n"
            "        struct %SRaw undecided;\n", e->screaming, up, e->prefix);
    }
    sb_cstr(&e->b, "    };\n};\n\n");
}

// C++ scopes a nested enum's enumerators to the struct that holds it, so the
// tag names the declarations above write bare have to be lifted back out. All
// of them together, after the types rather than beside each one: plumbing set
// next to every struct is what nesting the enum was meant to be rid of.
//
// `using enum` says this in a line and is C++20; under C++17 it compiles with
// a warning rather than an error, which is no basis for a header, so that case
// names one constant apiece. Both arms are needed, not just for the caller:
// the generated decoder writes these names bare too, so without them the
// implementation itself stops compiling.
//
// One spelling no arm gives back is `enum %SKind` as a type, which is how C
// writes it -- a C++ elaborated specifier may not name an alias. C++ writes
// `%SKind`.
static void emit_cxx_tags(E *e)
{
    Ir     *ir = e->ir;
    int32_t n  = 0;
    for (TypeId id = 1; id < (TypeId)ir->n; id++)
        n += ir->types[id].kind == T_UNION && ir->types[id].name.n;
    if (!n) return;

    sb_cstr(&e->b,
        "\n// Tag names, where C++ would otherwise have lost them to the struct.\n"
        "#ifdef __cplusplus\n"
        "#  if __cplusplus >= 202002L\n");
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

    // The enum's own name, which every C++ version scopes to the struct.
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (t->kind != T_UNION || !t->name.n) continue;
        sb_fmt(&e->b, "using %SKind = %S::%SKind;\n", t->name, t->name, t->name);
    }
    sb_cstr(&e->b, "#endif\n");
}

static void emit_enum(E *e, TypeId id)
{
    Type *t  = ir_at(e->ir, id);
    Str   up = schemac_screaming(e->a, schemac_bare(e->ir, t->name));

    emit_doc(e, t->doc, "");
    emit_aliases(e, t);
    // Wide enough for the members: a uint8_t tag wraps silently past 256.
    // Values start at 1, leaving zero reserved and unnamed exactly as a union
    // tag does, so `= {0}` means nothing set wherever it is written and the
    // enum's named domain stays the schema's: these values and no others.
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

// prefixItems: fixed positions, then whatever `items` allows after them.
static void emit_tuple(E *e, TypeId id)
{
    Type *t = ir_at(e->ir, id);
    emit_doc(e, t->doc, "");
    emit_aliases(e, t);
    sb_fmt(&e->b, "struct %S {\n", t->name);
    for (int32_t i = 0; i < t->tup.n; i++) {
        Field *f = &t->tup.fields[i];
        if (f->doc.n) {
            sb_ch(&e->b, '\n');
            emit_doc(e, f->doc, "    ");
        }
        sb_cstr(&e->b, "    ");
        bool ptr = emit_ref(e, f->type, "    ");
        sb_fmt(&e->b, "%s%s%S;\n", GAP(ptr),
               schemac_indirect(e->ir, f->type) ? "*" : "", f->cname);
    }
    if (t->tup.rest != NO_TYPE) {
        sb_cstr(&e->b, "\n    // members beyond the fixed positions\n    struct { ");
        bool ptr = emit_ref(e, t->tup.rest, "    ");
        sb_fmt(&e->b, "%s%s*v; uint32_t n; } rest;\n", GAP(ptr),
               schemac_indirect(e->ir, t->tup.rest) ? "*" : "");
    }
    sb_cstr(&e->b, "};\n\n");
}

static void emit_slice(E *e, TypeId id)
{
    Type *t = ir_at(e->ir, id);
    emit_doc(e, t->doc, "");
    emit_aliases(e, t);
    sb_fmt(&e->b, "struct %S {\n", t->name);
    if (t->kind == T_MAP) {
        sb_cstr(&e->b, "    struct { const char *k; ");
        bool ptr = emit_ref(e, t->map.val, "    ");
        sb_fmt(&e->b, "%s%sv; } *v;\n", GAP(ptr),
               schemac_indirect(e->ir, t->map.val) ? "*" : "");
    } else {
        sb_cstr(&e->b, "    ");
        bool ptr = emit_ref(e, t->arr.elem, "    ");
        sb_fmt(&e->b, "%s%s*v;\n", GAP(ptr),
               schemac_indirect(e->ir, t->arr.elem) ? "*" : "");
    }
    sb_cstr(&e->b, "    uint32_t n;\n};\n\n");
}

static void emit_deps(E *e, TypeId id)
{
    if (id == NO_TYPE) return;
    Type *t = ir_at(e->ir, id);
    if (schemac_indirect(e->ir, id)) return;
    if (t->name.n) { emit_def(e, id); return; }

    switch (t->kind) {
    case T_STRUCT:
        for (int32_t i = 0; i < t->st.n; i++) emit_deps(e, t->st.fields[i].type);
        emit_deps(e, t->st.extra);
        return;
    case T_TUPLE:
        for (int32_t i = 0; i < t->tup.n; i++) emit_deps(e, t->tup.fields[i].type);
        emit_deps(e, t->tup.rest);
        return;
    case T_UNION:
        for (int32_t i = 0; i < t->un.n; i++) emit_deps(e, t->un.variants[i].type);
        return;
    case T_ARRAY: emit_deps(e, t->arr.elem); return;
    case T_MAP:   emit_deps(e, t->map.val);  return;
    default:      return;
    }
}

static void emit_def(E *e, TypeId id)
{
    if (id == NO_TYPE || e->done[id]) return;
    Type *t = ir_at(e->ir, id);
    if (t->name.n == 0) return;
    e->done[id] = true;

    switch (t->kind) {
    case T_ENUM: emit_enum(e, id); return;
    case T_STRUCT:
        for (int32_t i = 0; i < t->st.n; i++) emit_deps(e, t->st.fields[i].type);
        emit_deps(e, t->st.extra);
        emit_struct(e, id);
        return;
    case T_UNION:
        for (int32_t i = 0; i < t->un.n; i++) emit_deps(e, t->un.variants[i].type);
        emit_union(e, id);
        return;
    case T_TUPLE:
        for (int32_t i = 0; i < t->tup.n; i++) emit_deps(e, t->tup.fields[i].type);
        emit_deps(e, t->tup.rest);
        emit_tuple(e, id);
        return;
    case T_MAP:
        emit_deps(e, t->map.val);
        emit_slice(e, id);
        return;
    case T_ARRAY:
        emit_deps(e, t->arr.elem);
        emit_slice(e, id);
        return;
    // A definition can name a scalar as easily as a struct, and since the
    // typedefs went there is no C name to give it -- uses of it get the
    // underlying type. The name and what the schema said of it are left here,
    // beside the first definition that names it, so looking one up still lands
    // somewhere.
    case T_RAW:
    case T_STR:
    case T_BYTES:
    case T_BOOL:
    case T_INT:
    case T_NUM:
        sb_fmt(&e->b, "\n// %S is ", t->name);
        emit_ref(e, id, "");
        sb_cstr(&e->b, ".\n");
        emit_doc(e, t->doc, "");
        return;
    default:
        return;
    }
}

// --- header ------------------------------------------------------------------

// A dropped optional block takes its own blank line with it but leaves the one
// above it, so the seams between the emitted pieces collect runs of blank
// lines. One is a paragraph break; two in a row is a hole.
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
    Names nm = schemac_names(ir, a);
    E     e  = {
        .ir        = ir,
        .a         = a,
        .b         = sb_new(a),
        .prefix    = nm.prefix,
        .tag       = nm.tag,
        .module    = nm.module,
        .screaming = nm.screaming,
        .done      = New(a, bool, ir->n),
    };
    Str lower = nm.lower;

    // The decoders and encoders are built first, though they go last: which of
    // the runtime this schema reaches is read off their text, below.
    Sb gen = sb_new(a);
    emit_decoders(ir, a, &gen);
    emit_encoders(ir, a, &gen);
    Str code = sb_done(&gen, a);

    // Then which of the runtime's optional parts that code reaches. The spans
    // come first in opts so that their verdicts can be split below into the
    // ones the types need above them and the ones only the runtime reaches.
    Opt     opts[MAX_OPT];
    int32_t n_val = runtime_opts(values_h, opts, 0);
    int32_t n_opt = runtime_opts(runtime_h, opts, n_val);
    n_opt = runtime_opts(runtime_c, opts, n_opt);
    const char *srcs[] = {values_h, runtime_h, runtime_c};
    runtime_keep(a, opts, n_opt, code, &nm, srcs, 3);

    // argv reaches the block comment below, and a path can hold anything.
    Sb cmd = sb_new(a);
    schemac_comment(&cmd, ir->command);
    Str command = sb_done(&cmd, a);

    // stb style: the knobs are documented here rather than being flags on the
    // generator, so a decision can be changed without regenerating.
    sb_fmt(&e.b,
        "/* %S.h - generated by schemac %s. Do not edit; regenerate with:\n"
        "\n"
        "       %S\n"
        "\n"
        "   Structs, decoders and encoders for this schema, over <stdint.h>,\n"
        "   <stddef.h> and <string.h> and nothing else. In *one* C file:\n"
        "\n"
        "      #define %S_IMPLEMENTATION\n"
        "      #include \"%S.h\"\n"
        "\n"
        "   Options, in that unit. A release build trusts its input:\n"
        "   %S_VALIDATE follows NDEBUG. An encode always checks your own\n"
        "   values, bar the duplicate key that costs a scan. Without\n"
        "   %S_DEFAULTS you define %S_fail and %S_enc_fail. The licence\n"
        "   is at the foot of this file.\n"
        "\n"
        "     %S_VALIDATE 0|1    check the peer's bytes on decode\n"
        "     %S_PRETTY          lay encoded output Elm style, not one line\n"
        "     %S_DEFAULTS        arena and failure hooks; define in one unit\n"
        "     %S_MAX_DEPTH 512   how deep a document may nest before refusal\n"
        "*/\n"
        "#ifdef __cplusplus\nextern \"C\" {\n#endif\n\n"
        ,
        lower, SCHEMAC_VERSION, command,
        e.screaming, lower,
        e.screaming, e.screaming, lower, lower,
        e.screaming, e.screaming, e.screaming, e.screaming);

    // Two prefixes differing only in case share one guard, so the second
    // header would be skipped in silence. The spelling marker makes that a
    // diagnostic instead.
    sb_fmt(&e.b, "#if defined(%S_H) && !defined(%S_H_%S)\n", e.screaming,
           e.screaming, e.module);
    sb_fmt(&e.b, "#error \"%S_H is already defined by a header whose name "
                 "differs only in case\"\n#endif\n\n", e.screaming);
    sb_fmt(&e.b, "#ifndef %S_H\n#define %S_H\n#define %S_H_%S\n\n",
           e.screaming, e.screaming, e.screaming, e.module);
    sb_fmt(&e.b, "#include <stdint.h>\n#include <stddef.h>\n\n");

    // The types and the entry points taking them are built before the spans
    // they are spelled in terms of: which spans belong above them is read off
    // this text, and the rest go down with the runtime.
    Sb outer = e.b;
    e.b = sb_new(a);

    emit_banner(&e, "types");

    // Then a forward declaration for the types in a cycle, which are exactly
    // the ones that can be named before they are defined: emit_deps walks a
    // definition's members before emitting it, and stops only at the pointer
    // closing a cycle. Everything else already follows what it names.
    bool cycles = false;
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (!schemac_has_fn(t) || !t->in_cycle) continue;
        sb_fmt(&e.b, "struct %S;\n", t->name);
        cycles = true;
    }
    if (cycles) sb_ch(&e.b, '\n');

    for (TypeId id = 1; id < (TypeId)ir->n; id++) emit_def(&e, id);

    // One decoder per definition. `buf` is rewritten in place and must outlive
    // every value read from it; failure goes through the hook, so there is no
    // return value to forget to check.
    emit_banner(&e, "decode and encode");
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (!t->is_def || !schemac_has_fn(t)) continue;
        sb_fmt(&e.b, "void %S(char *buf, size_t n,\n"
                     "        struct %SArena *perm, struct %SArena *scratch,\n"
                     "        struct %S *out);\n",
               schemac_entry(ir, a, "decode", t->name),
               e.prefix, e.prefix, t->name);
    }

    // One encoder per definition, snprintf-style: the length needed is always
    // returned, and only what fits in `cap` is written.
    sb_ch(&e.b, '\n');
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (!t->is_def || !schemac_has_fn(t)) continue;
        sb_fmt(&e.b, "size_t %S(const struct %S *v, char *out,\n"
                     "        size_t cap);\n",
               schemac_entry(ir, a, "encode", t->name), t->name);
    }

    emit_cxx_tags(&e);

    Str types = sb_done(&e.b, a);
    e.b = outer;

    // A span goes above the types if they name it, and stays with the runtime
    // if only the runtime reaches it. One a header reaches nowhere is dropped.
    bool below[MAX_OPT];
    for (int32_t i = 0; i < n_val; i++) {
        Str      s  = opt_emitted(a, &nm, opts[i].sym);
        bool     up = find(types.p, types.p + types.n, s);
        below[i]    = opts[i].want && !up;
        opts[i].want = up;
    }
    emit_runtime(&e.b, values_h, &nm, opts, n_opt);

    sb_str(&e.b, types);

    // Everything else the runtime declares: the arena's body, the error enum,
    // the decoder and encoder state, and the primitives the implementation
    // calls. None of it is needed to read the types or to call an entry point.
    sb_fmt(&e.b,
        "\n/* The runtime below is internal to whichever translation unit\n"
        "   implements this: the compiler sees it and the decoders as one\n"
        "   unit, inlines across the boundary, and drops whatever this\n"
        "   schema never reaches. */\n"
        "#define %S__API [[maybe_unused]] static\n\n", e.screaming);
    for (int32_t i = 0; i < n_val; i++) opts[i].want = below[i];
    emit_runtime(&e.b, values_h, &nm, opts, n_opt);
    emit_runtime(&e.b, runtime_h, &nm, opts, n_opt);

    // The encoders' own hook, separate from the decoders'. The two report
    // different things: a decode failure is about bytes a peer sent and points
    // into them, an encode failure is about a value this program built and
    // names it. One `at` parameter cannot be both, and a name arriving where a
    // buffer position was expected is indistinguishable from an offset.
    sb_fmt(&e.b,
        "\n/* Supplied by the caller, like %S_fail, and with the same contract:\n"
        "   it may log, longjmp or abort, but must not return normally. Raised\n"
        "   when a value cannot be written as it stands -- a required member\n"
        "   left null, a union tag never chosen, a key that would go out twice.\n"
        "   That is this program's own bug, so it is checked in every build.\n"
        "\n"
        "   `what` names the value: \"CallToolResultResponse_Result\",\n"
        "   \"Tool.name\", or the offending key. A string, never an offset. */\n"
        "void %S_enc_fail(const char *what, enum %SErr err);\n",
        lower, lower, e.prefix);
    sb_fmt(&e.b, "#ifndef %S__ENC_FAIL\n"
                 "#  define %S__ENC_FAIL(what, err) %S_enc_fail((what), (err))\n"
                 "#endif\n", e.screaming, e.screaming, lower);

    sb_fmt(&e.b, "\n#endif // %S_H\n\n", e.screaming);
    sb_fmt(&e.b, "#ifdef %S_DEFAULTS\n#ifndef %S_DEFAULTS_DECLARED\n"
                 "#define %S_DEFAULTS_DECLARED\n",
           e.screaming, e.screaming, e.screaming);
    emit_runtime(&e.b, defaults_h, &nm, opts, 0);
    sb_cstr(&e.b, "#endif\n#endif\n\n");

    // STB style: one header, with the implementation behind a macro that
    // exactly one translation unit defines.
    sb_fmt(&e.b, "\n#ifdef %S_IMPLEMENTATION\n#ifndef %S_IMPLEMENTED\n"
                 "#define %S_IMPLEMENTED\n\n",
           e.screaming, e.screaming, e.screaming);
    emit_runtime(&e.b, runtime_c, &nm, opts, n_opt);
    sb_ch(&e.b, '\n');
    sb_fmt(&e.b, "#ifdef %S_DEFAULTS\n", e.screaming);
    emit_runtime(&e.b, defaults_c, &nm, opts, 0);
    sb_cstr(&e.b, "#endif\n\n");

    sb_str(&e.b, code);
    // Nothing below needs these, and a caller should not inherit them.
    sb_fmt(&e.b, "\n#undef %S__API\n#undef %S__NEW\n#undef %S__ONES\n"
                 "#undef %S__HIGHS\n#undef %S_ENC_NEST\n",
           e.screaming, e.screaming, e.screaming, e.screaming, e.screaming);
    if (opt_kept(opts, n_opt, S("SCHEMAC__ONCE")))
        sb_fmt(&e.b, "#undef %S__ONCE\n", e.screaming);
    // The float reader's tables, and so present only where it is.
    if (opt_kept(opts, n_opt, S("schemac_f64")))
        sb_fmt(&e.b, "#undef %S__POW10_EXACT_MAX\n"
                     "#undef %S__MANTISSA_EXACT_DIGITS\n",
               e.screaming, e.screaming);
    sb_fmt(&e.b, "\n#endif // %S_IMPLEMENTED\n#endif // %S_IMPLEMENTATION\n"
                 "\n#ifdef __cplusplus\n}\n#endif\n",
           e.screaming, e.screaming);

    // At the foot, stb style: it has to be in the file, and nobody opening one
    // came to read it first.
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

    return squeeze_blanks(a, sb_done(&e.b, a));
}

