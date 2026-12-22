/*
 * tests/unit/smt/encode.c - Unit tests for src/smt/encode.c.
 */

#include "smt_fixture.h"

static const char *const CLAMP =
    "$ clamp = (x, lo, hi) [\n"
    "  ? lo <= hi,\n"
    "  ^ . >= lo && . <= hi\n"
    "] {\n"
    "  ? x < lo {\n"
    "    ^ lo\n"
    "  }\n"
    "  ? x > hi {\n"
    "    ^ hi\n"
    "  }\n"
    "  ^ x\n"
    "}\n"
    "clamp(5, 0, 10)\n";

static void test_one_obligation_per_return(void) {
    smt_fixture_t f;
    fixture_compile(&f, CLAMP);
    REQUIRE(f.ok);
    smt_script_t *s = fixture_encode(&f, "clamp");
    REQUIRE(s != nullptr);
    CHECK(s->obligations.len == 3);
    CHECK(fixture_count(s, "postcondition of 'clamp': ^") == 3);
    for (size_t i = 0; i < s->obligations.len; i++) {
        const smt_obligation_t *ob = &s->obligations.items[i];
        CHECK(strstr(ob->broken, "postcondition of 'clamp' failed: ^") != nullptr);
        CHECK(ob->note != nullptr && strncmp(ob->note, "at t.xo:", 8) == 0);
        CHECK(ob->unsupported == nullptr && ob->doubt == nullptr);
        CHECK(ob->watch.len >= 3);
    }
    const char *text = fixture_text(&f, s);
    CHECK(strstr(text, "(set-logic ALL)") != nullptr);
    CHECK(strstr(text, "(declare-const arg.x Int)") != nullptr);
    CHECK(strstr(text, "(<= (- 9223372036854775808) arg.x)") != nullptr);
    CHECK(strstr(text, "(check-sat)") != nullptr);
    arena_destroy(f.arena);
}

static void test_one_script_per_obligation(void) {
    smt_fixture_t f;
    fixture_compile(&f, CLAMP);
    REQUIRE(f.ok);
    smt_script_t *s = fixture_encode(&f, "clamp");
    REQUIRE(s != nullptr && s->obligations.len == 3);
    size_t len = 0;
    const char *text = smt_obligation_script(f.arena, s, 0, false, &len);
    REQUIRE(text != nullptr);
    CHECK(len == strlen(text));
    CHECK(strstr(text, "(assert (not ") != nullptr);
    CHECK(strstr(text, "(get-model)") != nullptr);
    CHECK(strstr(text, "cex.0") != nullptr);
    CHECK(strstr(text, "(push 1)") == nullptr);
    arena_destroy(f.arena);
}

/* The precondition is assumed inside, and asked of the caller. */
static void test_preconditions_are_the_callers(void) {
    smt_fixture_t f;
    fixture_compile(&f, CLAMP);
    REQUIRE(f.ok);
    smt_script_t *s = fixture_encode(&f, "<main>");
    REQUIRE(s != nullptr);
    CHECK(s->obligations.len == 1);
    CHECK(fixture_count(s, "precondition of 'clamp': ? lo <= hi") == 1);
    arena_destroy(f.arena);
}

static void test_loop_invariants_on_entry_and_after(void) {
    smt_fixture_t f;
    fixture_compile(&f, "$ f = (n) [\n"
                        "  ? n >= 0\n"
                        "] {\n"
                        "  ~ i = 0\n"
                        "  * i < n [? i <= n] {\n"
                        "    ~ i = i + 1\n"
                        "  }\n"
                        "  ^ i\n"
                        "}\n"
                        "f(3)\n");
    REQUIRE(f.ok);
    smt_script_t *s = fixture_encode(&f, "f");
    REQUIRE(s != nullptr);
    CHECK(s->obligations.len == 2);
    CHECK(fixture_count(s, "loop invariant in 'f': ? i <= n") == 2);
    REQUIRE(s->obligations.len == 2);
    CHECK(strcmp(s->obligations.items[0].note, "on entry to the loop") == 0);
    CHECK(strcmp(s->obligations.items[1].note, "after an iteration") == 0);
    arena_destroy(f.arena);
}

