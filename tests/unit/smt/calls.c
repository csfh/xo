/*
 * tests/unit/smt/calls.c - Unit tests for src/smt/calls.c.
 */

#include "smt_fixture.h"

/* A contract stands for the callee: its posts are all a caller learns. */
static void test_contracts_at_calls(void) {
    smt_fixture_t f;
    fixture_compile(&f, "$ inc = (n) [\n"
                        "  ? n < 100,\n"
                        "  ^ . > n\n"
                        "] {\n"
                        "  ^ n + 1\n"
                        "}\n"
                        "$ f = (n) [\n"
                        "  ^ . > n\n"
                        "] {\n"
                        "  ^ inc(n)\n"
                        "}\n"
                        "f(1)\n");
    REQUIRE(f.ok);
    smt_script_t *s = fixture_encode(&f, "f");
    REQUIRE(s != nullptr);
    CHECK(s->obligations.len == 2);
    CHECK(fixture_count(s, "precondition of 'inc': ? n < 100") == 1);
    CHECK(fixture_count(s, "postcondition of 'f'") == 1);
    REQUIRE(s->obligations.len == 2);
    const char *note = s->obligations.items[0].note;
    REQUIRE(note != nullptr);
    CHECK(strcmp(note, "called at t.xo:10") == 0);
    /* The body of `inc` is not looked into. */
    CHECK(strstr(fixture_text(&f, s), "(+ arg.n 1)") == nullptr);
    arena_destroy(f.arena);
}

static void test_bare_callees_are_evaluated_in_place(void) {
    smt_fixture_t f;
    fixture_compile(&f, "$ half = (n) {\n  ^ n / 2\n}\n"
                        "$ f = (n) [\n  ^ . == 5\n] {\n  ^ half(n)\n}\n"
                        "f(10)\n");
    REQUIRE(f.ok);
    smt_script_t *s = fixture_encode(&f, "f");
    REQUIRE(s != nullptr && s->obligations.len == 1);
    CHECK(s->obligations.items[0].doubt == nullptr);
    CHECK(strstr(fixture_text(&f, s), "(div arg.n 2)") != nullptr);
    arena_destroy(f.arena);
}

/* What a callee with a loop and no contract did is unknown. */
static void test_unspecified_callees_are_doubted(void) {
    smt_fixture_t f;
    fixture_compile(&f, "$ set = (xs) {\n"
                        "  * i: 0..xs.len - 1 {\n"
                        "    ~ xs[i] = 5\n"
                        "  }\n"
                        "}\n"
                        "$ f = (xs) [\n"
                        "  ? xs.len > 0,\n"
                        "  ^ . == 0\n"
                        "] {\n"
                        "  ~ xs[0] = 0\n"
                        "  set(xs)\n"
                        "  ^ xs[0]\n"
                        "}\n"
                        "~ q = [0]\n"
                        "f(q)\n");
    REQUIRE(f.ok);
    smt_script_t *s = fixture_encode(&f, "f");
    REQUIRE(s != nullptr && s->obligations.len > 0);
    const smt_obligation_t *post = &s->obligations.items[s->obligations.len - 1];
    REQUIRE(post->doubt != nullptr);
    CHECK(strstr(post->doubt, "'set'") != nullptr);
    arena_destroy(f.arena);
}

/* A caller proves what its callee assumes about an argument's shape. */
static void test_shape_invariants_of_arguments(void) {
    smt_fixture_t f;
    fixture_compile(&f, "% Box [? .xs.len > 0] {\n  ~ xs\n}\n"
                        "$ first = (b) {\n  ^ b.xs[0]\n}\n"
                        "$ f = () {\n"
                        "  ~ b = Box { xs: [1] }\n"
                        "  ^ first(b)\n"
                        "}\n"
                        "f()\n");
    REQUIRE(f.ok);
    smt_script_t *s = fixture_encode(&f, "f");
    REQUIRE(s != nullptr);
    /* Once where the value is built, once where it is passed. */
    CHECK(fixture_count(s, "invariant of shape 'Box'") == 2);
    smt_script_t *inner = fixture_encode(&f, "first");
    REQUIRE(inner != nullptr && inner->obligations.len == 1);
    CHECK(fixture_count(inner, "index is in bounds") == 1);
    arena_destroy(f.arena);
}

int main(void) {
    RUN(test_contracts_at_calls);
    RUN(test_bare_callees_are_evaluated_in_place);
    RUN(test_unspecified_callees_are_doubted);
    RUN(test_shape_invariants_of_arguments);
    return test_failures != 0;
}
