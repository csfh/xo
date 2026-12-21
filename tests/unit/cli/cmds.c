/*
 * tests/unit/cli/cmds.c - Unit tests for src/cli/cmds.c.
 */

#include <stdlib.h>
#include <unistd.h>

#include "cli/internal.h"
#include "test.h"

static void test_cmd_cache_stats_isolated(void) {
    char tmpl[] = "/tmp/xo_unit_cmd_XXXXXX";
    char *dir = mkdtemp(tmpl);
    REQUIRE(dir != nullptr);
    REQUIRE(setenv("XO_CACHE_DIR", dir, 1) == 0);
    char *argv[] = {"stats"};
    CHECK(xo_cli_cmd_cache(1, argv) == 0);
    char *bad[] = {"bogus"};
    CHECK(xo_cli_cmd_cache(1, bad) != 0);
    unsetenv("XO_CACHE_DIR");
    (void)rmdir(dir);
}

int main(void) {
    RUN(test_cmd_cache_stats_isolated);
    return test_failures != 0;
}
