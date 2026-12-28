// Built as is, and once with each of:
//     SCHEMAC_VALIDATE=0
//     SCHEMAC_PRETTY
//     MCP_CHOOSE_SERVER_RESULT
//     MCP20250618_IMPLEMENTATION  beside two more headers

#ifdef MCP_CHOOSE_SERVER_RESULT
// Declare the callback before the header; define it after the branch constants.
int choose_server_result(const char *span, unsigned n);
#endif

#ifdef MCP20250618_IMPLEMENTATION
// Declarations first: every implementation must accept its struct Schemac__Dec.
#include "gen.h"
#endif

#define MCP_IMPLEMENTATION
#include "mcp.h"

#ifdef MCP20250618_IMPLEMENTATION
#define GEN_IMPLEMENTATION
#define SCHEMAC_DEFAULTS
#include "mcp20250618.h"
#include "gen.h"
#endif

#ifdef SCHEMAC_PRETTY
#define GEN_IMPLEMENTATION
#define SCHEMAC_DEFAULTS
#include "gen.h"
#endif

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "check.h"

static jmp_buf trap;
static int     trapped;
static enum McpErr  last_err;
static const char  *last_what;

static const char *current_test;

void schemac_mcp_fail_hook(const char *at, enum McpErr err)
{
    (void)at;
    if (!trapped) fprintf(stderr, "\n  in %s: ", current_test);
    last_err = err;
    if (trapped) longjmp(trap, 1);
    fprintf(stderr, "\n  unexpected decode failure, err=%d", (int)err);
    abort();
}

void schemac_mcp_enc_fail_hook(const char *what, enum McpErr err)
{
    last_what = what;
    last_err  = err;
    if (trapped) longjmp(trap, 1);
    fprintf(stderr, "\n  in %s: cannot encode %s, err=%d",
            current_test, what, (int)err);
    abort();
}

static char data_mem[1 << 22], scratch_mem[1 << 22];
static char buf[1 << 16];

#define LOAD(text)                                                             \
    struct Arena data = arena(data_mem, sizeof data_mem);                      \
    struct Arena scratch = arena(scratch_mem, sizeof scratch_mem);             \
    size_t   len     = strlen(text);                                           \
    memcpy(buf, (text), len + 1)

static int raweq(struct Raw r, const char *want)
{
    return r.n == strlen(want) && memcmp(r.p, want, r.n) == 0;
}

