// A minimal MCP server: JSON-RPC 2.0 over stdio, one message per line.
//
//   cc -std=c23 -Wall -Wextra -Wpedantic -Ibuild -o build/ex_server examples/server.c
//
// Talks to examples/client.c over a pipe and a fifo for the way back:
//
//   mkfifo back && ./build/ex_client < back | ./build/ex_server > back

#define MCP_IMPLEMENTATION
#define MCP_DEFAULTS
#include "mcp.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

// A string literal as the wire type. McpStr.p is char *, not const char *,
// so the cast is the price of every literal that goes out.
#define STR(lit) ((struct McpStr){(char *)(lit), sizeof (lit) - 1})

static char line[1 << 16];
static char out[1 << 16];

static int streq(struct McpStr s, const char *lit)
{
    return s.n == strlen(lit) && memcmp(s.p, lit, s.n) == 0;
}

// The encoders are snprintf-style: they report what the message needed, so a
// message that did not fit is a bug here, not a condition to recover from.
static void emit(size_t n)
{
    assert(n < sizeof out);
    out[n] = '\n';
    fwrite(out, 1, n + 1, stdout);
    fflush(stdout);
}

// --- replies -----------------------------------------------------------------

static void reply_discover(struct McpRequestId id)
{
    struct McpStr versions[] = {STR("2025-11-25")};

    struct McpDiscoverResultResponse res = {
        .id      = id,
        .jsonrpc = MCP_JSONRPC_N2_0,
        .result  = {.resultType        = STR("complete"),
                    .supportedVersions = {versions, 1},
                    .capabilities      = {.has.tools = true}},
    };

    emit(mcp_encode_discover_result_response(&res, out, sizeof out));
}

static void reply_tools(struct McpRequestId id)
{
    // inputSchema is an open object: the generated struct carries `type` and
    // `$schema`, and everything else has to arrive as bytes to be spliced.
    static const char schema[] =
        "{\"properties\":{\"a\":{\"type\":\"integer\"}"
                        ",\"b\":{\"type\":\"integer\"}}"
        ",\"required\":[\"a\",\"b\"]}";

    struct McpTool add = {
        .name        = STR("add"),
        .description = STR("Add two integers."),
        .inputSchema = {.type = MCP_TOOL_INPUT_SCHEMA_TYPE_OBJECT,
                        .raw  = {schema, sizeof schema - 1}},
        .has         = {.description = true},
    };

    struct McpListToolsResultResponse res = {
        .id      = id,
        .jsonrpc = MCP_JSONRPC_N2_0,
        .result  = {.resultType = STR("complete"), .tools = {&add, 1}},
    };

    emit(mcp_encode_list_tools_result_response(&res, out, sizeof out));
}

static void reply_call(const struct McpCallToolRequest *req,
                       struct McpArena *perm, struct McpArena *scratch)
{
    assert(streq(req->params.name, "add"));

    // `arguments` is any JSON object as far as the schema knows, so the tool's
    // own two integers arrive as a generic member list over a span the decoder
    // kept verbatim -- and the span is const, while a decoder wants writable
    // bytes.
    struct McpJSONObject args = {0};
    mcp_decode_json_object((char *)req->params.arguments.p,
                           req->params.arguments.n, perm, scratch, &args);

    int64_t a = 0, b = 0;
    for (uint32_t i = 0; i < args.n; i++) {
        int64_t v = args.v[i].v->json_value_alt.integer;
        if (streq(args.v[i].k, "a")) a = v;
        if (streq(args.v[i].k, "b")) b = v;
    }

    char text[32];
    int  text_n = snprintf(text, sizeof text, "%lld", (long long)(a + b));

    struct McpContentBlock content = {
        .kind         = MCP_CONTENT_BLOCK_TEXT_CONTENT,
        .text_content = {.text = {text, (uint32_t)text_n}},
    };
    struct McpCallToolResultResponse res = {
        .id      = req->id,
        .jsonrpc = MCP_JSONRPC_N2_0,
    };
    // Nothing in the value says which branch of the result this is, so the tag
    // is set by hand -- and the tag's name does not fit beside a field.
    res.result.kind = MCP_CALL_TOOL_RESULT_RESPONSE_RESULT_CALL_TOOL_RESULT;
    res.result.call_tool_result = (struct McpCallToolResult){
        .resultType = STR("complete"),
        .content    = {&content, 1},
    };

    emit(mcp_encode_call_tool_result_response(&res, out, sizeof out));
}

// --- loop --------------------------------------------------------------------

int main(void)
{
    struct McpHeap heap = {0};

    while (fgets(line, sizeof line, stdin)) {
        size_t n = strcspn(line, "\r\n");
        if (!n) continue;
        line[n] = 0;

        // One decode does the dispatch: the union's branches differ by their
        // `method` const, so it comes back already in the right branch with
        // that method's params typed. Anything else on the line -- a
        // notification, a response -- matches no branch and fails the decode.
        struct McpArena         perm    = mcp_heap(&heap);
        struct McpArena         scratch = mcp_heap(&heap);
        struct McpClientRequest req     = {0};
        mcp_decode_client_request(line, n, &perm, &scratch, &req);

        switch (req.kind) {
        case MCP_CLIENT_REQUEST_DISCOVER_REQUEST:
            reply_discover(req.discover_request.id);
            break;
        case MCP_CLIENT_REQUEST_LIST_TOOLS_REQUEST:
            reply_tools(req.list_tools_request.id);
            break;
        case MCP_CLIENT_REQUEST_CALL_TOOL_REQUEST:
            reply_call(&req.call_tool_request, &perm, &scratch);
            break;
        default:
            fprintf(stderr, "server: request kind %d unimplemented\n",
                    (int)req.kind);
        }

        mcp_heap_free(&heap);
    }
}
