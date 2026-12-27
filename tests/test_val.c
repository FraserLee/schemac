// Differential test for the span validators: for every document, the
// validator's verdict must equal whether the decoder accepts it, but for those
// in `wider`, and the span must come back byte for byte as it went in.

// VtEither's branches are alike, so the decoder has to be told which to take.
// Declare the callback before the header; define it after the branch constants.
// It reads the first byte of the member's value, while the validator reaches its
// own verdict by trying both branches -- which is what the comparison is for.
int choose_either(const char *span, unsigned n);
#define VT_CHOOSE_EITHER(span, d) choose_either((span).p, (span).n)

#define VT_IMPLEMENTATION
#define MV_IMPLEMENTATION
#include "vt.h"
#include "mv.h"

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "check.h"

int choose_either(const char *span, unsigned n)
{
    const char *c = memchr(span, ':', n);
    if (!c) return VT_EITHER_EITHER_ALT; // no member to go on; either will do
    // The constants follow the schema, so ALT is the string and ALT_2 the integer.
    for (c++; c < span + n && (*c == ' ' || *c == '\t' || *c == '\n'); c++) {}
    return c < span + n && *c == '"' ? VT_EITHER_EITHER_ALT
                                     : VT_EITHER_EITHER_ALT_2;
}

// The headers carry a validator for every definition, because val_emit asked
// for them, with the runtime helpers those keep: the test runs what ships.
struct ValCase {
    const char *name;
    bool      (*val)(const char *p, uint32_t n, struct Arena *s);
    void      (*dec)(char *buf, size_t n);
};

static char val_perm[1 << 20], val_scratch[1 << 20];

#include "vt_val.inc"
#include "mv_val.inc"

// --- hooks -------------------------------------------------------------------

static jmp_buf trap;
static int     trapped;

[[noreturn]] static void fail(void)
{
    if (trapped) longjmp(trap, 1);
    fprintf(stderr, "\n  a decode failed with nothing to catch it");
    abort();
}

void schemac_vt_fail_hook(const char *at, enum VtErr err) { (void)at; (void)err; fail(); }
void schemac_mv_fail_hook(const char *at, enum MvErr err) { (void)at; (void)err; fail(); }
void schemac_vt_enc_fail_hook(const char *w, enum VtErr e) { (void)w; (void)e; abort(); }
void schemac_mv_enc_fail_hook(const char *w, enum MvErr e) { (void)w; (void)e; abort(); }

// --- the comparison ----------------------------------------------------------

static const struct ValCase *find(const char *name)
{
    for (size_t i = 0; i < sizeof vt_cases / sizeof *vt_cases; i++)
        if (strcmp(vt_cases[i].name, name) == 0) return &vt_cases[i];
    for (size_t i = 0; i < sizeof mv_cases / sizeof *mv_cases; i++)
        if (strcmp(mv_cases[i].name, name) == 0) return &mv_cases[i];
    fprintf(stderr, "\n  no case named %s\n", name);
    exit(1);
}

static char seen[1 << 16], torn[1 << 16];
static int  accepted;

// The decoder terminates strings and decodes base64 in place, so it reads a
// copy of its own.
static bool decodes(const struct ValCase *c, const char *json, size_t n)
{
    memcpy(torn, json, n);
    bool ok = false;
    trapped = 1;
    if (setjmp(trap) == 0) {
        c->dec(torn, n);
        ok = true;
    }
    trapped = 0;
    accepted += ok;
    return ok;
}

// Validating must leave the span as it found it.
// A validator borrows scratch for an escaped string a pattern must read, and
// hands it back.
static char val_borrow[1 << 16];

static bool validates(const struct ValCase *c, const char *json, size_t n)
{
    memcpy(seen, json, n);
    struct Arena s  = arena(val_borrow, sizeof val_borrow);
    bool         ok = c->val(seen, (uint32_t)n, &s);
    if (memcmp(seen, json, n) != 0) {
        failures++;
        fprintf(stderr, "\n  %s: validating wrote to the span: %.*s",
                c->name, (int)n, json);
    }
    if (s.beg != val_borrow) {
        failures++;
        fprintf(stderr, "\n  %s: validating kept %d bytes of scratch: %.*s",
                c->name, (int)(s.beg - val_borrow), (int)n, json);
    }
    return ok;
}

static void differ(const char *type, const char *json, size_t n)
{
    const struct ValCase *c = find(type);

    checks++;
    bool valid   = validates(c, json, n);
    bool decoded = decodes(c, json, n);
    if (valid != decoded) {
        failures++;
        fprintf(stderr, "\n  %s: the validator %s and the decoder %s: %.*s",
                type, valid ? "accepted" : "rejected",
                decoded ? "accepted" : "rejected",
                n > 120 ? 120 : (int)n, json);
    }
}

static void differ_cstr(const char *type, const char *json)
{
    differ(type, json, strlen(json));
}

// Where the decoder decides nothing, there is nothing to agree with: say what
// the validator must answer, and pin what the decoder does instead.
static void expect(const char *type, const char *json, bool want, bool decoded)
{
    const struct ValCase *c = find(type);
    size_t                n = strlen(json);

    checks++;
    if (validates(c, json, n) != want) {
        failures++;
        fprintf(stderr, "\n  %s: the validator should have %s: %s",
                type, want ? "accepted" : "rejected", json);
    }
    checks++;
    if (decodes(c, json, n) != decoded) {
        failures++;
        fprintf(stderr, "\n  %s: the decoder should have %s: %s",
                type, decoded ? "accepted" : "rejected", json);
    }
}

// --- the corpus --------------------------------------------------------------

// Documents a schema admits and its decoder cannot take: a decoder fills every
// position of a tuple, commits to one branch, and compares a tag as written.
static const struct { const char *type, *json; } wider[] = {
    {"VtPair", "[\"a\"]"},
    {"VtPair", "[]"},
    {"VtFixed", "[\"a\"]"},
    {"VtTagged", "{\"kind\":\"te\\u0078t\",\"text\":\"x\"}"},
    {"VtUOne", "{\"a\":1,\"b\":\"s\"}"},
    {"MvPrimitiveSchemaDefinition", "{\"type\":\"string\"}"},
    {"MvPrimitiveSchemaDefinition", "{\"type\":\"number\"}"},
    {"MvPrimitiveSchemaDefinition", "{\"type\":\"boolean\"}"},
    {"MvPrimitiveSchemaDefinition", "{\"type\":\"string\",\"enum\":[\"a\"]}"},
    {"MvJSONRPCMessage", "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{},"
                         "\"error\":{\"code\":1,\"message\":\"x\"}}"},
};

