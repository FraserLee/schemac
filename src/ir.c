#include "ir.h"

#include "diag.h"

#include <string.h>

// Hoist larger or frequently reused shapes; keep small, infrequent shapes inline.
enum {
    HOIST_MIN_FIELDS = 3, // shared structs this big get a name
    HOIST_USES_ALWAYS = 4, // ...or any shape used this often
};

// --- table -------------------------------------------------------------------

typedef struct DedupSlot {
    uint64_t hash;
    Str      canonical;
    TypeId   id;
} DedupSlot;

// Fixed-capacity type table within the arena reservation.
enum { IR_CAP = 1 << 15, IR_SLOTS = IR_CAP * 4 }; // load factor well under half

Ir ir_new(Arena *a, Str prefix, Str module)
{
    return (Ir){
        .a      = a,
        .prefix = prefix,
        .module = module,
        .types  = New(a, Type, IR_CAP),
        .slots  = New(a, DedupSlot, IR_SLOTS),
        .n      = 1, // index 0 is NO_TYPE
    };
}

TypeId ir_add(Ir *ir, TypeKind kind)
{
    if (ir->n >= IR_CAP) die("type table full (%d); schema far larger than expected", IR_CAP);
    TypeId id = (TypeId)ir->n++;
    ir->types[id] = (Type){.kind = kind};
    return id;
}

Type *ir_at(Ir *ir, TypeId id)
{
    if (id == NO_TYPE || (int32_t)id >= ir->n) die("bad TypeId %u", id);
    return &ir->types[id];
}

// --- dedup -------------------------------------------------------------------

static int32_t slot_of(Ir *ir, Str canonical, uint64_t h)
{
    int32_t mask = IR_SLOTS - 1;
    int32_t i    = (int32_t)(h & (uint64_t)mask);
    while (1) {
        DedupSlot *s = &ir->slots[i];
        if (s->id == NO_TYPE) return i; // empty
        if (s->hash == h && str_eq(s->canonical, canonical)) return i;
        i = (i + 1) & mask;
    }
}

TypeId ir_lookup(Ir *ir, Str canonical)
{
    return ir->slots[slot_of(ir, canonical, str_hash(canonical))].id;
}

void ir_intern(Ir *ir, Str canonical, TypeId id)
{
    uint64_t   h = str_hash(canonical);
    DedupSlot *s = &ir->slots[slot_of(ir, canonical, h)];
    if (s->id != NO_TYPE) return; // first wins
    *s = (DedupSlot){h, canonical, id};
}

void ir_add_alias(Ir *ir, TypeId id, Str name, const char *at)
{
    Type *t = ir_at(ir, id);
    for (int32_t i = 0; i < t->n_aliases; i++)
        if (str_eq(t->aliases[i].name, name)) return;
    // Copy small alias arrays on append instead of tracking capacity.
    Alias *grown = New(ir->a, Alias, t->n_aliases + 1);
    for (int32_t i = 0; i < t->n_aliases; i++) grown[i] = t->aliases[i];
    grown[t->n_aliases] = (Alias){name, at};
    t->aliases = grown;
    t->n_aliases++;
}

// --- graph -------------------------------------------------------------------

static int32_t child_count(Ir *ir, TypeId id)
{
    Type *t = ir_at(ir, id);
    switch (t->kind) {
    case T_STRUCT: return t->st.n + t->st.n_routes + (t->st.extra != NO_TYPE);
    case T_TUPLE:  return t->tup.n + (t->tup.rest != NO_TYPE ? 1 : 0);
    case T_UNION:  return t->un.n;
    case T_ARRAY:  return 1;
    case T_MAP:    return 1;
    default:       return 0;
    }
}

static TypeId child_at(Ir *ir, TypeId id, int32_t i)
{
    Type *t = ir_at(ir, id);
    switch (t->kind) {
    case T_STRUCT:
        if (i < t->st.n) return t->st.fields[i].discard ? NO_TYPE : t->st.fields[i].type;
        i -= t->st.n;
        return i < t->st.n_routes ? t->st.routes[i].type : t->st.extra;
    case T_TUPLE:  return i < t->tup.n ? t->tup.fields[i].type : t->tup.rest;
    case T_UNION:  return t->un.variants[i].type;
    case T_ARRAY:  return t->arr.elem;
    case T_MAP:    return t->map.val;
    default:       die("type %u has no children", id);
    }
}

