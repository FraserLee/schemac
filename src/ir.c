#include "ir.h"

#include "diag.h"

#include <string.h>

// How eagerly a shared subschema gets hoisted out of its use site and given a
// name. Repeating a two-field shape inline reads better than sending the reader
// to a separate definition, so small shapes have to earn their name by being
// used often.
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

// Big enough for any schema anyone has pointed this at, and a flat 6 MB of a
// reservation that is already larger -- so it is a constant rather than a knob.
enum { IR_CAP = 1 << 15, IR_SLOTS = IR_CAP * 4 }; // load factor well under half

Ir ir_new(Arena *a, Str prefix)
{
    return (Ir){
        .a      = a,
        .prefix = prefix,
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
    for (;;) {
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
    // Aliases are few -- a handful across a whole schema -- so a fresh copy per
    // addition costs less than carrying a capacity around.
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
    case T_STRUCT: return t->st.n + (t->st.extra != NO_TYPE ? 1 : 0);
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
    case T_STRUCT: return i < t->st.n ? t->st.fields[i].type : t->st.extra;
    case T_TUPLE:  return i < t->tup.n ? t->tup.fields[i].type : t->tup.rest;
    case T_UNION:  return t->un.variants[i].type;
    case T_ARRAY:  return t->arr.elem;
    case T_MAP:    return t->map.val;
    default:       die("type %u has no children", id);
    }
}

// Tarjan, iteratively: the type graph is shallow but a schema is attacker-
// supplied input to a build tool, and blowing the C stack is a poor diagnostic.
void ir_mark_cycles(Ir *ir)
{
    Arena scratch = *ir->a;

    int32_t *index   = New(&scratch, int32_t, ir->n);
    int32_t *lowlink = New(&scratch, int32_t, ir->n);
    bool    *on_stk  = New(&scratch, bool,    ir->n);
    TypeId  *stk     = New(&scratch, TypeId,  ir->n);
    TypeId  *call    = New(&scratch, TypeId,  ir->n + 1);
    int32_t *cursor  = New(&scratch, int32_t, ir->n + 1);

    for (int32_t i = 0; i < ir->n; i++) index[i] = -1;

    int32_t next = 0, sp = 0;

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
                TypeId w = child_at(ir, v, cursor[depth]++);
                if (w == NO_TYPE) continue;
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
                // A component is cyclic if it has more than one member, or one
                // member that points at itself.
                bool cyclic = members > 1;
                if (!cyclic) {
                    for (int32_t i = 0; i < child_count(ir, v); i++)
                        if (child_at(ir, v, i) == v) cyclic = true;
                }
                for (int32_t i = base; i < sp; i++) {
                    on_stk[stk[i]] = false;
                    if (cyclic) ir->types[stk[i]].in_cycle = true;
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


static bool wants_name(const Type *t)
{
    if (t->is_def || t->in_cycle || t->must_name) return true;
    // A union carries a tag enum of its own, which has nowhere to live unless
    // the union is named. Enum members share one namespace in C, so every enum
    // is named too and its members are qualified by that name.
    // A tuple is a struct in all but syntax, and it needs a name for the same
    // reason an object with optional members does.
    if (t->kind == T_UNION || t->kind == T_ENUM || t->kind == T_TUPLE) return true;
    if (t->kind != T_STRUCT) return false;
    // Optional fields need a presence mask, and its bits need names, which an
    // anonymous struct has no way to qualify.
    for (int32_t i = 0; i < t->st.n; i++)
        if (!t->st.fields[i].required) return true;
    if (t->uses >= HOIST_USES_ALWAYS) return true;
    return t->uses >= 2 && t->st.n >= HOIST_MIN_FIELDS;
}

// Keywords whose next path segment is a member name rather than more
// structure. Without this, a schema that describes JSON Schema itself -- where
// "$defs" and "properties" appear as member names -- loses every name it has.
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
    // A branch or element index says nothing about the type.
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

// A type reached from many places should not be named after whichever of them
// was lowered first, which would tell a reader something false. Shared types
// take just the leaf segment, and the collision pass sorts out the rest.
static Str name_from_path(Ir *ir, Str path, bool leaf_only)
{
    Sb b = sb_new(ir->a);
    sb_str(&b, ir->prefix);

    if (leaf_only) {
        ptrdiff_t cut = path.n;
        for (ptrdiff_t i = path.n; i-- > 0;) {
            if (path.p[i] != '/') continue;
            Str seg = {path.p + i + 1, cut - i - 1};
            // A segment introduced by a naming keyword is a member name, so it
            // is kept however much it looks like a keyword itself.
            bool named = false;
            for (ptrdiff_t k = i; k-- > 0;) {
                if (path.p[k] != '/') continue;
                named = names_its_children((Str){path.p + k + 1, i - k - 1});
                break;
            }
            if (seg.n && (named || !noise(seg))) {
                append_pascal(&b, seg);
                return sb_done(&b, ir->a);
            }
            cut = i;
        }
    }

    // Split on '/', keeping the first meaningful segment attached to the rest
    // with an underscore so the owning definition stays readable.
    ptrdiff_t start = 0;
    int32_t   kept  = 0;
    bool      after_naming_keyword = false;
    for (ptrdiff_t i = 0; i <= path.n; i++) {
        if (i != path.n && path.p[i] != '/') continue;
        Str seg = {path.p + start, i - start};
        start   = i + 1;
        if (seg.n == 0 || str_eq(seg, S("#"))) continue;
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

static bool same_ident(Str a, Str b)
{
    ptrdiff_t i = 0, j = 0;
    for (;;) {
        while (i < a.n && a.p[i] == '_') i++;
        while (j < b.n && b.p[j] == '_') j++;
        if (i == a.n || j == b.n) return i == a.n && j == b.n;
        char x = a.p[i], y = b.p[j];
        if (x >= 'A' && x <= 'Z') x = (char)(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = (char)(y - 'A' + 'a');
        if (x != y) return false;
        i++;
        j++;
    }
}

// Type names the runtime already defines under this prefix. A generated type
// that lands on one of them produces a header that will not compile.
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
        for (int32_t k = 0; k < ir->types[i].n_aliases; k++)
            if (same_ident(ir->types[i].aliases[k].name, name)) return true;

        // A union also spells <name>Kind, which is a type of its own and can
        // land on a struct called that, in either direction.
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

// A union branch that is an inline anonymous object derives no name of its own,
// and its kind is no help: every object branch is "struct", so a union of them
// reads SHAPE_STRUCT, SHAPE_STRUCT_1 and tells nobody anything. What does tell
// them apart is the content, which is right here. Restructuring a schema into
// $defs to get a readable header is not a thing to ask of its author -- real
// schemas write their branches inline.
static Str struct_cname(Ir *ir, const Type *t)
{
    // A `const` property lowers to a one-value enum, and a union written to be
    // discriminated is told apart by exactly that, so it is the best name here.
    for (int32_t i = 0; i < t->st.n; i++) {
        const Type *ft = &ir->types[t->st.fields[i].type];
        if (ft->kind == T_ENUM && ft->en.n == 1) return ft->en.values[0];
    }

    // Failing that, the keys. The required ones are what a decoder recognises
    // the branch by; where none are required every key is equally a hint. Two
    // of them tells {width, height} from {width, depth} and still reads.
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

// A variant's cname is spelled twice: suffixed to the union's own name as an
// enum member, where anything goes, and bare as a member of the union's inner
// anonymous union, where it has to be an identifier and has to miss the members
// the union declares around it. A discriminator mapping key is arbitrary JSON
// text and a definition can be called "1.0", so neither holds by itself.
static Str variant_cname(Ir *ir, Str cname)
{
    // The member name is this with everything non-alphanumeric dropped, so what
    // leads it is the first alphanumeric byte here -- or there is none, and the
    // member would be declared with no name at all.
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

    // `kind` is always a sibling; `undecided` only in a union nothing can
    // separate, which ir_plan_dispatch has yet to decide. Both are reserved
    // here rather than running those two passes the other way round for it.
    static const char *mine[] = {"kind", "undecided"};
    for (size_t k = 0; k < sizeof mine / sizeof *mine; k++)
        if (same_ident(cname, str_from(mine[k])))
            return str_cat(ir->a, cname, S("_"));
    return cname;
}

// Two names differing only in case or underscores are distinct types but share
// an enum member prefix, so they count as a clash.
// Variant names come from the branch types, so they can only be settled once
// those have names. An unnamed inline branch falls back to its kind, which is
// what distinguishes it in a union of scalars.
static void name_variants(Ir *ir)
{
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (t->kind != T_UNION) continue;
        for (int32_t i = 0; i < t->un.n; i++) {
            Variant *v = &t->un.variants[i];
            if (v->cname.n == 0) {
                if (v->disc_value.n) {
                    v->cname = v->disc_value;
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
                                                           : (Str){0};
                        v->cname = derived.n ? derived
                                             : str_from(kind_name(bt->kind));
                    }
                }
            }
            // Every one of them, however it was arrived at: a `type` array
            // spells its own branches, but a name from the schema does not.
            v->cname = variant_cname(ir, v->cname);
        }

        // Branches that fell back to their kind can share a name, and a
        // variant name becomes an enum member, so later ones are numbered.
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

void ir_assign_names(Ir *ir)
{
    // An element type sits behind a pointer, where nesting its definition
    // would be legal C and unreadable.
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        TypeId elem = t->kind == T_ARRAY ? t->arr.elem
                    : t->kind == T_MAP   ? t->map.val : NO_TYPE;
        if (elem == NO_TYPE) continue;
        // Any composite: an anonymous one would be minted afresh wherever it
        // is written out, and two anonymous structs are distinct types.
        switch (ir->types[elem].kind) {
        case T_STRUCT:
        case T_UNION:
        case T_TUPLE:
        case T_ARRAY:
        case T_MAP:
            ir->types[elem].must_name = true;
            break;
        default:
            break;
        }
    }

    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (!wants_name(t)) { t->name = (Str){0}; continue; }
        if (t->name.n == 0)
            t->name = name_from_path(ir, t->path, !t->is_def && t->uses >= 2);
    }

    // Two definitions that sanitise to the same C identifier are genuinely
    // ambiguous; picking one silently would be worse than refusing.
    //
    // Every name a definition answers to counts, its own and any dropped on it
    // by a definition that lowered to the same type. Comparing names alone let
    // an alias land on another definition's type: the header then said the name
    // meant one type while a type of that name sat beside it, and a reader who
    // believed it got the wrong one and compiled.
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (!t->is_def || t->name.n == 0) continue;
        for (TypeId j = id + 1; j < (TypeId)ir->n; j++) {
            Type *u = &ir->types[j];
            if (!u->is_def || u->name.n == 0) continue;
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

    // A union spells <name>Kind too, and a definition never yields its name,
    // so two definitions that meet there cannot both be honoured.
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (t->kind != T_UNION || !t->is_def || t->name.n == 0) continue;

        Str kind = str_cat(ir->a, t->name, S("Kind"));
        for (TypeId j = 1; j < (TypeId)ir->n; j++) {
            if (j == id || !ir->types[j].is_def) continue;
            if (!same_ident(ir->types[j].name, kind)) continue;
            Sb m = diag_msg();
            sb_fmt(&m, "definition %S is a union, so it also spells %S, which "
                       "definition %S already claims",
                   t->path, kind, ir->types[j].path);
            diag_die(diag_at(ir->types[j].at), &m, (Str){0});
        }
    }

    // Resolve collisions by getting more specific, not by counting: a leaf name
    // that clashes falls back to its full path, and only a clash between two
    // full paths earns a numeric suffix. A definition never yields its name --
    // it is the one the schema's reader will go looking for.
    for (TypeId id = 1; id < (TypeId)ir->n; id++) {
        Type *t = &ir->types[id];
        if (t->name.n == 0 || t->is_def) continue;
        if (!name_taken(ir, t->name, id)) continue;

        Str full = name_from_path(ir, t->path, false);
        if (!name_taken(ir, full, id)) { t->name = full; continue; }

        for (int32_t suffix = 2;; suffix++) {
            Sb b = sb_new(ir->a);
            sb_str(&b, full);
            sb_ch(&b, '_');
            sb_i64(&b, suffix);
            Str candidate = sb_done(&b, ir->a);
            if (!name_taken(ir, candidate, id)) { t->name = candidate; break; }
        }
    }

    name_variants(ir);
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
            if (t->st.extra != NO_TYPE) {
                sb_cstr(b, "      <extra>: ");
                dump_ref(ir, b, t->st.extra);
                sb_ch(b, '\n');
            }
            if (t->st.key_byte == -2)     sb_cstr(b, "      <keys: compare>\n");
            else if (t->st.key_byte >= 0)  sb_fmt(b, "      <keys: len + byte %d>\n",
                                                  (int)t->st.key_byte);
            if (t->st.keep_raw) sb_cstr(b, "      <keeps raw>\n");
            if (t->st.closed)   sb_cstr(b, "      <closed>\n");
            break;
        case T_UNION: {
            static const char *how[] = {"token", "tag", "keys", "NONE"};
            sb_fmt(b, "      <by %s", how[t->un.disc]);
            if (t->un.disc_prop.n) sb_fmt(b, " %S", t->un.disc_prop);
            sb_cstr(b, ">\n");
            for (int32_t i = 0; i < t->un.n; i++) {
                sb_fmt(b, "      | %S = ", t->un.variants[i].cname);
                dump_ref(ir, b, t->un.variants[i].type);
                if (t->un.variants[i].disc_value.n)
                    sb_fmt(b, "  \"%S\"", t->un.variants[i].disc_value);
                if (t->un.disc == DISC_KEYS)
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
            sb_ch(b, '\n');
            break;
        case T_MAP:
            sb_cstr(b, "      val: ");
            dump_ref(ir, b, t->map.val);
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
