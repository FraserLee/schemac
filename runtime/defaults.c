#include "schemac.c"

void schemac_fail_hook(const char *at, enum SchemacErr err) {
    fprintf(stderr, "schemac: decode failed at %p, error %d\n",
            (const void *)at, (int)err);
    abort();
}

void schemac_enc_fail_hook(const char *what, enum SchemacErr err) {
    const char *why = err == SCHEMAC_ERR_DEPTH ? "nested too deep" : "nothing set";
    if (err == SCHEMAC_ERR_SYNTAX)    why = "not well-formed JSON";
//#opt SCHEMAC_ERR_RANGE
    if (err == SCHEMAC_ERR_RANGE)     why = "JSON cannot spell it";
//#end
//#opt SCHEMAC_ERR_DUPLICATE
    if (err == SCHEMAC_ERR_DUPLICATE) why = "would be written twice";
//#end
    fprintf(stderr, "schemac: cannot encode %s: %s\n", what, why);
    abort();
}
