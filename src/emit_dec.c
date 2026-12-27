// Emit one decoder per named type; decode unnamed types inline.
#include "emit.h"
#include "rx.h"

#include <assert.h>
#include <string.h>

typedef struct {
    Ir      *ir;
    Arena   *a;
    Sb      *b;
    Patterns rx;
    Str      tag, screaming, fn, mac, ty, lower;
    // Whether any union here can be chosen, and so whether objects must note
    // themselves for a chooser to read siblings from.
    bool   choosers;
    // Number labels per function because a function can inline the same type twice.
    int32_t label;
} D;

static void decode_into(D *d, TypeId id, Str lv, const char *ind, bool fresh);

// --- helpers -----------------------------------------------------------------

Str schemac_deref(Str lv)
{
    if (lv.n < 4 || lv.p[0] != '(' || lv.p[1] != '*') return (Str){0};
    int32_t depth = 0;
    for (ptrdiff_t i = 0; i < lv.n; i++) {
        depth += (lv.p[i] == '(') - (lv.p[i] == ')');
        if (!depth) return i == lv.n - 1 ? (Str){lv.p + 2, lv.n - 3} : (Str){0};
    }
    return (Str){0};
}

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

// Members of a "(*p)" lvalue are spelled p->m; of any other, lv.m.
static Str dot(D *d, Str lv)
{
    Str p = schemac_deref(lv);
    return p.n ? fmt(d, "$->", p, (Str){0}) : fmt(d, "$.", lv, (Str){0});
}

static Str addr(D *d, Str lv)
{
    Str p = schemac_deref(lv);
    return p.n ? p : fmt(d, "&$", lv, (Str){0});
}

// --- scalars -----------------------------------------------------------------

// Read through a wider local, since the bounds must be checked before the cast.
static bool narrow(const Type *t)
{
    return t->kind == T_INT && t->num.repr != NUM_I64 && t->num.repr != NUM_U64;
}

