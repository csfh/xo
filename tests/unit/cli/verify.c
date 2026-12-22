/*
 * tests/unit/cli/verify.c - Unit tests for src/cli/verify.c.
 */

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cache/cache.h"
#include "cli/internal.h"
#include "fake_solver.h"
#include "test.h"

static char dir[] = "/tmp/xo_unit_verify_XXXXXX";
static char source[128];
static char solver[128];
static char output[128];
static char text[64 * 1024];

/* Runs `xo verify args...` with what it prints, both streams, in `text`. */
static int verify(int argc, char **argv) {
    fflush(stdout);
    fflush(stderr);
    int saved = dup(STDOUT_FILENO);
    int saved_err = dup(STDERR_FILENO);
    FILE *fp = fopen(output, "w+");
    if (saved < 0 || saved_err < 0 || fp == nullptr ||
        dup2(fileno(fp), STDOUT_FILENO) < 0 || dup2(fileno(fp), STDERR_FILENO) < 0) {
        return -1;
    }
    int status = xo_cli_cmd_verify(argc, argv);
    fflush(stdout);
    fflush(stderr);
    (void)dup2(saved, STDOUT_FILENO);
    (void)dup2(saved_err, STDERR_FILENO);
    close(saved);
    close(saved_err);
    rewind(fp);
    size_t n = fread(text, 1, sizeof text - 1, fp);
    text[n] = '\0';
    fclose(fp);
    return status;
}

static bool write_source(const char *body) {
    FILE *fp = fopen(source, "w");
    if (fp == nullptr) {
        return false;
    }
    fputs(body, fp);
    return fclose(fp) == 0;
}

static void test_arguments(void) {
    char *none[] = {nullptr};
    CHECK(verify(0, none) == 2);
    char *two[] = {"a.xo", "b.xo"};
    CHECK(verify(2, two) == 2);
    char *bad_timeout[] = {"--timeout", "0", source};
    CHECK(verify(3, bad_timeout) == 2);
    char *unknown[] = {"--nope", source};
    CHECK(verify(2, unknown) == 2);
    char *missing[] = {"/nonexistent/x.xo"};
    CHECK(verify(1, missing) == 1);
}

static void test_emit_smt_needs_no_solver(void) {
    REQUIRE(write_source("$ half = (n) [\n  ? n >= 0\n] {\n  ^ n / 2\n}\nhalf(4)\n"));
    char *path = strdup(getenv("PATH"));
    REQUIRE(path != nullptr && setenv("PATH", "/nonexistent", 1) == 0);
    char *argv[] = {"--emit-smt", source};
    CHECK(verify(2, argv) == 0);
    CHECK(strstr(text, "; ==== main ====") != nullptr);
    CHECK(strstr(text, "; ==== half(i64) ====") != nullptr);
    CHECK(strstr(text, "precondition of 'half': ? n >= 0, called at p.xo:6") != nullptr);
    CHECK(strstr(text, "divisor is not zero") != nullptr);
    CHECK(strstr(text, "(check-sat)") != nullptr);
    CHECK(strstr(text, "(reset)") != nullptr);
    /* Without --emit-smt, no solver is an error. */
    char *run[] = {source};
    CHECK(verify(1, run) == 1);
    CHECK(strstr(text, "z3 not found in PATH; install z3") != nullptr);
    setenv("PATH", path, 1);
    free(path);
}

static void test_verdicts_and_cache(void) {
    REQUIRE(write_source("$ inv = (n) [\n  ? n >= 0\n] {\n  ^ 10 / n\n}\ninv(-1)\n"));
    char *argv[] = {source};

    REQUIRE(fake_solver(solver, "echo unsat"));
    CHECK(verify(1, argv) == 0);
    CHECK(strstr(text, "ok      main: 1 obligation\n") != nullptr);
    CHECK(strstr(text, "ok      inv(i64): 2 obligations\n") != nullptr);
    CHECK(strstr(text, "2 ok, 0 failed, 0 unknown") != nullptr);
    /* Proven once, the solver is not asked again. */
    CHECK(verify(1, argv) == 0);
    CHECK(strstr(text, "inv(i64): 2 obligations (cached)") != nullptr);
    char *fresh[] = {"--no-cache", source};
    CHECK(verify(2, fresh) == 0);
    CHECK(strstr(text, "(cached)") == nullptr);

    REQUIRE(fake_solver(solver,
                        "case $q in\n"
                        "*'(check-sat)'*) echo sat; echo '((define-fun cex.0 () Int 0))' ;;\n"
                        "*) echo 0 ;;\n"
                        "esac"));
    CHECK(verify(2, fresh) == 1);
    CHECK(strstr(text, "FAIL    inv(i64)\n") != nullptr);
    CHECK(strstr(text, "  p.xo:4: division by zero\n    counterexample: n = 0\n") != nullptr);
    CHECK(strstr(text, "precondition of 'inv' failed: ? n >= 0, called at p.xo:6") != nullptr);
    CHECK(strstr(text, "0 ok, 2 failed, 0 unknown") != nullptr);

    REQUIRE(fake_solver(solver, "echo unknown"));
    CHECK(verify(2, fresh) == 1);
    CHECK(strstr(text, "unknown inv(i64)\n") != nullptr);
    CHECK(strstr(text, "divisor is not zero: the solver could not decide") != nullptr);
    CHECK(strstr(text, "failed:") == nullptr);
}

