/*
 * llvmgen/llvmgen.h - LLVM-C code generation, verification, optimization,
 * and ORC LLJIT execution for checked xo programs (v0).
 *
 * Overview
 * --------
 * llvmgen_emit() lowers a verified `ir_module_t` (from `ir_lower()` and
 * `ir_verify()`) mechanically to an LLVM IR module without walking the AST or
 * mutating `ast_t` or `check_t`. It runs only when `ir->ok && !ir->oom`.
 *
 * Each `ir_fn_t` in `ir->fns` becomes one LLVM function named `xo.<id>`,
 * with `<main>` as `xo.0`. Calls target the specialized function id directly;
 * lexical scope markers (`IR_SCOPE_ENTER` / `IR_SCOPE_EXIT`) emit no LLVM IR.
 *
 * Type mapping
 * ------------
 *   i8..i64, ui8..ui64 -> LLVM integer of the matching bit width
 *   f32, f64           -> LLVM float, double
 *   bool               -> i1
 *   unit               -> void
 *   fn#<node>          -> opaque ptr (placeholder; function-typed parameters
 *                         are never called indirectly in v0)
 *   shape              -> named LLVM struct (`%xo.shape.<id>`) of its field
 *                         types in declaration order, passed and returned as a
 *                         first-class value (copy semantics, no heap allocation)
 *
 * Runtime behavior for partial numeric operations
 * -----------------------------------------------
 * - Division and remainder by zero (and signed INT_MIN / -1, INT_MIN % -1)
 *   branch to a trap block calling @llvm.trap().
 * - Shift counts >= bit width are masked with (bit_width - 1), matching
 *   two's-complement hardware wrapping shifts without introducing poison.
 * - Float-to-int casts use LLVM's saturating intrinsics
 *   (llvm.fptosi.sat / llvm.fptoui.sat): NaN maps to 0 and out-of-range or
 *   infinite values saturate to the target integer's min/max.
 * - Float `!=` and `!==` use IEEE-754 unordered inequality (fcmp une), so
 *   NaN != NaN is true; ordering and `==`/`===` remain ordered.
 *
 * Optimization pipelines
 * ----------------------
 * - Both JIT (`xo run`) and AOT (`xo build`) run `default<O2>`.
 *   Using `mem2reg,instcombine,simplifycfg` alone crashes in LLVM 23 because
 *   `mem2reg` does not promote struct allocas, leaving load+extractvalue next
 *   to GEP+store in loops where `instcombine` fails its 1-iteration fixpoint
 *   verification. `default<O2>` runs SROA and full fixpoint iteration, keeps
 *   `xo emit-ir` (pre-optimization) unchanged, and aligns JIT and AOT behavior.
 */

#ifndef XO_LLVMGEN_LLVMGEN_H
#define XO_LLVMGEN_LLVMGEN_H

#include <stdio.h>

#include <llvm-c/Core.h>

#include "base/arena.h"
#include "base/time.h"
#include "ir/ir.h"
#include "xo_rt.h"

/* Arena-owned field descriptor for shape result printing (decoupled from check_t). */
typedef struct llvmgen_shape_field_t {
    str_t name;
    type_id_t type;
    uint32_t child_shape; /* shape index when type is a shape, else UINT32_MAX */
} llvmgen_shape_field_t;

/* Arena-owned shape descriptor for shape result printing. */
typedef struct llvmgen_shape_t {
    str_t name;
    llvmgen_shape_field_t *fields;
    uint32_t nfields;
} llvmgen_shape_t;

/*
 * Result of llvmgen_emit().
 *
 * On success (`ok == true`), `ctx` and `mod` are owned by the caller until
 * disposed with llvmgen_dispose() or transferred to ORC LLJIT by
 * llvmgen_jit_run(). On failure (`ok == false`), `ctx` and `mod` are NULL,
 * `oom` reports allocation failure, and `error` holds a message in `arena`
 * when non-NULL.
 */
typedef struct llvmgen_result_t {
    /* LLVM context owning `mod`. NULL after dispose or transfer. */
    LLVMContextRef ctx;

    /* Verified LLVM module. NULL after dispose or transfer. */
    LLVMModuleRef mod;

    /* Return type of `<main>` (`xo.0`), used when printing script output. */
    type_id_t main_return_type;

    /* Index of `<main>`'s return shape in `shapes`, or UINT32_MAX. */
    uint32_t main_shape_id;

    /* True when `<main>` returns a list (`[T]`). */
    bool main_is_list;

    /* Arena-owned read-only type/shape metadata for main wrapper printers & RC release. */
    const type_table_t *types;
    const shape_info_array_t *shapes_ir;
    type_id_t *const *shape_field_types;

    /* Arena-owned shape print metadata (populated for all shapes, for print() and result printing). */
    llvmgen_shape_t *shapes;
    uint32_t nshapes;

    /* True when generation and LLVMVerifyModule() both succeeded. */
    bool ok;

    /* True when a compiler arena allocation failed. */
    bool oom;

    /* Arena-allocated error message when !ok && !oom, or NULL. */
    const char *error;
} llvmgen_result_t;

/*
 * Generates and verifies an LLVM IR module for a verified `ir_module_t`.
 *
 * Parameters:
 *   arena       - Arena for temporary tables and error messages.
 *   ir          - Verified result of ir_lower(); must have `ok && !oom`.
 *   module_name - Name passed to LLVMModuleCreateWithNameInContext()
 *                 (defaults to "xo" when NULL).
 *
 * Returns:
 *   A llvmgen_result_t. On success `mod` has passed LLVMVerifyModule() and
 *   is unoptimized, suitable for `xo emit-ir` or llvmgen_optimize().
 */
