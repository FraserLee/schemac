// Both include orders must share Schemac__Dec and Arena.
#define SCHEMAC_DEFAULTS
#ifdef RUNTIME_FIRST
#include "runtime.h"
#include "gen.h"
#else
#define GEN_IMPLEMENTATION
#include "gen.h"
#include "runtime.h"
#endif

#include "check.h"

#include <stdlib.h>
#include <string.h>

void schemac_fail_hook(const char *at, enum SchemacErr err)    { (void)at; (void)err; abort(); }
void schemac_enc_fail_hook(const char *w, enum SchemacErr err) { (void)w; (void)err; abort(); }

#ifndef RUNTIME_FIRST
int main(void)
{
    struct Arena data = heap(), scratch = heap();
    char buf[] = "{\"name\":\"n\"}";
    struct GenLabelled v = {0};
    gen_decode_labelled(buf, sizeof buf - 1, &data, &scratch, &v);
    CHECK(strcmp(v.name, "n") == 0);

    char key[] = "\"k\":";
    struct Schemac__Dec d = schemac__dec(key, sizeof key - 1, &data, &scratch);
    const char *k = schemac__key(&d);
    CHECK(d.len == 1 && k[0] == 'k');

    heap_free(&data);
    heap_free(&scratch);
    return check_report();
}
#endif
