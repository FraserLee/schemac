// End to end: generated MCP decoders against real protocol messages.
#define MCP_IMPLEMENTATION
#include "mcp.h"

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks = 0, failures = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        checks++;                                                              \
        if (!(cond)) {                                                         \
            failures++;                                                        \
            fprintf(stderr, "\n  %s:%d: CHECK(%s)", __FILE__, __LINE__, #cond);\
        }                                                                      \
    } while (0)

static jmp_buf trap;
static int     trapped;
static McpErr  last_err;

const char *current_test = "?";

void mcp_fail(const char *at, McpErr err)
{
    (void)at;
    if (!trapped) fprintf(stderr, "\n  in %s: ", current_test);
    last_err = err;
    if (trapped) longjmp(trap, 1);
    fprintf(stderr, "\n  unexpected decode failure, err=%d", (int)err);
    abort();
}

static char perm_mem[1 << 22], scratch_mem[1 << 22];
static char buf[1 << 16];

#define LOAD(text)                                                             \
    McpArena perm = mcp_arena(perm_mem, sizeof perm_mem);                  \
    McpArena scratch = mcp_arena(scratch_mem, sizeof scratch_mem);         \
    size_t   len     = strlen(text);                                           \
    memcpy(buf, (text), len + 1)

static int streq(McpStr s, const char *want)
{
    return s.n == strlen(want) && memcmp(s.p, want, s.n) == 0;
}

static int raweq(McpRaw r, const char *want)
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

    McpJSONRPCMessage m;
    mcp_decode_jsonrpc_message(buf, len, &perm, &scratch, &m);

    // A request carries an id; a notification declares none. That is the whole
    // discriminator.
    CHECK(m.kind == MCP_JSONRPC_MESSAGE_JSONRPC_REQUEST);
    CHECK(streq(m.jsonrpc_request.method, "initialize"));
    CHECK(m.jsonrpc_request.id.kind == MCP_REQUEST_ID_INTEGER);
    CHECK(m.jsonrpc_request.id.integer == 1);
}

static void test_notification_has_no_id(void)
{
    const char *msg =
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}";
    LOAD(msg);

    McpJSONRPCMessage m;
    mcp_decode_jsonrpc_message(buf, len, &perm, &scratch, &m);
    CHECK(m.kind == MCP_JSONRPC_MESSAGE_JSONRPC_NOTIFICATION);
    CHECK(streq(m.jsonrpc_notification.method, "notifications/initialized"));
}

static void test_error_response(void)
{
    const char *msg =
        "{\"jsonrpc\":\"2.0\",\"id\":7,\"error\":{\"code\":-32601,"
        "\"message\":\"Method not found\"}}";
    LOAD(msg);

    McpJSONRPCMessage m;
    mcp_decode_jsonrpc_message(buf, len, &perm, &scratch, &m);
    CHECK(m.kind == MCP_JSONRPC_MESSAGE_JSONRPC_ERROR_RESPONSE);
    CHECK(m.jsonrpc_error_response.error.code == -32601);
    CHECK(streq(m.jsonrpc_error_response.error.message, "Method not found"));
}

static void test_tool_with_optionals(void)
{
    const char *msg =
        "{\"name\":\"get_weather\",\"title\":\"Weather\","
        "\"description\":\"Current weather\","
        "\"inputSchema\":{\"type\":\"object\",\"properties\":{},\"required\":[]}}";
    LOAD(msg);

    McpTool tool = {0};
    mcp_decode_tool(buf, len, &perm, &scratch, &tool);

    CHECK(streq(tool.name, "get_weather"));
    CHECK(MCP_TOOL_HAS_TITLE(tool));
    CHECK(MCP_TOOL_HAS_DESCRIPTION(tool));
    CHECK(streq(tool.title, "Weather"));
    // Absent optionals are reported absent rather than zero-looking.
    CHECK(!(MCP_TOOL_HAS_ICONS(tool)));
    CHECK(!(MCP_TOOL_HAS_OUTPUT_SCHEMA(tool)));
}

static void test_content_block_tag_last(void)
{
    // The discriminating tag is the final key, which is legal and which a
    // decoder that assumed tag-first would get wrong.
    const char *msg = "{\"text\":\"hello\",\"type\":\"text\"}";
    LOAD(msg);

    McpContentBlock c;
    mcp_decode_content_block(buf, len, &perm, &scratch, &c);
    CHECK(c.kind == MCP_CONTENT_BLOCK_TEXT_CONTENT);
    CHECK(streq(c.text_content.text, "hello"));
}