[[nodiscard]] llvmgen_result_t llvmgen_emit(arena_t *arena, const ir_module_t *ir,
                                            const char *module_name);

/*
 * Runs the optimization pass pipeline ("default<O2>") on `res->mod` before
 * JIT execution.
 *
 * Returns true on success. On failure writes an arena-allocated message to
 * `res->error` (when `arena` is non-NULL), sets `res->ok = false`, and
 * returns false.
 */
[[nodiscard]] bool llvmgen_optimize(arena_t *arena, llvmgen_result_t *res);

/*
 * Writes the textual LLVM IR of `res->mod` to `out`.
 *
 * Returns true when the complete module was written to `out`.
 */
[[nodiscard]] bool llvmgen_print_ir(const llvmgen_result_t *res, FILE *out);

/*
 * Runs `<main>` (`xo.0`) without auto-printing and infers the process exit code:
 *   - unit (no `^` or bare `^`) -> 0
 *   - signed/unsigned integers  -> value (low 8 bits for POSIX exit status)
 *   - any other type            -> 1 (RC-owned values are still released)
 *
 * Ownership of `res->mod` and `res->ctx` is always consumed by this call
 * (whether it succeeds or fails), and both fields are set to NULL.
 *
 * Returns true on success. On failure writes an arena-allocated error
 * message to `*err` (when non-NULL) and returns false.
 */
/* Options controlling profiling and benchmarking in llvmgen_jit_run_ex(). */
typedef struct llvmgen_run_opts_t {
    bool profile;           /* populate *prof and capture single-run rt_stats */
    bool bench;             /* run repeated timed iterations */
    bool mute_program_out;  /* true for `xo bench --json` so stdout is pure JSON */
    uint64_t bench_iters;   /* 0 = auto-calibrate (~200 ms target) */
    uint64_t bench_warmup;  /* 0 = auto warmup */
    xo_profile_t *prof;     /* optional timing output */
    xo_rt_stats_t *rt_out;  /* optional single-run runtime allocation stats */
    int *exit_code_out;     /* optional inferred exit code from `<main>` */
} llvmgen_run_opts_t;

/* Summary statistics populated by llvmgen_jit_run_ex() when opts->bench is true. */
typedef struct llvmgen_bench_t {
    uint64_t iters;
    uint64_t batch;
    uint64_t warmup;
    uint64_t min_ns;
    uint64_t p50_ns;
    uint64_t mean_ns;
    uint64_t p95_ns;
    uint64_t max_ns;
    uint64_t total_ns;
    xo_rt_stats_t rt_stats; /* captured from one clean unbatched run */
} llvmgen_bench_t;

[[nodiscard]] bool llvmgen_jit_run(arena_t *arena, llvmgen_result_t *res, FILE *out,
                                   const char **err);

/*
 * Extended variant of llvmgen_jit_run() supporting compile/exec timing,
 * runtime allocation counters, and repeated microbenchmarking.
 */
[[nodiscard]] bool llvmgen_jit_run_ex(arena_t *arena, llvmgen_result_t *res, FILE *out,
                                      const llvmgen_run_opts_t *opts,
                                      llvmgen_bench_t *bench_out, const char **err);

/*
 * Configures the host target machine (PIC), sets the module triple and data
 * layout, appends a C `main(void) -> i32` wrapper that calls `xo.0` without
 * auto-printing and returns the inferred exit code (0 for unit, integer value
 * for ints, 1 for any other type while still releasing RC return values),
 * verifies the module, optimizes it with AOT passes ("default<O2>"), and emits
 * a native object file at `obj_path`.
 *
 * Ownership of `res->mod` and `res->ctx` remains with the caller (call
 * llvmgen_dispose()). Returns true on success. On failure sets `res->error`
 * (in `arena`), sets `res->ok = false`, and returns false.
 */
[[nodiscard]] bool llvmgen_emit_object(arena_t *arena, llvmgen_result_t *res,
                                       const char *obj_path);

/* Extended variant of llvmgen_emit_object() recording opt and codegen times. */
[[nodiscard]] bool llvmgen_emit_object_ex(arena_t *arena, llvmgen_result_t *res,
                                          const char *obj_path, xo_profile_t *prof);

/* Returns the host target triple, CPU name, and feature string in `arena`. */
bool llvmgen_host_info(arena_t *arena, const char **triple_out,
                       const char **cpu_out, const char **features_out);

/*
 * Loads a precompiled PIC native object file (from the BLAKE3 compile cache)
 * into ORC LLJIT and runs/profiles/benchmarks it identically to
 * llvmgen_jit_run_ex().
 */
[[nodiscard]] bool llvmgen_jit_run_object(arena_t *arena, const uint8_t *obj_bytes,
                                          size_t obj_size, type_id_t main_return_type,
                                          bool main_uses_wrapper, FILE *out,
                                          const llvmgen_run_opts_t *opts,
                                          llvmgen_bench_t *bench_out, const char **err);

/*
 * Emits a verified, optimized (`default<O2>`) PIC native object into `arena`.
 * When `for_jit` is true, emits `xo.main_print` (and `xo.main_bench` when
 * `with_bench` is true) instead of C `main()`.
 *
 * Ownership of `res->mod` and `res->ctx` remains with the caller.
 */
[[nodiscard]] bool llvmgen_emit_object_bytes(arena_t *arena, llvmgen_result_t *res,
                                             bool for_jit, bool with_bench,
                                             const uint8_t **out_bytes, size_t *out_size,
                                             bool *out_uses_wrapper, xo_profile_t *prof);

/* Disposes `res->mod` and `res->ctx` if still owned, and nulls both fields. */
void llvmgen_dispose(llvmgen_result_t *res);

#endif
