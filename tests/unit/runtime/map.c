/*
 * tests/unit/runtime/map.c - Unit tests for runtime/xo_map.c.
 *
 * Exercises:
 *   1. SipHash-2-4 determinism, tag differentiation, and seed sensitivity.
 *   2. RC map insertion, overwrite, lookup, removal, and multi-rehash growth.
 *   3. Dead tombstone compaction in xo_map_rehash (m->used == m->len).
 *   4. Reseeding rules (succeeds when empty, rejects when non-empty).
 *   5. RC key/value drop and retain callbacks across insert, overwrite,
 *      remove, and snapshot builders (keys, values, entries).
 *   6. Region-backed maps and exact live-byte heap accounting.
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "test.h"
#include "xo_rt.h"

typedef struct i64_entry_t {
    uint64_t hash;
    uint8_t alive;
    int64_t key;
    int64_t val;
} i64_entry_t;

typedef struct i64_pair_t {
    int64_t key;
    int64_t val;
} i64_pair_t;

static bool i64_eq(const void *a, const void *b) {
    int64_t ka = 0;
    int64_t kb = 0;
    memcpy(&ka, a, sizeof ka);
    memcpy(&kb, b, sizeof kb);
    return ka == kb;
}

static uint64_t hash_i64(const xo_map_t *m, int64_t k) {
    return xo_map_siphash24(m->k0, m->k1, 1, &k, sizeof k);
}

static void test_siphash_and_seed_rules(void) {
    int64_t k = 1;
    const char *s = "1";
    uint64_t h_int = xo_map_siphash24(10, 20, 1, &k, sizeof k);
    uint64_t h_int_again = xo_map_siphash24(10, 20, 1, &k, sizeof k);
    uint64_t h_str = xo_map_siphash24(10, 20, 3, s, 1);
    uint64_t h_reseeded = xo_map_siphash24(99, 100, 1, &k, sizeof k);

    CHECK(h_int == h_int_again);
    CHECK(h_int != h_str);
    CHECK(h_int != h_reseeded);

    size_t live0 = xo_rt_mem_live();
    xo_map_t *m = xo_map_new_rc(sizeof(i64_entry_t), alignof(i64_entry_t), xo_map_drop_plain);
    REQUIRE(m != nullptr);
    CHECK(xo_map_len(m) == 0);

    CHECK(xo_map_seed(m, 0x1111ULL, 0x2222ULL) == 1);
    CHECK(m->k0 == 0x1111ULL && m->k1 == 0x2222ULL);

    int64_t key = 42;
    int64_t val = 100;
    xo_map_insert_entry(m, hash_i64(m, key), sizeof(i64_entry_t), alignof(i64_entry_t),
                        offsetof(i64_entry_t, key), &key, sizeof key,
                        offsetof(i64_entry_t, val), &val, sizeof val, i64_eq, nullptr, nullptr);
    CHECK(xo_map_len(m) == 1);

    /* Non-empty map cannot be reseeded. */
    CHECK(xo_map_seed(m, 0x3333ULL, 0x4444ULL) == 0);
    CHECK(m->k0 == 0x1111ULL && m->k1 == 0x2222ULL);

    int64_t out = 0;
    int32_t removed = xo_map_remove_entry(m, hash_i64(m, key), sizeof(i64_entry_t),
                                          offsetof(i64_entry_t, key), &key,
                                          offsetof(i64_entry_t, val), &out, sizeof out, i64_eq,
                                          nullptr);
    CHECK(removed >= 0 && out == 100);
    CHECK(xo_map_len(m) == 0);

    /* Once emptied again, reseeding succeeds. */
    CHECK(xo_map_seed(m, 0x3333ULL, 0x4444ULL) == 1);
    CHECK(m->k0 == 0x3333ULL && m->k1 == 0x4444ULL);

    xo_rc_release(m);
    CHECK(xo_rt_mem_live() == live0);
}

