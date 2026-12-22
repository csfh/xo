/*
 * tests/unit/types/scope/contracts.c - Unit tests for
 * src/types/scope/contracts.c, and the purity rules of name resolution.
 */

#include "check_fixture.h"

static void expect_clean(const char *text) {
    checked_t c;
    checked_source(&c, text);
    REQUIRE(c.arena != nullptr);
    if (c.diags.len != 0) {
        fprintf(stderr, "unexpected: %s\n", c.diags.items[0].message);
    }
    CHECK(c.diags.len == 0);
    arena_destroy(c.arena);
}

static void expect_report(const char *text, const char *part) {
    checked_t c;
    checked_source(&c, text);
    REQUIRE(c.arena != nullptr);
    if (!reported(&c, part)) {
        fprintf(stderr, "expected '%s', got '%s'\n", part,
                c.diags.len != 0 ? c.diags.items[0].message : "nothing");
    }
    CHECK(reported(&c, part));
    arena_destroy(c.arena);
}

static void test_names_in_scope(void) {
    expect_clean("# MAX = 10\n"
                 "$ small = (n) {\n  ^ n < MAX\n}\n"
                 "$ f = (x) [\n  ? small(x) && x < MAX,\n  ^ . == x\n] {\n  ^ x\n}\n"
                 "f(1)\n");
    expect_report("$ limit = 10\n"
                  "$ f = (x) [? x < limit] {\n  ^ x\n}\n"
                  "f(1)\n",
                  "which is bound outside the function");
}

static void test_no_function_literals(void) {
    expect_report("$ f = (x) [\n  ? [(y) { ^ y }].len > x\n] {\n  ^ x\n}\nf(1)\n",
                  "a contract cannot contain a function literal");
}

static void test_error_posts_need_an_error(void) {
    expect_report("$ f = (x) [! . == 1] {\n  ^ x\n}\nf(1)\n",
                  "'!' postcondition on a function that never returns an error");
    expect_clean("$ f = (x) [! . == 1] {\n  ? x < 0 {\n    ! 1\n  }\n  ^ x\n}\nf(1)\n");
}

int main(void) {
    RUN(test_names_in_scope);
    RUN(test_no_function_literals);
    RUN(test_error_posts_need_an_error);
    return test_failures != 0;
}
