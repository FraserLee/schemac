// Arena allocation, string slices, string building, and the C keyword table.
// Generator-side only; none of this appears in generated output.
#ifndef SCHEMAC_BASE_H
#define SCHEMAC_BASE_H

#include <stddef.h>
#include <stdint.h>

// --- arena -------------------------------------------------------------------
//
// Bump allocator over one contiguous reservation. Allocation failure is a
// build-tool bug or an absurd schema; either way it aborts rather than
// returning null for callers to forget to check.

typedef struct {
    char *beg, *end;
} Arena;

Arena  arena_new   (size_t cap);
void  *arena_alloc (Arena *a, ptrdiff_t size, ptrdiff_t align, ptrdiff_t count);

#define New(a, T, n) ((T *)arena_alloc((a), sizeof(T), alignof(T), (n)))

// --- strings -----------------------------------------------------------------
//
// Not NUL-terminated unless a function says so. Points into the input buffer
// or into an arena.

typedef struct {
    char      *p;
    ptrdiff_t  n;
} Str;

#define S(lit) ((Str){(char *)(lit), (ptrdiff_t)sizeof(lit) - 1})

Str       str_from       (const char *cstr);
bool      str_eq         (Str a, Str b);
Str       str_cut        (Str s, ptrdiff_t from); // s[from..]
Str       str_cat        (Arena *a, Str x, Str y);
uint64_t  str_hash       (Str s);

// --- C identifiers -----------------------------------------------------------

// Every keyword of C23 and of C++, in one table: a generated header is declared
// extern "C" and so has to parse as both, and the two populations that need the
// check -- struct members and a union's variant members -- overlap, so two
// tables could only ever disagree.
//
// The _Uppercase spellings (_Alignas, _Atomic, _BitInt and the rest) are
// deliberately absent. C reserves every identifier that begins with an
// underscore and a capital, or with two underscores, so a name that could still
// be one of those is broken whatever this table says; both callers rewrite such
// a name before asking.
bool is_c_keyword (Str s);

// Names differing only in case or underscores are distinct identifiers to C and
// collide anyway, because they scream to the same enum member or macro name.
bool same_ident (Str a, Str b);

// --- builder -----------------------------------------------------------------
//
// Append-only text buffer. Grows by chaining arena blocks, so a builder and an
// arena can be used concurrently without interleaving allocations.

typedef struct Blk Blk;

typedef struct {
    Arena     *a;
    Blk       *head, *tail;
    ptrdiff_t  len;
} Sb;

Sb   sb_new  (Arena *a);
void sb_str  (Sb *b, Str s);
void sb_cstr (Sb *b, const char *s);
void sb_ch   (Sb *b, char c);
void sb_i64  (Sb *b, int64_t v);
void sb_f64  (Sb *b, double v);
Str  sb_done (Sb *b, Arena *a); // flatten to one Str

// %s char*, %S Str, %d int, %l int64_t, %f double, %c char, %% percent, and
// %Q a Str escaped to go inside a generated "..." or '...' -- schema text has
// no business reaching a literal any other way.
// Deliberately not printf: no format-string surprises, no varargs promotion
// bugs from passing a Str where %s was meant.
void sb_fmt  (Sb *b, const char *fmt, ...);

// --- files -------------------------------------------------------------------

// Whole file into the arena, writable and NUL-terminated one past the end, so
// it can be unescaped in place. Dies if it cannot be read.
Str read_file (Arena *a, const char *path);

// --- diagnostics -------------------------------------------------------------

[[noreturn]] void die  (const char *fmt, ...);
             void warn (const char *fmt, ...);

#endif
