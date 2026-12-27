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

void schemac_mcp_fail_hook(const char *at, enum McpErr err)
{
    (void)at;
    if (!trapped) fprintf(stderr, "\n  in %s: ", current_test);
    last_err = err;
    if (trapped) longjmp(trap, 1);
    fprintf(stderr, "\n  unexpected decode failure, err=%d", (int)err);
    abort();
}

// Encoding errors identify the value by name.
void schemac_mcp_enc_fail_hook(const char *what, enum McpErr err)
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
    struct Arena perm = arena(perm_mem, sizeof perm_mem);                      \
    struct Arena scratch = arena(scratch_mem, sizeof scratch_mem);             \
    size_t   len     = strlen(text);                                           \
    memcpy(buf, (text), len + 1)

static int raweq(struct Raw r, const char *want)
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

    // The id member distinguishes requests from notifications.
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
    // The discriminator may be the final key.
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
    // _meta preserves its original JSON bytes.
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
    // Unknown members are allowed when additionalProperties is omitted.
    const char *msg =
        "{\"name\":\"t\",\"inputSchema\":{\"type\":\"object\"},"
        "\"futureField\":{\"nested\":[1,2,3]},\"another\":\"x\"}";
    LOAD(msg);

    struct McpTool tool = {0};
    mcp_decode_tool(buf, len, &perm, &scratch, &tool);
    CHECK(strcmp(tool.name, "t") == 0);
}

// Undeclared keys of a declared key's length, some sharing its first byte too,
// with values of other types. Trusted decoding must skip them as validation
// does, and keep its place for the members after them.
static void test_unknown_keys_like_declared_ones(void)
{
    const char *msg =
        "{\"nome\":{\"a\":[1,{\"b\":2}]},\"tiles\":[1,2,3],\"icoms\":\"x\","
        "\"dxxxxxxxxxx\":5,\"_mexa\":null,\"inputSchema\":{\"type\":\"object\"},"
        "\"name\":\"t\"}";
    LOAD(msg);

    struct McpTool tool = {0};
    mcp_decode_tool(buf, len, &perm, &scratch, &tool);
    CHECK(strcmp(tool.name, "t") == 0);
    CHECK(!tool.title);
    CHECK(!tool.icons.v);
    CHECK(!tool.description);
    CHECK(!tool._meta.p);
}

