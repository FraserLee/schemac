// Emits the encoders. snprintf-style throughout: the length needed is always
// reported, only what fits is written, and nothing is allocated.
//
// What the encoder checks is not gated on <PREFIX>_VALIDATE. That switch is a
// statement about the peer; everything here is a statement about the caller's
// own value, and a program does not stop being wrong about itself because it
// was compiled with NDEBUG. Each check is a compare the value's own tag or
// pointer already answers, and what it buys is the difference between a crash
// and `"result":` with nothing after it going down the wire.
#include "emit.h"

#include <string.h>

typedef struct {
    Ir    *ir;
    Arena *a;
    Sb    *b;
    Str    prefix, tag, module, lower, screaming;
} N;

static void encode_value(N *n, TypeId id, Str v, const char *ind);

static Str join(N *n, const char *f, Str x, Str y)
{
    Sb b = sb_new(n->a);
    for (const char *p = f; *p; p++) {
        if (*p == '$')      sb_str(&b, x);
        else if (*p == '@') sb_str(&b, y);
        else                sb_ch(&b, *p);
    }
    return sb_done(&b, n->a);
}

static Str enc_fn(N *n, TypeId id)
{
    return join(n, "$_enc_@", n->lower, schemac_bare(n->ir, ir_at(n->ir, id)->name));
}

// --- leaves ------------------------------------------------------------------

static void encode_enum(N *n, TypeId id, Str v, const char *ind)
{
    Type *t  = ir_at(n->ir, id);
    Str   up = schemac_screaming(n->a, schemac_bare(n->ir, t->name));

    // One line per value, and the bodies line up under each other where the
    // widest of them still leaves the line inside 80 columns -- a switch over
    // constants reads as the table it is. Each body is measured by writing it
    // out and taking its length: %Q escapes on the way into the header, so a
    // value holding a quote, a control byte or UTF-8 is wider there than the
    // schema text it came from, and counting the schema text promised a width
    // the line did not keep.
    Str      *body  = New(n->a, Str, t->en.n ? t->en.n : 1);
    ptrdiff_t label = 0, widest = 0;
    for (int32_t i = 0; i < t->en.n; i++) {
        Str json = schemac_json(n->a, t->en.values[i]);
        Sb  b    = sb_new(n->a);
        sb_fmt(&b, "%S_put(e, \"\\\"%Q\\\"\", %d); break;", n->lower, json,
               (int)json.n + 2);
        body[i] = sb_done(&b, n->a);

        ptrdiff_t w = n->tag.n + up.n + t->en.names[i].n + 2;
        if (w > label)         label = w;
        if (body[i].n > widest) widest = body[i].n;
    }
    // Three forms, chosen for the switch and not case by case, so that what it
    // reads as does not change halfway down. `lead` is the indent plus `case `;
    // every form puts at least one space after the colon.
    //
    //   pad    the widest label sets a column and the bodies line up in it
    //   plain  one line each, one space, no column: the widest body does not
    //          leave room for the widest label
    //   split  the label on its own line with the body indented under it, the
    //          way it would be written by hand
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
        // A label or a body wider than the line on its own stays over: both are
        // one token, and breaking either is not this emitter's call to make.
        if (split) sb_fmt(n->b, "\n%s    ", ind);
        else
            for (ptrdiff_t s = pad ? label - w : 0; s >= 0; s--)
                sb_ch(n->b, ' ');
        sb_fmt(n->b, "%S\n", body[i]);
    }

    // NONE, or a value from outside the enum. Writing nothing would leave the
    // key with no value after its colon -- the same malformed output an unset
    // union tag used to produce, reached a different way.
    Sb d = sb_new(n->a);
    sb_fmt(&d, "%S__ENC_FAIL(\"%Q\", %S_ERR_MISSING); break;", n->screaming,
           schemac_bare(n->ir, t->name), n->screaming);
    Str fail = sb_done(&d, n->a);
    sb_fmt(n->b, "%sdefault:", ind);
    if (split || (ptrdiff_t)strlen(ind) + 9 + fail.n > 80)
        sb_fmt(n->b, "\n%s    ", ind);
    else
        sb_ch(n->b, ' ');
    sb_fmt(n->b, "%S\n", fail);

    sb_fmt(n->b, "%s}\n", ind);
}

