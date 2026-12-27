#ifndef SCHEMAC_DIAG_H
#define SCHEMAC_DIAG_H

#include "base.h"

// Decode in live. Keep original bytes for diagnostics and JSON Pointer lookup.
void diag_document (Arena *a, const char *path, Str live, Str pristine);

typedef struct {
    Str       file;      // empty when the pointer lay outside every document
    int32_t   line;      // 1-based, of the quoted line
    Str       line_text; // that line, its newline excluded
    ptrdiff_t span;      // the offending token, as an index into line_text
    ptrdiff_t span_n;    // its length, clipped to the line; 0 if there is none
    Str       token;     // the offending token itself, however many lines long
    Str       pointer;   // "#/properties/a/oneOf"; "#" at the document root
    Str       key;       // innermost member name, out past any array index
    Str       parent;    // the member name outside that one
    char      found;     // the token's first byte, so its JSON type
    char      before;    // last non-space byte ahead of it, 0 if there is none
    bool      is_value;   // a JSON value rather than punctuation
    bool      value_slot; // a value belonged where the walk stopped
} Where;

Where diag_at (const char *at);

Sb                diag_msg  (void);
Str               diag_text (Sb *b); // for a note, which is not the message
             void diag_warn (Where w, Sb *msg, Str note);
[[noreturn]] void diag_die  (Where w, Sb *msg, Str note);

// Return the nearest plausible typo by edit distance, or an empty string.
Str diag_nearest (Str want, const Str *names, int32_t n);

#endif
