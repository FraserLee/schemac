//# The spans a decoded value is built out of. Split from the rest of the
//# runtime because the schema's own types are spelled in terms of these, and a
//# reader opens the header for the types: each block below is emitted above
//# them if they name it, and down with the runtime if only the runtime does.
//#
//# Keyed by type name rather than by function, so a block is kept whenever any
//# kept text names the type. No guard and no include of its own: schemac.h is
//# the only thing that includes this, and it has both.
//#opt SchemacArena
// Handed to every entry point; a pointer to it is all a declaration needs.
struct SchemacArena;

//#end
//#opt SchemacStr
// Points into the input buffer, which the decoder rewrote in place. p[n] is
// always '\0'. A null p is a member the document did not carry, an empty one a
// member that arrived empty -- which is why no span carries a presence bit.
struct SchemacStr { char *p; uint32_t n; };

//#end
//#opt SchemacBytes
// Base64 in the document, bytes here. Binary, so it holds NULs legitimately and
// keeps its length.
struct SchemacBytes { unsigned char *p; uint32_t n; };

//#end
//#opt SchemacRaw
// Undecoded JSON, verbatim and not a string. Valid only as long as the input
// buffer is.
struct SchemacRaw { const char *p; uint32_t n; };

//#end