static void encode_leaf(N *n, TypeId id, Str v, const char *ind)
{
    Type *t = ir_at(n->ir, id);
    switch (t->kind) {
    case T_BOOL:
        sb_fmt(n->b, "%s%S_put(e, %S ? \"true\" : \"false\", %S ? 4 : 5);\n",
               ind, n->lower, v, v);
        return;
    case T_INT:
        sb_fmt(n->b, "%s%S_enc_%s(e, %S);\n", ind, n->lower,
               (t->num.repr == NUM_U32 || t->num.repr == NUM_U64) ? "u64" : "i64", v);
        return;
    case T_NUM:   sb_fmt(n->b, "%s%S_enc_f64(e, %S);\n",   ind, n->lower, v); return;
    case T_STR:   sb_fmt(n->b, "%s%S_enc_cstr(e, %S);\n",  ind, n->lower, v); return;
    case T_BYTES: sb_fmt(n->b, "%s%S_enc_bytes(e, %S);\n", ind, n->lower, v); return;
    case T_RAW:   sb_fmt(n->b, "%s%S_enc_raw(e, %S);\n",   ind, n->lower, v); return;
    case T_NULL:  sb_fmt(n->b, "%s%S_put(e, \"null\", 4);\n", ind, n->lower);  return;
    default:      die("not a leaf");
    }
}

// --- containers --------------------------------------------------------------

static void encode_array(N *n, TypeId id, Str v, const char *ind)
{
    Type *t = ir_at(n->ir, id);
    Str   deep = join(n, "$        ", str_from(ind), (Str){0});

    sb_fmt(n->b, "%s%S_enc_open(e, '[');\n", ind, n->lower);
    sb_fmt(n->b, "%sfor (uint32_t i = 0; i < %S.n; i++) {\n", ind, v);
    sb_fmt(n->b, "%s    %S_enc_next(e, i == 0);\n", ind, n->lower);
    encode_value(n, t->arr.elem, join(n, "$.v[i]", v, (Str){0}), deep.p);
    sb_fmt(n->b, "%s}\n", ind);
    sb_fmt(n->b, "%s%S_enc_close(e, ']');\n", ind, n->lower);
}

static void encode_map(N *n, TypeId id, Str v, const char *ind)
{
    Type *t = ir_at(n->ir, id);
    Str   deep = join(n, "$        ", str_from(ind), (Str){0});

    sb_fmt(n->b, "%s%S_enc_open(e, '{');\n", ind, n->lower);
    sb_fmt(n->b, "%sfor (uint32_t i = 0; i < %S.n; i++) {\n", ind, v);
    sb_fmt(n->b, "%s    %S_enc_next(e, i == 0);\n", ind, n->lower);
    sb_fmt(n->b, "%s    %S_enc_cstr(e, %S.v[i].k);\n", ind, n->lower, v);
    sb_fmt(n->b, "%s    %S_enc_colon(e);\n", ind, n->lower);
    encode_value(n, t->map.val, join(n, "$.v[i].v", v, (Str){0}), deep.p);
    sb_fmt(n->b, "%s}\n", ind);
    sb_fmt(n->b, "%s%S_enc_close(e, '}');\n", ind, n->lower);
}

static void encode_tuple(N *n, TypeId id, Str v, const char *ind)
{
    Type *t    = ir_at(n->ir, id);
    Str   deep = join(n, "$        ", str_from(ind), (Str){0});

    sb_fmt(n->b, "%s%S_enc_open(e, '[');\n", ind, n->lower);
    for (int32_t i = 0; i < t->tup.n; i++) {
        sb_fmt(n->b, "%s%S_enc_next(e, %d);\n", ind, n->lower, i == 0);
        encode_value(n, t->tup.fields[i].type,
                     join(n, "$.@", v, t->tup.fields[i].cname), ind);
    }
    if (t->tup.rest != NO_TYPE) {
        sb_fmt(n->b, "%sfor (uint32_t i = 0; i < %S.rest.n; i++) {\n", ind, v);
        sb_fmt(n->b, "%s    %S_enc_next(e, 0);\n", ind, n->lower);
        encode_value(n, t->tup.rest, join(n, "$.rest.v[i]", v, (Str){0}), deep.p);
        sb_fmt(n->b, "%s}\n", ind);
    }
    sb_fmt(n->b, "%s%S_enc_close(e, ']');\n", ind, n->lower);
}

