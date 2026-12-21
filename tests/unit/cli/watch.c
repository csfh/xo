/*
 * tests/unit/cli/watch.c - Unit tests for src/cli/watch.c.
 */

#include "cli/internal.h"
#include "test.h"

static void test_cmd_run_watch_missing_file_fails(void) {
    CHECK(xo_cli_cmd_run_watch("/tmp/xo_definitely_missing_watch_file.xo", false) != 0);
}

int main(void) {
    RUN(test_cmd_run_watch_missing_file_fails);
    return test_failures != 0;
}
