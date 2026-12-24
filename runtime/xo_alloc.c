/*
 * runtime/xo_alloc.c - Per-scope bump regions, RC fallback heap, and stats.
 */

#include "xo_internal.h"

#include <stdatomic.h>
#include <stdlib.h>

/* First default region chunk size (including chunk header): 4 KiB. */
static constexpr size_t XO_REGION_INITIAL_CHUNK = 4096;
/* Maximum geometric growth cap for default region chunks: 1 MiB. */
static constexpr size_t XO_REGION_MAX_CHUNK = 1024 * 1024;

struct xo_region_chunk_t {
    xo_region_chunk_t *next;
    size_t alloc_size;
};

static _Atomic(size_t) rt_mem_live = 0;
static _Atomic(size_t) rt_mem_peak = 0;
static _Atomic(size_t) rt_mem_limit = 0;

[[noreturn]]
void xo_rt_mem_exceeded(size_t used, size_t requested, size_t limit) {
    fflush(stdout);
    fprintf(stderr,
            "xo runtime: memory limit exceeded (used %zu B, requested %zu B, limit %zu B)\n",
            used, requested, limit);
    fflush(stderr);
    _Exit(1);
}

/*
 * Once tasks run, each thread takes memory from the count in slabs, so that they
 * do not all wait for the same few bytes at every allocation. What a thread has
 * taken and not used is its credit. Without tasks a slab is empty and the count
 * exact.
 */
static constexpr size_t XO_MEM_SLAB = 256 * 1024;
static _Atomic(size_t) rt_mem_slab = 0;
static thread_local size_t tls_mem_credit = 0;

void xo_rt_mem_reserve(size_t bytes) {
    if (bytes <= tls_mem_credit) {
        tls_mem_credit -= bytes;
        return;
    }
    size_t need = bytes - tls_mem_credit;
    size_t slab = atomic_load_explicit(&rt_mem_slab, memory_order_relaxed);
    size_t limit = atomic_load_explicit(&rt_mem_limit, memory_order_relaxed);
    slab = limit > 0 && slab > limit / 64 ? limit / 64 : slab;
    size_t cur = atomic_load_explicit(&rt_mem_live, memory_order_relaxed);
    size_t next = 0;
    do {
        if (limit > 0 && (need > limit || cur > limit - need)) {
            xo_rt_mem_exceeded(cur - tls_mem_credit, bytes, limit);
        }
        if (need > SIZE_MAX - slab - cur) {
            xo_rt_fatal("allocation size overflow");
        }
        slab = limit > 0 && cur + need + slab > limit ? 0 : slab;
        next = cur + need + slab;
    } while (!atomic_compare_exchange_weak_explicit(&rt_mem_live, &cur, next, memory_order_relaxed,
                                                    memory_order_relaxed));
    tls_mem_credit = slab;
    size_t peak = atomic_load_explicit(&rt_mem_peak, memory_order_relaxed);
    while (next > peak &&
           !atomic_compare_exchange_weak_explicit(&rt_mem_peak, &peak, next,
                                                  memory_order_relaxed,
                                                  memory_order_relaxed)) {
    }
}

/* Gives back credit beyond `keep` bytes. */
static void return_credit(size_t keep) {
    if (tls_mem_credit > keep) {
        size_t bytes = tls_mem_credit - keep;
        tls_mem_credit = keep;
        size_t cur = atomic_load_explicit(&rt_mem_live, memory_order_relaxed);
        while (!atomic_compare_exchange_weak_explicit(&rt_mem_live, &cur,
                                                      bytes <= cur ? cur - bytes : 0,
                                                      memory_order_relaxed,
                                                      memory_order_relaxed)) {
        }
    }
}

void xo_rt_mem_release(size_t bytes) {
    tls_mem_credit += bytes;
    size_t slab = atomic_load_explicit(&rt_mem_slab, memory_order_relaxed);
    if (tls_mem_credit > slab * 2) {
        return_credit(slab);
    }
}

