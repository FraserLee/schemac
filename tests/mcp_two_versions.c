// Two releases of one spec in a single translation unit. Every definition is
// declared by both -- Tool, CallToolResult, Implementation -- so this is the
// collision a user actually hits, and it is the older header that can read the
// first two messages of a session: the current draft replaced `initialize`
// with `server/discover` and dropped `notifications/initialized` entirely.
#define MCP_IMPLEMENTATION
#define MCP_DEFAULTS
#include "mcp.h"

#define MCP6_IMPLEMENTATION
#define MCP6_DEFAULTS
#include "mcp6.h"

#include <stdio.h>
#include <string.h>

#include "check.h"

static char buf[1 << 14];

int main(void)
{
    struct Mcp6Heap  heap = {0};
    struct Mcp6Arena perm    = mcp6_heap(&heap);
    struct Mcp6Arena scratch = mcp6_heap(&heap);

    static const char init[] =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":"
        "{\"protocolVersion\":\"2025-06-18\",\"capabilities\":{},"
        "\"clientInfo\":{\"name\":\"probe\",\"version\":\"1.0\"}}}";
    memcpy(buf, init, sizeof init);

    struct Mcp6InitializeRequest req = {0};
    mcp6_decode_initialize_request(buf, sizeof init - 1, &perm, &scratch, &req);

    CHECK(strcmp(req.params.protocolVersion, "2025-06-18") == 0);
    CHECK(strcmp(req.params.clientInfo.name, "probe") == 0);

    // The current draft is still linked in and still works; the point of the
    // pair is that neither header's symbols or macros reach the other.
    struct McpHeap  heap2 = {0};
    struct McpArena perm2    = mcp_heap(&heap2);
    struct McpArena scratch2 = mcp_heap(&heap2);

    static const char tool[] =
        "{\"name\":\"add\",\"inputSchema\":{\"type\":\"object\"}}";
    memcpy(buf, tool, sizeof tool);

    struct McpTool t = {0};
    mcp_decode_tool(buf, sizeof tool - 1, &perm2, &scratch2, &t);
    CHECK(strcmp(t.name, "add") == 0);

    mcp6_heap_free(&heap);
    mcp_heap_free(&heap2);
    return check_report();
}
