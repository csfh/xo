/*
 * ir/rc.h - `may_be_rc` analysis, intra-block borrow elision, and explicit
 * `IR_RETAIN` / `IR_RELEASE` / `IR_RELEASE_SLOT` insertion on xo IR.
 */

#ifndef XO_IR_RC_H
#define XO_IR_RC_H

#include "base/arena.h"
#include "ir/ir.h"

/*
 * Computes which values and slots may hold RC-owned memory (taking borrowed
 * parameters into account) and inserts the minimal sound set of retain/release
 * instructions. Literal strings and pure region programs emit zero RC ops.
 *
 * Returns false on OOM.
 */
[[nodiscard]] bool ir_insert_rc(arena_t *arena, ir_module_t *mod,
                                const bool *const *param_borrowed);

#endif
