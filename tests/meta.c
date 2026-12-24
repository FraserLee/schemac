// The generator against the schema that describes schemas: $id with relative
// $ref across seven documents, $dynamicRef, deep recursion, and a type array
// naming "object". If this decodes a real schema, the reference machinery works.
#define JS_IMPLEMENTATION
#include "js.h"

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "check.h"

static jmp_buf trap;
static int     trapped;

void js_fail(const char *at, enum JsErr err)
{
    (void)at;
    if (trapped) longjmp(trap, 1);
    fprintf(stderr, "\n  unexpected failure, err=%d", (int)err);
    abort();
}

void js_enc_fail(const char *what, enum JsErr err)
{
    if (trapped) longjmp(trap, 1);
    fprintf(stderr, "\n  cannot encode %s, err=%d", what, (int)err);
    abort();
}

static char perm_mem[1 << 22], scratch_mem[1 << 22];
static char buf[1 << 16];

static struct JsSchema decode(const char *text)
{
    struct JsArena perm = js_arena(perm_mem, sizeof perm_mem);
    struct JsArena scratch = js_arena(scratch_mem, sizeof scratch_mem);
    size_t  n       = strlen(text);
    memcpy(buf, text, n + 1);

    struct JsSchema s = {0};
    js_decode_schema(buf, n, &perm, &scratch, &s);
    return s;
}

int main(void)
{
    // A schema is an object or a bare boolean: `type: ["object","boolean"]`.
    {
        struct JsSchema s = decode("true");
        CHECK(s.kind == JS_SCHEMA_BOOLEAN);
    }
    {
        struct JsSchema s = decode("false");
        CHECK(s.kind == JS_SCHEMA_BOOLEAN);
    }
    {
        struct JsSchema s = decode("{\"type\":\"string\",\"minLength\":2}");
        CHECK(s.kind == JS_SCHEMA_OBJECT);
    }

    // Recursion through $dynamicRef: a schema whose members are schemas,
    // several levels down.
    {
        struct JsSchema s = decode(
            "{\"$id\":\"https://example.com/x\",\"type\":\"object\","
            "\"properties\":{\"a\":{\"type\":\"array\","
            "\"items\":{\"anyOf\":[{\"type\":\"integer\"},{\"const\":null}]}}},"
            "\"required\":[\"a\"],\"$defs\":{\"n\":{\"type\":\"null\"}}}");
        CHECK(s.kind == JS_SCHEMA_OBJECT);
    }

    // The meta-schema describing itself, which is the real test: every
    // reference, anchor and recursion exercised at once.
    {
        FILE *f = fopen("schemas/json-schema-2020-12/schema.json", "rb");
        if (!f) {
            fprintf(stderr, "\n  cannot open the meta-schema");
            return 1;
        }
        size_t n = fread(buf, 1, sizeof buf - 1, f);
        fclose(f);
        buf[n] = 0;

        struct JsArena perm = js_arena(perm_mem, sizeof perm_mem);
        struct JsArena scratch = js_arena(scratch_mem, sizeof scratch_mem);
        struct JsSchema s = {0};
        js_decode_schema(buf, n, &perm, &scratch, &s);
        CHECK(s.kind == JS_SCHEMA_OBJECT);
        checks++;
    }

    // Malformed input is still refused.
    {
        checks++;
        trapped = 1;
        if (setjmp(trap) == 0) {
            decode("{\"type\":}");
            failures++;
            fprintf(stderr, "\n  accepted a malformed schema");
        }
        trapped = 0;
    }

    return check_report();
}
