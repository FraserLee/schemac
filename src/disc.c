// Plan union and object-key dispatch. Assume undeclared keys absent only for branch
// selection, never for input rejection.
#include "ir.h"

#include <assert.h>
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

// The offset whose byte sorts same-length keys into the most groups, the
// largest group smallest on a tie. Splitting each group again until one key is
// left hashes the declared keys perfectly.
int32_t ir_split_byte(const Str *keys, int32_t n)
{
    int32_t best = -1, best_groups = 1, best_big = n;
    for (ptrdiff_t at = 0; at < keys[0].n; at++) {
        int32_t count[256] = {0}, groups = 0, big = 0;
        for (int32_t i = 0; i < n; i++) {
            int32_t c = ++count[(uint8_t)keys[i].p[at]];
            groups += c == 1;
            if (c > big) big = c;
        }
        if (groups > best_groups || (groups == best_groups && big < best_big)) {
            best        = (int32_t)at;
            best_groups = groups;
            best_big    = big;
        }
    }
    assert(best >= 0); // distinct keys differ somewhere
    return best;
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

// Recognize tags as the enums lowered from const and enum properties. A const
// gives one value, an enum several; either way the branch is selected by any of
// them. The property must be required, or its absence decides nothing.
static Str *const_values(Ir *ir, TypeId id, Str key, int32_t *n)
{
    *n = 0;
    Type *t = ir_at(ir, id);
    if (t->kind != T_STRUCT) return NULL;
    for (int32_t i = 0; i < t->st.n; i++) {
        if (!str_eq(t->st.fields[i].json, key)) continue;
        if (!t->st.fields[i].required) return NULL;
        Type *f = ir_at(ir, t->st.fields[i].type);
        if (f->kind != T_ENUM) return NULL;
        *n = f->en.n;
        return f->en.values;
    }
    return NULL;
}

// Every branch in `group` carries values at `key` that no sibling shares.
static bool tag_separates(Ir *ir, Type *u, const int32_t *group, int32_t n,
                          Str key)
{
    const Variant *vs = u->un.variants;
    for (int32_t i = 0; i < n; i++) {
        int32_t ni;
        Str    *vi = const_values(ir, vs[group[i]].type, key, &ni);
        if (ni == 0) return false;
        for (int32_t j = i + 1; j < n; j++) {
            int32_t nj;
            Str    *vj = const_values(ir, vs[group[j]].type, key, &nj);
            for (int32_t a = 0; a < ni; a++)
                for (int32_t b = 0; b < nj; b++)
                    if (str_eq(vi[a], vj[b])) return false;
        }
    }
    return true;
}

// Represent each branch's required and undeclared keys as masks over the
// branches' combined key universe. False when that universe exceeds 64 keys.
static bool key_masks(Ir *ir, Type *u, const int32_t *group, int32_t n)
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

    u->un.keys   = keys;
    u->un.n_keys = n_keys;
    return true;
}

// Branches are separable when no object satisfies two of them: one requires a
// key the other does not declare.
static bool keys_separate(Ir *ir, Type *u, const int32_t *group, int32_t n)
{
    if (!key_masks(ir, u, group, n)) return false;

    for (int32_t i = 0; i < n; i++)
        for (int32_t j = i + 1; j < n; j++) {
            Variant *a = &u->un.variants[group[i]];
            Variant *b = &u->un.variants[group[j]];
            if (!(a->need & b->deny) && !(b->need & a->deny)) return false;
        }
    return true;
}

// Open branches deny nothing, so nothing above proves one. Rank them instead:
// the branch declaring most of the keys present wins. Branches that declare
// exactly the same keys tie whatever arrives, but they only make the inputs
// that reach that tie undecidable, not every input, so one such pair is no
// reason to give up on the rest. Give up only when they all match, which would
// make every ranking a dead heat.
static bool best_separates(Type *u, const int32_t *group, int32_t n)
{
    if (u->un.n_keys == 0) return false;
    for (int32_t i = 0; i < n; i++)
        for (int32_t j = i + 1; j < n; j++) {
            Variant *a = &u->un.variants[group[i]];
            Variant *b = &u->un.variants[group[j]];
            if (a->need != b->need || a->deny != b->deny) return true;
        }
    return false;
}

