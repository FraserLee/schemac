// Two generated headers, both implemented here, beside names of our own that
// they must not have taken. The Makefile also checks with nm that nothing but
// the entry points and the failure hooks reached the link.
#define MCP_IMPLEMENTATION
#define EX_IMPLEMENTATION
#include "ex.h"
#include "mcp.h"

#include <stdio.h>
#include <string.h>

void mcp_fail(const char *at, enum McpErr err) { (void)at; (void)err; }
void ex_fail(const char *at, enum ExErr err)   { (void)at; (void)err; }
void mcp_enc_fail(const char *w, enum McpErr err) { (void)w; (void)err; }
void ex_enc_fail(const char *w, enum ExErr err)   { (void)w; (void)err; }

// Names a caller might plausibly have.
static int  hex4(int x)       { return x; }
static void scan_ws(void)     { }
static int  skip_string(void) { return 0; }
typedef struct { int x; } Count;
typedef struct { int x; } Arena;
typedef struct { int x; } Str;

int main(void)
{
    char msg[] = "{\"name\":\"t\",\"inputSchema\":{\"type\":\"object\"}}";
    static char perm_mem[1 << 18], scratch_mem[1 << 18];

    struct McpArena perm    = mcp_arena(perm_mem, sizeof perm_mem);
    struct McpArena scratch = mcp_arena(scratch_mem, sizeof scratch_mem);
    struct McpTool  tool    = {0};
    mcp_decode_tool(msg, sizeof msg - 1, &perm, &scratch, &tool);

    Count c = {hex4(1)};
    Arena a = {0};
    Str   s = {0};
    scan_ws();

    if (!tool.title && c.x == 1 && a.x == 0 && s.x == 0 &&
        skip_string() == 0) {
        printf("1 checks passed\n");
        return 0;
    }
    fprintf(stderr, "two headers did not coexist\n");
    return 1;
}