static const struct { const char *type, *json; } corpus[] = {
    // --- well formed, and not -------------------------------------------
    {"VtScalars", "{}"},
    {"VtScalars", "  {  }  "},
    {"VtScalars", "{"},
    {"VtScalars", "}"},
    {"VtScalars", ""},
    {"VtScalars", "   "},
    {"VtScalars", "[]"},
    {"VtScalars", "null"},
    {"VtScalars", "{\"flag\":}"},
    {"VtScalars", "{\"flag\" true}"},
    {"VtScalars", "{flag:true}"},
    {"VtScalars", "{\"flag\":true,}"},
    {"VtScalars", "{,}"},
    {"VtScalars", "{\"flag\":true"},
    {"VtScalars", "{\"flag\":true}}"},
    {"VtScalars", "{\"flag\":true} "},
    {"VtScalars", "{\"flag\":true} x"},
    {"VtScalars", "{\"flag\":true}{}"},
    {"VtScalars", "{\"flag\":true,\"flag\":false}"},
    {"VtScalars", "{\"flag\":true,\"unknown\":[1,{\"a\":null}]}"},
    {"VtScalars", "{\"unknown\":[1,}"},

    // --- scalars at the wrong type --------------------------------------
    {"VtScalars", "{\"flag\":true}"},
    {"VtScalars", "{\"flag\":false}"},
    {"VtScalars", "{\"flag\":\"true\"}"},
    {"VtScalars", "{\"flag\":1}"},
    {"VtScalars", "{\"flag\":tru}"},
    {"VtScalars", "{\"flag\":truex}"},
    {"VtScalars", "{\"count\":0}"},
    {"VtScalars", "{\"count\":-7}"},
    {"VtScalars", "{\"count\":007}"},
    {"VtScalars", "{\"count\":01}"},
    {"VtScalars", "{\"count\":1.5}"},
    {"VtScalars", "{\"count\":1e3}"},
    {"VtScalars", "{\"count\":\"1\"}"},
    {"VtScalars", "{\"count\":+1}"},
    {"VtScalars", "{\"count\":-}"},
    {"VtScalars", "{\"count\":9223372036854775807}"},
    {"VtScalars", "{\"count\":9223372036854775808}"},
    {"VtScalars", "{\"count\":-9223372036854775808}"},
    {"VtScalars", "{\"count\":-9223372036854775809}"},
    {"VtScalars", "{\"count\":99999999999999999999999}"},
    {"VtScalars", "{\"small\":2147483647}"},
    {"VtScalars", "{\"small\":2147483648}"},
    {"VtScalars", "{\"small\":-2147483648}"},
    {"VtScalars", "{\"small\":-2147483649}"},
    {"VtScalars", "{\"ticket\":4294967295}"},
    {"VtScalars", "{\"ticket\":4294967296}"},
    {"VtScalars", "{\"ticket\":-1}"},
    {"VtScalars", "{\"huge\":18446744073709551615}"},
    {"VtScalars", "{\"huge\":18446744073709551616}"},
    {"VtScalars", "{\"ratio\":1.5}"},
    {"VtScalars", "{\"ratio\":-0.0}"},
    {"VtScalars", "{\"ratio\":1e308}"},
    {"VtScalars", "{\"ratio\":1e309}"},
    {"VtScalars", "{\"ratio\":1.}"},
    {"VtScalars", "{\"ratio\":.5}"},
    {"VtScalars", "{\"ratio\":1e}"},
    {"VtScalars", "{\"ratio\":1e+}"},
    {"VtScalars", "{\"ratio\":1E-3}"},
    {"VtScalars", "{\"ratio\":\"1.5\"}"},
    {"VtScalars", "{\"single\":0.5}"},
    {"VtScalars", "{\"nothing\":null}"},
    {"VtScalars", "{\"nothing\":0}"},
    {"VtScalars", "{\"nothing\":nul}"},
    {"VtScalars", "{\"any\":{\"deep\":[1,2,{\"x\":null}]}}"},
    {"VtScalars", "{\"any\":[1,]}"},
    {"VtScalars", "{\"any\":tru}"},
    {"VtScalars", "{\"any\":\"\\u0041\"}"},
    {"VtScalars", "{\"any\":01}"},

    // --- strings --------------------------------------------------------
    {"VtScalars", "{\"name\":\"\"}"},
    {"VtScalars", "{\"name\":\"plain\"}"},
    {"VtScalars", "{\"name\":\"tab\\there\"}"},
    {"VtScalars", "{\"name\":\"\\u00e9\"}"},
    {"VtScalars", "{\"name\":\"\\ud83d\\ude00\"}"},
    {"VtScalars", "{\"name\":\"\\ud83d\"}"},
    {"VtScalars", "{\"name\":\"\\udc00\"}"},
    {"VtScalars", "{\"name\":\"\\u00zz\"}"},
    {"VtScalars", "{\"name\":\"\\q\"}"},
    {"VtScalars", "{\"name\":\"\\\"}"},
    {"VtScalars", "{\"name\":\"unterminated}"},
    {"VtScalars", "{\"name\":\"caf\xc3\xa9\"}"},
    {"VtScalars", "{\"name\":\"bad\xc3\"}"},
    {"VtScalars", "{\"name\":\"bad\xff\xfe\"}"},
    {"VtScalars", "{\"name\":\"over\xc0\x80\"}"},
    {"VtScalars", "{\"name\":\"nul\\u0000here\"}"},
    {"VtScalars", "{\"na\\u006de\":\"escaped key\"}"},

    // --- bounds ---------------------------------------------------------
    {"VtLimits", "{\"score\":1}"},
    {"VtLimits", "{\"score\":10}"},
    {"VtLimits", "{\"score\":0}"},
    {"VtLimits", "{\"score\":11}"},
    {"VtLimits", "{\"score\":5,\"even\":4}"},
    {"VtLimits", "{\"score\":5,\"even\":5}"},
    {"VtLimits", "{\"score\":5,\"even\":0}"},
    {"VtLimits", "{\"score\":5,\"half\":0.5}"},
    {"VtLimits", "{\"score\":5,\"half\":0}"},
    {"VtLimits", "{\"score\":5,\"half\":10}"},
    {"VtLimits", "{\"score\":5,\"half\":9.5}"},
    {"VtLimits", "{\"score\":5,\"half\":0.25}"},
    {"VtLimits", "{\"score\":5,\"narrow\":-5}"},
    {"VtLimits", "{\"score\":5,\"narrow\":-6}"},
    {"VtLimits", "{\"score\":5,\"narrow\":5}"},
    {"VtLimits", "{\"score\":5,\"narrow\":6}"},
    {"VtLimits", "{\"score\":5,\"label\":\"ab\"}"},
    {"VtLimits", "{\"score\":5,\"label\":\"a\"}"},
    {"VtLimits", "{\"score\":5,\"label\":\"abcde\"}"},
    {"VtLimits", "{\"score\":5,\"label\":\"abcdef\"}"},
    {"VtLimits", "{\"score\":5,\"label\":\"caf\xc3\xa9s\"}"},
    {"VtLimits", "{\"score\":5,\"label\":\"caf\xc3\xa9st\"}"},
    {"VtLimits", "{\"score\":5,\"label\":\"\\u00e9\\u00e9\"}"},
    {"VtLimits", "{\"score\":5,\"label\":\"\\u0000\"}"},
    {"VtLimits", "{\"score\":5,\"blob\":\"aGk=\"}"},
    {"VtLimits", "{\"score\":5,\"blob\":\"aGk?\"}"},
    {"VtLimits", "{\"score\":5,\"blob\":\"\\u0041GU=\"}"},
    {"VtLimits", "{\"score\":5,\"colour\":\"red\"}"},
    {"VtLimits", "{\"score\":5,\"colour\":\"blue\"}"},
    {"VtLimits", "{\"score\":5,\"colour\":\"caf\xc3\xa9\"}"},
    {"VtLimits", "{\"score\":5,\"colour\":\"caf\\u00e9\"}"},
    {"VtLimits", "{\"score\":5,\"colour\":\"\"}"},
    {"VtLimits", "{\"score\":5,\"colour\":1}"},
    {"VtLimits", "{\"even\":2}"},
    {"VtLimits", "{}"},

    // --- object shapes --------------------------------------------------
    {"VtClosed", "{\"a\":\"x\"}"},
    {"VtClosed", "{\"a\":\"x\",\"b\":1}"},
    {"VtClosed", "{\"a\":\"x\",\"c\":1}"},
    {"VtClosed", "{\"b\":1}"},
    {"VtClosed", "{\"a\":1}"},
    {"VtClosed", "{\"a\":\"x\",\"a\":\"y\"}"},
    {"VtExtras", "{\"name\":\"x\"}"},
    {"VtExtras", "{\"name\":\"x\",\"n\":1}"},
    {"VtExtras", "{\"name\":\"x\",\"n\":\"1\"}"},
    {"VtExtras", "{\"n\":1}"},
    {"VtExtras", "{\"name\":\"x\",\"n\":1,\"n\":2}"},
    {"VtRetained", "{\"a\":\"x\"}"},
    {"VtRetained", "{\"a\":\"x\",\"b\":[1,{\"c\":null}]}"},
    {"VtRetained", "{\"a\":1}"},
    {"VtRetained", "{\"b\":[1,]}"},
    {"VtRetained", "{}"},
    {"VtCounted", "{\"a\":\"x\"}"},
    {"VtCounted", "{\"a\":\"x\",\"b\":1}"},
    {"VtCounted", "{\"a\":\"x\",\"b\":1,\"c\":2}"},
    {"VtCounted", "{\"a\":\"x\",\"b\":1,\"c\":2,\"d\":3}"},
    {"VtCounted", "{}"},
    {"VtDeps", "{}"},
    {"VtDeps", "{\"expiry\":\"x\"}"},
    {"VtDeps", "{\"card\":\"x\"}"},
    {"VtDeps", "{\"card\":\"x\",\"expiry\":\"y\"}"},
    {"VtDeps", "{\"card\":\"x\",\"expiry\":\"y\",\"holder\":\"z\"}"},
    {"VtDeps", "{\"card\":\"x\",\"holder\":\"z\"}"},
    {"VtMaybes", "{\"needed\":1}"},
    {"VtMaybes", "{\"needed\":null}"},
    {"VtMaybes", "{\"needed\":\"1\"}"},
    {"VtMaybes", "{\"member\":null,\"needed\":1}"},
    {"VtMaybes", "{\"member\":\"x\",\"needed\":1}"},
    {"VtMaybes", "{\"member\":1,\"needed\":1}"},
    {"VtMaybes", "{\"member\":null}"},

    // --- arrays, tuples and maps ----------------------------------------
    {"VtItems", "[1]"},
    {"VtItems", "[1,2,3]"},
    {"VtItems", "[]"},
    {"VtItems", "[1,2,3,4]"},
    {"VtItems", "[1,\"2\"]"},
    {"VtItems", "[1,]"},
    {"VtItems", "[,1]"},
    {"VtItems", "[1 2]"},
    {"VtItems", "[1,2"},
    {"VtItems", "{}"},
    {"VtItems", " [ 1 , 2 ] "},
    {"VtItems", "[1][]"},
    {"VtPair", "[\"a\",1]"},
    {"VtPair", "[\"a\",1,true]"},
    {"VtPair", "[\"a\",1,true,false]"},
    {"VtPair", "[\"a\",1,1]"},
    {"VtPair", "[1,\"a\"]"},
    {"VtPair", "[\"a\",1,]"},
    {"VtFixed", "[\"a\",1]"},
    {"VtFixed", "[\"a\",1,true]"},
    {"VtTable", "{}"},
    {"VtTable", "{\"a\":1}"},
    {"VtTable", "{\"a\":1,\"b\":2}"},
    {"VtTable", "{\"a\":1,\"a\":2}"},
    {"VtTable", "{\"a\":\"1\"}"},
    {"VtTable", "{\"a\":1,}"},
    {"VtTable", "[]"},

    // --- unions ---------------------------------------------------------
    {"VtTagged", "{\"kind\":\"text\",\"text\":\"x\"}"},
    {"VtTagged", "{\"kind\":\"number\",\"size\":1}"},
    {"VtTagged", "{\"kind\":\"text\",\"size\":1}"},
    {"VtTagged", "{\"kind\":\"other\",\"text\":\"x\"}"},
    {"VtTagged", "{\"text\":\"x\"}"},
    {"VtTagged", "{\"kind\":1,\"text\":\"x\"}"},
    {"VtTagged", "[]"},
    {"VtShaped", "{\"left\":\"x\"}"},
    {"VtShaped", "{\"right\":1}"},
    {"VtShaped", "{\"left\":\"x\",\"right\":1}"},
    {"VtShaped", "{}"},
    {"VtShaped", "{\"left\":1}"},
    {"VtMixed", "{\"one\":\"x\"}"},
    {"VtMixed", "{\"one\":1}"},
    {"VtMixed", "{\"one\":null}"},
    {"VtMixed", "{\"one\":{\"boxed\":\"x\"}}"},
    {"VtMixed", "{\"one\":{\"boxed\":1}}"},
    {"VtMixed", "{\"one\":{}}"},
    {"VtMixed", "{\"one\":true}"},
    {"VtMixed", "{\"one\":[]}"},
    {"VtMixed", "{}"},

    // --- recursion and raw ----------------------------------------------
    {"VtTree", "{\"name\":\"root\"}"},
    {"VtTree", "{\"name\":\"root\",\"children\":[]}"},
    {"VtTree", "{\"name\":\"root\",\"children\":[{\"name\":\"a\"}]}"},
    {"VtTree", "{\"name\":\"root\",\"children\":[{\"name\":\"a\","
               "\"children\":[{\"name\":\"b\"}]}]}"},
    {"VtTree", "{\"name\":\"root\",\"children\":[{\"children\":[]}]}"},
    {"VtTree", "{\"children\":[]}"},
    {"VtRaws", "{\"body\":null}"},
    {"VtRaws", "{\"body\":{\"any\":[1,2,\"three\"]}}"},
    {"VtRaws", "{\"body\":\"\xc3\xa9\"}"},
    {"VtRaws", "{\"body\":{\"a\":}}"},
    {"VtRaws", "{\"body\":[1,2,]}"},
    {"VtRaws", "{\"body\":00}"},
    {"VtRaws", "{}"},

    // --- patterns, over the decoded text --------------------------------
    {"VtPatterned", "{}"},
    {"VtPatterned", "{\"slug\":\"abc\"}"},
    {"VtPatterned", "{\"slug\":\"\"}"},
    {"VtPatterned", "{\"slug\":\"ABC\"}"},
    {"VtPatterned", "{\"slug\":\"ab1\"}"},
    {"VtPatterned", "{\"slug\":\"ab\\nc\"}"},
    {"VtPatterned", "{\"slug\":\"a\\u0062c\"}"},
    {"VtPatterned", "{\"slug\":\"\\u0041bc\"}"},
    {"VtPatterned", "{\"slug\":\"caf\\u00e9\"}"},
    {"VtPatterned", "{\"slug\":\"caf\xc3\xa9\"}"},
    {"VtPatterned", "{\"slug\":1}"},
    {"VtPatterned", "{\"again\":\"abc\",\"slug\":\"abc\"}"},
    {"VtPatterned", "{\"again\":\"ABC\"}"},
    {"VtPatterned", "{\"upper\":\"A\"}"},
    {"VtPatterned", "{\"upper\":\"\\u0041\"}"},
    {"VtPatterned", "{\"upper\":\"a\"}"},
    {"VtPatterned", "{\"upper\":\"AA\"}"},
    {"VtPatterned", "{\"upper\":\"\\u0041\\u0041\"}"},
    {"VtPatterned", "{\"within\":\"foo\"}"},
    {"VtPatterned", "{\"within\":\"f\\u006fo\"}"},
    {"VtPatterned", "{\"within\":\"xxooxx\"}"},
    {"VtPatterned", "{\"within\":\"fo\"}"},
    {"VtPatterned", "{\"within\":\"\"}"},
    {"VtPatterned", "{\"bounded\":\"abc\"}"},
    {"VtPatterned", "{\"bounded\":\"a\"}"},
    {"VtPatterned", "{\"bounded\":\"abcde\"}"},
    {"VtPatterned", "{\"bounded\":\"ABC\"}"},
    {"VtPatterned", "{\"bounded\":\"\\u0061\\u0062\"}"},
    {"VtPatterned", "{\"slug\":\"a\\u0000b\"}"},
    // An escape ahead of a \u0000, which the decoder keeps in six bytes and so
    // copies over ground it has already shortened
    {"VtPatterned", "{\"slug\":\"\\n\\u0000\"}"},
    {"VtPatterned", "{\"slug\":\"\\u0062\\u0000a\"}"},
    {"VtPatterned", "{\"within\":\"\\n\\u0000oo\"}"},
    {"VtPatterned", "{\"slug\":\"a\\\\b\"}"},
    {"VtPatterned", "{\"within\":\"oo\\u0000\"}"},
    {"VtPatterned", "{\"within\":\"o\\u0000o\"}"},
    {"VtPatterned", "{\"within\":\"oo\\ud83d\\ude00\"}"},
    {"VtPatterned", "{\"within\":\"\\ud83d\\ude00oo\"}"},
    {"VtPatterned", "{\"within\":\"\\ud83d\"}"},

    // --- base64, bounded by the length of the encoded text --------------
    {"VtBlobs", "{\"small\":\"aGk=\"}"},
    {"VtBlobs", "{\"small\":\"aGkh\"}"},
    {"VtBlobs", "{\"small\":\"\\u0041GU=\"}"},
    {"VtBlobs", "{\"small\":\"aGk\"}"},
    {"VtBlobs", "{\"small\":\"\\u0041GU\"}"},
    {"VtBlobs", "{\"small\":\"\"}"},
    {"VtBlobs", "{\"small\":\"aGkhaGkh\"}"},
    {"VtBlobs", "{\"small\":\"aGkhaGkhY\"}"},
    {"VtBlobs", "{\"small\":\"=====\"}"},
    {"VtBlobs", "{\"small\":\"aGk?\"}"},
    {"VtBlobs", "{\"small\":\"caf\\u00e9\"}"},
    {"VtBlobs", "{\"exact\":\"aGk=\"}"},
    {"VtBlobs", "{\"exact\":\"aGkhaGk=\"}"},
    {"VtBlobs", "{\"exact\":\"aGk\"}"},
    {"VtBlobs", "{\"least\":\"a\"}"},
    {"VtBlobs", "{\"least\":\"\\u0061\"}"},
    {"VtBlobs", "{\"least\":\"\"}"},
    {"VtBlobs", "{\"least\":\"caf\\u00e9\"}"},
    {"VtBlobs", "{}"},

    // --- patternProperties, routed by the decoded key ------------------
    {"VtRouted", "{}"},
    {"VtRouted", "{\"id\":\"a\"}"},
    {"VtRouted", "{\"id\":1}"},
    {"VtRouted", "{\"id\":\"a\",\"id\":\"b\"}"},
    {"VtRouted", "{\"x-a\":\"s\"}"},
    {"VtRouted", "{\"x-a\":1}"},
    {"VtRouted", "{\"x-\":\"\"}"},
    {"VtRouted", "{\"X-a\":\"s\"}"},
    {"VtRouted", "{\"X-a\":true}"},
    {"VtRouted", "{\"ax-\":\"s\"}"},
    {"VtRouted", "{\"x-a\":\"s\",\"x-a\":\"t\"}"},
    // ^x- and ^x-n both match; the first takes the member
    {"VtRouted", "{\"x-n1\":\"s\"}"},
    {"VtRouted", "{\"x-n1\":1}"},
    {"VtRouted", "{\"a-n\":1}"},
    {"VtRouted", "{\"a-n\":\"s\"}"},
    {"VtRouted", "{\"other\":true}"},
    {"VtRouted", "{\"other\":\"s\"}"},
    {"VtRouted", "{\"id\":\"a\",\"x-a\":\"b\",\"z\":false,\"q-n\":3}"},
    {"VtRouted", "{\"\\u0078-a\":\"s\"}"},
    {"VtRouted", "{\"\\u0078-a\":true}"},
    {"VtRouted", "{\"x-\\u006e\":2}"},
    {"VtRouted", "{\"q\\u002dn\":2}"},
    {"VtRouted", "{\"q\\u002dn\":false}"},
    {"VtRouted", "{\"x-a\":}"},
    {"VtRouted", "{\"x-a\":\"s\",}"},
    // every matching pattern holds, a declared name's member included
    {"VtOverlapped", "{\"id\":\"ab\"}"},
    {"VtOverlapped", "{\"id\":\"a\"}"},
    {"VtOverlapped", "{\"id\":\"abcd\"}"},
    {"VtOverlapped", "{\"id\":1}"},
    {"VtOverlapped", "{\"ixd\":\"ab\"}"},
    {"VtOverlapped", "{\"ixd\":\"a\"}"},
    {"VtOverlapped", "{\"ixd\":\"abcd\"}"},
    {"VtOverlapped", "{\"\\u0069xd\":\"ab\"}"},
    {"VtOverlapped", "{\"\\u0069xd\":\"a\"}"},
    {"VtOverlapped", "{\"ix\\u0064\":\"abcd\"}"},
    {"VtOverlapped", "{\"zd\":\"a\"}"},
    {"VtOverlapped", "{\"zd\":\"ab\"}"},
    {"VtOverlapped", "{\"iz\":\"abcd\"}"},
    {"VtOverlapped", "{\"q\":true}"},
    {"VtOverlapped", "{\"q\":\"s\"}"},
    {"VtOverlapped", "{\"id\":\"ab\",\"ixd\":\"cd\",\"zd\":\"ef\",\"q\":false}"},
    {"VtOverlapped", "{\"id\":\"ab\",\"ixd\":\"c\"}"},
    // propertyNames, over each key as written
    {"VtNamed", "{}"},
    {"VtNamed", "{\"id\":\"x\"}"},
    {"VtNamed", "{\"id\":\"x\",\"abcd\":1}"},
    {"VtNamed", "{\"abcde\":1}"},
    {"VtNamed", "{\"Ab\":1}"},
    {"VtNamed", "{\"\\u0061b\":[1]}"},
    {"VtNamed", "{\"\\u0041b\":[1]}"},
    {"VtNamed", "{\"a\\nb\":1}"},
    {"VtNamed", "{\"\":1}"},
    {"VtNamed", "{\"id\":1,\"ab\":1}"},
    {"VtNamed", "{\"ab\":{\"NOT\":1}}"},
    {"VtNamed", "[]"},
    {"VtListed", "{\"bag\":{}}"},
    {"VtListed", "{\"bag\":{\"a\":1,\"b\":[2]}}"},
    {"VtListed", "{\"bag\":{\"a\":1,\"c\":2}}"},
    {"VtListed", "{\"bag\":{\"\\u0062\":null}}"},
    {"VtListed", "{\"bag\":{\"a\":1,}}"},
    {"VtListed", "{\"bag\":[\"c\"]}"},
    {"VtNameless", "{}"},
    {"VtNameless", "{\"a\":1}"},
    {"VtNameless", "{\"b\":1}"},
    {"VtFenced", "{}"},
    {"VtFenced", "{\"id\":\"a\"}"},
    {"VtFenced", "{\"x-a\":1}"},
    {"VtFenced", "{\"x-a\":\"s\"}"},
    {"VtFenced", "{\"y\":1}"},
    {"VtFenced", "{\"\\u0078-b\":2}"},
    {"VtFenced", "{\"\\u0079-b\":2}"},
    {"VtFenced", "{\"id\":\"a\",\"zz\":1}"},
    {"VtRetained", "{\"x-a\":1,\"other\":[1,{\"b\":null}]}"},
    {"VtRetained", "{\"x-a\":\"s\"}"},
    {"VtRetained", "{\"other\":\"anything\"}"},
    {"VtRetained", "{\"id\":\"a\",\"\\u0078-q\":2}"},
    {"VtRetained", "{\"id\":\"a\",\"\\u0078-q\":\"s\"}"},
    {"VtRetained", "{\"other\":[1,}"},
    {"VtLexicon", "{}"},
    {"VtLexicon", "{\"abc\":1}"},
    {"VtLexicon", "{\"abc\":\"s\"}"},
    {"VtLexicon", "{\"ABC\":1}"},
    {"VtLexicon", "{\"a1\":1}"},
    {"VtLexicon", "{\"\":1}"},
    {"VtLexicon", "{\"\\u0061bc\":1}"},
    {"VtLexicon", "{\"\\u0041bc\":1}"},
    {"VtLexicon", "{\"abc\":1,\"Q\":2}"},
    {"VtLexicon", "{\"abc\":1,\"def\":2}"},
    {"VtSieved", "{}"},
    {"VtSieved", "{\"abc\":1}"},
    {"VtSieved", "{\"abc\":\"s\"}"},
    {"VtSieved", "{\"ABC\":\"anything\"}"},
    {"VtSieved", "{\"ABC\":[1,}"},
    {"VtSieved", "{\"a\\u0062\":2}"},
    {"VtSieved", "{\"a\\u0062\":\"s\"}"},
    {"VtSieved", "{\"ABC\":1,\"abc\":\"x\"}"},
    {"VtSieved", "{\"ABC\":1,\"abc\":2}"},

    // --- const and enum, where a C type holds the value -----------------
    {"VtChosen", "{}"},
    {"VtChosen", "{\"grade\":1}"},
    {"VtChosen", "{\"grade\":3}"},
    {"VtChosen", "{\"grade\":0}"},
    {"VtChosen", "{\"grade\":4}"},
    {"VtChosen", "{\"grade\":1.0}"},
    {"VtChosen", "{\"grade\":\"1\"}"},
    {"VtChosen", "{\"rate\":0.5}"},
    {"VtChosen", "{\"rate\":1.5}"},
    {"VtChosen", "{\"rate\":0.50}"},
    {"VtChosen", "{\"rate\":5e-1}"},
    {"VtChosen", "{\"rate\":1}"},
    {"VtChosen", "{\"rate\":0}"},
    {"VtChosen", "{\"rate\":1e400}"},
    {"VtChosen", "{\"rate\":-0.5}"},
    {"VtChosen", "{\"grade\":99999999999999999999}"},
    {"VtChosen", "{\"fixed\":7}"},
    {"VtChosen", "{\"fixed\":8}"},
    {"VtChosen", "{\"fixed\":7.0}"},
    {"VtChosen", "{\"fixed\":-7}"},
    {"VtChosen", "{\"narrow\":-1}"},
    {"VtChosen", "{\"narrow\":2147483647}"},
    {"VtChosen", "{\"narrow\":2147483648}"},
    {"VtChosen", "{\"narrow\":0}"},
    {"VtChosen", "{\"banded\":4}"},
    {"VtChosen", "{\"banded\":6}"},
    {"VtChosen", "{\"banded\":2}"},
    {"VtChosen", "{\"banded\":5}"},
    {"VtChosen", "{\"on\":true}"},
    {"VtChosen", "{\"on\":false}"},
    {"VtChosen", "{\"on\":1}"},
    {"VtChosen", "{\"on\":tru}"},
    {"VtChosen", "{\"off\":false}"},
    {"VtChosen", "{\"off\":true}"},
    {"VtChosen", "{\"either\":true}"},
    {"VtChosen", "{\"either\":false}"},
    {"VtChosen", "{\"either\":null}"},

    // --- const and enum no single C type holds --------------------------
    {"VtLiterals", "{}"},
    {"VtLiterals", "{\"nothing\":null}"},
    {"VtLiterals", "{\"nothing\":0}"},
    {"VtLiterals", "{\"nothing\":\"null\"}"},
    {"VtLiterals", "{\"shape\":{\"a\":1,\"b\":2}}"},
    {"VtLiterals", "{\"shape\":{\"b\":2,\"a\":1}}"},
    {"VtLiterals", "{\"shape\":{\"a\":1.0,\"b\":2e0}}"},
    {"VtLiterals", "{\"shape\":{ \"a\" : 1 , \"b\" : 2 }}"},
    {"VtLiterals", "{\"shape\":{\"a\":1}}"},
    {"VtLiterals", "{\"shape\":{\"a\":1,\"b\":2,\"c\":3}}"},
    {"VtLiterals", "{\"shape\":[1,2]}"},
    {"VtLiterals", "{\"shape\":{\"a\":1,\"b\":}}"},
    {"VtLiterals", "{\"list\":[1,2]}"},
    {"VtLiterals", "{\"list\":[ 1 , 2 ]}"},
    {"VtLiterals", "{\"list\":[2,1]}"},
    {"VtLiterals", "{\"list\":[1,2,3]}"},
    {"VtLiterals", "{\"mixed\":1}"},
    {"VtLiterals", "{\"mixed\":\"two\"}"},
    {"VtLiterals", "{\"mixed\":\"tw\\u006f\"}"},
    {"VtLiterals", "{\"mixed\":null}"},
    {"VtLiterals", "{\"mixed\":[1,2]}"},
    {"VtLiterals", "{\"mixed\":{\"a\":1}}"},
    {"VtLiterals", "{\"mixed\":2}"},
    {"VtLiterals", "{\"mixed\":\"three\"}"},
    {"VtLiterals", "{\"mixed\":true}"},
    {"VtLiterals", "{\"tricky\":\"dq \\\"\"}"},
    {"VtLiterals", "{\"tricky\":\"dq \\u0022\"}"},
    {"VtLiterals", "{\"tricky\":\"nl \\na\"}"},
    {"VtLiterals", "{\"tricky\":\"nl \\u000aa\"}"},
    {"VtLiterals", "{\"tricky\":100}"},
    {"VtLiterals", "{\"tricky\":1e2}"},
    {"VtLiterals", "{\"tricky\":\"dq\"}"},
    {"VtLiterals", "{\"tricky\":101}"},

    // --- uniqueItems, under JSON equality -------------------------------
    {"VtUniques", "[]"},
    {"VtUniques", "[1]"},
    {"VtUniques", "[1,2]"},
    {"VtUniques", "[1,1]"},
    {"VtUniques", "[1,1.0]"},
    {"VtUniques", "[1,1e0]"},
    {"VtUniques", "[0,-0]"},
    {"VtUniques", "[1,\"1\"]"},
    {"VtUniques", "[{\"a\":1,\"b\":2},{\"b\":2,\"a\":1}]"},
    {"VtUniques", "[{\"a\":1},{\"a\":2}]"},
    {"VtUniques", "[\"a\",\"\\u0061\"]"},
    {"VtUniques", "[\"a\",\"b\"]"},
    {"VtUniques", "[null,null]"},
    {"VtUniques", "[true,false]"},
    {"VtUniques", "[[1,2],[1,2]]"},
    {"VtUniques", "[[1,2],[2,1]]"},
    {"VtUniques", "[1,2,1]"},
    {"VtUniques", "[1,2,3,2]"},
    {"VtUniques", "[ 1 , 1 ]"},
    {"VtUniques", "[1,]"},
    {"VtUniques", "[1,2"},
    {"VtUniques", "{}"},
    {"VtBounded", "[1,2]"},
    {"VtBounded", "[1,2,3]"},
    {"VtBounded", "[1]"},
    {"VtBounded", "[]"},
    {"VtBounded", "[1,2,3,4]"},
    {"VtBounded", "[1,1]"},
    {"VtBounded", "[1,1,1,1]"},
    {"VtBounded", "[1,\"x\"]"},

    // --- a prefix, a tail, and bounds over the whole array --------------
    {"VtTrio", "[1,2,3]"},
    {"VtTrio", "[1,2,3,4]"},
    {"VtTrio", "[1,2]"},
    {"VtTrio", "[1]"},
    {"VtTrio", "[1,2,3,4,5]"},
    {"VtTrio", "[1,2,1]"},
    {"VtTrio", "[1,2,3,3]"},
    {"VtTrio", "[\"a\",2,3]"},
    {"VtTrio", "[]"},
    {"VtStuck", "[1]"},
    {"VtStuck", "[1,2]"},
    {"VtStuck", "[]"},

    // --- unevaluatedProperties and unevaluatedItems ---------------------
    {"VtUClosed", "{\"id\":1,\"name\":\"n\"}"},
    {"VtUClosed", "{\"id\":1,\"other\":2}"},
    {"VtUClosed", "{\"name\":\"n\"}"},
    {"VtUCond", "{\"kind\":\"a\",\"x\":1}"},
    {"VtUCond", "{\"kind\":\"a\",\"y\":1}"},
    {"VtUCond", "{\"kind\":\"a\",\"y\":true}"},
    {"VtUCond", "{\"kind\":\"b\",\"y\":1,\"zed\":[]}"},
    {"VtUCond", "{\"kind\":\"a\",\"zed\":[]}"},
    {"VtUCond", "{\"kind\":\"a\",\"x\":1,\"w\":{}}"},
    {"VtUCond", "{\"kind\":\"a\",\"w\":{}}"},
    {"VtUCond", "{\"kind\":\"a\",\"w\":false}"},
    {"VtUCond", "{\"k\\u0069nd\":\"a\",\"x\":1}"},
    {"VtUCond", "[1]"},
    {"VtUOne", "{\"a\":1}"},
    {"VtUOne", "{\"b\":\"s\"}"},
    {"VtUOne", "{\"a\":1,\"c\":2}"},
    {"VtUTail", "[1,\"a\",\"b\"]"},
    {"VtUTail", "[1,2]"},
    {"VtUTail", "[1]"},
    {"VtUItems", "[\"x\",1]"},
    {"VtUItems", "[\"y\",1]"},
    {"VtUItems", "[\"y\",null,null]"},
    {"VtUItems", "[\"x\",1,null,2]"},
    {"VtUItems", "[\"y\"]"},

    // --- keys and values a C literal cannot hold raw ---------------------
    {"VtHostile", "{\"a\\\"b\":\"x\"}"},
    {"VtHostile", "{\"a\\u0022b\":\"x\"}"},
    {"VtHostile", "{\"a\\\"b\":\"x\",\"back\\\\slash\":\"y\"}"},
    {"VtHostile", "{\"a\\\"b\":\"x\",\"quoted\":\"dq \\\"\"}"},
    {"VtHostile", "{\"a\\\"b\":\"x\",\"quoted\":\"nl \\na\"}"},
    {"VtHostile", "{\"a\\\"b\":\"x\",\"quoted\":\"bs \\\\\"}"},
    {"VtHostile", "{\"a\\\"b\":\"x\",\"quoted\":\"nul \\u0000a\"}"},
    {"VtHostile", "{\"a\\\"b\":\"x\",\"quoted\":\"caf\\u00e9\"}"},
    {"VtHostile", "{\"a\\\"b\":\"x\",\"quoted\":\"caf\xc3\xa9\"}"},
    {"VtHostile", "{\"a\\\"b\":\"x\",\"quoted\":\"other\"}"},
    {"VtHostile", "{\"back\\\\slash\":\"y\"}"},

    // --- branches told apart inside a member they share -----------------
    {"VtNested", "{\"id\":1,\"params\":{\"op\":\"add\",\"x\":2}}"},
    {"VtNested", "{\"id\":1,\"params\":{\"op\":\"del\",\"y\":\"z\"}}"},
    {"VtNested", "{\"id\":1,\"params\":{\"op\":\"add\",\"y\":\"z\"}}"},
    {"VtNested", "{\"id\":1,\"params\":{\"op\":\"other\",\"x\":2}}"},
    {"VtNested", "{\"id\":1,\"params\":{\"x\":2}}"},
    {"VtNested", "{\"params\":{\"op\":\"add\",\"x\":2}}"},
    {"VtNested", "{\"id\":1}"},
    {"VtNested", "{\"id\":1,\"params\":{\"op\":\"add\",\"x\":2},\"more\":1}"},

    // --- a real protocol ------------------------------------------------
    // not: a value matching the subschema is rejected, escapes and all.
    {"VtNegations", "{}"},
    {"VtNegations", "{\"notx\":\"y\"}"},
    {"VtNegations", "{\"notx\":\"x\"}"},
    {"VtNegations", "{\"notx\":\"\\u0078\"}"},
    {"VtNegations", "{\"never\":1}"},
    {"VtNegations", "{\"never\":null}"},
    {"VtNegations", "{\"never\":{}}"},
    {"VtNegations", "{\"nota\":\"bc\"}"},
    {"VtNegations", "{\"nota\":\"abc\"}"},
    {"VtNegations", "{\"nota\":\"\\u0061bc\"}"},
    {"VtNegations", "{\"nota\":\"b\\u0061\"}"},
    {"VtNegations", "{\"nota\":1}"},
    {"VtNegations", "{\"deep\":[1]}"},
    {"VtNegations", "{\"deep\":[\"a\"]}"},
    {"VtNegations", "{\"deep\":[]}"},
    {"VtNegations", "{\"deep\":[\"a\",1]}"},
    // not of not: only 7 survives.
    {"VtNegations", "{\"twice\":7}"},
    {"VtNegations", "{\"twice\":8}"},
    // Required names no property declares; a map that requires a key.
    {"VtRules", "{\"dict\":{\"k\":1}}"},
    {"VtRules", "{\"dict\":{\"k\":1,\"j\":2}}"},
    {"VtRules", "{\"dict\":{\"j\":2}}"},
    {"VtRules", "{\"dict\":{\"k\":\"s\"}}"},
    {"VtRules", "{\"held\":{\"x\":1,\"y\":2}}"},
    {"VtRules", "{\"held\":{\"x\":1}}"},
    {"VtRules", "{\"held\":{\"y\":2}}"},
    {"VtRules", "{\"held\":{\"x\":1,\"y\":\"any\"}}"},
    // Keywords with no type beside them; object rules with no properties to
    // hold them; and `not` over both, which needs their lowering faithful.
    {"VtTypeless", "{}"},
    {"VtTypeless", "{\"min\":5}"},
    {"VtTypeless", "{\"min\":1}"},
    {"VtTypeless", "{\"min\":\"s\"}"},
    {"VtTypeless", "{\"min\":[1]}"},
    {"VtTypeless", "{\"min\":5.5}"},
    {"VtTypeless", "{\"pat\":\"ab\"}"},
    {"VtTypeless", "{\"pat\":\"bc\"}"},
    {"VtTypeless", "{\"pat\":\"\\u0061b\"}"},
    {"VtTypeless", "{\"pat\":1}"},
    {"VtTypeless", "{\"pat\":null}"},
    {"VtTypeless", "{\"both\":0}"},
    {"VtTypeless", "{\"both\":-1}"},
    {"VtTypeless", "{\"both\":\"a\"}"},
    {"VtTypeless", "{\"both\":\"ab\"}"},
    {"VtTypeless", "{\"both\":true}"},
    {"VtTypeless", "{\"cfg\":{}}"},
    {"VtTypeless", "{\"cfg\":{\"z\":1}}"},
    {"VtTypeless", "{\"cfg\":1}"},
    {"VtTypeless", "{\"cfg\":[]}"},
    {"VtTypeless", "{\"cfg\":\"o\"}"},
    {"VtTypeless", "{\"need\":{\"a\":1}}"},
    {"VtTypeless", "{\"need\":{}}"},
    {"VtTypeless", "{\"need\":{\"b\":1}}"},
    {"VtTypeless", "{\"need\":1}"},
    {"VtTypeless", "{\"count\":{\"a\":1,\"b\":2}}"},
    {"VtTypeless", "{\"count\":{\"a\":1}}"},
    {"VtTypeless", "{\"count\":{}}"},
    {"VtTypeless", "{\"list\":[1,2]}"},
    {"VtTypeless", "{\"list\":[]}"},
    {"VtTypeless", "{\"list\":[\"a\"]}"},
    {"VtTypeless", "{\"list\":7}"},
    {"VtTypeless", "{\"notmin\":4}"},
    {"VtTypeless", "{\"notmin\":5}"},
    {"VtTypeless", "{\"notmin\":-3}"},
    {"VtTypeless", "{\"notreq\":{}}"},
    {"VtTypeless", "{\"notreq\":{\"b\":1}}"},
    {"VtTypeless", "{\"notreq\":{\"a\":1}}"},
    // if/then/else, dependentSchemas, contains: escapes too, as the branch
    // and the dependency see the decoded key and value.
    {"VtConditions", "{}"},
    {"VtConditions", "{\"pet\":{\"kind\":\"dog\",\"bark\":\"woof\"}}"},
    {"VtConditions", "{\"pet\":{\"kind\":\"dog\"}}"},
    {"VtConditions", "{\"pet\":{\"kind\":\"cat\",\"purr\":3}}"},
    {"VtConditions", "{\"pet\":{\"kind\":\"cat\"}}"},
    {"VtConditions", "{\"pet\":{\"kind\":\"cat\",\"bark\":\"x\"}}"},
    {"VtConditions", "{\"pet\":{\"kind\":\"\\u0064og\",\"bark\":\"b\"}}"},
    {"VtConditions", "{\"pet\":{\"kind\":\"\\u0064og\"}}"},
    {"VtConditions", "{\"only\":3}"},
    {"VtConditions", "{\"only\":15}"},
    {"VtConditions", "{\"only\":12}"},
    {"VtConditions", "{\"only\":10}"},
    {"VtConditions", "{\"deps\":{}}"},
    {"VtConditions", "{\"deps\":{\"billing\":\"b\"}}"},
    {"VtConditions", "{\"deps\":{\"card\":\"c\",\"billing\":\"b\"}}"},
    {"VtConditions", "{\"deps\":{\"card\":\"c\"}}"},
    {"VtConditions", "{\"deps\":{\"\\u0063ard\":\"c\"}}"},
    {"VtConditions", "{\"some\":[1,7]}"},
    {"VtConditions", "{\"some\":[1,2]}"},
    {"VtConditions", "{\"some\":[]}"},
    {"VtConditions", "{\"some\":[5]}"},
    {"VtConditions", "{\"few\":[\"a\",1,\"b\"]}"},
    {"VtConditions", "{\"few\":[\"a\",1]}"},
    {"VtConditions", "{\"few\":[\"a\",\"b\",\"c\",\"d\"]}"},
    {"VtConditions", "{\"few\":[\"a\",\"b\",\"c\"]}"},
    {"VtConditions", "{\"few\":[]}"},
    {"VtConditions", "{\"none\":[1,2]}"},
    {"VtConditions", "{\"none\":[]}"},
    {"VtConditions", "{\"none\":[\"s\"]}"},
    {"VtConditions", "{\"maybe\":null}"},
    {"VtConditions", "{\"maybe\":[1]}"},
    {"VtConditions", "{\"maybe\":[\"s\"]}"},
    {"VtConditions", "{\"maybe\":[]}"},
    // allOf, $ref beside keywords, colliding declarations, type arrays.
    {"VtComposed", "{}"},
    {"VtComposed", "{\"short\":\"ab\"}"},
    {"VtComposed", "{\"short2\":\"ab\"}"},
    {"VtComposed", "{\"small\":5}"},
    {"VtComposed", "{\"both\":2}"},
    {"VtComposed", "{\"both\":\"s\"}"},
    {"VtComposed", "{\"capped\":10}"},
    {"VtComposed", "{\"nope\":6}"},
    {"VtComposed", "{\"merged\":{\"id\":1,\"name\":\"n\"}}"},
    {"VtComposed", "{\"clash\":{\"a\":\"abc\"}}"},
    {"VtComposed", "{\"branch\":{\"kind\":\"s\",\"v\":\"x\"}}"},
    {"VtComposed", "{\"branch\":{\"kind\":\"n\",\"v\":3}}"},
    {"VtComposed", "{\"nmin\":0}"},
    {"VtComposed", "{\"nmin\":null}"},
    {"VtComposed", "{\"nstr\":\"ab\"}"},
    {"VtComposed", "{\"nstr\":null}"},
    {"VtComposed", "{\"nobj\":null}"},
    {"VtComposed", "{\"nobj\":{\"a\":1}}"},
    {"VtComposed", "{\"short\":\"abc\"}"},
    {"VtComposed", "{\"short\":1}"},
    {"VtComposed", "{\"short2\":\"abc\"}"},
    {"VtComposed", "{\"short2\":1}"},
    {"VtComposed", "{\"small\":6}"},
    {"VtComposed", "{\"both\":0}"},
    {"VtComposed", "{\"both\":4}"},
    {"VtComposed", "{\"capped\":11}"},
    {"VtComposed", "{\"capped\":-1}"},
    {"VtComposed", "{\"nope\":7}"},
    {"VtComposed", "{\"nope\":-1}"},
    {"VtComposed", "{\"merged\":{\"name\":\"n\"}}"},
    {"VtComposed", "{\"merged\":{\"id\":\"x\"}}"},
    {"VtComposed", "{\"clash\":{\"a\":\"abcd\"}}"},
    {"VtComposed", "{\"clash\":{\"a\":1}}"},
    {"VtComposed", "{\"branch\":{\"kind\":\"s\",\"v\":3}}"},
    {"VtComposed", "{\"branch\":{\"kind\":\"n\",\"v\":\"x\"}}"},
    {"VtComposed", "{\"nmin\":-1}"},
    {"VtComposed", "{\"nstr\":\"abc\"}"},
    {"VtComposed", "{\"nobj\":{\"a\":\"x\"}}"},
    {"MvTool", "{\"name\":\"t\",\"inputSchema\":{\"type\":\"object\"}}"},
    {"MvTool", "{\"name\":\"t\",\"title\":\"T\",\"inputSchema\":"
               "{\"type\":\"object\",\"properties\":{\"a\":{}}}}"},
    {"MvTool", "{\"inputSchema\":{\"type\":\"object\"}}"},
    {"MvTool", "{\"name\":\"t\"}"},
    {"MvTool", "{\"name\":1,\"inputSchema\":{\"type\":\"object\"}}"},
    {"MvJSONRPCMessage", "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}"},
    {"MvJSONRPCMessage", "{\"jsonrpc\":\"2.0\",\"method\":\"ping\"}"},
    {"MvJSONRPCMessage", "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}"},
    {"MvJSONRPCMessage", "{\"jsonrpc\":\"2.0\",\"id\":1,\"error\":"
                         "{\"code\":1,\"message\":\"x\"}}"},
    {"MvJSONRPCMessage", "{\"jsonrpc\":\"2.0\",\"id\":1}"},
    {"MvJSONRPCMessage", "{}"},
    {"MvJSONRPCMessage", "[{\"jsonrpc\":\"2.0\",\"method\":\"ping\"}]"},
    {"MvPrimitiveSchemaDefinition", "{\"type\":\"string\",\"minLength\":1}"},
    {"MvPrimitiveSchemaDefinition", "{\"type\":\"number\",\"minimum\":1}"},
    {"MvPrimitiveSchemaDefinition", "{\"type\":\"unknown\"}"},
    {"MvPrimitiveSchemaDefinition", "{}"},
    {"MvServerResult", "{}"},
    {"MvServerResult", "{\"tools\":[]}"},
    {"MvServerResult", "{\"content\":[{\"type\":\"text\",\"text\":\"x\"}]}"},
    {"MvServerResult", "{\"completion\":{\"values\":[\"a\"]}}"},
    {"MvServerResult", "{\"tools\":[],\"content\":[]}"},
};

