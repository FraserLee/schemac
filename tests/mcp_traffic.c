// End to end: generated MCP decoders against real protocol messages.
#define MCP_IMPLEMENTATION
#include "mcp.h"

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "check.h"

static jmp_buf trap;
static int     trapped;
static enum McpErr  last_err;
static const char  *last_what;

const char *current_test = "?";

void mcp_fail(const char *at, enum McpErr err)
{
    (void)at;
    if (!trapped) fprintf(stderr, "\n  in %s: ", current_test);
    last_err = err;
    if (trapped) longjmp(trap, 1);
    fprintf(stderr, "\n  unexpected decode failure, err=%d", (int)err);
    abort();
}

// The encode direction reports a name, not a buffer position, so a test can
// assert on which value it was.
void mcp_enc_fail(const char *what, enum McpErr err)
{
    last_what = what;
    last_err  = err;
    if (trapped) longjmp(trap, 1);
    fprintf(stderr, "\n  in %s: cannot encode %s, err=%d",
            current_test, what, (int)err);
    abort();
}

static char perm_mem[1 << 22], scratch_mem[1 << 22];
static char buf[1 << 16];

#define LOAD(text)                                                             \
    struct McpArena perm = mcp_arena(perm_mem, sizeof perm_mem);             \
    struct McpArena scratch = mcp_arena(scratch_mem, sizeof scratch_mem);    \
    size_t   len     = strlen(text);                                           \
    memcpy(buf, (text), len + 1)

static int raweq(struct McpRaw r, const char *want)
{
    return r.n == strlen(want) && memcmp(r.p, want, r.n) == 0;
}

// --- cases -------------------------------------------------------------------

static void test_initialize_request(void)
{
    const char *msg =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{"
        "\"protocolVersion\":\"2025-06-18\","
        "\"capabilities\":{\"roots\":{\"listChanged\":true},\"sampling\":{}},"
        "\"clientInfo\":{\"name\":\"test-client\",\"version\":\"1.0.0\"}}}";
    LOAD(msg);

    struct McpJSONRPCMessage m;
    mcp_decode_jsonrpc_message(buf, len, &perm, &scratch, &m);

    // A request carries an id; a notification declares none. That is the whole
    // discriminator.
    CHECK(m.kind == MCP_JSONRPC_MESSAGE_JSONRPC_REQUEST);
    CHECK(strcmp(m.jsonrpc_request.method, "initialize") == 0);
    CHECK(m.jsonrpc_request.id.kind == MCP_REQUEST_ID_INTEGER);
    CHECK(m.jsonrpc_request.id.integer == 1);
}

static void test_notification_has_no_id(void)
{
    const char *msg =
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}";
    LOAD(msg);

    struct McpJSONRPCMessage m;
    mcp_decode_jsonrpc_message(buf, len, &perm, &scratch, &m);
    CHECK(m.kind == MCP_JSONRPC_MESSAGE_JSONRPC_NOTIFICATION);
    CHECK(strcmp(m.jsonrpc_notification.method, "notifications/initialized") == 0);
}

static void test_error_response(void)
{
    const char *msg =
        "{\"jsonrpc\":\"2.0\",\"id\":7,\"error\":{\"code\":-32601,"
        "\"message\":\"Method not found\"}}";
    LOAD(msg);

    struct McpJSONRPCMessage m;
    mcp_decode_jsonrpc_message(buf, len, &perm, &scratch, &m);
    CHECK(m.kind == MCP_JSONRPC_MESSAGE_JSONRPC_ERROR_RESPONSE);
    CHECK(m.jsonrpc_error_response.error.code == -32601);
    CHECK(strcmp(m.jsonrpc_error_response.error.message, "Method not found") == 0);
}

static void test_tool_with_optionals(void)
{
    const char *msg =
        "{\"name\":\"get_weather\",\"title\":\"Weather\","
        "\"description\":\"Current weather\","
        "\"inputSchema\":{\"type\":\"object\",\"properties\":{},\"required\":[]}}";
    LOAD(msg);

    struct McpTool tool = {0};
    mcp_decode_tool(buf, len, &perm, &scratch, &tool);

    CHECK(strcmp(tool.name, "get_weather") == 0);
    CHECK(tool.title);
    CHECK(tool.description);
    CHECK(strcmp(tool.title, "Weather") == 0);
    // Absent optionals are reported absent rather than zero-looking.
    CHECK(!tool.icons.v);
    CHECK(!tool.has.outputSchema);
}

