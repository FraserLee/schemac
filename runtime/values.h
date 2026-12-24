//# Types are emitted before schema declarations when needed there.
//# Optional blocks are keyed by type name. Every header spells these alike,
//# so each is guarded: two headers in one unit define it once.
//#opt SchemacBytes
#ifndef SCHEMAC__BYTES
#define SCHEMAC__BYTES
// Decoded base64 bytes; may contain NULs.
struct SchemacBytes { unsigned char *p; uint32_t n; };
#endif

//#end
//#opt SchemacRaw
#ifndef SCHEMAC__RAW
#define SCHEMAC__RAW
// Raw JSON span; valid while the input buffer remains valid.
struct SchemacRaw { const char *p; uint32_t n; };
#endif

//#end
