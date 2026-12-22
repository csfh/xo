/*
 * runtime/xo_rt_hotswap.c - Address-stable atomic dispatch table, shutdown
 * flag, and monotonic time / interruptible sleep helpers.
 *
 * Zero LLVM dependency and zero extra link libraries beyond C23/libc.
 */

#define _POSIX_C_SOURCE 200809L

#include "xo_internal.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <time.h>

typedef struct xo_fn_chunk_t {
    _Atomic(void *) slots[XO_FN_SLOT_CHUNK];
} xo_fn_chunk_t;

/* Protects chunk array growth, slot allocation, and table reset. */
static atomic_flag fn_table_lock = ATOMIC_FLAG_INIT;
static xo_fn_chunk_t **fn_chunks = nullptr;
static size_t fn_chunks_len = 0;
static size_t fn_chunks_cap = 0;
static uint32_t fn_slots_len = 0;

/* Atomic shutdown flag safe to set from SIGINT/SIGTERM handlers. */
static _Atomic(int) rt_stop_flag = 0;

/* Flag set when `<main>` executes `! expr` (cleared when consumed). */
static _Atomic(int) rt_err_exit_flag = 0;

void xo_set_err_exit(void) {
    atomic_store_explicit(&rt_err_exit_flag, 1, memory_order_release);
}

int xo_take_err_exit(void) {
    return atomic_exchange_explicit(&rt_err_exit_flag, 0, memory_order_acq_rel);
}

/* Optional thread-local hook invoked by `xo_sleep_ms()` when stop is requested. */
static _Thread_local void (*rt_stop_hook)(void) = nullptr;

static void lock_table(void) {
    while (atomic_flag_test_and_set_explicit(&fn_table_lock, memory_order_acquire)) {
    }
}

static void unlock_table(void) {
    atomic_flag_clear_explicit(&fn_table_lock, memory_order_release);
}

uint32_t xo_fn_slot_alloc(void *initial_fn) {
    lock_table();
    uint32_t slot_id = fn_slots_len;
    size_t chunk_idx = (size_t)slot_id / XO_FN_SLOT_CHUNK;
    size_t offset = (size_t)slot_id % XO_FN_SLOT_CHUNK;

    if (chunk_idx >= fn_chunks_len) {
        if (fn_chunks_len == fn_chunks_cap) {
            size_t next_cap = fn_chunks_cap == 0 ? 4 : fn_chunks_cap * 2;
            xo_fn_chunk_t **grown = realloc(fn_chunks, next_cap * sizeof *grown);
            if (grown == nullptr) {
                unlock_table();
                xo_rt_fatal("out of memory growing function dispatch table");
            }
            fn_chunks = grown;
            fn_chunks_cap = next_cap;
        }
        /* Each chunk is individually heap-allocated so existing slot pointers never move. */
        xo_fn_chunk_t *chunk = calloc(1, sizeof *chunk);
        if (chunk == nullptr) {
            unlock_table();
            xo_rt_fatal("out of memory allocating function dispatch chunk");
        }
        fn_chunks[fn_chunks_len++] = chunk;
    }

    atomic_store_explicit(&fn_chunks[chunk_idx]->slots[offset], initial_fn, memory_order_release);
    fn_slots_len = slot_id + 1;
    unlock_table();
    return slot_id;
}

_Atomic(void *) *xo_fn_slot_addr(uint32_t slot_id) {
    lock_table();
    if (slot_id >= fn_slots_len) {
        unlock_table();
        return nullptr;
    }
    size_t chunk_idx = (size_t)slot_id / XO_FN_SLOT_CHUNK;
    size_t offset = (size_t)slot_id % XO_FN_SLOT_CHUNK;
    _Atomic(void *) *addr = &fn_chunks[chunk_idx]->slots[offset];
    unlock_table();
    return addr;
}

void xo_fn_slot_store(uint32_t slot_id, void *fn) {
    _Atomic(void *) *addr = xo_fn_slot_addr(slot_id);
    if (addr == nullptr) {
        xo_rt_fatal("xo_fn_slot_store called with invalid slot id");
    }
    atomic_store_explicit(addr, fn, memory_order_release);
}

void *xo_fn_slot_load(uint32_t slot_id) {
    _Atomic(void *) *addr = xo_fn_slot_addr(slot_id);
    if (addr == nullptr) {
        return nullptr;
    }
    return atomic_load_explicit(addr, memory_order_acquire);
}

void xo_fn_table_reset(void) {
    lock_table();
    for (size_t i = 0; i < fn_chunks_len; i++) {
        free(fn_chunks[i]);
    }
    free(fn_chunks);
    fn_chunks = nullptr;
    fn_chunks_len = 0;
    fn_chunks_cap = 0;
    fn_slots_len = 0;
    unlock_table();
}

void xo_rt_request_stop(void) {
    atomic_store_explicit(&rt_stop_flag, 1, memory_order_release);
}

void xo_rt_clear_stop(void) {
    atomic_store_explicit(&rt_stop_flag, 0, memory_order_release);
}

int xo_rt_stop_requested(void) {
    return atomic_load_explicit(&rt_stop_flag, memory_order_acquire);
}

void xo_rt_set_stop_hook(void (*hook)(void)) {
    rt_stop_hook = hook;
}

void xo_rt_check_stop(void) {
    if (xo_rt_stop_requested() && rt_stop_hook != nullptr) {
        rt_stop_hook();
    }
}

int64_t xo_now_ms(void) {
    struct timespec ts = {0};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

void xo_sleep_ms(int64_t ms) {
    if (xo_rt_stop_requested()) {
        if (rt_stop_hook != nullptr) rt_stop_hook();
        return;
    }
    if (ms <= 0) {
        return;
    }
    int64_t deadline = xo_now_ms() + ms;
    for (;;) {
        if (xo_rt_stop_requested()) {
            if (rt_stop_hook != nullptr) rt_stop_hook();
            return;
        }
        int64_t remaining = deadline - xo_now_ms();
        if (remaining <= 0) {
            return;
        }
        /* Sleep in short slices so shutdown signals interrupt promptly. */
        int64_t slice = remaining > 10 ? 10 : remaining;
        struct timespec req = {
            .tv_sec = (time_t)(slice / 1000),
            .tv_nsec = (long)((slice % 1000) * 1000000L),
        };
        struct timespec rem = {0};
        while (nanosleep(&req, &rem) == -1 && errno == EINTR) {
            if (xo_rt_stop_requested()) {
                if (rt_stop_hook != nullptr) rt_stop_hook();
                return;
            }
            req = rem;
        }
    }
}