/* What a loop changes and no invariant mentions makes a failure doubtful. */
static void test_unmentioned_loop_writes_are_doubted(void) {
    smt_fixture_t f;
    fixture_compile(&f, "$ f = (n) [\n"
                        "  ^ . == 0\n"
                        "] {\n"
                        "  ~ s = 0\n"
                        "  * i: 1..n {\n"
                        "    ~ s = s + i\n"
                        "  }\n"
                        "  ^ s\n"
                        "}\n"
                        "f(3)\n");
    REQUIRE(f.ok);
    smt_script_t *s = fixture_encode(&f, "f");
    REQUIRE(s != nullptr && s->obligations.len == 1);
    const char *doubt = s->obligations.items[0].doubt;
    REQUIRE(doubt != nullptr);
    CHECK(strstr(doubt, "a loop changes") != nullptr);
    arena_destroy(f.arena);
}

static void test_recursion_without_a_contract(void) {
    smt_fixture_t f;
    fixture_compile(&f, "$ fib = (n) {\n"
                        "  ? n < 2 {\n"
                        "    ^ n\n"
                        "  }\n"
                        "  ^ fib(n - 1) + fib(n - 2)\n"
                        "}\n"
                        "fib(3)\n");
    REQUIRE(f.ok);
    smt_script_t *s = fixture_encode(&f, "fib");
    REQUIRE(s != nullptr && s->obligations.len == 1);
    const char *why = s->obligations.items[0].unsupported;
    REQUIRE(why != nullptr);
    CHECK(strstr(why, "recursion") != nullptr);
    CHECK(strstr(fixture_text(&f, s), "; unsupported: ") != nullptr);
    arena_destroy(f.arena);
}

/* Each list is its own: writing one says nothing of another. */
static void test_allocations_are_distinct(void) {
    smt_fixture_t f;
    fixture_compile(&f, "$ f = () {\n"
                        "  ~ a = [1]\n"
                        "  ~ b = [2]\n"
                        "  ^ a[0] + b[0]\n"
                        "}\n"
                        "f()\n");
    REQUIRE(f.ok);
    const char *text = fixture_text(&f, fixture_encode(&f, "f"));
    CHECK(strstr(text, "(- 1)") != nullptr);
    CHECK(strstr(text, "(- 2)") != nullptr);
    arena_destroy(f.arena);
}

/* The doubt of the only obligation of `fn` whose text holds `part`. */
static const char *doubt_of(const char *src, const char *fn, const char *part) {
    static char found[256];
    smt_fixture_t f;
    fixture_compile(&f, src);
    smt_script_t *s = fixture_encode(&f, fn);
    found[0] = '\0';
    for (size_t i = 0; s != nullptr && i < s->obligations.len; i++) {
        const smt_obligation_t *ob = &s->obligations.items[i];
        if (strstr(ob->what, part) != nullptr && ob->doubt != nullptr) {
            snprintf(found, sizeof found, "%s", ob->doubt);
        }
    }
    arena_destroy(f.arena);
    return found;
}

/* A parameter a loop reassigns may hold a list of the caller's afterwards. */
static void test_reassigned_parameters_are_forgotten(void) {
    const char *doubt = doubt_of("$ f = (a, b) [\n"
                                 "  ? a.len == 1 && b.len == 1 && a[0] == 1\n"
                                 "] {\n"
                                 "  * i: 0..1 {\n"
                                 "    ? i == 0 {\n"
                                 "      ~ b[] = 99\n"
                                 "    }\n"
                                 "    ? i == 1 {\n"
                                 "      ~ b = [1]\n"
                                 "    }\n"
                                 "  }\n"
                                 "  ^ 100 / (b.len - 2)\n"
                                 "}\n"
                                 "f([1], [0])\n",
                                 "f", "divisor is not zero");
    CHECK(strstr(doubt, "a loop changes") != nullptr);
}

/* Two names of one list: writing by one is doubted when read by the other. */
static void test_doubt_follows_lists_that_may_be_one(void) {
    const char *doubt = doubt_of("$ set = (b) {\n"
                                 "  * i: 0..b.len - 1 {\n"
                                 "    ~ b[i] = 1\n"
                                 "  }\n"
                                 "  ^ 0\n"
                                 "}\n"
                                 "$ f = (a, b) [\n"
                                 "  ? a.len == 1 && a[0] == 1 && b.len == 1,\n"
                                 "  ^ . == 1\n"
                                 "] {\n"
                                 "  $ n = set(b)\n"
                                 "  ^ a[0]\n"
                                 "}\n"
                                 "f([1], [1])\n",
                                 "f", "postcondition of 'f'");
    CHECK(strstr(doubt, "what 'set' does") != nullptr);
}

