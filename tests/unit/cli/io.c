/*
 * tests/unit/cli/io.c - Unit tests for src/cli/io.c.
 */

#include <string.h>

#include "base/arena.h"
#include "cli/internal.h"
#include "test.h"

static void test_parse_u64_and_default_output(void) {
    uint64_t v = 0;
    CHECK(xo_cli_parse_u64_arg("42", false, &v) && v == 42);
    CHECK(!xo_cli_parse_u64_arg("0", false, &v));
    CHECK(xo_cli_parse_u64_arg("0", true, &v) && v == 0);
    CHECK(!xo_cli_parse_u64_arg("abc", true, &v));
    CHECK(!xo_cli_parse_u64_arg("-1", true, &v));

    arena_t *arena = arena_create(4096);
    REQUIRE(arena != nullptr);
    const char *out = xo_cli_default_output_name(arena, "dir/hello.xo");
    REQUIRE(out != nullptr);
    CHECK(strcmp(out, "hello") == 0);
    arena_destroy(arena);
}

int main(void) {
    RUN(test_parse_u64_and_default_output);
    return test_failures != 0;
}
