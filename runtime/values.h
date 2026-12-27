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
#ifndef SCHEMAC__STR
#define SCHEMAC__STR
// Decoded text, with p[n] a NUL past its end. Null p means absent; nonnull p
// with n == 0 means empty.
struct Str { char *p; uint32_t n; };
#endif

//#end
