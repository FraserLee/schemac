//# The spans a decoded value is built out of. Split from the rest of the
//# runtime because the schema's own types are spelled in terms of these, and
//# the generator emits those first -- a reader opens the header for the types.
#ifndef SCHEMAC_VALUES_H
#define SCHEMAC_VALUES_H

#include <stdint.h>

// Handed to every entry point; a pointer to it is all a declaration needs.
struct SchemacArena;

// Points into the input buffer, which the decoder rewrote in place. p[n] is
// always '\0'. A null p is a member the document did not carry, an empty one a
// member that arrived empty -- which is why no span carries a presence bit.
struct SchemacStr { char *p; uint32_t n; };
// Base64 in the document, bytes here. Binary, so it holds NULs legitimately and
// keeps its length.
struct SchemacBytes { unsigned char *p; uint32_t n; };
// Undecoded JSON, verbatim and not a string. Valid only as long as the input
// buffer is.
struct SchemacRaw { const char *p; uint32_t n; };

#endif