static void test_growth_and_tombstone_compaction(void) {
    size_t live0 = xo_rt_mem_live();
    xo_map_t *m = xo_map_new_rc(sizeof(i64_entry_t), alignof(i64_entry_t), xo_map_drop_plain);
    REQUIRE(m != nullptr);

    /* Insert 48 entries across multiple power-of-two table growths. */
    for (int64_t i = 0; i < 48; i++) {
        int64_t k = i * 7;
        int64_t v = i + 1000;
        xo_map_insert_entry(m, hash_i64(m, k), sizeof(i64_entry_t), alignof(i64_entry_t),
                            offsetof(i64_entry_t, key), &k, sizeof k,
                            offsetof(i64_entry_t, val), &v, sizeof v, i64_eq, nullptr, nullptr);
    }
    CHECK(m->len == 48);
    CHECK(m->used == 48);

    /* Remove 40 of the 48 entries to leave dead tombstones in entries/buckets. */
    for (int64_t i = 0; i < 40; i++) {
        int64_t k = i * 7;
        int64_t out = -1;
        int32_t idx = xo_map_remove_entry(m, hash_i64(m, k), sizeof(i64_entry_t),
                                          offsetof(i64_entry_t, key), &k,
                                          offsetof(i64_entry_t, val), &out, sizeof out, i64_eq,
                                          nullptr);
        CHECK(idx >= 0 && out == i + 1000);
    }
    CHECK(m->len == 8);
    CHECK(m->used == 48);

    /* Force a rehash and verify dead entries are compacted while order holds. */
    xo_map_rehash(m, m->bucket_cap * 2, sizeof(i64_entry_t));
    CHECK(m->len == 8);
    CHECK(m->used == 8);

    xo_list_t *keys = xo_map_keys(m, sizeof(i64_entry_t), offsetof(i64_entry_t, key),
                                  sizeof(int64_t), alignof(int64_t), nullptr, xo_list_drop_plain);
    xo_list_t *vals = xo_map_values(m, sizeof(i64_entry_t), offsetof(i64_entry_t, val),
                                    sizeof(int64_t), alignof(int64_t), nullptr, xo_list_drop_plain);
    xo_list_t *pairs =
        xo_map_entries(m, sizeof(i64_entry_t), offsetof(i64_entry_t, key), sizeof(int64_t),
                       offsetof(i64_entry_t, val), sizeof(int64_t), offsetof(i64_pair_t, val),
                       sizeof(i64_pair_t), alignof(i64_pair_t), nullptr, nullptr,
                       xo_list_drop_plain);
    REQUIRE(keys != nullptr && vals != nullptr && pairs != nullptr);
    CHECK(keys->len == 8 && vals->len == 8 && pairs->len == 8);

    const int64_t *kd = (const int64_t *)keys->data;
    const int64_t *vd = (const int64_t *)vals->data;
    const i64_pair_t *pd = (const i64_pair_t *)pairs->data;
    for (int64_t j = 0; j < 8; j++) {
        int64_t want_k = (40 + j) * 7;
        int64_t want_v = (40 + j) + 1000;
        CHECK(kd[j] == want_k);
        CHECK(vd[j] == want_v);
        CHECK(pd[j].key == want_k && pd[j].val == want_v);
        int32_t found = xo_map_find(m, hash_i64(m, want_k), sizeof(i64_entry_t),
                                    offsetof(i64_entry_t, key), &want_k, i64_eq);
        CHECK(found == (int32_t)j);
    }

    xo_rc_release(keys);
    xo_rc_release(vals);
    xo_rc_release(pairs);
    xo_rc_release(m);
    CHECK(xo_rt_mem_live() == live0);
}

typedef struct rc_box_entry_t {
    uint64_t hash;
    uint8_t alive;
    int64_t *key;
    int64_t *val;
} rc_box_entry_t;

typedef struct rc_box_pair_t {
    int64_t *key;
    int64_t *val;
} rc_box_pair_t;

static int g_box_drops = 0;

static void drop_box_payload(void *payload) {
    (void)payload;
    g_box_drops++;
}

static int64_t *make_box(int64_t v) {
    int64_t *p = (int64_t *)xo_rc_alloc(sizeof *p, alignof(int64_t), drop_box_payload);
    if (p != nullptr) {
        *p = v;
    }
    return p;
}

static bool box_ptr_val_eq(const void *a, const void *b) {
    int64_t *pa = nullptr;
    int64_t *pb = nullptr;
    memcpy(&pa, a, sizeof pa);
    memcpy(&pb, b, sizeof pb);
    return *pa == *pb;
}

static void retain_box_slot(void *slot) {
    void *p = nullptr;
    memcpy(&p, slot, sizeof p);
    xo_rc_retain(p);
}

static void drop_box_slot(void *slot) {
    void *p = nullptr;
    memcpy(&p, slot, sizeof p);
    xo_rc_release(p);
}

static void drop_rc_box_map(void *payload) {
    xo_map_t *m = (xo_map_t *)payload;
    rc_box_entry_t *es = (rc_box_entry_t *)m->entries;
    for (int64_t i = 0; i < m->used; i++) {
        if (es[i].alive) {
            xo_rc_release(es[i].key);
            xo_rc_release(es[i].val);
        }
    }
    xo_map_free_buffers(m);
}

static void drop_rc_box_pair_list(void *payload) {
    xo_list_t *list = (xo_list_t *)payload;
    rc_box_pair_t *ps = (rc_box_pair_t *)list->data;
    for (int64_t i = 0; i < list->len; i++) {
        xo_rc_release(ps[i].key);
        xo_rc_release(ps[i].val);
    }
    xo_list_free_data(list->data);
}

