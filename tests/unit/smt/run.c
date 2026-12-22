/*
 * tests/unit/smt/run.c - Unit tests for src/smt/run.c and smt_eval().
 */

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "fake_solver.h"
#include "smt_fixture.h"

static char dir[] = "/tmp/xo_unit_smt_run_XXXXXX";
static char solver_path[128];

static void test_smt_eval(void) {
    arena_t *arena = arena_create(64 * 1024);
    REQUIRE(arena != nullptr);
    REQUIRE(fake_solver(solver_path,
                        "case $q in\n"
                        "*'arg.x'*) printf '  (- 42)\\n' ;;\n"
                        "*'arg.s'*) printf '\"a\\\\u{a}b\"\\n' ;;\n"
                        "*'bad'*) printf '(error \"bad\")\\n' ;;\n"
                        "*) printf 'true\\n' ;;\n"
                        "esac"));
    smt_solver_t z3;
    const char *err = nullptr;
    REQUIRE(smt_solver_start(arena, 2000, &z3, &err));

    const char *v = smt_eval(arena, &z3, "arg.x");
    REQUIRE(v != nullptr);
    CHECK(strcmp(v, "(- 42)") == 0);

    v = smt_eval(arena, &z3, "arg.s");
    REQUIRE(v != nullptr);
    CHECK(strcmp(v, "\"a\\u{a}b\"") == 0);

    v = smt_eval(arena, &z3, "flag");
    REQUIRE(v != nullptr);
    CHECK(strcmp(v, "true") == 0);

    CHECK(smt_eval(arena, &z3, "bad") == nullptr);
    smt_solver_stop(&z3);
    CHECK(smt_eval(arena, &z3, "arg.x") == nullptr);
    arena_destroy(arena);
}

static void check_run_ob(const char *src, const char *fn_name, const char *ob_part,
                         const char *solver_body, smt_run_t expected) {
    smt_fixture_t f;
    fixture_compile(&f, src);
    REQUIRE(f.ok);
    smt_script_t *s = fixture_encode(&f, fn_name);
    REQUIRE(s != nullptr);
    size_t idx = SIZE_MAX;
    for (size_t i = 0; i < s->obligations.len; i++) {
        const smt_obligation_t *ob = &s->obligations.items[i];
        if (strstr(ob->what, ob_part) != nullptr ||
            (ob->note != nullptr && strstr(ob->note, ob_part) != nullptr)) {
            idx = i;
            break;
        }
    }
    REQUIRE(idx != SIZE_MAX);
    REQUIRE(fake_solver(solver_path, solver_body));
    smt_solver_t z3;
    const char *err = nullptr;
    REQUIRE(smt_solver_start(f.arena, 2000, &z3, &err));
    smt_run_t res = smt_run_counterexample(f.arena, f.prog, s, idx, &z3, nullptr, nullptr);
    CHECK(res == expected);
    smt_solver_stop(&z3);
    arena_destroy(f.arena);
}

