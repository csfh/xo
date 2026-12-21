/*
 * tests/unit/modules/loader/resolve.c - Unit tests for
 * src/modules/loader/resolve.c.
 */

#include <string.h>

#include "base/arena.h"
#include "modules/loader/internal.h"
#include "test.h"

static void test_mod_find_or_create_dedupes(void) {
    arena_t *arena = arena_create(16 * 1024);
    REQUIRE(arena != nullptr);
    module_graph_t g = {.arena = arena, .ok = true};
    map_init(&g.by_key, arena);

    bool created = false;
    module_id_t a = mod_find_or_create_module(&g, "k1", "std/io", ".", true, false, false, &created);
    CHECK(created);
    module_id_t b = mod_find_or_create_module(&g, "k1", "std/io", ".", true, false, false, &created);
    CHECK(!created);
    CHECK(a == b);
    CHECK(g.modules.len == 1);
    arena_destroy(arena);
}

int main(void) {
    RUN(test_mod_find_or_create_dedupes);
    return test_failures != 0;
}
