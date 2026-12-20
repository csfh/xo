/*
 * ir/lower.h - Lowering from checked xo AST (`check_t`) to typed xo IR.
 *
 * ir_lower() consumes the immutable result of check_file() and produces an
 * `ir_module_t` with:
 *   - one `ir_fn_t` per `fn_instance_t` (same ids, fn 0 is `<main>`);
 *   - a deduplicated string constant pool in first-appearance order;
 *   - explicit CFG blocks for `?`/`:` chains, `*` loops, `|` matches, and
 *     short-circuiting `&&` / `||`;
 *   - balanced `IR_SCOPE_ENTER` / `IR_SCOPE_EXIT` markers on every path.
 *
 * It never mutates `ast_t` or `check_t`. Call `ir_verify()` on the returned
 * module before passing it to `llvmgen_emit()` or `ir_print()`.
 */

#ifndef XO_IR_LOWER_H
#define XO_IR_LOWER_H

#include "base/arena.h"
#include "ir/ir.h"
#include "types/check.h"

/*
 * Lowers `check` into an arena-allocated `ir_module_t`.
 *
 * Refuses when `arena == nullptr`, `check == nullptr`, `check->oom`,
 * `check->has_errors`, or `check->instances.len == 0`.
 */
[[nodiscard]] ir_module_t ir_lower(arena_t *arena, const check_t *check);

#endif
