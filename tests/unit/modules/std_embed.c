/*
 * tests/unit/modules/std_embed.c - Unit tests for src/modules/std_embed.c.
 */

#include <string.h>

#include "base/arena.h"
#include "modules/std_embed.h"
#include "test.h"

static void test_embedded_std_modules_present(void) {
    arena_t *arena = arena_create(16 * 1024);
    REQUIRE(arena != nullptr);
    str_t src = {0};
    const char *path = nullptr;

    CHECK(std_lookup_module(arena, STR("std/io"), &src, &path));
    CHECK(src.len > 0 && path != nullptr);

    CHECK(std_lookup_module(arena, STR("std/time"), &src, &path));
    CHECK(src.len > 0 && strstr(src.ptr, "sleep_ms") != nullptr);

    CHECK(std_lookup_module(arena, STR("std/collections/map"), &src, &path));
    CHECK(src.len > 0 && strstr(src.ptr, "from_indexed") != nullptr);

    CHECK(std_lookup_module(arena, STR("std/os"), &src, &path));
    CHECK(src.len > 0 && strstr(src.ptr, "args") != nullptr);

    CHECK(std_lookup_module(arena, STR("std/fs"), &src, &path));
    CHECK(src.len > 0 && strstr(src.ptr, "read_upto") != nullptr);

    CHECK(std_lookup_module(arena, STR("std/regex"), &src, &path));
    CHECK(src.len > 0 && strstr(src.ptr, "find_all") != nullptr);

    CHECK(!std_lookup_module(arena, STR("std/does_not_exist"), &src, &path));
    arena_destroy(arena);
}

int main(void) {
    RUN(test_embedded_std_modules_present);
    return test_failures != 0;
}
