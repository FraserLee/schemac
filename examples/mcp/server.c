/* MCP over stdio, one JSON-RPC message per line. See client.c to run. */

#define MCP_IMPLEMENTATION
#define SCHEMAC_DEFAULTS
#include "2026-07-28/mcp.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static char line[1 << 16];
static char out[1 << 16];

// The encoder returns the required length even on truncation.
static void emit(size_t n)
{
    assert(n < sizeof out);
    out[n] = '\n';
    fwrite(out, 1, n + 1, stdout);
    fflush(stdout);
}

static void reply_discover(struct McpRequestId id)
{
    const char *versions[] = {"2025-11-25"};

    struct McpDiscoverResultResponse res = {
        .id     = id,
        // Zero means unset.
        .result = {.resultType        = "complete",
                   .cacheScope        = MCP_CACHE_SCOPE_PRIVATE,
                   .supportedVersions = {versions, 1},
                   .capabilities      = {.has.tools = true}},
    };

    emit(mcp_encode_discover_result_response(&res, out, sizeof out));
}

static void reply_tools(struct McpRequestId id)
{
    // The encoder supplies the constant type "object".
    static const char schema[] =
        "{\"properties\":{\"a\":{\"type\":\"integer\"}"
                        ",\"b\":{\"type\":\"integer\"}}"
        ",\"required\":[\"a\",\"b\"]}";

    struct McpTool add = {
        .name        = "add",
        .description = "Add two integers.",
        .inputSchema = {.raw = {schema, sizeof schema - 1}},
    };

    struct McpListToolsResultResponse res = {
        .id     = id,
        .result = {.resultType = "complete",
                   .cacheScope = MCP_CACHE_SCOPE_PRIVATE,
                   .tools      = {&add, 1}},
    };

    emit(mcp_encode_list_tools_result_response(&res, out, sizeof out));
}

static void reply_call(const struct McpCallToolRequest *req,
                       struct Arena *perm, struct Arena *scratch)
{
    assert(strcmp(req->params.name, "add") == 0);

    // Copy the raw arguments into writable memory for decoding.
    struct McpJSONObject args = {0};
    mcp_decode_json_object((char *)req->params.arguments.p,
                           req->params.arguments.n, perm, scratch, &args);

    int64_t a = 0, b = 0;
    for (uint32_t i = 0; i < args.n; i++) {
        int64_t v = args.v[i].v->json_value_alt.integer;
        if (strcmp(args.v[i].k, "a") == 0) a = v;
        if (strcmp(args.v[i].k, "b") == 0) b = v;
    }

    char text[32];
    snprintf(text, sizeof text, "%lld", (long long)(a + b));

    // Selecting this branch emits "type": "text".
    struct McpContentBlock content = {
        .kind         = MCP_CONTENT_BLOCK_TEXT_CONTENT,
        .text_content = {.text = text},
    };
    struct McpCallToolResultResponse res = {.id = req->id};
    res.result.kind = MCP_CALL_TOOL_RESULT_RESPONSE_RESULT_CALL_TOOL_RESULT;
    res.result.call_tool_result = (struct McpCallToolResult){
        .resultType = "complete",
        .content    = {&content, 1},
    };

    emit(mcp_encode_call_tool_result_response(&res, out, sizeof out));
}

int main(void)
{
    while (fgets(line, sizeof line, stdin)) {
        size_t n = strcspn(line, "\r\n");
        if (!n) continue;
        line[n] = 0;

        struct Arena            perm    = heap();
        struct Arena            scratch = heap();
        struct McpClientRequest req     = {0};
        mcp_decode_client_request(line, n, &perm, &scratch, &req);

        switch (req.kind) {
        case MCP_CLIENT_REQUEST_DISCOVER_REQUEST:
            reply_discover(req.discover_request.id);             break;
        case MCP_CLIENT_REQUEST_LIST_TOOLS_REQUEST:
            reply_tools(req.list_tools_request.id);              break;
        case MCP_CLIENT_REQUEST_CALL_TOOL_REQUEST:
            reply_call(&req.call_tool_request, &perm, &scratch); break;
        default:
            fprintf(stderr, "server: request kind %d unimplemented\n",
                    (int)req.kind);
        }

        heap_free(&perm);
        heap_free(&scratch);
    }
}
