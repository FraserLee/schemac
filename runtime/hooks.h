// at points to the decode error. what identifies the value or key.
[[noreturn]] void schemac_fail_hook(const char *at, enum SchemacErr err);
//#opt SCHEMAC__ENC_FAIL
[[noreturn]] void schemac_enc_fail_hook(const char *what, enum SchemacErr err);
//#end