void xo_rt_mem_share(bool on) {
    atomic_store_explicit(&rt_mem_slab, on ? XO_MEM_SLAB : 0, memory_order_relaxed);
    return_credit(0);
}

void xo_rt_mem_resize(size_t old_bytes, size_t new_bytes) {
    if (new_bytes > old_bytes) {
        xo_rt_mem_reserve(new_bytes - old_bytes);
    } else if (old_bytes > new_bytes) {
        xo_rt_mem_release(old_bytes - new_bytes);
    }
}

void xo_rt_mem_set_limit(size_t bytes) {
    atomic_store_explicit(&rt_mem_limit, bytes, memory_order_relaxed);
}

size_t xo_rt_mem_limit(void) {
    return atomic_load_explicit(&rt_mem_limit, memory_order_relaxed);
}

size_t xo_rt_mem_live(void) {
    return atomic_load_explicit(&rt_mem_live, memory_order_relaxed) - tls_mem_credit;
}

size_t xo_rt_mem_peak(void) {
    return atomic_load_explicit(&rt_mem_peak, memory_order_relaxed);
}

void xo_rt_mem_reset(void) {
    tls_mem_credit = 0;
    atomic_store_explicit(&rt_mem_live, 0, memory_order_relaxed);
    atomic_store_explicit(&rt_mem_peak, 0, memory_order_relaxed);
}

[[noreturn]]
void xo_rt_fatal(const char *msg) {
    fflush(stdout);
    fprintf(stderr, "xo runtime: %s\n", msg);
    fflush(stderr);
    _Exit(1);
}

void xo_rt_contract_fail(const char *msg, int64_t len) {
    fflush(stdout);
    fputs("xo runtime: ", stderr);
    if (len > 0) {
        (void)fwrite(msg, 1, (size_t)len, stderr);
    }
    fputc('\n', stderr);
    /*
     * The program ends where it stands, as at a trap, without unwinding what
     * it holds. _Exit() runs no exit handlers, so a leak checker does not
     * report those values as lost.
     */
    fflush(stderr);
    _Exit(1);
}

size_t xo_normalize_align(uint64_t align) {
    if (align == 0) {
        return 1;
    }
    if ((align & (align - 1)) != 0 || align > SIZE_MAX) {
        xo_rt_fatal("allocation alignment must be a power of two");
    }
    return (size_t)align;
}

uintptr_t xo_align_up(uintptr_t val, size_t align) {
    size_t mask = align - 1;
    if (val > UINTPTR_MAX - mask) {
        xo_rt_fatal("allocation address overflow");
    }
    return (val + mask) & ~mask;
}

size_t xo_mul_size(size_t a, size_t b) {
    if (a != 0 && b > SIZE_MAX / a) {
        xo_rt_fatal("allocation size overflow");
    }
    return a * b;
}

static size_t xo_next_chunk_size(size_t current) {
    if (current < XO_REGION_INITIAL_CHUNK) {
        return XO_REGION_INITIAL_CHUNK;
    }
    if (current >= XO_REGION_MAX_CHUNK || current > XO_REGION_MAX_CHUNK / 2) {
        return XO_REGION_MAX_CHUNK;
    }
    return current * 2;
}

typedef struct xo_rt_atomic_stats_t {
    _Atomic(uint64_t) region_inits;
    _Atomic(uint64_t) region_allocs;
    _Atomic(uint64_t) region_bytes;
    _Atomic(uint64_t) region_chunks;
    _Atomic(uint64_t) rc_allocs;
    _Atomic(uint64_t) rc_bytes;
    _Atomic(uint64_t) rc_retains;
    _Atomic(uint64_t) rc_releases;
    _Atomic(uint64_t) rc_frees;
} xo_rt_atomic_stats_t;

uint8_t xo_rt_stats_enabled = 0;
static xo_rt_atomic_stats_t xo_rt_stats = {0};

