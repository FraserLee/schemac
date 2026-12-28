// Check two generated implementations for symbol collisions.
#define MCP_IMPLEMENTATION
#define GEN_IMPLEMENTATION
#include "gen.h"
#include "mcp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void schemac_mcp_fail_hook(const char *at, enum McpErr err)    { (void)at; (void)err; abort(); }
void schemac_gen_fail_hook(const char *at, enum GenErr err)      { (void)at; (void)err; abort(); }
void schemac_mcp_enc_fail_hook(const char *w, enum McpErr err) { (void)w; (void)err; abort(); }
void schemac_gen_enc_fail_hook(const char *w, enum GenErr err)   { (void)w; (void)err; abort(); }

static int  hex4(int x)       { return x; }
static void scan_ws(void)     { }
static int  skip_string(void) { return 0; }
typedef struct { int x; } Count;
typedef struct { int x; } Arena;
struct Str { int x; };

int main(void)
{
    char msg[] = "{\"name\":\"t\",\"inputSchema\":{\"type\":\"object\"}}";
    static char data_mem[1 << 18], scratch_mem[1 << 18];

    struct Arena   data    = arena(data_mem, sizeof data_mem);
    struct Arena   scratch = arena(scratch_mem, sizeof scratch_mem);
    struct McpTool tool    = {0};
    mcp_decode_tool(msg, sizeof msg - 1, &data, &scratch, &tool);

    Count c = {hex4(1)};
    Arena a = {0};
    struct Str s = {0};
    scan_ws();

    if (!tool.title && c.x == 1 && a.x == 0 && s.x == 0 &&
        skip_string() == 0) {
        printf("1 checks passed\n");
        return 0;
    }
    fprintf(stderr, "two headers did not coexist\n");
    return 1;
}
