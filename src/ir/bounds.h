/*
 * ir/bounds.h - Sound bounds-check elimination and loop versioning on xo IR.
 *
 * Runs inside `ir_infer_regions()` after `ir_insert_rc()` and
 * `ir_presize_lists()`, and before `ir_verify()`. Three targeted passes mark
 * provably in-bounds `IR_LIST_GET` and `IR_LIST_SET` operations with
 * `IR_F_UNCHECKED` so `llvmgen` skips the length load, unsigned compare, and
 * `llvm.trap` branch while preserving exact trap and side-effect semantics:
 *
 *   1. `for-in` list reads (`* x: xs { ... }`):
 *      `for.cond` proves `0 <= idx < xs.len` before entering `for.body`, and
 *      xo lists never shrink. The first matching `list.get` in `for.body`
 *      before any call or slot modification is marked `IR_F_UNCHECKED`.
 *
 *   2. Range `for-in` loop versioning (`* i: lo..hi { ... xs[i] ... }`):
 *      Hoists `(ui64)cur < xs.len && (ui64)end < xs.len` (sign-extending
 *      narrow signed types to `i64` first, so negative bounds fail the
 *      unsigned compare) for each invariant list slot indexed by `i`. When
 *      every guard holds, execution takes a cloned fast loop (`ver.*`) whose
 *      matched `list.get`/`list.set` instructions carry `IR_F_UNCHECKED`;
 *      otherwise execution falls into the original checked loop so earlier
 *      side effects and out-of-bounds traps behave identically.
 *
 *   3. `i64` counter `while` loop versioning (`* m <= lim { ... xs[m] ... ~ m = m + step }`):
 *      Hoists `m >= 0 && step > 0 && lim <= INT64_MAX - step && (ui64)lim < xs.len`
 *      for each invariant list slot indexed by `m` before the loop increment.
 *      When every guard holds, execution takes a cloned fast loop (`ver.*`)
 *      with matched `list.get`/`list.set` marked `IR_F_UNCHECKED`; otherwise
 *      it falls into the original checked loop.
 */

#ifndef XO_IR_BOUNDS_H
#define XO_IR_BOUNDS_H

#include "ir/ir.h"

/*
 * Eliminates redundant list bounds checks and versions eligible range and
 * counter loops. Returns false on arena OOM (setting `mod->oom = true`).
 */
[[nodiscard]] bool ir_elim_bounds_checks(ir_module_t *mod);

#endif
