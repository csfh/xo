/*
 * ir/borrow.h - Interprocedural borrowed-parameter analysis on xo IR.
 *
 * A parameter `p` of function `f` is borrowed when `f` never captures,
 * reassigns, returns, or forwards `p` to a non-borrowed parameter. Callers
 * retain ownership across calls to borrowed parameters and callees skip
 * releasing them at exit.
 */

#ifndef XO_IR_BORROW_H
#define XO_IR_BORROW_H

#include "base/arena.h"
#include "ir/ir.h"

/*
 * Computes `param_borrowed[fn_id][param_idx]` as an optimistic fixpoint over
 * the call graph. On success writes a per-function bool array (length
 * `fn->nparams`) to `*out_borrowed` and returns true. Returns false on OOM.
 */
[[nodiscard]] bool ir_compute_borrowed_params(arena_t *arena, const ir_module_t *mod,
                                              bool ***out_borrowed);

#endif
