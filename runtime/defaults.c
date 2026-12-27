#include "schemac.c"

void schemac_fail_hook(const char *at, enum SchemacErr err) {
    fprintf(stderr, "schemac: decode failed at %p, error %d\n",
            (const void *)at, (int)err);
    abort();
}
