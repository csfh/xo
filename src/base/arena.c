/*
 * base/arena.c - Linked-block bump allocator declared in base/arena.h.
 */

#include "base/arena.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__SANITIZE_ADDRESS__)
#define XO_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define XO_ASAN 1
#endif
#endif

#ifdef XO_ASAN
#include <sanitizer/asan_interface.h>
#define ARENA_POISON(addr, size)   ASAN_POISON_MEMORY_REGION((addr), (size))
#define ARENA_UNPOISON(addr, size) ASAN_UNPOISON_MEMORY_REGION((addr), (size))
#define ARENA_REDZONE              alignof(max_align_t)
#else
#define ARENA_POISON(addr, size)   ((void)(addr), (void)(size))
#define ARENA_UNPOISON(addr, size) ((void)(addr), (void)(size))
#define ARENA_REDZONE              ((size_t)0)
#endif

#ifdef XO_TEST
/* Lets `count` heap allocations succeed, fails the next one, then disables itself. */
static int arena_fail_countdown = -1;

void arena_test_fail_after(int count);

void arena_test_fail_after(int count) {
    arena_fail_countdown = count;
}

static bool arena_should_fail(void) {
    if (arena_fail_countdown < 0) {
        return false;
    }
    if (arena_fail_countdown == 0) {
        arena_fail_countdown = -1;
        return true;
    }
    arena_fail_countdown--;
    return false;
}
#else
static bool arena_should_fail(void) {
    return false;
}
#endif

typedef struct arena_block_t {
    unsigned char *data;
    size_t used;
    size_t capacity;
    struct arena_block_t *next;
} arena_block_t;

struct arena_t {
    arena_block_t *head;
    arena_block_t *current;
    size_t default_capacity;
};

static bool align_up(size_t value, size_t align, size_t *out) {
    size_t rem = value % align;
    if (rem == 0) {
        *out = value;
        return true;
    }
    size_t pad = align - rem;
    if (value > SIZE_MAX - pad) {
        return false;
    }
    *out = value + pad;
    return true;
}

static arena_block_t *arena_block_create(size_t capacity) {
    if (arena_should_fail()) {
        return NULL;
    }
    arena_block_t *block = malloc(sizeof(*block));
    if (block == NULL) {
        return NULL;
    }
    block->data = malloc(capacity);
    if (block->data == NULL) {
        free(block);
        return NULL;
    }
    block->used = 0;
    block->capacity = capacity;
    block->next = NULL;
    ARENA_POISON(block->data, capacity);
    return block;
}

arena_t *arena_create(size_t capacity) {
    if (capacity == 0 || arena_should_fail()) {
        return NULL;
    }
    arena_t *arena = malloc(sizeof(*arena));
    if (arena == NULL) {
        return NULL;
    }
    arena_block_t *block = arena_block_create(capacity);
    if (block == NULL) {
        free(arena);
        return NULL;
    }
    arena->head = block;
    arena->current = block;
    arena->default_capacity = capacity;
    return arena;
}

void arena_destroy(arena_t *arena) {
    if (arena == NULL) {
        return;
    }
    arena_block_t *block = arena->head;
    while (block != NULL) {
        arena_block_t *next = block->next;
        ARENA_UNPOISON(block->data, block->capacity);
        free(block->data);
        free(block);
        block = next;
    }
    free(arena);
}

void *arena_alloc(arena_t *arena, size_t size) {
    if (arena == NULL || size == 0) {
        return NULL;
    }
    const size_t align = alignof(max_align_t);
    arena_block_t *block = arena->current;

    for (;;) {
        size_t offset = block->used;
        bool can_fit = true;
        if (offset > 0) {
            if (offset > SIZE_MAX - ARENA_REDZONE) {
                can_fit = false;
            } else {
                offset += ARENA_REDZONE;
            }
        }

        size_t aligned_offset = 0;
        if (can_fit &&
            align_up(offset, align, &aligned_offset) &&
            aligned_offset <= block->capacity &&
            size <= block->capacity - aligned_offset) {
            void *ptr = block->data + aligned_offset;
            block->used = aligned_offset + size;
            ARENA_UNPOISON(ptr, size);
            /* Keep `current` on earlier reusable blocks when an oversized request jumps ahead. */
            if (size <= arena->default_capacity) {
                arena->current = block;
            }
            return ptr;
        }
        if (block->next == NULL) {
            break;
        }
        block = block->next;
    }

    size_t new_capacity = size > arena->default_capacity ? size : arena->default_capacity;
    arena_block_t *new_block = arena_block_create(new_capacity);
    if (new_block == NULL) {
        return NULL;
    }
    block->next = new_block;
    /* Do not advance `current` onto an already-full oversized block. */
    if (size <= arena->default_capacity) {
        arena->current = new_block;
    }
    new_block->used = size;
    ARENA_UNPOISON(new_block->data, size);
    return new_block->data;
}

void arena_reset(arena_t *arena) {
    if (arena == NULL) {
        return;
    }
    for (arena_block_t *block = arena->head; block != NULL; block = block->next) {
        block->used = 0;
        ARENA_POISON(block->data, block->capacity);
    }
    arena->current = arena->head;
}

void *arena_alloc_zeroed(arena_t *arena, size_t size) {
    void *ptr = arena_alloc(arena, size);
    if (ptr != NULL) {
        memset(ptr, 0, size);
    }
    return ptr;
}

char *arena_strndup(arena_t *arena, const char *s, size_t len) {
    if (len == SIZE_MAX || (s == NULL && len > 0)) {
        return NULL;
    }
    char *copy = arena_alloc(arena, len + 1);
    if (copy == NULL) {
        return NULL;
    }
    if (len > 0) {
        memcpy(copy, s, len);
    }
    copy[len] = '\0';
    return copy;
}

char *arena_strdup(arena_t *arena, const char *s) {
    if (s == NULL) {
        return NULL;
    }
    return arena_strndup(arena, s, strlen(s));
}

void arena_print_debug(const arena_t *arena) {
    if (arena == NULL) {
        printf("arena: (null)\n");
        return;
    }
    size_t block_count = 0;
    size_t total_used = 0;
    size_t total_capacity = 0;
    for (const arena_block_t *block = arena->head; block != NULL; block = block->next) {
        block_count++;
        total_used += block->used;
        total_capacity += block->capacity;
    }
    printf("arena %p: blocks=%zu default_capacity=%zu used=%zu/%zu\n",
           (const void *)arena,
           block_count,
           arena->default_capacity,
           total_used,
           total_capacity);
    size_t index = 0;
    for (const arena_block_t *block = arena->head; block != NULL; block = block->next) {
        printf("  block[%zu]%s: data=%p used=%zu/%zu\n",
               index,
               (block == arena->current) ? " (current)" : "",
               (const void *)block->data,
               block->used,
               block->capacity);
        index++;
    }
}