void xo_rt_stats_reset(bool enable) {
    atomic_store_explicit(&xo_rt_stats.region_inits, 0, memory_order_relaxed);
    atomic_store_explicit(&xo_rt_stats.region_allocs, 0, memory_order_relaxed);
    atomic_store_explicit(&xo_rt_stats.region_bytes, 0, memory_order_relaxed);
    atomic_store_explicit(&xo_rt_stats.region_chunks, 0, memory_order_relaxed);
    atomic_store_explicit(&xo_rt_stats.rc_allocs, 0, memory_order_relaxed);
    atomic_store_explicit(&xo_rt_stats.rc_bytes, 0, memory_order_relaxed);
    atomic_store_explicit(&xo_rt_stats.rc_retains, 0, memory_order_relaxed);
    atomic_store_explicit(&xo_rt_stats.rc_releases, 0, memory_order_relaxed);
    atomic_store_explicit(&xo_rt_stats.rc_frees, 0, memory_order_relaxed);
    xo_rt_stats_enabled = enable ? 1u : 0u;
    if (enable) {
        xo_rt_mem_reset();
    }
}

xo_rt_stats_t xo_rt_stats_get(void) {
    xo_rt_stats_t st = {
        .region_inits = atomic_load_explicit(&xo_rt_stats.region_inits, memory_order_relaxed),
        .region_allocs = atomic_load_explicit(&xo_rt_stats.region_allocs, memory_order_relaxed),
        .region_bytes = atomic_load_explicit(&xo_rt_stats.region_bytes, memory_order_relaxed),
        .region_chunks = atomic_load_explicit(&xo_rt_stats.region_chunks, memory_order_relaxed),
        .rc_allocs = atomic_load_explicit(&xo_rt_stats.rc_allocs, memory_order_relaxed),
        .rc_bytes = atomic_load_explicit(&xo_rt_stats.rc_bytes, memory_order_relaxed),
        .rc_retains = atomic_load_explicit(&xo_rt_stats.rc_retains, memory_order_relaxed),
        .rc_releases = atomic_load_explicit(&xo_rt_stats.rc_releases, memory_order_relaxed),
        .rc_frees = atomic_load_explicit(&xo_rt_stats.rc_frees, memory_order_relaxed),
        .peak_bytes = (uint64_t)xo_rt_mem_peak(),
    };
    return st;
}

void xo_region_init(xo_region_t *r) {
    if (r == nullptr) {
        xo_rt_fatal("xo_region_init called with NULL region");
    }
    if (xo_rt_stats_enabled) {
        atomic_fetch_add_explicit(&xo_rt_stats.region_inits, 1, memory_order_relaxed);
    }
    r->head = nullptr;
    r->cur = r->inline_buf;
    r->end = r->inline_buf + sizeof r->inline_buf;
    r->next_size = XO_REGION_INITIAL_CHUNK;
}

