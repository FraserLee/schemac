// The default output layout: Elm style, separators leading the line, members
// lined up under the container that opened them.
#define MCP_IMPLEMENTATION
#include "mcp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks = 0, failures = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        checks++;                                                              \
        if (!(cond)) {                                                         \
            failures++;                                                        \
            fprintf(stderr, "\n  %s:%d: CHECK(%s)", __FILE__, __LINE__, #cond);\
        }                                                                      \
    } while (0)

void mcp_fail(const char *at, McpErr err)
{
    (void)at;
    fprintf(stderr, "\n  unexpected failure, err=%d", (int)err);
    abort();
}

static char perm_mem[1 << 20], scratch_mem[1 << 20];
static char buf[4096], out[4096];

int main(void)
{
    const char *msg =
        "{\"name\":\"t\",\"title\":\"T\",\"inputSchema\":{\"type\":\"object\"}}";
    size_t len = strlen(msg);
    memcpy(buf, msg, len + 1);

    McpArena perm    = mcp_arena(perm_mem, sizeof perm_mem);
    McpArena scratch = mcp_arena(scratch_mem, sizeof scratch_mem);
    McpTool  tool    = {0};
    mcp_decode_tool(buf, len, &perm, &scratch, &tool);

    size_t need = mcp_encode_tool(&tool, out, sizeof out);
    out[need] = 0;

    // Members line up under the container that opened them, and the
    // separator leads the line, as Elm lays out a record.
    const char *want =
        "{ \"inputSchema\": { \"type\": \"object\"\n"
        "                 }\n"
        ", \"name\": \"t\"\n"
        ", \"title\": \"T\"\n"
        "}";
    CHECK(strcmp(out, want) == 0);
    if (strcmp(out, want) != 0) fprintf(stderr, "\n--- got ---\n%s\n", out);

    // Measuring reports the same length as writing.
    CHECK(mcp_encode_tool(&tool, NULL, 0) == need);

    if (failures) {
        fprintf(stderr, "\n%d/%d checks failed\n", failures, checks);
        return 1;
    }
    printf("%d checks passed\n", checks);
    return 0;
}
