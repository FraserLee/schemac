// How each union's branches are told apart, and how each object's keys are
// matched.
//
// Objects are read closed-world here: a key the schema does not mention is
// assumed not to appear. That is used only to choose between branches, never
// to reject input, since omitting additionalProperties is the norm rather
// than a statement.
#include "ir.h"

#include <string.h>

// --- minimum differentiation -------------------------------------------------

int8_t ir_min_byte(const Str *values, int32_t n)
{
    if (n < 2) return -1;

    ptrdiff_t shortest = values[0].n;
    bool      len_ok   = true;
    for (int32_t i = 0; i < n; i++) {
        if (values[i].n < shortest) shortest = values[i].n;
        for (int32_t j = i + 1; j < n; j++)
            if (values[i].n == values[j].n) len_ok = false;
    }
    if (len_ok) return -1;

    for (ptrdiff_t k = 0; k < shortest; k++) {
        bool ok = true;
        for (int32_t i = 0; i < n && ok; i++)
            for (int32_t j = i + 1; j < n && ok; j++)
                if (values[i].n == values[j].n &&
                    values[i].p[k] == values[j].p[k])
                    ok = false;
        if (ok) return (int8_t)k;
    }
    return -2;
}

// --- key dispatch ------------------------------------------------------------

// Real schemas separate their keys by length, or by length and one byte, so
// dispatch is two compares and no hash.
static void plan_keys(Ir *ir, Type *t)
{
    Str *names = New(ir->a, Str, t->st.n);
    for (int32_t i = 0; i < t->st.n; i++) names[i] = t->st.fields[i].json;
    t->st.key_byte = ir_min_byte(names, t->st.n);
}

// --- union dispatch ----------------------------------------------------------

// Which JSON tokens a type's value can begin with.
enum {
    TOK_OBJ = 1 << 0, TOK_ARR = 1 << 1, TOK_STR = 1 << 2,
    TOK_NUM = 1 << 3, TOK_BOOL = 1 << 4, TOK_NULL = 1 << 5,
    TOK_ANY = TOK_OBJ | TOK_ARR | TOK_STR | TOK_NUM | TOK_BOOL | TOK_NULL,
};

static unsigned tokens_of(Ir *ir, TypeId id, int depth)
{
    if (depth > 16) return TOK_ANY;
    Type *t = ir_at(ir, id);
    switch (t->kind) {
    case T_STRUCT: case T_MAP:                return TOK_OBJ;
    case T_ARRAY:  case T_TUPLE:              return TOK_ARR;
    case T_STR:    case T_BYTES: case T_ENUM: return TOK_STR;
    case T_INT:    case T_NUM:                return TOK_NUM;
    case T_BOOL:                              return TOK_BOOL;
    case T_NULL:                              return TOK_NULL;
    case T_RAW:                               return TOK_ANY;
    case T_UNION: {
        unsigned all = 0;
        for (int32_t i = 0; i < t->un.n; i++)
            all |= tokens_of(ir, t->un.variants[i].type, depth + 1);
        return all;
    }
    }
    return TOK_ANY;
}

static bool declares(Ir *ir, TypeId id, Str key)
{
    Type *t = ir_at(ir, id);
    if (t->kind != T_STRUCT) return false;
    for (int32_t i = 0; i < t->st.n; i++)
        if (str_eq(t->st.fields[i].json, key)) return true;
    return false;
}

// A const-valued property lowers to a one-member enum, which is what makes a
// tag recognisable here.
static Str const_value(Ir *ir, TypeId id, Str key)
{
    Type *t = ir_at(ir, id);
    if (t->kind != T_STRUCT) return (Str){0};
    for (int32_t i = 0; i < t->st.n; i++) {
        if (!str_eq(t->st.fields[i].json, key)) continue;
        Type *f = ir_at(ir, t->st.fields[i].type);
        return (f->kind == T_ENUM && f->en.n == 1) ? f->en.values[0]
                                                   : (Str){0};
    }
    return (Str){0};
}

// Every branch in `group` carries a distinct constant at `key`.
static bool tag_separates(Ir *ir, Type *u, const int32_t *group, int32_t n,
                          Str key)
{
    const Variant *vs = u->un.variants;
    for (int32_t i = 0; i < n; i++) {
        Str vi = const_value(ir, vs[group[i]].type, key);
        if (vi.n == 0) return false;
        for (int32_t j = i + 1; j < n; j++)
            if (str_eq(vi, const_value(ir, vs[group[j]].type, key)))
                return false;
    }
    return true;
}

