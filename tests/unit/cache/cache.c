/*
 * tests/unit/cache/cache.c - Unit tests for src/cache/cache.c.
 */

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "base/arena.h"
#include "base/blake3.h"
#include "cache/cache.h"
#include "test.h"

static void test_cache_put_get_stats_clear(void) {
    char tmpl[] = "/tmp/xo_unit_cache_XXXXXX";
    char *dir = mkdtemp(tmpl);
    REQUIRE(dir != nullptr);
    REQUIRE(setenv("XO_CACHE_DIR", dir, 1) == 0);
    unsetenv("XO_NO_CACHE");

    arena_t *arena = arena_create(64 * 1024);
    REQUIRE(arena != nullptr);

    uint8_t key[XO_BLAKE3_OUT_LEN];
    xo_blake3_hash((const uint8_t *)"fn-a", 4, key);

    const char payload[] = "FAKE_OBJ_BYTES";
    CHECK(xo_cache_put_fn(arena, key, (const uint8_t *)payload, sizeof(payload)));

    const char *got_path = nullptr;
    const uint8_t *got = nullptr;
    size_t got_len = 0;
    CHECK(xo_cache_get_fn(arena, key, &got_path, &got, &got_len));
    REQUIRE(got != nullptr && got_path != nullptr);
    CHECK(got_len == sizeof(payload));
    CHECK(memcmp(got, payload, sizeof(payload)) == 0);

    uint8_t hs_key[XO_BLAKE3_OUT_LEN];
    xo_blake3_hash((const uint8_t *)"hs-a", 4, hs_key);
    CHECK(xo_cache_put_hs(arena, hs_key, (const uint8_t *)payload, sizeof(payload)));

    xo_cache_stats_t st = xo_cache_stats(arena);
    CHECK(st.available);
    CHECK(st.entries == 2); /* 1 fn + 1 hs */

    CHECK(xo_cache_clear(arena) >= 2);
    st = xo_cache_stats(arena);
    CHECK(st.entries == 0);

    arena_destroy(arena);
    unsetenv("XO_CACHE_DIR");
    (void)rmdir(dir);
}

static void test_cache_disabled_via_env(void) {
    REQUIRE(setenv("XO_NO_CACHE", "1", 1) == 0);
    arena_t *arena = arena_create(4096);
    REQUIRE(arena != nullptr);
    CHECK(xo_cache_dir(arena) == nullptr);
    arena_destroy(arena);
    unsetenv("XO_NO_CACHE");
}

/* A proof is an entry that says only that it is there. */
static void test_cache_proofs(void) {
    char tmpl[] = "/tmp/xo_unit_proof_XXXXXX";
    char *dir = mkdtemp(tmpl);
    REQUIRE(dir != nullptr);
    REQUIRE(setenv("XO_CACHE_DIR", dir, 1) == 0);
    unsetenv("XO_NO_CACHE");
    arena_t *arena = arena_create(64 * 1024);
    REQUIRE(arena != nullptr);

    uint8_t key[XO_BLAKE3_OUT_LEN];
    xo_blake3_hash((const uint8_t *)"proof-a", 7, key);
    CHECK(!xo_cache_has_proof(arena, key));
    CHECK(xo_cache_put_proof(arena, key));
    CHECK(xo_cache_has_proof(arena, key));
    /* It is not an object, and the object namespaces do not see it. */
    CHECK(!xo_cache_get_fn(arena, key, nullptr, nullptr, nullptr));
    xo_cache_stats_t st = xo_cache_stats(arena);
    CHECK(st.entries == 1);
    CHECK(xo_cache_clear(arena) == 1);
    CHECK(!xo_cache_has_proof(arena, key));

    unsetenv("XO_CACHE_DIR");
    (void)rmdir(dir);
    arena_destroy(arena);
}

int main(void) {
    RUN(test_cache_proofs);
    RUN(test_cache_put_get_stats_clear);
    RUN(test_cache_disabled_via_env);
    return test_failures != 0;
}
