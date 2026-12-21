/*
 * tests/unit/modules/loader/io.c - Unit tests for src/modules/loader/io.c.
 */

#include <string.h>

#include "base/arena.h"
#include "modules/loader/internal.h"
#include "test.h"

static void test_mod_io_helpers(void) {
    arena_t *arena = arena_create(16 * 1024);
    REQUIRE(arena != nullptr);

    char *msg = mod_fmt_arena(arena, "mod %d %s", 3, "ok");
    REQUIRE(msg != nullptr);
    CHECK(strcmp(msg, "mod 3 ok") == 0);

    char *dir = mod_dirname_dup(arena, "/a/b/c.xo");
    REQUIRE(dir != nullptr);
    CHECK(strcmp(dir, "/a/b") == 0);

    module_graph_t g = {.arena = arena, .ok = true};
    mod_file_t mf = {0};
    CHECK(mod_parse_one_file(&g, "inline.xo", STR("$ x = 1\n"), &mf));
    CHECK(mf.ast.nodes.len > 0);
    arena_destroy(arena);
}

int main(void) {
    RUN(test_mod_io_helpers);
    return test_failures != 0;
}