static void encode_struct(N *n, TypeId id, Str v, const char *ind)
{
    Type *t    = ir_at(n->ir, id);
    Str   deep = join(n, "$        ", str_from(ind), (Str){0});

    sb_fmt(n->b, "%s%S_enc_open(e, '{');\n", ind, n->lower);
    // keep_raw merges undeclared members afterwards, so it needs the comma
    // bookkeeping too.
    bool track_first = t->st.keep_raw;
    for (int32_t i = 0; i < t->st.n; i++)
        track_first |= !t->st.fields[i].required;
    if (track_first) sb_fmt(n->b, "%sint first = 1;\n", ind);

    for (int32_t i = 0; i < t->st.n; i++) {
        Field      *f     = &t->st.fields[i];
        Str         inner = f->required ? str_from(ind)
                                        : join(n, "$    ", str_from(ind), (Str){0});
        const char *at    = schemac_absent_at(n->ir, f->type);

        // A span carries its own answer: a null pointer is absent, a non-null
        // one with nothing behind it is present and empty. A null one is also
        // how a nullable member arrives, so the bit still has to be consulted.
        if (!f->required && !at)
            sb_fmt(n->b, "%sif (%S.has.%S) {\n", ind, v, f->cname);
        else if (!f->required && f->nullable)
            sb_fmt(n->b, "%sif (%S.%S%s || %S.is_null.%S) {\n", ind, v,
                   f->cname, at, v, f->cname);
        else if (!f->required)
            sb_fmt(n->b, "%sif (%S.%S%s) {\n", ind, v, f->cname, at);

        // Required and null is a bug here, not an empty value: writing "" for
        // it is valid-looking JSON with the wrong field in it.
        if (f->required && at) {
            sb_fmt(n->b, "%sif (!%S.%S%s", ind, v, f->cname, at);
            if (f->nullable) sb_fmt(n->b, " && !%S.is_null.%S", v, f->cname);
            sb_fmt(n->b, ")\n%s    %S__ENC_FAIL(\"", ind, n->screaming);
            // An inline sub-struct has no name of its own to give, so the key
            // goes out alone rather than qualified by the wrong type.
            if (t->name.n) sb_fmt(n->b, "%Q.", schemac_bare(n->ir, t->name));
            sb_fmt(n->b, "%Q\", %S_ERR_MISSING);\n", f->json, n->screaming);
        }

        if (track_first) {
            sb_fmt(n->b, "%S%S_enc_next(e, first);\n", inner, n->lower);
            sb_fmt(n->b, "%Sfirst = 0;\n", inner);
        } else {
            sb_fmt(n->b, "%S%S_enc_next(e, %d);\n", inner, n->lower, i == 0);
        }
        Str key = schemac_json(n->a, f->json);
        sb_fmt(n->b, "%S%S_put(e, \"\\\"%Q\\\"\", %d);\n", inner, n->lower,
               key, (int)key.n + 2);
        sb_fmt(n->b, "%S%S_enc_colon(e);\n", inner, n->lower);

        Str member = join(n, "$.@", v, f->cname);
        if (f->nullable) {
            // Braced: a composite encodes as several statements, and an
            // unbraced else would guard only the first of them -- which wrote
            // null and then the closing bracket of the array it skipped.
            sb_fmt(n->b, "%Sif (%S.is_null.%S) {\n", inner, v, f->cname);
            sb_fmt(n->b, "%S    %S_put(e, \"null\", 4);\n", inner, n->lower);
            sb_fmt(n->b, "%S} else {\n", inner);
            encode_value(n, f->type, member, deep.p);
            sb_fmt(n->b, "%S}\n", inner);
        } else {
            encode_value(n, f->type, member, inner.p);
        }

        if (!f->required) sb_fmt(n->b, "%s}\n", ind);
    }

    if (t->st.extra != NO_TYPE) {
        sb_fmt(n->b, "%sfor (uint32_t i = 0; i < %S.extra.n; i++) {\n", ind, v);
        // An extra key that repeats a declared member would put that member in
        // the output twice; RFC 8259 leaves the result up to whoever reads it.
        //
        // The one encoder check that is gated, and the only one that is not a
        // compare the value already answers: a strcmp against every declared
        // key for every extra, n*m calls, paid only by a caller who uses
        // `extra` at all. It does not ride on enc_raw_except's skip walk --
        // that serves keep_raw, and skips declared keys rather than failing on
        // them. Duplicated keys are also still JSON, where what the ungated
        // checks prevent is output that is not, so this one is worth a switch.
        if (t->st.n) sb_fmt(n->b, "#if %S_VALIDATE\n", n->screaming);
        for (int32_t f = 0; f < t->st.n; f++)
            sb_fmt(n->b, "%s    if (strcmp(%S.extra.v[i].k, \"%Q\") == 0)\n"
                         "%s        %S__ENC_FAIL(%S.extra.v[i].k,"
                         " %S_ERR_DUPLICATE);\n",
                   ind, v, t->st.fields[f].json,
                   ind, n->screaming, v, n->screaming);
        if (t->st.n) sb_cstr(n->b, "#endif\n");
        if (track_first) {
            sb_fmt(n->b, "%s    if (!first) %S_putc(e, ',');\n", ind, n->lower);
            sb_fmt(n->b, "%s    first = 0;\n", ind);
        } else if (t->st.n) {
            sb_fmt(n->b, "%s    %S_putc(e, ',');\n", ind, n->lower);
        }
        sb_fmt(n->b, "%s    %S_enc_cstr(e, %S.extra.v[i].k);\n", ind, n->lower, v);
        sb_fmt(n->b, "%s    %S_enc_colon(e);\n", ind, n->lower);
        encode_value(n, t->st.extra, join(n, "$.extra.v[i].v", v, (Str){0}),
                     deep.p);
        sb_fmt(n->b, "%s}\n", ind);
    }

    // Whatever the schema did not declare comes back from the kept bytes, so
    // an open object survives a round trip instead of being stripped.
    if (t->st.keep_raw) {
        sb_fmt(n->b, "%sstatic const char *const declared[] = {", ind);
        for (int32_t i = 0; i < t->st.n; i++)
            sb_fmt(n->b, "%s\"%Q\"", i ? ", " : "", t->st.fields[i].json);
        sb_fmt(n->b, "%s};\n", t->st.n ? "" : "0");
        sb_fmt(n->b, "%sstatic const uint32_t declared_n[] = {", ind);
        for (int32_t i = 0; i < t->st.n; i++)
            sb_fmt(n->b, "%s%d", i ? ", " : "", (int)t->st.fields[i].json.n);
        sb_fmt(n->b, "%s};\n", t->st.n ? "" : "0");
        sb_fmt(n->b, "%s%S_enc_raw_except(e, %S.raw, declared, declared_n, %d,"
                     " &first);\n",
               ind, n->lower, v, (int)t->st.n);
    }

    sb_fmt(n->b, "%s%S_enc_close(e, '}');\n", ind, n->lower);
}

