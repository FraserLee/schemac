//# Guard each type separately so generated headers can share it.
//#opt Bytes
#ifndef SCHEMAC__BYTES
#define SCHEMAC__BYTES
// Decoded base64 data may contain NUL bytes.
struct Bytes { unsigned char *p; uint32_t n; };
#endif

//#end
//#opt Raw
#ifndef SCHEMAC__RAW
#define SCHEMAC__RAW
// Raw JSON borrows the input buffer.
struct Raw { const char *p; uint32_t n; };
#endif

//#end
//#opt Str
//# Kept only when a type holds one. Any other header leaves it to shared.h.
#if !defined SCHEMAC__STR && !defined SCHEMAC__SHARED
#define SCHEMAC__STR
// Decoded text; may contain NULs. p[n] is one more, and null p means absent.
struct Str { char *p; uint32_t n; };
#endif

//#end
