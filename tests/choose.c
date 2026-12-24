// Resolving an ambiguous union while it is read, from context the document
// does not carry: here, which request this response answers.
//
// The macro is defined before the header, so it names a function declared
// here and defined below, where the branch constants are in scope.
int choose_server_result(const char *span, unsigned n);
#define MCP_CHOOSE_SERVER_RESULT(span) choose_server_result((span).p, (span).n)

#define MCP_IMPLEMENTATION
#include "mcp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void mcp_fail(const char *a, McpErr e) { (void)a; fprintf(stderr,"fail %d\n",(int)e); abort(); }

static int pending_was_call_tool = 1;

int choose_server_result(const char *span, unsigned n)
{
    (void)span;
    (void)n;
    return pending_was_call_tool ? MCP_SERVER_RESULT_CALL_TOOL_RESULT
                                 : MCP_SERVER_RESULT_RESULT;
}

static char pm[1 << 20], sm[1 << 20], b[1024];
static int  checks = 0, failures = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        checks++;                                                              \
        if (!(cond)) {                                                         \
            failures++;                                                        \
            fprintf(stderr, "\n  %s:%d: CHECK(%s)", __FILE__, __LINE__, #cond);\
        }                                                                      \
    } while (0)

static McpServerResult decode(const char *msg)
{
    size_t n = strlen(msg);
    memcpy(b, msg, n + 1);
    McpArena p = mcp_arena(pm, sizeof pm), s = mcp_arena(sm, sizeof sm);
    McpServerResult r = {0};
    mcp_decode_server_result(b, n, &p, &s, &r);
    return r;
}

int main(void)
{
    // ServerResult is one of the unions nothing in the document separates: its
    // base branch accepts anything its siblings do.
    {
        pending_was_call_tool = 1;
        McpServerResult r = decode("{\"resultType\":\"complete\",\"content\":"
                                   "[{\"type\":\"text\",\"text\":\"hi\"}]}");
        CHECK(r.kind == MCP_SERVER_RESULT_CALL_TOOL_RESULT);
        CHECK(r.call_tool_result.content.n == 1);
        CHECK(strcmp(r.call_tool_result.content.v[0].text_content.text.p, "hi") == 0);
    }

    // The same bytes, a different pending request, a different branch.
    {
        pending_was_call_tool = 0;
        McpServerResult r = decode("{\"resultType\":\"complete\",\"content\":"
                                   "[{\"type\":\"text\",\"text\":\"hi\"}]}");
        CHECK(r.kind == MCP_SERVER_RESULT_RESULT);
    }

    if (failures) {
        fprintf(stderr, "\n%d/%d checks failed\n", failures, checks);
        return 1;
    }
    printf("%d checks passed\n", checks);
    return 0;
}
