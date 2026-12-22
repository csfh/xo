/*
 * tests/unit/main.c - Unit tests covering src/main.c CLI dispatch
 * (invokes the built xo_cli_* helpers used by main()).
 */

#include <stdio.h>
#include <string.h>

#include "cli/internal.h"
#include "test.h"

static void test_usage_lists_commands(void) {
    char buf[2048];
    FILE *fp = fmemopen(buf, sizeof buf, "w");
    REQUIRE(fp != nullptr);
    xo_cli_print_usage(fp);
    fclose(fp);
    CHECK(strstr(buf, "run ") != nullptr);
    CHECK(strstr(buf, "build ") != nullptr);
    CHECK(strstr(buf, "hash ") != nullptr);
    CHECK(strstr(buf, "cache ") != nullptr);
    CHECK(strstr(buf, "verify ") != nullptr);
    CHECK(strstr(buf, "llvm ") != nullptr);
    CHECK(strstr(buf, "version") != nullptr);
}

int main(void) {
    RUN(test_usage_lists_commands);
    return test_failures != 0;
}
