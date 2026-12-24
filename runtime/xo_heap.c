/*
 * runtime/xo_heap.c - Memory for values, whose size is known when it is freed.
 *
 * Tasks hand values to each other, so memory is often freed by another thread
 * than the one that took it. malloc() makes threads wait for each other then.
 * Here a freed block stays with the thread that freed it, which uses it again.
 *
 * Blocks come in a few sizes. For each size a thread has two stacks of free
 * blocks, up to a batch in each. When both are full it hands one batch to all
 * threads, and when both are empty it takes one. Without any, blocks are cut
 * from a chunk, and a thread that ends leaves the rest of its chunk to others.
 * Chunks are never given back, and larger blocks are malloc()'s.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "xo_internal.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

/* Sanitizers find wrong use of memory only when each block is malloc()'s. The
 * unit test of this file asks for the real thing. */
#ifndef XO_HEAP_TEST
#if defined(__SANITIZE_ADDRESS__)
#define XO_HEAP_PLAIN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define XO_HEAP_PLAIN 1
#endif
#endif
#endif

#ifdef XO_HEAP_PLAIN

void *xo_heap_alloc(size_t size) {
    return malloc(size);
}

void xo_heap_free(void *at, size_t size) {
    (void)size;
    free(at);
}

void *xo_heap_resize(void *at, size_t old_size, size_t size) {
    (void)old_size;
    return realloc(at, size);
}

void xo_heap_leave(void) {
}

#else

/* Sizes are multiples of 32 up to 1024, then four for each power of two. */
static constexpr size_t STEP = 32;
static constexpr size_t FINE = 1024;
static constexpr uint32_t FINE_KINDS = 32;
static constexpr uint32_t DOUBLINGS = 7;
static constexpr size_t LARGEST = FINE << DOUBLINGS;
static constexpr uint32_t KINDS = FINE_KINDS + DOUBLINGS * 4;
static constexpr size_t CHUNK = 1024 * 1024; /* the first of a thread */
static constexpr size_t HUGE = 2 * CHUNK;    /* the others, each a huge page */

/* A free block. The first of a batch holds the next batch. */
typedef struct block_t {
    struct block_t *next;
    struct block_t *next_batch;
    size_t count; /* in this batch */
} block_t;

typedef struct stack_t {
    block_t *top;
    size_t count;
} stack_t;

typedef struct kind_t {
    stack_t used;
    stack_t spare; /* empty or a full batch */
} kind_t;

static thread_local kind_t tls_kinds[KINDS];
static thread_local uint8_t *tls_chunk = nullptr;
static thread_local size_t tls_chunk_left = 0;
static thread_local bool tls_has_chunk = false;

/* Batches that threads left to each other. */
static pthread_mutex_t shared_mu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic(block_t *) shared[KINDS];
static block_t *rests = nullptr; /* of chunks, with their sizes as counts */

/* The kind of block for a size up to LARGEST, and the size of its blocks. */
static uint32_t kind_of(size_t *size) {
    if (*size <= FINE) {
        uint32_t kind = *size == 0 ? 0 : (uint32_t)((*size - 1) / STEP);
        *size = (kind + 1) * STEP;
        return kind;
    }
    uint32_t power = 63 - (uint32_t)__builtin_clzll(*size - 1);
    uint32_t shift = power - 2;
    size_t quarters = ((*size - 1) >> shift) + 1; /* 5 to 8 */
    *size = quarters << shift;
    return FINE_KINDS + (power - 10) * 4 + (uint32_t)quarters - 5;
}

/* How many blocks threads exchange at once. */
static size_t batch_of(size_t size) {
    size_t n = 32768 / size;
    return n < 2 ? 2 : n > 64 ? 64 : n;
}

static void give_batch(uint32_t kind, stack_t *s) {
    if (s->count == 0) {
        return;
    }
    s->top->count = s->count;
    pthread_mutex_lock(&shared_mu);
    s->top->next_batch = atomic_load_explicit(&shared[kind], memory_order_relaxed);
    atomic_store_explicit(&shared[kind], s->top, memory_order_relaxed);
    pthread_mutex_unlock(&shared_mu);
    *s = (stack_t){0};
}

