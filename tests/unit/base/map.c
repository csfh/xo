/*
 * tests/unit/base/map.c - Tests for base/map and the base/str helpers it uses.
 */

#include <stdio.h>
#include <string.h>

#include "base/arena.h"
#include "base/map.h"
#include "base/str.h"
#include "test.h"

static void test_str_helpers(void) {
    str_t s = STR("hello world");
    CHECK(s.len == 11);
    CHECK(str_eq(s, str_from_cstr("hello world")));
    CHECK(str_eq_cstr(str_slice(s, 6, 11), "world"));
    CHECK(str_eq_cstr(str_slice(s, 6, 100), "world"));
    CHECK(str_slice(s, 8, 3).len == 0);
    CHECK(!str_eq(STR("abc"), STR("abd")));
    CHECK(!str_eq(STR("abc"), STR("ab")));
    CHECK(str_eq(str_from_cstr(NULL), STR("")));
    CHECK(str_hash(STR("abc")) == str_hash(str_slice(STR("xabcx"), 1, 4)));
    CHECK(str_hash(STR("abc")) != str_hash(STR("acb")));
    /* FNV-1a 64-bit reference vectors. */
    CHECK(str_hash(STR("")) == UINT64_C(0xcbf29ce484222325));
    CHECK(str_hash(STR("a")) == UINT64_C(0xaf63dc4c8601ec8c));
    CHECK(str_hash(STR("foobar")) == UINT64_C(0x85944171f73967e8));
}

static void test_str_dup(void) {
    arena_t *arena = arena_create(64);
    REQUIRE(arena != NULL);

    /* Non-NUL-terminated sub-slice copied and NUL-terminated. */
    char buf[] = "xxhello_worldxx";
    str_t slice = str_slice(str_from_cstr(buf), 2, 7);
    str_t dup = str_dup(arena, slice);
    REQUIRE(dup.ptr != NULL);
    CHECK(dup.len == 5);
    CHECK(dup.ptr != slice.ptr);
    CHECK(dup.ptr[dup.len] == '\0');
    CHECK(strcmp(dup.ptr, "hello") == 0);

    /* Mutating the source buffer does not affect the copy. */
    memset(buf, 'Z', sizeof(buf) - 1);
    CHECK(str_eq_cstr(dup, "hello"));

    /* Empty slice with NULL ptr yields a valid empty NUL-terminated string. */
    str_t empty = str_dup(arena, (str_t){ .ptr = NULL, .len = 0 });
    REQUIRE(empty.ptr != NULL);
    CHECK(empty.len == 0);
    CHECK(empty.ptr[0] == '\0');

    /* Invalid inputs fail cleanly. */
    str_t bad_arena = str_dup(NULL, STR("abc"));
    CHECK(bad_arena.ptr == NULL && bad_arena.len == 0);
    str_t bad_slice = str_dup(arena, (str_t){ .ptr = NULL, .len = 5 });
    CHECK(bad_slice.ptr == NULL && bad_slice.len == 0);

    /* OOM failure returns {NULL, 0}. */
    arena_t *tiny = arena_create(16);
    REQUIRE(tiny != NULL);
    REQUIRE(arena_alloc(tiny, 16) != NULL);
    arena_test_fail_after(0);
    str_t oom = str_dup(tiny, STR("overflow"));
    CHECK(oom.ptr == NULL && oom.len == 0);

    arena_destroy(tiny);
    arena_destroy(arena);
}

static const str_t keywords[] = { STR_INIT("while"), STR_INIT("match") };

static void test_str_static_init(void) {
    CHECK(str_eq_cstr(keywords[0], "while"));
    CHECK(keywords[1].len == 5);
}

static void test_empty_map(void) {
    arena_t *arena = arena_create(256);
    REQUIRE(arena != NULL);

    map_t map;
    map_init(&map, arena);
    CHECK(map.len == 0);
    CHECK(map_get(&map, STR("missing")) == NULL);
    CHECK(!map_has(&map, STR("missing")));

    size_t it = 0;
    CHECK(!map_next(&map, &it, NULL, NULL));

    arena_destroy(arena);
}

