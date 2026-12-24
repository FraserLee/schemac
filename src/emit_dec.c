// Emits the decoders. One function per named type; unnamed types are decoded
// inline at their single use site, since an anonymous struct cannot be a
// parameter.
#include "emit.h"

#include <string.h>

typedef struct {
    Ir    *ir;
    Arena *a;
    Sb    *b;
    Str    prefix, tag, module, lower, screaming;
    // Labels are function-scoped, and one function can inline the same deduped
    // type twice, so they are numbered per emission rather than per type.
    int32_t label;
} D;

static void decode_into(D *d, TypeId id, Str lv, const char *ind);

// --- helpers -----------------------------------------------------------------

static Str fmt(D *d, const char *f, Str x, Str y)
{
    Sb b = sb_new(d->a);
    for (const char *p = f; *p; p++) {
        if (*p == '$')      sb_str(&b, x);
        else if (*p == '@') sb_str(&b, y);
        else                sb_ch(&b, *p);
    }
    return sb_done(&b, d->a);
}

// A member bitmask, which reads as hex and not as the negative decimal that
// sb_fmt's signed verb would make of anything with the top bit set.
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
    return fmt(d, "$_dec_@", d->lower, schemac_bare(d->ir, t->name));
}

// --- scalars -----------------------------------------------------------------

static void decode_scalar(D *d, TypeId id, Str lv, const char *ind)
{
    Type *t = ir_at(d->ir, id);
    switch (t->kind) {
    case T_BOOL:
        sb_fmt(d->b, "%s%S = %S_bool(d);\n", ind, lv, d->lower);
        return;
    case T_INT:
    case T_NUM: {
        // A narrow format is a promise about range, and it has to be checked
        // before the cast: afterwards the value has already wrapped.
        bool narrow = t->kind == T_INT && t->num.repr != NUM_I64 &&
                      t->num.repr != NUM_U64;
        const char *reader = t->kind == T_NUM ? "f64"
                           : (t->num.repr == NUM_U32 || t->num.repr == NUM_U64)
                               ? "u64" : "i64";
        if (narrow) {
            bool is32 = t->num.repr == NUM_I32;
            sb_fmt(d->b, "%s{\n", ind);
            sb_fmt(d->b, "%s    %s wide = %S_%s(d);\n", ind,
                   is32 ? "int64_t" : "uint64_t", d->lower, reader);
            sb_fmt(d->b, "#if %S_VALIDATE\n", d->screaming);
            if (is32)
                sb_fmt(d->b, "%s    if (wide < INT32_MIN || wide > INT32_MAX)"
                             " %S__FAIL(d->p, %S_ERR_RANGE);\n",
                       ind, d->screaming, d->screaming);
            else
                sb_fmt(d->b, "%s    if (wide > UINT32_MAX)"
                             " %S__FAIL(d->p, %S_ERR_RANGE);\n",
                       ind, d->screaming, d->screaming);
            sb_cstr(d->b, "#endif\n");
            sb_fmt(d->b, "%s    %S = (", ind, lv);
            schemac_emit_ref(d->ir, d->b, id, d->prefix, ind);
            sb_cstr(d->b, ")wide;\n");
            sb_fmt(d->b, "%s}\n", ind);
        } else {
            sb_fmt(d->b, "%s%S = (", ind, lv);
            schemac_emit_ref(d->ir, d->b, id, d->prefix, ind);
            sb_fmt(d->b, ")%S_%s(d);\n", d->lower, reader);
        }

        if (t->num.has_min || t->num.has_max) {
            sb_fmt(d->b, "#if %S_VALIDATE\n", d->screaming);
            if (t->num.has_min)
                sb_fmt(d->b, "%s    if (%S < %f) %S__FAIL(d->p, %S_ERR_RANGE);\n",
                       ind, lv, t->num.min, d->screaming, d->screaming);
            if (t->num.has_max)
                sb_fmt(d->b, "%s    if (%S > %f) %S__FAIL(d->p, %S_ERR_RANGE);\n",
                       ind, lv, t->num.max, d->screaming, d->screaming);
            sb_cstr(d->b, "#endif\n");
        }
        return;
    }
    case T_STR:
        // The decoder terminates every string over its closing quote, so a
        // member needs nothing but the pointer.
        sb_fmt(d->b, "%s%S = %S_str(d).p;\n", ind, lv, d->lower);
        return;
    case T_BYTES:
        sb_fmt(d->b, "%s%S = %S_bytes(d);\n", ind, lv, d->lower);
        return;
    case T_RAW:
        sb_fmt(d->b, "%s%S = %S_raw(d);\n", ind, lv, d->lower);
        return;
    case T_NULL:
        sb_fmt(d->b, "%s%S_null(d);\n", ind, d->lower);
        return;
    default:
        die("not a scalar");
    }
}