// Whether a pointer already separates child i.
static bool child_is_apart(Ir *ir, TypeId id, int32_t i)
{
    Type *t = ir_at(ir, id);
    switch (t->kind) {
    case T_STRUCT: return i >= t->st.n || t->st.fields[i].boxed;
    case T_TUPLE:  return i == t->tup.n;
    case T_UNION:  return t->un.variants[i].boxed;
    default:       return !t->cap || t->boxed;
    }
}

// Number cycles from 1 in of[]. By value, ignore children behind pointers.
// Iterative Tarjan traversal avoids stack exhaustion on untrusted schemas.
static void find_cycles(Ir *ir, bool by_value, int32_t *of)
{
    Arena scratch = *ir->a;

    int32_t *index   = New(&scratch, int32_t, ir->n);
    int32_t *lowlink = New(&scratch, int32_t, ir->n);
    bool    *on_stk  = New(&scratch, bool,    ir->n);
    TypeId  *stk     = New(&scratch, TypeId,  ir->n);
    TypeId  *call    = New(&scratch, TypeId,  ir->n + 1);
    int32_t *cursor  = New(&scratch, int32_t, ir->n + 1);

    for (int32_t i = 0; i < ir->n; i++) index[i] = -1;

    int32_t next = 0, sp = 0, n_cycles = 0;

    for (TypeId root = 1; root < (TypeId)ir->n; root++) {
        if (index[root] != -1) continue;

        int32_t depth = 0;
        call[depth]   = root;
        cursor[depth] = 0;
        index[root]   = lowlink[root] = next++;
        stk[sp++]     = root;
        on_stk[root]  = true;

        while (depth >= 0) {
            TypeId v = call[depth];

            if (cursor[depth] < child_count(ir, v)) {
                int32_t i = cursor[depth]++;
                TypeId  w = child_at(ir, v, i);
                if (w == NO_TYPE || (by_value && child_is_apart(ir, v, i))) continue;
                if (index[w] == -1) {
                    index[w] = lowlink[w] = next++;
                    stk[sp++] = w;
                    on_stk[w] = true;
                    call[++depth]  = w;
                    cursor[depth]  = 0;
                } else if (on_stk[w]) {
                    if (index[w] < lowlink[v]) lowlink[v] = index[w];
                }
                continue;
            }

            // v is finished: close its component, then fold into its parent.
            if (lowlink[v] == index[v]) {
                int32_t members = 0, base = sp;
                do { base--; members++; } while (stk[base] != v);
                // Multiple members or a self-edge make a component cyclic.
                bool cyclic = members > 1;
                if (!cyclic) {
                    for (int32_t i = 0; i < child_count(ir, v); i++)
                        if (child_at(ir, v, i) == v &&
                            !(by_value && child_is_apart(ir, v, i))) cyclic = true;
                }
                n_cycles += cyclic;
                for (int32_t i = base; i < sp; i++) {
                    on_stk[stk[i]] = false;
                    if (cyclic) of[stk[i]] = n_cycles;
                }
                sp = base;
            }
            depth--;
            if (depth >= 0) {
                TypeId parent = call[depth];
                if (lowlink[v] < lowlink[parent]) lowlink[parent] = lowlink[v];
            }
        }
    }
}

void ir_mark_cycles(Ir *ir)
{
    int32_t *any   = New(ir->a, int32_t, ir->n);
    int32_t *value = New(ir->a, int32_t, ir->n);
    find_cycles(ir, false, any);

    // Inline containers in a cycle point to their elements, structs first.
    find_cycles(ir, true, value);
    for (int pass = 0; pass < 2; pass++) {
        for (TypeId id = 1; id < (TypeId)ir->n; id++) {
            Type *t = &ir->types[id];
            if (!t->cap || !value[id]) continue;
            TypeId elem = child_at(ir, id, 0);
            t->boxed = value[elem] == value[id] && (pass || !ir->types[elem].cap);
        }
        memset(value, 0, (size_t)ir->n * sizeof *value);
        find_cycles(ir, true, value);
    }

    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        t->in_cycle = any[id];
        if (!value[id]) continue;
        switch (t->kind) {
        case T_STRUCT:
            for (int32_t i = 0; i < t->st.n; i++)
                t->st.fields[i].boxed |= value[t->st.fields[i].type] == value[id];
            break;
        case T_TUPLE:
            for (int32_t i = 0; i < t->tup.n; i++)
                t->tup.fields[i].boxed = value[t->tup.fields[i].type] == value[id];
            break;
        case T_UNION:
            for (int32_t i = 0; i < t->un.n; i++)
                t->un.variants[i].boxed |= value[t->un.variants[i].type] == value[id];
            break;
        default:
            break;
        }
    }
}

