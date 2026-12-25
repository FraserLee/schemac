// The standalone runtime and a generated header in one unit, in either order.
// They spell the names they share alike, so whichever comes first defines them.
#ifdef RUNTIME_FIRST
#include "defaults.h"
#include "ex.h"
#else
#define EX_IMPLEMENTATION
#define SCHEMAC_DEFAULTS
#include "ex.h"
#include "defaults.h"
#endif

#include "check.h"

#include <stdlib.h>
#include <string.h>

void schemac_fail_hook(const char *at, enum SchemacErr err)    { (void)at; (void)err; abort(); }
void schemac_enc_fail_hook(const char *w, enum SchemacErr err) { (void)w; (void)err; abort(); }

#ifndef RUNTIME_FIRST
int main(void)
{
    struct Arena perm = heap(), scratch = heap();
    char buf[] = "{\"name\":\"n\"}";
    struct ExLabelled v = {0};
    ex_decode_labelled(buf, sizeof buf - 1, &perm, &scratch, &v);
    CHECK(strcmp(v.name, "n") == 0);

    // The runtime's own decoder reads into the same struct Str and Arena.
    char key[] = "\"k\"";
    struct Schemac__Dec d;
    schemac__dec_init(&d, key, sizeof key - 1, &perm, &scratch);
    struct Str k = schemac__key(&d);
    CHECK(k.n == 1 && k.p[0] == 'k');

    heap_free(&perm);
    heap_free(&scratch);
    return check_report();
}
#endif
