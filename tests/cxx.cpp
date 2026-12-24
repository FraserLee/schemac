// A generated header implemented in a C++ translation unit. The headers wrap
// themselves in extern "C" and are meant to be usable from C++, but every
// other test compiles as C23, so nothing would notice that breaking.
//
// mcp.h rather than a gallery header, because the constructs that break under
// C++ are the ones a small schema does not reach: arrays and maps, which size
// their elements with typeof, and an undecidable union, whose decoder casts a
// literal to the tag enum. Built at C++17 and C++20 both, because the two
// disagree about enums nested in a struct.
#define MCP_IMPLEMENTATION
#define MCP_DEFAULTS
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

    McpHeap  perm_heap = {}, scratch_heap = {};
    McpArena perm      = mcp_heap(&perm_heap);
    McpArena scratch   = mcp_heap(&scratch_heap);

    McpTool tool = {};
    mcp_decode_tool(buf, len, &perm, &scratch, &tool);
    CHECK(strcmp(tool.name, "t") == 0);
    CHECK(strcmp(tool.title, "T") == 0);

    // Round-tripped rather than compared to a literal: what the encoder writes
    // is the layout's business, not this test's.
    size_t need = mcp_encode_tool(&tool, out, sizeof out);
    McpTool again = {};
    mcp_decode_tool(out, need, &perm, &scratch, &again);
    CHECK(strcmp(again.name, tool.name) == 0);

    // A tagged union: the enumerator has to be nameable from C++ and name the
    // value the decoder wrote, and the enum's own name has to work on its own
    // rather than only through the member.
    char id[] = "42";
    McpRequestId rid = {};
    mcp_decode_request_id(id, sizeof id - 1, &perm, &scratch, &rid);
    CHECK(rid.kind == MCP_REQUEST_ID_INTEGER);
    CHECK(rid.integer == 42);
    McpRequestIdKind kind = rid.kind;
    CHECK(kind == MCP_REQUEST_ID_INTEGER);

    mcp_heap_free(&perm_heap);
    mcp_heap_free(&scratch_heap);
    return check_report();
}
