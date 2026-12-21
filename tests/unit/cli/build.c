/*
 * tests/unit/cli/build.c - Unit tests for src/cli/build.c.
 */

#include "cli/internal.h"
#include "test.h"

static void test_cmd_build_arg_validation(void) {
    char *no_args[] = {""};
    CHECK(xo_cli_cmd_build(0, no_args) != 0);
    char *missing_out[] = {"-o"};
    CHECK(xo_cli_cmd_build(1, missing_out) != 0);
    char *bad_flag[] = {"--bogus"};
    CHECK(xo_cli_cmd_build(1, bad_flag) != 0);
}

int main(void) {
    RUN(test_cmd_build_arg_validation);
    return test_failures != 0;
}