static void test_content_block_tag_last(void)
{
    // The discriminating tag is the final key, which is legal and which a
    // decoder that assumed tag-first would get wrong.
    const char *msg = "{\"text\":\"hello\",\"type\":\"text\"}";
    LOAD(msg);

    struct McpContentBlock c;
    mcp_decode_content_block(buf, len, &perm, &scratch, &c);
    CHECK(c.kind == MCP_CONTENT_BLOCK_TEXT_CONTENT);
    CHECK(strcmp(c.text_content.text, "hello") == 0);
}

static void test_call_tool_result_with_content(void)
{
    const char *msg =
        "{\"resultType\":\"complete\",\"content\":["
        "{\"type\":\"text\",\"text\":\"first\"},"
        "{\"type\":\"text\",\"text\":\"second\"}],\"isError\":false}";
    LOAD(msg);

    struct McpCallToolResult r = {0};
    mcp_decode_call_tool_result(buf, len, &perm, &scratch, &r);

    CHECK(r.content.n == 2);
    CHECK(r.content.v[0].kind == MCP_CONTENT_BLOCK_TEXT_CONTENT);
    CHECK(strcmp(r.content.v[0].text_content.text, "first") == 0);
    CHECK(strcmp(r.content.v[1].text_content.text, "second") == 0);
}

static void test_escapes_and_unicode(void)
{
    const char *msg =
        "{\"type\":\"text\",\"text\":\"tab\\there \\u20ac \\ud83d\\ude00 \\\"q\\\"\"}";
    LOAD(msg);

    struct McpContentBlock c;
    mcp_decode_content_block(buf, len, &perm, &scratch, &c);
    CHECK(strcmp(c.text_content.text,
                "tab\there \xe2\x82\xac \xf0\x9f\x98\x80 \"q\"") == 0);
    // Decoded in place, inside the buffer it arrived in.
    CHECK(c.text_content.text >= buf && c.text_content.text < buf + len);
}

static void test_meta_passes_through_verbatim(void)
{
    // _meta is an opaque bag: kept as the bytes that arrived, so a proxy can
    // echo it untouched.
    const char *msg =
        "{\"name\":\"t\",\"inputSchema\":{\"type\":\"object\"},"
        "\"_meta\":{\"trace\":\"a\\nb\",\"depth\":3}}";
    LOAD(msg);

    struct McpTool tool = {0};
    mcp_decode_tool(buf, len, &perm, &scratch, &tool);
    CHECK(tool._meta.p);
    CHECK(raweq(tool._meta, "{\"trace\":\"a\\nb\",\"depth\":3}"));
    // Still an escape, not a newline: the span was never rewritten.
    CHECK(memchr(tool._meta.p, '\n', tool._meta.n) == NULL);
}

static void test_base64_blob(void)
{
    const char *msg =
        "{\"type\":\"image\",\"mimeType\":\"image/png\",\"data\":\"aGVsbG8=\"}";
    LOAD(msg);

    struct McpContentBlock c;
    mcp_decode_content_block(buf, len, &perm, &scratch, &c);
    CHECK(c.kind == MCP_CONTENT_BLOCK_IMAGE_CONTENT);
    CHECK(c.image_content.data.n == 5);
    CHECK(memcmp(c.image_content.data.p, "hello", 5) == 0);
}

static void test_unknown_keys_are_skipped(void)
{
    // Omitting additionalProperties is not a statement that nothing else may
    // appear, so an unknown member is skipped rather than rejected.
    const char *msg =
        "{\"name\":\"t\",\"inputSchema\":{\"type\":\"object\"},"
        "\"futureField\":{\"nested\":[1,2,3]},\"another\":\"x\"}";
    LOAD(msg);

    struct McpTool tool = {0};
    mcp_decode_tool(buf, len, &perm, &scratch, &tool);
    CHECK(strcmp(tool.name, "t") == 0);
}

