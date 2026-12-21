/*
 * tests/unit/base/arena.c - Tests for base/arena.
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "base/arena.h"
#include "test.h"

static bool is_aligned(const void *p) {
    return (uintptr_t)p % alignof(max_align_t) == 0;
}

static void test_create_rejects_zero_capacity(void) {
    CHECK(arena_create(0) == NULL);
    CHECK(arena_alloc(NULL, 8) == NULL);
}

static void test_null_safety(void) {
    arena_reset(NULL);
    arena_destroy(NULL);
    CHECK(arena_alloc_zeroed(NULL, 8) == NULL);
}

static void test_zero_size_alloc_returns_null(void) {
    arena_t *arena = arena_create(64);
    REQUIRE(arena != NULL);
    CHECK(arena_alloc(arena, 0) == NULL);
    arena_destroy(arena);
}

static void test_alignment(void) {
    /* Small capacity so the odd sizes also cross block boundaries. */
    arena_t *arena = arena_create(100);
    REQUIRE(arena != NULL);

    const size_t sizes[] = { 1, 3, 7, 8, 13, 16, 17, 31, 33, 64, 99, 100, 101, 255 };
    for (int round = 0; round < 4; round++) {
        for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
            unsigned char *p = arena_alloc(arena, sizes[i]);
            REQUIRE(p != NULL);
            CHECK(is_aligned(p));
            memset(p, 0xAB, sizes[i]);
        }
    }

    arena_destroy(arena);
}

static void test_growth_keeps_pointers_stable(void) {
    enum { CAP = 64, SIZE = 24, COUNT = 32 };
    arena_t *arena = arena_create(CAP);
    REQUIRE(arena != NULL);

    unsigned char *ptrs[COUNT];
    for (int i = 0; i < COUNT; i++) {
        ptrs[i] = arena_alloc(arena, SIZE);
        REQUIRE(ptrs[i] != NULL);
        memset(ptrs[i], i, SIZE);
    }

    /* Growth chains new blocks, so earlier allocations keep their bytes. */
    for (int i = 0; i < COUNT; i++) {
        for (int j = 0; j < SIZE; j++) {
            CHECK(ptrs[i][j] == (unsigned char)i);
        }
    }

    /* No two allocations may overlap. Cast to uintptr_t to avoid UB on distinct blocks. */
    for (int i = 0; i < COUNT; i++) {
        for (int j = i + 1; j < COUNT; j++) {
            uintptr_t a = (uintptr_t)ptrs[i];
            uintptr_t b = (uintptr_t)ptrs[j];
            CHECK(a + SIZE <= b || b + SIZE <= a);
        }
    }

    arena_destroy(arena);
}

static void test_oversized_allocation(void) {
    enum { CAP = 64, BIG = CAP * 10 + 3 };
    arena_t *arena = arena_create(CAP);
    REQUIRE(arena != NULL);

    unsigned char *small = arena_alloc(arena, 16);
    REQUIRE(small != NULL);
    memset(small, 0x11, 16);

    /* Writing every byte lets ASan catch a block that is too short. */
    unsigned char *big = arena_alloc(arena, BIG);
    REQUIRE(big != NULL);
    CHECK(is_aligned(big));
    memset(big, 0x22, BIG);

    unsigned char *after = arena_alloc(arena, 16);
    REQUIRE(after != NULL);
    memset(after, 0x33, 16);

    for (int i = 0; i < 16; i++) {
        CHECK(small[i] == 0x11);
        CHECK(after[i] == 0x33);
    }
    for (int i = 0; i < BIG; i++) {
        CHECK(big[i] == 0x22);
    }

    arena_destroy(arena);
}

static void test_reset_reuses_blocks(void) {
    enum { CAP = 128, COUNT = 12 };
    const size_t sizes[COUNT] = { 40, 40, 40, 500, 8, 120, 1, 64, 64, 300, 16, 90 };

    arena_t *arena = arena_create(CAP);
    REQUIRE(arena != NULL);

    void *first[COUNT];
    for (int i = 0; i < COUNT; i++) {
        first[i] = arena_alloc(arena, sizes[i]);
        REQUIRE(first[i] != NULL);
    }

    /* Replaying the same sequence after reset must hand back the same
       addresses: the retained blocks are reused instead of reallocated. */
    for (int pass = 0; pass < 3; pass++) {
        arena_reset(arena);
        for (int i = 0; i < COUNT; i++) {
            void *p = arena_alloc(arena, sizes[i]);
            CHECK(p == first[i]);
        }
    }

    arena_destroy(arena);
}