static void decode_enum(D *d, TypeId id, Str lv, const char *ind)
{
    Type *t  = ir_at(d->ir, id);
    Str   up = schemac_screaming(d->a, schemac_bare(d->ir, t->name));

    sb_fmt(d->b, "%s{\n%s    struct %SStr s = %S_str(d);\n", ind, ind, d->prefix, d->lower);

    // Enum members are schema constants, so the same minimum differentiation
    // that matches object keys matches these.
    int8_t byte = ir_min_byte(t->en.values, t->en.n);
    for (int32_t i = 0; i < t->en.n; i++) {
        Str v = t->en.values[i];
        sb_fmt(d->b, "%s    %sif (", ind, i ? "else " : "");
        sb_fmt(d->b, "s.n == %d", (int)v.n);
        if (byte >= 0)
            sb_fmt(d->b, " && s.p[%d] == '%Q'", (int)byte, (Str){&v.p[byte], 1});
        sb_fmt(d->b, "\n#if %S_VALIDATE\n%s        && memcmp(s.p, \"%Q\", %d) == 0\n"
                     "#endif\n%s       ) %S = %S%S_%S;\n",
               d->screaming, ind, v, (int)v.n, ind, lv,
               d->tag, up, t->en.names[i]);
    }
    sb_fmt(d->b, "%s    else %S__FAIL(s.p, %S_ERR_ENUM);\n%s}\n",
           ind, d->screaming, d->screaming, ind);
}

// --- containers --------------------------------------------------------------

static void decode_array(D *d, TypeId id, Str lv, const char *ind)
{
    Type *t    = ir_at(d->ir, id);
    Str   deep = fmt(d, "$    ", str_from(ind), (Str){0});

    sb_fmt(d->b, "%s{\n%s    uint32_t n = %S_count(d);\n", ind, ind, d->lower);
    if (t->arr.min_items > 0 || t->arr.max_items >= 0) {
        sb_fmt(d->b, "#if %S_VALIDATE\n", d->screaming);
        if (t->arr.min_items > 0)
            sb_fmt(d->b, "%s    if (n < %l) %S__FAIL(d->p, %S_ERR_RANGE);\n",
                   ind, t->arr.min_items, d->screaming, d->screaming);
        if (t->arr.max_items >= 0)
            sb_fmt(d->b, "%s    if (n > %l) %S__FAIL(d->p, %S_ERR_RANGE);\n",
                   ind, t->arr.max_items, d->screaming, d->screaming);
        sb_cstr(d->b, "#endif\n");
    }
    sb_fmt(d->b, "%s    %S.n = n;\n", ind, lv);
    // Allocated even when empty, so the pointer is non-null: that is what
    // separates [] from no member at all. An empty request costs the
    // alignment padding and nothing else.
    sb_fmt(d->b, "%s    %S.v = %S__NEW(d->perm, ", ind, lv, d->screaming);
    if (schemac_indirect(d->ir, t->arr.elem)) {
        Type *e = ir_at(d->ir, t->arr.elem);
        sb_fmt(d->b, "struct %S *", e->name);
    } else {
        schemac_emit_ref(d->ir, d->b, t->arr.elem, d->prefix, deep.p);
    }
    sb_cstr(d->b, ", n);\n");
    sb_fmt(d->b, "%s    %S_ws(d);\n", ind, d->lower);
    sb_fmt(d->b, "%s    %S_byte(d, '[');\n", ind, d->lower);
    sb_fmt(d->b, "%s    for (uint32_t i = 0; i < n; i++) {\n", ind);

    decode_into(d, t->arr.elem, fmt(d, "$.v[i]", lv, (Str){0}), fmt(d, "$        ", str_from(ind), (Str){0}).p);

    sb_fmt(d->b, "%s        %S_ws(d);\n", ind, d->lower);
    sb_fmt(d->b, "%s        if (i + 1 < n) %S_byte(d, ',');\n", ind, d->lower);
    sb_fmt(d->b, "%s    }\n", ind);
    sb_fmt(d->b, "%s    %S_ws(d);\n", ind, d->lower);
    sb_fmt(d->b, "%s    %S_byte(d, ']');\n", ind, d->lower);
    sb_fmt(d->b, "%s}\n", ind);
}