void *xo_region_alloc(xo_region_t *r, uint64_t size, uint64_t align) {
    if (r == nullptr) {
        xo_rt_fatal("xo_region_alloc called with NULL region");
    }
    size_t a = xo_normalize_align(align);
    if (size == 0) {
        return nullptr;
    }
    if (size > SIZE_MAX) {
        xo_rt_fatal("region allocation size overflow");
    }
    size_t sz = (size_t)size;
    if (xo_rt_stats_enabled) {
        atomic_fetch_add_explicit(&xo_rt_stats.region_allocs, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&xo_rt_stats.region_bytes, size, memory_order_relaxed);
    }

    /* Fast path: bump inside the active chunk. */
    if (r->cur != nullptr) {
        uintptr_t p = xo_align_up((uintptr_t)r->cur, a);
        uintptr_t end = (uintptr_t)r->end;
        if (p <= end && sz <= end - p) {
            r->cur = (uint8_t *)(p + sz);
            return (void *)p;
        }
    }

    size_t hdr_size = sizeof(xo_region_chunk_t);
    size_t next_sz = r->next_size >= XO_REGION_INITIAL_CHUNK ? r->next_size
                                                             : XO_REGION_INITIAL_CHUNK;

    /*
     * Check whether the allocation fits in a fresh default chunk even in the
     * worst-case alignment padding scenario.
     */
    size_t usable_default = next_sz > hdr_size ? next_sz - hdr_size : 0;
    bool needs_dedicated = (sz > usable_default) || ((a - 1) > usable_default - sz);

    if (needs_dedicated) {
        if (sz > SIZE_MAX - hdr_size || (a - 1) > SIZE_MAX - hdr_size - sz) {
            xo_rt_fatal("region allocation size overflow");
        }
        size_t total = hdr_size + (a - 1) + sz;
        xo_rt_mem_reserve(total);
        xo_region_chunk_t *chunk = xo_heap_alloc(total);
        if (chunk == nullptr) {
            xo_rt_mem_release(total);
            xo_rt_fatal("out of memory in region allocation");
        }
        chunk->alloc_size = total;
        if (xo_rt_stats_enabled) {
            atomic_fetch_add_explicit(&xo_rt_stats.region_chunks, 1, memory_order_relaxed);
        }
        /*
         * Insert dedicated chunks behind the active chunk so bumping keeps
         * using any free space remaining in `r->head`.
         */
        if (r->head != nullptr) {
            chunk->next = r->head->next;
            r->head->next = chunk;
        } else {
            chunk->next = nullptr;
            r->head = chunk;
        }
        uintptr_t base = (uintptr_t)chunk + hdr_size;
        uintptr_t aligned = xo_align_up(base, a);
        return (void *)aligned;
    }

    xo_rt_mem_reserve(next_sz);
    xo_region_chunk_t *chunk = xo_heap_alloc(next_sz);
    if (chunk == nullptr) {
        xo_rt_mem_release(next_sz);
        xo_rt_fatal("out of memory in region allocation");
    }
    chunk->alloc_size = next_sz;
    if (xo_rt_stats_enabled) {
        atomic_fetch_add_explicit(&xo_rt_stats.region_chunks, 1, memory_order_relaxed);
    }
    chunk->next = r->head;
    r->head = chunk;
    r->next_size = xo_next_chunk_size(next_sz);

    uint8_t *raw_start = (uint8_t *)chunk + hdr_size;
    uint8_t *raw_end = (uint8_t *)chunk + next_sz;
    uintptr_t aligned = xo_align_up((uintptr_t)raw_start, a);
    r->cur = (uint8_t *)(aligned + sz);
    r->end = raw_end;
    return (void *)aligned;
}

void xo_region_destroy(xo_region_t *r) {
    if (r == nullptr) {
        return;
    }
    xo_region_chunk_t *chunk = r->head;
    while (chunk != nullptr) {
        xo_region_chunk_t *next = chunk->next;
        size_t alloc_size = chunk->alloc_size;
        xo_heap_free(chunk, alloc_size);
        xo_rt_mem_release(alloc_size);
        chunk = next;
    }
    r->head = nullptr;
    r->cur = nullptr;
    r->end = nullptr;
    r->next_size = 0;
}

void *xo_rc_alloc(uint64_t size, uint64_t align, void (*drop_fn)(void *payload)) {
    size_t req_align = xo_normalize_align(align);
    size_t hdr_align = alignof(xo_rc_header_t);
    size_t eff_align = req_align > hdr_align ? req_align : hdr_align;
    if (size > SIZE_MAX) {
        xo_rt_fatal("refcount allocation size overflow");
    }
    size_t sz = (size_t)size;
    size_t hdr_size = sizeof(xo_rc_header_t);
    if (sz > SIZE_MAX - hdr_size || (eff_align - 1) > SIZE_MAX - hdr_size - sz) {
        xo_rt_fatal("refcount allocation size overflow");
    }
    size_t total = hdr_size + (eff_align - 1) + sz;
    xo_rt_mem_reserve(total);
    void *raw = xo_heap_alloc(total);
    if (raw == nullptr) {
        xo_rt_mem_release(total);
        xo_rt_fatal("out of memory in refcount allocation");
    }
    if (xo_rt_stats_enabled) {
        atomic_fetch_add_explicit(&xo_rt_stats.rc_allocs, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&xo_rt_stats.rc_bytes, size, memory_order_relaxed);
    }
    uintptr_t base = (uintptr_t)raw + hdr_size;
    uintptr_t payload = xo_align_up(base, eff_align);
    xo_rc_header_t *hdr = ((xo_rc_header_t *)payload) - 1;
    atomic_init(&hdr->count, 1);
    hdr->drop_fn = drop_fn;
    hdr->raw_alloc = raw;
    hdr->alloc_size = total;
    return (void *)payload;
}

