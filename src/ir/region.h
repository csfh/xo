/*
 * ir/region.h - Region inference and escape analysis on xo IR.
 *
 * Overview
 * --------
 * ir_infer_regions() runs between `ir_lower()` and `ir_verify()` in the
 * compile pipeline (`lex -> parse -> check -> ir -> region -> verify ->
 * llvmgen`). It operates purely on the typed CFG (`ir_module_t`) with no AST
 * walk and no mutations to `ast_t` or `check_t`.
 *
 * For every function it:
 *   1. derives the lexical scope tree and natural CFG loops from
 *      `IR_SCOPE_ENTER` / `IR_SCOPE_EXIT` markers and dominators;
 *   2. computes a sound per-instance parameter-escape summary across the call
 *      graph (starting from "escapes" for recursive SCCs);
 *   3. runs a monotone points-to and escape fixpoint assigning every `IR_ALLOC`
 *      and heap-holding slot to either a lexical scope's bump region
 *      (`IR_ALLOC_REGION`) or the refcount fallback heap (`IR_ALLOC_RC`);
 *   4. inserts `IR_REGION_ENTER(S)` right after `IR_SCOPE_ENTER(S)` and
 *      `IR_REGION_EXIT(S)` right before every `IR_SCOPE_EXIT(S)` for each
 *      scope `S` that actually owns at least one `IR_ALLOC_REGION`.
 *
 * In Step 3b, lowering never emits `IR_ALLOC`, so real programs receive zero
 * region markers and identical LLVM/IR dumps. Step 3c will activate the pass
 * for real programs through `ir_type_needs_heap()` and `ir_inst_allocates()`.
 */

#ifndef XO_IR_REGION_H
#define XO_IR_REGION_H

#include "ir/ir.h"

/*
 * Performs region inference and escape analysis on every function in `mod`,
 * annotating `IR_ALLOC` instructions, `ir_slot_t` placements, and inserting
 * `IR_REGION_ENTER` / `IR_REGION_EXIT` markers where needed.
 *
 * Returns true on success. On internal error or allocation failure sets
 * `mod->oom` or `mod->error` and returns false.
 */
[[nodiscard]] bool ir_infer_regions(ir_module_t *mod);

/*
 * Variant allowing callers (notably hot-swap mode) to disable IR leaf inlining
 * so every user function call crosses a real dispatch-table swap boundary.
 */
[[nodiscard]] bool ir_infer_regions_ex(ir_module_t *mod, bool allow_inline);

#endif