// prefixItems decode positionally; anything after the prefix, if `items`
// allows it, goes to the tail.
static void decode_tuple(D *d, TypeId id, Str lv, const char *ind)
{
    Type *t    = ir_at(d->ir, id);
    Str   deep = fmt(d, "$    ", str_from(ind), (Str){0});

    sb_fmt(d->b, "%s{\n", ind);
    sb_fmt(d->b, "%s    uint32_t n = %S_count(d);\n", ind, d->lower);
    sb_fmt(d->b, "#if %S_VALIDATE\n", d->screaming);
    sb_fmt(d->b, "%s    if (n < %d) %S__FAIL(d->p, %S_ERR_MISSING);\n", ind,
           (int)t->tup.n, d->screaming, d->screaming);
    if (t->tup.rest == NO_TYPE)
        sb_fmt(d->b, "%s    if (n > %d) %S__FAIL(d->p, %S_ERR_RANGE);\n", ind,
               (int)t->tup.n, d->screaming, d->screaming);
    sb_cstr(d->b, "#endif\n");
    sb_fmt(d->b, "%s    %S_ws(d);\n", ind, d->lower);
    sb_fmt(d->b, "%s    %S_byte(d, '[');\n", ind, d->lower);

    for (int32_t i = 0; i < t->tup.n; i++) {
        if (i) sb_fmt(d->b, "%s    %S_byte(d, ',');\n", ind, d->lower);
        decode_into(d, t->tup.fields[i].type,
                    fmt(d, "$.@", lv, t->tup.fields[i].cname), deep.p);
        sb_fmt(d->b, "%s    %S_ws(d);\n", ind, d->lower);
    }

    if (t->tup.rest != NO_TYPE) {
        sb_fmt(d->b, "%s    %S.rest.n = n - %d;\n", ind, lv, (int)t->tup.n);
        sb_fmt(d->b, "%s    %S.rest.v = %S.rest.n ? %S__NEW(d->perm,"
                     " __typeof__(*%S.rest.v), %S.rest.n) : NULL;\n",
               ind, lv, lv, d->screaming, lv, lv);
        sb_fmt(d->b, "%s    for (uint32_t i = 0; i < %S.rest.n; i++) {\n", ind, lv);
        sb_fmt(d->b, "%s        %S_byte(d, ',');\n", ind, d->lower);
        decode_into(d, t->tup.rest, fmt(d, "$.rest.v[i]", lv, (Str){0}),
                    fmt(d, "$        ", str_from(ind), (Str){0}).p);
        sb_fmt(d->b, "%s        %S_ws(d);\n", ind, d->lower);
        sb_fmt(d->b, "%s    }\n", ind);
    }

    sb_fmt(d->b, "%s    %S_byte(d, ']');\n", ind, d->lower);
    sb_fmt(d->b, "%s}\n", ind);
}

static void decode_map(D *d, TypeId id, Str lv, const char *ind)
{
    Type *t = ir_at(d->ir, id);

    sb_fmt(d->b, "%s{\n%s    uint32_t n = %S_count(d);\n", ind, ind, d->lower);
    sb_fmt(d->b, "%s    %S.n = n;\n", ind, lv);
    sb_fmt(d->b, "%s    %S.v = %S__NEW(d->perm, __typeof__(*%S.v), n);\n",
           ind, lv, d->screaming, lv);
    sb_fmt(d->b, "%s    %S_ws(d); %S_byte(d, '{');\n", ind, d->lower, d->lower);
    sb_fmt(d->b, "%s    for (uint32_t i = 0; i < n; i++) {\n", ind);
    sb_fmt(d->b, "%s        %S_ws(d);\n", ind, d->lower);
    sb_fmt(d->b, "%s        %S.v[i].k = %S_str(d).p;\n", ind, lv, d->lower);
    sb_fmt(d->b, "%s        %S_ws(d);\n", ind, d->lower);
    sb_fmt(d->b, "%s        %S_byte(d, ':');\n", ind, d->lower);

    decode_into(d, t->map.val, fmt(d, "$.v[i].v", lv, (Str){0}), fmt(d, "$        ", str_from(ind), (Str){0}).p);

    sb_fmt(d->b, "%s        %S_ws(d);\n", ind, d->lower);
    sb_fmt(d->b, "%s        if (i + 1 < n) %S_byte(d, ',');\n", ind, d->lower);
    sb_fmt(d->b, "%s    }\n", ind);
    sb_fmt(d->b, "%s    %S_ws(d);\n", ind, d->lower);
    sb_fmt(d->b, "%s    %S_byte(d, '}');\n", ind, d->lower);
    sb_fmt(d->b, "%s}\n", ind);
}

// --- objects -----------------------------------------------------------------

