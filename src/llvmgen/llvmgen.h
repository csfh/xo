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
 * with `<main>` as `xo.0` in whole-module `llvmgen_emit()` (used by
 * `xo llvm`). Per-function cached objects use `xo.h.<64-hex>` symbols.
 * Lexical scope markers (`IR_SCOPE_ENTER` / `IR_SCOPE_EXIT`) emit no LLVM IR.
 *
 * Per-function and glue symbol / linkage table
 * --------------------------------------------
 * Cached per-function `.o` (llvmgen_emit_fn_object):
 *   xo.h.<64-hex>       ExternalLinkage, default visibility — defined function
 *                       (and external declarations for callees; never inlined
 *                       across objects by default<O2>)
 *   xo.print.<sid>      InternalLinkage — shape stdout printer (on demand)
 *   xo.print.list.<tid> InternalLinkage — list stdout printer (on demand)
 *   xo.fmt.shape.<sid>  InternalLinkage — shape strbuf formatter (on demand)
 *   xo.fmt.list.<tid>   InternalLinkage — list strbuf formatter (on demand)
 *   xo.list.drop.<tid>  InternalLinkage — RC list element destructor (on demand)
 *   xo.eq.<tid>         InternalLinkage — deep list equality helper (on demand)
 *   .str.<n> / str      PrivateLinkage unnamed_addr — string literal bytes
 *   xo_* / xo_rt_stats_enabled
 *                       ExternalLinkage declarations resolved by ORC LLJIT
 *                       symbol table or linked build/runtime/xo_rt.o
 *   llvm.trap / llvm.fptosi.sat.* / llvm.fptoui.sat.*
 *                       LLVM intrinsics
 *
 * Per-invocation glue `.o` (llvmgen_emit_glue_object):
 *   xo.main_print       ExternalLinkage (JIT only, when <main> returns str/list/shape)
 *   xo.main_bench       ExternalLinkage (JIT bench only, when <main> returns str/list/shape)
 *   main                ExternalLinkage (AOT only: i32 main(void))
 *   xo.h.<main_hex>     ExternalLinkage declaration
 *
 * Helpers emitted into each per-function `.o` use internal/private linkage so
 * they never collide across objects at JIT or AOT link time. The tradeoff is
 * small helper duplication across objects that use the same printer/drop/eq.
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
 *   `xo llvm` (pre-optimization) unchanged, and aligns JIT and AOT behavior.
 */

#ifndef XO_LLVMGEN_LLVMGEN_H
#define XO_LLVMGEN_LLVMGEN_H

#include <stdio.h>

#include <llvm-c/Core.h>

#include "base/arena.h"
#include "base/blake3.h"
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
    const node_id_t *cap_fn_nodes;
    uint32_t n_cap_fn_nodes;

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
 *   is unoptimized, suitable for `xo llvm` or llvmgen_optimize().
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

/* One PIC object file passed to llvmgen_jit_run_objects(). */
typedef struct llvmgen_obj_t {
    const uint8_t *bytes; /* in-memory bytes (used when `path` is NULL) */
    size_t size;
    const char *path;     /* cached file path (loaded via ContentsOfFile when non-NULL) */
    const char *name;     /* diagnostic label */
} llvmgen_obj_t;

/* Formats `hash` as the external symbol name `xo.h.<64-hex>` (`buf` >= 70). */
void llvmgen_fn_symbol(const uint8_t hash[XO_BLAKE3_OUT_LEN], char buf[70]);

/*
 * Returns true when `obj_bytes[0..obj_size)` parses as a valid LLVM binary
 * object file (catches truncated or corrupted cache entries).
 */
[[nodiscard]] bool llvmgen_validate_object(const uint8_t *obj_bytes, size_t obj_size);

/*
 * Compiles a single function (`mod->fns.items[fn_index]`) into a standalone
 * PIC relocatable object file in `arena`.
 *
 * The defined symbol is `xo.h.<hex of fn_hashes[fn_index]>` with external
 * linkage; direct calls to other xo functions reference `xo.h.<callee_hex>`
 * as external declarations so `default<O2>` cannot inline across objects.
 * Helpers (printers, formatters, drop, eq, string constants) are emitted with
 * internal or private linkage into the same object.
 */
[[nodiscard]] bool llvmgen_emit_fn_object(arena_t *arena, const ir_module_t *mod,
                                          uint32_t fn_index,
                                          const uint8_t (*fn_hashes)[XO_BLAKE3_OUT_LEN],
                                          const uint8_t **out_obj, size_t *out_size,
                                          const char **err_out, xo_profile_t *prof);

/*
 * Hot-swap variant of llvmgen_emit_fn_object(): defines `xo.h.<64-hex>` with
 * external linkage and lowers every `IR_CALL` (including self/mutual
 * recursion) as an atomic acquire load from external global `@xo.slot.<slot_id>`
 * followed by an indirect call with the callee's exact LLVM signature.
 */
[[nodiscard]] bool llvmgen_emit_fn_object_hotswap(arena_t *arena, const ir_module_t *mod,
                                                  uint32_t fn_index,
                                                  const uint8_t (*fn_hashes)[XO_BLAKE3_OUT_LEN],
                                                  const uint32_t *fn_slots,
                                                  const uint8_t **out_obj, size_t *out_size,
                                                  const char **err_out, xo_profile_t *prof);

/*
 * Emits a tiny per-invocation glue PIC object calling `xo.h.<main_hex>`:
 *   - `for_jit == true`: emits `xo.main_print` (and `xo.main_bench` when
 *     `with_bench`) only when `<main>` returns `str`, `[T]`, or a shape
 *     (otherwise sets `*out_obj = NULL`, `*out_size = 0`, `*out_uses_wrapper = false`).
 *   - `for_jit == false`: always emits C `main(void) -> i32` returning the
 *     inferred exit code and releasing any RC-owned return value.
 */
[[nodiscard]] bool llvmgen_emit_glue_object(arena_t *arena, const ir_module_t *mod,
                                            const uint8_t main_hash[XO_BLAKE3_OUT_LEN],
                                            bool for_jit, bool with_bench,
                                            const uint8_t **out_obj, size_t *out_size,
                                            bool *out_uses_wrapper,
                                            const char **err_out, xo_profile_t *prof);

/*
 * Loads one or more PIC native object files (cached per-function `.o` files
 * plus optional glue `.o`) into ORC LLJIT and runs/profiles/benchmarks `<main>`
 * (`xo.h.<main_hex>`, or `xo.main_print` when `main_uses_wrapper` is true).
 *
 * If adding object `i` fails, sets `*failed_obj_index = i` (otherwise
 * `SIZE_MAX`) so the caller can recompile a corrupt cached object and retry.
 */
[[nodiscard]] bool llvmgen_jit_run_objects(arena_t *arena,
                                           const llvmgen_obj_t *objs, size_t n_objs,
                                           const uint8_t main_hash[XO_BLAKE3_OUT_LEN],
                                           type_id_t main_return_type,
                                           bool main_uses_wrapper, FILE *out,
                                           const llvmgen_run_opts_t *opts,
                                           llvmgen_bench_t *bench_out,
                                           size_t *failed_obj_index,
                                           const char **err_out);

/* Disposes `res->mod` and `res->ctx` if still owned, and nulls both fields. */
void llvmgen_dispose(llvmgen_result_t *res);

#endif