static void test_put_get_overwrite(void) {
    arena_t *arena = arena_create(256);
    REQUIRE(arena != NULL);

    map_t map;
    map_init(&map, arena);

    int one = 1, two = 2, three = 3;
    REQUIRE(map_put(&map, STR("one"), &one));
    REQUIRE(map_put(&map, STR("two"), &two));
    CHECK(map.len == 2);
    CHECK(map_get(&map, STR("one")) == &one);
    CHECK(map_get(&map, STR("two")) == &two);
    CHECK(map_get(&map, STR("three")) == NULL);

    /* Overwriting replaces the value without adding an entry. */
    REQUIRE(map_put(&map, STR("one"), &three));
    CHECK(map.len == 2);
    CHECK(map_get(&map, STR("one")) == &three);

    /* NULL values are distinguishable from misses through map_lookup(). */
    REQUIRE(map_put(&map, STR("nothing"), NULL));
    void *out = &one;
    CHECK(map_lookup(&map, STR("nothing"), &out));
    CHECK(out == NULL);
    CHECK(!map_lookup(&map, STR("absent"), &out));

    /* The empty string is a valid key. */
    REQUIRE(map_put(&map, STR(""), &two));
    CHECK(map_get(&map, STR("")) == &two);

    arena_destroy(arena);
}

static void test_keys_are_copied(void) {
    arena_t *arena = arena_create(256);
    REQUIRE(arena != NULL);

    map_t map;
    map_init(&map, arena);

    /* Insert from a slice of a mutable buffer, as a lexer would. */
    char source[] = "let counter = 1";
    str_t key = str_slice(str_from_cstr(source), 4, 11);
    int value = 7;
    REQUIRE(map_put(&map, key, &value));

    memset(source, 'x', sizeof(source) - 1);
    CHECK(map_get(&map, STR("counter")) == &value);

    size_t it = 0;
    str_t stored;
    REQUIRE(map_next(&map, &it, &stored, NULL));
    CHECK(stored.ptr != key.ptr);
    CHECK(stored.ptr[stored.len] == '\0');

    arena_destroy(arena);
}

static void test_bucket_15_collision_and_wraparound(void) {
    arena_t *arena = arena_create(1024);
    REQUIRE(arena != NULL);

    /* Find 4 distinct keys that all land on bucket 15 (cap - 1 for cap == 16). */
    char keys[4][16];
    int found = 0;
    for (int i = 0; found < 4 && i < 10000; i++) {
        int n = snprintf(keys[found], sizeof(keys[found]), "w%d", i);
        str_t s = { .ptr = keys[found], .len = (size_t)n };
        if ((str_hash(s) & 15) == 15) {
            found++;
        }
    }
    REQUIRE(found == 4);

    map_t map;
    map_init(&map, arena);
    int vals[4] = { 10, 20, 30, 40 };

    REQUIRE(map_put(&map, str_from_cstr(keys[0]), &vals[0]));
    REQUIRE(map_put(&map, str_from_cstr(keys[1]), &vals[1]));
    REQUIRE(map_put(&map, str_from_cstr(keys[2]), &vals[2]));

    REQUIRE(map.cap == 16);
    CHECK(map.len == 3);
    /* Verify linear probe wrapped around from slot 15 -> 0 -> 1. */
    CHECK(str_eq_cstr(map.entries[15].key, keys[0]));
    CHECK(str_eq_cstr(map.entries[0].key, keys[1]));
    CHECK(str_eq_cstr(map.entries[1].key, keys[2]));

    CHECK(map_get(&map, str_from_cstr(keys[0])) == &vals[0]);
    CHECK(map_get(&map, str_from_cstr(keys[1])) == &vals[1]);
    CHECK(map_get(&map, str_from_cstr(keys[2])) == &vals[2]);
    CHECK(!map_has(&map, str_from_cstr(keys[3])));

    /* Overwriting a wrapped entry updates in place without growing len. */
    REQUIRE(map_put(&map, str_from_cstr(keys[1]), &vals[3]));
    CHECK(map.len == 3);
    CHECK(map_get(&map, str_from_cstr(keys[1])) == &vals[3]);

    arena_destroy(arena);
}

