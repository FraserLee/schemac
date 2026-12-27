// Encoders return the full length even on truncation. Caller checks run
// independently of SCHEMAC_VALIDATE.
#include "emit.h"

#include <string.h>

typedef struct {
    Ir      *ir;
    Arena   *a;
    Sb      *b;
    Patterns rx; // the matchers the decoders emit
    Str      tag, screaming, fn, mac, ty;
    int32_t  loops; // open loops over elements, whose indices must differ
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

// Members of a "(*p)" lvalue are spelled p->m; of any other, v.m.
static Str dot(N *n, Str v)
{
    Str p = schemac_deref(v);
    return p.n ? join(n, "$->", p, (Str){0}) : join(n, "$.", v, (Str){0});
}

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

// --- leaves ------------------------------------------------------------------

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
            check_count(n, t, dot(n, v), ind);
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

// --- containers --------------------------------------------------------------

// The index of a new loop, inside those already open.
static Str loop_index(N *n)
{
    if (!n->loops) return S("i");
    Sb b = sb_new(n->a);
    sb_fmt(&b, "i%d", (int)n->loops);
    return sb_done(&b, n->a);
}

static void encode_array(N *n, TypeId id, Str v, const char *ind)
{
    Type *t    = ir_at(n->ir, id);
    Str   m    = dot(n, v);
    Str   deep = join(n, "$    ", str_from(ind), (Str){0});
    Str   i    = loop_index(n);
    Str   list = schemac_c_array(t) ? v : join(n, "$v", m, (Str){0});

    Sb count = sb_new(n->a);
    if (t->exact) sb_i64(&count, t->cap);
    else          sb_fmt(&count, "%Sn", m);

    check_count(n, t, m, ind);
    sb_fmt(n->b, "%sschemac__enc_open(e, '[');\n", ind);
    sb_fmt(n->b, "%sfor (uint32_t %S = 0; %S < %S; %S++) {\n", ind, i, i,
           sb_done(&count, n->a), i);
    sb_fmt(n->b, "%s    schemac__enc_next(e, %S == 0);\n", ind, i);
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
    Str   m    = dot(n, v);
    Str   deep = join(n, "$    ", str_from(ind), (Str){0});
    Str   i    = loop_index(n);

    check_count(n, t, m, ind);
    sb_fmt(n->b, "%sschemac__enc_open(e, '{');\n", ind);
    sb_fmt(n->b, "%sfor (uint32_t %S = 0; %S < %Sn; %S++) {\n", ind, i, i, m, i);
    sb_fmt(n->b, "%s    schemac__enc_next(e, %S == 0);\n", ind, i);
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
    Str   m    = dot(n, v);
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
        sb_fmt(n->b, "%sschemac__enc_next(e, %d);\n", in, i == 0);
        Field *f = &t->tup.fields[i];
        if (f->boxed) check_boxed(n, t, m, f->cname, in);
        encode_value(n, f->type, member(n, m, f->cname, f->boxed), in);
        if (maybe) sb_fmt(n->b, "%s}\n", ind);
    }
    if (t->tup.rest != NO_TYPE) {
        sb_fmt(n->b, "%sfor (uint32_t i = 0; i < %Srest.n; i++) {\n", ind, m);
        sb_fmt(n->b, "%s    schemac__enc_next(e, 0);\n", ind);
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
static void encode_bag(N *n, const Type *t, Str m, Str bag, TypeId type, bool later,
                       const char *ind)
{
    Str at = join(n, "$@", m, bag);
    sb_fmt(n->b, "%sfor (uint32_t i = 0; i < %S.n; i++) {\n", ind, at);
    for (int32_t f = 0; f < t->st.n; f++)
        sb_fmt(n->b, "%s    if (SCHEMAC_VALIDATE && strcmp(%S.v[i].k, \"%Q\") == 0)\n"
                     "%s        %S_ENC_FAIL(%S.v[i].k, %S_ERR_DUPLICATE);\n",
               ind, at, t->st.fields[f].json, ind, n->mac, at, n->screaming);
    if (later) {
        sb_fmt(n->b, "%s    schemac__putc(e, ',');\n", ind);
    } else {
        sb_fmt(n->b, "%s    if (!first) schemac__putc(e, ',');\n", ind);
        sb_fmt(n->b, "%s    first = 0;\n", ind);
    }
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
    Str   m = dot(n, v);

    sb_fmt(n->b, "%sschemac__enc_open(e, '{');\n", ind);

    // Track comma placement at runtime after the first optional member.
    enum { FIRST, LATER, OPEN };
    uint8_t *state = New(n->a, uint8_t, t->st.n + 1);
    bool     extras = t->st.n_routes || t->st.extra != NO_TYPE;
    int32_t  last   = -1; // the last field or tail (t->st.n) to read `first`
    state[0] = FIRST;
    for (int32_t i = 0; i < t->st.n; i++) {
        if (t->st.fields[i].discard) { state[i + 1] = state[i]; continue; }
        if (state[i] == OPEN) last = i;
        state[i + 1] = is_always_written(&t->st.fields[i]) ? LATER
                     : state[i] == FIRST         ? OPEN : state[i];
    }
    if ((extras || t->st.keep_raw) && state[t->st.n] != LATER) last = t->st.n;
    bool tracked = last >= 0;
    if (tracked && t->st.keep_raw) last = t->st.n;
    if (tracked) sb_fmt(n->b, "%sint first = 1;\n", ind);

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
        sb_fmt(n->b, "%Sschemac__enc_key(e, %s, \"\\\"%Q\\\"\", %d);\n", inner,
               state[i] == OPEN ? "first" : state[i] == FIRST ? "1" : "0", key,
               (int)key.n + 2);
        if (state[i] != LATER && last > i) sb_fmt(n->b, "%Sfirst = 0;\n", inner);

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

    bool later = state[t->st.n] == LATER;
    for (int32_t i = 0; i < t->st.n_routes; i++)
        encode_bag(n, t, m, t->st.routes[i].cname, t->st.routes[i].type, later, ind);
    if (t->st.extra != NO_TYPE)
        encode_bag(n, t, m, S("extra"), t->st.extra, later, ind);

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
        if (!tracked)
            sb_fmt(n->b, "%sint first = %d;\n", ind, state[t->st.n] == FIRST);
        // The raw keys the bags hold are theirs to write.
        sb_fmt(n->b, "%s%S_enc_raw_except(e, %Sraw, declared, declared_n, %d, %S, %S,"
                     " &first);\n",
               ind, n->fn, m, (int)n_kept,
               t->st.n_routes ? routed_fn(n, id) : S("0"),
               t->st.n_routes ? schemac_deref(v) : S("0"));
    }

    sb_fmt(n->b, "%sschemac__enc_close(e, '}');\n", ind);
}

// Unions are always named, so this is the whole body of their encoder.
static void encode_union(N *n, TypeId id, Str v, const char *ind)
{
    Type *t    = ir_at(n->ir, id);
    Str   m    = dot(n, v);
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

void emit_encoders(Ir *ir, Arena *a, Sb *b, Patterns rx)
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
