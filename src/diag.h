// Where in a schema document something went wrong, said the way a compiler
// says it: file:line:column, the source line quoted, a caret under the token,
// and the JSON Pointer that reaches it.
//
// None of this needs the decoder's cooperation. The one pointer it hands the
// failure hook is enough, because the document text carries the rest: walking
// it from the start to that offset recovers the containers the offset is
// inside, and with them the keyword whose constraint failed.
#ifndef SCHEMAC_DIAG_H
#define SCHEMAC_DIAG_H

#include "base.h"

// Every document read, so that a pointer into any of their buffers can be
// placed. `live` is the buffer the decoder reads and writes through; `pristine`
// is the copy kept to quote and to re-walk, because by the time anything fails
// the live one has had its strings unescaped over.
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
    bool      is_value;  // the token is a JSON value rather than punctuation
    bool      value_slot; // a value belonged where the walk stopped
} Where;

Where diag_at (const char *at);

// Messages are built rather than formatted in: every name in one is a Str,
// which sb_fmt understands and printf does not. `note` goes on a line of its
// own, for the thing the author probably meant; empty for no note.
Sb                diag_msg  (void);
Str               diag_text (Sb *b); // for a note, which is not the message
[[noreturn]] void diag_die  (Where w, Sb *msg, Str note);

// The nearest of `names` to `want` by edit distance, when one is near enough to
// read as a typo rather than as a different word. Empty when none is.
Str diag_nearest (Str want, const Str *names, int32_t n);

#endif
