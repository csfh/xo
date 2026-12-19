/*
 * base/map.c - Open-addressing hash map declared in base/map.h.
 */

#include "base/map.h"

#include <string.h>

/* Table size allocated on the first insert. Must be a power of two. */
#define MAP_MIN_CAP 16

void map_init(map_t *map, arena_t *arena) {
    if (map == NULL) {
        return;
    }
    map->arena = arena;
    map->entries = NULL;
    map->len = 0;
    map->cap = 0;
}

/*
 * Returns the slot holding `key`, or the empty slot where it would go.
 * Requires a non-empty table with at least one empty slot, which the load
 * factor guarantees.
 */
static map_entry_t *map_find_slot(map_entry_t *entries, size_t cap, str_t key, uint64_t hash) {
    size_t mask = cap - 1;
    for (size_t i = (size_t)hash & mask;; i = (i + 1) & mask) {
        map_entry_t *entry = &entries[i];
        if (entry->key.ptr == NULL) {
            return entry;
        }
        if (entry->hash == hash && str_eq(entry->key, key)) {
            return entry;
        }
    }
}

/* Moves every entry into a fresh, zeroed table of `new_cap` slots. */
static bool map_grow(map_t *map, size_t new_cap) {
    if (new_cap > SIZE_MAX / sizeof(map_entry_t)) {
        return false;
    }
    /* Relies on all-bits-zero NULL pointers (true on all LLVM targets). */
    map_entry_t *entries = arena_alloc_zeroed(map->arena, new_cap * sizeof(map_entry_t));
    if (entries == NULL) {
        return false;
    }

    for (size_t i = 0; i < map->cap; i++) {
        map_entry_t *old = &map->entries[i];
        if (old->key.ptr != NULL) {
            *map_find_slot(entries, new_cap, old->key, old->hash) = *old;
        }
    }

    map->entries = entries;
    map->cap = new_cap;
    return true;
}

bool map_put(map_t *map, str_t key, void *value) {
    if (map == NULL || map->arena == NULL || (key.ptr == NULL && key.len > 0)) {
        return false;
    }

    uint64_t hash = str_hash(key);

    if (map->cap > 0) {
        map_entry_t *entry = map_find_slot(map->entries, map->cap, key, hash);
        if (entry->key.ptr != NULL) {
            entry->value = value;
            return true;
        }
    }

    /*
     * Copy the key before growing so any allocation failure leaves `map`
     * completely unchanged. str_dup() NUL-terminates the copy, so even an
     * empty key gets a non-NULL `ptr` (distinguishing it from an empty slot).
     */
    str_t owned = str_dup(map->arena, key);
    if (owned.ptr == NULL) {
        return false;
    }

    /* Keep the load factor at or below 3/4 after this insert. Because `cap`
       is a power of two >= MAP_MIN_CAP (16), `(cap / 4) * 3` is exact and
       cannot overflow. */
    if (map->cap == 0 || map->len >= (map->cap / 4) * 3) {
        size_t new_cap = map->cap == 0 ? MAP_MIN_CAP : map->cap * 2;
        if (new_cap < map->cap || !map_grow(map, new_cap)) {
            return false;
        }
    }

    map_entry_t *entry = map_find_slot(map->entries, map->cap, owned, hash);
    entry->key = owned;
    entry->hash = hash;
    entry->value = value;
    map->len++;
    return true;
}

bool map_lookup(const map_t *map, str_t key, void **out) {
    if (map == NULL || map->cap == 0 || (key.ptr == NULL && key.len > 0)) {
        return false;
    }
    map_entry_t *entry = map_find_slot(map->entries, map->cap, key, str_hash(key));
    if (entry->key.ptr == NULL) {
        return false;
    }
    if (out != NULL) {
        *out = entry->value;
    }
    return true;
}

void *map_get(const map_t *map, str_t key) {
    void *value = NULL;
    map_lookup(map, key, &value);
    return value;
}

bool map_has(const map_t *map, str_t key) {
    return map_lookup(map, key, NULL);
}

bool map_next(const map_t *map, size_t *iter, str_t *key, void **value) {
    if (map == NULL || iter == NULL) {
        return false;
    }
    while (*iter < map->cap) {
        const map_entry_t *entry = &map->entries[(*iter)++];
        if (entry->key.ptr != NULL) {
            if (key != NULL) {
                *key = entry->key;
            }
            if (value != NULL) {
                *value = entry->value;
            }
            return true;
        }
    }
    return false;
}
