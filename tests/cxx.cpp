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

    Arena perm    = heap();
    Arena scratch = heap();

    McpTool tool = {};
    mcp_decode_tool(buf, len, &perm, &scratch, &tool);
    CHECK(strcmp(tool.name, "t") == 0);
    CHECK(strcmp(tool.title, "T") == 0);

    size_t need = mcp_encode_tool(&tool, out, sizeof out);
    McpTool again = {};
    mcp_decode_tool(out, need, &perm, &scratch, &again);
    CHECK(strcmp(again.name, tool.name) == 0);

    // C++20 exports tags with using enum. C++17 uses individual constants.
    char id[] = "42";
    McpRequestId rid = {};
    mcp_decode_request_id(id, sizeof id - 1, &perm, &scratch, &rid);
    CHECK(rid.integer == 42);
    CHECK(rid.kind == MCP_REQUEST_ID_INTEGER);

    McpRequestIdKind kind = rid.kind;
    CHECK(kind == rid.kind);

    heap_free(&perm);
    heap_free(&scratch);
    return check_report();
}
