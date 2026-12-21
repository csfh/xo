/*
 * llvmgen/hotswap.h - Erlang-style per-function ORC LLJIT hot-swap engine.
 *
 * Overview
 * --------
 * Maintains a long-lived `LLVMOrcLLJITRef` plus a stable mapping from
 * specialization signature keys (`<name>(<param_types>)-><ret_type>`) to
 * address-stable runtime dispatch slots (`@xo.slot.<slot_id>` backed by
 * `runtime/xo_rt_hotswap.c`).
 *
 * Generation lifetime policy (v1)
 * -------------------------------
 * Each reload compiles only functions whose hot-swap hash changed (or brand-new
 * specializations), loads unseen `xo.h.<64-hex>` objects into a fresh
 * `LLVMOrcResourceTrackerRef`, verifies every symbol lookup succeeds, stores
 * new helper slots first, and finally flips updated existing slots with
 * `memory_order_release`. Prior generations remain mapped until
 * `xo_hotswap_destroy()` so in-flight stack frames (including deep recursion)
 * always finish safely on their original code.
 */

#ifndef XO_LLVMGEN_HOTSWAP_H
#define XO_LLVMGEN_HOTSWAP_H

#include <stddef.h>
#include <stdint.h>

#include "base/str.h"
#include "types/types.h"

typedef struct xo_hotswap_t xo_hotswap_t;

/* Statistics and diagnostics populated by `xo_hotswap_create` / `xo_hotswap_reload`. */
typedef struct xo_hotswap_stats_t {
    uint32_t gen;
    uint32_t swapped;
    uint32_t added;
    uint32_t unchanged;
    uint32_t cache_hits;
    uint32_t cache_misses;
    double elapsed_ms;
    /* Comma-separated names of swapped functions (heap-owned by `xo_hotswap_t`). */
    const char *swapped_names;
    /* Error diagnostic on failure (heap-owned by `xo_hotswap_t`). */
    const char *error;
} xo_hotswap_stats_t;

/*
 * Creates a hot-swap session and compiles generation 0 from `entry_path` /
 * `entry_src`. When `entry_src.ptr == NULL`, reads `entry_path` from disk.
 * Returns NULL on failure (writing a malloc'd message to `*err_out` if set,
 * or static string; caller does not need to free `*err_out` when using
 * `xo_hotswap_reload`, and should free `*err_out` only if specified — here
 * we write into `char err_buf[512]` via helper or return `xo_hotswap_create`).
 */
xo_hotswap_t *xo_hotswap_create(const char *entry_path, str_t entry_src,
                                bool use_cache, xo_hotswap_stats_t *stats_out,
                                char *err_buf, size_t err_cap);

/*
 * Reloads `entry_path` (or `entry_src` when `entry_src.ptr != NULL`) as the
 * next generation. On any lex/parse/check/lower/verify/compile/load/signature
 * error, leaves ALL running slots untouched and returns false with
 * `stats_out->error` populated.
 */
bool xo_hotswap_reload(xo_hotswap_t *hs, str_t entry_src,
                       xo_hotswap_stats_t *stats_out);

/* Returns the stable dispatch slot id for the first function matching `name`, or XO_FN_SLOT_NONE. */
uint32_t xo_hotswap_find_slot(const xo_hotswap_t *hs, const char *name);

/* Executes `<main>` through its dispatch slot and returns its inferred exit code. */
bool xo_hotswap_run_main(xo_hotswap_t *hs, int *exit_code_out,
                         char *err_buf, size_t err_cap);

/* Current local user `.xo` file paths to watch (excludes embedded stdlib). */
const char *const *xo_hotswap_watch_paths(const xo_hotswap_t *hs, size_t *count_out);

/* Disposes all generations, resource trackers, ORC LLJIT, and heap state. */
void xo_hotswap_destroy(xo_hotswap_t *hs);

#endif
