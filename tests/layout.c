// Elm layout aligns members with the opening delimiter and uses leading separators.
#define MCP_IMPLEMENTATION
#define KEYS_IMPLEMENTATION
#define SCHEMAC_DEFAULTS
#include "keys.h"
#include "mcp.h"

#include <stdio.h>
#include <string.h>

#include "check.h"

static char perm_mem[1 << 20], scratch_mem[1 << 20];
static char buf[4096], out[4096];

static void check_layout(size_t need, const char *want)
{
    out[need] = 0;
    CHECK(strcmp(out, want) == 0);
    if (strcmp(out, want) != 0) fprintf(stderr, "\n--- got ---\n%s\n", out);
}

int main(void)
{
    const char *msg =
        "{\"name\":\"t\",\"title\":\"T\",\"inputSchema\":{\"type\":\"object\"}}";
    size_t len = strlen(msg);
    memcpy(buf, msg, len + 1);

    struct Arena perm    = arena(perm_mem, sizeof perm_mem);
    struct Arena scratch = arena(scratch_mem, sizeof scratch_mem);
    struct McpTool  tool    = {0};
    mcp_decode_tool(buf, len, &perm, &scratch, &tool);

    size_t need = mcp_encode_tool(&tool, out, sizeof out);
    check_layout(need, "{ \"inputSchema\": { \"type\": \"object\"\n"
                       "                 }\n"
                       ", \"name\": \"t\"\n"
                       ", \"title\": \"T\"\n"
                       "}");
    CHECK(mcp_encode_tool(&tool, NULL, 0) == need);

    struct KeysBag bag = {0};
    check_layout(keys_encode_bag(&bag, out, sizeof out), "{ }");

    len = (size_t)snprintf(buf, sizeof buf, "{\"a\":\"x\",\"y\":\"z\",\"bb\":2}");
    keys_decode_bag(buf, len, &perm, &scratch, &bag);
    check_layout(keys_encode_bag(&bag, out, sizeof out),
                 "{ \"a\": \"x\"\n, \"bb\": 2\n, \"y\": \"z\"\n}");

    return check_report();
}