static void test_initialize_request(void)
{
    const char *msg =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{"
        "\"protocolVersion\":\"2025-06-18\","
        "\"capabilities\":{\"roots\":{\"listChanged\":true},\"sampling\":{}},"
        "\"clientInfo\":{\"name\":\"test-client\",\"version\":\"1.0.0\"}}}";
    LOAD(msg);

    struct McpJSONRPCMessage m;
    mcp_decode_jsonrpc_message(buf, len, &data, &scratch, &m);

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
    mcp_decode_jsonrpc_message(buf, len, &data, &scratch, &m);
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
    mcp_decode_jsonrpc_message(buf, len, &data, &scratch, &m);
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
    mcp_decode_tool(buf, len, &data, &scratch, &tool);

    CHECK(strcmp(tool.name, "get_weather") == 0);
    CHECK(tool.title);
    CHECK(tool.description);
    CHECK(strcmp(tool.title, "Weather") == 0);
    CHECK(!tool.icons.v);
    CHECK(!tool.has.outputSchema);
}

static void test_content_block_tag_last(void)
{
    // The discriminator may be the final key.
    const char *msg = "{\"text\":\"hello\",\"type\":\"text\"}";
    LOAD(msg);

    struct McpContentBlock c;
    mcp_decode_content_block(buf, len, &data, &scratch, &c);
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
    mcp_decode_call_tool_result(buf, len, &data, &scratch, &r);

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
    mcp_decode_content_block(buf, len, &data, &scratch, &c);
    CHECK(strcmp(c.text_content.text,
                "tab\there \xe2\x82\xac \xf0\x9f\x98\x80 \"q\"") == 0);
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
    mcp_decode_tool(buf, len, &data, &scratch, &tool);
    CHECK(tool._meta.p);
    CHECK(raweq(tool._meta, "{\"trace\":\"a\\nb\",\"depth\":3}"));
    CHECK(memchr(tool._meta.p, '\n', tool._meta.n) == NULL);
}

static void test_base64_blob(void)
{
    const char *msg =
        "{\"type\":\"image\",\"mimeType\":\"image/png\",\"data\":\"aGVsbG8=\"}";
    LOAD(msg);

    struct McpContentBlock c;
    mcp_decode_content_block(buf, len, &data, &scratch, &c);
    CHECK(c.kind == MCP_CONTENT_BLOCK_IMAGE_CONTENT);
    CHECK(c.image_content.data.n == 5);
    CHECK(memcmp(c.image_content.data.p, "hello", 5) == 0);
}

static void test_unknown_keys_are_skipped(void)
{
    const char *msg =
        "{\"name\":\"t\",\"inputSchema\":{\"type\":\"object\"},"
        "\"futureField\":{\"nested\":[1,2,3]},\"another\":\"x\"}";
    LOAD(msg);

    struct McpTool tool = {0};
    mcp_decode_tool(buf, len, &data, &scratch, &tool);
    CHECK(strcmp(tool.name, "t") == 0);
}

// Unknown keys can collide with declared keys and have a different value type.
// Both decoders must skip the entire value.
static void test_unknown_keys_like_declared_ones(void)
{
    const char *msg =
        "{\"nome\":{\"a\":[1,{\"b\":2}]},\"tiles\":[1,2,3],\"icoms\":\"x\","
        "\"dxxxxxxxxxx\":5,\"_mexa\":null,\"inputSchema\":{\"type\":\"object\"},"
        "\"name\":\"t\"}";
    LOAD(msg);

    struct McpTool tool = {0};
    mcp_decode_tool(buf, len, &data, &scratch, &tool);
    CHECK(strcmp(tool.name, "t") == 0);
    CHECK(!tool.title);
    CHECK(!tool.icons.v);
    CHECK(!tool.description);
    CHECK(!tool._meta.p);
}

#if SCHEMAC_VALIDATE
static void test_near_miss_key_is_unknown(void)
{
    // "nQme" leaves the required "name" missing.
    checks++;
    trapped = 1;
    if (setjmp(trap) == 0) {
        struct Arena data = arena(data_mem, sizeof data_mem);
        struct Arena scratch = arena(scratch_mem, sizeof scratch_mem);
        const char *msg = "{\"nQme\":\"x\",\"inputSchema\":{\"type\":\"object\"}}";
        size_t   n = strlen(msg);
        memcpy(buf, msg, n + 1);
        struct McpTool tool = {0};
        mcp_decode_tool(buf, n, &data, &scratch, &tool);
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
        struct Arena data = arena(data_mem, sizeof data_mem);
        struct Arena scratch = arena(scratch_mem, sizeof scratch_mem);
        const char *msg = "{\"title\":\"no name or schema here\"}";
        size_t   n = strlen(msg);
        memcpy(buf, msg, n + 1);
        struct McpTool tool = {0};
        mcp_decode_tool(buf, n, &data, &scratch, &tool);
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
            struct Arena   data    = arena(data_mem, sizeof data_mem);
            struct Arena   scratch = arena(scratch_mem, sizeof scratch_mem);
            struct McpTool tool    = {0};
            mcp_decode_tool(exact, n, &data, &scratch, &tool);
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
        mcp_decode_tool(buf, len, &data, &scratch, &tool);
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
    mcp_decode_tool(buf, len, &data, &scratch, &tool);
    CHECK(strcmp(tool.name, "second") == 0);
}
#endif

#if SCHEMAC_VALIDATE
static void test_escaped_key(void)
{
    LOAD("{\"\\u006eame\":\"t\",\"inputSchema\":{\"type\":\"object\"}}");

    struct McpTool tool = {0};
    mcp_decode_tool(buf, len, &data, &scratch, &tool);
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
            struct Arena data    = arena(data_mem, sizeof data_mem);
            struct Arena scratch = arena(scratch_mem, sizeof scratch_mem);
            size_t   n       = strlen(bad[i]);
            memcpy(buf, bad[i], n + 1);
            struct McpTool tool = {0};
            mcp_decode_tool(buf, n, &data, &scratch, &tool);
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
    mcp_decode_tool(buf, len, &data, &scratch, &tool);

    CHECK(raweq(tool.inputSchema.raw,
                "{\"type\":\"object\",\"$schema\":\"a\\nb\","
                "\"vendorThing\":\"c\\nd\"}"));
    CHECK(memchr(tool.inputSchema.raw.p, '\n', tool.inputSchema.raw.n) == NULL);
    CHECK(strcmp(tool.inputSchema._schema, "a\nb") == 0);
    CHECK(tool.inputSchema.raw.p >= buf && tool.inputSchema.raw.p < buf + sizeof buf);
}

// Preserve duplicate undeclared keys in order. Declared keys must be unique.
static void test_duplicate_undeclared_member_is_kept(void)
{
    LOAD("{\"name\":\"t\",\"inputSchema\":{\"type\":\"object\","
         "\"vendorThing\":1,\"vendorThing\":2}}");

    struct McpTool tool = {0};
    mcp_decode_tool(buf, len, &data, &scratch, &tool);
    CHECK(raweq(tool.inputSchema.raw,
                "{\"type\":\"object\",\"vendorThing\":1,\"vendorThing\":2}"));
}

// Neither arena frees memory during decoding. Final usage includes discarded
// count tables, so it also measures peak usage.

static const char tools_list[] = {
#embed "mcp_tools_list.json"
    , 0
};

#define PEAK_TOOLS 53
#define PEAK_BYTES 23776

static size_t decode_tools_list(void)
{
    size_t len = sizeof tools_list - 1;
    struct Arena data    = arena(data_mem, sizeof data_mem);
    struct Arena scratch = arena(scratch_mem, sizeof scratch_mem);
    memcpy(buf, tools_list, len + 1);

    struct McpListToolsResultResponse r;
    mcp_decode_list_tools_result_response(buf, len, &data, &scratch, &r);
    CHECK(r.result.tools.n == PEAK_TOOLS);
    CHECK(strcmp(r.result.tools.v[PEAK_TOOLS - 1].name, "tool_052_workspace") == 0);

    return (size_t)(data.beg - data_mem) + (size_t)(scratch.beg - scratch_mem);
}

static void test_peak_memory(void)
{
    CHECK(sizeof tools_list - 1 == 60022);

    size_t peak = decode_tools_list();

    // Allow 12.5% above the measured peak of 10.9 KB for values and 12.3 KB for tables.
    CHECK(peak < PEAK_BYTES + PEAK_BYTES / 8);
    CHECK(peak > PEAK_BYTES - PEAK_BYTES / 8);
    CHECK(peak < sizeof tools_list - 1);

    for (int i = 0; i < 4; i++) CHECK(decode_tools_list() == peak);
}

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
    mcp_decode_tool(buf, len, &data, &scratch, &tool);

    size_t need = mcp_encode_tool(out, sizeof out, &tool);
    CHECK(need > 0 && need < sizeof out);
    out[need] = 0;

    // Compare decoded values; encoding normalizes member order and whitespace.
    struct Arena p2 = arena(data_mem, sizeof data_mem);
    struct Arena s2 = arena(scratch_mem, sizeof scratch_mem);
    memcpy(again, out, need + 1);
    struct McpTool back = {0};
    mcp_decode_tool(again, need, &p2, &s2, &back);

    CHECK(strcmp(back.name, "get_weather") == 0);
    CHECK(back.title);
    CHECK(strcmp(back.title, "Weather") == 0);
    CHECK(!back.description);
    CHECK(back._meta.p);
    CHECK(raweq(back._meta, "{\"trace\":\"a\\nb\"}"));
}

static void test_open_object_survives_a_round_trip(void)
{
    const char *msg =
        "{\"name\":\"t\",\"inputSchema\":{\"type\":\"object\","
        "\"properties\":{\"loc\":{\"type\":\"string\"}},"
        "\"required\":[\"loc\"]}}";
    LOAD(msg);

    struct McpTool tool = {0};
    mcp_decode_tool(buf, len, &data, &scratch, &tool);

    size_t need = mcp_encode_tool(out, sizeof out, &tool);
    out[need] = 0;

    CHECK(strstr(out, "\"properties\"") != NULL);
    CHECK(strstr(out, "\"loc\"") != NULL);
    CHECK(strstr(out, "\"required\"") != NULL);

#ifndef SCHEMAC_PRETTY
    // Emit each declared member once, skipping its retained raw entry.
    // The second "type" belongs to a nested object.
    int object_types = 0;
    for (const char *q = out; (q = strstr(q, "\"type\":\"object\"")); q++)
        object_types++;
    CHECK(object_types == 1);
#endif

    struct Arena p2 = arena(data_mem, sizeof data_mem);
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
    mcp_decode_call_tool_result(buf, len, &data, &scratch, &r);

    size_t need = mcp_encode_call_tool_result(out, sizeof out, &r);
    out[need] = 0;

    struct Arena p2 = arena(data_mem, sizeof data_mem);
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

static void test_encoder_behaves_like_snprintf(void)
{
    const char *msg = "{\"name\":\"t\",\"inputSchema\":{\"type\":\"object\"}}";
    LOAD(msg);

    struct McpTool tool = {0};
    mcp_decode_tool(buf, len, &data, &scratch, &tool);

    size_t need = mcp_encode_tool(NULL, 0, &tool);
    CHECK(mcp_encode_tool(out, sizeof out, &tool) == need && strlen(out) == need);

    for (size_t cap = 0; cap <= need + 2; cap++) {
        char   small[128];
        size_t kept = cap <= need ? cap - 1 : need;
        memset(small, 0x7f, sizeof small);
        CHECK(mcp_encode_tool(small, cap, &tool) == need);
        if (cap) CHECK(strlen(small) == kept && !memcmp(small, out, kept));
        CHECK(small[cap] == 0x7f);
    }
}

// The encoder supplies the constants jsonrpc and method.
static void test_pinned_members(void)
{
    struct McpToolListChangedNotification note = {0};
    out[mcp_encode_tool_list_changed_notification(out, sizeof out, &note)] = 0;
    const char *want =
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/tools/list_changed\"}";
#ifndef SCHEMAC_PRETTY
    CHECK(strcmp(out, want) == 0);
#endif

    LOAD(want);
    mcp_decode_tool_list_changed_notification(buf, len, &data, &scratch, &note);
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
            mcp_decode_tool_list_changed_notification(buf, len, &data, &scratch,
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

static void test_encode_refuses_an_unset_union(void)
{
    static char out[256];
    struct McpCallToolResultResponse res = {
        .id = {.kind = MCP_REQUEST_ID_INTEGER, .integer = 3},
    };

    checks++;
    trapped = 1;
    if (setjmp(trap) == 0) {
        size_t n = mcp_encode_call_tool_result_response(out, sizeof out, &res);
        failures++;
        fprintf(stderr, "\n  encoded an unset union as %.*s", (int)n, out);
    } else {
        CHECK(last_err == MCP_ERR_MISSING);
        CHECK(strcmp(last_what, "CallToolResultResponse_Result") == 0);
    }
    trapped = 0;
}

static void test_encode_refuses_a_union_with_no_branch(void)
{
    static char out[64];
    struct McpPrimitiveSchemaDefinition v = {0};

    checks++;
    trapped = 1;
    if (setjmp(trap) == 0) {
        size_t n = mcp_encode_primitive_schema_definition(out, sizeof out, &v);
        failures++;
        fprintf(stderr, "\n  encoded an empty union as %.*s", (int)n, out);
    } else {
        CHECK(last_err == MCP_ERR_MISSING);
        CHECK(strcmp(last_what, "PrimitiveSchemaDefinition") == 0);
    }
    trapped = 0;
}

#ifdef SCHEMAC_PRETTY
static void check_layout(size_t need, const char *want)
{
    out[need] = 0;
    CHECK(strcmp(out, want) == 0);
    if (strcmp(out, want) != 0) fprintf(stderr, "\n--- got ---\n%s\n", out);
}

// Members align with the opening delimiter; separators lead.
static void test_pretty(void)
{
    struct GenBag bag = {0};
    check_layout(gen_encode_bag(out, sizeof out, &bag), "{ }");
    {
        LOAD("{\"a\":\"x\",\"y\":\"z\",\"bb\":2}");
        gen_decode_bag(buf, len, &data, &scratch, &bag);
        check_layout(gen_encode_bag(out, sizeof out, &bag),
                     "{ \"a\": \"x\"\n, \"bb\": 2\n, \"y\": \"z\"\n}");
    }

    LOAD("{\"name\":\"t\",\"title\":\"T\",\"inputSchema\":{\"type\":\"object\"}}");
    struct McpTool tool = {0};
    mcp_decode_tool(buf, len, &data, &scratch, &tool);

    size_t need = mcp_encode_tool(out, sizeof out, &tool);
    check_layout(need, "{ \"inputSchema\": { \"type\": \"object\"\n"
                       "                 }\n"
                       ", \"name\": \"t\"\n"
                       ", \"title\": \"T\"\n"
                       "}");
    CHECK(mcp_encode_tool(NULL, 0, &tool) == need);
}
#endif

#ifdef MCP_CHOOSE_SERVER_RESULT
// The pending request selects a response's branch.
static bool pending_was_call_tool;

int choose_server_result(const char *span, unsigned n)
{
    (void)span;
    (void)n;
    return pending_was_call_tool ? MCP_SERVER_RESULT_CALL_TOOL_RESULT
                                 : MCP_SERVER_RESULT_RESULT;
}

static void test_choose(void)
{
    // The base branch accepts every ServerResult.
    const char *msg = "{\"resultType\":\"complete\",\"content\":"
                      "[{\"type\":\"text\",\"text\":\"hi\"}]}";
    struct McpServerResult r = {0};
    {
        LOAD(msg);
        pending_was_call_tool = true;
        mcp_decode_server_result(buf, len, &data, &scratch, &r);
        CHECK(r.kind == MCP_SERVER_RESULT_CALL_TOOL_RESULT);
        CHECK(r.call_tool_result.content.n == 1);
        CHECK(strcmp(r.call_tool_result.content.v[0].text_content.text, "hi") == 0);
    }
    {
        LOAD(msg);
        pending_was_call_tool = false;
        mcp_decode_server_result(buf, len, &data, &scratch, &r);
        CHECK(r.kind == MCP_SERVER_RESULT_RESULT);
    }
}
#endif

#ifdef MCP20250618_IMPLEMENTATION
// Names a caller may already have.
static int  hex4(int x)       { return x; }
static void scan_ws(void)     { }
static int  skip_string(void) { return 0; }
typedef struct { int x; } Count;
typedef struct { int x; } Arena;
struct Str { int x; };

// The Makefile checks what the object exports.
static void test_beside_other_headers(void)
{
    struct Arena data = heap(), scratch = heap();
    static char init[] =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":"
        "{\"protocolVersion\":\"2025-06-18\",\"capabilities\":{},"
        "\"clientInfo\":{\"name\":\"probe\",\"version\":\"1.0\"}}}";
    struct Mcp20250618InitializeRequest req = {0};
    mcp20250618_decode_initialize_request(init, sizeof init - 1, &data, &scratch, &req);
    CHECK(strcmp(req.params.protocolVersion, "2025-06-18") == 0);
    CHECK(strcmp(req.params.clientInfo.name, "probe") == 0);

    struct Arena data2 = heap(), scratch2 = heap();
    static char text[] = "{\"name\":\"add\",\"inputSchema\":{\"type\":\"object\"}}";
    struct McpTool tool = {0};
    mcp_decode_tool(text, sizeof text - 1, &data2, &scratch2, &tool);
    CHECK(strcmp(tool.name, "add") == 0);

    // An empty array is present, though it is all a heap arena has yet held.
    struct Arena fresh = heap();
    char empty[] = "{\"audience\":[]}";
    struct McpAnnotations ann = {0};
    mcp_decode_annotations(empty, sizeof empty - 1, &fresh, &scratch2, &ann);
    CHECK(mcp_encode_annotations(out, sizeof out, &ann) == sizeof empty - 1);
    heap_free(&fresh);

    Count c = {hex4(1)};
    Arena a = {0};
    struct Str s = {0};
    scan_ws();
    CHECK(!tool.title && c.x == 1 && a.x == 0 && s.x == 0 && skip_string() == 0);

    heap_free(&data);
    heap_free(&scratch);
    heap_free(&data2);
    heap_free(&scratch2);
}
#endif

#define RUN(test) (current_test = #test, test())

int main(void)
{
    RUN(test_initialize_request);
    RUN(test_notification_has_no_id);
    RUN(test_error_response);
    RUN(test_tool_with_optionals);
    RUN(test_content_block_tag_last);
    RUN(test_call_tool_result_with_content);
    RUN(test_escapes_and_unicode);
    RUN(test_meta_passes_through_verbatim);
    RUN(test_base64_blob);
    RUN(test_unknown_keys_are_skipped);
    RUN(test_unknown_keys_like_declared_ones);
#if SCHEMAC_VALIDATE
    RUN(test_near_miss_key_is_unknown);
    RUN(test_missing_required_member);
    RUN(test_truncated_input_stays_in_bounds);
    RUN(test_escaped_key);
    RUN(test_rejects_malformed);
#endif
    RUN(test_duplicate_declared_member);
    RUN(test_open_object_keeps_its_bytes);
    RUN(test_duplicate_undeclared_member_is_kept);
    RUN(test_peak_memory);
    RUN(test_roundtrip_tool);
    RUN(test_open_object_survives_a_round_trip);
    RUN(test_roundtrip_union_and_array);
    RUN(test_encoder_behaves_like_snprintf);
    RUN(test_pinned_members);
    RUN(test_encode_refuses_an_unset_union);
    RUN(test_encode_refuses_a_union_with_no_branch);
#ifdef SCHEMAC_PRETTY
    RUN(test_pretty);
#endif
#ifdef MCP_CHOOSE_SERVER_RESULT
    RUN(test_choose);
#endif
#ifdef MCP20250618_IMPLEMENTATION
    RUN(test_beside_other_headers);
#endif

    return check_report();
}