// Dispatches on key length, then on the one byte that settles the ties.
static void decode_struct_body(D *d, TypeId id, Str lv, const char *ind)
{
    Type   *t     = ir_at(d->ir, id);
    int32_t label = d->label++;

    int32_t n_required = 0;
    for (int32_t i = 0; i < t->st.n; i++) n_required += t->st.fields[i].required;
    // One bit per declared member, not per required one: the bit that catches a
    // member arriving twice is the same bit that records it arrived at all.
    int32_t seen_words = (t->st.n + 63) / 64;

    sb_fmt(d->b, "%s{\n", ind);

    // Only the members the document carries get written, so everything else has
    // to start at zero -- which is how an absent span reads as a null pointer.
    // Arena memory is not zeroed, so an array of these would otherwise be read
    // as whatever the arena last held.
    sb_fmt(d->b, "%s    memset(&%S, 0, sizeof %S);\n", ind, lv, lv);

    // An object that declares members *and* accepts anything else keeps the
    // bytes it arrived as, so a proxy can echo what it did not understand. The
    // span is the input, which decoding must therefore leave alone until the
    // object closes -- what schemac_keep arranges.
    if (t->st.keep_raw)
        sb_fmt(d->b, "%s    %S.raw = %S_keep(d);\n", ind, lv, d->lower);

    if (t->st.extra != NO_TYPE) {
        // Sized by the object's own member count: an upper bound on the ones
        // the schema did not name, reached in one pass with nothing to grow.
        sb_fmt(d->b, "%s    %S.extra.n = 0;\n", ind, lv);
        // An upper bound on the members the schema did not name, which is
        // the only place a struct needs the scanner at all.
        sb_fmt(d->b, "%s    uint32_t extra_cap = %S_count(d);\n", ind, d->lower);
        sb_fmt(d->b, "%s    %S.extra.v = extra_cap ? %S__NEW(d->perm,"
                     " __typeof__(*%S.extra.v), extra_cap) : NULL;\n",
               ind, lv, d->screaming, lv);
    }
    if (t->st.n)
        sb_fmt(d->b, "#if %S_VALIDATE\n%s    uint64_t seen[%d] = {0};\n#endif\n",
               d->screaming, ind, seen_words);
    sb_fmt(d->b, "%s    %S_ws(d);\n", ind, d->lower);
    sb_fmt(d->b, "%s    %S_byte(d, '{');\n", ind, d->lower);
    sb_fmt(d->b, "%s    %S_ws(d);\n", ind, d->lower);
    sb_fmt(d->b, "%s    while (d->p < d->end && *d->p != '}') {\n", ind);
    sb_fmt(d->b, "%s        struct %SStr k = %S_key(d);\n", ind, d->prefix, d->lower);
    sb_fmt(d->b, "%s        %S_ws(d);\n", ind, d->lower);
    sb_fmt(d->b, "%s        %S_byte(d, ':');\n", ind, d->lower);

    // Group the fields by key length so the switch has one arm per length.
    sb_fmt(d->b, "%s        switch (k.n) {\n", ind);
    bool *emitted = New(d->a, bool, t->st.n ? t->st.n : 1);
    for (int32_t i = 0; i < t->st.n; i++) {
        if (emitted[i]) continue;
        ptrdiff_t len = t->st.fields[i].json.n;
        sb_fmt(d->b, "%s        case %d:\n", ind, (int)len);

        for (int32_t j = i; j < t->st.n; j++) {
            Field *f = &t->st.fields[j];
            if (f->json.n != len) continue;
            emitted[j] = true;

            if (t->st.key_byte >= 0)
                sb_fmt(d->b, "%s            if (k.p[%d] == '%Q') {\n",
                       ind, (int)t->st.key_byte,
                       (Str){&f->json.p[t->st.key_byte], 1});
            else if (t->st.key_byte == -2)
                sb_fmt(d->b, "%s            if (memcmp(k.p, \"%Q\", %d) == 0) {\n",
                       ind, f->json, (int)len);
            else
                sb_fmt(d->b, "%s            {\n", ind);

            // The dispatch above is the least that separates the keys this
            // schema permits. When the input is not assumed to match, the rest
            // of the key still has to be confirmed -- and then that this is the
            // member's first copy, which the bit it is about to set already
            // says. The second copy is refused rather than decoded over the
            // first: a struct has one place to put it, and which copy a reader
            // got would otherwise depend on which reader it was.
            sb_fmt(d->b, "#if %S_VALIDATE\n", d->screaming);
            if (t->st.key_byte != -2)
                sb_fmt(d->b, "%s                if (memcmp(k.p, \"%Q\", %d) != 0)"
                             " goto unknown_%d;\n",
                       ind, f->json, (int)len, label);
            sb_fmt(d->b, "%s                if (seen[%d] & (UINT64_C(1) << %d))\n"
                         "%s                    %S__FAIL(k.p, %S_ERR_DUPLICATE);\n"
                         "%s                seen[%d] |= UINT64_C(1) << %d;\n"
                         "#endif\n",
                   ind, j / 64, j % 64, ind, d->screaming, d->screaming,
                   ind, j / 64, j % 64);

            Str   target = fmt(d, "$.@", lv, f->cname);
            Str   field_ind = fmt(d, "$                ", str_from(ind), (Str){0});

            if (f->nullable) {
                // A required member records its null too: without the bit a
                // null is indistinguishable from an empty string or a zero.
                sb_fmt(d->b, "%s                if (%S_is_null(d)) {\n",
                       ind, d->lower);
                sb_fmt(d->b, "%s                    %S.is_null.%S = true;\n",
                       ind, lv, f->cname);
                sb_fmt(d->b, "%s                } else {\n", ind);
                decode_into(d, f->type, target,
                            fmt(d, "$                    ", str_from(ind), (Str){0}).p);
                sb_fmt(d->b, "%s                }\n", ind);
            } else {
                decode_into(d, f->type, target, field_ind.p);
            }

            if (!f->required && !schemac_absent_at(d->ir, f->type))
                sb_fmt(d->b, "%s                %S.has.%S = true;\n",
                       ind, lv, f->cname);
            sb_fmt(d->b, "%s                break;\n", ind);
            sb_fmt(d->b, "%s            }\n", ind);
        }
        // A key of the right length that matched no field.
        sb_fmt(d->b, "%s            goto unknown_%d;\n", ind, label);
    }
    sb_fmt(d->b, "%s        default: goto unknown_%d;\n", ind, label);
    sb_fmt(d->b, "%s        unknown_%d:\n", ind, label);

    // An unknown key is skipped, not rejected: omitting additionalProperties is
    // the norm rather than a statement about what may appear.
    if (t->st.extra != NO_TYPE) {
        // schemac_key does not terminate its result, because peeking at a
        // union's keys must not write to the buffer. Here the member is being
        // kept, so it needs a terminator from somewhere.
        sb_fmt(d->b, "%s            %S.extra.v[%S.extra.n].k = %S_key_cstr(d, k);\n",
               ind, lv, lv, d->lower);
        decode_into(d, t->st.extra,
                    fmt(d, "$.extra.v[@.extra.n].v", lv, lv),
                    fmt(d, "$            ", str_from(ind), (Str){0}).p);
        sb_fmt(d->b, "%s            %S.extra.n++;\n", ind, lv);
    } else if (t->st.closed) {
        sb_fmt(d->b, "#if %S_VALIDATE\n"
                     "%s            %S__FAIL(k.p, %S_ERR_UNKNOWN);\n"
                     "#endif\n",
               d->screaming, ind, d->screaming, d->screaming);
        sb_fmt(d->b, "%s            %S_skip(d);\n", ind, d->lower);
    } else {
        sb_fmt(d->b, "%s            %S_skip(d);\n", ind, d->lower);
    }
    sb_fmt(d->b, "%s            break;\n%s        }\n", ind, ind);

    sb_fmt(d->b, "%s        %S_ws(d);\n", ind, d->lower);
    sb_fmt(d->b, "%s        if (d->p >= d->end || *d->p != ',') break;\n", ind);
    sb_fmt(d->b, "%s        d->p++;\n", ind);
    sb_fmt(d->b, "%s        %S_ws(d);\n", ind, d->lower);
    // A comma owes another member. Nothing else here would notice: the loop
    // would see the brace, leave, and the close would be accepted.
    sb_fmt(d->b, "#if %S_VALIDATE\n"
                 "%s        if (d->p < d->end && *d->p == '}')\n"
                 "%s            %S__FAIL(d->p, %S_ERR_SYNTAX);\n"
                 "#endif\n",
           d->screaming, ind, ind, d->screaming, d->screaming);
    sb_fmt(d->b, "%s    }\n", ind);
    sb_fmt(d->b, "%s    %S_byte(d, '}');\n", ind, d->lower);

    // Required members are checked once, when the object closes: the bits that
    // have been refusing duplicates all along, masked down to the required ones.
    if (n_required) {
        uint64_t *want = New(d->a, uint64_t, seen_words);
        for (int32_t i = 0; i < t->st.n; i++)
            if (t->st.fields[i].required) want[i / 64] |= UINT64_C(1) << (i % 64);

        sb_fmt(d->b, "#if %S_VALIDATE\n", d->screaming);
        sb_fmt(d->b, "%s    //", ind);
        for (int32_t i = 0; i < t->st.n; i++) {
            if (!t->st.fields[i].required) continue;
            sb_ch(d->b, ' ');
            schemac_comment(d->b, t->st.fields[i].json);
        }
        sb_ch(d->b, '\n');
        for (int32_t w = 0; w < seen_words; w++) {
            if (!want[w]) continue;
            Str mask = hex64(d, want[w]);
            sb_fmt(d->b, "%s    if ((seen[%d] & UINT64_C(%S)) != UINT64_C(%S))"
                         " %S__FAIL(d->p, %S_ERR_MISSING);\n",
                   ind, w, mask, mask, d->screaming, d->screaming);
        }
        sb_cstr(d->b, "#endif\n");
    }
    if (t->st.keep_raw) sb_fmt(d->b, "%s    %S_keep_end(d);\n", ind, d->lower);
    sb_fmt(d->b, "%s}\n", ind);
}

