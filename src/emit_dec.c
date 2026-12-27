// Emit one decoder per named type; decode unnamed types inline.
#include "emit.h"
#include "rx.h"

#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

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

Str schemac_fill(Arena *a, const char *f, Str x, Str y)
{
    Sb b = sb_new(a);
    for (const char *p = f; *p; p++) {
        if (*p == '$')      sb_str(&b, x);
        else if (*p == '@') sb_str(&b, y);
        else                sb_ch(&b, *p);
    }
    return sb_done(&b, a);
}

Str schemac_dot(Arena *a, Str lv)
{
    Str p = schemac_deref(lv);
    return p.n ? schemac_fill(a, "$->", p, (Str){0}) : schemac_fill(a, "$.", lv, (Str){0});
}

Str schemac_loop_index(Arena *a, int32_t loops)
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

// --- scalars -----------------------------------------------------------------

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

// --- containers --------------------------------------------------------------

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
        sb_fmt(d->b, "%s%Sv = %S_NEW(d->perm, ", ind, m, d->mac);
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
        sb_fmt(d->b, "%s%Srest.v = %S_NEW(d->perm, __typeof__(*%Srest.v), %Srest.n);\n",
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
        sb_fmt(d->b, "%s%Sv = %S_NEW(d->perm, __typeof__(*%Sv), n);\n",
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

// --- objects -----------------------------------------------------------------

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
    sb_fmt(d->b, "%s%S%S.v = %S_NEW(d->perm, __typeof__(*%S%S.v), %S_count(d));\n",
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

// --- dispatch ----------------------------------------------------------------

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
        sb_fmt(d->b, "%s%S = %S_NEW(d->perm, struct %S, 1);\n", ind, lv, d->mac,
               ir_at(d->ir, id)->name);
        lv = fmt(d, "(*$)", lv, (Str){0});
    }
    decode_into(d, id, lv, ind, fresh);
}

// --- order -------------------------------------------------------------------

enum { UNSEEN, OPEN, DONE };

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
        sb_fmt(b, "void %S(char *buf, size_t n, struct Arena *perm, "
                  "struct Arena *scratch, struct %S *out)\n{\n",
               schemac_entry(ir, a, "decode", t->name), t->name);
        sb_cstr(b, "    struct Schemac__Dec d = schemac__dec(buf, n, perm, scratch);\n");
        sb_fmt(b, "    %S(&d, out);\n    %S_dec_finish(&d);\n}\n\n",
               dec_fn(&d, id), d.fn);
    }
}
