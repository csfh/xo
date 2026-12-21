/*
 * tests/unit/cli/run.c - Unit tests for src/cli/run.c.
 */

#include "cli/internal.h"
#include "test.h"

static void test_cmd_run_missing_file_fails(void) {
    char *argv[] = {"/tmp/xo_definitely_missing_unit_file.xo"};
    CHECK(xo_cli_cmd_llvm("run", true, 1, argv) != 0);
}

static void test_cmd_bench_rejects_bad_flag(void) {
    char *argv[] = {"--unknown-flag"};
    CHECK(xo_cli_cmd_bench(1, argv) != 0);
}

int main(void) {
    RUN(test_cmd_run_missing_file_fails);
    RUN(test_cmd_bench_rejects_bad_flag);
    return test_failures != 0;
}