static bool take_batch(uint32_t kind, stack_t *s) {
    if (atomic_load_explicit(&shared[kind], memory_order_relaxed) == nullptr) {
        return false;
    }
    pthread_mutex_lock(&shared_mu);
    block_t *top = atomic_load_explicit(&shared[kind], memory_order_relaxed);
    if (top != nullptr) {
        atomic_store_explicit(&shared[kind], top->next_batch, memory_order_relaxed);
        *s = (stack_t){.top = top, .count = top->count};
    }
    pthread_mutex_unlock(&shared_mu);
    return top != nullptr;
}

/* A thread that needs much memory gets it in huge pages: those take far less time
 * to set up and to give back than the many small ones they replace. */
static uint8_t *new_chunk(size_t *size) {
    *size = tls_has_chunk ? HUGE : CHUNK;
    if (!tls_has_chunk) {
        tls_has_chunk = true;
        return malloc(CHUNK);
    }
    uint8_t *chunk = aligned_alloc(HUGE, HUGE);
#ifdef MADV_HUGEPAGE
    if (chunk != nullptr) {
        (void)madvise(chunk, HUGE, MADV_HUGEPAGE); /* works without, too */
    }
#endif
    return chunk;
}

static uint8_t *take_rest(size_t *size) {
    pthread_mutex_lock(&shared_mu);
    block_t *rest = rests;
    if (rest != nullptr) {
        rests = rest->next_batch;
        *size = rest->count;
    }
    pthread_mutex_unlock(&shared_mu);
    return (uint8_t *)rest;
}

static void *cut(size_t size) {
    if (tls_chunk_left < size) {
        size_t got = 0;
        uint8_t *chunk = take_rest(&got);
        if (chunk == nullptr) {
            chunk = new_chunk(&got);
        }
        if (chunk == nullptr) {
            return nullptr;
        }
        tls_chunk = chunk;
        tls_chunk_left = got;
    }
    void *at = tls_chunk;
    tls_chunk += size;
    tls_chunk_left -= size;
    return at;
}

void *xo_heap_alloc(size_t size) {
    if (size > LARGEST) {
        return malloc(size);
    }
    uint32_t kind = kind_of(&size);
    kind_t *k = &tls_kinds[kind];
    if (k->used.count == 0) {
        if (k->spare.count > 0) {
            k->used = k->spare;
            k->spare = (stack_t){0};
        } else if (!take_batch(kind, &k->used)) {
            return cut(size);
        }
    }
    block_t *b = k->used.top;
    k->used.top = b->next;
    k->used.count--;
    return b;
}

void xo_heap_free(void *at, size_t size) {
    if (at == nullptr) {
        return;
    }
    if (size > LARGEST) {
        free(at);
        return;
    }
    uint32_t kind = kind_of(&size);
    kind_t *k = &tls_kinds[kind];
    if (k->used.count >= batch_of(size)) {
        give_batch(kind, &k->spare);
        k->spare = k->used;
        k->used = (stack_t){0};
    }
    block_t *b = at;
    b->next = k->used.top;
    k->used.top = b;
    k->used.count++;
}

void *xo_heap_resize(void *at, size_t old_size, size_t size) {
    if (at == nullptr) {
        return xo_heap_alloc(size);
    }
    if (old_size > LARGEST && size > LARGEST) {
        return realloc(at, size);
    }
    size_t old_block = old_size;
    size_t block = size;
    if (old_size <= LARGEST && size <= LARGEST && kind_of(&old_block) == kind_of(&block)) {
        return at;
    }
    void *moved = xo_heap_alloc(size);
    if (moved != nullptr) {
        memcpy(moved, at, old_size < size ? old_size : size);
        xo_heap_free(at, old_size);
    }
    return moved;
}

void xo_heap_leave(void) {
    for (uint32_t kind = 0; kind < KINDS; kind++) {
        give_batch(kind, &tls_kinds[kind].used);
        give_batch(kind, &tls_kinds[kind].spare);
    }
    if (tls_chunk_left >= LARGEST) {
        block_t *rest = (block_t *)tls_chunk;
        rest->count = tls_chunk_left;
        pthread_mutex_lock(&shared_mu);
        rest->next_batch = rests;
        rests = rest;
        pthread_mutex_unlock(&shared_mu);
    }
    tls_chunk_left = 0;
}

#endif