// --- unions ------------------------------------------------------------------

// Emits the case labels for the tokens a branch can open with.
static void token_cases(D *d, unsigned tk, const char *ind)
{
    if (tk & (1u << 0)) sb_fmt(d->b, "%scase '{':\n", ind);
    if (tk & (1u << 1)) sb_fmt(d->b, "%scase '[':\n", ind);
    if (tk & (1u << 2)) sb_fmt(d->b, "%scase '\"':\n", ind);
    if (tk & (1u << 3)) {
        sb_fmt(d->b, "%scase '-':\n", ind);
        for (char c = '0'; c <= '9'; c++) sb_fmt(d->b, "%scase '%c':\n", ind, c);
    }
    if (tk & (1u << 4)) {
        sb_fmt(d->b, "%scase 't':\n", ind);
        sb_fmt(d->b, "%scase 'f':\n", ind);
    }
    if (tk & (1u << 5)) sb_fmt(d->b, "%scase 'n':\n", ind);
}

static void decode_branch(D *d, TypeId id, int32_t i, Str lv, const char *ind)
{
    Type    *t  = ir_at(d->ir, id);
    Variant *v  = &t->un.variants[i];
    Str      up = schemac_screaming(d->a, schemac_bare(d->ir, t->name));

    sb_fmt(d->b, "%s%S.kind = %S%S_%S;\n", ind, lv, d->tag, up,
           schemac_screaming(d->a, v->cname));
    decode_into(d, v->type, fmt(d, "$.@", lv, schemac_snake(d->a, v->cname)), ind);
}