// --- nesting -----------------------------------------------------------------

// Nest a raw member and compare the verdicts either side of the depth bound.
static void nested(int levels)
{
    static char doc[1 << 16];
    int         at = 0;

    at += snprintf(doc + at, sizeof doc - (size_t)at, "{\"body\":");
    for (int i = 0; i < levels; i++) doc[at++] = '[';
    for (int i = 0; i < levels; i++) doc[at++] = ']';
    doc[at++] = '}';
    differ("VtRaws", doc, (size_t)at);
}

// A pattern reads a string's decoded bytes, which an escaped string does not
// hold contiguously anywhere: the matcher is given a copy in scratch. `pad`
// sets the decoded length, every byte of it matching "within"'s pattern.
static void escaped(int pad, bool want, bool decoded)
{
    static char doc[1 << 14];
    int         at = snprintf(doc, sizeof doc, "{\"within\":\"\\u006f");

    for (int i = 0; i < pad; i++) doc[at++] = 'o';
    doc[at++] = '"';
    doc[at++] = '}';
    doc[at]   = '\0';

    if (want == decoded) differ("VtPatterned", doc, (size_t)at);
    else                 expect("VtPatterned", doc, want, decoded);
}

// The same on a key: an escaped one long past a page is matched decoded, and
// routed to ^x-, by both. Were it not, it would fall to additionalProperties,
// boolean, which a string fails.
static void escaped_key(int pad)
{
    static char doc[1 << 14];
    int         at = snprintf(doc, sizeof doc, "{\"\\u0078-");

    for (int i = 0; i < pad; i++) doc[at++] = 'o';
    at += snprintf(doc + at, sizeof doc - (size_t)at, "\":\"s\"}");
    expect("VtRouted", doc, true, true);
}

