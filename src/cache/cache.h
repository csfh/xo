/*
 * cache/cache.h - Content-addressed on-disk object cache keyed by BLAKE3.
 *
 * Stores compiled native PIC object files under:
 *   $XO_CACHE_DIR/v1/<hh>/<64-hex-blake3>.xoc
 * (falling back to $XDG_CACHE_HOME/xo, then $HOME/.cache/xo).
 *
 * Writes are atomic (`tmp.<pid>` + `rename()`). Any missing, unwritable, or
 * corrupt entry gracefully degrades to a cache miss.
 */

#ifndef XO_CACHE_CACHE_H
#define XO_CACHE_CACHE_H

#include <stddef.h>
#include <stdint.h>

#include "base/arena.h"
#include "base/blake3.h"
#include "types/types.h"

typedef struct xo_cache_entry_t {
    type_id_t main_return_type;
    bool main_uses_wrapper;
    const uint8_t *obj_bytes;
    size_t obj_size;
} xo_cache_entry_t;

typedef struct xo_cache_stats_t {
    const char *dir;
    uint64_t entries;
    uint64_t bytes;
    bool available;
} xo_cache_stats_t;

/* Returns the resolved cache directory in `arena`, or NULL if disabled/unavailable. */
const char *xo_cache_dir(arena_t *arena);

/* Looks up `key` in the cache. Copies the object bytes into `arena` on hit. */
bool xo_cache_get(arena_t *arena, const uint8_t key[XO_BLAKE3_OUT_LEN],
                  xo_cache_entry_t *out);

/* Atomically stores `entry` under `key`. Returns false only on error (non-fatal). */
bool xo_cache_put(arena_t *arena, const uint8_t key[XO_BLAKE3_OUT_LEN],
                  const xo_cache_entry_t *entry);

/* Counts cached entries and total bytes on disk. */
xo_cache_stats_t xo_cache_stats(arena_t *arena);

/* Removes all cached `.xoc` entries; returns number of removed files. */
uint64_t xo_cache_clear(arena_t *arena);

#endif