static void encode_union(N *n, TypeId id, Str v, const char *ind)
{
    Type *t  = ir_at(n->ir, id);
    Str   up = schemac_screaming(n->a, schemac_bare(n->ir, t->name));

    // Tag 0 is no branch at all. Where the document cannot separate the
    // branches that is the undecided state, and the bytes it kept are the
    // answer. Tested with `if` rather than a `case 0:`: zero is reserved and
    // unnamed, and a case label outside an enum's named values is a -Wswitch
    // warning in every translation unit that includes the header.
    Str body = str_from(ind);
    if (t->un.disc == DISC_NONE) {
        sb_fmt(n->b, "%sif (!%S.kind) {\n", ind, v);
        // No branch and no bytes either: the same nothing-set failure a tagged
        // union reports below, rather than a splice of a null span -- which
        // read as malformed input, at a position the input never had.
        sb_fmt(n->b, "%s    if (!%S.undecided.p)\n"
                     "%s        %S__ENC_FAIL(\"%Q\", %S_ERR_MISSING);\n",
               ind, v, ind, n->screaming, schemac_bare(n->ir, t->name),
               n->screaming);
        sb_fmt(n->b, "%s    %S_enc_raw(e, %S.undecided);\n", ind, n->lower, v);
        sb_fmt(n->b, "%s} else {\n", ind);
        body = join(n, "$    ", str_from(ind), (Str){0});
    }
    Str deep = join(n, "$        ", body, (Str){0});

    sb_fmt(n->b, "%Sswitch (%S.kind) {\n", body, v);
    for (int32_t i = 0; i < t->un.n; i++) {
        Variant *var = &t->un.variants[i];
        sb_fmt(n->b, "%Scase %S%S_%S:\n", body, n->tag, up,
               schemac_screaming(n->a, var->cname));
        encode_value(n, var->type,
                     join(n, "$.@", v, schemac_snake(n->a, var->cname)), deep.p);
        sb_fmt(n->b, "%S    break;\n", body);
    }
    // The union's own name is the diagnostic, and the generator is holding it:
    // for an inline union it is already parent-plus-member, so
    // CallToolResultResponse_Result is CallToolResultResponse.result. The path
    // from the root is not available for a shared named union -- one
    // mcp_enc_ContentBlock serves every user of it -- and the type name alone
    // covers the distance that matters.
    sb_fmt(n->b, "%Sdefault:\n", body);
    sb_fmt(n->b, "%S    %S__ENC_FAIL(\"%Q\", %S_ERR_MISSING);\n",
           body, n->screaming, schemac_bare(n->ir, t->name), n->screaming);
    sb_fmt(n->b, "%S    break;\n", body);
    sb_fmt(n->b, "%S}\n", body);
    if (t->un.disc == DISC_NONE) sb_fmt(n->b, "%s}\n", ind);
}

