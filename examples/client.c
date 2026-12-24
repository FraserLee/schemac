// A minimal MCP client: discovers a server, lists its tools, calls one.
//
//   cc -std=c23 -Wall -Wextra -Wpedantic -Ibuild -o build/ex_client examples/client.c
//
// Requests go to stdout, replies come back on stdin, so pair it with
// examples/server.c over a pipe and a fifo for the way back:
//
//   mkfifo back && ./build/ex_client < back | ./build/ex_server > back

#define MCP_IMPLEMENTATION
#define MCP_DEFAULTS
#include "mcp.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static char line[1 << 16];
static char out[1 << 16];

static void send(size_t n)
{
    assert(n < sizeof out);
    out[n] = '\n';
    fwrite(out, 1, n + 1, stdout);
    fflush(stdout);
}

// Values decoded from a line point into it, so each reply has to be read
// before the next one lands on top of it.
static size_t receive(void)
{
    assert(fgets(line, sizeof line, stdin));
    size_t n = strcspn(line, "\r\n");
    line[n] = 0;
    return n;
}

// --- requests ----------------------------------------------------------------

// This version of the protocol negotiates per request rather than once at
// initialization, so every request repeats the version and who is asking. The
// encoder says so by name if it is left out:
//
//   mcp: cannot encode RequestMetaObject.io.modelcontextprotocol/protocolVersion
//
static const struct McpRequestMetaObject meta = {
    .io_modelcontextprotocol_protocolVersion = "2025-11-25",
    .has.io_modelcontextprotocol_clientInfo  = true,
    .io_modelcontextprotocol_clientInfo      = {.name    = "ex_client",
                                                .version = "1.0.0"},
};

static void ask_discover(void)
{
    struct McpDiscoverRequest req = {
        .id      = {.kind = MCP_REQUEST_ID_INTEGER, .integer = 1},
        .jsonrpc = MCP_JSONRPC_N2_0,
        .method  = MCP_DISCOVER_REQUEST_METHOD_SERVER_DISCOVER,
        .params  = {._meta = meta},
    };
    send(mcp_encode_discover_request(&req, out, sizeof out));
}

static void ask_tools(void)
{
    struct McpListToolsRequest req = {
        .id      = {.kind = MCP_REQUEST_ID_INTEGER, .integer = 2},
        .jsonrpc = MCP_JSONRPC_N2_0,
        .method  = MCP_LIST_TOOLS_REQUEST_METHOD_TOOLS_LIST,
        .params  = {._meta = meta},
    };
    send(mcp_encode_list_tools_request(&req, out, sizeof out));
}

static void ask_add(int64_t a, int64_t b)
{
    // The tool's arguments are a free-form object in the schema, so there is no
    // struct to fill: the only way in is to write the JSON.
    char args[64];
    int  args_n = snprintf(args, sizeof args, "{\"a\":%lld,\"b\":%lld}",
                           (long long)a, (long long)b);

    struct McpCallToolRequest req = {
        .id      = {.kind = MCP_REQUEST_ID_INTEGER, .integer = 3},
        .jsonrpc = MCP_JSONRPC_N2_0,
        .method  = MCP_CALL_TOOL_REQUEST_METHOD_TOOLS_CALL,
        .params  = {._meta     = meta,
                    .name      = "add",
                    .arguments = {args, (uint32_t)args_n}},
    };

    send(mcp_encode_call_tool_request(&req, out, sizeof out));
}

// --- session -----------------------------------------------------------------

int main(void)
{
    struct McpHeap  heap    = {0};
    struct McpArena perm    = mcp_heap(&heap);
    struct McpArena scratch = mcp_heap(&heap);

    // All three go out before the first reply is read: the server answers in
    // order, and nothing here depends on an earlier answer.
    ask_discover();
    ask_tools();
    ask_add(2, 40);

    size_t n = receive();

    struct McpDiscoverResultResponse discover = {0};
    mcp_decode_discover_result_response(line, n, &perm, &scratch, &discover);

    // stdout is the transport, so what a human reads goes to stderr. A string
    // is an ordinary C string, so %s takes it; a raw span is not a string and
    // needs its length.
    fprintf(stderr, "server speaks %s, offers tools: %s\n",
            discover.result.supportedVersions.v[0],
            discover.result.capabilities.has.tools ? "yes" : "no");

    n = receive();
    struct McpListToolsResultResponse tools = {0};
    mcp_decode_list_tools_result_response(line, n, &perm, &scratch, &tools);

    for (uint32_t i = 0; i < tools.result.tools.n; i++) {
        const struct McpTool *t = &tools.result.tools.v[i];
        fprintf(stderr, "tool %s -- %s\n  schema %.*s\n", t->name,
                t->description ? t->description : "(none)",
                (int)t->inputSchema.raw.n, t->inputSchema.raw.p);
    }

    n = receive();
    struct McpCallToolResultResponse called = {0};
    mcp_decode_call_tool_result_response(line, n, &perm, &scratch, &called);
    assert(called.result.kind
           == MCP_CALL_TOOL_RESULT_RESPONSE_RESULT_CALL_TOOL_RESULT);

    const struct McpCallToolResult *result = &called.result.call_tool_result;
    fprintf(stderr, "add(2, 40) -> %s%s\n",
            result->content.v[0].text_content.text,
            result->isError ? " (error)" : "");

    mcp_heap_free(&heap);
}
