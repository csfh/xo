/*
 * ir/hash.h - Unison-style canonical BLAKE3 content hashing for xo IR.
 *
 * Hashes normalized structure (types, CFG topology, canonicalized slots,
 * scopes, and value ids, literal bits, string bytes, and reachable callee
 * order from `<main>`), ignoring file paths, comments, formatting, and
 * variable/parameter/function names.
 */

#ifndef XO_IR_HASH_H
#define XO_IR_HASH_H

#include <stdint.h>

#include "base/arena.h"
#include "base/blake3.h"
#include "ir/ir.h"

static constexpr uint32_t XO_IR_CACHE_SCHEMA = 6;

/*
 * Computes the 32-byte BLAKE3 content hash for a single normalized function
 * (using the provided canonical fn_map when hashing call targets).
 */
bool ir_hash_fn(arena_t *arena, const ir_module_t *mod, const ir_fn_t *fn,
                const uint32_t *fn_map, uint8_t out[XO_BLAKE3_OUT_LEN]);

/*
 * Computes the 32-byte BLAKE3 cache key for a whole verified `ir_module_t`
 * plus backend environment (`mode` is 'J' for JIT object or 'A' for AOT).
 */
bool ir_hash_module_key(arena_t *arena, const ir_module_t *mod, char mode,
                        const char *compiler_id, const char *target_triple,
                        const char *cpu, const char *features,
                        const char *opt_pipeline,
                        uint8_t out[XO_BLAKE3_OUT_LEN]);

#endif
