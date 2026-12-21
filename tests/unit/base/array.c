/*
 * tests/unit/base/array.c - Tests for base/array.
 */

#include <stddef.h>

#include "base/arena.h"
#include "base/array.h"
#include "base/str.h"
#include "test.h"

typedef array_t(int) int_array_t;
typedef array_t(str_t) str_array_t;

static void test_zero_value_is_empty(void) {
    int_array_t xs = {};
    CHECK(xs.len == 0);
    CHECK(xs.cap == 0);
    CHECK(xs.items == NULL);
}

static void test_push_grows_and_keeps_contents(void) {
    arena_t *arena = arena_create(64);
    REQUIRE(arena != NULL);

    int_array_t xs = {};
    size_t grows = 0;
    for (int i = 0; i < 1000; i++) {
        size_t cap_before = xs.cap;
        REQUIRE(array_push(arena, &xs, i * 3));
        if (xs.cap != cap_before) {
            grows++;
        }
        CHECK(xs.len <= xs.cap);
    }

    CHECK(xs.len == 1000);
    CHECK(grows >= 5);
    for (int i = 0; i < 1000; i++) {
        CHECK(xs.items[i] == i * 3);
    }
    CHECK(array_last(&xs) == 999 * 3);

    arena_destroy(arena);
}

static void test_reserve(void) {
    arena_t *arena = arena_create(64);
    REQUIRE(arena != NULL);

    int_array_t xs = {};
    REQUIRE(array_reserve(arena, &xs, 100));
    CHECK(xs.cap >= 100);
    CHECK(xs.len == 0);

    /* Pushing within the reserved capacity never moves the buffer. */
    int *items = xs.items;
    for (int i = 0; i < 100; i++) {
        REQUIRE(array_push(arena, &xs, i));
    }
    CHECK(xs.items == items);

    /* Reserving less than the capacity is a no-op. */
    size_t cap = xs.cap;
    CHECK(array_reserve(arena, &xs, 10));
    CHECK(xs.cap == cap);
    CHECK(xs.items == items);

    arena_destroy(arena);
}

static void test_reserve_overflow_leaves_array_unchanged(void) {
    arena_t *arena = arena_create(64);
    REQUIRE(arena != NULL);

    int_array_t xs = {};
    REQUIRE(array_push(arena, &xs, 7));
    int *items = xs.items;
    size_t cap = xs.cap;

    CHECK(!array_reserve(arena, &xs, SIZE_MAX));
    CHECK(xs.items == items);
    CHECK(xs.cap == cap);
    CHECK(xs.len == 1);
    CHECK(xs.items[0] == 7);

    arena_destroy(arena);
}

static void test_pop_and_clear(void) {
    arena_t *arena = arena_create(64);
    REQUIRE(arena != NULL);

    int_array_t xs = {};
    for (int i = 1; i <= 3; i++) {
        REQUIRE(array_push(arena, &xs, i));
    }
    CHECK(array_pop(&xs) == 3);
    CHECK(array_pop(&xs) == 2);
    CHECK(xs.len == 1);

    array_last(&xs) = 42;
    CHECK(xs.items[0] == 42);

    size_t cap = xs.cap;
    array_clear(&xs);
    CHECK(xs.len == 0);
    CHECK(xs.cap == cap);

    arena_destroy(arena);
}

static void test_push_own_length(void) {
    arena_t *arena = arena_create(64);
    REQUIRE(arena != NULL);

    /* The value expression may read `len`; it sees the length before the push. */
    array_t(size_t) xs = {};
    for (int i = 0; i < 20; i++) {
        REQUIRE(array_push(arena, &xs, xs.len));
    }
    for (size_t i = 0; i < xs.len; i++) {
        CHECK(xs.items[i] == i);
    }

    arena_destroy(arena);
}

static void test_struct_elements(void) {
    arena_t *arena = arena_create(64);
    REQUIRE(arena != NULL);

    str_array_t words = {};
    const char *names[] = { "alpha", "beta", "gamma", "delta", "epsilon",
                            "zeta", "eta", "theta", "iota", "kappa" };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        REQUIRE(array_push(arena, &words, str_from_cstr(names[i])));
    }

    CHECK(words.len == 10);
    for (size_t i = 0; i < words.len; i++) {
        CHECK(str_eq_cstr(words.items[i], names[i]));
    }

    arena_destroy(arena);
}

typedef struct {
    int depth;
    int child;
} expr_node_t;

typedef struct {
    arena_t *arena;
    array_t(expr_node_t) nodes;
    int calls;
} parser_state_t;

static expr_node_t parse_expr(parser_state_t *p, int depth) {
    p->calls++;
    int child = -1;
    if (depth > 0) {
        if (array_push(p->arena, &p->nodes, parse_expr(p, depth - 1))) {
            child = (int)p->nodes.len - 1;
        }
    }
    return (expr_node_t){ .depth = depth, .child = child };
}

static void test_push_reentrancy_and_self_reference(void) {
    arena_t *arena = arena_create(64);
    REQUIRE(arena != NULL);

    /* Re-entrant pushes where the value expression grows the same array. */
    parser_state_t p = { .arena = arena };
    REQUIRE(array_push(arena, &p.nodes, parse_expr(&p, 32)));
    CHECK(p.calls == 33);
    CHECK(p.nodes.len == 33);
    for (size_t i = 0; i < p.nodes.len; i++) {
        CHECK(p.nodes.items[i].depth == (int)i);
        CHECK(p.nodes.items[i].child == (int)i - 1);
    }

    /* Pushing an element read from `xs.items[0]` across multiple reallocations. */
    int_array_t xs = {};
    REQUIRE(array_push(arena, &xs, 12345));
    for (int i = 0; i < 64; i++) {
        REQUIRE(array_push(arena, &xs, xs.items[0]));
    }
    CHECK(xs.len == 65);
    for (size_t i = 0; i < xs.len; i++) {
        CHECK(xs.items[i] == 12345);
    }

    arena_destroy(arena);
}

static void test_push_oom_leaves_array_unchanged(void) {
    /* Exact initial block size for ARRAY_MIN_CAP (8) ints so the 9th push must grow. */
    arena_t *arena = arena_create(8 * sizeof(int));
    REQUIRE(arena != NULL);

    int_array_t xs = {};
    for (int i = 0; i < 8; i++) {
        REQUIRE(array_push(arena, &xs, i + 10));
    }
    REQUIRE(xs.len == 8);
    REQUIRE(xs.cap == 8);
    int *items_before = xs.items;

    arena_test_fail_after(0);
    CHECK(!array_push(arena, &xs, 999));

    CHECK(xs.items == items_before);
    CHECK(xs.len == 8);
    CHECK(xs.cap == 8);
    for (int i = 0; i < 8; i++) {
        CHECK(xs.items[i] == i + 10);
    }

    /* Pushing succeeds once OOM clears. */
    REQUIRE(array_push(arena, &xs, 999));
    CHECK(xs.len == 9);
    CHECK(xs.items[8] == 999);

    arena_destroy(arena);
}

int main(void) {
    RUN(test_zero_value_is_empty);
    RUN(test_push_grows_and_keeps_contents);
    RUN(test_reserve);
    RUN(test_reserve_overflow_leaves_array_unchanged);
    RUN(test_pop_and_clear);
    RUN(test_push_own_length);
    RUN(test_struct_elements);
    RUN(test_push_reentrancy_and_self_reference);
    RUN(test_push_oom_leaves_array_unchanged);
    return test_failures == 0 ? 0 : 1;
}