/* A failure is never cached, nor is a proof by another solver reused. */
static void test_only_proofs_are_cached(void) {
    REQUIRE(write_source("$ third = (n) {\n  ^ n / 3\n}\nthird(9)\n"));
    char *argv[] = {source};
    REQUIRE(fake_solver(solver, "echo unknown"));
    CHECK(verify(1, argv) == 1);
    REQUIRE(fake_solver(solver, "echo unsat"));
    CHECK(verify(1, argv) == 0);
    CHECK(strstr(text, "(cached)") == nullptr);
    CHECK(verify(1, argv) == 0);
    CHECK(strstr(text, "(cached)") != nullptr);
}

static void test_uncalled_contracts_are_unknown(void) {
    REQUIRE(write_source("$ unused = (n) [? n > 0] {\n  ^ n\n}\n"));
    REQUIRE(fake_solver(solver, "echo unsat"));
    char *argv[] = {source};
    CHECK(verify(1, argv) == 1);
    CHECK(strstr(text, "unknown unused\n") != nullptr);
    CHECK(strstr(text, "p.xo:1: never called") != nullptr);
}

static void test_counterexample_strings(void) {
    REQUIRE(write_source("$ f = (s) [\n  ^ . != s\n] {\n  ^ s\n}\nf('x')\n"));
    char *argv[] = {"--no-cache", source};
    /* As a solver writes them: a quote doubled, other bytes escaped. */
    static const struct {
        const char *model;
        const char *shown;
    } cases[] = {
        {"a\"\"b", "s = 'a\"b'\n"},
        {"\\u{c3}\\u{a9}", "s = '\xc3\xa9'\n"},
        {"it\\u{a}\\u{27}s {x}", "s = \"it\\n's \\{x\\}\"\n"},
        {"\\u{ff}", "s = \"\\xff\"\n"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char body[512];
        snprintf(body, sizeof body,
                 "case $q in\n"
                 "*'(check-sat)'*) echo sat;"
                 " printf '%%s\\n' '((define-fun cex.0 () String \"%s\"))' ;;\n"
                 "*) printf '%%s\\n' '\"%s\"' ;;\n"
                 "esac",
                 cases[i].model, cases[i].model);
        REQUIRE(fake_solver(solver, body));
        CHECK(verify(2, argv) == 1);
        CHECK(strstr(text, cases[i].shown) != nullptr);
    }
}

static void test_unbuilt_shapes_are_unknown(void) {
    REQUIRE(write_source("% Bad [? 1 / .x > 0] {\n  ~ x = 0\n}\n"));
    REQUIRE(fake_solver(solver, "echo unsat"));
    char *argv[] = {source};
    CHECK(verify(1, argv) == 1);
    CHECK(strstr(text, "unknown Bad\n  p.xo:1: never built") != nullptr);
    char *emit[] = {"--emit-smt", source};
    CHECK(verify(2, emit) == 0);
    CHECK(strstr(text, "; Bad: p.xo:1: never built") != nullptr);
}

/* A counterexample that a returned list explains away is not a failure. */
static void test_asks_again_about_returned_lists(void) {
    REQUIRE(write_source("$ mk = () [\n  ^ .len == 1\n] {\n  ^ [0]\n}\n"
                         "$ f = () [\n  ^ . == 1\n] {\n  ~ a = [1]\n  ~ b = mk()\n"
                         "  ~ b[0] = 5\n  ^ a[0]\n}\nf()\n"));
    char *argv[] = {"--no-cache", source};
    /* Any question that keeps `b` off list -1 has this in it. */
#define APART "*'(not (= '*' (- 1)))'*"
    REQUIRE(fake_solver(solver, "case $q in " APART ") echo unsat ;; *) echo sat ;; esac"));
    (void)fake_starts(solver);
    CHECK(verify(2, argv) == 1);
    CHECK(strstr(text, "unknown f()\n") != nullptr);
    CHECK(strstr(text, "it depends on a call returning a list it was never given") != nullptr);
    CHECK(strstr(text, "unknown mk()\n") != nullptr);
    CHECK(fake_starts(solver) == 1);
    /* Still broken and passes when run: reported as unknown, not a failure. */
    REQUIRE(fake_solver(solver, "echo sat; echo '((define-fun cex.0 () Int 7))'"));
    CHECK(verify(2, argv) == 1);
    CHECK(strstr(text, "unknown f()\n") != nullptr);
    CHECK(strstr(text, "the counterexample did not fail when run") != nullptr);
    /* Still broken and truly fails when run: reported with the second answer's values. */
    REQUIRE(write_source("$ mk = () [\n  ^ .len == 1\n] {\n  ^ [0]\n}\n"
                         "$ f = () [\n  ^ . == 1\n] {\n  ~ a = [1]\n  ~ b = mk()\n"
                         "  ~ b[0] = 5\n  ^ a[0] + 1\n}\nf()\n"));
    REQUIRE(fake_solver(solver, "echo sat; case $q in " APART
                                ") echo '((define-fun cex.0 () Int 7))' ;;"
                                " *) echo '((define-fun cex.0 () Int 6))' ;; esac"));
    CHECK(verify(2, argv) == 1);
    CHECK(strstr(text, "FAIL    f()\n") != nullptr);
    CHECK(strstr(text, "counterexample: a.len = 7") != nullptr);
    /* Solver cannot evaluate inputs for the run: reported as unknown. */
    REQUIRE(write_source("$ g = (n) [\n  ^ . > n\n] {\n  ^ n\n}\ng(0)\n"));
    REQUIRE(fake_solver(solver,
                        "case $q in\n"
                        "*'(check-sat)'*) echo sat; echo '((define-fun cex.0 () Int 0))' ;;\n"
                        "*) echo '(error \"no eval\")' ;;\n"
                        "esac"));
    CHECK(verify(2, argv) == 1);
    CHECK(strstr(text, "unknown g(i64)\n") != nullptr);
    CHECK(strstr(text, "the counterexample could not be run") != nullptr);
    /* No second answer: not known. */
    REQUIRE(write_source("$ mk = () [\n  ^ .len == 1\n] {\n  ^ [0]\n}\n"
                         "$ f = () [\n  ^ . == 1\n] {\n  ~ a = [1]\n  ~ b = mk()\n"
                         "  ~ b[0] = 5\n  ^ a[0]\n}\nf()\n"));
    REQUIRE(fake_solver(solver, "case $q in " APART ") echo unknown ;; *) echo sat ;; esac"));
    CHECK(verify(2, argv) == 1);
    CHECK(strstr(text, "unknown f()\n") != nullptr);
    CHECK(strstr(text, "it may depend on a call returning a list") != nullptr);
#undef APART
}

int main(void) {
    if (mkdtemp(dir) == nullptr) {
        return 1;
    }
    snprintf(source, sizeof source, "%s/p.xo", dir);
    snprintf(solver, sizeof solver, "%s/z3", dir);
    snprintf(output, sizeof output, "%s/out", dir);
    char cache[128];
    snprintf(cache, sizeof cache, "%s/cache", dir);
    setenv("XO_CACHE_DIR", cache, 1);
    unsetenv("XO_NO_CACHE");
    const char *old = getenv("PATH");
    char with_dir[4096];
    snprintf(with_dir, sizeof with_dir, "%s:%s", dir, old != nullptr ? old : "");
    setenv("PATH", with_dir, 1);

    RUN(test_arguments);
    RUN(test_emit_smt_needs_no_solver);
    RUN(test_verdicts_and_cache);
    RUN(test_only_proofs_are_cached);
    RUN(test_uncalled_contracts_are_unknown);
    RUN(test_counterexample_strings);
    RUN(test_unbuilt_shapes_are_unknown);
    RUN(test_asks_again_about_returned_lists);

    arena_t *arena = arena_create(64 * 1024);
    if (arena != nullptr) {
        (void)xo_cache_clear(arena);
        arena_destroy(arena);
    }
    (void)unlink(source);
    (void)fake_starts(solver);
    (void)unlink(solver);
    (void)unlink(output);
    (void)rmdir(cache);
    (void)rmdir(dir);
    return test_failures != 0;
}