int main(void)
{
    for (size_t i = 0; i < sizeof corpus / sizeof *corpus; i++)
        differ_cstr(corpus[i].type, corpus[i].json);
    for (size_t i = 0; i < sizeof wider / sizeof *wider; i++)
        expect(wider[i].type, wider[i].json, true, false);

    // An undecidable anyOf: the decoder commits to the branch its chooser
    // names, while the validator has nobody to ask and tries them, which is
    // what anyOf asks and what if/then/else needs of it. The two still have to
    // agree on every document, which is what makes the chooser worth writing.
    differ_cstr("VtEither", "{\"a\":\"x\"}");
    differ_cstr("VtEither", "{\"a\":1}");
    differ_cstr("VtEither", "{}");
    differ_cstr("VtEither", "{\"a\":true}");
    differ_cstr("VtEither", "[1,2]");
    differ_cstr("VtEither", "{\"a\":}");

    // The validator counts containers from the span root; the decoder counts
    // from wherever its scan starts, which is as deep as the member holding
    // the span. Both reject well clear of the bound, either side of it.
    nested(1);
    nested(100);
    nested(400);
    nested(600);
    nested(5000);

    // The decoder unescapes in place and matches where it stands; the
    // validator may not write to the span, so it matches a copy in scratch,
    // which has room for any length the document can hold. There used to be a
    // fixed buffer here, and a verdict that changed at its size.
    escaped(1, true, true);
    escaped(4094, true, true);
    escaped(4096, true, true);
    escaped(12000, true, true);
    escaped_key(1);
    escaped_key(4094);
    escaped_key(12000);

    // Every pattern a key matches holds, and so does each one a declared name
    // matches: the verdicts themselves, beyond the two agreeing.
    expect("VtOverlapped", "{\"id\":\"ab\"}", true, true);
    expect("VtOverlapped", "{\"id\":\"a\"}", false, false);
    expect("VtOverlapped", "{\"\\u0069xd\":\"ab\"}", true, true);
    expect("VtOverlapped", "{\"ixd\":\"a\"}", false, false);
    expect("VtNamed", "{\"\\u0061b\":[1]}", true, true);
    expect("VtNamed", "{\"abcde\":1}", false, false);
    expect("VtNameless", "{}", true, true);
    expect("VtNameless", "{\"a\":1}", false, false);
    expect("VtListed", "{\"bag\":{\"\\u0062\":null}}", true, true);
    expect("VtListed", "{\"bag\":{\"a\":1,\"c\":2}}", false, false);

    // `pattern` beside `format: byte` reads the base64 text, the instance the
    // schema sees, and both reject what it does not match.
    expect("VtPatterned", "{\"coded\":\"ZGk=\"}", true, true);
    expect("VtPatterned", "{\"coded\":\"\\u005aGk=\"}", true, true);
    expect("VtPatterned", "{\"coded\":\"aGk=\"}", false, false);
    expect("VtPatterned", "{\"coded\":\"aGk?\"}", false, false);
    expect("VtPatterned", "{\"coded\":\"Z?k=\"}", false, false);

    // A corpus that nothing accepts would compare two broken verdicts.
    CHECK(accepted > 60);
    return check_report();
}