static void test_reset_then_larger_alloc(void) {
    enum { CAP = 64, BIG = 256 };
    arena_t *arena = arena_create(CAP);
    REQUIRE(arena != NULL);

    /* Fill block 0 partially, then append an oversized block 1. */
    void *p0 = arena_alloc(arena, 16);
    REQUIRE(p0 != NULL);
    void *big1 = arena_alloc(arena, BIG);
    REQUIRE(big1 != NULL);

    /* Oversized alloc must not advance `current` onto the full block 1, so a
       follow-up small allocation still reuses remaining space in block 0. */
    arena_test_fail_after(0);
    void *p0_second = arena_alloc(arena, 16);
    arena_test_fail_after(-1);
    REQUIRE(p0_second != NULL);

    /* Reset and allocate an oversized chunk first: it must reuse block 1
       without advancing `current` past the empty retained block 0. */
    arena_reset(arena);
    arena_test_fail_after(0);
    void *big2 = arena_alloc(arena, 200);
    void *reused_p0 = arena_alloc(arena, 32);
    arena_test_fail_after(-1);

    CHECK(big2 == big1);
    CHECK(reused_p0 == p0);

    arena_destroy(arena);
}

static void test_arena_new_zeroes_reused_memory(void) {
    typedef struct {
        int a;
        double b;
        void *c;
        char name[40];
    } thing_t;

    arena_t *arena = arena_create(256);
    REQUIRE(arena != NULL);

    unsigned char *dirty = arena_alloc(arena, 256);
    REQUIRE(dirty != NULL);
    memset(dirty, 0xFF, 256);

    arena_reset(arena);

    thing_t *thing = arena_new(arena, thing_t);
    REQUIRE(thing != NULL);
    CHECK((void *)thing == (void *)dirty);
    CHECK(is_aligned(thing));

    const unsigned char *bytes = (const unsigned char *)thing;
    for (size_t i = 0; i < sizeof(*thing); i++) {
        CHECK(bytes[i] == 0);
    }

    arena_destroy(arena);
}

static void test_strdup(void) {
    arena_t *arena = arena_create(16);
    REQUIRE(arena != NULL);

    char source[] = "hello, arena world";
    char *copy = arena_strdup(arena, source);
    REQUIRE(copy != NULL);
    CHECK(copy != source);
    CHECK(strcmp(copy, "hello, arena world") == 0);

    /* The copy is independent of the source. */
    source[0] = 'J';
    CHECK(copy[0] == 'h');

    char *empty = arena_strdup(arena, "");
    REQUIRE(empty != NULL);
    CHECK(empty[0] == '\0');

    char *prefix = arena_strndup(arena, "identifier rest", 10);
    REQUIRE(prefix != NULL);
    CHECK(strcmp(prefix, "identifier") == 0);

    CHECK(arena_strdup(arena, NULL) == NULL);
    CHECK(arena_strdup(NULL, "x") == NULL);

    /* arena_strndup edge cases. */
    char *null_empty = arena_strndup(arena, NULL, 0);
    REQUIRE(null_empty != NULL);
    CHECK(null_empty[0] == '\0');
    CHECK(arena_strndup(arena, NULL, 5) == NULL);
    CHECK(arena_strndup(arena, "x", SIZE_MAX) == NULL);
    CHECK(arena_strndup(NULL, "x", 1) == NULL);

    arena_destroy(arena);
}

static void test_oom_growth_leaves_arena_intact(void) {
    /* Fail both arena_create() handle allocation and initial block allocation. */
    arena_test_fail_after(0);
    CHECK(arena_create(64) == NULL);

    arena_test_fail_after(1);
    CHECK(arena_create(64) == NULL);

    arena_t *arena = arena_create(64);
    REQUIRE(arena != NULL);

    unsigned char *first = arena_alloc(arena, 32);
    REQUIRE(first != NULL);
    memset(first, 0x5A, 32);

    /* Trigger block growth under injected OOM. */
    arena_test_fail_after(0);
    CHECK(arena_alloc(arena, 64) == NULL);

    /* Existing data and remaining capacity in the initial block stay valid. */
    for (int i = 0; i < 32; i++) {
        CHECK(first[i] == 0x5A);
    }
    unsigned char *small = arena_alloc(arena, 8);
    REQUIRE(small != NULL);
    memset(small, 0x3C, 8);

    /* Subsequent growth succeeds once the injected failure has been consumed. */
    unsigned char *grown = arena_alloc(arena, 64);
    REQUIRE(grown != NULL);
    memset(grown, 0x7E, 64);
    for (int i = 0; i < 32; i++) {
        CHECK(first[i] == 0x5A);
    }

    arena_destroy(arena);
}

int main(void) {
    RUN(test_create_rejects_zero_capacity);
    RUN(test_null_safety);
    RUN(test_zero_size_alloc_returns_null);
    RUN(test_alignment);
    RUN(test_growth_keeps_pointers_stable);
    RUN(test_oversized_allocation);
    RUN(test_reset_reuses_blocks);
    RUN(test_reset_then_larger_alloc);
    RUN(test_arena_new_zeroes_reused_memory);
    RUN(test_strdup);
    RUN(test_oom_growth_leaves_arena_intact);
    return test_failures == 0 ? 0 : 1;
}