// Trusted mode dispatches on the least that separates the keys this schema
// permits, so a near-miss key is only caught when validation is on.
#if MCP_VALIDATE
static void test_near_miss_key_is_unknown(void)
{
    // "nQme" shares a length and a first byte with "name", which is all the
    // trusted dispatch looks at. Validating, it is skipped as unknown -- and
    // then `name` is genuinely missing, so the required check rejects it.
    checks++;
    trapped = 1;
    if (setjmp(trap) == 0) {
        struct McpArena perm = mcp_arena(perm_mem, sizeof perm_mem);
        struct McpArena scratch = mcp_arena(scratch_mem, sizeof scratch_mem);
        const char *msg = "{\"nQme\":\"x\",\"inputSchema\":{\"type\":\"object\"}}";
        size_t   n = strlen(msg);
        memcpy(buf, msg, n + 1);
        struct McpTool tool = {0};
        mcp_decode_tool(buf, n, &perm, &scratch, &tool);
        failures++;
        fprintf(stderr, "\n  took a near-miss key for `name`");
    } else {
        CHECK(last_err == MCP_ERR_MISSING);
    }
    trapped = 0;
}

static void test_missing_required_member(void)
{
    checks++;
    trapped = 1;
    if (setjmp(trap) == 0) {
        struct McpArena perm = mcp_arena(perm_mem, sizeof perm_mem);
        struct McpArena scratch = mcp_arena(scratch_mem, sizeof scratch_mem);
        const char *msg = "{\"title\":\"no name or schema here\"}";
        size_t   n = strlen(msg);
        memcpy(buf, msg, n + 1);
        struct McpTool tool = {0};
        mcp_decode_tool(buf, n, &perm, &scratch, &tool);
        failures++;
        fprintf(stderr, "\n  accepted a message missing required members");
    } else {
        CHECK(last_err == MCP_ERR_MISSING);
    }
    trapped = 0;
}
#endif

#if MCP_VALIDATE
// A truncated document must be refused without reading past the buffer. The
// buffer here is allocated to the exact length, so there is no slack for an
// over-read to hide in.
static void test_truncated_input_stays_in_bounds(void)
{
    static const char *cut[] = {
        "{\"name\":\"t\"", "{\"name\":", "{\"name\"", "{",
        "{\"name\":\"t\",", "{\"inputSchema\":{\"type\":\"object\"",
        "{\"icons\":[", "{\"icons\":[{",
    };
    for (size_t i = 0; i < sizeof cut / sizeof *cut; i++) {
        checks++;
        trapped = 1;
        if (setjmp(trap) == 0) {
            size_t   n     = strlen(cut[i]);
            char    *exact = (char *)malloc(n);
            memcpy(exact, cut[i], n);
            struct McpArena perm    = mcp_arena(perm_mem, sizeof perm_mem);
            struct McpArena scratch =
                mcp_arena(scratch_mem, sizeof scratch_mem);
            struct McpTool  tool    = {0};
            mcp_decode_tool(exact, n, &perm, &scratch, &tool);
            free(exact);
            failures++;
            fprintf(stderr, "\n  accepted truncated input: %s", cut[i]);
        }
        trapped = 0;
    }
}

// A member the schema declared, arriving twice. The bit that refuses it is the
// one already tracking whether a required member arrived, so this is a test on
// a bit the decoder was setting anyway.
static void test_duplicate_declared_member(void)
{
    checks++;
    trapped = 1;
    if (setjmp(trap) == 0) {
        LOAD("{\"name\":\"first\",\"name\":\"second\","
             "\"inputSchema\":{\"type\":\"object\"}}");
        struct McpTool tool = {0};
        mcp_decode_tool(buf, len, &perm, &scratch, &tool);
        failures++;
        fprintf(stderr, "\n  took %s from a member written twice", tool.name);
    } else {
        CHECK(last_err == MCP_ERR_DUPLICATE);
    }
    trapped = 0;
}
#else
// Without validation nothing is tracked, so the second copy decodes over the
// first and the struct keeps it. Documented at the decode entry points: the
// trusting build takes the last, as JavaScript and most parsers do.
static void test_duplicate_declared_member(void)
{
    LOAD("{\"name\":\"first\",\"name\":\"second\","
         "\"inputSchema\":{\"type\":\"object\"}}");
    struct McpTool tool = {0};
    mcp_decode_tool(buf, len, &perm, &scratch, &tool);
    CHECK(strcmp(tool.name, "second") == 0);
}
#endif

