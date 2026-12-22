/*
 * tests/unit/smt/solver.c - Unit tests for src/smt/solver.c.
 */

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "base/arena.h"
#include "base/time.h"
#include "fake_solver.h"
#include "smt/smt.h"
#include "test.h"

static void test_model_values(void) {
    arena_t *arena = arena_create(16 * 1024);
    REQUIRE(arena != nullptr);
    /* z3 prints a definition over two lines. */
    const char *z3 = "(\n"
                     "  (define-fun cex.0 () Int\n    (- 5))\n"
                     "  (define-fun cex.1 () String\n    \"a) \"\"b\")\n"
                     "  (define-fun cex.10 () Bool\n    false)\n"
                     ")\n";
    const char *v = smt_model_value(arena, z3, "cex.0");
    REQUIRE(v != nullptr);
    CHECK(strcmp(v, "(- 5)") == 0);
    v = smt_model_value(arena, z3, "cex.1");
    REQUIRE(v != nullptr);
    CHECK(strcmp(v, "\"a) \"\"b\"") == 0);
    v = smt_model_value(arena, z3, "cex.10");
    REQUIRE(v != nullptr);
    CHECK(strcmp(v, "false") == 0);
    CHECK(smt_model_value(arena, z3, "cex.2") == nullptr);
    /* Or on one. */
    const char *one = "(\n(define-fun cex.0 () Int 42)\n)\n";
    v = smt_model_value(arena, one, "cex.0");
    REQUIRE(v != nullptr);
    CHECK(strcmp(v, "42") == 0);
    CHECK(smt_model_value(arena, "", "cex.0") == nullptr);
    /* A string's value is not the model's text. */
    const char *spoof = "(\n  (define-fun cex.0 () String\n"
                        "    \"define-fun cex.1 () Int 999\")\n"
                        "  (define-fun cex.1 () Int\n    7)\n)\n";
    v = smt_model_value(arena, spoof, "cex.1");
    REQUIRE(v != nullptr);
    CHECK(strcmp(v, "7") == 0);
    /* Some versions of z3 name the list. */
    v = smt_model_value(arena, "(model (define-fun cex.0 () Int 3))", "cex.0");
    REQUIRE(v != nullptr);
    CHECK(strcmp(v, "3") == 0);
    arena_destroy(arena);
}

static char dir[] = "/tmp/xo_unit_solver_XXXXXX";
static char path[128];

static void test_start(void) {
    arena_t *arena = arena_create(8 * 1024 * 1024);
    REQUIRE(arena != nullptr);
    smt_solver_t z3;
    const char *error = nullptr;
    CHECK(!smt_solver_start(arena, 2000, &z3, &error));
    CHECK(error != nullptr && strcmp(error, "z3 not found in PATH; install z3") == 0);

    REQUIRE(fake_solver(path, "echo sat"));
    REQUIRE(smt_solver_start(arena, 2000, &z3, &error));
    CHECK(strcmp(z3.version, "fake 1.0") == 0);
    smt_solver_stop(&z3);
    smt_solver_stop(&z3); /* Again is harmless. */

    /* One that runs but is no solver. */
    FILE *fp = fopen(path, "w");
    REQUIRE(fp != nullptr);
    fputs("#!/bin/sh\nexit 0\n", fp);
    fclose(fp);
    CHECK(!smt_solver_start(arena, 2000, &z3, &error));
    CHECK(strcmp(error, "cannot run z3") == 0);
    arena_destroy(arena);
}

/* Every way z3 can answer, and fail to. */
static void test_solve(void) {
    arena_t *arena = arena_create(32 * 1024 * 1024);
    REQUIRE(arena != nullptr);
    static const struct {
        const char *body;
        smt_verdict_t verdict;
    } cases[] = {
        {"echo unsat; echo '(error \"no model\")'", SMT_UNSAT},
        {"echo sat; echo '((define-fun cex.0 () Int 1))'", SMT_SAT},
        {"echo unknown", SMT_UNKNOWN},
        {"echo timeout", SMT_TIMEOUT},
        {"echo '(error \"line 1\")'; echo unsat", SMT_FAILED},
        {"echo unsupported; echo unsat", SMT_FAILED},
        {":", SMT_FAILED},
        {"exit 3", SMT_FAILED},
        {"echo unsat; exit 3", SMT_UNSAT},
    };
    smt_solver_t z3;
    const char *error = nullptr;
    const char *out = nullptr;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        REQUIRE(fake_solver(path, cases[i].body));
        REQUIRE(smt_solver_start(arena, 2000, &z3, &error));
        CHECK(smt_solve(&z3, "(check-sat)\n", 12, &out) == cases[i].verdict);
        REQUIRE(out != nullptr);
        if (cases[i].verdict == SMT_SAT) {
            CHECK(smt_model_value(arena, out, "cex.0") != nullptr);
        }
        smt_solver_stop(&z3);
    }
    arena_destroy(arena);
}

