// Shared by every test: a counted check, and the one-line result the Makefile
// prints after the binary's name.
#ifndef SCHEMAC_TEST_CHECK_H
#define SCHEMAC_TEST_CHECK_H

#include <stdio.h>

static int checks = 0, failures = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        checks++;                                                              \
        if (!(cond)) {                                                         \
            failures++;                                                        \
            fprintf(stderr, "\n  %s:%d: CHECK(%s)", __FILE__, __LINE__, #cond);\
        }                                                                      \
    } while (0)

[[maybe_unused]] static int check_report(void)
{
    if (failures) {
        fprintf(stderr, "\n%d/%d checks failed\n", failures, checks);
        return 1;
    }
    printf("%d checks passed\n", checks);
    return 0;
}

#endif
