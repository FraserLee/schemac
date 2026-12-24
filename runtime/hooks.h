//# Emitted with the prototypes, inside their extern "C" block.
// Caller-supplied decode failure hook. Must longjmp or abort to stop decoding.
// at identifies the failure location; encoding uses the separate hook below.
void schemac_fail(const char *at, enum SchemacErr err);

// Like schemac_fail, this hook must not return normally.
// what names the invalid value or key.
void schemac_enc_fail(const char *what, enum SchemacErr err);
