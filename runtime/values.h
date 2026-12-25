//# Types are emitted before schema declarations when needed there.
//# Optional blocks are keyed by type name. Every header spells these alike,
//# so each is guarded: two headers in one unit define it once.
//#opt Bytes
#ifndef SCHEMAC__BYTES
#define SCHEMAC__BYTES
// Decoded base64 bytes; may contain NULs.
struct Bytes { unsigned char *p; uint32_t n; };
#endif

//#end
//#opt Raw
#ifndef SCHEMAC__RAW
#define SCHEMAC__RAW
// Raw JSON span; valid while the input buffer remains valid.
struct Raw { const char *p; uint32_t n; };
#endif

//#end
