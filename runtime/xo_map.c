/*
 * runtime/xo_map.c - Reference-semantic open-addressed hash map with
 * compact insertion-ordered entries and SipHash-2-4 hashing.
 */

#include "xo_internal.h"

#include <stdlib.h>
#include <string.h>

static constexpr uint64_t MAP_DEFAULT_K0 = UINT64_C(0x0706050403020100);
static constexpr uint64_t MAP_DEFAULT_K1 = UINT64_C(0x0f0e0d0c0b0a0908);
static constexpr int64_t MAP_INITIAL_BUCKETS = 16;
static constexpr int64_t MAP_INITIAL_ENTRIES = 8;

static constexpr int32_t BUCKET_EMPTY = -1;
[[maybe_unused]] static constexpr int32_t BUCKET_TOMBSTONE = -2;

/* ---- SipHash-2-4 ---- */

static inline uint64_t rotl64(uint64_t x, int b) {
    return (x << b) | (x >> (64 - b));
}

static inline void sipround(uint64_t *v0, uint64_t *v1, uint64_t *v2, uint64_t *v3) {
    *v0 += *v1;
    *v1 = rotl64(*v1, 13);
    *v1 ^= *v0;
    *v0 = rotl64(*v0, 32);
    *v2 += *v3;
    *v3 = rotl64(*v3, 16);
    *v3 ^= *v2;
    *v0 += *v3;
    *v3 = rotl64(*v3, 21);
    *v3 ^= *v0;
    *v2 += *v1;
    *v1 = rotl64(*v1, 17);
    *v1 ^= *v2;
    *v2 = rotl64(*v2, 32);
}

static inline uint64_t load_le64(const uint8_t *p) {
    uint64_t v = 0;
    memcpy(&v, p, sizeof v);
    return v;
}

uint64_t xo_map_siphash24(uint64_t k0, uint64_t k1, uint8_t tag, const void *data,
                          uint64_t len) {
    uint64_t v0 = UINT64_C(0x736f6d6570736575) ^ k0;
    uint64_t v1 = UINT64_C(0x646f72616e646f6d) ^ k1;
    uint64_t v2 = UINT64_C(0x6c7967656e657261) ^ k0;
    uint64_t v3 = UINT64_C(0x7465646279746573) ^ k1;

    uint64_t total_len = len + 1;
    uint64_t b = total_len << 56;
    const uint8_t *bytes = data;

    /* Feed 1-byte kind tag followed by `len` payload bytes. */
    uint8_t buf[8];
    size_t in_buf = 0;
    buf[in_buf++] = tag;
    uint64_t off = 0;
    while (off < len) {
        size_t take = 8 - in_buf;
        if (take > (size_t)(len - off)) {
            take = (size_t)(len - off);
        }
        memcpy(buf + in_buf, bytes + off, take);
        in_buf += take;
        off += take;
        if (in_buf == 8) {
            uint64_t m = load_le64(buf);
            v3 ^= m;
            sipround(&v0, &v1, &v2, &v3);
            sipround(&v0, &v1, &v2, &v3);
            v0 ^= m;
            in_buf = 0;
        }
    }
    for (size_t i = in_buf; i < 8; i++) {
        buf[i] = 0;
    }
    b |= load_le64(buf);
    v3 ^= b;
    sipround(&v0, &v1, &v2, &v3);
    sipround(&v0, &v1, &v2, &v3);
    v0 ^= b;
    v2 ^= 0xff;
    sipround(&v0, &v1, &v2, &v3);
    sipround(&v0, &v1, &v2, &v3);
    sipround(&v0, &v1, &v2, &v3);
    sipround(&v0, &v1, &v2, &v3);
    return v0 ^ v1 ^ v2 ^ v3;
}

/* ---- Buffer helpers (with xo_rt_mem_* accounting) ---- */

typedef struct xo_map_buf_hdr_t {
    size_t alloc_size;
    void *raw_alloc;
} xo_map_buf_hdr_t;

