/*
 * tests/unit/runtime/heap.c - Unit tests for runtime/xo_heap.c.
 *
 * The runtime these tests link to uses plain malloc() for the sanitizers, so the
 * real allocator is compiled in here under other names.
 */

#define XO_HEAP_TEST
#define xo_heap_alloc test_alloc
#define xo_heap_free test_free
#define xo_heap_resize test_resize
#define xo_heap_leave test_leave
#include "../../../runtime/xo_heap.c"

#include "test.h"

static void test_kinds(void) {
    size_t last_size = 0;
    uint32_t last_kind = 0;
    for (size_t want = 0; want <= LARGEST; want++) {
        size_t size = want;
        uint32_t kind = kind_of(&size);
        bool grows = kind == last_kind ? size == last_size || want == 0
                                       : kind == last_kind + 1 && size > last_size;
        bool fits = size >= want && size % STEP == 0 && size - want <= STEP + want / 4;
        if (!grows || !fits || kind >= KINDS) {
            CHECK(grows);
            CHECK(fits);
            CHECK(kind < KINDS);
            return;
        }
        last_size = size;
        last_kind = kind;
    }
    CHECK(last_kind == KINDS - 1 && last_size == LARGEST);
}

static void test_reuse_and_resize(void) {
    void *a = test_alloc(100);
    test_free(a, 100);
    CHECK(test_alloc(120) == a); /* of the same kind */
    CHECK(test_resize(a, 120, 128) == a);
    memset(a, 7, 128);
    uint8_t *b = test_resize(a, 128, 4000);
    REQUIRE(b != nullptr && b != a);
    CHECK(b[0] == 7 && b[127] == 7);
    b[3999] = 9;
    b = test_resize(b, 4000, LARGEST + 1); /* now one of malloc() */
    REQUIRE(b != nullptr);
    CHECK(b[127] == 7 && b[3999] == 9);
    b = test_resize(b, LARGEST + 1, LARGEST * 2);
    CHECK(b != nullptr && b[3999] == 9);
    b = test_resize(b, LARGEST * 2, 10);
    CHECK(b != nullptr && b[9] == 7);
    test_free(b, 10);
    test_free(nullptr, 10);
}

/* Threads trade blocks through a table: each block has to hold what the thread
 * that filled it wrote, wherever it is freed. */
static constexpr size_t PLACES = 512;
static _Atomic(uint32_t *) places[PLACES];
static _Atomic(uint32_t) broken;

static size_t bytes_of(uint32_t seed) {
    return 8 + (seed % 97 == 0 ? seed % 90000 : seed % 700);
}

static void drop(uint32_t *block) {
    if (block == nullptr) {
        return;
    }
    size_t words = bytes_of(block[0]) / sizeof *block;
    for (size_t i = 1; i < words; i++) {
        if (block[i] != block[0] + i) {
            atomic_fetch_add(&broken, 1);
            break;
        }
    }
    test_free(block, bytes_of(block[0]));
}

static void *trade(void *arg) {
    uint32_t seed = (uint32_t)(uintptr_t)arg * 7919;
    for (int n = 0; n < 40000; n++) {
        seed = seed * 1664525 + 1013904223;
        uint32_t id = seed >> 8;
        uint32_t *block = test_alloc(bytes_of(id));
        for (size_t i = 0; i < bytes_of(id) / sizeof *block; i++) {
            block[i] = id + (uint32_t)i;
        }
        drop(atomic_exchange(&places[seed % PLACES], block));
    }
    test_leave();
    return nullptr;
}

static void test_threads(void) {
    pthread_t threads[8];
    for (uintptr_t round = 0; round < 2; round++) {
        for (uintptr_t i = 0; i < 8; i++) {
            REQUIRE(pthread_create(&threads[i], nullptr, trade, (void *)(i + 1)) == 0);
        }
        for (size_t i = 0; i < 8; i++) {
            CHECK(pthread_join(threads[i], nullptr) == 0);
        }
    }
    for (size_t i = 0; i < PLACES; i++) {
        drop(atomic_exchange(&places[i], nullptr));
    }
    CHECK(atomic_load(&broken) == 0);
}

int main(void) {
    RUN(test_kinds);
    RUN(test_reuse_and_resize);
    RUN(test_threads);
    return test_failures != 0;
}