#if MCP_VALIDATE
// An escaped key is unescaped into scratch rather than over the input, and
// that copy must not drag the scanner across it.
static void test_escaped_key(void)
{
    LOAD("{\"\\u006eame\":\"t\",\"inputSchema\":{\"type\":\"object\"}}");

    struct McpTool tool = {0};
    mcp_decode_tool(buf, len, &perm, &scratch, &tool);
    CHECK(strcmp(tool.name, "t") == 0);
}

static void test_rejects_malformed(void)
{
    const char *bad[] = {
        "{\"name\":\"t\",}",
        "{\"name\":\"t\"",
        "{\"name\":\"\\q\"}",
        "{\"name\":01}",
    };
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        checks++;
        trapped = 1;
        if (setjmp(trap) == 0) {
            struct McpArena perm = mcp_arena(perm_mem, sizeof perm_mem);
            struct McpArena scratch =
                mcp_arena(scratch_mem, sizeof scratch_mem);
            size_t   n       = strlen(bad[i]);
            memcpy(buf, bad[i], n + 1);
            struct McpTool tool = {0};
            mcp_decode_tool(buf, n, &perm, &scratch, &tool);
            failures++;
            fprintf(stderr, "\n  accepted malformed message: %s", bad[i]);
        }
        trapped = 0;
    }
}
#endif

static void test_open_object_keeps_its_bytes(void)
{
    // Tool.inputSchema declares members and also accepts anything else, so it
    // keeps the bytes it arrived as -- unknown members and all -- for a proxy
    // to echo. $schema is one of the declared ones and carries an escape here,
    // which is exactly what would ruin the span: unescaping shrinks the value
    // and drops a terminator on its closing quote.
    const char *msg =
        "{\"name\":\"t\",\"inputSchema\":{\"type\":\"object\","
        "\"$schema\":\"a\\nb\",\"vendorThing\":\"c\\nd\"}}";
    LOAD(msg);

    struct McpTool tool = {0};
    mcp_decode_tool(buf, len, &perm, &scratch, &tool);

    CHECK(raweq(tool.inputSchema.raw,
                "{\"type\":\"object\",\"$schema\":\"a\\nb\","
                "\"vendorThing\":\"c\\nd\"}"));
    CHECK(memchr(tool.inputSchema.raw.p, '\n', tool.inputSchema.raw.n) == NULL);
    // The declared member decoded all the same, into a real newline.
    CHECK(strcmp(tool.inputSchema._schema, "a\nb") == 0);
    // And the span is the input, not a second copy of it: keeping these bytes
    // costs the escaped value, not the length of the object.
    CHECK(tool.inputSchema.raw.p >= buf && tool.inputSchema.raw.p < buf + sizeof buf);
}

// The other half of the duplicate rule. A key the schema never declared has no
// bit to collide with, so a duplicate of one is neither refused nor merged:
// both copies stay in the span, in the order they arrived, and go back out that
// way. The declared member beside them is still only allowed once.
static void test_duplicate_undeclared_member_is_kept(void)
{
    LOAD("{\"name\":\"t\",\"inputSchema\":{\"type\":\"object\","
         "\"vendorThing\":1,\"vendorThing\":2}}");

    struct McpTool tool = {0};
    mcp_decode_tool(buf, len, &perm, &scratch, &tool);
    CHECK(raweq(tool.inputSchema.raw,
                "{\"type\":\"object\",\"vendorThing\":1,\"vendorThing\":2}"));
}

// --- peak memory -------------------------------------------------------------
//
// What the arenas hold when a decode returns is the peak: nothing is freed on
// the way, and the one thing that is abandoned -- the scan's count table, which
// doubles -- is abandoned in place and counted here too. So the high-water is a
// subtraction, and the README's peak column is a property a test can hold to.

// A tools/list response of about 60 KB, the size that column is measured on.
// Built here rather than vendored: the figures below are about this document.
#define PEAK_TOOLS 160
#define PEAK_BYTES 48832 // measured, both builds; see test_peak_memory

