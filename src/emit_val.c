// Emit span validators: whether a span satisfies a type. The decoder answers
// that question by failing, which is no answer at all to the keywords that
// merely ask it -- if/then/else, not, contains -- so these report instead.
// They never write to the span; scratch holds the unescaped copy a pattern
// needs, and is given back.
//
// One static helper per type a header validates, named for its TypeId, so every
// validator in the header shares it and a cycle closes through a forward
// declaration. Each returns the byte past the value, or null.
#include "emit.h"
#include "rx.h"

#include <assert.h>
#include <string.h>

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

// --- helpers -----------------------------------------------------------------

// Format masks as hexadecimal to avoid signed decimal output.
static Str hex64(V *v, uint64_t x)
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

Str schemac_span_fn(Arena *a, Str fn, TypeId id)
{
    Sb b = sb_new(a);
    sb_fmt(&b, "%S_span_%d", fn, (int)id);
    return sb_done(&b, a);
}

static Str fn_of(V *v, TypeId id) { return schemac_span_fn(v->a, v->fn, id); }

// The type's own checks, when assertions are wrapped around them.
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

// Collect every type a wanted one reaches, so bodies can be emitted in one pass
// behind a complete set of declarations.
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

// --- scalars -----------------------------------------------------------------

// The checks the decoder runs on a number, in its order and its one
// condition, over the same C value under the same name.
static void emit_bounds(V *v, const Type *t)
{
    Sb  c   = sb_new(v->a);
    int any = 0;
    // A const number arrives as a bound on both sides of one value.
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
    if (t->num.has_mult)
        sb_fmt(&c, "%s!%S_multiple_of((double)n, %f)", any++ ? " || " : "",
               v->fn, t->num.mult);
    if (any) sb_fmt(v->b, "    if (%S) return NULL;\n", sb_done(&c, v->a));

    // An enum over numbers stays a number: membership is a run of comparisons.
    if (t->num.n_allowed) {
        Sb e = sb_new(v->a);
        for (int32_t i = 0; i < t->num.n_allowed; i++)
            sb_fmt(&e, "%sn != %f", i ? " && " : "", t->num.allowed[i]);
        sb_fmt(v->b, "    if (%S) return NULL;\n", sb_done(&e, v->a));
    }
}

// Whether any of those checks needs the value read out.
static bool needs_value(const Type *t)
{
    return t->num.has_min || t->num.has_max || t->num.has_emin ||
           t->num.has_emax || t->num.has_mult || t->num.n_allowed;
}

// The value a bound tests, named n, in the C type the decoder reads it as.
static void emit_value(V *v, TypeId id, Str from)
{
    sb_cstr(v->b, "    ");
    schemac_emit_ref(v->ir, v->b, id, "    ");
    sb_cstr(v->b, " n = (");
    schemac_emit_ref(v->ir, v->b, id, "    ");
    sb_fmt(v->b, ")%S;\n", from);
}

static void emit_int(V *v, TypeId id)
{
    Type *t   = ir_at(v->ir, id);
    bool  sign = t->num.repr == NUM_I64 || t->num.repr == NUM_I32;

    sb_cstr(v->b, "    uint64_t mag;\n    bool     neg;\n");
    sb_fmt(v->b, "    const char *q = %S_val_int(p, end, %s, &mag, &neg);\n",
           v->fn, sign ? "true" : "false");
    sb_cstr(v->b, "    if (!q) return NULL;\n");

    switch (t->num.repr) {
    case NUM_I64:
        sb_cstr(v->b, "    if (mag > (uint64_t)INT64_MAX + neg) return NULL;\n");
        break;
    case NUM_I32:
        sb_cstr(v->b, "    if (mag > (uint64_t)INT32_MAX + neg) return NULL;\n");
        break;
    case NUM_U32:
        sb_cstr(v->b, "    if (mag > UINT32_MAX) return NULL;\n");
        break;
    default:
        break;
    }

    if (needs_value(t))
        emit_value(v, id, sign ? S("(neg ? (int64_t)(~mag + 1) : (int64_t)mag)")
                               : S("mag"));
    emit_bounds(v, t);
    sb_cstr(v->b, "    return q;\n");
}