static void test_rc_element_callbacks_and_region_map(void) {
    size_t live0 = xo_rt_mem_live();
    g_box_drops = 0;

    xo_map_t *m = xo_map_new_rc(sizeof(rc_box_entry_t), alignof(rc_box_entry_t), drop_rc_box_map);
    REQUIRE(m != nullptr);

    int64_t *k1 = make_box(10);
    int64_t *v1 = make_box(100);
    uint64_t h10 = hash_i64(m, 10);
    xo_map_insert_entry(m, h10, sizeof(rc_box_entry_t), alignof(rc_box_entry_t),
                        offsetof(rc_box_entry_t, key), &k1, sizeof k1,
                        offsetof(rc_box_entry_t, val), &v1, sizeof v1, box_ptr_val_eq,
                        drop_box_slot, drop_box_slot);
    CHECK(g_box_drops == 0);

    /* Overwrite key 10: incoming duplicate key and old value must both drop. */
    int64_t *k1_dup = make_box(10);
    int64_t *v1_new = make_box(200);
    xo_map_insert_entry(m, h10, sizeof(rc_box_entry_t), alignof(rc_box_entry_t),
                        offsetof(rc_box_entry_t, key), &k1_dup, sizeof k1_dup,
                        offsetof(rc_box_entry_t, val), &v1_new, sizeof v1_new, box_ptr_val_eq,
                        drop_box_slot, drop_box_slot);
    CHECK(g_box_drops == 2);

    /* Add a second key 20, snapshot entries (retaining keys & values), then remove key 10. */
    int64_t *k2 = make_box(20);
    int64_t *v2 = make_box(300);
    uint64_t h20 = hash_i64(m, 20);
    xo_map_insert_entry(m, h20, sizeof(rc_box_entry_t), alignof(rc_box_entry_t),
                        offsetof(rc_box_entry_t, key), &k2, sizeof k2,
                        offsetof(rc_box_entry_t, val), &v2, sizeof v2, box_ptr_val_eq,
                        drop_box_slot, drop_box_slot);

    xo_list_t *snap = xo_map_entries(
        m, sizeof(rc_box_entry_t), offsetof(rc_box_entry_t, key), sizeof(int64_t *),
        offsetof(rc_box_entry_t, val), sizeof(int64_t *), offsetof(rc_box_pair_t, val),
        sizeof(rc_box_pair_t), alignof(rc_box_pair_t), retain_box_slot, retain_box_slot,
        drop_rc_box_pair_list);
    REQUIRE(snap != nullptr && snap->len == 2);

    /* Removing key 10 drops the map's key ref (still alive in snap) and transfers value ref. */
    int64_t *probe_k10 = make_box(10);
    int64_t *removed_val = nullptr;
    int32_t ridx = xo_map_remove_entry(m, h10, sizeof(rc_box_entry_t),
                                       offsetof(rc_box_entry_t, key), &probe_k10,
                                       offsetof(rc_box_entry_t, val), &removed_val,
                                       sizeof removed_val, box_ptr_val_eq, drop_box_slot);
    xo_rc_release(probe_k10);
    CHECK(ridx >= 0 && removed_val != nullptr && *removed_val == 200);
    xo_rc_release(removed_val);

    xo_rc_release(m);
    /* Snapshot still keeps all 4 boxes (k1, v1_new, k2, v2) alive until snap releases. */
    const rc_box_pair_t *ps = (const rc_box_pair_t *)snap->data;
    CHECK(*ps[0].key == 10 && *ps[0].val == 200);
    CHECK(*ps[1].key == 20 && *ps[1].val == 300);
    xo_rc_release(snap);
    CHECK(g_box_drops == 7);

    /* Region-backed map frees cleanly on xo_region_destroy. */
    xo_region_t reg;
    xo_region_init(&reg);
    xo_map_t *rm = xo_map_new_region(&reg, sizeof(i64_entry_t), alignof(i64_entry_t));
    REQUIRE(rm != nullptr && rm->owner == nullptr && rm->region == &reg);
    for (int64_t i = 0; i < 20; i++) {
        int64_t v = i * 2;
        xo_map_insert_entry(rm, hash_i64(rm, i), sizeof(i64_entry_t), alignof(i64_entry_t),
                            offsetof(i64_entry_t, key), &i, sizeof i,
                            offsetof(i64_entry_t, val), &v, sizeof v, i64_eq, nullptr, nullptr);
    }
    CHECK(rm->len == 20);
    xo_region_destroy(&reg);
    CHECK(xo_rt_mem_live() == live0);
}

int main(void) {
    RUN(test_siphash_and_seed_rules);
    RUN(test_growth_and_tombstone_compaction);
    RUN(test_rc_element_callbacks_and_region_map);
    return test_failures != 0;
}