static char pristine[1 << 16];

static size_t make_tools_list(char *p, size_t cap)
{
    size_t len = (size_t)snprintf(p, cap,
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"cacheScope\":\"public\","
        "\"resultType\":\"complete\",\"ttlMs\":60000,\"tools\":[");
    for (int i = 0; i < PEAK_TOOLS; i++)
        len += (size_t)snprintf(p + len, cap - len,
            "%s{\"name\":\"tool_%03d\",\"title\":\"Tool %03d\","
            "\"description\":\"Does the %03dth thing, described the way a real "
            "server describes one: a sentence about what the tool is for, and "
            "another about when a model should reach for it.\","
            "\"inputSchema\":{\"type\":\"object\",\"properties\":{"
            "\"path\":{\"type\":\"string\",\"description\":\"Where to look\"},"
            "\"depth\":{\"type\":\"integer\",\"description\":\"How far\"}},"
            "\"required\":[\"path\"]}}",
            i ? "," : "", i, i, i);
    return len + (size_t)snprintf(p + len, cap - len, "]}}");
}

static size_t decode_tools_list(size_t len)
{
    struct McpArena perm    = mcp_arena(perm_mem, sizeof perm_mem);
    struct McpArena scratch = mcp_arena(scratch_mem, sizeof scratch_mem);
    memcpy(buf, pristine, len + 1); // a decode rewrites what it is given

    struct McpListToolsResultResponse r;
    mcp_decode_list_tools_result_response(buf, len, &perm, &scratch, &r);
    CHECK(r.result.tools.n == PEAK_TOOLS);
    CHECK(strcmp(r.result.tools.v[PEAK_TOOLS - 1].name, "tool_159") == 0);

    return (size_t)(perm.beg - perm_mem) + (size_t)(scratch.beg - scratch_mem);
}

static void test_peak_memory(void)
{
    size_t len = make_tools_list(pristine, sizeof pristine);
    CHECK(len > 60000 && len < sizeof pristine);

    size_t peak = decode_tools_list(len);

    // 47.7 KB for a 60.1 KB document: 23.8 KB of decoded tools, which is what
    // the caller asked for, and the rest the count table and the copies its
    // doubling left behind. An eighth either way, so that a real change in what
    // a decode holds fails here rather than going out in a README column.
    CHECK(peak < PEAK_BYTES + PEAK_BYTES / 8);
    CHECK(peak > PEAK_BYTES - PEAK_BYTES / 8);
    // And under the document itself, which is the shape of the claim: schemac
    // holds the values, not a representation of the bytes around them.
    CHECK(peak < len);

    // The same arena, reset and used again, comes back to the same mark. A
    // decode that held anything over would show up here as growth. This runs
    // in the MCP_VALIDATE=0 build too, against the same figure: the build that
    // trusts its input must never allocate more than the one that checks it.
    for (int i = 0; i < 4; i++) CHECK(decode_tools_list(len) == peak);
}

// --- round trips -------------------------------------------------------------

static char out[1 << 16];
static char again[1 << 16];

static void test_roundtrip_tool(void)
{
    const char *msg =
        "{\"name\":\"get_weather\",\"title\":\"Weather\","
        "\"inputSchema\":{\"type\":\"object\"},"
        "\"_meta\":{\"trace\":\"a\\nb\"}}";
    LOAD(msg);

    struct McpTool tool = {0};
    mcp_decode_tool(buf, len, &perm, &scratch, &tool);

    size_t need = mcp_encode_tool(&tool, out, sizeof out);
    CHECK(need > 0 && need < sizeof out);
    out[need] = 0;

    // Re-decoding what we wrote gives back the same values. Byte equality with
    // the input is not the claim: declared members are written in schema order
    // and whitespace is gone.
    struct McpArena p2 = mcp_arena(perm_mem, sizeof perm_mem);
    struct McpArena s2 = mcp_arena(scratch_mem, sizeof scratch_mem);
    memcpy(again, out, need + 1);
    struct McpTool back = {0};
    mcp_decode_tool(again, need, &p2, &s2, &back);

    CHECK(strcmp(back.name, "get_weather") == 0);
    CHECK(back.title);
    CHECK(strcmp(back.title, "Weather") == 0);
    CHECK(!back.description);
    // The opaque bag survived the round trip intact.
    CHECK(back._meta.p);
    CHECK(raweq(back._meta, "{\"trace\":\"a\\nb\"}"));
}

