// Generator-only arenas, string slices, builders and C keyword utilities.
#ifndef SCHEMAC_BASE_H
#define SCHEMAC_BASE_H

#include <stddef.h>
#include <stdint.h>

// Arena: contiguous bump allocation; abort on allocation failure.

typedef struct {
    char *beg, *end;
} Arena;

Arena  arena_new   (size_t cap);
void  *arena_alloc (Arena *a, ptrdiff_t size, ptrdiff_t align, ptrdiff_t count);

#define New(a, T, n) ((T *)arena_alloc((a), sizeof(T), alignof(T), (n)))

// String slices reference input or arena memory and are not NUL-terminated unless
// specified.

typedef struct {
    char      *p;
    ptrdiff_t  n;
} Str;

// S_INIT spells a literal's slice for static initializers, which a compound
// literal does not portably satisfy.
#define S_INIT(lit) {(char *)(lit), (ptrdiff_t)sizeof(lit) - 1}
#define S(lit)      ((Str)S_INIT(lit))

Str       str_from       (const char *cstr);
bool      str_eq         (Str a, Str b);
Str       str_cut        (Str s, ptrdiff_t from); // s[from..]
Str       str_stem       (Str path);              // a/tool.schema.json -> tool
Str       str_cat        (Arena *a, Str x, Str y);
uint64_t  str_hash       (Str s);

// --- C identifiers -----------------------------------------------------------

// Shared C23/C++ keyword table. Callers first rewrite reserved _Uppercase and __ names,
// which are omitted here.
bool is_c_keyword (Str s);

// Case and underscore differences can collide in generated enum or macro names.
bool same_ident (Str a, Str b);

// Append-only builder with chained arena blocks.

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

// Formats: %s char*, %S Str, %d int, %l int64_t, %f double, %c char, %% percent. %Q
// escapes Str for C string or character literals.
void sb_fmt  (Sb *b, const char *fmt, ...);

// --- files -------------------------------------------------------------------

// Read a writable, NUL-terminated file into the arena; abort on read failure.
Str read_file (Arena *a, const char *path);

// --- diagnostics -------------------------------------------------------------

[[noreturn]] void die(const char *fmt, ...);

#endif