static void decode_scalar(D *d, TypeId id, Str lv, const char *ind)
{
    Type *t = ir_at(d->ir, id);
    switch (t->kind) {
    case T_BOOL:
        sb_fmt(d->b, "%s%S = %S_bool(d);\n", ind, lv, d->fn);
        if (t->boo.has_only)
            sb_fmt(d->b, "#if SCHEMAC_VALIDATE\n"
                         "%s    if (%S != %s) %S_FAIL(d->p, %S_ERR_ENUM);\n"
                         "#endif\n",
                   ind, lv, t->boo.only ? "true" : "false", d->mac,
                   d->screaming);
        return;
    case T_INT:
    case T_NUM: {
        bool        is_u   = t->num.repr == NUM_U32 || t->num.repr == NUM_U64;
        bool        is32   = t->num.repr == NUM_I32;
        const char *reader = t->kind == T_NUM ? "f64" : is_u ? "u64" : "i64";
        Str         at     = lv;
        if (narrow(t)) {
            sb_fmt(d->b, "%s%s wide = %S_%s(d);\n", ind,
                   is32 ? "int64_t" : "uint64_t", d->fn, reader);
            at = S("wide");
        } else {
            // The readers return the member's type, except for float.
            sb_fmt(d->b, "%s%S = %s%S_%s(d);\n", ind, lv,
                   t->num.repr == NUM_F32 ? "(float)" : "", d->fn, reader);
        }

        // A narrowed read checks the type's own range where no bound is tighter.
        const char *lo_lim = narrow(t) && is32 ? "INT32_MIN" : nullptr;
        const char *hi_lim = !narrow(t) ? nullptr : is32 ? "INT32_MAX" : "UINT32_MAX";
        double      top    = is32 ? INT32_MAX : UINT32_MAX;
        bool lo = t->num.has_min && !(is_u && t->num.min <= 0) &&
                  !(lo_lim && t->num.min < INT32_MIN);
        bool hi = t->num.has_max && !(hi_lim && t->num.max > top);
        Sb   c  = sb_new(d->a);
        if (lo && hi && t->num.min == t->num.max) {
            sb_fmt(&c, "%S != %f", at, t->num.min);
        } else {
            if (lo)          sb_fmt(&c, "%S < %f", at, t->num.min);
            else if (lo_lim) sb_fmt(&c, "%S < %s", at, lo_lim);
            if (c.len && (hi || hi_lim)) sb_cstr(&c, " || ");
            if (hi)          sb_fmt(&c, "%S > %f", at, t->num.max);
            else if (hi_lim) sb_fmt(&c, "%S > %s", at, hi_lim);
        }
        if (t->num.has_emin)
            sb_fmt(&c, "%s%S <= %f", c.len ? " || " : "", at, t->num.emin);
        if (t->num.has_emax)
            sb_fmt(&c, "%s%S >= %f", c.len ? " || " : "", at, t->num.emax);
        if (t->num.has_mult)
            sb_fmt(&c, "%s!%S_multiple_of((double)%S, %f)", c.len ? " || " : "",
                   d->fn, at, t->num.mult);
        if (c.len)
            sb_fmt(d->b, "#if SCHEMAC_VALIDATE\n%sif (%S) %S_FAIL(d->p, %S_ERR_RANGE);\n"
                         "#endif\n",
                   ind, sb_done(&c, d->a), d->mac, d->screaming);

        if (narrow(t)) {
            sb_fmt(d->b, "%s%S = (", ind, lv);
            schemac_emit_ref(d->ir, d->b, id, ind);
            sb_cstr(d->b, ")wide;\n");
        }
        if (t->num.n_allowed) {
            sb_cstr(d->b, "#if SCHEMAC_VALIDATE\n");
            sb_fmt(d->b, "%sif (", ind);
            for (int32_t i = 0; i < t->num.n_allowed; i++)
                sb_fmt(d->b, "%s%S != %f", i ? " && " : "", lv,
                       t->num.allowed[i]);
            sb_fmt(d->b, ") %S_FAIL(d->p, %S_ERR_ENUM);\n", d->mac,
                   d->screaming);
            sb_cstr(d->b, "#endif\n");
        }
        return;
    }
    case T_STR: {
        // Strings are terminated in place; members store only the pointer.
        if (t->str.min_len <= 0 && !t->str.has_max_len && !t->str.pattern.n) {
            sb_fmt(d->b, "%s%S = %S_str(d).p;\n", ind, lv, d->fn);
            return;
        }
        // Length is in code points, which the byte count bounds from above: a
        // span no longer than the maximum needs no scan at all, and a scan for
        // the minimum stops once it is met.
        sb_fmt(d->b, "%s{\n%s    struct Str s = %S_str(d);\n", ind, ind, d->fn);
        Sb c = sb_new(d->a);
        if (t->str.min_len > 0)
            sb_fmt(&c, "s.n < %l || %S_cp_count(s.p, s.n, %l) < %l",
                   t->str.min_len, d->fn, t->str.min_len, t->str.min_len);
        if (t->str.has_max_len)
            sb_fmt(&c, "%s(s.n > %l && %S_cp_count(s.p, s.n, %l) > %l)",
                   t->str.min_len > 0 ? " || " : "", t->str.max_len, d->fn,
                   t->str.max_len + 1, t->str.max_len);
        Str cond = sb_done(&c, d->a);
        if (cond.n)
            sb_fmt(d->b, "#if SCHEMAC_VALIDATE\n"
                         "%s    if (%S) %S_FAIL(s.p, %S_ERR_RANGE);\n"
                         "#endif\n",
                   ind, cond, d->mac, d->screaming);
        // The matcher reads the unescaped text, so a \\u0041 in the document is
        // matched as the A it stands for.
        if (t->str.pattern.n)
            sb_fmt(d->b, "#if SCHEMAC_VALIDATE\n"
                         "%s    if (!%S(s.p, s.n)) %S_FAIL(s.p, %S_ERR_PATTERN);\n"
                         "#endif\n",
                   ind, schemac_matcher(d->rx, t->str.pattern), d->mac, d->screaming);
        sb_fmt(d->b, "%s    %S = s.p;\n%s}\n", ind, lv, ind);
        return;
    }
    case T_BYTES: {
        if (t->str.min_len <= 0 && !t->str.has_max_len && !t->str.pattern.n) {
            sb_fmt(d->b, "%s%S = %S_b64(%S_str(d));\n", ind, lv, d->fn, d->fn);
            return;
        }
        // Length bounds and the pattern read the encoded text, not the bytes it
        // stands for, so they look before decoding writes over it. Base64 is
        // ASCII: its characters are its code points.
        sb_fmt(d->b, "%s{\n%s    struct Str s = %S_str(d);\n", ind, ind, d->fn);
        sb_cstr(d->b, "#if SCHEMAC_VALIDATE\n");
        Sb c = sb_new(d->a);
        if (t->str.min_len > 0) sb_fmt(&c, "s.n < %l", t->str.min_len);
        if (t->str.has_max_len)
            sb_fmt(&c, "%ss.n > %l", c.len ? " || " : "", t->str.max_len);
        if (c.len)
            sb_fmt(d->b, "%s    if (%S) %S_FAIL(s.p, %S_ERR_RANGE);\n",
                   ind, sb_done(&c, d->a), d->mac, d->screaming);
        if (t->str.pattern.n)
            sb_fmt(d->b, "%s    if (!%S(s.p, s.n)) %S_FAIL(s.p, %S_ERR_PATTERN);\n",
                   ind, schemac_matcher(d->rx, t->str.pattern), d->mac, d->screaming);
        sb_cstr(d->b, "#endif\n");
        sb_fmt(d->b, "%s    %S = %S_b64(s);\n%s}\n", ind, lv, d->fn, ind);
        return;
    }
    case T_RAW:
        sb_fmt(d->b, "%s%S = %S_raw(d);\n", ind, lv, d->fn);
        if (t->raw.n_allowed) {
            sb_cstr(d->b, "#if SCHEMAC_VALIDATE\n");
            sb_fmt(d->b, "%sif (", ind);
            for (int32_t i = 0; i < t->raw.n_allowed; i++)
                sb_fmt(d->b, "%s!%S_json_eq(%S.p, %S.n, \"%Q\", %d)",
                       i ? " && " : "", d->fn, lv, lv, t->raw.allowed[i],
                       (int)t->raw.allowed[i].n);
            sb_fmt(d->b, ") %S_FAIL(d->p, %S_ERR_ENUM);\n", d->mac,
                   d->screaming);
            sb_cstr(d->b, "#endif\n");
        }
        // The bytes are kept, but a kind the schema rules out is still the
        // wrong type, and one it says something of is held to what it says.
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
            sb_fmt(d->b, "#if SCHEMAC_VALIDATE\n%sif (!(%S)) %S_FAIL(%S.p, %S_ERR_TYPE);\n"
                         "#endif\n",
                   ind, sb_done(&c, d->a), d->mac, lv, d->screaming);
        }
        if (schemac_raw_checked(t))
            sb_fmt(d->b, "#if SCHEMAC_VALIDATE\n%sif (!%S(%S.p, %S.n, d->scratch))"
                         " %S_FAIL(%S.p, %S_ERR_SCHEMA);\n#endif\n",
                   ind, schemac_validator(d->a, d->fn, id), lv, lv, d->mac, lv,
                   d->screaming);
        return;
    case T_NULL:
        sb_fmt(d->b, "%s%S_null(d);\n", ind, d->fn);
        return;
    default:
        die("not a scalar");
    }
}

// The condition, through its closing parenthesis, that the Str `s` spells one
// of vs. Validation compares every byte. Trusted input needs only the length
// and the byte that tells a value from the others of that length, or every
// byte when no single one does.
static void spells(D *d, const char *s, const Str *vs, int32_t n, int8_t byte,
                   const char *ind)
{
    const char *open = n > 1 ? "(" : "";
    bool        line = false; // the last test ended its line
    for (int32_t i = 0; i < n; i++) {
        Str v = vs[i];
        if (i) sb_cstr(d->b, " || ");
        sb_fmt(d->b, "%s%s.n == %d", open, s, (int)v.n);
        line = byte != -2;
        if (!line) {
            sb_fmt(d->b, " && memcmp(%s.p, \"%Q\", %d) == 0%s", s, v, (int)v.n,
                   n > 1 ? ")" : "");
            continue;
        }
        if (byte >= 0) sb_fmt(d->b, " && %s.p[%d] == '%Q'", s, (int)byte, (Str){&v.p[byte], 1});
        sb_fmt(d->b, "\n#if SCHEMAC_VALIDATE\n%s    %s&& memcmp(%s.p, \"%Q\", %d) == 0\n"
                     "#endif\n", ind, n > 1 ? " " : "", s, v, (int)v.n);
        if (n > 1) sb_fmt(d->b, "%s    )", ind);
    }
    sb_fmt(d->b, line && n == 1 ? "%s   )" : "%s)", line && n == 1 ? ind : "");
}

