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

    // A tagged union. The tag enum nests in its struct, so C++ scopes the
    // enumerators to it and the header lifts them back out -- with `using
    // enum` at C++20, and one constant apiece below that. Both standards,
    // because the generated decoder writes these names bare too, so getting
    // this wrong stops the implementation compiling, not just the caller.
    char id[] = "42";
    McpRequestId rid = {};
    mcp_decode_request_id(id, sizeof id - 1, &perm, &scratch, &rid);
    CHECK(rid.integer == 42);
    CHECK(rid.kind == MCP_REQUEST_ID_INTEGER);

    // The enum's own name, which both standards take away and the alias gives
    // back. `enum McpRequestIdKind` is what C would write and is gone for good:
    // C++ will not let an elaborated specifier name an alias.
    McpRequestIdKind kind = rid.kind;
    CHECK(kind == rid.kind);

    mcp_heap_free(&perm_heap);
    mcp_heap_free(&scratch_heap);
    return check_report();
}