static constexpr size_t MAP_HDR_SPAN =
    ((sizeof(xo_map_buf_hdr_t) + alignof(max_align_t) - 1) / alignof(max_align_t)) *
    alignof(max_align_t);

static void *map_buf_alloc(size_t bytes, size_t align) {
    size_t a = xo_normalize_align(align);
    if (a <= alignof(max_align_t)) {
        if (bytes > SIZE_MAX - MAP_HDR_SPAN) {
            xo_rt_fatal("allocation size overflow");
        }
        size_t total = MAP_HDR_SPAN + bytes;
        xo_rt_mem_reserve(total);
        void *raw = xo_heap_alloc(total);
        if (raw == nullptr) {
            xo_rt_mem_release(total);
            xo_rt_fatal("out of memory allocating map buffer");
        }
        uint8_t *payload = (uint8_t *)raw + MAP_HDR_SPAN;
        xo_map_buf_hdr_t *hdr = ((xo_map_buf_hdr_t *)payload) - 1;
        hdr->alloc_size = total;
        hdr->raw_alloc = raw;
        return payload;
    }
    size_t hdr_size = sizeof(xo_map_buf_hdr_t);
    if (bytes > SIZE_MAX - hdr_size || (a - 1) > SIZE_MAX - hdr_size - bytes) {
        xo_rt_fatal("allocation size overflow");
    }
    size_t total = hdr_size + (a - 1) + bytes;
    xo_rt_mem_reserve(total);
    void *raw = xo_heap_alloc(total);
    if (raw == nullptr) {
        xo_rt_mem_release(total);
        xo_rt_fatal("out of memory allocating map buffer");
    }
    uintptr_t payload = xo_align_up((uintptr_t)raw + hdr_size, a);
    xo_map_buf_hdr_t *hdr = ((xo_map_buf_hdr_t *)payload) - 1;
    hdr->alloc_size = total;
    hdr->raw_alloc = raw;
    return (void *)payload;
}

static void map_buf_free(void *data) {
    if (data == nullptr) {
        return;
    }
    xo_map_buf_hdr_t *hdr = ((xo_map_buf_hdr_t *)data) - 1;
    size_t alloc_size = hdr->alloc_size;
    void *raw = hdr->raw_alloc;
    xo_heap_free(raw, alloc_size);
    xo_rt_mem_release(alloc_size);
}

static void *map_buf_realloc(void *old_data, size_t old_copy_bytes, size_t new_bytes,
                             size_t align) {
    if (old_data == nullptr) {
        return map_buf_alloc(new_bytes, align);
    }
    size_t a = xo_normalize_align(align);
    if (a > alignof(max_align_t)) {
        void *new_data = map_buf_alloc(new_bytes, a);
        if (old_copy_bytes > 0) {
            memcpy(new_data, old_data, old_copy_bytes);
        }
        map_buf_free(old_data);
        return new_data;
    }
    if (new_bytes > SIZE_MAX - MAP_HDR_SPAN) {
        xo_rt_fatal("allocation size overflow");
    }
    size_t new_total = MAP_HDR_SPAN + new_bytes;
    xo_map_buf_hdr_t *old_hdr = ((xo_map_buf_hdr_t *)old_data) - 1;
    size_t old_total = old_hdr->alloc_size;
    void *old_raw = old_hdr->raw_alloc;
    xo_rt_mem_resize(old_total, new_total);
    void *new_raw = xo_heap_resize(old_raw, old_total, new_total);
    if (new_raw == nullptr) {
        xo_rt_mem_resize(new_total, old_total);
        xo_rt_fatal("out of memory growing map buffer");
    }
    uint8_t *new_data = (uint8_t *)new_raw + MAP_HDR_SPAN;
    xo_map_buf_hdr_t *new_hdr = ((xo_map_buf_hdr_t *)new_data) - 1;
    new_hdr->alloc_size = new_total;
    new_hdr->raw_alloc = new_raw;
    return new_data;
}

