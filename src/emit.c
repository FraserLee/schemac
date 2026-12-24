// Emits the generated header: enums, structs, tagged unions, presence bits.
#include "emit.h"

#include <string.h>

// The runtime is kept as ordinary source under runtime/, so that it compiles
// and is tested standalone, and is pulled in here at compile time rather than
// being generated.
static const char runtime_h[] = {
#embed "../runtime/schemac.h"
    , 0
};
static const char runtime_c[] = {
#embed "../runtime/schemac.c"
    , 0
};

typedef struct {
    Ir   *ir;
    Arena *a;
    Sb    b;
    Str   prefix; // as given, e.g. Mcp
    Str   screaming; // upper case, e.g. MCP
    bool *done;
} E;

// Rewrites the runtime's own prefix to this schema's. Doing it by token keeps
// one copy of the runtime rather than a generated one that nothing can test.
static void emit_runtime(Sb *b, const char *src, Str prefix, Str lower,
                         Str screaming)
{
    static const char own[] = "schemac";
    enum { OWN = sizeof own - 1 };
    static const char include[] = "#include \"schemac.h\"";
    enum { INCLUDE = sizeof include - 1 };

    for (const char *p = src; *p;) {
        if (strncmp(p, include, INCLUDE) == 0)      { p += INCLUDE; }
        else if (strncmp(p, "SCHEMAC", OWN) == 0)   { sb_str(b, screaming); p += OWN; }
        else if (strncmp(p, "Schemac", OWN) == 0)   { sb_str(b, prefix);    p += OWN; }
        else if (strncmp(p, own, OWN) == 0)         { sb_str(b, lower);     p += OWN; }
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

// Member names come through here, so this is where a name that lands on a C
// keyword gets out of its way.
static bool is_keyword(Str s)
{
    static const char *kw[] = {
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

Str schemac_snake(Arena *a, Str s)
{
    Str up = schemac_screaming(a, s);
    for (ptrdiff_t i = 0; i < up.n; i++)
        if (up.p[i] >= 'A' && up.p[i] <= 'Z') up.p[i] = (char)(up.p[i] - 'A' + 'a');
    return is_keyword(up) ? str_cat(a, up, S("_")) : up;
}

// Name without the prefix, for building member and tag names.
Str schemac_bare(Ir *ir, Str name)
{
    if (name.n > ir->prefix.n && str_eq((Str){name.p, ir->prefix.n}, ir->prefix))
        return str_cut(name, ir->prefix.n);
    return name;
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

// A member whose type closes a cycle is stored as a pointer; otherwise the two
// definitions would each need the other complete.
bool schemac_indirect(Ir *ir, TypeId id)
{
    Type *t = ir_at(ir, id);
    return t->in_cycle && t->name.n > 0;
}


// Writes the type of one member, up to but not including its name.
static void emit_ref(E *e, TypeId id, const char *indent);

void schemac_emit_ref(Ir *ir, Sb *b, TypeId id, Str prefix, const char *indent)
{
    E e = {.ir = ir, .b = *b, .prefix = prefix};
    emit_ref(&e, id, indent ? indent : "");
    *b = e.b;
}

static void emit_ref(E *e, TypeId id, const char *indent)
{
    Type *t = ir_at(e->ir, id);
    if (t->name.n) { sb_fmt(&e->b, "%S", t->name); return; }

    switch (t->kind) {
    case T_BOOL:  sb_cstr(&e->b, "bool");                     return;
    case T_NULL:  sb_cstr(&e->b, "char");                     return;
    case T_INT:
    case T_NUM:   sb_cstr(&e->b, num_ctype(t->num.repr));     return;
    case T_STR:   sb_fmt(&e->b, "%SStr", e->prefix);          return;
    case T_BYTES: sb_fmt(&e->b, "%SBytes", e->prefix);        return;
    case T_RAW:   sb_fmt(&e->b, "%SRaw", e->prefix);          return;
    case T_ARRAY: {
        sb_cstr(&e->b, "struct { ");
        emit_ref(e, t->arr.elem, indent);
        sb_fmt(&e->b, " %s*v; uint32_t n; }", schemac_indirect(e->ir, t->arr.elem) ? "*" : "");
        return;
    }
    case T_MAP: {
        sb_fmt(&e->b, "struct { struct { %SStr k; ", e->prefix);
        emit_ref(e, t->map.val, indent);
        sb_fmt(&e->b, " %sv; } *v; uint32_t n; }",
               schemac_indirect(e->ir, t->map.val) ? "*" : "");
        return;
    }
    case T_STRUCT: {
        sb_cstr(&e->b, "struct {\n");
        for (int32_t i = 0; i < t->st.n; i++) {
            sb_fmt(&e->b, "%s    ", indent);
            emit_ref(e, t->st.fields[i].type, indent);
            sb_fmt(&e->b, " %s%S;\n", schemac_indirect(e->ir, t->st.fields[i].type) ? "*" : "",
                   t->st.fields[i].cname);
        }
        sb_fmt(&e->b, "%s}", indent);
        return;
    }
    case T_TUPLE:
    case T_ENUM:
    case T_UNION:
        die("%s %.*s should have been named",
            t->kind == T_ENUM ? "enum" : t->kind == T_TUPLE ? "tuple" : "union",
            (int)t->path.n, t->path.p);
    }
}

// --- definitions -------------------------------------------------------------

static bool optional_fields(const Type *t)
{
    for (int32_t i = 0; i < t->st.n; i++)
        if (!t->st.fields[i].required) return true;
    return false;
}

static bool nullable_fields(const Type *t)
{
    for (int32_t i = 0; i < t->st.n; i++)
        if (t->st.fields[i].nullable) return true;
    return false;
}

static int32_t count_nullable(const Type *t)
{
    int32_t n = 0;
    for (int32_t i = 0; i < t->st.n; i++) n += t->st.fields[i].nullable;
    return n;
}

// A required member needs no presence bit but still needs a null bit, so a
// struct can want bits without having an optional member at all.
static bool wants_bits(const Type *t)
{
    return optional_fields(t) || nullable_fields(t);
}

static int32_t count_optional(const Type *t)
{
    int32_t n = 0;
    for (int32_t i = 0; i < t->st.n; i++) n += !t->st.fields[i].required;
    return n;
}

// One bit per optional member, then one per member that can be null, in as
// many 64-bit words as that needs.
static int32_t presence_bits(const Type *t)
{
    return count_optional(t) + count_nullable(t);
}

static int32_t presence_words(const Type *t)
{
    return (presence_bits(t) + 63) / 64;
}

// Read and written through a macro so the storage can widen past one word
// without changing how a caller tests a member.
static void emit_bit(E *e, Str owner, Str kind, Str member, int32_t bit,
                     int32_t words)
{
    Str m = schemac_screaming(e->a, member);
    if (words == 1) {
        sb_fmt(&e->b, "#define %S_%S_%S_%S(v) (((v).present >> %d) & 1)\n",
               e->screaming, owner, kind, m, bit);
        sb_fmt(&e->b, "#define %S_%S_SET_%S_%S(v) ((v).present |= UINT64_C(1) << %d)\n",
               e->screaming, owner, kind, m, bit);
        return;
    }
    sb_fmt(&e->b, "#define %S_%S_%S_%S(v) (((v).present[%d] >> %d) & 1)\n",
           e->screaming, owner, kind, m, bit / 64, bit % 64);
    sb_fmt(&e->b, "#define %S_%S_SET_%S_%S(v)"
                  " ((v).present[%d] |= UINT64_C(1) << %d)\n",
           e->screaming, owner, kind, m, bit / 64, bit % 64);
}

static void emit_struct(E *e, TypeId id)
{
    Type *t    = ir_at(e->ir, id);
    Str   up   = schemac_screaming(e->a, schemac_bare(e->ir, t->name));

    emit_doc(e, t->doc, "");
    sb_fmt(&e->b, "struct %S {\n", t->name);

    if (wants_bits(t)) {
        int32_t words = presence_words(t);
        if (words == 1) sb_cstr(&e->b, "    uint64_t present;\n");
        else            sb_fmt(&e->b, "    uint64_t present[%d];\n", words);
    }
    for (int32_t i = 0; i < t->st.n; i++) {
        Field *f = &t->st.fields[i];
        if (f->doc.n) { sb_ch(&e->b, '\n'); emit_doc(e, f->doc, "    "); }
        sb_cstr(&e->b, "    ");
        emit_ref(e, f->type, "    ");
        sb_fmt(&e->b, " %s%S;", schemac_indirect(e->ir, f->type) ? "*" : "", f->cname);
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
        sb_fmt(&e->b, "\n    struct { struct { %SStr k; ", e->prefix);
        emit_ref(e, t->st.extra, "    ");
        sb_fmt(&e->b, " %sv; } *v; uint32_t n; } extra;\n",
               schemac_indirect(e->ir, t->st.extra) ? "*" : "");
    }
    if (t->st.keep_raw)
        sb_fmt(&e->b, "\n    // the whole object, for lossless echo\n"
                      "    %SRaw raw;\n", e->prefix);
    sb_cstr(&e->b, "};\n");

    if (wants_bits(t)) {
        int32_t words = presence_words(t);
        int32_t n_opt = count_optional(t);
        sb_ch(&e->b, '\n');

        int32_t bit = 0;
        for (int32_t i = 0; i < t->st.n; i++) {
            if (t->st.fields[i].required) continue;
            emit_bit(e, up, S("HAS"), t->st.fields[i].cname, bit++, words);
        }
        // Null bits are packed densely over every nullable member, required or
        // not, so they do not follow the optional members' numbering.
        bit = 0;
        for (int32_t i = 0; i < t->st.n; i++) {
            if (!t->st.fields[i].nullable) continue;
            emit_bit(e, up, S("NULL"), t->st.fields[i].cname, n_opt + bit++,
                     words);
        }
    }
    sb_ch(&e->b, '\n');
}

static void emit_union(E *e, TypeId id)
{
    Type *t  = ir_at(e->ir, id);
    Str   up = schemac_screaming(e->a, schemac_bare(e->ir, t->name));

    emit_doc(e, t->doc, "");
    // Tag 0 is no branch at all, so a zeroed value reads as undecided rather
    // than as the first branch -- which the encoder would then write out by
    // reading a member that was never filled in.
    sb_fmt(&e->b, "typedef enum : uint%d_t {\n",
           t->un.n + 1 <= 256 ? 8 : t->un.n + 1 <= 65536 ? 16 : 32);
    sb_fmt(&e->b, "    %S_%S_NONE = 0,\n", e->screaming, up);
    for (int32_t i = 0; i < t->un.n; i++)
        sb_fmt(&e->b, "    %S_%S_%S,\n", e->screaming, up,
               schemac_screaming(e->a, t->un.variants[i].cname));
    sb_fmt(&e->b, "} %SKind;\n\n", t->name);

    sb_fmt(&e->b, "struct %S {\n    %SKind kind;\n    union {\n", t->name, t->name);
    for (int32_t i = 0; i < t->un.n; i++) {
        Variant *v = &t->un.variants[i];
        // A null branch has no payload, so the tag is the whole of it.
        if (ir_at(e->ir, v->type)->kind == T_NULL) continue;
        sb_cstr(&e->b, "        ");
        emit_ref(e, v->type, "        ");
        sb_fmt(&e->b, " %s%S;\n", schemac_indirect(e->ir, v->type) ? "*" : "",
               schemac_snake(e->a, v->cname));
    }
    if (t->un.disc == DISC_NONE) {
        Str up = schemac_screaming(e->a, schemac_bare(e->ir, t->name));
        sb_fmt(&e->b,
            "\n        // These branches cannot be told apart from the document\n"
            "        // alone. Define %S_CHOOSE_%S(span) to name one while it is\n"
            "        // read -- your context knows what the document does not --\n"
            "        // or decode these bytes later with a branch decoder.\n"
            "        %SRaw undecided;\n", e->screaming, up, e->prefix);
    }
    sb_cstr(&e->b, "    };\n};\n\n");
}

static void emit_enum(E *e, TypeId id)
{
    Type *t  = ir_at(e->ir, id);
    Str   up = schemac_screaming(e->a, schemac_bare(e->ir, t->name));

    emit_doc(e, t->doc, "");
    // Wide enough for the members: a uint8_t tag wraps silently past 256.
    sb_fmt(&e->b, "typedef enum : uint%d_t {\n",
           t->en.n <= 256 ? 8 : t->en.n <= 65536 ? 16 : 32);
    for (int32_t i = 0; i < t->en.n; i++) {
        sb_fmt(&e->b, "    %S_%S_%S, // \"", e->screaming, up, t->en.names[i]);
        schemac_comment(&e->b, t->en.values[i]);
        sb_cstr(&e->b, "\"\n");
    }
    sb_fmt(&e->b, "} %S;\n\n", t->name);
}

// prefixItems: fixed positions, then whatever `items` allows after them.
static void emit_tuple(E *e, TypeId id)
{
    Type *t = ir_at(e->ir, id);
    emit_doc(e, t->doc, "");
    sb_fmt(&e->b, "struct %S {\n", t->name);
    for (int32_t i = 0; i < t->tup.n; i++) {
        Field *f = &t->tup.fields[i];
        if (f->doc.n) {
            sb_ch(&e->b, '\n');
            emit_doc(e, f->doc, "    ");
        }
        sb_cstr(&e->b, "    ");
        emit_ref(e, f->type, "    ");
        sb_fmt(&e->b, " %s%S;\n", schemac_indirect(e->ir, f->type) ? "*" : "", f->cname);
    }
    if (t->tup.rest != NO_TYPE) {
        sb_cstr(&e->b, "\n    // members beyond the fixed positions\n    struct { ");
        emit_ref(e, t->tup.rest, "    ");
        sb_fmt(&e->b, " %s*v; uint32_t n; } rest;\n",
               schemac_indirect(e->ir, t->tup.rest) ? "*" : "");
    }
    sb_cstr(&e->b, "};\n\n");
}

// The C type a named scalar stands for, ignoring the name itself.
static void emit_ref_unnamed(E *e, TypeId id)
{
    Type *t = ir_at(e->ir, id);
    Str   keep = t->name;
    t->name = (Str){0};
    emit_ref(e, id, "");
    t->name = keep;
}

static void emit_slice(E *e, TypeId id)
{
    Type *t = ir_at(e->ir, id);
    emit_doc(e, t->doc, "");
    sb_fmt(&e->b, "struct %S {\n", t->name);
    if (t->kind == T_MAP) {
        sb_fmt(&e->b, "    struct { %SStr k; ", e->prefix);
        emit_ref(e, t->map.val, "    ");
        sb_fmt(&e->b, " %sv; } *v;\n", schemac_indirect(e->ir, t->map.val) ? "*" : "");
    } else {
        sb_cstr(&e->b, "    ");
        emit_ref(e, t->arr.elem, "    ");
        sb_fmt(&e->b, " %s*v;\n", schemac_indirect(e->ir, t->arr.elem) ? "*" : "");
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
    case T_ENUM:
        emit_enum(e, id);
        return;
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
    default:
        return;
    }
}

// --- header ------------------------------------------------------------------

Str emit_header(Ir *ir, Arena *a)
{
    E e = {
        .ir        = ir,
        .a         = a,
        .b         = sb_new(a),
        .prefix    = ir->prefix,
        .screaming = schemac_screaming(a, ir->prefix),
        .done      = New(a, bool, ir->n),
    };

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
        "   Structs, decoders and encoders for this schema. Depends on nothing\n"
        "   but <stdint.h>, <stddef.h> and <string.h>.\n"
        "\n"
        "   To use, do this in *one* C file:\n"
        "      #define %S_IMPLEMENTATION\n"
        "      #include \"%S.h\"\n"
        "\n"
        "COMPILE-TIME OPTIONS\n"
        "\n"
        "  #define %S_VALIDATE 0 | 1\n"
        "\n"
        "     Whether a decode checks what it is given. Follows NDEBUG when\n"
        "     unset, so a release build trusts its input. Set it to 1 for a\n"
        "     server reading untrusted traffic. Implementation unit only.\n"
        "\n"
        "  #define %S_PRETTY\n"
        "\n"
        "     Lay encoded output out Elm style instead of on one line. Only\n"
        "     needed where %S_IMPLEMENTATION is.\n"
        "\n"
        "  #define %S_DEFAULTS\n"
        "\n"
        "     Supply a heap-backed arena and a failure hook that aborts, so\n"
        "     this works without you writing either. Define it in exactly one\n"
        "     translation unit. Without it you define %S_fail yourself.\n"
        "\n"
        "  #define %S_MAX_DEPTH 512\n"
        "\n"
        "     How deeply a document may nest before it is refused.\n"
        "     Implementation unit only.\n"
        "\n"
        "LICENCE\n"
        "\n"
        "  Copyright (c) 2026 the schemac authors.\n"
        "\n"
        "  Permission is hereby granted, free of charge, to any person\n"
        "  obtaining a copy of this software and associated documentation\n"
        "  files (the \"Software\"), to deal in the Software without\n"
        "  restriction, including without limitation the rights to use, copy,\n"
        "  modify, merge, publish, distribute, sublicense, and/or sell copies\n"
        "  of the Software, and to permit persons to whom the Software is\n"
        "  furnished to do so, subject to the following conditions:\n"
        "\n"
        "  The above copyright notice and this permission notice shall be\n"
        "  included in all copies or substantial portions of the Software.\n"
        "\n"
        "  THE SOFTWARE IS PROVIDED \"AS IS\", WITHOUT WARRANTY OF ANY KIND,\n"
        "  EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF\n"
        "  MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND\n"
        "  NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT\n"
        "  HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,\n"
        "  WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING\n"
        "  FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR\n"
        "  OTHER DEALINGS IN THE SOFTWARE.\n"
        "*/\n"
        "#ifdef __cplusplus\nextern \"C\" {\n#endif\n\n"
        ,
        schemac_snake(a, ir->prefix), SCHEMAC_VERSION, command,
        e.screaming, schemac_snake(a, ir->prefix),
        e.screaming, e.screaming, e.screaming, e.screaming,
        schemac_snake(a, ir->prefix), e.screaming, e.screaming);

    // Two prefixes differing only in case share one guard, so the second
    // header would be skipped in silence. The spelling marker makes that a
    // diagnostic instead.
    sb_fmt(&e.b, "#if defined(%S_H) && !defined(%S_H_%S)\n", e.screaming,
           e.screaming, e.prefix);
    sb_fmt(&e.b, "#error \"%S_H is already defined by a header whose prefix "
                 "differs only in case\"\n#endif\n\n", e.screaming);
    sb_fmt(&e.b, "#ifndef %S_H\n#define %S_H\n#define %S_H_%S\n\n",
           e.screaming, e.screaming, e.screaming, e.prefix);
    sb_fmt(&e.b, "#include <stdint.h>\n#include <stddef.h>\n\n");
    sb_fmt(&e.b,
        "/* The runtime is internal to whichever translation unit implements\n"
        "   this, so the compiler sees every decoder and the runtime it calls\n"
        "   as one unit: it inlines across the boundary and drops whatever this\n"
        "   schema never reaches. */\n"
        "#define %S__API [[maybe_unused]] static\n\n", e.screaming);

    emit_runtime(&e.b, runtime_h, e.prefix, schemac_snake(a, ir->prefix), e.screaming);
    sb_ch(&e.b, '\n');

    // Enums and opaque spans first: they have no dependencies, and every
    // other definition may need them complete.
    for (TypeId id = 1; id < (TypeId)ir->n; id++)
        if (ir->types[id].kind == T_ENUM && ir->types[id].name.n)
            emit_def(&e, id);
    // A definition can name a scalar as easily as a struct, and then it needs
    // a typedef of its own or every use of it dangles.
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (!t->name.n) continue;
        switch (t->kind) {
        case T_RAW:
        case T_STR:
        case T_BYTES:
        case T_BOOL:
        case T_INT:
        case T_NUM:
            emit_doc(&e, t->doc, "");
            sb_cstr(&e.b, "typedef ");
            emit_ref_unnamed(&e, id);
            sb_fmt(&e.b, " %S;\n", t->name);
            e.done[id] = true;
            break;
        default:
            break;
        }
    }
    sb_ch(&e.b, '\n');

    // Then a forward typedef for everything else, so that order of definition
    // stops mattering for pointers and cycles close themselves.
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (!t->name.n) continue;
        if (t->kind == T_STRUCT || t->kind == T_UNION || t->kind == T_TUPLE ||
            t->kind == T_MAP || t->kind == T_ARRAY)
            sb_fmt(&e.b, "typedef struct %S %S;\n", t->name, t->name);
    }
    sb_ch(&e.b, '\n');

    for (TypeId id = 1; id < (TypeId)ir->n; id++) emit_def(&e, id);

    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        for (int32_t k = 0; k < t->n_aliases; k++)
            sb_fmt(&e.b, "typedef %S %S;\n", t->name, t->aliases[k]);
    }

    // One decoder per definition. `buf` is rewritten in place and must outlive
    // every value read from it; failure goes through the hook, so there is no
    // return value to forget to check.
    sb_ch(&e.b, '\n');
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (!t->is_def || !t->name.n) continue;
        if (t->kind != T_STRUCT && t->kind != T_UNION && t->kind != T_TUPLE &&
            t->kind != T_MAP && t->kind != T_ARRAY) continue;
        sb_fmt(&e.b, "void %S_decode_%S(char *buf, size_t n,\n"
                     "        %SArena *perm, %SArena *scratch, %S *out);\n",
               schemac_snake(a, ir->prefix), schemac_snake(a, schemac_bare(ir, t->name)),
               e.prefix, e.prefix, t->name);
    }

    // One encoder per definition, snprintf-style: the length needed is always
    // returned, and only what fits in `cap` is written.
    sb_ch(&e.b, '\n');
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (!t->is_def || !t->name.n) continue;
        if (t->kind != T_STRUCT && t->kind != T_UNION && t->kind != T_TUPLE &&
            t->kind != T_MAP && t->kind != T_ARRAY) continue;
        sb_fmt(&e.b, "size_t %S_encode_%S(const %S *v, char *out, size_t cap);\n",
               schemac_snake(a, ir->prefix), schemac_snake(a, schemac_bare(ir, t->name)),
               t->name);
    }

    sb_fmt(&e.b, "\n#endif // %S_H\n\n", e.screaming);
    // Outside the declaration guard, so defining %S_DEFAULTS after a first
    // include still brings these in; defined under IMPLEMENTATION below.
    sb_fmt(&e.b,
        "#ifdef %S_DEFAULTS\n#ifndef %S_DEFAULTS_DECLARED\n"
        "#define %S_DEFAULTS_DECLARED\n"
        "typedef struct %S__Block %S__Block;\n"
        "typedef struct { %S__Block *last; } %SHeap;\n"
        "%SArena %S_heap(%SHeap *h);\n"
        "void %S_heap_free(%SHeap *h);\n"
        "#endif\n#endif\n\n",
        e.screaming, e.screaming, e.screaming, e.prefix, e.prefix, e.prefix, e.prefix,
        e.prefix, schemac_snake(a, ir->prefix), e.prefix,
        schemac_snake(a, ir->prefix), e.prefix);


    // STB style: one header, with the implementation behind a macro that
    // exactly one translation unit defines.
    sb_fmt(&e.b, "\n#ifdef %S_IMPLEMENTATION\n#ifndef %S_IMPLEMENTED\n"
                 "#define %S_IMPLEMENTED\n\n",
           e.screaming, e.screaming, e.screaming);
    emit_runtime(&e.b, runtime_c, e.prefix, schemac_snake(a, ir->prefix), e.screaming);
    sb_ch(&e.b, '\n');
    sb_fmt(&e.b,
        "#ifdef %S_DEFAULTS\n"
        "#include <stdio.h>\n"
        "#include <stdlib.h>\n"
        "\n"
        "// Blocks are chained, never moved: decoded values point into them.\n"
        "struct %S__Block { %S__Block *prev; size_t size; };\n"
        "\n"
        "static int %S__heap_grow(%SArena *a, size_t need)\n"
        "{\n"
        "    %SHeap *h = (%SHeap *)a->grow_ctx;\n"
        "    size_t size = (h->last ? h->last->size : (size_t)1 << 16) * 2;\n"
        "    while (size < need + sizeof(%S__Block)) size *= 2;\n"
        "\n"
        "    %S__Block *b = (%S__Block *)malloc(size);\n"
        "    if (!b) return 0;\n"
        "    b->prev = h->last;\n"
        "    b->size = size;\n"
        "    h->last = b;\n"
        "    a->beg = (char *)(b + 1);\n"
        "    a->end = (char *)b + size;\n"
        "    return 1;\n"
        "}\n"
        "\n"
        "%SArena %S_heap(%SHeap *h)\n"
        "{\n"
        "    return (%SArena){.grow = %S__heap_grow, .grow_ctx = h};\n"
        "}\n"
        "\n"
        "void %S_heap_free(%SHeap *h)\n"
        "{\n"
        "    for (%S__Block *b = h->last; b;) {\n"
        "        %S__Block *prev = b->prev;\n"
        "        free(b);\n"
        "        b = prev;\n"
        "    }\n"
        "    h->last = NULL;\n"
        "}\n"
        "\n"
        "void %S_fail(const char *at, %SErr err)\n"
        "{\n"
        "    fprintf(stderr, \"%S: decode failed at %%p, error %%d\\n\",\n"
        "            (const void *)at, (int)err);\n"
        "    abort();\n"
        "}\n"
        "#endif\n\n",
        e.screaming,
        e.prefix, e.prefix, // struct Block
        schemac_snake(a, ir->prefix), e.prefix, // heap_grow(Arena
        e.prefix, e.prefix, // Heap *h = (Heap *)
        e.prefix, // sizeof Block
        e.prefix, e.prefix, // Block *b = (Block *)
        e.prefix, schemac_snake(a, ir->prefix), e.prefix, // Arena heap(Heap *)
        e.prefix, schemac_snake(a, ir->prefix), // (Arena){ heap_grow
        schemac_snake(a, ir->prefix), e.prefix, // heap_free(Heap *)
        e.prefix, e.prefix, // Block *b, *prev
        schemac_snake(a, ir->prefix), e.prefix, // fail(at, Err)
        schemac_snake(a, ir->prefix)); // "prefix: decode"

    emit_decoders(ir, a, &e.b, schemac_snake(a, ir->prefix), e.screaming);
    emit_encoders(ir, a, &e.b, schemac_snake(a, ir->prefix), e.screaming);
    // Nothing below needs these, and a caller should not inherit them.
    sb_fmt(&e.b, "\n#undef %S__API\n#undef %S__NEW\n#undef %S__ONES\n"
                 "#undef %S__HIGHS\n#undef %S__POW10_EXACT_MAX\n"
                 "#undef %S__MANTISSA_EXACT_DIGITS\n",
           e.screaming, e.screaming, e.screaming, e.screaming, e.screaming,
           e.screaming);
    sb_fmt(&e.b, "\n#endif // %S_IMPLEMENTED\n#endif // %S_IMPLEMENTATION\n"
                 "\n#ifdef __cplusplus\n}\n#endif\n",
           e.screaming, e.screaming);

    return sb_done(&e.b, a);
}