#if SCHEMAC_VALIDATE
static void test_near_miss_key_is_unknown(void)
{
    // "nQme" is not "name", only as long. It is skipped, and validation then
    // reports the missing required name.
    checks++;
    trapped = 1;
    if (setjmp(trap) == 0) {
        struct Arena perm = arena(perm_mem, sizeof perm_mem);
        struct Arena scratch = arena(scratch_mem, sizeof scratch_mem);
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
        struct Arena perm = arena(perm_mem, sizeof perm_mem);
        struct Arena scratch = arena(scratch_mem, sizeof scratch_mem);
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

#if SCHEMAC_VALIDATE
// Allocate exactly the input length to expose over-reads on truncated JSON.
static void test_truncated_input_stays_in_bounds(void)
{
    static const char *cut[] = {
        "{\"name\":\"t\"", "{\"name\":", "{\"name\"", "{",
        "{\"name\":\"t\",", "{\"inputSchema\":{\"type\":\"object\"",
        "{\"icons\":[", "{\"icons\":[{",
    };
    for (volatile size_t i = 0; i < sizeof cut / sizeof *cut; i++) {
        checks++;
        trapped = 1;
        if (setjmp(trap) == 0) {
            size_t   n     = strlen(cut[i]);
            char    *exact = (char *)malloc(n);
            memcpy(exact, cut[i], n);
            struct Arena   perm    = arena(perm_mem, sizeof perm_mem);
            struct Arena   scratch = arena(scratch_mem, sizeof scratch_mem);
            struct McpTool tool    = {0};
            mcp_decode_tool(exact, n, &perm, &scratch, &tool);
            free(exact);
            failures++;
            fprintf(stderr, "\n  accepted truncated input: %s", cut[i]);
        }
        trapped = 0;
    }
}

// Duplicate declared members use the required-member presence bits.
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
// Trusted decoding keeps the last value of a duplicate member.
static void test_duplicate_declared_member(void)
{
    LOAD("{\"name\":\"first\",\"name\":\"second\","
         "\"inputSchema\":{\"type\":\"object\"}}");
    struct McpTool tool = {0};
    mcp_decode_tool(buf, len, &perm, &scratch, &tool);
    CHECK(strcmp(tool.name, "second") == 0);
}
#endif

#if SCHEMAC_VALIDATE
// Unescape keys into scratch without scanning the copy.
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
            struct Arena perm    = arena(perm_mem, sizeof perm_mem);
            struct Arena scratch = arena(scratch_mem, sizeof scratch_mem);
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
    // Decode escaped declared members without modifying the retained raw object.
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
    // The raw span points into the input; only escaped values need copies.
    CHECK(tool.inputSchema.raw.p >= buf && tool.inputSchema.raw.p < buf + sizeof buf);
}

// Preserve duplicate undeclared keys in order. Declared keys must be unique.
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
// subtraction, which is exactly how the README's peak column was measured, and
// the column stops being a figure someone has to notice has gone stale.

// Use the README benchmark document for the peak-memory assertion.
static const char tools_list[] = {
#embed "mcp_tools_list.json"
    , 0
};

#define PEAK_TOOLS 53
#define PEAK_BYTES 23776 // measured, both builds; see test_peak_memory

static size_t decode_tools_list(void)
{
    size_t len = sizeof tools_list - 1;
    struct Arena perm    = arena(perm_mem, sizeof perm_mem);
    struct Arena scratch = arena(scratch_mem, sizeof scratch_mem);
    memcpy(buf, tools_list, len + 1); // a decode rewrites what it is given

    struct McpListToolsResultResponse r;
    mcp_decode_list_tools_result_response(buf, len, &perm, &scratch, &r);
    CHECK(r.result.tools.n == PEAK_TOOLS);
    // Check the final tool to ensure the whole document was decoded.
    CHECK(strcmp(r.result.tools.v[PEAK_TOOLS - 1].name, "tool_052_workspace") == 0);

    return (size_t)(perm.beg - perm_mem) + (size_t)(scratch.beg - scratch_mem);
}

static void test_peak_memory(void)
{
    CHECK(sizeof tools_list - 1 == 60022);

    size_t peak = decode_tools_list();

    // Expected peak: 23.2 KB for 58.6 KB of JSON -- 10.9 KB of decoded values
    // and 12.3 KB of scanner tables. Allow a one-eighth margin for changes.
    CHECK(peak < PEAK_BYTES + PEAK_BYTES / 8);
    CHECK(peak > PEAK_BYTES - PEAK_BYTES / 8);
    // Peak arena use must remain below the input size.
    CHECK(peak < sizeof tools_list - 1);

    // Resetting and reusing the arenas must reproduce the same peak in both modes.
    for (int i = 0; i < 4; i++) CHECK(decode_tools_list() == peak);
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

    // Compare decoded values; encoding normalizes member order and whitespace.
    struct Arena p2 = arena(perm_mem, sizeof perm_mem);
    struct Arena s2 = arena(scratch_mem, sizeof scratch_mem);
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
    // Preserve undeclared members when re-encoding an open object.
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

    // Emit each declared member once, skipping its retained raw entry.
    // The second "type" belongs to a nested object.
    int object_types = 0;
    for (const char *q = out; (q = strstr(q, "\"type\":\"object\"")); q++)
        object_types++;
    CHECK(object_types == 1);

    // What comes back decodes to the same thing.
    struct Arena p2 = arena(perm_mem, sizeof perm_mem);
    struct Arena s2 = arena(scratch_mem, sizeof scratch_mem);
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

    struct Arena p2 = arena(perm_mem, sizeof perm_mem);
    struct Arena s2 = arena(scratch_mem, sizeof scratch_mem);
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

// jsonrpc and method admit one value each: the struct holds neither, the
// decoder checks both, and the encoder writes both.
static void test_pinned_members(void)
{
    struct McpToolListChangedNotification note = {0};
    out[mcp_encode_tool_list_changed_notification(&note, out, sizeof out)] = 0;
    const char *want =
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/tools/list_changed\"}";
    CHECK(strcmp(out, want) == 0);

    LOAD(want);
    mcp_decode_tool_list_changed_notification(buf, len, &perm, &scratch, &note);
    CHECK(!note.has.params);

#if SCHEMAC_VALIDATE
    static const char *const bad[] = {
        "{\"jsonrpc\":\"1.0\",\"method\":\"notifications/tools/list_changed\"}",
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/tools/list_changes\"}",
        "{\"method\":\"notifications/tools/list_changed\"}",
    };
    static const enum McpErr err[] = {MCP_ERR_ENUM, MCP_ERR_ENUM, MCP_ERR_MISSING};
    for (int i = 0; i < 3; i++) {
        checks++;
        trapped = 1;
        if (setjmp(trap) == 0) {
            LOAD(bad[i]);
            mcp_decode_tool_list_changed_notification(buf, len, &perm, &scratch,
                                                      &note);
            failures++;
            fprintf(stderr, "\n  accepted %s", bad[i]);
        } else {
            CHECK(last_err == err[i]);
        }
        trapped = 0;
    }
#endif
}

// Encoding must reject unset values in both validation modes.
static void test_encode_refuses_an_unset_union(void)
{
    static char out[256];
    struct McpCallToolResultResponse res = {
        .id = {.kind = MCP_REQUEST_ID_INTEGER, .integer = 3},
    };

    checks++;
    trapped = 1;
    if (setjmp(trap) == 0) {
        size_t n = mcp_encode_call_tool_result_response(&res, out, sizeof out);
        failures++;
        fprintf(stderr, "\n  encoded an unset union as %.*s", (int)n, out);
    } else {
        CHECK(last_err == MCP_ERR_MISSING);
        // Report the failing member by name.
        CHECK(strcmp(last_what, "CallToolResultResponse_Result") == 0);
    }
    trapped = 0;
}

// A union with no branch selected cannot be written; report it through the
// encode hook rather than emitting something arbitrary.
static void test_encode_refuses_a_union_with_no_branch(void)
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
    current_test = "test_unknown_keys_like_declared_ones";
    test_unknown_keys_like_declared_ones();
#if SCHEMAC_VALIDATE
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
    current_test = "test_pinned_members";
    test_pinned_members();
    current_test = "test_encode_refuses_an_unset_union";
    test_encode_refuses_an_unset_union();
    current_test = "test_encode_refuses_a_union_with_no_branch";
    test_encode_refuses_a_union_with_no_branch();

    return check_report();
}
