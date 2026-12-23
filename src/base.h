// Arena allocation, string slices, string building. Generator-side only;
// none of this appears in generated output.
#ifndef JSHG_BASE_H
#define JSHG_BASE_H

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

// Arenas are values: save one by copy, restore by assignment. Everything
// allocated in between is released by that assignment.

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
bool      str_has_prefix (Str s, Str prefix);
Str       str_cut        (Str s, ptrdiff_t from);   // s[from..]
Str       str_dup        (Arena *a, Str s);
Str       str_cat        (Arena *a, Str x, Str y);
char     *str_cstr       (Arena *a, Str s);         // NUL-terminated, for libc
uint64_t  str_hash       (Str s);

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
Str  sb_done (Sb *b, Arena *a);                     // flatten to one Str

// %s char*, %S Str, %d int, %l int64_t, %f double, %c char, %% percent.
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
