/*
 * cache/cache.h - Per-function content-addressed on-disk object cache.
 *
 * Stores raw relocatable PIC object files (`.o`) shared by `xo run`,
 * `xo bench`, and `xo build` under:
 *   $XO_CACHE_DIR/v<schema>/fn/<hh>/<64-hex-blake3>.o
 * (falling back to $XDG_CACHE_HOME/xo, then $HOME/.cache/xo).
 *
 * `xo verify` keeps its proven verdicts under `v<schema>/verify/`.
 *
 * Writes are atomic (`<path>.tmp.<pid>` in the same directory + `rename()`).
 * Any missing, unreadable, unwritable, empty, or corrupt entry gracefully
 * degrades to a cache miss. `xo cache stats` and `xo cache clear` also handle
 * leftover legacy whole-module `v1/<hh>/<hex>.xoc` entries.
 */

#ifndef XO_CACHE_CACHE_H
#define XO_CACHE_CACHE_H

#include <stddef.h>
#include <stdint.h>

#include "base/arena.h"
#include "base/blake3.h"

typedef struct xo_cache_stats_t {
    const char *dir;
    uint64_t entries;        /* v<schema>/fn/ .o entries */
    uint64_t bytes;
    uint64_t legacy_entries; /* leftover v1/ .xoc entries */
    uint64_t legacy_bytes;
    bool available;
} xo_cache_stats_t;

/* Returns the resolved cache directory in `arena`, or NULL if disabled/unavailable. */
const char *xo_cache_dir(arena_t *arena);

/*
 * Looks up a per-function `.o` for `key`. On hit:
 *   - writes the full path (in `arena`) to `*path_out` if non-NULL;
 *   - when `bytes_out` is non-NULL, reads and copies the raw `.o` bytes into
 *     `arena` and sets `*size_out`;
 *   - when `bytes_out` is NULL, checks readability and non-zero regular-file
 *     size via `stat()` and sets `*size_out` if non-NULL.
 */
bool xo_cache_get_fn(arena_t *arena, const uint8_t key[XO_BLAKE3_OUT_LEN],
                     const char **path_out, const uint8_t **bytes_out,
                     size_t *size_out);

/*
 * Atomically stores raw `.o` bytes under `key`. Returns false on any error
 * (non-fatal; caller continues with its in-memory object).
 */
bool xo_cache_put_fn(arena_t *arena, const uint8_t key[XO_BLAKE3_OUT_LEN],
                     const uint8_t *obj_bytes, size_t obj_size);

/*
 * Hot-swap indirect-dispatch cache namespace (`v<schema>/hs/<hh>/<64-hex>.o`),
 * kept strictly separate from direct-call `v<schema>/fn/`.
 */
bool xo_cache_get_hs(arena_t *arena, const uint8_t key[XO_BLAKE3_OUT_LEN],
                     const char **path_out, const uint8_t **bytes_out,
                     size_t *size_out);
bool xo_cache_put_hs(arena_t *arena, const uint8_t key[XO_BLAKE3_OUT_LEN],
                     const uint8_t *obj_bytes, size_t obj_size);

/*
 * Verification verdicts (`v<schema>/verify/<hh>/<64-hex>.ok`): the presence
 * of an entry says every obligation under `key` was proven.
 */
bool xo_cache_has_proof(arena_t *arena, const uint8_t key[XO_BLAKE3_OUT_LEN]);
bool xo_cache_put_proof(arena_t *arena, const uint8_t key[XO_BLAKE3_OUT_LEN]);

/* Counts cached entries and leftover legacy `.xoc` entries on disk. */
xo_cache_stats_t xo_cache_stats(arena_t *arena);

/* Removes all `.o` entries and leftover legacy `.xoc` entries; returns count. */
uint64_t xo_cache_clear(arena_t *arena);

#endif
