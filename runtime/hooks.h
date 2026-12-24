//# Emitted with the prototypes, inside their extern "C" block.
// Caller-supplied failure hooks. Neither may return: longjmp or abort.
// Decoding passes where it failed; encoding names the invalid value or key.
[[noreturn]] void schemac_fail(const char *at, enum SchemacErr err);
[[noreturn]] void schemac_enc_fail(const char *what, enum SchemacErr err);