// The type of a required object member, or NO_TYPE. An optional member decides
// nothing, since its absence leaves every branch standing.
static TypeId member_type(Ir *ir, TypeId id, Str key)
{
    Type *t = ir_at(ir, id);
    if (t->kind != T_STRUCT) return NO_TYPE;
    for (int32_t i = 0; i < t->st.n; i++)
        if (str_eq(t->st.fields[i].json, key))
            return t->st.fields[i].required ? t->st.fields[i].type : NO_TYPE;
    return NO_TYPE;
}

// Branches alike at this level may still differ inside a member they share.
// Run the same tag and key rules over a shadow union of the member types, and
// on success record the member to read them through.
static bool plan_nested(Ir *ir, Type *u, const int32_t *group, int32_t n,
                        Str key)
{
    Type shadow = {.kind = T_UNION};
    shadow.un.variants = New(ir->a, Variant, n);
    shadow.un.n        = n;
    for (int32_t i = 0; i < n; i++) {
        TypeId mt = member_type(ir, u->un.variants[group[i]].type, key);
        if (mt == NO_TYPE || ir_at(ir, mt)->kind != T_STRUCT) return false;
        shadow.un.variants[i] = (Variant){.type = mt, .tokens = TOK_OBJ};
    }

    int32_t *all = New(ir->a, int32_t, n);
    for (int32_t i = 0; i < n; i++) all[i] = i;

    Type *first = ir_at(ir, shadow.un.variants[0].type);
    for (int32_t f = 0; f < first->st.n; f++) {
        Str inner = first->st.fields[f].json;
        if (!tag_separates(ir, &shadow, all, n, inner)) continue;
        for (int32_t i = 0; i < n; i++) {
            Variant *v = &u->un.variants[group[i]];
            v->disc_values =
                const_values(ir, shadow.un.variants[i].type, inner, &v->n_disc);
        }
        u->un.disc_prop = inner;
        u->un.nest_key  = key;
        u->un.disc      = DISC_TAG;
        return true;
    }

    if (keys_separate(ir, &shadow, all, n)) {
        for (int32_t i = 0; i < n; i++) {
            u->un.variants[group[i]].need = shadow.un.variants[i].need;
            u->un.variants[group[i]].deny = shadow.un.variants[i].deny;
        }
        u->un.keys     = shadow.un.keys;
        u->un.n_keys   = shadow.un.n_keys;
        u->un.nest_key = key;
        u->un.disc     = DISC_KEYS;
        return true;
    }
    return false;
}

static void plan_union(Ir *ir, Type *u)
{
    for (int32_t i = 0; i < u->un.n; i++)
        u->un.variants[i].tokens = tokens_of(ir, u->un.variants[i].type, 0);

    if (u->un.disc_prop.n) {
        for (int32_t i = 0; i < u->un.n; i++) {
            Variant *v = &u->un.variants[i];
            if (v->n_disc == 0)
                v->disc_values =
                    const_values(ir, v->type, u->un.disc_prop, &v->n_disc);
        }
        u->un.disc = DISC_TAG;
        return;
    }

    // Opening tokens distinguish scalar branches; remaining object branches need
    // further dispatch.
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
        for (int32_t i = 0; i < n_objs; i++) {
            Variant *v = &u->un.variants[objs[i]];
            v->disc_values = const_values(ir, v->type, key, &v->n_disc);
        }
        u->un.disc = DISC_TAG;
        return;
    }
    if (keys_separate(ir, u, objs, n_objs)) { u->un.disc = DISC_KEYS; return; }

    // Alike at this level: look through each member they all require.
    for (int32_t f = 0; f < first->st.n; f++)
        if (plan_nested(ir, u, objs, n_objs, first->st.fields[f].json)) return;

    // keys_separate left the masks behind; rank the branches with them.
    if (best_separates(u, objs, n_objs)) { u->un.disc = DISC_BEST; return; }

    u->un.disc = DISC_NONE;
}

void ir_plan_dispatch(Ir *ir)
{
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (t->kind == T_UNION) plan_union(ir, t);
    }
}