/* What was assumed inexactly says less than the program knows. */
static void test_assumptions_carry_doubt(void) {
    const char *doubt = doubt_of("$ f = (a, b) [\n"
                                 "  ? a == b,\n"
                                 "  ^ a.len == b.len\n"
                                 "] {\n"
                                 "  ^ 0\n"
                                 "}\n"
                                 "f([1], [1])\n",
                                 "f", "postcondition of 'f'");
    CHECK(strstr(doubt, "comparing lists by content") != nullptr);
}

/* An invariant that builds a value checks it, and no one else does. */
static void test_checks_inside_invariants(void) {
    smt_fixture_t f;
    fixture_compile(&f, "% R [? .x > 0] {\n  ~ x\n}\n"
                        "% S [? [R { x: .a }].len == 1] {\n  ~ a\n}\n"
                        "$ f = (n) [\n"
                        "  ? n == 0\n"
                        "] {\n"
                        "  $ s = S { a: n }\n"
                        "  ^ s.a\n"
                        "}\n"
                        "f(0)\n");
    REQUIRE(f.ok);
    smt_script_t *s = fixture_encode(&f, "f");
    REQUIRE(s != nullptr);
    CHECK(fixture_count(s, "invariant of shape 'R'") == 1);
    arena_destroy(f.arena);
}

/* Whether the postcondition of `f` in full `src` has an `apart` constraint. */
static bool has_apart(const char *src) {
    smt_fixture_t f;
    fixture_compile(&f, src);
    smt_script_t *s = fixture_encode(&f, "f");
    bool again = false;
    CHECK(s != nullptr);
    for (size_t i = 0; s != nullptr && i < s->obligations.len; i++) {
        const smt_obligation_t *ob = &s->obligations.items[i];
        again = again || (strstr(ob->what, "postcondition of 'f'") != nullptr &&
                          ob->apart != nullptr);
    }
    arena_destroy(f.arena);
    return again;
}

/* Whether the postcondition of `f` is asked again about returned lists. */
static bool asks_again(const char *f_body) {
    char src[1024];
    snprintf(src, sizeof src,
             "$ mk = () [\n  ^ .len == 1\n] {\n  ^ [0]\n}\n"
             "$ give = (v) [\n  ^ . == 0\n] {\n  ^ 0\n}\n"
             "$ f = () [\n  ^ . == 1\n] {\n  ~ a = [1]\n%s}\nf()\n",
             f_body);
    return has_apart(src);
}