static void decode_enum(D *d, TypeId id, Str lv, const char *ind)
{
    Type *t  = ir_at(d->ir, id);
    Str   up = schemac_screaming(d->a, schemac_bare(d->ir, t->name));

    sb_fmt(d->b, "%sstruct Str s = %S_str(d);\n", ind, d->fn);

    // Use object-key dispatch planning for enum constants.
    int8_t byte = ir_min_byte(t->en.values, t->en.n);
    for (int32_t i = 0; i < t->en.n; i++) {
        Str v = t->en.values[i];
        sb_fmt(d->b, "%s%sif (", ind, i ? "else " : "");
        spells(d, "s", &v, 1, byte, ind);
        sb_fmt(d->b, " %S = %S%S_%S;\n", lv, d->tag, up, t->en.names[i]);
    }
    sb_fmt(d->b, "%selse %S_FAIL(s.p, %S_ERR_ENUM);\n", ind, d->mac, d->screaming);
}

// --- containers --------------------------------------------------------------

static void decode_array(D *d, TypeId id, Str lv, const char *ind)
{
    Type *t    = ir_at(d->ir, id);
    Str   m    = dot(d, lv);
    Str   deep = fmt(d, "$    ", str_from(ind), (Str){0});

    sb_fmt(d->b, "%suint32_t n = %S_count(d);\n", ind, d->fn);
    int64_t lo = t->arr.min_items, hi = t->arr.max_items;
    if (lo > 0 || hi >= 0) {
        sb_fmt(d->b, "#if SCHEMAC_VALIDATE\n%sif (", ind);
        if (lo == hi) {
            sb_fmt(d->b, "n != %l", lo);
        } else {
            if (lo > 0)            sb_fmt(d->b, "n < %l", lo);
            if (lo > 0 && hi >= 0) sb_cstr(d->b, " || ");
            if (hi >= 0)           sb_fmt(d->b, "n > %l", hi);
        }
        sb_fmt(d->b, ") %S_FAIL(d->p, %S_ERR_RANGE);\n#endif\n", d->mac, d->screaming);
    }
    // Checked over the raw elements, before any of them is unescaped.
    if (t->arr.unique)
        sb_fmt(d->b, "#if SCHEMAC_VALIDATE\n%sif (!%S_unique_items(d))\n"
                     "%s    %S_FAIL(d->p, %S_ERR_DUPLICATE);\n#endif\n",
               ind, d->fn, ind, d->mac, d->screaming);
    sb_fmt(d->b, "%s%Sn = n;\n", ind, m);
    // Allocate even empty arrays to distinguish [] from absence; only alignment padding
    // is consumed.
    sb_fmt(d->b, "%s%Sv = %S_NEW(d->perm, ", ind, m, d->mac);
    if (schemac_indirect(d->ir, t->arr.elem)) {
        Type *e = ir_at(d->ir, t->arr.elem);
        sb_fmt(d->b, "struct %S *", e->name);
    } else {
        schemac_emit_ref(d->ir, d->b, t->arr.elem, ind);
    }
    sb_cstr(d->b, ", n);\n");
    sb_fmt(d->b, "%sschemac__ws(d);\n", ind);
    sb_fmt(d->b, "%s%S_byte(d, '[');\n", ind, d->fn);
    sb_fmt(d->b, "%sfor (uint32_t i = 0; i < n; i++) {\n", ind);
    sb_fmt(d->b, "%s    if (i) %S_byte(d, ',');\n", ind, d->fn);
    decode_into(d, t->arr.elem, fmt(d, "$v[i]", m, (Str){0}), deep.p, true);
    sb_fmt(d->b, "%s    schemac__ws(d);\n", ind);
    sb_fmt(d->b, "%s}\n", ind);
    sb_fmt(d->b, "%sschemac__ws(d);\n", ind);
    sb_fmt(d->b, "%s%S_byte(d, ']');\n", ind, d->fn);
}

