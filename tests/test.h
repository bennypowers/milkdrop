#pragma once

/* Minimal assert harness: no framework, just counted failures. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int test_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
            test_failures++;                                                 \
        }                                                                    \
    } while (0)

#define CHECK_STR_EQ(a, b)                                                   \
    do {                                                                     \
        const char *_a = (a);                                                \
        const char *_b = (b);                                                \
        if (!_a || !_b || strcmp(_a, _b) != 0) {                             \
            fprintf(stderr, "FAIL %s:%d: \"%s\" != \"%s\"\n", __FILE__,      \
                    __LINE__, _a ? _a : "(null)", _b ? _b : "(null)");       \
            test_failures++;                                                 \
        }                                                                    \
    } while (0)

#define RUN(fn)                                                              \
    do {                                                                     \
        int before = test_failures;                                          \
        fn();                                                                \
        printf("%-40s %s\n", #fn, test_failures == before ? "ok" : "FAILED"); \
    } while (0)

#define TEST_MAIN_RETURN                                                     \
    if (test_failures) {                                                     \
        fprintf(stderr, "%d assertion(s) failed\n", test_failures);          \
        return 1;                                                            \
    }                                                                        \
    return 0;