static void emit_num(V *v, TypeId id)
{
    Type *t = ir_at(v->ir, id);

    sb_fmt(v->b, "    const char *q = %S_val_num_end(p, end);\n", v->fn);
    sb_cstr(v->b, "    if (!q) return NULL;\n");
    if (needs_value(t)) {
        // The decoder's own conversion, so a bound tests the same double.
        Sb b = sb_new(v->a);
        sb_fmt(&b, "%S_val_f64(p, q)", v->fn);
        emit_value(v, id, sb_done(&b, v->a));
    }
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

static void emit_str(V *v, TypeId id)
{
    Type *t   = ir_at(v->ir, id);
    Sb    c   = sb_new(v->a);
    int   any = 0;

    sb_fmt(v->b, "    const char *q = %S_val_str_end(p, end);\n", v->fn);
    sb_cstr(v->b, "    if (!q) return NULL;\n");

    // Base64 first, as all the decoder asks of it before decoding it, and then
    // the bounds and the pattern, which read the encoded text: that text is
    // ASCII once it is base64 at all, so counting its code points counts its
    // characters.
    if (t->kind == T_BYTES) sb_fmt(&c, "%s!%S_val_b64(p, q)", any++ ? " || " : "", v->fn);
    emit_lens(v, t, &c, &any);
    // The matcher reads the unescaped text, so a \\u0041 in the document is
    // matched as the A it stands for.
    if (t->str.pattern.n)
        sb_fmt(&c, "%s!%S_val_match(p, q, %S, s)", any++ ? " || " : "", v->fn,
               schemac_matcher(v->rx, t->str.pattern));
    if (any) sb_fmt(v->b, "    if (%S) return NULL;\n", sb_done(&c, v->a));
    sb_cstr(v->b, "    return q;\n");
}

static void emit_enum(V *v, TypeId id)
{
    Type *t = ir_at(v->ir, id);

    sb_fmt(v->b, "    const char *q = %S_val_str_end(p, end);\n", v->fn);
    sb_cstr(v->b, "    if (!q) return NULL;\n");
    for (int32_t i = 0; i < t->en.n; i++)
        sb_fmt(v->b, "    if (%S_val_is(p, q, \"%Q\", %d)) return q;\n",
               v->fn, t->en.values[i], (int)t->en.values[i].n);
    sb_cstr(v->b, "    return NULL;\n");
}

// A compound const, or an enum no single C type holds: the decoder keeps the
// bytes and tests them against each literal the schema wrote.
// Whether the schema says anything of a raw value's kind.
static bool kinded(const Type *t)
{
    bool any = t->raw.kinds;
    for (int32_t k = 0; k < N_KINDS; k++) any |= t->raw.as[k] != NO_TYPE;
    return any;
}

static void emit_raw(V *v, TypeId id)
{
    Type *t = ir_at(v->ir, id);

    // A kind the schema rules out fails, one it says something of is checked by
    // what it says, and the rest pass whole once they scan.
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

// --- containers --------------------------------------------------------------

static void emit_array(V *v, TypeId id)
{
    Type *t = ir_at(v->ir, id);
    bool  count = t->arr.min_items > 0 || t->arr.max_items >= 0;

    sb_cstr(v->b, "    if (p == end || *p != '[') return NULL;\n");
    sb_cstr(v->b, "    if (depth >= SCHEMAC_MAX_DEPTH) return NULL;\n");
    // Over the raw elements, before any of them is unescaped, where the
    // decoder checks it: ahead of the elements themselves.
    if (t->arr.unique)
        sb_fmt(v->b, "    if (!%S_val_unique(p, end, depth + 1))"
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
    if (count) {
        Sb  c   = sb_new(v->a);
        int any = 0;
        if (t->arr.min_items > 0) {
            sb_fmt(&c, "n < %l", t->arr.min_items);
            any++;
        }
        if (t->arr.max_items >= 0)
            sb_fmt(&c, "%sn > %l", any++ ? " || " : "", t->arr.max_items);
        sb_fmt(v->b, "    if (%S) return NULL;\n", sb_done(&c, v->a));
    }
    sb_cstr(v->b, "    return p + 1;\n");
}

// prefixItems hold the fixed positions; `items` takes whatever follows.
static void emit_tuple(V *v, TypeId id)
{
    Type *t = ir_at(v->ir, id);
    // The prefix fixes a floor of its own, and without a tail a ceiling too,
    // so only the bounds that say more than its length are worth a count.
    bool  min = t->tup.min_items > t->tup.n;
    bool  max = t->tup.has_max_items && !t->tup.closed;
    // What follows the prefix: `items`, or with none, any value at all.
    Sb tb = sb_new(v->a);
    if (t->tup.rest != NO_TYPE) sb_fmt(&tb, "%S(p, end, depth + 1, s)", fn_of(v, t->tup.rest));
    else if (!t->tup.closed)    sb_fmt(&tb, "%S_val_end(p, end, depth + 1)", v->fn);
    Str tail = sb_done(&tb, v->a);

    sb_cstr(v->b, "    if (p == end || *p != '[') return NULL;\n");
    sb_cstr(v->b, "    if (depth >= SCHEMAC_MAX_DEPTH) return NULL;\n");
    // prefixItems does not excuse uniqueItems.
    if (t->tup.unique)
        sb_fmt(v->b, "    if (!%S_val_unique(p, end, depth + 1))"
                     " return NULL;\n", v->fn);
    if (min || max)
        sb_fmt(v->b, "    uint32_t n = %d;\n", (int)t->tup.n);
    sb_fmt(v->b, "    p = %S_val_ws(p + 1, end);\n", v->fn);

    for (int32_t i = 0; i < t->tup.n; i++) {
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

static void emit_map(V *v, TypeId id)
{
    Type *t = ir_at(v->ir, id);

    sb_cstr(v->b, "    if (p == end || *p != '{') return NULL;\n");
    sb_cstr(v->b, "    if (depth >= SCHEMAC_MAX_DEPTH) return NULL;\n");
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
    sb_fmt(v->b, "        p = %S_val_ws(p, end);\n", v->fn);
    sb_cstr(v->b, "        if (p == end || *p != ',') break;\n");
    sb_fmt(v->b, "        p = %S_val_ws(p + 1, end);\n", v->fn);
    sb_cstr(v->b, "        if (p < end && *p == '}') return NULL;"
                  " // a trailing comma\n");
    sb_cstr(v->b, "    }\n");
    sb_cstr(v->b, "    if (p == end || *p != '}') return NULL;\n");
    sb_cstr(v->b, "    return p + 1;\n");
}

// --- objects -----------------------------------------------------------------


// Hold each route from `from` whose pattern the key matches against the
// member's value, [at, p), which a declared name or an earlier route has
// already taken: JSON Schema applies every matching pattern, not only the one
// whose bag stores the member. A declared `name` is tested as the constant it
// is.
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

static void emit_struct(V *v, TypeId id)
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
        Str bit = hex64(v, UINT64_C(1) << (i % 64));
        sb_fmt(v->b, "            if (seen[%d] & UINT64_C(%S)) return NULL;\n",
               (int)(i / 64), bit);
        sb_fmt(v->b, "            seen[%d] |= UINT64_C(%S);\n", (int)(i / 64),
               bit);
        // A nullable member takes the literal null in place of its type.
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
               hex64(v, UINT64_C(1) << i));
    // The first pattern matching the key routes it, as the decoder does.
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
        sb_cstr(v->b, "return NULL; // the object is closed\n");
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
            Str mask = hex64(v, want[w]);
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
                   hex64(v, UINT64_C(1) << (on % 64)));
            on_bit = sb_done(&b, v->a);
        } else {
            int32_t at = 0;
            for (int32_t k = 0; k < n_dep_names; k++)
                if (str_eq(dep_names[k], dep->on)) at = k;
            Sb b = sb_new(v->a);
            sb_fmt(&b, "dep_seen & UINT64_C(%S)", hex64(v, UINT64_C(1) << at));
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
            Str mask = hex64(v, want[w]);
            sb_fmt(v->b, "        if ((seen[%d] & UINT64_C(%S)) !="
                         " UINT64_C(%S)) return NULL;\n",
                   w, mask, mask);
        }
        if (want_extra) {
            Str mask = hex64(v, want_extra);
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
        Str mask = hex64(v, need);
        sb_fmt(v->b, "    if ((dep_seen & UINT64_C(%S)) != UINT64_C(%S)) return NULL;\n",
               mask, mask);
    }
    sb_cstr(v->b, "    return p + 1;\n");
}

// --- unions ------------------------------------------------------------------

// The case labels for the tokens a branch can open with.
static void token_cases(V *v, unsigned tk, const char *ind)
{
    if (tk & (1u << 0)) sb_fmt(v->b, "%scase '{':\n", ind);
    if (tk & (1u << 1)) sb_fmt(v->b, "%scase '[':\n", ind);
    if (tk & (1u << 2)) sb_fmt(v->b, "%scase '\"':\n", ind);
    if (tk & (1u << 3)) {
        sb_fmt(v->b, "%scase '-':\n", ind);
        for (char c = '0'; c <= '9'; c++) sb_fmt(v->b, "%scase '%c':\n", ind, c);
    }
    if (tk & (1u << 4)) {
        sb_fmt(v->b, "%scase 't':\n", ind);
        sb_fmt(v->b, "%scase 'f':\n", ind);
    }
    if (tk & (1u << 5)) sb_fmt(v->b, "%scase 'n':\n", ind);
}

// Rank the branches by how much of the object each accounts for, the way the
// decoder does: those whose required keys are present, scored by the keys they
// declare, and the winner must be alone.
static void emit_best(V *v, TypeId id, const char *ind)
{
    Type   *t      = ir_at(v->ir, id);
    int32_t n_objs = 0;
    for (int32_t i = 0; i < t->un.n; i++)
        if (t->un.variants[i].tokens == (1u << 0)) n_objs++;

    for (int32_t pass = 0; pass < 2; pass++) {
        sb_fmt(v->b, "%sstatic const uint64_t %s[] = {", ind,
               pass ? "decl" : "need");
        int32_t at = 0;
        for (int32_t i = 0; i < t->un.n; i++) {
            Variant *b = &t->un.variants[i];
            if (b->tokens != (1u << 0)) continue;
            uint64_t all  = t->un.n_keys == 64 ? ~UINT64_C(0)
                                               : (UINT64_C(1) << t->un.n_keys) - 1;
            uint64_t mask = pass ? ~b->deny & all : b->need;
            sb_fmt(v->b, "%sUINT64_C(%S)", at++ ? ", " : "", hex64(v, mask));
        }
        sb_cstr(v->b, "};\n");
    }

    sb_fmt(v->b, "%suint32_t best = %d, score = 0, ties = 0;\n", ind, n_objs);
    sb_fmt(v->b, "%sfor (uint32_t i = 0; i < %d; i++) {\n", ind, n_objs);
    sb_fmt(v->b, "%s    if ((need[i] & ~have) != 0) continue;\n", ind);
    sb_fmt(v->b, "%s    uint32_t s = %S_bits(have & decl[i]);\n", ind, v->fn);
    sb_fmt(v->b, "%s    if (best == %d || s > score) {\n"
                 "%s        best = i, score = s, ties = 0;\n"
                 "%s    } else if (s == score) ties++;\n%s}\n",
           ind, n_objs, ind, ind, ind);
    sb_fmt(v->b, "%sif (ties) return NULL;\n", ind);
    sb_fmt(v->b, "%sswitch (best) {\n", ind);
    int32_t at = 0;
    for (int32_t i = 0; i < t->un.n; i++) {
        if (t->un.variants[i].tokens != (1u << 0)) continue;
        sb_fmt(v->b, "%scase %d: return %S(p, end, depth, s);\n", ind, at++,
               fn_of(v, t->un.variants[i].type));
    }
    sb_fmt(v->b, "%sdefault: return NULL;\n%s}\n", ind, ind);
}

// The object branches, once the opening token has ruled out the others.
static void emit_object_branches(V *v, TypeId id, const char *ind)
{
    Type   *t    = ir_at(v->ir, id);
    int32_t only = -1, n_objs = 0;
    for (int32_t i = 0; i < t->un.n; i++)
        if (t->un.variants[i].tokens == (1u << 0)) {
            only = i;
            n_objs++;
        }
    if (n_objs == 1) {
        sb_fmt(v->b, "%sreturn %S(p, end, depth, s);\n", ind,
               fn_of(v, t->un.variants[only].type));
        return;
    }

    if (t->un.disc == DISC_TAG) {
        // Branches alike at this level carry the tag inside a member they
        // share, so the dispatch reads it there.
        sb_fmt(v->b, "%suint32_t tag_n = 0;\n", ind);
        if (t->un.nest_key.n) {
            sb_fmt(v->b, "%sconst char *in = %S_val_enter(p, end, \"%Q\", %d);\n",
                   ind, v->fn, t->un.nest_key, (int)t->un.nest_key.n);
            sb_fmt(v->b, "%sconst char *tag = in ? %S_val_tag(in, end, \"%Q\","
                         " %d, &tag_n) : NULL;\n",
                   ind, v->fn, t->un.disc_prop, (int)t->un.disc_prop.n);
        } else {
            sb_fmt(v->b, "%sconst char *tag = %S_val_tag(p, end, \"%Q\", %d,"
                         " &tag_n);\n",
                   ind, v->fn, t->un.disc_prop, (int)t->un.disc_prop.n);
        }
        // A tag is compared as written: the decoder's peek does not decode it.
        for (int32_t i = 0; i < t->un.n; i++) {
            Variant *b = &t->un.variants[i];
            if (b->tokens != (1u << 0) || b->n_disc == 0) continue;
            for (int32_t k = 0; k < b->n_disc; k++)
                sb_fmt(v->b, "%sif (tag && tag_n == %d && memcmp(tag, \"%Q\","
                             " %d) == 0) return %S(p, end, depth, s);\n",
                       ind, (int)b->disc_values[k].n, b->disc_values[k],
                       (int)b->disc_values[k].n, fn_of(v, b->type));
        }
        sb_fmt(v->b, "%sreturn NULL;\n", ind);
        return;
    }

    // DISC_KEYS and DISC_BEST: which keys are present decides the branch,
    // either outright or on the balance of evidence.
    sb_fmt(v->b, "%sstatic const char *const keys[] = {", ind);
    for (int32_t k = 0; k < t->un.n_keys; k++)
        sb_fmt(v->b, "%s\"%Q\"", k ? ", " : "", t->un.keys[k]);
    sb_cstr(v->b, "};\n");
    sb_fmt(v->b, "%sstatic const uint32_t lens[] = {", ind);
    for (int32_t k = 0; k < t->un.n_keys; k++)
        sb_fmt(v->b, "%s%d", k ? ", " : "", (int)t->un.keys[k].n);
    sb_cstr(v->b, "};\n");
    if (t->un.nest_key.n) {
        sb_fmt(v->b, "%sconst char *in = %S_val_enter(p, end, \"%Q\", %d);\n",
               ind, v->fn, t->un.nest_key, (int)t->un.nest_key.n);
        sb_fmt(v->b, "%suint64_t have = in ? %S_val_keys(in, end, keys, lens,"
                     " %d) : 0;\n",
               ind, v->fn, (int)t->un.n_keys);
    } else {
        sb_fmt(v->b, "%suint64_t have = %S_val_keys(p, end, keys, lens, %d);\n",
               ind, v->fn, (int)t->un.n_keys);
    }

    if (t->un.disc == DISC_BEST) {
        emit_best(v, id, ind);
        return;
    }
    for (int32_t i = 0; i < t->un.n; i++) {
        Variant *b = &t->un.variants[i];
        if (b->tokens != (1u << 0)) continue;
        sb_fmt(v->b, "%sif ((have & UINT64_C(%S)) == UINT64_C(%S) &&"
                     " (have & UINT64_C(%S)) == 0)\n"
                     "%s    return %S(p, end, depth, s);\n",
               ind, hex64(v, b->need), hex64(v, b->need), hex64(v, b->deny),
               ind, fn_of(v, b->type));
    }
    sb_fmt(v->b, "%sreturn NULL;\n", ind);
}

static void emit_union(V *v, TypeId id)
{
    Type *t = ir_at(v->ir, id);

    if (t->un.disc == DISC_NONE) {
        // The decoder keeps these bytes for a caller to decide. A validator
        // has no caller to ask and can afford to try, so anyOf means what it
        // says: the value satisfies the union if it satisfies a branch.
        sb_cstr(v->b, "    const char *q;\n");
        for (int32_t i = 0; i < t->un.n; i++)
            sb_fmt(v->b, "    if ((q = %S(p, end, depth, s))) return q;\n",
                   fn_of(v, t->un.variants[i].type));
        sb_cstr(v->b, "    return NULL;\n");
        return;
    }

    int32_t objs = 0, others = 0;
    for (int32_t i = 0; i < t->un.n; i++) {
        if (t->un.variants[i].tokens == (1u << 0)) objs++;
        else                                       others++;
    }
    if (others == 0) {
        emit_object_branches(v, id, "    ");
        return;
    }

    sb_cstr(v->b, "    switch (p < end ? *p : 0) {\n");
    for (int32_t i = 0; i < t->un.n; i++) {
        Variant *b = &t->un.variants[i];
        if (b->tokens == (1u << 0)) continue;
        token_cases(v, b->tokens & ~(unsigned)(1u << 0), "    ");
        sb_fmt(v->b, "        return %S(p, end, depth, s);\n", fn_of(v, b->type));
    }
    if (objs) {
        sb_cstr(v->b, "    default: {\n");
        emit_object_branches(v, id, "        ");
        sb_cstr(v->b, "    }\n    }\n");
    } else {
        sb_cstr(v->b, "    default: return NULL;\n    }\n");
    }
}

// --- dispatch ----------------------------------------------------------------

// The bound on how many elements a contains may count, as a clause.
static const char *fmt_max(Arena *a, int64_t max)
{
    Sb b = sb_new(a);
    sb_fmt(&b, " || n > %l", max);
    return sb_done(&b, a).p;
}

// Whether evaluator e takes the member keyed k..ke, or the element a..ae at
// index i, once took holds the verdicts of the conditions: a C condition.
static Str evaluates(V *v, const Eval *e)
{
    Sb b = sb_new(v->a);
    if (e->need)
        sb_fmt(&b, "(took & UINT64_C(%S)) == UINT64_C(%S)", hex64(v, e->need),
               hex64(v, e->need));
    if (e->deny) sb_fmt(&b, "%s!(took & UINT64_C(%S))", b.len ? " && " : "", hex64(v, e->deny));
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

// unevaluatedProperties and unevaluatedItems: decide the conditions over the
// whole value, then hold each member or element no evaluator takes against
// `on`. The value has scanned, so the walk trusts its bytes.
static void emit_unevaluated(V *v, const Assert *a)
{
    bool items = a->kind == A_ITEMS;
    sb_fmt(v->b, "    if (*%S_val_ws(p, q) == '%c') { // %s\n", v->fn, items ? '[' : '{',
           items ? "unevaluatedItems" : "unevaluatedProperties");
    if (a->n_conds) sb_cstr(v->b, "        uint64_t took = 0;\n");
    for (int32_t c = 0; c < a->n_conds; c++)
        sb_fmt(v->b, "        if (%S(p, q, depth, s) == q) took |= UINT64_C(%S);\n",
               fn_of(v, a->conds[c]), hex64(v, UINT64_C(1) << c));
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

// The type's own checks, then each subschema held against the value they
// delimit. JSON values delimit themselves, so a subschema the value satisfies
// ends where the value does.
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

static void emit_body(V *v, TypeId id)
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
        // const, or a one-member enum, leaves one of the two literals; the
        // decoder reads a boolean and checks it is that one.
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
    case T_INT:   emit_int(v, id);    break;
    case T_NUM:   emit_num(v, id);    break;
    case T_STR:
    case T_BYTES: emit_str(v, id);    break;
    case T_ENUM:  emit_enum(v, id);   break;
    case T_RAW:    emit_raw(v, id);    break;
    case T_ARRAY:  emit_array(v, id);  break;
    case T_TUPLE:  emit_tuple(v, id);  break;
    case T_MAP:    emit_map(v, id);    break;
    case T_STRUCT: emit_struct(v, id); break;
    case T_UNION:  emit_union(v, id);  break;
    }
    sb_cstr(v->b, "}\n\n");
    if (t->n_asserts) emit_asserts(v, id);
}

void emit_validators(Ir *ir, Arena *a, Sb *b, Patterns rx, const bool *want)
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

    sb_cstr(b, "// --- span validators: whether a span satisfies a type, reported rather"
               " than\n// decoded.\n\n");
    for (int32_t k = 0; k < v.n; k++) {
        TypeId id = v.order[k];
        sb_fmt(b, "static const char *%S(const char *p, const char *end, int depth,"
                  " struct Arena *s);\n", fn_of(&v, id));
        if (ir_at(ir, id)->n_asserts)
            sb_fmt(b, "static const char *%S(const char *p, const char *end,"
                      " int depth, struct Arena *s);\n", shape_of(&v, id));
    }
    sb_ch(b, '\n');
    for (int32_t k = 0; k < v.n; k++) emit_body(&v, v.order[k]);

    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        if (!want[id]) continue;
        Type *t = ir_at(ir, id);
        sb_fmt(b, "// Whether a span holds %s%S.\n", t->name.n ? "a " : "",
               t->name.n ? t->name : t->path);
        sb_fmt(b, "[[maybe_unused]] static bool %S(const char *p, uint32_t n,"
                  " struct Arena *s)\n{\n", schemac_validator(a, v.fn, id));
        sb_fmt(b, "    const char *end = p + n, *q = %S(p, end, 0, s);\n",
               fn_of(&v, id));
        sb_fmt(b, "    return q && %S_val_ws(q, end) == end;\n}\n\n", v.fn);
    }
}