static void test_confirmed_runtime_failures(void) {
    /* Division by zero and narrow signed division overflow. */
    check_run_ob("$ f = (a, b) {\n  ^ a / b\n}\nf(4, 2)\n", "f", "divisor is not zero",
                 "case $q in *'arg.a'*) echo 4 ;; *'arg.b'*) echo 0 ;; esac",
                 SMT_RUN_FAILED);
    check_run_ob("$ f = (a, b) {\n  ^ a / b\n}\nf(<i8> (-128), <i8> (1))\n", "f",
                 "division does not overflow",
                 "case $q in *'arg.a'*) echo '(- 128)' ;; *'arg.b'*) echo '(- 1)' ;; esac",
                 SMT_RUN_FAILED);

    /* List bounds with a negative narrow signed index. */
    check_run_ob("$ f = (xs, i) {\n  ^ xs[i]\n}\nf([10], <i8> (0))\n", "f",
                 "index is in bounds",
                 "case $q in\n"
                 "*'len0'* ) echo 1 ;;\n"
                 "*'data0'*) echo 10 ;;\n"
                 "*'arg.xs'*) echo 0 ;;\n"
                 "*'arg.i'*) echo '(- 1)' ;;\n"
                 "esac",
                 SMT_RUN_FAILED);

    /* Direct callee precondition failure. */
    check_run_ob("$ half = (n) [\n  ? n >= 0\n] {\n  ^ n / 2\n}\n"
                 "$ f = (n) {\n  ^ half(n - 1)\n}\nf(3)\n",
                 "f", "precondition of 'half'", "echo 0", SMT_RUN_FAILED);

    /* Aliased entry lists (same integer reference ID in the model). */
    check_run_ob("$ f = (xs, ys) [\n"
                 "  ? xs.len == 1 && xs[0] == 1 && ys.len == 1,\n"
                 "  ^ . == 1\n"
                 "] {\n  ~ ys[0] = 5\n  ^ xs[0]\n}\n"
                 "f([1], [1])\n",
                 "f", "postcondition of 'f'",
                 "case $q in\n"
                 "*'len0'*) echo 1 ;;\n"
                 "*'data0'*) echo 1 ;;\n"
                 "*) echo 0 ;;\n"
                 "esac",
                 SMT_RUN_FAILED);

    /* Argument shape invariant broken after mutating an underlying list. */
    check_run_ob("% Pos [? .xs.len > 0 && .xs[0] > 0] {\n  ~ xs\n}\n"
                 "$ use = (p) [\n  ^ . == 0\n] {\n  ^ 0\n}\n"
                 "$ f = () {\n"
                 "  ~ a = [5]\n"
                 "  $ p = Pos { xs: a }\n"
                 "  ~ a[0] = -1\n"
                 "  ^ use(p)\n"
                 "}\nf()\n",
                 "f", "called at", "echo 0", SMT_RUN_FAILED);
}

static void test_spurious_and_inconclusive_runs(void) {
    /* Weak callee postcondition: running `f` passes. */
    check_run_ob("$ id_pos = (x) [\n  ^ . >= 0\n] {\n  ^ x\n}\n"
                 "$ f = () [\n  ^ . == 5\n] {\n  ^ id_pos(5)\n}\nf()\n",
                 "f", "postcondition of 'f'", "echo 0", SMT_RUN_PASSED);

    /* Earlier loop invariant fails first, so the postcondition itself is not blamed. */
    check_run_ob("$ f = (n) [\n"
                 "  ? n == 1,\n"
                 "  ^ . == 1\n"
                 "] {\n"
                 "  ~ s = 0\n"
                 "  * i: 1..n [? s == 99] {\n"
                 "    ~ s = s + 1\n"
                 "  }\n"
                 "  ^ s\n"
                 "}\nf(1)\n",
                 "f", "postcondition of 'f'", "echo 1", SMT_RUN_PASSED);

    /* Step bound on non-terminating loop -> inconclusive. */
    check_run_ob("$ spin = () [\n  ^ . == 0\n] {\n  * | {\n  }\n  ^ 0\n}\n"
                 "$ f = () [\n  ^ . == 1\n] {\n  ^ spin()\n}\nf()\n",
                 "f", "postcondition of 'f'", "echo 0", SMT_RUN_INCONCLUSIVE);

    /* Incomplete/error solver model -> inconclusive. */
    check_run_ob("$ f = (n) [\n  ^ . > n\n] {\n  ^ n\n}\nf(0)\n", "f", "postcondition of 'f'",
                 "echo '(error \"no model\")'", SMT_RUN_INCONCLUSIVE);
}

int main(void) {
    if (mkdtemp(dir) == nullptr) {
        return 1;
    }
    snprintf(solver_path, sizeof solver_path, "%s/z3", dir);
    const char *old = getenv("PATH");
    char *saved = strdup(old != nullptr ? old : "");
    char with_dir[4096];
    snprintf(with_dir, sizeof with_dir, "%s:%s", dir, saved != nullptr ? saved : "");
    setenv("PATH", with_dir, 1);

    RUN(test_smt_eval);
    RUN(test_confirmed_runtime_failures);
    RUN(test_spurious_and_inconclusive_runs);

    setenv("PATH", saved, 1);
    free(saved);
    (void)fake_starts(solver_path);
    (void)unlink(solver_path);
    (void)rmdir(dir);
    return test_failures != 0;
}