static void test_map_put_oom_leaves_map_unchanged(void) {
    /* Case 1: Key-copy OOM on an existing map leaves it untouched. */
    {
        size_t table16 = 16 * sizeof(map_entry_t);
        arena_t *arena = arena_create(table16);
        REQUIRE(arena != NULL);

        map_t map;
        map_init(&map, arena);
        int v1 = 1, v2 = 2;
        /* Key 1 goes in block 0; table16 fills a dedicated exact-sized block 1. */
        REQUIRE(map_put(&map, STR("k1"), &v1));
        map_entry_t *entries_before = map.entries;

        /* Next key copy needs a new block (block 1 is 100% full) and fails. */
        arena_test_fail_after(0);
        CHECK(!map_put(&map, STR("k2"), &v2));

        CHECK(map.entries == entries_before);
        CHECK(map.len == 1);
        CHECK(map.cap == 16);
        CHECK(map_get(&map, STR("k1")) == &v1);
        CHECK(!map_has(&map, STR("k2")));

        arena_destroy(arena);
    }

    /* Case 2: Initial table-grow OOM after key copy succeeds leaves map empty. */
    {
        arena_t *arena = arena_create(64);
        REQUIRE(arena != NULL);

        map_t map;
        map_init(&map, arena);
        int v1 = 1;

        /* Key "first" (6 bytes) fits in block 0; initial table (16 entries)
           cannot fit in 64 bytes and triggers arena_block_create -> OOM. */
        arena_test_fail_after(0);
        CHECK(!map_put(&map, STR("first"), &v1));

        CHECK(map.entries == NULL);
        CHECK(map.len == 0);
        CHECK(map.cap == 0);
        CHECK(!map_has(&map, STR("first")));

        arena_destroy(arena);
    }

    /* Case 3: Rehash table-grow OOM (16 -> 32) after key copy succeeds leaves
       all 12 existing entries intact. */
    {
        size_t table16 = 16 * sizeof(map_entry_t);
        arena_t *arena = arena_create(table16);
        REQUIRE(arena != NULL);

        map_t map;
        map_init(&map, arena);
        int vals[13];
        char buf[16];
        for (int i = 0; i < 12; i++) {
            vals[i] = i;
            int n = snprintf(buf, sizeof(buf), "k%d", i);
            REQUIRE(map_put(&map, (str_t){ .ptr = buf, .len = (size_t)n }, &vals[i]));
        }
        REQUIRE(map.len == 12);
        REQUIRE(map.cap == 16);
        map_entry_t *entries_before = map.entries;

        /* Key "k12" fits in the current block; growing to 32 entries exceeds
           `table16` and triggers arena_block_create -> OOM. */
        vals[12] = 12;
        arena_test_fail_after(0);
        CHECK(!map_put(&map, STR("k12"), &vals[12]));

        CHECK(map.entries == entries_before);
        CHECK(map.len == 12);
        CHECK(map.cap == 16);
        CHECK(!map_has(&map, STR("k12")));
        for (int i = 0; i < 12; i++) {
            int n = snprintf(buf, sizeof(buf), "k%d", i);
            CHECK(map_get(&map, (str_t){ .ptr = buf, .len = (size_t)n }) == &vals[i]);
        }

        /* Retrying after OOM clears succeeds and grows the table. */
        REQUIRE(map_put(&map, STR("k12"), &vals[12]));
        CHECK(map.len == 13);
        CHECK(map.cap == 32);
        CHECK(map_get(&map, STR("k12")) == &vals[12]);

        arena_destroy(arena);
    }
}

static void test_many_keys_rehash(void) {
    enum { COUNT = 5000 };
    arena_t *arena = arena_create(4096);
    REQUIRE(arena != NULL);

    map_t map;
    map_init(&map, arena);

    static int values[COUNT];
    char buf[32];
    for (int i = 0; i < COUNT; i++) {
        values[i] = i;
        int n = snprintf(buf, sizeof(buf), "key_%d", i);
        REQUIRE(map_put(&map, (str_t){ .ptr = buf, .len = (size_t)n }, &values[i]));
    }
    CHECK(map.len == COUNT);
    CHECK(map.cap >= COUNT);
    CHECK((map.cap & (map.cap - 1)) == 0);
    CHECK(map.len * 4 <= map.cap * 3);

    for (int i = 0; i < COUNT; i++) {
        int n = snprintf(buf, sizeof(buf), "key_%d", i);
        int *found = map_get(&map, (str_t){ .ptr = buf, .len = (size_t)n });
        REQUIRE(found != NULL);
        CHECK(*found == i);
    }
    CHECK(!map_has(&map, STR("key_5000")));
    CHECK(!map_has(&map, STR("key_")));

    /* Iteration visits every entry exactly once. */
    static bool seen[COUNT];
    memset(seen, 0, sizeof(seen));
    size_t it = 0, visited = 0;
    str_t key;
    void *value;
    while (map_next(&map, &it, &key, &value)) {
        int index = *(int *)value;
        REQUIRE(index >= 0 && index < COUNT);
        CHECK(!seen[index]);
        seen[index] = true;
        int n = snprintf(buf, sizeof(buf), "key_%d", index);
        CHECK(str_eq(key, (str_t){ .ptr = buf, .len = (size_t)n }));
        visited++;
    }
    CHECK(visited == COUNT);

    arena_destroy(arena);
}

int main(void) {
    RUN(test_str_helpers);
    RUN(test_str_dup);
    RUN(test_str_static_init);
    RUN(test_empty_map);
    RUN(test_put_get_overwrite);
    RUN(test_keys_are_copied);
    RUN(test_bucket_15_collision_and_wraparound);
    RUN(test_map_put_oom_leaves_map_unchanged);
    RUN(test_many_keys_rehash);
    return test_failures == 0 ? 0 : 1;
}