/* Changes the size of a block of bytes that has one owner; it may move. */
void *xo_rc_resize(void *payload, size_t size) {
    xo_rc_header_t *hdr = ((xo_rc_header_t *)payload) - 1;
    size_t before = (size_t)((uint8_t *)payload - (uint8_t *)hdr->raw_alloc);
    size_t old = hdr->alloc_size;
    if (size > SIZE_MAX - before) {
        xo_rt_fatal("refcount allocation size overflow");
    }
    xo_rt_mem_resize(old, before + size);
    uint8_t *raw = xo_heap_resize(hdr->raw_alloc, old, before + size);
    if (raw == nullptr) {
        xo_rt_fatal("out of memory in refcount allocation");
    }
    hdr = ((xo_rc_header_t *)(raw + before)) - 1;
    hdr->raw_alloc = raw;
    hdr->alloc_size = before + size;
    return raw + before;
}

void xo_rc_bad_retain(void) {
    xo_rt_fatal("xo_rc_retain on released object");
}

void xo_rc_bad_overflow(void) {
    xo_rt_fatal("refcount overflow");
}

void xo_rc_bad_release(void) {
    xo_rt_fatal("xo_rc_release on already-released object");
}

void xo_rc_release_zero(void *payload) {
    if (payload == nullptr) {
        return;
    }
    xo_rc_header_t *hdr = ((xo_rc_header_t *)payload) - 1;
    void (*drop_fn)(void *) = hdr->drop_fn;
    void *raw = hdr->raw_alloc;
    size_t alloc_size = hdr->alloc_size;
    if (drop_fn != nullptr) {
        drop_fn(payload);
    }
    xo_heap_free(raw, alloc_size);
    xo_rt_mem_release(alloc_size);
}

void xo_rc_retain(void *payload) {
    if (payload == nullptr) {
        return;
    }
    xo_rc_header_t *hdr = ((xo_rc_header_t *)payload) - 1;
    size_t prev = atomic_fetch_add_explicit(&hdr->count, 1, memory_order_relaxed);
    if (prev == 0) {
        xo_rc_bad_retain();
    }
    if (prev == SIZE_MAX) {
        xo_rc_bad_overflow();
    }
    if (xo_rt_stats_enabled) {
        atomic_fetch_add_explicit(&xo_rt_stats.rc_retains, 1, memory_order_relaxed);
    }
}

void xo_rc_release(void *payload) {
    if (payload == nullptr) {
        return;
    }
    xo_rc_header_t *hdr = ((xo_rc_header_t *)payload) - 1;
    if (xo_rt_stats_enabled) {
        atomic_fetch_add_explicit(&xo_rt_stats.rc_releases, 1, memory_order_relaxed);
    }
    size_t prev = atomic_fetch_sub_explicit(&hdr->count, 1, memory_order_acq_rel);
    if (prev == 0) {
        xo_rc_bad_release();
    }
    if (prev == 1) {
        if (xo_rt_stats_enabled) {
            atomic_fetch_add_explicit(&xo_rt_stats.rc_frees, 1, memory_order_relaxed);
        }
        xo_rc_release_zero(payload);
    }
}