// Decode prefixItems positionally and remaining items into the permitted tail.
static void decode_tuple(D *d, TypeId id, Str lv, const char *ind)
{
    Type *t    = ir_at(d->ir, id);
    Str   m    = dot(d, lv);
    Str   deep = fmt(d, "$    ", str_from(ind), (Str){0});

    // Only the tail needs the count, once validation is off.
    bool rest = t->tup.rest != NO_TYPE;
    if (rest) sb_fmt(d->b, "%suint32_t n = %S_count(d);\n", ind, d->fn);
    sb_cstr(d->b, "#if SCHEMAC_VALIDATE\n");
    if (!rest) sb_fmt(d->b, "%suint32_t n = %S_count(d);\n", ind, d->fn);
    sb_fmt(d->b, "%sif (n < %d) %S_FAIL(d->p, %S_ERR_MISSING);\n", ind,
           (int)t->tup.n, d->mac, d->screaming);
    if (t->tup.closed)
        sb_fmt(d->b, "%sif (n > %d) %S_FAIL(d->p, %S_ERR_RANGE);\n", ind,
               (int)t->tup.n, d->mac, d->screaming);
    // The prefix fixes a floor of its own; minItems can only raise it.
    if (t->tup.min_items > t->tup.n)
        sb_fmt(d->b, "%sif (n < %l) %S_FAIL(d->p, %S_ERR_RANGE);\n", ind,
               t->tup.min_items, d->mac, d->screaming);
    if (t->tup.has_max_items && !(t->tup.closed && t->tup.max_items >= t->tup.n))
        sb_fmt(d->b, "%sif (n > %l) %S_FAIL(d->p, %S_ERR_RANGE);\n", ind,
               t->tup.max_items, d->mac, d->screaming);
    if (t->tup.unique)
        sb_fmt(d->b, "%sif (!%S_unique_items(d))\n"
                     "%s    %S_FAIL(d->p, %S_ERR_DUPLICATE);\n",
               ind, d->fn, ind, d->mac, d->screaming);
    sb_cstr(d->b, "#endif\n");
    sb_fmt(d->b, "%sschemac__ws(d);\n", ind);
    sb_fmt(d->b, "%s%S_byte(d, '[');\n", ind, d->fn);

    for (int32_t i = 0; i < t->tup.n; i++) {
        if (i) sb_fmt(d->b, "%s%S_byte(d, ',');\n", ind, d->fn);
        decode_into(d, t->tup.fields[i].type,
                    fmt(d, "$@", m, t->tup.fields[i].cname), ind, false);
        sb_fmt(d->b, "%sschemac__ws(d);\n", ind);
    }

    if (rest) {
        sb_fmt(d->b, "%s%Srest.n = n - %d;\n", ind, m, (int)t->tup.n);
        sb_fmt(d->b, "%s%Srest.v = %S_NEW(d->perm, __typeof__(*%Srest.v), %Srest.n);\n",
               ind, m, d->mac, m, m);
        sb_fmt(d->b, "%sfor (uint32_t i = 0; i < %Srest.n; i++) {\n", ind, m);
        sb_fmt(d->b, "%s    %S_byte(d, ',');\n", ind, d->fn);
        decode_into(d, t->tup.rest, fmt(d, "$rest.v[i]", m, (Str){0}), deep.p, true);
        sb_fmt(d->b, "%s    schemac__ws(d);\n", ind);
        sb_fmt(d->b, "%s}\n", ind);
    } else if (!t->tup.closed) { // with no items, anything may follow
        sb_fmt(d->b, "%swhile (d->p < d->end && *d->p == ',') {\n", ind);
        sb_fmt(d->b, "%s    d->p++;\n%s    %S_skip(d);\n%s    schemac__ws(d);\n%s}\n",
               ind, ind, d->fn, ind, ind);
    }

    sb_fmt(d->b, "%s%S_byte(d, ']');\n", ind, d->fn);
}

// A keyed map holds only members its pattern matches. Closed, every key must
// match; open, the others are skipped, so the map counts its own.
static void decode_map(D *d, TypeId id, Str lv, const char *ind)
{
    Type *t     = ir_at(d->ir, id);
    Str   m     = dot(d, lv);
    Str   deep  = fmt(d, "$    ", str_from(ind), (Str){0});
    bool  sieve = t->map.key.n && !t->map.closed;
    Str   at    = fmt(d, sieve ? "$v[@n]" : "$v[i]", m, m);

    sb_fmt(d->b, "%suint32_t n = %S_count(d);\n", ind, d->fn);
    sb_fmt(d->b, "%s%Sn = %s;\n", ind, m, sieve ? "0" : "n");
    sb_fmt(d->b, "%s%Sv = %S_NEW(d->perm, __typeof__(*%Sv), n);\n",
           ind, m, d->mac, m);
    sb_fmt(d->b, "%sschemac__ws(d);\n", ind);
    sb_fmt(d->b, "%s%S_byte(d, '{');\n", ind, d->fn);
    sb_fmt(d->b, "%sfor (uint32_t i = 0; i < n; i++) {\n", ind);
    sb_fmt(d->b, "%s    if (i) %S_byte(d, ',');\n", ind, d->fn);
    if (!t->map.key.n) {
        sb_fmt(d->b, "%s    %S.k = %S_str(d).p;\n", ind, at, d->fn);
    } else {
        Str re = schemac_matcher(d->rx, t->map.key);
        sb_fmt(d->b, "%s    struct Str k = %S_str(d);\n", ind, d->fn);
        if (sieve) {
            sb_fmt(d->b, "%s    schemac__ws(d);\n", ind);
            sb_fmt(d->b, "%s    %S_byte(d, ':');\n", ind, d->fn);
            sb_fmt(d->b, "%s    if (!%S(k.p, k.n)) {\n", ind, re);
            sb_fmt(d->b, "%s        %S_skip(d);\n", ind, d->fn);
            sb_fmt(d->b, "%s        schemac__ws(d);\n", ind);
            sb_fmt(d->b, "%s        continue;\n%s    }\n", ind, ind);
        } else {
            sb_fmt(d->b, "#if SCHEMAC_VALIDATE\n"
                         "%s    if (!%S(k.p, k.n)) %S_FAIL(k.p, %S_ERR_UNKNOWN);\n"
                         "#endif\n",
                   ind, re, d->mac, d->screaming);
        }
        sb_fmt(d->b, "%s    %S.k = k.p;\n", ind, at);
    }
    if (!sieve) {
        sb_fmt(d->b, "%s    schemac__ws(d);\n", ind);
        sb_fmt(d->b, "%s    %S_byte(d, ':');\n", ind, d->fn);
    }
    decode_into(d, t->map.val, fmt(d, "$.v", at, (Str){0}), deep.p, true);
    if (sieve) sb_fmt(d->b, "%s    %Sn++;\n", ind, m);
    sb_fmt(d->b, "%s    schemac__ws(d);\n", ind);
    sb_fmt(d->b, "%s}\n", ind);
    sb_fmt(d->b, "%sschemac__ws(d);\n", ind);
    sb_fmt(d->b, "%s%S_byte(d, '}');\n", ind, d->fn);
}

// --- objects -----------------------------------------------------------------

// Trusted input may still hold keys the schema admits without declaring, which
// only the whole key tells from a declared one of the same hash.
static bool admits_undeclared(const Type *t)
{
    return !t->st.closed || t->st.n_routes;
}

static bool held_from(D *d, const Type *t, int32_t from)
{
    for (int32_t j = from; j < t->st.n_routes; j++)
        if (schemac_held(d->ir, d->a, t, j)) return true;
    return false;
}

