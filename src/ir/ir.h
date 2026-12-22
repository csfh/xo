/*
 * ir/ir.h - Typed control-flow graph (xo IR), verifier, and text dump.
 *
 * Overview
 * --------
 * xo IR sits between `check` and `llvmgen` (`lex -> parse -> check -> ir ->
 * region -> verify -> llvmgen`). It is NOT SSA: locals and parameters live in
 * typed frame slots (`ir_fn_t.slots`), and LLVM `mem2reg`/SROA builds SSA during
 * codegen.
 *
 * Layout choices
 * --------------
 * - Each `ir_fn_t` owns a flat `insts[]` array; each `ir_block_t` stores a
 *   contiguous range `[first_inst, first_inst + inst_count)` plus one
 *   terminator.
 * - Variable-length operands live in flat per-function pools: `args[]` for
 *   `IR_CALL` / `IR_STRUCT_INIT`, and `field_paths[]` for `IR_FIELD_SET`.
 * - Instruction results are `ir_val_t` ids defined once and used only later
 *   in the same basic block. Any value crossing a CFG edge goes through a
 *   frame slot.
 * - Integer division/remainder traps (divisor == 0, signed INT_MIN / -1 and
 *   INT_MIN % -1) remain implicit in `IR_BINOP` so the CFG stays compact and
 *   ready for region inference and BLAKE3 content hashing.
 * - Nested field writes (`~ x.a.b = v`, `~ .a.b = v`) use `IR_FIELD_SET`
 *   with an explicit field-index path from the root slot to the leaf field.
 *
 * Scope markers
 * -------------
 * `IR_SCOPE_ENTER(scope_id)` and `IR_SCOPE_EXIT(scope_id)` bracket every
 * lexical scope in the function using the checker's `scope_id` values. Every
 * control-flow exit edge (`^`, `<`, `>`, or falling off) exits exactly the
 * scopes it leaves so future region inference (Step 3b) needs no AST walk.
 *
 * Dump format
 * -----------
 * ir_print() writes deterministic text:
 *
 *   str <id> "<escaped bytes>"
 *   fn <id> <name>(<arg type>, ...) -> <return type>
 *     slot <id> scope <scope_id> <type> <kind> <name>
 *     block <id> (<label>):
 *       scope.enter <scope_id>
 *       region.enter <scope_id>
 *       %<val> = const.int <type> <decimal>
 *       %<val> = const.float <type> <round-trip>
 *       %<val> = const.bool <`|` or `_`>
 *       %<val> = const.str <str_id>
 *       %<val> = const.unit
 *       %<val> = const.fn <type>
 *       %<val> = alloc <type> [region <scope_id> | rc]
 *       %<val> = list.new <[T]>(%<e0>, ...) [region <scope_id> | rc]
 *       %<val> = list.len %<xs>
 *       %<val> = list.get <T> %<xs>, %<i>
 *       list.set <T> %<xs>, %<i>, %<v>
 *       list.push <T> %<xs>, %<v>
 *       list.reserve <T> %<xs>, %<cap>
 *       %<val> = str.build(<part>, ...) [region <scope_id> | rc]
 *       retain <type> %<val>
 *       release <type> %<val>
 *       release.slot <type> slot <slot_id>
 *       %<val> = ptr.load <type> %<ptr>
 *       ptr.store <type> %<ptr>, %<val>
 *       %<val> = load <type> slot <slot_id>
 *       store slot <slot_id>, %<val>
 *       %<val> = struct.init <shape>(%<v0>, ...)
 *       %<val> = field.get <shape>.<field> %<base>
 *       field.set slot <slot_id>.<f0>..., %<val>
 *       %<val> = binop <op> <op_type> %<lhs>, %<rhs>
 *       %<val> = unop <op> <type> %<operand>
 *       %<val> = cast <src_type> -> <dst_type> %<operand>
 *       %<val> = call fn <fn_id>(%<a0>, ...)
 *       print <type> %<val>
 *       check %<cond>, str <msg_id>
 *       region.exit <scope_id>
 *       scope.exit <scope_id>
 *       br block <target>
 *       cond_br %<cond>, block <then_bb>, block <else_bb>
 *       ret [%<val>]
 *       unreachable
 *
 * `region.enter`/`region.exit` and `alloc` placement suffixes are printed only
 * when present; slot placement (`region <scope_id>` or `rc`) is printed only
 * when not `IR_ALLOC_NONE`. Existing programs with no heap allocations omit
 * all region annotations.
 *
 * String pool bytes are escaped unambiguously (`\\`, `\"`, `\n`, `\r`, `\t`,
 * and `\xHH` for every byte `< 0x20` including NUL or `> 0x7e`), so lengths
 * are always recoverable.
 *
 * Declarations live in focused sub-headers under `src/ir/ir/`:
 * - `ir/ir/types.h`  — IDs, opcodes, flags, terminator/alloc kinds
 * - `ir/ir/inst.h`   — instructions, terminators, blocks, slots, str parts
 * - `ir/ir/module.h` — functions, strings, module container, public functions
 */

#ifndef XO_IR_IR_H
#define XO_IR_IR_H

#include "ir/ir/types.h"
#include "ir/ir/inst.h"
#include "ir/ir/module.h"

#endif
