/*
 * ir/hash.h - Unison-style per-function canonical BLAKE3 content hashing.
 *
 * Every specialized `ir_fn_t` receives a deterministic 32-byte BLAKE3 digest
 * that depends only on:
 *   - the compiler/target salt (schema, object format version, xo version,
 *     LLVM version, target triple, CPU, features, optimization pipeline,
 *     pointer width, and endianness — intentionally NO JIT/AOT mode);
 *   - the function's own normalized IR (signature without name, structural
 *     types including shape names/field names/types/order, canonicalized
 *     slots/values/blocks/scopes, region/RC placement, instruction flags such
 *     as `IR_F_UNCHECKED`, float bit patterns preserving NaN payloads, string
 *     literal bytes, and terminators);
 *   - the hashes of external callees and the canonicalized SCC structure for
 *     direct or mutual recursion.
 *
 * File paths, module paths, comments, formatting, local/parameter/function
 * names, import aliases, and unrelated functions never affect a function's
 * hash. A function with contracts is the exception: the message of a failed
 * check names the file, line and clause, and is compiled in, so all three are
 * hashed.
 */

#ifndef XO_IR_HASH_H
#define XO_IR_HASH_H

#include <stdint.h>

#include "base/arena.h"
#include "base/blake3.h"
#include "ir/ir.h"

/* Bumped when cache directory layout or hash input format changes. */
static constexpr uint32_t XO_IR_CACHE_SCHEMA = 13;

/* Version of the per-function PIC object emission ABI/convention. */
static constexpr uint32_t XO_FN_OBJ_VERSION = 2;

/*
 * Environment salt mixed into every per-function hash.
 * Deliberately excludes execution mode (run/bench/build) so all commands
 * share the exact same `.o` files.
 */
typedef struct ir_hash_salt_t {
    const char *xo_version;
    const char *llvm_version;
    const char *target_triple;
    const char *cpu;
    const char *features;
    const char *opt_pipeline;
    uint32_t ptr_bits;  /* pointer width in bits, e.g. 64 */
    uint8_t endianness; /* 0 = little-endian, 1 = big-endian */
} ir_hash_salt_t;

/*
 * Computes one 32-byte BLAKE3 digest per `ir_fn_t` in `mod->fns` (including
 * unreachable functions), storing digest `i` in `out[i]`.
 *
 * Runs over Tarjan SCCs in reverse topological order so external callees are
 * finalized before callers, and uses a deterministic preliminary-digest +
 * bounded rank-refinement ordering inside multi-function SCCs.
 *
 * Returns false on invalid input or arena OOM.
 */
[[nodiscard]] bool ir_hash_functions(arena_t *arena, const ir_module_t *mod,
                                     const ir_hash_salt_t *salt,
                                     uint8_t (*out)[XO_BLAKE3_OUT_LEN]);

/*
 * Computes hot-swap per-function BLAKE3 digests for indirect-dispatch `.o`
 * files stored under `v9/hs/<hh>/<64-hex>.o`.
 *
 * Unlike `ir_hash_functions()`, each `IR_CALL` encodes only the callee's
 * stable dispatch slot id (`fn_slots[callee]`), NOT the callee's body hash,
 * and mixes `dispatch_mode = 1` into the salt. Editing a callee without
 * changing its signature leaves all callers' hot-swap hashes unchanged.
 */
[[nodiscard]] bool ir_hash_functions_hotswap(arena_t *arena, const ir_module_t *mod,
                                             const ir_hash_salt_t *salt,
                                             const uint32_t *fn_slots,
                                             uint8_t (*out)[XO_BLAKE3_OUT_LEN]);

#endif
