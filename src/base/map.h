/*
 * base/map.h - Arena-backed hash map from string slices to pointers.
 *
 * Open addressing with linear probing over a power-of-two table, hashed with
 * FNV-1a (str_hash()). The table doubles once it is three-quarters full;
 * growth allocates a new table from the arena and the old one is abandoned
 * until the arena is reset. There is no removal, which suits symbol tables
 * and interning that live as long as their arena.
 *
 * Keys are copied into the arena on first insert, so callers may pass slices
 * into short-lived buffers. Values are stored as-is and are not owned.
 *
 * Calling arena_reset() on the backing arena invalidates the table and all
 * copied keys; call map_init() again before reusing the map_t.
 *
 *   map_t names;
 *   map_init(&names, arena);
 *   if (!map_put(&names, STR("main"), fn)) { ... out of memory ... }
 *   fn_t *found = map_get(&names, STR("main"));
 */

#ifndef XO_BASE_MAP_H
#define XO_BASE_MAP_H

#include <stddef.h>
#include <stdint.h>

#include "base/arena.h"
#include "base/str.h"

/* One table slot. A slot is empty when `key.ptr` is NULL. */
typedef struct map_entry_t {
    str_t key;
    uint64_t hash;
    void *value;
} map_entry_t;

typedef struct map_t {
    /* Arena that owns the table and the copied keys. */
    arena_t *arena;
    /* Table of `cap` slots (a power of two), or NULL before the first insert. */
    map_entry_t *entries;
    /* Number of occupied slots. */
    size_t len;
    /* Number of slots in `entries`. */
    size_t cap;
} map_t;

/* Initializes an empty map that allocates from `arena`. Allocates nothing yet. */
void map_init(map_t *map, arena_t *arena);

/*
 * Inserts `key` -> `value`, or replaces the value if `key` is already present.
 * Returns false (leaving the map unchanged) if an allocation fails.
 */
[[nodiscard]] bool map_put(map_t *map, str_t key, void *value);

/*
 * Looks up `key`. Returns true and stores the value in `*out` (when `out` is
 * not NULL) if present; returns false otherwise.
 */
bool map_lookup(const map_t *map, str_t key, void **out);

/* Returns the value for `key`, or NULL if absent. Use map_lookup() to tell a NULL value from a miss. */
void *map_get(const map_t *map, str_t key);

/* True when `key` is present. */
bool map_has(const map_t *map, str_t key);

/*
 * Iterates over entries in unspecified order. Start with `*iter = 0`; each
 * call that returns true yields the next entry (either out-pointer may be
 * NULL). Inserting during iteration invalidates the iterator.
 *
 *   size_t it = 0; str_t k; void *v;
 *   while (map_next(&map, &it, &k, &v)) { ... }
 */
bool map_next(const map_t *map, size_t *iter, str_t *key, void **value);

#endif