static void init_buckets(int32_t *buckets, int64_t cap) {
    for (int64_t i = 0; i < cap; i++) {
        buckets[i] = BUCKET_EMPTY;
    }
}

/* ---- Public API ---- */

xo_map_t *xo_map_new_region(xo_region_t *r, uint64_t entry_size, uint64_t entry_align) {
    if (r == nullptr) {
        xo_rt_fatal("invalid arguments to xo_map_new_region");
    }
    xo_map_t *m = xo_region_alloc(r, sizeof(xo_map_t), alignof(xo_map_t));
    m->entries = nullptr;
    m->buckets = nullptr;
    m->len = 0;
    m->used = 0;
    m->entry_cap = 0;
    m->bucket_cap = MAP_INITIAL_BUCKETS;
    m->k0 = MAP_DEFAULT_K0;
    m->k1 = MAP_DEFAULT_K1;
    m->owner = nullptr;
    m->region = r;
    if (entry_size > 0) {
        size_t ebytes = xo_mul_size((size_t)MAP_INITIAL_ENTRIES, (size_t)entry_size);
        m->entries = xo_region_alloc(r, ebytes, entry_align);
        m->entry_cap = MAP_INITIAL_ENTRIES;
    }
    size_t bbytes = xo_mul_size((size_t)m->bucket_cap, sizeof(int32_t));
    m->buckets = xo_region_alloc(r, bbytes, alignof(int32_t));
    init_buckets(m->buckets, m->bucket_cap);
    return m;
}

xo_map_t *xo_map_new_rc(uint64_t entry_size, uint64_t entry_align,
                        void (*drop_fn)(void *payload)) {
    xo_map_t *m = xo_rc_alloc(sizeof(xo_map_t), alignof(xo_map_t),
                              drop_fn != nullptr ? drop_fn : xo_map_drop_plain);
    m->entries = nullptr;
    m->buckets = nullptr;
    m->len = 0;
    m->used = 0;
    m->entry_cap = 0;
    m->bucket_cap = MAP_INITIAL_BUCKETS;
    m->k0 = MAP_DEFAULT_K0;
    m->k1 = MAP_DEFAULT_K1;
    m->owner = m;
    m->region = nullptr;
    if (entry_size > 0) {
        size_t ebytes = xo_mul_size((size_t)MAP_INITIAL_ENTRIES, (size_t)entry_size);
        m->entries = map_buf_alloc(ebytes, entry_align);
        m->entry_cap = MAP_INITIAL_ENTRIES;
    }
    size_t bbytes = xo_mul_size((size_t)m->bucket_cap, sizeof(int32_t));
    m->buckets = map_buf_alloc(bbytes, alignof(int32_t));
    init_buckets(m->buckets, m->bucket_cap);
    return m;
}

void xo_map_rehash(xo_map_t *m, int64_t new_bucket_cap, uint64_t entry_size) {
    if (m == nullptr || new_bucket_cap <= 0) {
        return;
    }
    int32_t *new_buckets = nullptr;
    size_t bbytes = xo_mul_size((size_t)new_bucket_cap, sizeof(int32_t));
    if (m->region != nullptr) {
        new_buckets = xo_region_alloc(m->region, bbytes, alignof(int32_t));
    } else {
        new_buckets = map_buf_alloc(bbytes, alignof(int32_t));
    }
    init_buckets(new_buckets, new_bucket_cap);
    uint64_t mask = (uint64_t)(new_bucket_cap - 1);
    uint8_t *base = m->entries;
    int64_t write_idx = 0;
    for (int64_t idx = 0; idx < m->used; idx++) {
        uint8_t *ep = base + (size_t)idx * (size_t)entry_size;
        uint8_t alive = ep[sizeof(uint64_t)];
        if (alive == 0) {
            continue;
        }
        if (write_idx != idx) {
            uint8_t *dst = base + (size_t)write_idx * (size_t)entry_size;
            memmove(dst, ep, (size_t)entry_size);
            ep = dst;
        }
        uint64_t h = 0;
        memcpy(&h, ep, sizeof h);
        for (uint64_t slot = h & mask;; slot = (slot + 1) & mask) {
            if (new_buckets[slot] == BUCKET_EMPTY) {
                new_buckets[slot] = (int32_t)write_idx;
                break;
            }
        }
        write_idx++;
    }
    m->used = write_idx;
    if (m->region == nullptr) {
        map_buf_free(m->buckets);
    }
    m->buckets = new_buckets;
    m->bucket_cap = new_bucket_cap;
}

