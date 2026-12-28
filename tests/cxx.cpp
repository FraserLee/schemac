// Compile two implementations as C++17 and C++20. Exercise arrays, maps and
// union tags, including the different nested-enum scoping rules.
#define MCP_IMPLEMENTATION
#define SCHEMAC_DEFAULTS
#include "mcp.h"
#define GEN_IMPLEMENTATION
#include "gen.h"
#define MONSTER_IMPLEMENTATION
#include "../examples/monster.h"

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

    Arena data    = heap();
    Arena scratch = heap();

    McpTool tool = {};
    mcp_decode_tool(buf, len, &data, &scratch, &tool);
    CHECK(strcmp(tool.name, "t") == 0);
    CHECK(strcmp(tool.title, "T") == 0);

    size_t need = mcp_encode_tool(out, sizeof out, &tool);
    McpTool again = {};
    mcp_decode_tool(out, need, &data, &scratch, &again);
    CHECK(strcmp(again.name, tool.name) == 0);

    // C++20 exports tags with using enum. C++17 uses individual constants.
    char id[] = "42";
    McpRequestId rid = {};
    mcp_decode_request_id(id, sizeof id - 1, &data, &scratch, &rid);
    CHECK(rid.integer == 42);
    CHECK(rid.kind == MCP_REQUEST_ID_INTEGER);

    McpRequestIdKind kind = rid.kind;
    CHECK(kind == rid.kind);

    // Storage in place.
    char entity[] = "{\"name\":\"n\",\"position\":[1,2,3],\"path\":[[4,5]]}";
    GenEntity en = {};
    gen_decode_entity(entity, sizeof entity - 1, &data, &scratch, &en);
    CHECK(strcmp(en.name, "n") == 0 && en.position[2] == 3 && en.path.v[0][1] == 5);

    // Nothing to allocate, so no arenas, even to read names spelled with escapes.
    char king[] = "{\"n\\u0061me\":\"King\",\"health\":5,\"position\":[1,2,3],"
                  "\"species\":{\"weapon\":\"bow\",\"kind\":\"\\u0073keleton\"}}";
    Monster monster = {};
    decode_Monster(king, sizeof king - 1, &monster);
    CHECK(strcmp(monster.name, "King") == 0 && monster.position[1] == 2);
    CHECK(monster.species.skeleton.weapon == SKELETON_WEAPON_BOW);

    heap_free(&data);
    heap_free(&scratch);
    return check_report();
}
