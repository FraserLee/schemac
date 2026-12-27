// Compile two implementations as C++17 and C++20. Exercise arrays, maps and
// union tags, including the different nested-enum scoping rules.
#include "in.h" // declares struct Str, which the next header's runtime uses
#define MCP_IMPLEMENTATION
#define SCHEMAC_DEFAULTS
#include "mcp.h"
#define IN_IMPLEMENTATION
#include "in.h"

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

    // Storage in place, and a span.
    char held[] = "{\"text\":\"a\\u0000\",\"body\":{\"x\":1}}";
    InHeld h = {};
    in_decode_held(held, sizeof held - 1, &perm, &scratch, &h);
    CHECK(h.text.n == 2 && h.body.n == 7);
    char entity[] = "{\"name\":\"n\",\"position\":[1,2,3],\"path\":[[4,5]]}";
    InEntity en = {};
    in_decode_entity(entity, sizeof entity - 1, &perm, &scratch, &en);
    CHECK(strcmp(en.name, "n") == 0 && en.position[2] == 3 && en.path.v[0][1] == 5);

    heap_free(&perm);
    heap_free(&scratch);
    return check_report();
}