// The object branches, once the opening token has ruled out the others.
static void decode_object_branches(D *d, TypeId id, Str lv, const char *ind)
{
    Type *t    = ir_at(d->ir, id);
    Str   deep = fmt(d, "$    ", str_from(ind), (Str){0});

    // One object branch needs no evidence: the opening token already chose it.
    int32_t only = -1, n_objs = 0;
    for (int32_t i = 0; i < t->un.n; i++)
        if (t->un.variants[i].tokens == (1u << 0)) {
            only = i;
            n_objs++;
        }
    if (n_objs == 1) {
        decode_branch(d, id, only, lv, ind);
        return;
    }

    if (t->un.disc == DISC_TAG) {
        sb_fmt(d->b, "%sstruct %SStr tag = %S_peek_tag(d, \"%Q\", %d);\n", ind,
               d->prefix, d->lower, t->un.disc_prop, (int)t->un.disc_prop.n);
        Str    *tags = New(d->a, Str, t->un.n);
        int32_t n_tags = 0;
        for (int32_t i = 0; i < t->un.n; i++)
            if (t->un.variants[i].tokens == (1u << 0) &&
                t->un.variants[i].disc_value.n)
                tags[n_tags++] = t->un.variants[i].disc_value;
        int8_t tbyte = ir_min_byte(tags, n_tags);

        bool first = true;
        for (int32_t i = 0; i < t->un.n; i++) {
            Variant *v = &t->un.variants[i];
            if (v->tokens != (1u << 0) || v->disc_value.n == 0) continue;
            sb_fmt(d->b, "%s%sif (tag.n == %d", ind, first ? "" : "else ",
                   (int)v->disc_value.n);
            if (tbyte >= 0)
                sb_fmt(d->b, " && tag.p[%d] == '%Q'", (int)tbyte,
                       (Str){&v->disc_value.p[tbyte], 1});
            sb_fmt(d->b, "\n#if %S_VALIDATE\n"
                         "%s    && memcmp(tag.p, \"%Q\", %d) == 0\n"
                         "#endif\n%s   ) {\n",
                   d->screaming, ind, v->disc_value, (int)v->disc_value.n, ind);
            decode_branch(d, id, i, lv, deep.p);
            sb_fmt(d->b, "%s}\n", ind);
            first = false;
        }
        sb_fmt(d->b, "%selse %S__FAIL(d->p, %S_ERR_AMBIGUOUS);\n", ind,
               d->screaming, d->screaming);
        return;
    }

    // DISC_KEYS: which keys are present decides the branch.
    sb_fmt(d->b, "%sstatic const char *const keys[] = {", ind);
    for (int32_t k = 0; k < t->un.n_keys; k++)
        sb_fmt(d->b, "%s\"%Q\"", k ? ", " : "", t->un.keys[k]);
    sb_cstr(d->b, "};\n");
    sb_fmt(d->b, "%sstatic const uint32_t lens[] = {", ind);
    for (int32_t k = 0; k < t->un.n_keys; k++)
        sb_fmt(d->b, "%s%d", k ? ", " : "", (int)t->un.keys[k].n);
    sb_cstr(d->b, "};\n");
    sb_fmt(d->b, "%suint64_t have = %S_peek_keys(d, keys, lens, %d);\n", ind,
           d->lower, (int)t->un.n_keys);

    bool first = true;
    for (int32_t i = 0; i < t->un.n; i++) {
        Variant *v = &t->un.variants[i];
        if (v->tokens != (1u << 0)) continue;
        sb_fmt(d->b, "%s%sif ((have & UINT64_C(%l)) == UINT64_C(%l) &&"
                     " (have & UINT64_C(%l)) == 0) {\n",
               ind, first ? "" : "else ", (int64_t)v->need, (int64_t)v->need,
               (int64_t)v->deny);
        decode_branch(d, id, i, lv, deep.p);
        sb_fmt(d->b, "%s}\n", ind);
        first = false;
    }
    sb_fmt(d->b, "%selse %S__FAIL(d->p, %S_ERR_AMBIGUOUS);\n", ind,
           d->screaming, d->screaming);
}