// Each branch is the keys it must have and the keys it cannot; two branches
// are separable when no document satisfies both. One distinguishing key
// cannot express "a request without an id", a pair of masks can, and the
// test is an AND in each direction.
static bool keys_separate(Ir *ir, Type *u, const int32_t *group, int32_t n)
{
    Str    *keys   = New(ir->a, Str, 64);
    int32_t n_keys = 0;
    for (int32_t g = 0; g < n; g++) {
        Type *b = ir_at(ir, u->un.variants[group[g]].type);
        for (int32_t f = 0; f < b->st.n; f++) {
            bool seen = false;
            for (int32_t k = 0; k < n_keys; k++)
                if (str_eq(keys[k], b->st.fields[f].json)) seen = true;
            if (seen) continue;
            if (n_keys == 64) return false;
            keys[n_keys++] = b->st.fields[f].json;
        }
    }

    for (int32_t g = 0; g < n; g++) {
        Variant *v = &u->un.variants[group[g]];
        v->need = v->deny = 0;
        for (int32_t k = 0; k < n_keys; k++) {
            if (!declares(ir, v->type, keys[k])) {
                v->deny |= 1ull << k;
                continue;
            }
            Type *b = ir_at(ir, v->type);
            for (int32_t f = 0; f < b->st.n; f++) {
                Field *fd = &b->st.fields[f];
                if (str_eq(fd->json, keys[k]) && fd->required)
                    v->need |= 1ull << k;
            }
        }
    }

    for (int32_t i = 0; i < n; i++)
        for (int32_t j = i + 1; j < n; j++) {
            Variant *a = &u->un.variants[group[i]];
            Variant *b = &u->un.variants[group[j]];
            if (!(a->need & b->deny) && !(b->need & a->deny)) return false;
        }

    u->un.keys   = keys;
    u->un.n_keys = n_keys;
    return true;
}

static void plan_union(Ir *ir, Type *u)
{
    for (int32_t i = 0; i < u->un.n; i++)
        u->un.variants[i].tokens = tokens_of(ir, u->un.variants[i].type, 0);

    if (u->un.disc_prop.n) {
        for (int32_t i = 0; i < u->un.n; i++)
            if (u->un.variants[i].disc_value.n == 0)
                u->un.variants[i].disc_value =
                    const_value(ir, u->un.variants[i].type, u->un.disc_prop);
        u->un.disc = DISC_TAG;
        return;
    }

    // The decoder must look at the opening token anyway, so branches that it
    // already separates need no further evidence. What is left is the group
    // that all arrive as objects.
    unsigned seen = 0;
    bool     disjoint = true;
    for (int32_t i = 0; i < u->un.n; i++) {
        if (u->un.variants[i].tokens & seen) disjoint = false;
        seen |= u->un.variants[i].tokens;
    }
    if (disjoint) { u->un.disc = DISC_TOKEN; return; }

    int32_t *objs = New(ir->a, int32_t, u->un.n);
    int32_t  n_objs = 0;
    unsigned others = 0;
    bool     others_clash = false;
    for (int32_t i = 0; i < u->un.n; i++) {
        unsigned tk = u->un.variants[i].tokens;
        if (tk == TOK_OBJ &&
            ir_at(ir, u->un.variants[i].type)->kind == T_STRUCT) {
            objs[n_objs++] = i;
        } else {
            if (tk & (others | TOK_OBJ)) others_clash = true;
            others |= tk;
        }
    }
    if (others_clash || n_objs < 2) { u->un.disc = DISC_NONE; return; }

    Type *first = ir_at(ir, u->un.variants[objs[0]].type);
    for (int32_t f = 0; f < first->st.n; f++) {
        Str key = first->st.fields[f].json;
        if (!tag_separates(ir, u, objs, n_objs, key)) continue;
        u->un.disc_prop = key;
        for (int32_t i = 0; i < n_objs; i++)
            u->un.variants[objs[i]].disc_value =
                const_value(ir, u->un.variants[objs[i]].type, key);
        u->un.disc = DISC_TAG;
        return;
    }
    if (keys_separate(ir, u, objs, n_objs)) { u->un.disc = DISC_KEYS; return; }

    u->un.disc = DISC_NONE;
}

void ir_plan_dispatch(Ir *ir)
{
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (t->kind == T_STRUCT)     plan_keys(ir, t);
        else if (t->kind == T_UNION) plan_union(ir, t);
    }
}
