/*
 * base/array.c - Growth and push helpers behind the array macros in base/array.h.
 */

#include "base/array.h"

#include <stdint.h>
#include <string.h>

/* Smallest capacity allocated on first growth, to avoid tiny reallocations. */
#define ARRAY_MIN_CAP 8

bool array_reserve_(arena_t *arena, void *items_slot, size_t len,
                    size_t *cap, size_t need, size_t elem_size) {
    if (items_slot == NULL || cap == NULL || elem_size == 0) {
        return false;
    }
    if (need <= *cap) {
        return true;
    }
    if (arena == NULL) {
        return false;
    }

    /* Double the current capacity, but never below `need` or the minimum. */
    size_t new_cap = *cap > SIZE_MAX / 2 ? SIZE_MAX : *cap * 2;
    if (new_cap < need) {
        new_cap = need;
    }
    if (new_cap < ARRAY_MIN_CAP) {
        new_cap = ARRAY_MIN_CAP;
    }
    if (new_cap > SIZE_MAX / elem_size) {
        /* Doubling overflowed the byte count; fall back to the exact need. */
        new_cap = need;
        if (new_cap > SIZE_MAX / elem_size) {
            return false;
        }
    }

    void *grown = arena_alloc(arena, new_cap * elem_size);
    if (grown == NULL) {
        return false;
    }

    void *old_items = NULL;
    memcpy(&old_items, items_slot, sizeof(old_items));
    if (len > 0 && old_items != NULL) {
        memcpy(grown, old_items, len * elem_size);
    }

    memcpy(items_slot, &grown, sizeof(grown));
    *cap = new_cap;
    return true;
}

bool array_push_(arena_t *arena, void *items_slot, size_t *len, size_t *cap,
                 const void *value, size_t elem_size) {
    if (items_slot == NULL || len == NULL || cap == NULL || value == NULL ||
        elem_size == 0 || *len == SIZE_MAX) {
        return false;
    }

    size_t old_len = *len;
    if (old_len >= *cap &&
        !array_reserve_(arena, items_slot, old_len, cap, old_len + 1, elem_size)) {
        return false;
    }

    void *items = NULL;
    memcpy(&items, items_slot, sizeof(items));
    memcpy((unsigned char *)items + old_len * elem_size, value, elem_size);
    *len = old_len + 1;
    return true;
}