// --- dispatch ----------------------------------------------------------------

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

static void encode_value(N *n, TypeId id, Str v, const char *ind)
{
    Type *t = ir_at(n->ir, id);

    // A member whose type closes a cycle is a pointer, so it is read through.
    if (schemac_indirect(n->ir, id)) v = join(n, "(*$)", v, (Str){0});

    if (schemac_has_fn(t)) {
        sb_fmt(n->b, "%s%S(e, &%S);\n", ind, enc_fn(n, id), v);
        return;
    }
    encode_body(n, id, v, ind);
}

void emit_encoders(Ir *ir, Arena *a, Sb *b)
{
    Names nm = schemac_names(ir, a);
    N     n  = {
        .ir = ir, .a = a, .b = b, .prefix = nm.prefix, .tag = nm.tag,
        .module = nm.module, .lower = nm.lower, .screaming = nm.screaming,
    };

    for (TypeId id = 1; id < (TypeId)ir->n; id++)
        if (schemac_has_fn(&ir->types[id]))
            sb_fmt(b, "[[maybe_unused]] static void %S(struct %S__Enc *e,\n"
                      "        const struct %S *v);\n", enc_fn(&n, id),
                   n.module, ir->types[id].name);
    sb_ch(b, '\n');

    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (!schemac_has_fn(t)) continue;
        sb_fmt(b, "[[maybe_unused]] static void %S(struct %S__Enc *e,\n"
                  "        const struct %S *v)\n{\n", enc_fn(&n, id),
               n.module, t->name);
        if (t->kind == T_STRUCT && t->st.n == 0 && t->st.extra == NO_TYPE)
            sb_cstr(b, "    (void)v;\n");
        encode_body(&n, id, S("(*v)"), "    ");
        sb_cstr(b, "}\n\n");
    }

    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (!t->is_def || !schemac_has_fn(t)) continue;
        sb_fmt(b, "size_t %S(const struct %S *v, char *out,\n"
                  "        size_t cap)\n{\n",
               schemac_entry(ir, a, "encode", t->name), t->name);
        sb_fmt(b, "    struct %S__Enc e = %S_enc(out, cap);\n", n.module,
               n.lower);
        sb_fmt(b, "    %S(&e, v);\n    return e.len;\n}\n\n", enc_fn(&n, id));
    }
}
