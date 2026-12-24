//# Emitted with the prototypes, inside their extern "C" block.
// Caller-supplied. at is where decoding failed; what names the value or key.
[[noreturn]] void schemac_fail_hook(const char *at, enum SchemacErr err);
[[noreturn]] void schemac_enc_fail_hook(const char *what, enum SchemacErr err);
