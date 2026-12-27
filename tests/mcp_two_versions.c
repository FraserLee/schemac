// Compile two MCP releases in one translation unit to catch symbol collisions.
#define SCHEMAC_DEFAULTS
#define MCP_IMPLEMENTATION
#include "mcp.h"

#define MCP20250618_IMPLEMENTATION
#include "mcp20250618.h"

#include <stdio.h>
#include <string.h>

#include "check.h"

static char buf[1 << 14];

int main(void)
{
    struct Arena data    = heap();
    struct Arena scratch = heap();

    static const char init[] =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":"
        "{\"protocolVersion\":\"2025-06-18\",\"capabilities\":{},"
        "\"clientInfo\":{\"name\":\"probe\",\"version\":\"1.0\"}}}";
    memcpy(buf, init, sizeof init);

    struct Mcp20250618InitializeRequest req = {0};
    mcp20250618_decode_initialize_request(buf, sizeof init - 1, &data, &scratch,
                                          &req);

    CHECK(strcmp(req.params.protocolVersion, "2025-06-18") == 0);
    CHECK(strcmp(req.params.clientInfo.name, "probe") == 0);

    struct Arena data2    = heap();
    struct Arena scratch2 = heap();

    static const char tool[] =
        "{\"name\":\"add\",\"inputSchema\":{\"type\":\"object\"}}";
    memcpy(buf, tool, sizeof tool);

    struct McpTool t = {0};
    mcp_decode_tool(buf, sizeof tool - 1, &data2, &scratch2, &t);
    CHECK(strcmp(t.name, "add") == 0);

    // An empty array is present, though it is all a heap arena has yet held.
    struct Arena fresh = heap();
    char empty[] = "{\"audience\":[]}";
    struct McpAnnotations ann = {0};
    mcp_decode_annotations(empty, sizeof empty - 1, &fresh, &scratch2, &ann);
    CHECK(mcp_encode_annotations(&ann, buf, sizeof buf) == sizeof empty - 1);
    heap_free(&fresh);

    heap_free(&data);
    heap_free(&scratch);
    heap_free(&data2);
    heap_free(&scratch2);
    return check_report();
}
