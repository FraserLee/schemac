// Compile the MCP implementation as C++17 and C++20. Exercise arrays, maps
// and union tags, including the different nested-enum scoping rules.
#define MCP_IMPLEMENTATION
#define SCHEMAC_DEFAULTS
#include "mcp.h"

#include <cstdio>
#include <cstring>

#include "check.h"

static char buf[4096], out[4096];

int main()
{
    const char *msg = "{\"name\":\"t\",\"title\":\"T\","
                      "\"inputSchema\":{\"type\":\"object\"}}";
    size_t len = strlen(msg);
    memcpy(buf, msg, len + 1);

    McpArena perm    = mcp_heap();
    McpArena scratch = mcp_heap();

    McpTool tool = {};
    mcp_decode_tool(buf, len, &perm, &scratch, &tool);
    CHECK(strcmp(tool.name, "t") == 0);
    CHECK(strcmp(tool.title, "T") == 0);

    // Compare decoded values independently of output formatting.
    size_t need = mcp_encode_tool(&tool, out, sizeof out);
    McpTool again = {};
    mcp_decode_tool(out, need, &perm, &scratch, &again);
    CHECK(strcmp(again.name, tool.name) == 0);

    // Nested tag enumerators are exported with using enum in C++20
    // and individual constants in C++17.
    char id[] = "42";
    McpRequestId rid = {};
    mcp_decode_request_id(id, sizeof id - 1, &perm, &scratch, &rid);
    CHECK(rid.integer == 42);
    CHECK(rid.kind == MCP_REQUEST_ID_INTEGER);

    // The enum type alias works in both standards; C++ disallows enum before it.
    McpRequestIdKind kind = rid.kind;
    CHECK(kind == rid.kind);

    mcp_heap_free(&perm);
    mcp_heap_free(&scratch);
    return check_report();
}
