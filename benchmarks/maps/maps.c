#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    int64_t key;
    int64_t val;
    uint8_t state; /* 0 = empty, 1 = live, 2 = tombstone */
} slot_t;

typedef struct {
    slot_t *slots;
    size_t len;
    size_t filled;
    size_t cap;
} i64_map_t;

static uint64_t hash_key(int64_t k) {
    uint64_t x = (uint64_t)k;
    x ^= x >> 30;
    x *= UINT64_C(0xbf58476d1ce4e5b9);
    x ^= x >> 27;
    x *= UINT64_C(0x94d049bb133111eb);
    x ^= x >> 31;
    return x;
}

static void map_rehash(i64_map_t *m, size_t new_cap) {
    slot_t *fresh = calloc(new_cap, sizeof(slot_t));
    if (fresh == nullptr) {
        fprintf(stderr, "out of memory\n");
        exit(1);
    }
    size_t mask = new_cap - 1;
    for (size_t i = 0; i < m->cap; i++) {
        if (m->slots[i].state == 1) {
            size_t idx = (size_t)hash_key(m->slots[i].key) & mask;
            while (fresh[idx].state == 1) {
                idx = (idx + 1) & mask;
            }
            fresh[idx] = m->slots[i];
        }
    }
    free(m->slots);
    m->slots = fresh;
    m->cap = new_cap;
    m->filled = m->len;
}

static void map_put(i64_map_t *m, int64_t key, int64_t val) {
    if (m->cap == 0 || (m->filled + 1) * 4 > m->cap * 3) {
        map_rehash(m, m->cap == 0 ? 8 : m->cap * 2);
    }
    size_t mask = m->cap - 1;
    size_t idx = (size_t)hash_key(key) & mask;
    size_t first_tomb = SIZE_MAX;
    for (;;) {
        uint8_t st = m->slots[idx].state;
        if (st == 0) {
            size_t dst = first_tomb != SIZE_MAX ? first_tomb : idx;
            if (first_tomb == SIZE_MAX) {
                m->filled++;
            }
            m->slots[dst] = (slot_t){.key = key, .val = val, .state = 1};
            m->len++;
            return;
        }
        if (st == 2 && first_tomb == SIZE_MAX) {
            first_tomb = idx;
        } else if (st == 1 && m->slots[idx].key == key) {
            m->slots[idx].val = val;
            return;
        }
        idx = (idx + 1) & mask;
    }
}

static bool map_get(const i64_map_t *m, int64_t key, int64_t *out) {
    if (m->cap == 0) {
        return false;
    }
    size_t mask = m->cap - 1;
    size_t idx = (size_t)hash_key(key) & mask;
    for (;;) {
        uint8_t st = m->slots[idx].state;
        if (st == 0) {
            return false;
        }
        if (st == 1 && m->slots[idx].key == key) {
            *out = m->slots[idx].val;
            return true;
        }
        idx = (idx + 1) & mask;
    }
}

static void map_remove(i64_map_t *m, int64_t key) {
    if (m->cap == 0) {
        return;
    }
    size_t mask = m->cap - 1;
    size_t idx = (size_t)hash_key(key) & mask;
    for (;;) {
        uint8_t st = m->slots[idx].state;
        if (st == 0) {
            return;
        }
        if (st == 1 && m->slots[idx].key == key) {
            m->slots[idx].state = 2;
            m->len--;
            return;
        }
        idx = (idx + 1) & mask;
    }
}

int main(void) {
    const int64_t n = 100000;
    i64_map_t m = {0};

    for (int64_t i = 0; i < n; i++) {
        int64_t k = (i * INT64_C(2654435761)) % INT64_C(1000003);
        map_put(&m, k, i * 3 + 1);
        if (i % 2 == 0) {
            map_put(&m, k, i * 5 + 7);
        }
    }

    int64_t sum1 = 0;
    for (int64_t i = 0; i < n; i++) {
        int64_t k = (i * INT64_C(2654435761)) % INT64_C(1000003);
        int64_t v = 0;
        if (map_get(&m, k, &v)) {
            sum1 += v;
        }
    }

    for (int64_t i = 0; i < n; i++) {
        if (i % 3 == 0) {
            int64_t k = (i * INT64_C(2654435761)) % INT64_C(1000003);
            map_remove(&m, k);
        }
    }

    int64_t sum2 = 0;
    for (int64_t i = 0; i < n; i++) {
        int64_t k = (i * INT64_C(2654435761)) % INT64_C(1000003);
        int64_t v = 0;
        if (map_get(&m, k, &v)) {
            sum2 += v;
        }
    }

    printf("maps n=%" PRId64 ": sum1=%" PRId64 " sum2=%" PRId64 " len=%zu\n",
           n, sum1, sum2, m.len);
    free(m.slots);
    return 0;
}