void xo_map_grow_entries(xo_map_t *m, uint64_t entry_size, uint64_t entry_align) {
    if (m == nullptr || m->used < m->entry_cap) {
        return;
    }
    int64_t new_cap = m->entry_cap > 0 ? m->entry_cap * 2 : MAP_INITIAL_ENTRIES;
    size_t old_bytes = m->used > 0 ? xo_mul_size((size_t)m->used, (size_t)entry_size) : 0;
    size_t new_bytes = xo_mul_size((size_t)new_cap, (size_t)entry_size);
    if (m->region != nullptr) {
        void *new_entries = xo_region_alloc(m->region, new_bytes, entry_align);
        if (old_bytes > 0 && m->entries != nullptr) {
            memcpy(new_entries, m->entries, old_bytes);
        }
        m->entries = new_entries;
    } else {
        m->entries = map_buf_realloc(m->entries, old_bytes, new_bytes, entry_align);
    }
    m->entry_cap = new_cap;
}

void xo_map_free_buffers(xo_map_t *m) {
    if (m == nullptr) {
        return;
    }
    map_buf_free(m->entries);
    map_buf_free(m->buckets);
    m->entries = nullptr;
    m->buckets = nullptr;
}

void xo_map_drop_plain(void *payload) {
    xo_map_free_buffers(payload);
}

int64_t xo_map_len(const xo_map_t *m) {
    return m != nullptr ? m->len : 0;
}

int64_t xo_map_bucket_index(const xo_map_t *m, uint64_t hash) {
    if (m == nullptr || m->bucket_cap <= 0) {
        return 0;
    }
    return (int64_t)(hash & (uint64_t)(m->bucket_cap - 1));
}

uint8_t xo_map_seed(xo_map_t *m, uint64_t k0, uint64_t k1) {
    if (m == nullptr || m->len != 0) {
        return 0;
    }
    m->k0 = k0;
    m->k1 = k1;
    m->used = 0;
    if (m->buckets != nullptr && m->bucket_cap > 0) {
        init_buckets(m->buckets, m->bucket_cap);
    }
    return 1;
}

int32_t xo_map_find(const xo_map_t *m, uint64_t hash, uint64_t entry_size,
                    uint64_t key_off, const void *key_ptr,
                    bool (*eq_fn)(const void *a, const void *b)) {
    if (m == nullptr || m->bucket_cap <= 0 || m->buckets == nullptr || m->entries == nullptr) {
        return BUCKET_EMPTY;
    }
    uint64_t mask = (uint64_t)(m->bucket_cap - 1);
    const uint8_t *base = m->entries;
    for (uint64_t slot = hash & mask;; slot = (slot + 1) & mask) {
        int32_t idx = m->buckets[slot];
        if (idx == BUCKET_EMPTY) {
            return BUCKET_EMPTY;
        }
        if (idx == BUCKET_TOMBSTONE) {
            continue;
        }
        const uint8_t *ep = base + (size_t)idx * (size_t)entry_size;
        uint64_t eh = 0;
        memcpy(&eh, ep, sizeof eh);
        if (eh == hash && ep[sizeof(uint64_t)] != 0 && eq_fn(ep + key_off, key_ptr)) {
            return idx;
        }
    }
}

