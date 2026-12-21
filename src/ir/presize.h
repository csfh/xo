/*
 * ir/presize.h - Automatic list pre-sizing for range-fill `for-in` loops.
 *
 * Detects range `for-in` loops (`* i: lo..hi { ... }`) whose body executes
 * straight through to `for.latch` and appends unconditionally to one or more
 * list slots (`~ xs[] = v`). Inserts a single guarded `IR_LIST_RESERVE` on the
 * loop's entry edge (`for.pre` -> `for.res` -> `for.body`), computing:
 *
 *   span  = (u64)hi - (u64)lo   (widened from elem_ty before subtracting)
 *   need  = list.len(xs) + span + 1
 *
 * When `span >= PRESIZE_MAX_SPAN` (1 Gi elements, e.g. `0..ui64_max`), the
 * reserve is skipped cleanly to avoid overflow or bogus huge allocations.
 *
 * This is purely a capacity hint: if a loop does not match the pattern (early
 * breaks/continues/returns, branching bodies, overwritten list slots), it keeps
 * standard doubling growth unchanged.
 */

#ifndef XO_IR_PRESIZE_H
#define XO_IR_PRESIZE_H

#include "ir/ir.h"

/*
 * Scans every function in `mod` and inserts `IR_LIST_RESERVE` pre-sizing blocks
 * for matching range-fill `for-in` loops.
 *
 * Runs inside `ir_infer_regions()` after RC insertion and before `ir_verify()`.
 * Returns false only on OOM (setting `mod->oom`).
 */
[[nodiscard]] bool ir_presize_lists(ir_module_t *mod);

#endif
