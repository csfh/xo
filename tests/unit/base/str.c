/*
 * tests/unit/base/str.c - Unit tests for src/base/str.c.
 */

#include "base/arena.h"
#include "base/str.h"
#include "test.h"

static void test_str_from_cstr_and_eq(void) {
    str_t a = str_from_cstr("hello");
    str_t b = STR("hello");
    str_t c = STR("world");
    str_t empty = str_from_cstr("");
    CHECK(a.len == 5);
    CHECK(str_eq(a, b));
    CHECK(str_eq_cstr(b, "hello"));
    CHECK(!str_eq(a, c));
    CHECK(empty.len == 0);
    CHECK(!str_eq(empty, a));
}

static void test_str_slice_and_hash(void) {
    str_t s = STR("abcdef");
    CHECK(str_eq(str_slice(s, 0, 3), STR("abc")));
    CHECK(str_eq(str_slice(s, 2, 5), STR("cde")));
    CHECK(str_eq(str_slice(s, 4, 4), STR("")));
    CHECK(str_hash(STR("abc")) == str_hash(str_from_cstr("abc")));
    CHECK(str_hash(STR("abc")) != str_hash(STR("abd")));
}

static void test_str_dup_nul_terminated(void) {
    arena_t *arena = arena_create(4096);
    REQUIRE(arena != nullptr);
    str_t copy = str_dup(arena, str_slice(STR("xo-lang"), 0, 2));
    CHECK(copy.len == 2);
    CHECK(str_eq_cstr(copy, "xo"));
    CHECK(copy.ptr[2] == '\0');
    arena_destroy(arena);
}

int main(void) {
    RUN(test_str_from_cstr_and_eq);
    RUN(test_str_slice_and_hash);
    RUN(test_str_dup_nul_terminated);
    return test_failures != 0;
}
