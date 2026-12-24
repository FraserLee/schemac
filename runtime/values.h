// The spans a decoded value is built out of. Split from the rest of the runtime
// because the schema's own types are spelled in terms of these, and the
// generator emits those first -- a reader opens the header for the types.
#ifndef SCHEMAC_VALUES_H
#define SCHEMAC_VALUES_H

#include <stdint.h>

// Handed to every entry point, and defined with the rest of the runtime, below
// the schema's types. A pointer to it is all a declaration needs.
struct SchemacArena;

// --- values ------------------------------------------------------------------
//
// A null pointer means the member was not in the document; a non-null one with
// nothing behind it means it was there and empty. Every span works this way --
// a string, a byte array, a raw region, an array, a map -- which is why none of
// them carries a presence bit. The encoder reads the same invariant back: an
// optional member with a null pointer is left out, and a required one with a
// null pointer is a bug rather than an empty value.
//
// A decode zeroes every byte of the struct it writes into, padding included, so
// a struct that holds nothing compares equal to a zeroed one.
//
// A JSON string member is a plain `const char *`. The decoder unescapes in
// place and writes the terminator over the closing quote, so `"add"` goes in as
// a literal and comes back out as one, with no length to carry. Inside a region
// kept for a lossless echo it goes to perm instead, because there the input has
// to survive as it arrived -- see schemac_keep.
//
// That leaves one escape undecoded: \u0000 stays as its six characters. A NUL
// in the middle of the bytes would end the string early for every reader, so
// those six pass straight back out instead and the document round-trips.
// \u0000 is the only route to U+0000 in a JSON string -- a raw control byte is
// invalid and refused -- so this is the whole of the exception.

// Points into the input buffer, which the decoder rewrote in place. p[n] is
// always '\0'.
struct SchemacStr { char *p; uint32_t n; };
// Base64 in the document, bytes here. Binary, so it holds NULs legitimately and
// keeps its length.
struct SchemacBytes { unsigned char *p; uint32_t n; };
// Undecoded JSON, verbatim and not a string. Valid only as long as the input
// buffer is.
struct SchemacRaw { const char *p; uint32_t n; };

#endif
