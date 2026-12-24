//# Types are emitted before schema declarations when needed there.
//# Optional blocks are keyed by type name. schemac.h supplies the include guard.
//#opt SchemacArena
struct SchemacArena;

//#end
//#opt SchemacStr
// NUL-terminated decoded string. Null p means absent; nonnull p with n == 0
// means empty. Storage belongs to the input buffer or permanent arena.
struct SchemacStr { char *p; uint32_t n; };

//#end
//#opt SchemacBytes
// Decoded base64 bytes; may contain NULs.
struct SchemacBytes { unsigned char *p; uint32_t n; };

//#end
//#opt SchemacRaw
// Raw JSON span; valid while the input buffer remains valid.
struct SchemacRaw { const char *p; uint32_t n; };

//#end