static void decode_union(D *d, TypeId id, Str lv, const char *ind)
{
    Type *t = ir_at(d->ir, id);

    if (t->un.disc == DISC_NONE) {
        // Nothing in the document separates these branches. Either the caller
        // names the branch as it is read -- it has context the document does
        // not -- or the bytes are kept for it to decode later.
        Str chooser = fmt(d, "$_CHOOSE_@", d->screaming,
                          schemac_screaming(d->a, schemac_bare(d->ir, t->name)));
        Str deep = fmt(d, "$        ", str_from(ind), (Str){0});

        sb_fmt(d->b, "#ifdef %S\n", chooser);
        sb_fmt(d->b, "%s{\n", ind);
        sb_fmt(d->b, "%s    struct %S__Mark here = %S_mark(d);\n", ind,
               d->module, d->lower);
        sb_fmt(d->b, "%s    struct %SRaw span = %S_raw(d);\n", ind, d->prefix, d->lower);
        sb_fmt(d->b, "%s    %S_release(d, here);\n", ind, d->lower);
        sb_fmt(d->b, "%s    switch (%S(span)) {\n", ind, chooser);
        for (int32_t i = 0; i < t->un.n; i++) {
            sb_fmt(d->b, "%s    case %S%S_%S:\n", ind, d->tag,
                   schemac_screaming(d->a, schemac_bare(d->ir, t->name)),
                   schemac_screaming(d->a, t->un.variants[i].cname));
            decode_branch(d, id, i, lv, deep.p);
            sb_fmt(d->b, "%s        break;\n", ind);
        }
        sb_fmt(d->b, "%s    default:\n", ind);
        sb_fmt(d->b, "%s        %S.kind = (__typeof__(%S.kind))0;\n", ind, lv, lv);
        sb_fmt(d->b, "%s        %S.undecided = %S_raw(d);\n", ind, lv, d->lower);
        sb_fmt(d->b, "%s        break;\n%s    }\n%s}\n", ind, ind, ind);
        sb_cstr(d->b, "#else\n");
        sb_fmt(d->b, "%s%S.kind = (__typeof__(%S.kind))0;\n", ind, lv, lv);
        sb_fmt(d->b, "%s%S.undecided = %S_raw(d);\n", ind, lv, d->lower);
        sb_cstr(d->b, "#endif\n");
        return;
    }

    Str deep = fmt(d, "$    ", str_from(ind), (Str){0});
    sb_fmt(d->b, "%s%S_ws(d);\n", ind, d->lower);

    // Branches with a token of their own are picked by it; what remains are the
    // objects, which need the tag or the key masks to tell them apart.
    int32_t objs = 0, others = 0;
    for (int32_t i = 0; i < t->un.n; i++) {
        if (t->un.variants[i].tokens == (1u << 0)) objs++;
        else                                       others++;
    }

    if (others == 0) {
        sb_fmt(d->b, "%s{\n", ind);
        decode_object_branches(d, id, lv, deep.p);
        sb_fmt(d->b, "%s}\n", ind);
        return;
    }

    sb_fmt(d->b, "%sswitch (d->p < d->end ? *d->p : 0) {\n", ind);
    for (int32_t i = 0; i < t->un.n; i++) {
        Variant *v = &t->un.variants[i];
        if (v->tokens == (1u << 0)) continue;
        token_cases(d, v->tokens & ~(unsigned)(1u << 0), ind);
        sb_fmt(d->b, "%s    {\n", ind);
        decode_branch(d, id, i, lv, fmt(d, "$        ", str_from(ind), (Str){0}).p);
        sb_fmt(d->b, "%s    }\n%s    break;\n", ind, ind);
    }
    if (objs) {
        sb_fmt(d->b, "%sdefault: {\n", ind);
        decode_object_branches(d, id, lv, fmt(d, "$    ", str_from(ind), (Str){0}).p);
        sb_fmt(d->b, "%s}\n%s    break;\n", ind, ind);
    } else {
        sb_fmt(d->b, "%sdefault: %S__FAIL(d->p, %S_ERR_TYPE);\n", ind,
               d->screaming, d->screaming);
    }
    sb_fmt(d->b, "%s}\n", ind);
}