static void test_call_tool_result_with_content(void)
{
    const char *msg =
        "{\"resultType\":\"complete\",\"content\":["
        "{\"type\":\"text\",\"text\":\"first\"},"
        "{\"type\":\"text\",\"text\":\"second\"}],\"isError\":false}";
    LOAD(msg);

    McpCallToolResult r = {0};
    mcp_decode_call_tool_result(buf, len, &perm, &scratch, &r);

    CHECK(r.content.n == 2);
    CHECK(r.content.v[0].kind == MCP_CONTENT_BLOCK_TEXT_CONTENT);
    CHECK(streq(r.content.v[0].text_content.text, "first"));
    CHECK(streq(r.content.v[1].text_content.text, "second"));
}

static void test_escapes_and_unicode(void)
{
    const char *msg =
        "{\"type\":\"text\",\"text\":\"tab\\there \\u20ac \\ud83d\\ude00 \\\"q\\\"\"}";
    LOAD(msg);

    McpContentBlock c;
    mcp_decode_content_block(buf, len, &perm, &scratch, &c);
    CHECK(streq(c.text_content.text,
                "tab\there \xe2\x82\xac \xf0\x9f\x98\x80 \"q\""));
    // Decoded in place, inside the buffer it arrived in.
    CHECK(c.text_content.text.p >= buf && c.text_content.text.p < buf + len);
}

static void test_meta_passes_through_verbatim(void)
{
    // _meta is an opaque bag: kept as the bytes that arrived, so a proxy can
    // echo it untouched.
    const char *msg =
        "{\"name\":\"t\",\"inputSchema\":{\"type\":\"object\"},"
        "\"_meta\":{\"trace\":\"a\\nb\",\"depth\":3}}";
    LOAD(msg);

    McpTool tool = {0};
    mcp_decode_tool(buf, len, &perm, &scratch, &tool);
    CHECK(MCP_TOOL_HAS_META(tool));
    CHECK(raweq(tool._meta, "{\"trace\":\"a\\nb\",\"depth\":3}"));
    // Still an escape, not a newline: the span was never rewritten.
    CHECK(memchr(tool._meta.p, '\n', tool._meta.n) == NULL);
}

static void test_base64_blob(void)
{
    const char *msg =
        "{\"type\":\"image\",\"mimeType\":\"image/png\",\"data\":\"aGVsbG8=\"}";
    LOAD(msg);

    McpContentBlock c;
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

    McpTool tool = {0};
    mcp_decode_tool(buf, len, &perm, &scratch, &tool);
    CHECK(streq(tool.name, "t"));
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
        McpArena perm = mcp_arena(perm_mem, sizeof perm_mem);
        McpArena scratch = mcp_arena(scratch_mem, sizeof scratch_mem);
        const char *msg = "{\"nQme\":\"x\",\"inputSchema\":{\"type\":\"object\"}}";
        size_t   n = strlen(msg);
        memcpy(buf, msg, n + 1);
        McpTool tool = {0};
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
        McpArena perm = mcp_arena(perm_mem, sizeof perm_mem);
        McpArena scratch = mcp_arena(scratch_mem, sizeof scratch_mem);
        const char *msg = "{\"title\":\"no name or schema here\"}";
        size_t   n = strlen(msg);
        memcpy(buf, msg, n + 1);
        McpTool tool = {0};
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
            McpArena perm    = mcp_arena(perm_mem, sizeof perm_mem);
            McpArena scratch = mcp_arena(scratch_mem, sizeof scratch_mem);
            McpTool  tool    = {0};
            mcp_decode_tool(exact, n, &perm, &scratch, &tool);
            free(exact);
            failures++;
            fprintf(stderr, "\n  accepted truncated input: %s", cut[i]);
        }
        trapped = 0;
    }
}