/* One process answers all, until it dies or is stuck. */
static void test_one_process(void) {
    arena_t *arena = arena_create(8 * 1024 * 1024);
    REQUIRE(arena != nullptr);
    smt_solver_t z3;
    const char *error = nullptr;
    const char *out = nullptr;
    REQUIRE(fake_solver(path, "case $q in\n"
                              "*die*) exit 1 ;;\n"
                              "*hang*) exec sleep 30 ;;\n"
                              "*yes*) echo sat ;;\n"
                              "*) echo unsat ;;\n"
                              "esac"));
    (void)fake_starts(path);
    REQUIRE(smt_solver_start(arena, 100, &z3, &error));
    for (int i = 0; i < 5; i++) {
        CHECK(smt_solve(&z3, "yes", 3, &out) == SMT_SAT);
        CHECK(smt_solve(&z3, "no", 2, &out) == SMT_UNSAT);
    }
    CHECK(fake_starts(path) == 1);
    /* Whatever happens to one question, the next is answered. */
    CHECK(smt_solve(&z3, "die", 3, &out) == SMT_FAILED);
    CHECK(smt_solve(&z3, "yes", 3, &out) == SMT_SAT);
    uint64_t before = xo_now_ns();
    CHECK(smt_solve(&z3, "hang", 4, &out) == SMT_TIMEOUT);
    CHECK(xo_now_ns() - before < 10ull * 1000 * 1000 * 1000);
    CHECK(smt_solve(&z3, "no", 2, &out) == SMT_UNSAT);
    CHECK(fake_starts(path) == 2);
    smt_solver_stop(&z3);
    arena_destroy(arena);
}

/* A script larger than a pipe holds, read and not read. */
static void test_large_scripts(void) {
    arena_t *arena = arena_create(8 * 1024 * 1024);
    REQUIRE(arena != nullptr);
    size_t big = 1u << 18;
    char *script = arena_alloc(arena, big);
    REQUIRE(script != nullptr);
    memset(script, ';', big);
    smt_solver_t z3;
    const char *error = nullptr;
    const char *out = nullptr;
    REQUIRE(fake_solver(path, "echo unsat"));
    REQUIRE(smt_solver_start(arena, 20000, &z3, &error));
    CHECK(smt_solve(&z3, script, big, &out) == SMT_UNSAT);
    smt_solver_stop(&z3);
    REQUIRE(fake_solver(path, "case $q in *stop*) exec <&-; echo sat; exec sleep 30 ;; esac"));
    REQUIRE(smt_solver_start(arena, 100, &z3, &error));
    memcpy(script, "stop\n(echo \"x\")\n", 16);
    CHECK(smt_solve(&z3, script, big, &out) == SMT_SAT);
    smt_solver_stop(&z3);
    arena_destroy(arena);
}

int main(void) {
    if (mkdtemp(dir) == nullptr) {
        return 1;
    }
    snprintf(path, sizeof path, "%s/z3", dir);
    const char *old = getenv("PATH");
    char *saved = strdup(old != nullptr ? old : "");
    RUN(test_model_values);
    /* Nothing but the fake can be found by name; `sleep` runs by $PATH. */
    setenv("PATH", dir, 1);
    RUN(test_start);
    char with_dir[4096];
    snprintf(with_dir, sizeof with_dir, "%s:%s", dir, saved != nullptr ? saved : "");
    setenv("PATH", with_dir, 1);
    RUN(test_solve);
    RUN(test_one_process);
    RUN(test_large_scripts);
    free(saved);
    (void)fake_starts(path);
    (void)unlink(path);
    (void)rmdir(dir);
    return test_failures != 0;
}
