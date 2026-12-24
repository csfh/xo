/*
 * ir/borrow.h - Which parameters a function only borrows.
 */

#ifndef XO_IR_BORROW_H
#define XO_IR_BORROW_H

#include "base/arena.h"
#include "ir/ir.h"

/*
 * Sets `borrowed[fn_id][param_idx]`: the caller keeps its count across a call,
 * and the function does not release the parameter. Returns false when out of
 * memory.
 */
[[nodiscard]] bool ir_compute_borrowed_params(arena_t *arena, const ir_module_t *mod,
                                              bool ***out_borrowed);

#endif