// An escaped key is unescaped into scratch rather than over the input, and
// that copy must not drag the scanner across it.
static void test_escaped_key(void)
{
    LOAD("{\"\\u006eame\":\"t\",\"inputSchema\":{\"type\":\"object\"}}");

    McpTool tool = {0};
    mcp_decode_tool(buf, len, &perm, &scratch, &tool);
    CHECK(streq(tool.name, "t"));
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
            McpArena perm = mcp_arena(perm_mem, sizeof perm_mem);
            McpArena scratch = mcp_arena(scratch_mem, sizeof scratch_mem);
            size_t   n       = strlen(bad[i]);
            memcpy(buf, bad[i], n + 1);
            McpTool tool = {0};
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
    // to echo. The copy is taken before decoding, so the escape is still an
    // escape.
    const char *msg =
        "{\"name\":\"t\",\"inputSchema\":{\"type\":\"object\","
        "\"vendorThing\":\"a\\nb\"}}";
    LOAD(msg);

    McpTool tool = {0};
    mcp_decode_tool(buf, len, &perm, &scratch, &tool);

    CHECK(raweq(tool.inputSchema.raw,
                "{\"type\":\"object\",\"vendorThing\":\"a\\nb\"}"));
    CHECK(memchr(tool.inputSchema.raw.p, '\n', tool.inputSchema.raw.n) == NULL);
    // And it is a copy, not a view: decoding the rest of the message has not
    // written over it.
    CHECK(tool.inputSchema.raw.p < buf || tool.inputSchema.raw.p >= buf + sizeof buf);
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

    McpTool tool = {0};
    mcp_decode_tool(buf, len, &perm, &scratch, &tool);

    size_t need = mcp_encode_tool(&tool, out, sizeof out);
    CHECK(need > 0 && need < sizeof out);
    out[need] = 0;

    // Re-decoding what we wrote gives back the same values. Byte equality with
    // the input is not the claim: declared members are written in schema order
    // and whitespace is gone.
    McpArena p2 = mcp_arena(perm_mem, sizeof perm_mem);
    McpArena s2 = mcp_arena(scratch_mem, sizeof scratch_mem);
    memcpy(again, out, need + 1);
    McpTool back = {0};
    mcp_decode_tool(again, need, &p2, &s2, &back);

    CHECK(streq(back.name, "get_weather"));
    CHECK(MCP_TOOL_HAS_TITLE(back));
    CHECK(streq(back.title, "Weather"));
    CHECK(!(MCP_TOOL_HAS_DESCRIPTION(back)));
    // The opaque bag survived the round trip intact.
    CHECK(MCP_TOOL_HAS_META(back));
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

    McpTool tool = {0};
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
    McpArena p2 = mcp_arena(perm_mem, sizeof perm_mem);
    McpArena s2 = mcp_arena(scratch_mem, sizeof scratch_mem);
    memcpy(again, out, need + 1);
    McpTool back = {0};
    mcp_decode_tool(again, need, &p2, &s2, &back);
    CHECK(streq(back.name, "t"));
    CHECK(strstr(back.inputSchema.raw.p, "properties") != NULL);
}

static void test_roundtrip_union_and_array(void)
{
    const char *msg =
        "{\"resultType\":\"complete\",\"content\":["
        "{\"type\":\"text\",\"text\":\"one\"},"
        "{\"type\":\"image\",\"mimeType\":\"image/png\",\"data\":\"aGk=\"}]}";
    LOAD(msg);

    McpCallToolResult r = {0};
    mcp_decode_call_tool_result(buf, len, &perm, &scratch, &r);

    size_t need = mcp_encode_call_tool_result(&r, out, sizeof out);
    out[need] = 0;

    McpArena p2 = mcp_arena(perm_mem, sizeof perm_mem);
    McpArena s2 = mcp_arena(scratch_mem, sizeof scratch_mem);
    memcpy(again, out, need + 1);
    McpCallToolResult back = {0};
    mcp_decode_call_tool_result(again, need, &p2, &s2, &back);

    CHECK(back.content.n == 2);
    CHECK(back.content.v[0].kind == MCP_CONTENT_BLOCK_TEXT_CONTENT);
    CHECK(streq(back.content.v[0].text_content.text, "one"));
    CHECK(back.content.v[1].kind == MCP_CONTENT_BLOCK_IMAGE_CONTENT);
    CHECK(back.content.v[1].image_content.data.n == 2);
    CHECK(memcmp(back.content.v[1].image_content.data.p, "hi", 2) == 0);
}

static void test_encoder_reports_length_without_writing(void)
{
    const char *msg = "{\"name\":\"t\",\"inputSchema\":{\"type\":\"object\"}}";
    LOAD(msg);

    McpTool tool = {0};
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
    current_test = "test_open_object_keeps_its_bytes";
    test_open_object_keeps_its_bytes();
    current_test = "test_roundtrip_tool";
    test_roundtrip_tool();
    current_test = "test_open_object_survives_a_round_trip";
    test_open_object_survives_a_round_trip();
    current_test = "test_roundtrip_union_and_array";
    test_roundtrip_union_and_array();
    current_test = "test_encoder_reports_length_without_writing";
    test_encoder_reports_length_without_writing();

    if (failures) {
        fprintf(stderr, "\n%d/%d checks failed\n", failures, checks);
        return 1;
    }
    printf("%d checks passed\n", checks);
    return 0;
}