static void test_open_object_survives_a_round_trip(void)
{
    // An open object's undeclared members have to come back. A proxy that
    // re-encoded a tools/list response was stripping every tool's parameter
    // schema, which is the whole point of keeping the bytes.
    const char *msg =
        "{\"name\":\"t\",\"inputSchema\":{\"type\":\"object\","
        "\"properties\":{\"loc\":{\"type\":\"string\"}},"
        "\"required\":[\"loc\"]}}";
    LOAD(msg);

    struct McpTool tool = {0};
    mcp_decode_tool(buf, len, &perm, &scratch, &tool);

    size_t need = mcp_encode_tool(&tool, out, sizeof out);
    out[need] = 0;

    CHECK(strstr(out, "\"properties\"") != NULL);
    CHECK(strstr(out, "\"loc\"") != NULL);
    CHECK(strstr(out, "\"required\"") != NULL);

    // The declared member is written once: it comes from the struct, and the
    // merge skips it in the kept bytes. (A second "type" belongs to the nested
    // property, which is a different object.)
    int object_types = 0;
    for (const char *q = out; (q = strstr(q, "\"type\":\"object\"")); q++)
        object_types++;
    CHECK(object_types == 1);

    // What comes back decodes to the same thing.
    struct McpArena p2 = mcp_arena(perm_mem, sizeof perm_mem);
    struct McpArena s2 = mcp_arena(scratch_mem, sizeof scratch_mem);
    memcpy(again, out, need + 1);
    struct McpTool back = {0};
    mcp_decode_tool(again, need, &p2, &s2, &back);
    CHECK(strcmp(back.name, "t") == 0);
    CHECK(strstr(back.inputSchema.raw.p, "properties") != NULL);
}

static void test_roundtrip_union_and_array(void)
{
    const char *msg =
        "{\"resultType\":\"complete\",\"content\":["
        "{\"type\":\"text\",\"text\":\"one\"},"
        "{\"type\":\"image\",\"mimeType\":\"image/png\",\"data\":\"aGk=\"}]}";
    LOAD(msg);

    struct McpCallToolResult r = {0};
    mcp_decode_call_tool_result(buf, len, &perm, &scratch, &r);

    size_t need = mcp_encode_call_tool_result(&r, out, sizeof out);
    out[need] = 0;

    struct McpArena p2 = mcp_arena(perm_mem, sizeof perm_mem);
    struct McpArena s2 = mcp_arena(scratch_mem, sizeof scratch_mem);
    memcpy(again, out, need + 1);
    struct McpCallToolResult back = {0};
    mcp_decode_call_tool_result(again, need, &p2, &s2, &back);

    CHECK(back.content.n == 2);
    CHECK(back.content.v[0].kind == MCP_CONTENT_BLOCK_TEXT_CONTENT);
    CHECK(strcmp(back.content.v[0].text_content.text, "one") == 0);
    CHECK(back.content.v[1].kind == MCP_CONTENT_BLOCK_IMAGE_CONTENT);
    CHECK(back.content.v[1].image_content.data.n == 2);
    CHECK(memcmp(back.content.v[1].image_content.data.p, "hi", 2) == 0);
}

static void test_encoder_reports_length_without_writing(void)
{
    const char *msg = "{\"name\":\"t\",\"inputSchema\":{\"type\":\"object\"}}";
    LOAD(msg);

    struct McpTool tool = {0};
    mcp_decode_tool(buf, len, &perm, &scratch, &tool);

    size_t need = mcp_encode_tool(&tool, NULL, 0);
    CHECK(need > 0);

    // A short buffer reports the same length and writes only what fits.
    char    small[8];
    memset(small, 0x7f, sizeof small);
    size_t  again_need = mcp_encode_tool(&tool, small, sizeof small);
    CHECK(again_need == need);
    CHECK(small[0] == '{');
    CHECK((unsigned char)small[sizeof small - 1] != 0x7f || need <= sizeof small);
}