int32_t xo_map_insert_entry(xo_map_t *m, uint64_t hash, uint64_t entry_size,
                            uint64_t entry_align, uint64_t key_off, void *key_ptr,
                            uint64_t key_size, uint64_t val_off, const void *val_ptr,
                            uint64_t val_size,
                            bool (*eq_fn)(const void *a, const void *b),
                            void (*key_drop_fn)(void *p),
                            void (*val_drop_fn)(void *p)) {
    if (m == nullptr) {
        return BUCKET_EMPTY;
    }
    /* Rehash and compact dead entries if table occupancy exceeds 70%. */
    if ((m->used + 1) * 10 >= m->bucket_cap * 7) {
        int64_t new_cap = ((m->len + 1) * 10 >= m->bucket_cap * 5) ? m->bucket_cap * 2
                                                                   : m->bucket_cap;
        xo_map_rehash(m, new_cap, entry_size);
    }
    uint64_t mask = (uint64_t)(m->bucket_cap - 1);
    uint8_t *base = m->entries;
    uint64_t first_tomb = UINT64_MAX;
    uint64_t slot = hash & mask;
    for (;; slot = (slot + 1) & mask) {
        int32_t idx = m->buckets[slot];
        if (idx == BUCKET_EMPTY) {
            break;
        }
        if (idx == BUCKET_TOMBSTONE) {
            if (first_tomb == UINT64_MAX) {
                first_tomb = slot;
            }
            continue;
        }
        uint8_t *ep = base + (size_t)idx * (size_t)entry_size;
        uint64_t eh = 0;
        memcpy(&eh, ep, sizeof eh);
        if (eh == hash && ep[sizeof(uint64_t)] != 0 && eq_fn(ep + key_off, key_ptr)) {
            if (key_drop_fn != nullptr && key_ptr != nullptr) {
                key_drop_fn(key_ptr);
            }
            if (val_drop_fn != nullptr) {
                val_drop_fn(ep + val_off);
            }
            if (val_size > 0 && val_ptr != nullptr) {
                memcpy(ep + val_off, val_ptr, (size_t)val_size);
            }
            return idx;
        }
    }
    if (m->used >= m->entry_cap) {
        xo_map_grow_entries(m, entry_size, entry_align);
        base = m->entries;
    }
    int32_t new_idx = (int32_t)m->used;
    uint8_t *ep = base + (size_t)new_idx * (size_t)entry_size;
    memset(ep, 0, (size_t)entry_size);
    memcpy(ep, &hash, sizeof hash);
    ep[sizeof(uint64_t)] = 1;
    if (key_size > 0 && key_ptr != nullptr) {
        memcpy(ep + key_off, key_ptr, (size_t)key_size);
    }
    if (val_size > 0 && val_ptr != nullptr) {
        memcpy(ep + val_off, val_ptr, (size_t)val_size);
    }
    uint64_t target_slot = first_tomb != UINT64_MAX ? first_tomb : slot;
    m->buckets[target_slot] = new_idx;
    m->used++;
    m->len++;
    return new_idx;
}

int32_t xo_map_remove_entry(xo_map_t *m, uint64_t hash, uint64_t entry_size,
                            uint64_t key_off, const void *key_ptr,
                            uint64_t val_off, void *out_val, uint64_t val_size,
                            bool (*eq_fn)(const void *a, const void *b),
                            void (*key_drop_fn)(void *p)) {
    if (m == nullptr || m->bucket_cap <= 0 || m->buckets == nullptr || m->entries == nullptr) {
        return BUCKET_EMPTY;
    }
    uint64_t mask = (uint64_t)(m->bucket_cap - 1);
    uint8_t *base = m->entries;
    for (uint64_t slot = hash & mask;; slot = (slot + 1) & mask) {
        int32_t idx = m->buckets[slot];
        if (idx == BUCKET_EMPTY) {
            return BUCKET_EMPTY;
        }
        if (idx == BUCKET_TOMBSTONE) {
            continue;
        }
        uint8_t *ep = base + (size_t)idx * (size_t)entry_size;
        uint64_t eh = 0;
        memcpy(&eh, ep, sizeof eh);
        if (eh == hash && ep[sizeof(uint64_t)] != 0 && eq_fn(ep + key_off, key_ptr)) {
            if (val_size > 0 && out_val != nullptr) {
                memcpy(out_val, ep + val_off, (size_t)val_size);
            }
            if (key_drop_fn != nullptr) {
                key_drop_fn(ep + key_off);
            }
            ep[sizeof(uint64_t)] = 0;
            m->buckets[slot] = BUCKET_TOMBSTONE;
            m->len--;
            return idx;
        }
    }
}

