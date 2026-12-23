/*
 * tests/unit/types/check/contracts.c - Unit tests for
 * src/types/check/contracts.c.
 */

#include "check_fixture.h"

static void expect(const char *text, const char *part) {
    checked_t c;
    checked_source(&c, text);
    REQUIRE(c.arena != nullptr);
    bool ok = part == nullptr ? c.diags.len == 0 : reported(&c, part);
    if (!ok) {
        fprintf(stderr, "expected '%s', got '%s'\n", part != nullptr ? part : "nothing",
                c.diags.len != 0 ? c.diags.items[0].message : "nothing");
    }
    CHECK(ok);
    arena_destroy(c.arena);
}

static void test_clauses_are_bool(void) {
    expect("$ f = (x) [? x] {\n  ^ x\n}\nf(1)\n", "a '?' precondition must be bool, found i64");
    expect("$ f = (x) [^ . + 1] {\n  ^ x\n}\nf(1)\n", "a '^' postcondition must be bool");
    expect("$ f = (x) [! .] {\n  ? x < 0 {\n    ! 'no'\n  }\n  ^ x\n}\nf(1)\n",
           "a '!' postcondition must be bool, found str");
    expect("% P [? .x] {\n  ~ x\n}\n$ p = P { x: 1 }\n", "a shape invariant must be bool");
    expect("~ s = 0\n* s < 3 [? s] {\n  ~ s = s + 1\n}\n", "a loop invariant must be bool");
}

/* `.` is the ok value in "^" and the error value in "!". */
static void test_result_value_types(void) {
    expect("$ f = (x) [\n  ^ . > 0,\n  ! . == 'neg'\n] {\n"
           "  ? x < 0 {\n    ! 'neg'\n  }\n  ^ x + 1\n}\nf(1)\n",
           nullptr);
    expect("$ f = (x) [\n  ^ . == 'a'\n] {\n  ? x < 0 {\n    ! 'neg'\n  }\n  ^ x\n}\nf(1)\n",
           "i64");
}

/* Clauses are specialized with the function. */
static void test_specialized_with_each_instance(void) {
    expect("$ id = (x) [^ . == x] {\n  ^ x\n}\nid(1)\nid('a')\n", nullptr);
    expect("$ pos = (x) [? x > 0] {\n  ^ x\n}\npos(1)\npos('a')\n", "mismatched operand types");
}

static void test_contracts_must_be_pure(void) {
    expect("$ grow = (xs) {\n  ~ xs[] = 1\n  ^ |\n}\n"
           "$ f = (xs) [? grow(xs)] {\n  ^ 1\n}\n~ q = [0]\nf(q)\n",
           "changes a list");
    expect("$ put = (xs) {\n  ~ xs[0] = 1\n  ^ |\n}\n"
           "$ through = (xs) {\n  ^ put(xs)\n}\n"
           "$ f = (xs) [? through(xs)] {\n  ^ 1\n}\n~ q = [0]\nf(q)\n",
           "contracts must be pure");
    expect("$ f = (g) [? g[0](1) > 0] {\n  ^ 1\n}\n"
           "$ a = (x) {\n  ^ x\n}\n$ b = (x) {\n  ^ x + 1\n}\nf([a, b])\n",
           "cannot call a function value");
    /* Building a value, reading it and calling a pure function are fine. */
    expect("$ total = (xs) {\n  ~ s = 0\n  * x: xs {\n    ~ s = s + x\n  }\n  ^ s\n}\n"
           "$ f = (xs) [? total(xs) == total([1, 2])] {\n  ^ 1\n}\nf([2, 1])\n",
           nullptr);
}

int main(void) {
    RUN(test_clauses_are_bool);
    RUN(test_result_value_types);
    RUN(test_specialized_with_each_instance);
    RUN(test_contracts_must_be_pure);
    return test_failures != 0;
}