bool ir_stores(Ir *ir, TypeId id)
{
    Type *t = ir_at(ir, id);
    switch (t->kind) {
    case T_NULL: return false;
    case T_ENUM: return t->en.n > 1;
    case T_BOOL: return !t->boo.has_only;
    case T_RAW:  return t->raw.n_allowed != 1;
    case T_INT:
    case T_NUM:
        return t->num.n_allowed != 1 &&
               (!t->num.has_min || !t->num.has_max ||
                (t->kind == T_INT ? t->num.lo != t->num.hi : t->num.min != t->num.max));
    case T_STRUCT:
        if (t->in_cycle || t->st.n_routes || t->st.extra != NO_TYPE || t->st.keep_raw)
            return true;
        for (int32_t i = 0; i < t->st.n; i++) {
            Field *f = &t->st.fields[i];
            if (f->discard) continue;
            if ((!f->required && !f->apply_default) || f->nullable ||
                ir_stores(ir, f->type)) return true;
        }
        return false;
    case T_TUPLE:
        if (t->in_cycle || t->tup.rest != NO_TYPE || t->tup.min_items < t->tup.n)
            return true;
        for (int32_t i = 0; i < t->tup.n; i++)
            if (ir_stores(ir, t->tup.fields[i].type)) return true;
        return false;
    default:     return true;
    }
}

// --- naming ------------------------------------------------------------------

static const char *kind_name(TypeKind k)
{
    switch (k) {
    case T_BOOL:   return "boolean";
    case T_INT:    return "integer";
    case T_NUM:    return "number";
    case T_STR:    return "string";
    case T_BYTES:  return "bytes";
    case T_NULL:   return "null";
    case T_RAW:    return "raw";
    case T_ENUM:   return "enum";
    case T_ARRAY:  return "array";
    case T_TUPLE:  return "tuple";
    case T_MAP:    return "map";
    case T_STRUCT: return "struct";
    case T_UNION:  return "union";
    }
    return "?";
}

// Follow storage edges only.
static void lay_out(Ir *ir, TypeId id, bool *seen)
{
    if (id == NO_TYPE || seen[id]) return;
    seen[id] = true;
    Type *t = &ir->types[id];
    switch (t->kind) {
    case T_STRUCT:
        for (int32_t i = 0; i < t->st.n; i++)
            if (!t->st.fields[i].discard) lay_out(ir, t->st.fields[i].type, seen);
        for (int32_t i = 0; i < t->st.n_routes; i++) lay_out(ir, t->st.routes[i].type, seen);
        lay_out(ir, t->st.extra, seen);
        return;
    case T_TUPLE:
        for (int32_t i = 0; i < t->tup.n; i++) lay_out(ir, t->tup.fields[i].type, seen);
        lay_out(ir, t->tup.rest, seen);
        return;
    case T_UNION:
        for (int32_t i = 0; i < t->un.n; i++) lay_out(ir, t->un.variants[i].type, seen);
        return;
    case T_ARRAY: lay_out(ir, t->arr.elem, seen); return;
    case T_MAP:   lay_out(ir, t->map.val, seen);  return;
    default:      return;
    }
}

static bool name_is_fixed(const Type *t) { return t->is_def || t->is_named; }

static bool wants_name(const Type *t, bool laid_out)
{
    if (t->is_def) return true;
    if (!laid_out) return false;
    if (t->is_named || t->must_name) return true;
    if (t->kind == T_UNION || t->kind == T_ENUM || t->kind == T_TUPLE) return true;
    if (t->kind != T_STRUCT) return false;
    if (t->in_cycle) return true;
    if (t->st.n_routes || t->st.extra != NO_TYPE || t->st.keep_raw) return true;
    // Presence and null bits need a definition too.
    for (int32_t i = 0; i < t->st.n; i++)
        if (!t->st.fields[i].required || t->st.fields[i].nullable) return true;
    if (t->uses >= HOIST_USES_ALWAYS) return true;
    return t->uses >= 2 && t->st.n >= HOIST_MIN_FIELDS;
}