// --- dispatch ----------------------------------------------------------------

// The statements that decode one value of this type, whatever its name.
static void decode_body(D *d, TypeId id, Str lv, const char *ind)
{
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

static void decode_into(D *d, TypeId id, Str lv, const char *ind)
{
    Type *t = ir_at(d->ir, id);

    // A member whose type closes a cycle is a pointer, so it is allocated here
    // and decoded through.
    if (schemac_indirect(d->ir, id)) {
        sb_fmt(d->b, "%s%S = %S__NEW(d->perm, struct %S, 1);\n", ind, lv, d->screaming,
               t->name);
        lv = fmt(d, "(*$)", lv, (Str){0});
    }

    if (schemac_has_fn(t)) {
        sb_fmt(d->b, "%s%S(d, &%S);\n", ind, dec_fn(d, id), lv);
        return;
    }
    decode_body(d, id, lv, ind);
}

void emit_decoders(Ir *ir, Arena *a, Sb *b)
{
    Names nm = schemac_names(ir, a);
    D     d  = {
        .ir = ir, .a = a, .b = b, .prefix = nm.prefix, .tag = nm.tag,
        .module = nm.module, .lower = nm.lower, .screaming = nm.screaming,
    };

    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (!schemac_has_fn(t)) continue;
        sb_fmt(b, "[[maybe_unused]] static void %S(struct %S__Dec *d,\n"
                  "        struct %S *out);\n", dec_fn(&d, id),
               d.module, t->name);
    }
    sb_ch(b, '\n');

    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (!schemac_has_fn(t)) continue;
        sb_fmt(b, "[[maybe_unused]] static void %S(struct %S__Dec *d,\n"
                  "        struct %S *out)\n{\n", dec_fn(&d, id),
               d.module, t->name);
        if (t->kind == T_STRUCT && t->st.n == 0 && t->st.extra == NO_TYPE)
            sb_cstr(b, "    (void)out;\n");
        decode_body(&d, id, S("(*out)"), "    ");
        sb_cstr(b, "}\n\n");
    }

    // One public entry per definition. Failure goes through the hook, so there
    // is no return value to forget to check.
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (!t->is_def || !schemac_has_fn(t)) continue;
        sb_fmt(b, "void %S(char *buf, size_t n,\n"
                  "        struct %SArena *perm, struct %SArena *scratch,\n"
                  "        struct %S *out)\n{\n",
               schemac_entry(ir, a, "decode", t->name),
               d.prefix, d.prefix, t->name);
        sb_fmt(b, "    struct %S__Dec d;\n"
                  "    %S_dec_init(&d, buf, n, perm, scratch);\n",
               d.module, d.lower);
        sb_fmt(b, "    %S(&d, out);\n    %S_dec_finish(&d);\n}\n\n",
               dec_fn(&d, id), d.lower);
    }
}
