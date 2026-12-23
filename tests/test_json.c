// Exercises the generator's own JSON reader, with emphasis on the in-place
// unescape -- the one place where a silent overrun would look like success.
#include "json.h"

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int checks = 0, failures = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        checks++;                                                              \
        if (!(cond)) {                                                         \
            failures++;                                                        \
            fprintf(stderr, "\n  %s:%d: CHECK(%s)", __FILE__, __LINE__, #cond);\
        }                                                                      \
    } while (0)

static Json *parse(Arena *a, char *mutable_text)
{
    return json_parse(a, (Str){mutable_text, (ptrdiff_t)strlen(mutable_text)},
                      "<test>");
}

// json_parse dies on malformed input, so rejection is observed from a child.
static bool rejects(const char *text)
{
    fflush(nullptr);
    pid_t pid = fork();
    if (pid == 0) {
        int devnull = open("/dev/null", O_WRONLY);
        dup2(devnull, 2);
        Arena a   = arena_new(1 << 20);
        char *buf = New(&a, char, (ptrdiff_t)strlen(text) + 1);
        memcpy(buf, text, strlen(text));
        parse(&a, buf);
        _exit(0);                       // parsed, so the input was accepted
    }
    int status = 0;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) && WEXITSTATUS(status) == 1;
}

// --- cases ---

static void test_scalars(Arena *a)
{
    char t1[] = "true";
    char nul[] = "null";
    char num[] = "-12";
    char flt[] = "1.5e3";

    CHECK(parse(a, t1)->kind == JSON_BOOL);
    CHECK(parse(a, t1)->boolean == true);
    CHECK(parse(a, nul)->kind == JSON_NULL);

    Json *n = parse(a, num);
    CHECK(n->kind == JSON_NUM && n->is_int && n->num.i == -12);

    Json *f = parse(a, flt);
    CHECK(f->kind == JSON_NUM && !f->is_int && f->num.f == 1500.0);
}

static void test_structure(Arena *a)
{
    char doc[] = "{\"a\":[1,2,{\"b\":null}],\"c\":{}, \"d\":[]}";
    Json *v = parse(a, doc);

    CHECK(v->kind == JSON_OBJ && v->obj.n == 3);
    CHECK(str_eq(v->obj.k[0], S("a")));

    Json *arr = json_get(v, S("a"));
    CHECK(arr && arr->kind == JSON_ARR && arr->arr.n == 3);
    CHECK(arr->arr.v[0].num.i == 1);
    CHECK(json_get(&arr->arr.v[2], S("b"))->kind == JSON_NULL);

    CHECK(json_get(v, S("c"))->obj.n == 0);
    CHECK(json_get(v, S("d"))->arr.n == 0);
    CHECK(json_get(v, S("missing")) == nullptr);
    CHECK(json_has(v, S("c")) && !json_has(v, S("nope")));
}

static void test_unescape(Arena *a)
{
    // Every escape shrinks, so the decoded body always fits before the closing
    // quote, and the NUL always has somewhere to go.
    struct { char text[64]; const char *want; ptrdiff_t want_n; } cases[] = {
        {"\"plain\"",                "plain",            5},
        {"\"a\\nb\"",                "a\nb",             3},
        {"\"\\\"\\\\\\/\"",          "\"\\/",            3},
        {"\"\\b\\f\\r\\t\"",         "\b\f\r\t",         4},
        {"\"\\u0041\"",              "A",                1},
        {"\"\\u00e9\"",              "\xc3\xa9",         2},
        {"\"\\u20ac\"",              "\xe2\x82\xac",     3},
        {"\"\\ud83d\\ude00\"",       "\xf0\x9f\x98\x80", 4},
        {"\"pre\\u0041post\"",       "preApost",         8},
        {"\"\"",                     "",                 0},
    };

    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        char *buf = New(a, char, 64);
        memcpy(buf, cases[i].text, 64);
        ptrdiff_t original = (ptrdiff_t)strlen(buf);

        Json *v = parse(a, buf);
        CHECK(v->kind == JSON_STR);
        CHECK(v->str.n == cases[i].want_n);
        CHECK(memcmp(v->str.p, cases[i].want, (size_t)cases[i].want_n) == 0);
        CHECK(v->str.p[v->str.n] == 0);             // NUL-terminated in place
        CHECK(v->str.n <= original - 2);            // never grew
        CHECK(v->str.p >= buf && v->str.p + v->str.n < buf + original);
    }
}

static void test_canonical(Arena *a)
{
    char doc[] = "{ \"b\" : 1 , \"a\" : [ true , \"x\" ] }";
    Str  c     = json_canonical(a, parse(a, doc));
    // Key order preserved, whitespace gone.
    CHECK(str_eq(c, S("{\"b\":1,\"a\":[true,\"x\"]}")));
}

static void test_rejects(void)
{
    const char *bad[] = {
        "{\"a\":1,}",                   // trailing comma in object
        "[1,2,]",                       // trailing comma in array
        "[1,,2]",                       // hole
        "01",                           // leading zero
        "-",                            // bare sign
        "1.",                           // no digit after point
        ".5",                           // no integer part
        "1e",                           // empty exponent
        "\"unterminated",
        "\"\\q\"",                      // unknown escape
        "\"\\u00\"",                    // truncated \u
        "\"\\ud83d\"",                  // high surrogate alone
        "\"\\udc00\"",                  // low surrogate alone
        "\"raw\ncontrol\"",             // unescaped control character
        "\"\xc3\x28\"",                 // invalid UTF-8 continuation
        "\"\xc0\x80\"",                 // overlong encoding
        "\"\xed\xa0\x80\"",             // UTF-8 encoded surrogate
        "{\"a\":1,\"a\":2}",            // duplicate key
        "{\"a\" 1}",                    // missing colon
        "[1] [2]",                      // trailing content
        "",                             // empty input
        "tru",                          // truncated literal
        "{",                            // truncated object
    };

    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        checks++;
        if (!rejects(bad[i])) {
            failures++;
            fprintf(stderr, "\n  accepted invalid input: %s", bad[i]);
        }
    }

    // Depth limit, without recursing the harness itself to death.
    char deep[1400] = {0};
    for (int i = 0; i < 600; i++) deep[i] = '[';
    for (int i = 0; i < 600; i++) deep[600 + i] = ']';
    CHECK(rejects(deep));
}

static void test_accepts_deep_enough(Arena *a)
{
    // 400 levels is under the limit and must still parse.
    char *deep = New(a, char, 1024);
    for (int i = 0; i < 400; i++) deep[i] = '[';
    deep[400] = '1';
    for (int i = 0; i < 400; i++) deep[401 + i] = ']';
    Json *v = parse(a, deep);
    for (int i = 0; i < 400; i++) { CHECK(v->kind == JSON_ARR); v = &v->arr.v[0]; }
    CHECK(v->kind == JSON_NUM && v->num.i == 1);
}

int main(void)
{
    Arena a = arena_new(1 << 22);

    test_scalars(&a);
    test_structure(&a);
    test_unescape(&a);
    test_canonical(&a);
    test_accepts_deep_enough(&a);
    test_rejects();

    if (failures) {
        fprintf(stderr, "\n%d/%d checks failed\n", failures, checks);
        return 1;
    }
    printf("%d checks passed\n", checks);
    return 0;
}