// Preserve property names even when they match schema keywords.
static bool names_its_children(Str seg)
{
    return str_eq(seg, S("properties")) || str_eq(seg, S("$defs")) ||
           str_eq(seg, S("definitions")) || str_eq(seg, S("patternProperties")) ||
           str_eq(seg, S("dependentSchemas"));
}

// Path segments that say how a subschema was reached rather than what it is.
static bool noise(Str seg)
{
    static const char *skip[] = {"$defs", "definitions", "properties",
                                 "additionalProperties", "allOf", "then", "else",
                                 "items", "anyOf", "oneOf"};
    for (size_t i = 0; i < sizeof skip / sizeof *skip; i++)
        if (str_eq(seg, str_from(skip[i]))) return true;
    bool all_digits = seg.n > 0;
    for (ptrdiff_t i = 0; i < seg.n; i++)
        if (seg.p[i] < '0' || seg.p[i] > '9') all_digits = false;
    return all_digits;
}

static void append_pascal(Sb *b, Str seg)
{
    bool upper = true;
    for (ptrdiff_t i = 0; i < seg.n; i++) {
        char c = seg.p[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9'))) {
            upper = true; // '.', '/', '-', '_' all break
            continue;
        }
        if (upper && c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        sb_ch(b, c);
        upper = false;
    }
}

// Name shared types from the leaf segment; resolve collisions separately.
static Str name_from_path(Ir *ir, Str path, bool leaf_only)
{
    Sb b = sb_new(ir->a);
    sb_str(&b, ir->prefix);

    if (leaf_only) {
        ptrdiff_t cut = path.n;
        for (ptrdiff_t i = path.n; i-- > 0;) {
            if (path.p[i] != '/') continue;
            Str seg = {path.p + i + 1, cut - i - 1};
            // Retain member-name segments even when they match keywords.
            Str parent = {0}, grand = {0};
            for (ptrdiff_t k = i, end = i; k-- > 0;) {
                if (path.p[k] != '/') continue;
                Str up = {path.p + k + 1, end - k - 1};
                if (parent.p) { grand = up; break; }
                parent = up;
                end    = k;
            }
            if (str_eq(parent, S("patternProperties")) && !names_its_children(grand)) {
                sb_cstr(&b, "Pattern");
                return sb_done(&b, ir->a);
            }
            if (seg.n && (names_its_children(parent) || !noise(seg))) {
                append_pascal(&b, seg);
                return sb_done(&b, ir->a);
            }
            cut = i;
        }
    }

    ptrdiff_t start = 0;
    int32_t   kept  = 0;
    bool      after_naming_keyword = false, after_pattern = false;
    for (ptrdiff_t i = 0; i <= path.n; i++) {
        if (i != path.n && path.p[i] != '/') continue;
        Str seg = {path.p + start, i - start};
        start   = i + 1;
        if (after_pattern) {
            after_pattern = false;
            continue;
        }
        if (seg.n == 0 || str_eq(seg, S("#"))) continue;
        if (!after_naming_keyword && str_eq(seg, S("patternProperties"))) {
            sb_cstr(&b, "_Pattern");
            kept++;
            after_pattern = true;
            continue;
        }
        if (!after_naming_keyword) {
            if (str_eq(seg, S("items"))) {
                sb_cstr(&b, "_Item");
                kept++;
                after_naming_keyword = false;
                continue;
            }
            if (str_eq(seg, S("anyOf")) || str_eq(seg, S("oneOf"))) {
                sb_cstr(&b, "_Alt");
                kept++;
                after_naming_keyword = false;
                continue;
            }
            if (noise(seg)) {
                after_naming_keyword = names_its_children(seg);
                continue;
            }
        }
        after_naming_keyword = names_its_children(seg);

        if (kept == 1) sb_ch(&b, '_');
        append_pascal(&b, seg);
        kept++;
    }
    if (kept == 0) sb_cstr(&b, "Anon");
    return sb_done(&b, ir->a);
}

// Reserve runtime type names to prevent generated declaration conflicts.
static bool runtime_name(const Ir *ir, Str name)
{
    static const char *mine[] = {"Str", "Bytes", "Raw", "Arena", "Err", "Heap"};
    if (name.n <= ir->prefix.n) return false;
    if (!str_eq((Str){name.p, ir->prefix.n}, ir->prefix)) return false;

    Str bare = str_cut(name, ir->prefix.n);
    for (size_t i = 0; i < sizeof mine / sizeof *mine; i++)
        if (str_eq(bare, str_from(mine[i]))) return true;
    return false;
}

static bool name_taken(const Ir *ir, Str name, TypeId except)
{
    if (runtime_name(ir, name)) return true;

    for (TypeId i = 1; i < (TypeId)ir->n; i++) {
        if (i == except) continue;
        if (same_ident(ir->types[i].name, name)) return true;
        if (same_ident(ir->types[i].entry, name)) return true;
        if (ir->types[i].kind == T_STRUCT)
            for (int32_t k = 0; k < ir->types[i].st.n_routes; k++)
                if (same_ident(ir->types[i].st.routes[k].entry, name)) return true;
        for (int32_t k = 0; k < ir->types[i].n_aliases; k++)
            if (same_ident(ir->types[i].aliases[k].name, name)) return true;

        // Check <name>Kind for collisions with other types.
        if (ir->types[i].kind == T_UNION && ir->types[i].name.n) {
            Str k = str_cat(ir->a, ir->types[i].name, S("Kind"));
            if (same_ident(k, name)) return true;
        }
        if (ir->types[except].kind == T_UNION) {
            Str k = str_cat(ir->a, name, S("Kind"));
            if (same_ident(ir->types[i].name, k)) return true;
        }
    }
    return false;
}

static Str numbered(Ir *ir, Str name, TypeId id)
{
    Str out = name;
    for (int32_t suffix = 2; name_taken(ir, out, id); suffix++) {
        Sb b = sb_new(ir->a);
        sb_str(&b, name);
        sb_ch(&b, '_');
        sb_i64(&b, suffix);
        out = sb_done(&b, ir->a);
    }
    return out;
}

static Str struct_cname(Ir *ir, const Type *t)
{
    // Prefer a const discriminator value as the variant name.
    for (int32_t i = 0; i < t->st.n; i++) {
        const Type *ft = &ir->types[t->st.fields[i].type];
        if (ft->kind == T_ENUM && ft->en.n == 1) return ft->en.values[0];
    }

    // Otherwise use up to two required keys, or any keys if none are required.
    Sb      b     = sb_new(ir->a);
    int32_t taken = 0;
    for (int pass = 0; pass < 2 && taken == 0; pass++)
        for (int32_t i = 0; i < t->st.n && taken < 2; i++) {
            if (pass == 0 && !t->st.fields[i].required) continue;
            append_pascal(&b, t->st.fields[i].json);
            taken++;
        }
    return taken ? sb_done(&b, ir->a) : (Str){0};
}

static Str variant_cname(Ir *ir, Str cname)
{
    // Check the first alphanumeric byte; sanitization removes all other bytes.
    ptrdiff_t i = 0;
    while (i < cname.n) {
        char c = cname.p[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9')) break;
        i++;
    }
    if (i == cname.n) return S("empty"); // as enum_member_name says EMPTY
    if (cname.p[i] >= '0' && cname.p[i] <= '9')
        cname = str_cat(ir->a, S("N"), cname); // nor can a digit lead one

    // Reserve kind and undecided before dispatch planning determines which are needed.
    static const char *mine[] = {"kind", "undecided"};
    for (size_t k = 0; k < sizeof mine / sizeof *mine; k++)
        if (same_ident(cname, str_from(mine[k])))
            return str_cat(ir->a, cname, S("_"));
    return cname;
}

static void name_variants(Ir *ir)
{
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (t->kind != T_UNION) continue;
        for (int32_t i = 0; i < t->un.n; i++) {
            Variant *v = &t->un.variants[i];
            if (v->named) continue;
            if (v->cname.n == 0) {
                if (v->n_disc == 1) {
                    v->cname = v->disc_values[0];
                } else {
                    Str bn = ir->types[v->type].name;
                    if (bn.n > ir->prefix.n &&
                        str_eq((Str){bn.p, ir->prefix.n}, ir->prefix))
                        v->cname = str_cut(bn, ir->prefix.n);
                    else if (bn.n)
                        v->cname = bn;
                    else {
                        const Type *bt = &ir->types[v->type];
                        Str derived = bt->kind == T_STRUCT ? struct_cname(ir, bt)
                                    : bt->kind == T_ENUM   ? bt->en.values[0]
                                                           : (Str){0};
                        v->cname = derived.n ? derived
                                             : str_from(kind_name(bt->kind));
                    }
                }
            }
            // Sanitize both schema-supplied and inferred variant names.
            v->cname = variant_cname(ir, v->cname);
        }

        for (int32_t i = 0; i < t->un.n; i++) {
            if (!t->un.variants[i].named) continue;
            Str given = t->un.variants[i].cname;
            Sb  m     = diag_msg();
            if (!t->name.n) {
                sb_fmt(&m, "schemac-identifier: %S names nothing: a union with null "
                           "alone is a member that can be null", given);
                diag_die(diag_at(given.p), &m, (Str){0});
            }
            for (int32_t j = 0; j < t->un.n; j++) {
                if (i == j || !same_ident(t->un.variants[j].cname, given)) continue;
                sb_fmt(&m, "schemac-identifier: another branch answers to %S, give or "
                           "take case and underscores", given);
                diag_die(diag_at(given.p), &m, (Str){0});
            }
        }

        // Number duplicate variant names to keep enum constants unique.
        for (int32_t i = 0; i < t->un.n; i++) {
            for (int32_t j = 0; j < i; j++) {
                if (!same_ident(t->un.variants[i].cname, t->un.variants[j].cname))
                    continue;
                Sb b = sb_new(ir->a);
                sb_str(&b, t->un.variants[i].cname);
                sb_ch(&b, '_');
                sb_i64(&b, i);
                t->un.variants[i].cname = sb_done(&b, ir->a);
                break;
            }
        }
    }
}

static Str entry_name(Ir *ir, TypeId id, Str bag, TypeId val)
{
    const Type *t = &ir->types[id];
    if (val == NO_TYPE || ir->types[val].in_cycle != t->in_cycle) return (Str){0};
    Sb b = sb_new(ir->a);
    sb_str(&b, t->name.n ? t->name : name_from_path(ir, t->path, true));
    append_pascal(&b, bag);
    sb_cstr(&b, "Entry");
    return numbered(ir, sb_done(&b, ir->a), id);
}

void ir_assign_names(Ir *ir)
{
    bool *held = New(ir->a, bool, ir->n);
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (t->kind == T_STRUCT) {
            held[t->st.extra] = true;
            for (int32_t i = 0; i < t->st.n_routes; i++) held[t->st.routes[i].type] = true;
        }
        if (t->kind == T_TUPLE) held[t->tup.rest] = true;
    }

    // Name pointer element types instead of nesting their definitions.
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        TypeId elem = t->kind == T_ARRAY ? t->arr.elem
                    : t->kind == T_MAP   ? t->map.val : NO_TYPE;
        if (elem == NO_TYPE) continue;
        held[elem] = true;
        // Name composite elements so repeated declarations denote the same C type.
        switch (ir->types[elem].kind) {
        case T_STRUCT:
        case T_UNION:
        case T_TUPLE:
        case T_ARRAY:
        case T_MAP:
            // An exact array is no struct: its declarator repeats without a name.
            ir->types[elem].must_name = !ir->types[elem].exact || t->boxed;
            break;
        default:
            break;
        }
    }

    bool *laid_out = New(ir->a, bool, ir->n);
    for (TypeId id = 1; id < (TypeId)ir->n; id++)
        if (ir->types[id].is_def) lay_out(ir, id, laid_out);

    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (!wants_name(t, laid_out[id]) || (!t->is_def && !held[id] && !ir_stores(ir, id))) {
            t->name = (Str){0};
            continue;
        }
        if (t->name.n == 0)
            t->name = name_from_path(ir, t->path, !t->is_def && t->uses >= 2);
    }

    // Reject definition and alias collisions after C identifier sanitization.
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (!name_is_fixed(t) || t->name.n == 0) continue;
        for (TypeId j = id + 1; j < (TypeId)ir->n; j++) {
            Type *u = &ir->types[j];
            if (!name_is_fixed(u) || u->name.n == 0) continue;
            for (int32_t x = 0; x <= t->n_aliases; x++)
                for (int32_t y = 0; y <= u->n_aliases; y++) {
                    Alias a = x ? t->aliases[x - 1] : (Alias){t->name, t->at};
                    Alias b = y ? u->aliases[y - 1] : (Alias){u->name, u->at};
                    if (!same_ident(a.name, b.name)) continue;
                    Sb m = diag_msg();
                    sb_fmt(&m, "definitions %S and %S both answer to %S, give or "
                               "take case and underscores, and one C name "
                               "reaches one type", t->path, u->path, a.name);
                    diag_die(diag_at(b.at), &m, (Str){0});
                }
        }
    }

    // Reject conflicts between fixed definition names and generated <name>Kind types.
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (t->kind != T_UNION || !name_is_fixed(t) || t->name.n == 0) continue;

        Str kind = str_cat(ir->a, t->name, S("Kind"));
        for (TypeId j = 1; j < (TypeId)ir->n; j++) {
            if (j == id || !name_is_fixed(&ir->types[j])) continue;
            if (!same_ident(ir->types[j].name, kind)) continue;
            Sb m = diag_msg();
            sb_fmt(&m, "definition %S is a union, so it also spells %S, which "
                       "definition %S already claims",
                   t->path, kind, ir->types[j].path);
            diag_die(diag_at(ir->types[j].at), &m, (Str){0});
        }
    }

    Str *full = New(ir->a, Str, ir->n);
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (t->name.n == 0 || name_is_fixed(t)) continue;
        if (!name_taken(ir, t->name, id)) continue;

        t->name = name_from_path(ir, t->path, false);
        if (name_taken(ir, t->name, id)) full[id] = t->name;
    }
    for (TypeId id = 1; id < (TypeId)ir->n; id++)
        if (full[id].n) ir->types[id].name = (Str){0};
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        if (!full[id].n) continue;
        ir->types[id].name = numbered(ir, full[id], id);
    }

    // Name pairs in a cycle: inline ones would need a complete value type.
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (!t->in_cycle || t->cap) continue;
        if (t->kind == T_MAP) {
            t->entry = entry_name(ir, id, (Str){0}, t->map.val);
        } else if (t->kind == T_STRUCT) {
            t->entry = entry_name(ir, id, (Str){0}, t->st.extra);
            for (int32_t i = 0; i < t->st.n_routes; i++) {
                Route *r = &t->st.routes[i];
                r->entry = entry_name(ir, id, r->cname, r->type);
            }
        }
    }

    name_variants(ir);

    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        // One that nothing refers to is there to be decoded itself.
        bool entry = t->is_def && t->uses == 1 &&
                     (t->kind == T_STRUCT || t->kind == T_TUPLE);
        if (!held[id] && !entry && !ir_stores(ir, id)) t->name = (Str){0};
    }
}