static xo_list_t *snapshot_single_field(const xo_map_t *m, uint64_t entry_size, uint64_t field_off,
                                        uint64_t field_size, uint64_t field_align,
                                        void (*elem_retain_fn)(void *p),
                                        void (*drop_fn)(void *payload)) {
    int64_t n = m != nullptr ? m->len : 0;
    xo_list_t *list = xo_list_new_rc(n, field_size, field_align, drop_fn);
    if (m == nullptr || n == 0 || m->entries == nullptr) {
        return list;
    }
    const uint8_t *base = m->entries;
    uint8_t *dst = list->data;
    int64_t out_i = 0;
    for (int64_t i = 0; i < m->used && out_i < n; i++) {
        const uint8_t *ep = base + (size_t)i * (size_t)entry_size;
        if (ep[sizeof(uint64_t)] == 0) {
            continue;
        }
        uint8_t *elem = dst + (size_t)out_i * (size_t)field_size;
        if (field_size > 0) {
            memcpy(elem, ep + field_off, (size_t)field_size);
        }
        if (elem_retain_fn != nullptr) {
            elem_retain_fn(elem);
        }
        out_i++;
    }
    list->len = out_i;
    return list;
}

xo_list_t *xo_map_keys(const xo_map_t *m, uint64_t entry_size, uint64_t key_off,
                       uint64_t key_size, uint64_t key_align,
                       void (*elem_retain_fn)(void *p),
                       void (*drop_fn)(void *payload)) {
    return snapshot_single_field(m, entry_size, key_off, key_size, key_align,
                                 elem_retain_fn, drop_fn);
}

xo_list_t *xo_map_values(const xo_map_t *m, uint64_t entry_size, uint64_t val_off,
                         uint64_t val_size, uint64_t val_align,
                         void (*elem_retain_fn)(void *p),
                         void (*drop_fn)(void *payload)) {
    return snapshot_single_field(m, entry_size, val_off, val_size, val_align,
                                 elem_retain_fn, drop_fn);
}

xo_list_t *xo_map_entries(const xo_map_t *m, uint64_t entry_size, uint64_t key_off,
                          uint64_t key_size, uint64_t val_off, uint64_t val_size,
                          uint64_t pair_val_off, uint64_t pair_size, uint64_t pair_align,
                          void (*key_retain_fn)(void *p),
                          void (*val_retain_fn)(void *p),
                          void (*drop_fn)(void *payload)) {
    int64_t n = m != nullptr ? m->len : 0;
    xo_list_t *list = xo_list_new_rc(n, pair_size, pair_align, drop_fn);
    if (m == nullptr || n == 0 || m->entries == nullptr) {
        return list;
    }
    const uint8_t *base = m->entries;
    uint8_t *dst = list->data;
    int64_t out_i = 0;
    for (int64_t i = 0; i < m->used && out_i < n; i++) {
        const uint8_t *ep = base + (size_t)i * (size_t)entry_size;
        if (ep[sizeof(uint64_t)] == 0) {
            continue;
        }
        uint8_t *pair = dst + (size_t)out_i * (size_t)pair_size;
        if (pair_size > 0) {
            memset(pair, 0, (size_t)pair_size);
        }
        if (key_size > 0) {
            memcpy(pair, ep + key_off, (size_t)key_size);
        }
        if (val_size > 0) {
            memcpy(pair + pair_val_off, ep + val_off, (size_t)val_size);
        }
        if (key_retain_fn != nullptr) {
            key_retain_fn(pair);
        }
        if (val_retain_fn != nullptr) {
            val_retain_fn(pair + pair_val_off);
        }
        out_i++;
    }
    list->len = out_i;
    return list;
}