// Outside the MCP_VALIDATE guard on purpose: this is the one that used to pass
// in the trusted build by writing `"result":` and nothing after it. What the
// encoder checks is the caller's own value, so it has to hold in both builds.
static void test_encode_refuses_an_unset_union(void)
{
    static char out[256];
    struct McpCallToolResultResponse res = {
        .id      = {.kind = MCP_REQUEST_ID_INTEGER, .integer = 3},
        .jsonrpc = MCP_JSONRPC_N2_0,
    };

    checks++;
    trapped = 1;
    if (setjmp(trap) == 0) {
        size_t n = mcp_encode_call_tool_result_response(&res, out, sizeof out);
        failures++;
        fprintf(stderr, "\n  encoded an unset union as %.*s", (int)n, out);
    } else {
        CHECK(last_err == MCP_ERR_MISSING);
        // The name is the point: CallToolResultResponse_Result is exactly
        // CallToolResultResponse.result, and it used to print as 0x0.
        CHECK(strcmp(last_what, "CallToolResultResponse_Result") == 0);
    }
    trapped = 0;
}

// A union the document cannot separate keeps its bytes instead of a branch, so
// an unset one has neither. That is the same nothing-set bug as above and now
// reports as one: splicing the null span used to go to the decode hook, which
// takes a position in the input, with a pointer that was never in it.
static void test_encode_refuses_an_undecided_union_with_no_bytes(void)
{
    static char out[64];
    struct McpPrimitiveSchemaDefinition v = {0};

    checks++;
    trapped = 1;
    if (setjmp(trap) == 0) {
        size_t n = mcp_encode_primitive_schema_definition(&v, out, sizeof out);
        failures++;
        fprintf(stderr, "\n  encoded an empty union as %.*s", (int)n, out);
    } else {
        CHECK(last_err == MCP_ERR_MISSING);
        CHECK(strcmp(last_what, "PrimitiveSchemaDefinition") == 0);
    }
    trapped = 0;
}

int main(void)
{
    current_test = "test_initialize_request";
    test_initialize_request();
    current_test = "test_notification_has_no_id";
    test_notification_has_no_id();
    current_test = "test_error_response";
    test_error_response();
    current_test = "test_tool_with_optionals";
    test_tool_with_optionals();
    current_test = "test_content_block_tag_last";
    test_content_block_tag_last();
    current_test = "test_call_tool_result_with_content";
    test_call_tool_result_with_content();
    current_test = "test_escapes_and_unicode";
    test_escapes_and_unicode();
    current_test = "test_meta_passes_through_verbatim";
    test_meta_passes_through_verbatim();
    current_test = "test_base64_blob";
    test_base64_blob();
    current_test = "test_unknown_keys_are_skipped";
    test_unknown_keys_are_skipped();
#if MCP_VALIDATE
    current_test = "test_near_miss_key_is_unknown";
    test_near_miss_key_is_unknown();
    current_test = "test_missing_required_member";
    test_missing_required_member();
    current_test = "test_truncated_input_stays_in_bounds";
    test_truncated_input_stays_in_bounds();
    current_test = "test_escaped_key";
    test_escaped_key();
    current_test = "test_rejects_malformed";
    test_rejects_malformed();
#endif
    current_test = "test_duplicate_declared_member";
    test_duplicate_declared_member();
    current_test = "test_open_object_keeps_its_bytes";
    test_open_object_keeps_its_bytes();
    current_test = "test_duplicate_undeclared_member_is_kept";
    test_duplicate_undeclared_member_is_kept();
    current_test = "test_peak_memory";
    test_peak_memory();
    current_test = "test_roundtrip_tool";
    test_roundtrip_tool();
    current_test = "test_open_object_survives_a_round_trip";
    test_open_object_survives_a_round_trip();
    current_test = "test_roundtrip_union_and_array";
    test_roundtrip_union_and_array();
    current_test = "test_encoder_reports_length_without_writing";
    test_encoder_reports_length_without_writing();
    current_test = "test_encode_refuses_an_unset_union";
    test_encode_refuses_an_unset_union();
    current_test = "test_encode_refuses_an_undecided_union_with_no_bytes";
    test_encode_refuses_an_undecided_union_with_no_bytes();

    return check_report();
}