// Under validation, hold each route from `from` whose pattern the key matches
// against the member's value, as written and before decoding writes over it:
// JSON Schema applies every matching pattern, not only the one whose bag
// stores the member. Whether a declared `name` matches is known now.
static void decode_held(D *d, const Type *t, int32_t from, Str name, const char *ind)
{
    for (int32_t j = from; j < t->st.n_routes; j++) {
        Route *r = &t->st.routes[j];
        if (!schemac_held(d->ir, d->a, t, j)) continue;
        if (name.p && !rx_matches(d->a, r->pattern, name)) continue;
        if (name.p) sb_fmt(d->b, "%s{\n", ind);
        else        sb_fmt(d->b, "%sif (%S(k.p, k.n)) {\n", ind,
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

// Decode field j, once the key's hash has narrowed it to that one. Validation
// confirms the whole key and rejects duplicates using the presence mask; trusted
// input confirms the key only where an undeclared one could share the hash.
static void key_arm(D *d, Type *t, Str m, Str unknown, int32_t j,
                    const char *in, bool fresh)
{
    Field *f = &t->st.fields[j];
    bool   confirm = admits_undeclared(t);
    if (!confirm) sb_cstr(d->b, "#if SCHEMAC_VALIDATE\n");
    sb_fmt(d->b, "%sif (memcmp(k.p, \"%Q\", %d) != 0) goto %S;\n",
           in, f->json, (int)f->json.n, unknown);
    if (confirm) sb_cstr(d->b, "#if SCHEMAC_VALIDATE\n");
    sb_fmt(d->b, "%s%S_ONCE(seen, %d, %d, k.p);\n", in, d->mac, j / 64, j % 64);
    decode_held(d, t, 0, f->json, in);
    sb_cstr(d->b, "#endif\n");

    Str target = fmt(d, "$@", m, f->cname);
    if (f->nullable) {
        // Track null on required members to distinguish it from zero or empty
        // values.
        sb_fmt(d->b, "%sif (%S_is_null(d)) {\n", in, d->fn);
        sb_fmt(d->b, "%s    %Sis_null.%S = true;\n", in, m, f->cname);
        sb_fmt(d->b, "%s} else {\n", in);
        decode_into(d, f->type, target,
                    fmt(d, "$    ", str_from(in), (Str){0}).p, true);
        sb_fmt(d->b, "%s}\n", in);
    } else {
        decode_into(d, f->type, target, in, fresh);
    }

    if (!f->required && !schemac_absent_at(d->ir, f->type))
        sb_fmt(d->b, "%s%Shas.%S = true;\n", in, m, f->cname);
    sb_fmt(d->b, "%sbreak;\n", in);
}

// Narrow fields of one key length to one, a byte at a time. The last group is
// reached untested, by every key that fails the tests before it.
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
    sb_fmt(d->b, "%s%S%S.v = %S_NEW(d->perm, __typeof__(*%S%S.v), %S_count(d));\n",
           ind, m, bag, d->mac, m, bag, d->fn);
}

// schemac_key leaves input unchanged for union probing, so a key kept here is
// copied and terminated.
static void bag_put(D *d, TypeId type, Str m, Str bag, const char *ind, bool fresh)
{
    Sb b = sb_new(d->a);
    sb_fmt(&b, "%S%S.v[%S%S.n]", m, bag, m, bag);
    Str at = sb_done(&b, d->a);
    sb_fmt(d->b, "%s%S.k = %S_key_cstr(d, k);\n", ind, at, d->fn);
    decode_into(d, type, fmt(d, "$.v", at, (Str){0}), ind, fresh);
    sb_fmt(d->b, "%s%S%S.n++;\n", ind, m, bag);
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

    // Zero structs before decoding: absent members are untouched and arena memory is
    // uninitialized. An object that stores nothing has no lvalue.
    if (p.n)       sb_fmt(d->b, "%smemset(%S, 0, sizeof *%S);\n", ind, p, p);
    else if (lv.n) sb_fmt(d->b, "%smemset(&%S, 0, sizeof %S);\n", ind, lv, lv);

    // Retain open objects verbatim. schemac_keep preserves input bytes until the object
    // closes.
    if (t->st.keep_raw)
        sb_fmt(d->b, "%s%Sraw = %S_keep(d);\n", ind, m, d->fn);

    // The input's member count bounds every bag.
    for (int32_t i = 0; i < t->st.n_routes; i++) bag_new(d, m, t->st.routes[i].cname, ind);
    if (t->st.extra != NO_TYPE) bag_new(d, m, S("extra"), ind);
    if (t->st.n)
        sb_fmt(d->b, "#if SCHEMAC_VALIDATE\n%suint64_t seen[%d] = {0};\n#endif\n",
               ind, seen_words);
    Str    *dep_names   = NULL;
    int32_t n_dep_names = schemac_watched(d->a, t, &dep_names);
    if (n_dep_names)
        sb_fmt(d->b, "#if SCHEMAC_VALIDATE\n%suint64_t dep_seen = 0;\n#endif\n", ind);
    if (t->st.has_min_props || t->st.has_max_props)
        sb_fmt(d->b, "#if SCHEMAC_VALIDATE\n%suint32_t n_props = 0;\n#endif\n", ind);
    sb_fmt(d->b, "%sschemac__ws(d);\n", ind);
    // Note the object that a chooser below here reads siblings from, and put
    // the enclosing one back on the way out.
    if (d->choosers) {
        sb_fmt(d->b, "%sstruct Raw outer = d->obj;\n", ind);
        sb_fmt(d->b, "%sd->obj = %S_extent(d);\n", ind, d->fn);
    }
    sb_fmt(d->b, "%s%S_byte(d, '{');\n", ind, d->fn);
    sb_fmt(d->b, "%sschemac__ws(d);\n", ind);
    sb_fmt(d->b, "%swhile (d->p < d->end && *d->p != '}') {\n", ind);
    // With nothing to match, an object rejects or skips every key unread. It still
    // reads the key when a dependency names a member the object never declares.
    bool keyless = !t->st.n && !t->st.n_routes && t->st.extra == NO_TYPE;
    if (keyless && t->st.closed)
        sb_fmt(d->b, "#if SCHEMAC_VALIDATE\n%s    %S_FAIL(d->p, %S_ERR_UNKNOWN);\n#endif\n",
               ind, d->mac, d->screaming);
    if (keyless && !n_dep_names)
        sb_fmt(d->b, "%s    %S_key(d);\n", ind, d->fn);
    else if (keyless) // only the guarded check below reads it
        sb_fmt(d->b, "%s    [[maybe_unused]] struct Str k = %S_key(d);\n", ind, d->fn);
    else
        sb_fmt(d->b, "%s    struct Str k = %S_key(d);\n", ind, d->fn);
    if (t->st.has_min_props || t->st.has_max_props)
        sb_fmt(d->b, "#if SCHEMAC_VALIDATE\n%s    n_props++;\n#endif\n", ind);
    // An undeclared name reaches no switch arm, so watch every key for it.
    if (n_dep_names) {
        sb_cstr(d->b, "#if SCHEMAC_VALIDATE\n");
        for (int32_t i = 0; i < n_dep_names; i++)
            sb_fmt(d->b, "%s    if (k.n == %d && memcmp(k.p, \"%Q\", %d) == 0)"
                         " dep_seen |= %S;\n",
                   ind, (int)dep_names[i].n, dep_names[i], (int)dep_names[i].n,
                   hex64(d, UINT64_C(1) << i));
        sb_cstr(d->b, "#endif\n");
    }
    sb_fmt(d->b, "%s    schemac__ws(d);\n", ind);
    sb_fmt(d->b, "%s    %S_byte(d, ':');\n", ind, d->fn);

    // One switch arm per key length, where key_split narrows the fields of
    // that length to one.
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
    // Arms jump here unless they assume declared keys, which validation alone
    // then checks.
    bool guarded = t->st.n && !admits_undeclared(t);
    if (guarded) sb_cstr(d->b, "#if SCHEMAC_VALIDATE\n");
    if (t->st.n) sb_fmt(d->b, "%s    %S:\n", ind, unknown);

    // A key no field takes goes to the first pattern matching it, and failing
    // those to additionalProperties: a bag, a rejection, or a skip that omitting
    // it permits. The routes run whether or not validating.
    const char *tail = body;
    if (t->st.n_routes) {
        tail = fmt(d, "$    ", str_from(body), (Str){0}).p;
        for (int32_t i = 0; i < t->st.n_routes; i++) {
            Route *r = &t->st.routes[i];
            sb_fmt(d->b, "%s%sif (%S(k.p, k.n)) {\n", body, i ? "} else " : "",
                   schemac_matcher(d->rx, r->pattern));
            if (held_from(d, t, i + 1)) {
                sb_cstr(d->b, "#if SCHEMAC_VALIDATE\n");
                decode_held(d, t, i + 1, (Str){0}, tail);
                sb_cstr(d->b, "#endif\n");
            }
            bag_put(d, r->type, m, r->cname, tail, true);
        }
        sb_fmt(d->b, "%s} else {\n", body);
    }
    if (t->st.extra != NO_TYPE) {
        bag_put(d, t->st.extra, m, S("extra"), tail, t->st.n_routes || !t->st.n);
    } else if (t->st.closed && !keyless) {
        if (!guarded) sb_cstr(d->b, "#if SCHEMAC_VALIDATE\n");
        sb_fmt(d->b, "%s%S_FAIL(k.p, %S_ERR_UNKNOWN);\n#endif\n",
               tail, d->mac, d->screaming);
        sb_fmt(d->b, "%s%S_skip(d);\n", tail, d->fn);
    } else {
        sb_fmt(d->b, "%s%S_skip(d);\n", tail, d->fn);
    }
    if (t->st.n_routes) sb_fmt(d->b, "%s}\n", body);
    if (t->st.n) sb_fmt(d->b, "%s    }\n", ind);

    sb_fmt(d->b, "%s    schemac__ws(d);\n", ind);
    sb_fmt(d->b, "%s    if (d->p >= d->end || *d->p != ',') break;\n", ind);
    sb_fmt(d->b, "%s    d->p++;\n", ind);
    sb_fmt(d->b, "%s    schemac__ws(d);\n", ind);
    // Reject trailing commas before the closing brace.
    sb_fmt(d->b, "#if SCHEMAC_VALIDATE\n"
                 "%s    if (d->p < d->end && *d->p == '}')\n"
                 "%s        %S_FAIL(d->p, %S_ERR_SYNTAX);\n"
                 "#endif\n",
           ind, ind, d->mac, d->screaming);
    sb_fmt(d->b, "%s}\n", ind);
    sb_fmt(d->b, "%s%S_byte(d, '}');\n", ind, d->fn);

    // Check required members at object close using the presence mask.
    if (n_required) {
        uint64_t *want = New(d->a, uint64_t, seen_words);
        for (int32_t i = 0; i < t->st.n; i++)
            if (t->st.fields[i].required) want[i / 64] |= UINT64_C(1) << (i % 64);

        sb_cstr(d->b, "#if SCHEMAC_VALIDATE\n");
        sb_fmt(d->b, "%s//", ind);
        for (int32_t i = 0; i < t->st.n; i++) {
            if (!t->st.fields[i].required) continue;
            sb_ch(d->b, ' ');
            schemac_comment(d->b, t->st.fields[i].json);
        }
        sb_ch(d->b, '\n');
        for (int32_t w = 0; w < seen_words; w++) {
            if (!want[w]) continue;
            Str mask = hex64(d, want[w]);
            sb_fmt(d->b, "%sif ((seen[%d] & %S) != %S)"
                         " %S_FAIL(d->p, %S_ERR_MISSING);\n",
                   ind, w, mask, mask, d->mac, d->screaming);
        }
        sb_cstr(d->b, "#endif\n");
    }
    if (t->st.has_min_props || t->st.has_max_props) {
        Sb c = sb_new(d->a);
        if (t->st.has_min_props) sb_fmt(&c, "n_props < %l", t->st.min_props);
        if (t->st.has_max_props)
            sb_fmt(&c, "%sn_props > %l", t->st.has_min_props ? " || " : "",
                   t->st.max_props);
        sb_fmt(d->b, "#if SCHEMAC_VALIDATE\n"
                     "%sif (%S) %S_FAIL(d->p, %S_ERR_RANGE);\n"
                     "#endif\n",
               ind, sb_done(&c, d->a), d->mac, d->screaming);
    }

    // dependentRequired: one guarded block per dependency, naming it in a comment
    // the way the required check does.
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

        sb_cstr(d->b, "#if SCHEMAC_VALIDATE\n");
        sb_fmt(d->b, "%s// ", ind);
        schemac_comment(d->b, dep->on);
        sb_cstr(d->b, " needs");
        for (int32_t j = 0; j < dep->n_need; j++) {
            sb_ch(d->b, ' ');
            schemac_comment(d->b, dep->need[j]);
        }
        sb_ch(d->b, '\n');
        sb_fmt(d->b, "%sif (%S) {\n", ind, on_bit);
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
        sb_cstr(d->b, "#endif\n");
    }

    // Required names no property declares, seen only as keys went by.
    if (t->st.n_need) {
        uint64_t need = 0;
        sb_cstr(d->b, "#if SCHEMAC_VALIDATE\n");
        sb_fmt(d->b, "%s//", ind);
        for (int32_t i = 0; i < t->st.n_need; i++) {
            for (int32_t k = 0; k < n_dep_names; k++)
                if (str_eq(dep_names[k], t->st.need[i])) need |= UINT64_C(1) << k;
            sb_ch(d->b, ' ');
            schemac_comment(d->b, t->st.need[i]);
        }
        Str mask = hex64(d, need);
        sb_fmt(d->b, "\n%sif ((dep_seen & %S) != %S) %S_FAIL(d->p, %S_ERR_MISSING);\n"
                     "#endif\n",
               ind, mask, mask, d->mac, d->screaming);
    }

    if (t->st.keep_raw) sb_fmt(d->b, "%s%S_keep_end(d);\n", ind, d->fn);
    if (d->choosers) sb_fmt(d->b, "%sd->obj = outer;\n", ind);
}

// --- unions ------------------------------------------------------------------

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

static void decode_branch(D *d, TypeId id, int32_t i, Str lv, const char *ind,
                          bool fresh)
{
    Type    *t  = ir_at(d->ir, id);
    Variant *v  = &t->un.variants[i];
    Str      up = schemac_screaming(d->a, schemac_bare(d->ir, t->name));
    Str      m  = dot(d, lv);

    sb_fmt(d->b, "%s%Skind = %S%S_%S;\n", ind, m, d->tag, up,
           schemac_screaming(d->a, v->cname));
    decode_into(d, v->type, fmt(d, "$@", m, schemac_snake(d->a, v->cname)), ind,
                fresh);
}

// Rank the branches by how much of the object each one accounts for: those
// whose required keys are all present, scored by the keys they declare. The
// winner must be alone, or the evidence has not decided anything.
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

// The object branches, once the opening token has ruled out the others. Each
// branch returns, since the union's decoder ends here.
static void decode_object_branches(D *d, TypeId id, Str lv, const char *ind)
{
    Type *t    = ir_at(d->ir, id);
    Str   deep = fmt(d, "$    ", str_from(ind), (Str){0});

    if (t->un.disc == DISC_TAG) {
        // Branches alike at this level carry the tag inside a member they
        // share: read it there, then put the cursor back.
        if (t->un.nest_key.n) {
            sb_fmt(d->b, "%sstruct Str tag = {};\n%s{\n", ind, ind);
            sb_fmt(d->b, "%s    struct %SMark here = %S_mark(d);\n", ind,
                   d->ty, d->fn);
            sb_fmt(d->b, "%s    if (%S_enter(d, \"%Q\", %d))\n"
                         "%s        tag = %S_peek_tag(d, \"%Q\", %d);\n",
                   ind, d->fn, t->un.nest_key, (int)t->un.nest_key.n,
                   ind, d->fn, t->un.disc_prop, (int)t->un.disc_prop.n);
            sb_fmt(d->b, "%s    %S_release(d, here);\n%s}\n", ind, d->fn, ind);
        } else {
            sb_fmt(d->b, "%sstruct Str tag = %S_peek_tag(d, \"%Q\", %d);\n",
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
        int8_t tbyte = ir_min_byte(tags, n_tags);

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

    // DISC_KEYS and DISC_BEST: which keys are present decides the branch,
    // either outright or on the balance of evidence. A branch's required and
    // forbidden keys are disjoint, so one mask tests both.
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

// The macro a caller defines to decide a union the schema cannot.
static Str chooser_name(D *d, const Type *t)
{
    return fmt(d, "$_CHOOSE_@", d->screaming,
               schemac_screaming(d->a, schemac_bare(d->ir, t->name)));
}

// Hand the branch's bytes to the caller and decode the branch it names. The
// cursor goes back to the start of the value first, so the branch reparses it.
// A name the switch does not list falls out of it, for the caller to fail.
static void emit_chooser(D *d, TypeId id, Str lv, const char *ind, Str chooser)
{
    Type *t    = ir_at(d->ir, id);
    Str   deep = fmt(d, "$    ", str_from(ind), (Str){0});

    // Naming the helper here is also what keeps it in the header: the runtime
    // emits only what the generated code refers to.
    sb_fmt(d->b, "%s// %S(span, d) names the branch. The span is this value's\n"
                 "%s// bytes; %S_member(d, \"k\", 1) reads a sibling of it.\n",
           ind, chooser, ind, d->lower);
    sb_fmt(d->b, "%sstruct %SMark here = %S_mark(d);\n", ind, d->ty, d->fn);
    sb_fmt(d->b, "%sstruct Raw span = %S_raw(d);\n", ind, d->fn);
    // A chooser deciding from a sibling has no use for the span itself.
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

    // A ranking is evidence, not proof, so let a caller who knows the answer
    // say so outright. Where a rule proves the branch there is nothing to
    // override, and no hook is emitted.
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
        // Every branch accounts for the same keys, so nothing in the document
        // can tell them apart and only the caller knows. Without a chooser the
        // program is incomplete, and says so where it would have guessed.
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

    // Dispatch unique opening tokens directly; distinguish remaining objects by tags or
    // key masks.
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

// --- dispatch ----------------------------------------------------------------

// Hold each assertion against the value while its span is still as the document
// wrote it, before decoding unescapes over it.
static void decode_asserts(D *d, TypeId id, const char *ind)
{
    Type *t = ir_at(d->ir, id);
    sb_fmt(d->b, "#if SCHEMAC_VALIDATE\n%s{\n", ind);
    sb_fmt(d->b, "%s    struct %SMark here = %S_mark(d);\n", ind, d->ty, d->fn);
    sb_fmt(d->b, "%s    struct Raw span = %S_raw(d);\n", ind, d->fn);
    sb_fmt(d->b, "%s    %S_release(d, here);\n", ind, d->fn);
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
    sb_fmt(d->b, "%s}\n#endif\n", ind);
}

// The statements that decode one value of this type, whatever its name.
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

// Whether decode_body declares locals in the block it is emitted into.
static bool has_locals(const D *d, const Type *t)
{
    switch (t->kind) {
    case T_ENUM: case T_ARRAY: case T_MAP: case T_TUPLE: case T_UNION:
        return true;
    case T_STRUCT:
        return t->st.n || d->choosers;
    default:
        return narrow(t);
    }
}

// A value with no storage: validation checks it is the one the schema allows,
// and trusted input skips it.
static void decode_pinned(D *d, TypeId id, const char *ind, bool fresh)
{
    Type *t = ir_at(d->ir, id);
    if (t->n_asserts) decode_asserts(d, id, ind);
    if (t->kind == T_NULL) {
        decode_scalar(d, id, (Str){0}, ind);
        return;
    }
    bool        block = !fresh && t->kind != T_INT && t->kind != T_NUM &&
                        has_locals(d, t);
    const char *in    = block ? fmt(d, "$    ", str_from(ind), (Str){0}).p : ind;
    sb_cstr(d->b, "#if SCHEMAC_VALIDATE\n");
    if (block) sb_fmt(d->b, "%s{\n", ind);
    switch (t->kind) {
    case T_ENUM: {
        Str v = t->en.values[0];
        sb_fmt(d->b, "%sstruct Str s = %S_str(d);\n", in, d->fn);
        sb_fmt(d->b, "%sif (s.n != %d || memcmp(s.p, \"%Q\", %d) != 0)\n"
                     "%s    %S_FAIL(s.p, %S_ERR_ENUM);\n",
               in, (int)v.n, v, (int)v.n, in, d->mac, d->screaming);
        break;
    }
    case T_INT:
    case T_NUM: {
        bool is_u = t->num.repr == NUM_U32 || t->num.repr == NUM_U64;
        sb_fmt(d->b, "%sif (%S_%s(d) != %f) %S_FAIL(d->p, %S_ERR_RANGE);\n", in,
               d->fn, t->kind == T_NUM ? "f64" : is_u ? "u64" : "i64",
               t->num.n_allowed ? t->num.allowed[0] : t->num.min, d->mac, d->screaming);
        break;
    }
    case T_BOOL:
        sb_fmt(d->b, "%sif (%S_bool(d) != %s) %S_FAIL(d->p, %S_ERR_ENUM);\n", in, d->fn,
               t->boo.only ? "true" : "false", d->mac, d->screaming);
        break;
    case T_RAW: {
        Str v = t->raw.allowed[0];
        sb_fmt(d->b, "%s{\n%s    struct Raw r = %S_raw(d);\n"
                     "%s    if (!%S_json_eq(r.p, r.n, \"%Q\", %d))"
                     " %S_FAIL(r.p, %S_ERR_ENUM);\n%s}\n",
               in, in, d->fn, in, d->fn, v, (int)v.n, d->mac, d->screaming, in);
        break;
    }
    case T_STRUCT:
        decode_struct_body(d, id, (Str){0}, in);
        break;
    default:
        die("no pinned decoder for %.*s", (int)t->path.n, t->path.p);
    }
    if (block) sb_fmt(d->b, "%s}\n", ind);
    sb_fmt(d->b, "#else\n%s%S_skip(d);\n#endif\n", ind, d->fn);
}

// Decode into lv. A fresh position may take the body's locals; any other gets a
// block for them, so they neither collide nor are jumped over by a case label.
static void decode_into(D *d, TypeId id, Str lv, const char *ind, bool fresh)
{
    Type *t = ir_at(d->ir, id);
    if (!ir_stores(d->ir, id)) {
        decode_pinned(d, id, ind, fresh);
        return;
    }

    // Allocate cycle-closing pointer members before decoding.
    if (schemac_indirect(d->ir, id)) {
        sb_fmt(d->b, "%s%S = %S_NEW(d->perm, struct %S, 1);\n", ind, lv, d->mac,
               t->name);
        lv = fmt(d, "(*$)", lv, (Str){0});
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

// --- order -------------------------------------------------------------------

enum { UNSEEN, OPEN, DONE };

typedef struct {
    CodecOrder o;
    uint8_t   *st;
    bool      *called; // by a codec other than an undecided union's
} Walk;

static void order_visit(Ir *ir, TypeId id, Walk *w);

// Follows a call from the codec for `from` to the one for `to`, or through an
// inlined type to the calls it makes.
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

CodecOrder schemac_codec_order(Ir *ir, Arena *a)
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

// --- entry -------------------------------------------------------------------

void emit_decoders(Ir *ir, Arena *a, Sb *b, Patterns rx)
{
    Names nm = schemac_names(ir, a);
    D     d  = {
        .ir = ir, .a = a, .b = b, .rx = rx, .tag = nm.tag,
        .screaming = nm.screaming, .fn = nm.fn, .mac = nm.mac, .ty = nm.ty,
        .lower = nm.lower,
    };

    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        const Type *t = &ir->types[id];
        if (t->kind == T_UNION &&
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
        decode_body(&d, id, S("(*out)"), "    ");
        sb_cstr(b, "}\n\n");
    }

    // Emit one public entry per definition; report failures through the hook.
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (!t->is_def || !schemac_has_fn(t)) continue;
        sb_fmt(b, "void %S(char *buf, size_t n, struct Arena *perm, "
                  "struct Arena *scratch, struct %S *out)\n{\n",
               schemac_entry(ir, a, "decode", t->name), t->name);
        sb_cstr(b, "    struct Schemac__Dec d;\n"
                   "    schemac__dec_init(&d, buf, n, perm, scratch);\n");
        sb_fmt(b, "    %S(&d, out);\n    %S_dec_finish(&d);\n}\n\n",
               dec_fn(&d, id), d.fn);
    }
}
