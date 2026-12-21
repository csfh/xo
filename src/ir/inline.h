/*
 * ir/inline.h - Small leaf-function inliner on xo IR.
 *
 * Runs inside `ir_infer_regions()` after `ir_presize_lists()` and before
 * `ir_elim_bounds_checks()`. Inlining tiny, straight-line, non-allocating leaf
 * helpers (such as `swap(xs, i, j)` in `quicksort.xo`) exposes their
 * `IR_LIST_GET` and `IR_LIST_SET` operations directly inside the caller's loop
 * so bounds-check versioning can prove them in bounds in pure xo IR.
 */

#ifndef XO_IR_INLINE_H
#define XO_IR_INLINE_H

#include "ir/ir.h"

/*
 * Inlines eligible leaf callees across all functions in `mod`.
 * Returns false on arena OOM (setting `mod->oom = true`).
 */
[[nodiscard]] bool ir_inline_leaves(ir_module_t *mod);

#endif
