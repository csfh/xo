/*
 * ir/bounds.h - Minimal sound bounds-check elimination on xo IR.
 *
 * Today this handles the trivially sound `for-in` list-iteration pattern:
 *   for.cond:
 *     %len = list.len %xs
 *     %i   = load idx_slot
 *     %ok  = %i < %len
 *     cond_br %ok, for.body, for.end
 *   for.body:
 *     %xs2 = load list_slot
 *     %i2  = load idx_slot
 *     %el  = list.get %xs2, %i2     <-- always in bounds (0 <= i < len)
 *
 * Because `for.body` is reached only through `for.cond` and xo lists never
 * shrink, that read can safely set `IR_F_UNCHECKED` and skip the redundant
 * length check and trap branch.
 */

#ifndef XO_IR_BOUNDS_H
#define XO_IR_BOUNDS_H

#include "ir/ir.h"

/*
 * Marks provably in-bounds `IR_LIST_GET` instructions with `IR_F_UNCHECKED`.
 * Runs inside `ir_infer_regions()` before `ir_verify()`.
 */
void ir_elim_bounds_checks(ir_module_t *mod);

#endif