// --- dump --------------------------------------------------------------------

static void dump_ref(Ir *ir, Sb *b, TypeId id)
{
    if (id == NO_TYPE) { sb_cstr(b, "-"); return; }
    Type *t = ir_at(ir, id);
    if (t->name.n) sb_str(b, t->name);
    else           sb_fmt(b, "%s#%d", kind_name(t->kind), (int)id);
}

void ir_dump(Ir *ir, Sb *b)
{
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        sb_fmt(b, "#%d %s", (int)id, kind_name(t->kind));
        if (t->name.n)  sb_fmt(b, " %S", t->name);
        for (int32_t i = 0; i < t->n_aliases; i++)
            sb_fmt(b, " = %S", t->aliases[i].name);
        if (t->is_def)  sb_cstr(b, " [def]");
        if (t->in_cycle)sb_cstr(b, " [cyclic]");
        if (t->cap)     sb_fmt(b, " [inline %s%l]", t->exact ? "" : "<= ", t->cap);
        sb_fmt(b, " uses=%d", t->uses);
        if (t->path.n)  sb_fmt(b, "  %S", t->path);
        sb_ch(b, '\n');

        switch (t->kind) {
        case T_STRUCT:
            for (int32_t i = 0; i < t->st.n; i++) {
                Field *f = &t->st.fields[i];
                sb_fmt(b, "      %S%s%s: ", f->json,
                       f->required ? "" : "?", f->nullable ? " null" : "");
                dump_ref(ir, b, f->type);
                sb_ch(b, '\n');
            }
            for (int32_t i = 0; i < t->st.n_routes; i++) {
                sb_fmt(b, "      /%S/: ", t->st.routes[i].pattern);
                dump_ref(ir, b, t->st.routes[i].type);
                sb_ch(b, '\n');
            }
            if (t->st.extra != NO_TYPE) {
                sb_cstr(b, "      <extra>: ");
                dump_ref(ir, b, t->st.extra);
                sb_ch(b, '\n');
            }
            if (t->st.keep_raw) sb_cstr(b, "      <keeps raw>\n");
            if (t->st.closed)   sb_cstr(b, "      <closed>\n");
            break;
        case T_UNION: {
            static const char *how[] = {"token", "tag", "keys", "best", "NONE"};
            sb_fmt(b, "      <by %s", how[t->un.disc]);
            if (t->un.nest_key.n) sb_fmt(b, " in %S", t->un.nest_key);
            if (t->un.disc_prop.n) sb_fmt(b, " %S", t->un.disc_prop);
            sb_cstr(b, ">\n");
            for (int32_t i = 0; i < t->un.n; i++) {
                sb_fmt(b, "      | %S = ", t->un.variants[i].cname);
                dump_ref(ir, b, t->un.variants[i].type);
                for (int32_t v = 0; v < t->un.variants[i].n_disc; v++)
                    sb_fmt(b, "  \"%S\"", t->un.variants[i].disc_values[v]);
                if (t->un.disc == DISC_KEYS || t->un.disc == DISC_BEST)
                    for (int32_t k = 0; k < t->un.n_keys; k++) {
                        if (t->un.variants[i].need & (1ull << k))
                            sb_fmt(b, " +%S", t->un.keys[k]);
                        else if (!(t->un.variants[i].deny & (1ull << k)))
                            sb_fmt(b, " ?%S", t->un.keys[k]);
                    }
                sb_ch(b, '\n');
            }
            break;
        }
        case T_TUPLE:
            for (int32_t i = 0; i < t->tup.n; i++) {
                sb_fmt(b, "      [%d]: ", i);
                dump_ref(ir, b, t->tup.fields[i].type);
                sb_ch(b, '\n');
            }
            if (t->tup.unique) sb_cstr(b, "      unique\n");
            if (t->tup.rest != NO_TYPE) {
                sb_cstr(b, "      rest: ");
                dump_ref(ir, b, t->tup.rest);
                sb_ch(b, '\n');
            }
            break;
        case T_ARRAY:
            sb_cstr(b, "      elem: ");
            dump_ref(ir, b, t->arr.elem);
            if (t->arr.max_items >= 0) sb_fmt(b, "  max=%l", t->arr.max_items);
            if (t->arr.unique) sb_cstr(b, "  unique");
            sb_ch(b, '\n');
            break;
        case T_MAP:
            sb_cstr(b, "      val: ");
            dump_ref(ir, b, t->map.val);
            if (t->map.key.n) sb_fmt(b, "  keys /%S/", t->map.key);
            if (t->map.closed) sb_cstr(b, " only");
            if (t->map.max_props >= 0) sb_fmt(b, "  max=%l", t->map.max_props);
            sb_ch(b, '\n');
            break;
        case T_ENUM:
            for (int32_t i = 0; i < t->en.n; i++)
                sb_fmt(b, "      %S = \"%S\"\n", t->en.names[i], t->en.values[i]);
            break;
        default:
            break;
        }
    }
    sb_fmt(b, "\n%d types\n", ir->n - 1);
}

bool ir_accepts_any(Ir *ir, TypeId id)
{
    const Type *t = ir_at(ir, id);
    if (t->kind != T_RAW || t->raw.n_allowed || t->n_asserts) return false;
    if (t->raw.kinds && t->raw.kinds != TOK_ANY) return false;
    for (int32_t k = 0; k < N_KINDS; k++)
        if (t->raw.as[k] != NO_TYPE) return false;
    return true;
}

bool ir_any_string(Ir *ir, TypeId id)
{
    const Type *t = ir_at(ir, id);
    return ir_accepts_any(ir, id) ||
           (t->kind == T_STR && t->str.min_len <= 0 && !t->str.has_max_len &&
            !t->str.pattern.n && !t->n_asserts);
}
