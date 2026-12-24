// Overrule the ranking of a response's branches using the pending request.
// Declare the callback before the header; define it after the branch constants.
// This union is decoded on its own, with no object around it, so there is no
// sibling to read and the decision comes from the caller's own state.
int choose_server_result(const char *span, unsigned n);
#define MCP_CHOOSE_SERVER_RESULT(span, d) choose_server_result((span).p, (span).n)

#define MCP_IMPLEMENTATION
#include "mcp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void schemac_mcp_fail_hook(const char *a, enum McpErr e)
{ (void)a; fprintf(stderr, "fail %d\n", (int)e); abort(); }

void schemac_mcp_enc_fail_hook(const char *what, enum McpErr e)
{ fprintf(stderr, "cannot encode %s, %d\n", what, (int)e); abort(); }

static int pending_was_call_tool = 1;

int choose_server_result(const char *span, unsigned n)
{
    (void)span;
    (void)n;
    return pending_was_call_tool ? MCP_SERVER_RESULT_CALL_TOOL_RESULT
                                 : MCP_SERVER_RESULT_RESULT;
}

static char pm[1 << 20], sm[1 << 20], b[1024];
#include "check.h"

static struct McpServerResult decode(const char *msg)
{
    size_t n = strlen(msg);
    memcpy(b, msg, n + 1);
    struct McpArena p = mcp_arena(pm, sizeof pm), s = mcp_arena(sm, sizeof sm);
    struct McpServerResult r = {0};
    mcp_decode_server_result(b, n, &p, &s, &r);
    return r;
}

int main(void)
{
    // ServerResult is ambiguous: its base branch accepts all sibling values.
    {
        pending_was_call_tool = 1;
        struct McpServerResult r =
            decode("{\"resultType\":\"complete\",\"content\":"
                                   "[{\"type\":\"text\",\"text\":\"hi\"}]}");
        CHECK(r.kind == MCP_SERVER_RESULT_CALL_TOOL_RESULT);
        CHECK(r.call_tool_result.content.n == 1);
        CHECK(strcmp(r.call_tool_result.content.v[0].text_content.text,
                     "hi") == 0);
    }

    // The same bytes, a different pending request, a different branch.
    {
        pending_was_call_tool = 0;
        struct McpServerResult r =
            decode("{\"resultType\":\"complete\",\"content\":"
                                   "[{\"type\":\"text\",\"text\":\"hi\"}]}");
        CHECK(r.kind == MCP_SERVER_RESULT_RESULT);
    }

    return check_report();
}