/* Only a list that surely was given to no one before a call is kept apart. */
static void test_returned_lists_are_kept_apart(void) {
    CHECK(!asks_again("  ^ a[0]\n"));
    CHECK(asks_again("  ~ b = mk()\n  ^ a[0]\n"));
    CHECK(asks_again("  ~ b = mk()\n  $ n = give(a)\n  ^ a[0]\n"));
    CHECK(!asks_again("  $ n = give(a)\n  ~ b = mk()\n  ^ a[0]\n"));
    CHECK(!asks_again("  ~ c = a\n  $ n = give(c)\n  ~ b = mk()\n  ^ a[0]\n"));
    /* In a loop, what comes after the call also comes before the next one. */
    CHECK(asks_again("  * i: 0..1 {\n    ~ b = mk()\n  }\n  ~ b = mk()\n  ^ a[0]\n"));
    CHECK(!asks_again("  * i: 0..1 {\n    ~ b = mk()\n    $ n = give(a)\n  }\n"
                      "  ^ a[0]\n"));
    CHECK(!asks_again("  * i: 0..1 {\n    $ n = give(a)\n  }\n  ~ b = mk()\n"
                      "  ^ a[0]\n"));

    /* Parameter lists: kept apart unless a parameter that may hold one is shared,
     * or the callee may reach an outer list through captures or a function value. */
    CHECK(has_apart("$ mk = () [\n  ^ .len == 1\n] {\n  ^ [0]\n}\n"
                    "$ f = (xs) [\n  ? xs.len > 0,\n  ^ . == 1\n] {\n"
                    "  ~ b = mk()\n  ^ xs[0]\n}\nf([1])\n"));
    CHECK(!has_apart("$ mk = () [\n  ^ .len == 1\n] {\n  ^ [0]\n}\n"
                     "$ give = (v) [\n  ^ . == 0\n] {\n  ^ 0\n}\n"
                     "$ f = (xs) [\n  ? xs.len > 0,\n  ^ . == 1\n] {\n"
                     "  $ n = give(xs)\n  ~ b = mk()\n  ^ xs[0]\n}\nf([1])\n"));
    CHECK(!has_apart("$ same = (v) [\n  ^ .len == v.len\n] {\n  ^ v\n}\n"
                     "$ f = (xs, ys) [\n  ? xs.len > 0 && ys.len > 0,\n  ^ . == 1\n] {\n"
                     "  ~ b = same(ys)\n  ^ xs[0]\n}\nf([1], [1])\n"));
    CHECK(!has_apart("$ outer = () {\n"
                     "  ~ shared = [1]\n"
                     "  $ sneaky = () [\n    ^ .len == 1\n  ] {\n    ^ shared\n  }\n"
                     "  $ f = (xs) [\n    ? xs.len > 0,\n    ^ . == 1\n  ] {\n"
                     "    ~ b = sneaky()\n    ^ xs[0]\n  }\n"
                     "  ^ f(shared)\n}\nouter()\n"));

    /* Lists returned by earlier fresh calls, directly or inside a shape. */
    CHECK(has_apart("$ mk = () [\n  ^ .len == 1\n] {\n  ^ [0]\n}\n"
                    "$ f = () [\n  ^ . == 1\n] {\n"
                    "  ~ b = mk()\n  ~ c = mk()\n  ^ b[0]\n}\nf()\n"));
    CHECK(!has_apart("$ mk = () [\n  ^ .len == 1\n] {\n  ^ [0]\n}\n"
                     "$ give = (v) [\n  ^ . == 0\n] {\n  ^ 0\n}\n"
                     "$ f = () [\n  ^ . == 1\n] {\n"
                     "  ~ b = mk()\n  $ n = give(b)\n  ~ c = mk()\n  ^ b[0]\n}\nf()\n"));
    CHECK(!has_apart("$ same = (v) [\n  ^ .len == v.len\n] {\n  ^ v\n}\n"
                     "$ give = (v) [\n  ^ . == 0\n] {\n  ^ 0\n}\n"
                     "$ f = () [\n  ^ . == 1\n] {\n"
                     "  ~ a = [1]\n  $ n = give(a)\n"
                     "  ~ b = same(a)\n  ~ c = same(a)\n  ^ b[0]\n}\nf()\n"));
    CHECK(has_apart("% Box {\n  ~ xs\n}\n"
                    "$ box = () [\n  ^ .xs.len == 1\n] {\n  ^ Box { xs: [0] }\n}\n"
                    "$ f = () [\n  ^ . == 1\n] {\n"
                    "  $ b1 = box()\n  ~ xs1 = b1.xs\n  $ b2 = box()\n"
                    "  ^ xs1[0]\n}\nf()\n"));
    CHECK(!has_apart("% Box {\n  ~ xs\n}\n"
                     "$ box = () [\n  ^ .xs.len == 1\n] {\n  ^ Box { xs: [0] }\n}\n"
                     "$ give = (v) [\n  ^ . == 0\n] {\n  ^ 0\n}\n"
                     "$ f = () [\n  ^ . == 1\n] {\n"
                     "  $ b1 = box()\n  ~ xs1 = b1.xs\n  $ n = give(xs1)\n"
                     "  $ b2 = box()\n  ^ xs1[0]\n}\nf()\n"));
}

int main(void) {
    RUN(test_returned_lists_are_kept_apart);
    RUN(test_reassigned_parameters_are_forgotten);
    RUN(test_doubt_follows_lists_that_may_be_one);
    RUN(test_assumptions_carry_doubt);
    RUN(test_checks_inside_invariants);
    RUN(test_one_obligation_per_return);
    RUN(test_one_script_per_obligation);
    RUN(test_preconditions_are_the_callers);
    RUN(test_loop_invariants_on_entry_and_after);
    RUN(test_unmentioned_loop_writes_are_doubted);
    RUN(test_recursion_without_a_contract);
    RUN(test_allocations_are_distinct);
    return test_failures != 0;
}
