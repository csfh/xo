/*
 * tests/test.h - Minimal test harness shared by the test programs.
 *
 * Each test file is its own program. CHECK() records a failure and keeps
 * going, so one run reports every broken expectation. RUN() runs one test
 * function and prints ok/FAIL; main() should return non-zero when
 * test_failures is non-zero.
 */

#ifndef XO_TESTS_TEST_H
#define XO_TESTS_TEST_H

#include <stdio.h>

/* Test-only allocation failure hook defined in src/base/arena.c under -DXO_TEST. */
void arena_test_fail_after(int count);

static int test_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, \
                    #cond);                                                  \
            test_failures++;                                                 \
        }                                                                    \
    } while (0)

/* Like CHECK(), but returns from the current test function on failure. */
#define REQUIRE(cond)                                                        \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "%s:%d: requirement failed: %s\n", __FILE__,     \
                    __LINE__, #cond);                                        \
            test_failures++;                                                 \
            return;                                                          \
        }                                                                    \
    } while (0)

#define RUN(test_fn)                                    \
    do {                                                \
        int before_ = test_failures;                    \
        test_fn();                                      \
        printf("  %s %s\n",                             \
               test_failures == before_ ? "ok  " : "FAIL", \
               #test_fn);                               \
    } while (0)

#endif
