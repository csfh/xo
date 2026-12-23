/*
 * ir/lower/stmt.c - Statement, binding, assignment, and block lowering.
 */

#include "ir/lower/internal.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "modules/loader.h"

void lw_store_symbol(lower_t *l, symbol_id_t sym_id, ir_val_t val) {
    if (sym_id == SYMBOL_NONE || sym_id >= l->check->names.symbols.len) {
        lw_fail(l, "invalid symbol %" PRIu32 " for store", sym_id);
        return;
    }
    const symbol_t *sym = &l->check->names.symbols.items[sym_id];
    if (sym->fn != l->inst->key.fn.node || sym->slot.index >= l->inst->nslots) {
        lw_fail(l, "slot out of range for symbol %" PRIu32, sym_id);
        return;
    }
    type_id_t st = l->inst->slot_types[sym->slot.index];
    if (st == TYPE_NONE || st == TYPE_UNIT || type_is_sentinel(st)) {
        return;
    }
    lw_emit_store_slot(l, sym->slot.index, val);
}

void lw_lower_block(lower_t *l, node_id_t block_id);

/* Lowers a contiguous `?` / `: cond` / `:` chain starting at `stmts[start]`. */

static void lower_bind_item(lower_t *l, node_id_t item_id) {
    const ast_node_t *item = ast_get(l->check->ast, item_id);
    if (item == nullptr || item->kind != AST_BIND_ITEM) {
        return;
    }
    const ast_node_t *lhs = ast_get(l->check->ast, item->a);
    if (lhs != nullptr && lhs->kind == AST_TUPLE_PAT) {
        type_id_t rhs_ty = TYPE_NONE;
        ir_val_t val = lw_lower_effect_rhs(l, item->b, &rhs_ty, true);
        if (l->oom || l->error != nullptr) {
            return;
        }
        extern void lw_lower_tuple_pat_store(lower_t *l, node_id_t pat_id, ir_val_t val,
                                             type_id_t val_ty);
        lw_lower_tuple_pat_store(l, item->a, val, rhs_ty);
        return;
    }
    const ast_node_t *init = ast_get(l->check->ast, item->b);
    if (init == nullptr) {
        lw_fail(l, "bind item #%" PRIu32 " has no initializer", item_id);
        return;
    }
    symbol_id_t sym_id = check_symbol_of(l->check, l->inst->id, item_id);
    bool slot_is_closure = false;
    if (sym_id != SYMBOL_NONE && sym_id < l->check->names.symbols.len) {
        const symbol_t *sym = &l->check->names.symbols.items[sym_id];
        if (sym->fn == l->inst->key.fn.node && sym->slot.index < l->inst->nslots) {
            slot_is_closure =
                type_is_closure(&l->check->types, l->inst->slot_types[sym->slot.index]);
        }
    }
    /*
     * A static `$ f = (...) { ... }` literal binds no runtime slot value,
     * EXCEPT that any mutable outer binding (`~` or param) it captures must be
     * snapshotted at this declaration statement so later outer mutations do
     * not affect it. When the target slot holds an erased runtime closure
     * (`TYPE_KIND_CLOSURE`, e.g. a reassigned `~ out = (x) { ... }`), fall
     * through and emit the closure value and `IR_STORE_SLOT`.
     */
    if (init->kind == AST_FUNCTION && !slot_is_closure) {
        uint32_t fi = item->b < l->check->ast->nodes.len
                          ? l->check->names.fn_index[item->b]
                          : UINT32_MAX;
        if (fi != UINT32_MAX && l->check->names.fns.items[fi].captures.len > 0) {
            const fn_info_t *info = &l->check->names.fns.items[fi];
            for (uint32_t ci = 0; ci < info->captures.len; ci++) {
                symbol_id_t osym_id = info->captures.items[ci].outer_sym;
                const symbol_t *osym = &l->check->names.symbols.items[osym_id];
                if ((osym->kind == BIND_TILDE || osym->kind == BIND_PARAM) &&
                    osym->fn == l->inst->key.fn.node &&
                    osym->slot.index < l->inst->nslots) {
                    type_id_t cty = l->inst->slot_types[osym->slot.index];
                    if (cty == TYPE_NONE || cty == TYPE_UNIT || type_is_sentinel(cty)) {
                        continue;
                    }
                    ir_slot_id_t snap = lw_alloc_temp_slot(l, cty);
                    ir_val_t v = lw_emit_load_slot(l, osym->slot.index, cty);
                    lw_emit_store_slot(l, snap, v);
                    cap_snap_t rec = {.fn_node = item->b, .cap_idx = ci, .slot = snap};
                    if (!array_push(l->arena, &l->cap_snaps, rec)) {
                        l->oom = true;
                        return;
                    }
                }
            }
        }
        return;
    }
    type_id_t val_ty = TYPE_NONE;
    ir_val_t val = lw_lower_effect_rhs(l, item->b, &val_ty, true);
    if (l->oom || l->error != nullptr) {
        return;
    }
    if (sym_id != SYMBOL_NONE && sym_id < l->check->names.symbols.len) {
        const symbol_t *sym = &l->check->names.symbols.items[sym_id];
        if (sym->fn == l->inst->key.fn.node && sym->slot.index < l->inst->nslots) {
            val = lw_maybe_wrap_sum(l, val, val_ty, l->inst->slot_types[sym->slot.index]);
        }
    }
    lw_store_symbol(l, sym_id, val);
}

/* True when an `&` effect block (not merely a `- { ... }` join block) is active. */
static bool in_effect_block_lower(const lower_t *l) {
    for (size_t i = l->effects.len; i > 0; i--) {
        if (!l->effects.items[i - 1].is_join) {
            return true;
        }
    }
    return false;
}

/* True when `expr_id` will auto-unwrap a `result` or `option` call in an effect block. */
static bool will_unwrap_call(const lower_t *l, node_id_t expr_id) {
    if (!in_effect_block_lower(l)) {
        return false;
    }
    const ast_node_t *expr = ast_get(lw_cur_ast(l), expr_id);
    if (expr == nullptr || expr->kind != AST_CALL) {
        return false;
    }
    type_id_t ty = lw_cur_type_of(l, expr_id);
    return type_is_result(&l->check->types, ty) || type_is_option(&l->check->types, ty);
}

/* Lowers an index or append assignment (`~ xs[i] = v`, `~ xs[] = v`, `~ obj.f[] = v`, `~ .f[i] = v`). */
void lw_lower_index_assign(lower_t *l, const ast_node_t *node) {
    const ast_t *ast = l->check->ast;
    const ast_node_t *leaf = ast_get(ast, node->a);
    bool is_append = (leaf->flags & AST_F_APPEND) != 0;
    type_id_t list_ty = check_type_of(l->check, l->inst->id, leaf->a);
    type_id_t elem_ty = type_list_elem(&l->check->types, list_ty);
    type_id_t idx_ty = is_append ? TYPE_NONE : check_type_of(l->check, l->inst->id, leaf->b);
    ir_val_t list_val = lw_lower_expr(l, leaf->a);
    ir_val_t idx_val = is_append ? IR_VAL_NONE : lw_lower_expr(l, leaf->b);
    if (l->oom || l->error != nullptr) {
        return;
    }
    /* Spill LHS values across CFG edges when RHS is an auto-unwrapped result call. */
    bool spill = will_unwrap_call(l, node->b);
    ir_slot_id_t list_slot = UINT32_MAX;
    ir_slot_id_t idx_slot = UINT32_MAX;
    if (spill) {
        list_slot = lw_alloc_temp_slot(l, list_ty);
        lw_emit_store_slot(l, list_slot, list_val);
        if (!is_append) {
            idx_slot = lw_alloc_temp_slot(l, idx_ty);
            lw_emit_store_slot(l, idx_slot, idx_val);
        }
    }
    type_id_t rhs_ty = TYPE_NONE;
    ir_val_t rhs = lw_lower_effect_rhs(l, node->b, &rhs_ty, true);
    if (l->oom || l->error != nullptr) {
        return;
    }
    rhs = lw_maybe_wrap_sum(l, rhs, rhs_ty, elem_ty);
    if (spill) {
        list_val = lw_emit_load_slot(l, list_slot, list_ty);
        if (!is_append) {
            idx_val = lw_emit_load_slot(l, idx_slot, idx_ty);
        }
    }
    if (is_append) {
        ir_inst_t in = {
            .op = IR_LIST_PUSH,
            .tok_op = TOK_EOF,
            .type = TYPE_UNIT,
            .aux_type = elem_ty,
            .binop = {.lhs = list_val, .rhs = rhs},
        };
        (void)lw_emit_inst(l, in, false);
    } else {
        ir_inst_t in = {
            .op = IR_LIST_SET,
            .tok_op = TOK_EOF,
            .type = TYPE_UNIT,
            .aux_type = elem_ty,
            .list_set = {
                .list = list_val,
                .index = idx_val,
                .val = rhs,
                .index_type = idx_ty,
            },
        };
        (void)lw_emit_inst(l, in, false);
    }
}

static bool is_printable_type(const type_table_t *types, type_id_t ty) {
    if (ty == TYPE_UNIT || ty == TYPE_NONE || type_is_sentinel(ty)) {
        return false;
    }
    const type_t *t = type_get(types, ty);
    if (t == nullptr || t->kind == TYPE_KIND_FN || t->kind == TYPE_KIND_CLOSURE ||
        t->kind == TYPE_KIND_FN_PENDING || t->kind == TYPE_KIND_TASK ||
        t->kind == TYPE_KIND_NEVER) {
        return false;
    }
    if (t->kind == TYPE_KIND_LIST) {
        return is_printable_type(types, t->elem_type);
    }
    if (t->kind == TYPE_KIND_OPTION) {
        return t->elem_type == TYPE_UNIT || is_printable_type(types, t->elem_type);
    }
    if (t->kind == TYPE_KIND_RESULT) {
        const result_sig_t *rs = type_result_sig(types, ty);
        if (rs == nullptr) {
            return false;
        }
        return (rs->ok == TYPE_UNIT || is_printable_type(types, rs->ok)) &&
               (rs->err == TYPE_UNIT || is_printable_type(types, rs->err));
    }
    if (t->kind == TYPE_KIND_UNION) {
        const union_sig_t *us = type_union_sig(types, ty);
        if (us == nullptr) {
            return false;
        }
        for (uint32_t i = 0; i < us->nvariants; i++) {
            if (us->variants[i] != TYPE_UNIT && !is_printable_type(types, us->variants[i])) {
                return false;
            }
        }
        return true;
    }
    return true;
}

/* Reports an unhandled top-level error payload to stderr, unwinds scopes from `from_depth`, and exits 1. */
static void lower_main_err_exit_from(lower_t *l, ir_val_t val, type_id_t val_ty,
                                     uint32_t from_depth) {
    if (is_printable_type(&l->check->types, val_ty) && val != IR_VAL_NONE) {
        ir_inst_t pin = {
            .op = IR_PRINT,
            .tok_op = TOK_EOF,
            .flags = IR_F_STDERR,
            .type = TYPE_UNIT,
            .aux_type = val_ty,
            .unop = {.operand = val},
        };
        (void)lw_emit_inst(l, pin, false);
    } else {
        const char *fallback = val_ty == TYPE_UNIT ? "unit" : "<fn>";
        uint32_t sid = lw_intern_string(l, str_from_cstr(fallback));
        ir_inst_t cin = {
            .op = IR_CONST_STR,
            .tok_op = TOK_EOF,
            .type = TYPE_STR,
            .aux_type = TYPE_NONE,
            .str_id = sid,
        };
        ir_val_t sv = lw_emit_inst(l, cin, true);
        ir_inst_t pin = {
            .op = IR_PRINT,
            .tok_op = TOK_EOF,
            .flags = IR_F_STDERR,
            .type = TYPE_UNIT,
            .aux_type = TYPE_STR,
            .unop = {.operand = sv},
        };
        (void)lw_emit_inst(l, pin, false);
    }
    lw_emit_unwind_scope_range(l, from_depth, 0);
    lw_set_term(l, (ir_term_t){.kind = IR_TERM_RET, .cond = IR_VAL_NONE,
                               .ret_val = IR_VAL_NONE, .err_exit = true});
}

static void lower_main_err_exit(lower_t *l, ir_val_t val, type_id_t val_ty) {
    lower_main_err_exit_from(l, val, val_ty, (uint32_t)l->scope_stack.len);
}

/* Emits `IR_JOIN_FRAME_ENTER` for a join block frame. */
static void emit_join_frame_enter(lower_t *l, uint32_t frame_id) {
    ir_inst_t in = {
        .op = IR_JOIN_FRAME_ENTER,
        .tok_op = TOK_EOF,
        .type = TYPE_UNIT,
        .aux_type = TYPE_NONE,
        .scope_id = frame_id,
    };
    (void)lw_emit_inst(l, in, false);
}

/*
 * Emits `IR_JOIN_FRAME_EXIT` for a join block frame.
 * When `discard` is true or `owned_err_ty == TYPE_NEVER`, emits a void exit
 * (`TYPE_UNIT`) that waits for children and discards any child errors.
 * Otherwise yields `result(unit, owned_err_ty)`.
 */
static ir_val_t emit_join_frame_exit(lower_t *l, uint32_t frame_id, type_id_t owned_err_ty,
                                     bool discard) {
    type_id_t res_ty = TYPE_UNIT;
    uint8_t flags = discard ? IR_F_JOIN_DISCARD : 0;
    if (!discard && owned_err_ty != TYPE_NONE && owned_err_ty != TYPE_NEVER) {
        res_ty = type_find_result(l->mod->types, TYPE_UNIT, owned_err_ty);
        if (res_ty == TYPE_NONE) {
            lw_fail(l, "missing interned result(unit, %" PRIu32 ") for join frame exit",
                    owned_err_ty);
            return IR_VAL_NONE;
        }
    }
    ir_inst_t in = {
        .op = IR_JOIN_FRAME_EXIT,
        .tok_op = TOK_EOF,
        .flags = flags,
        .type = res_ty,
        .aux_type = TYPE_NONE,
        .scope_id = frame_id,
    };
    return lw_emit_inst(l, in, res_ty != TYPE_UNIT);
}

/* Wraps an effect exit value into its bound result, option, or plain/union target type. */
static ir_val_t lw_wrap_effect_value(lower_t *l, const effect_lower_ctx_t *eff,
                                     ir_val_t val, type_id_t val_ty, bool is_err) {
    if (!eff->wraps_result) {
        if (eff->wraps_option && type_is_option(&l->check->types, eff->bound_ty)) {
            if (val_ty == TYPE_UNIT) {
                ir_inst_t u = {.op = IR_CONST_UNIT, .tok_op = TOK_EOF, .type = TYPE_UNIT,
                               .aux_type = TYPE_NONE};
                ir_val_t uv = lw_emit_inst(l, u, true);
                return lw_emit_union_wrap(l, uv, TYPE_UNIT, eff->bound_ty, 1);
            }
            type_id_t elem_ty = type_option_elem(&l->check->types, eff->bound_ty);
            ir_val_t pay = lw_maybe_wrap_sum(l, val, val_ty, elem_ty);
            return lw_emit_union_wrap(l, pay, elem_ty, eff->bound_ty, 0);
        }
        return lw_maybe_wrap_sum(l, val, val_ty, eff->bound_ty);
    }
    const result_sig_t *rs = type_result_sig(&l->check->types, eff->bound_ty);
    if (rs == nullptr) {
        lw_fail(l, "bound effect block expected result type %" PRIu32, eff->bound_ty);
        return IR_VAL_NONE;
    }
    type_id_t arm_ty = is_err ? rs->err : rs->ok;
    ir_val_t payload = val;
    if (!is_err && eff->wraps_option && type_is_option(&l->check->types, arm_ty)) {
        if (val_ty == TYPE_UNIT) {
            ir_inst_t u = {.op = IR_CONST_UNIT, .tok_op = TOK_EOF, .type = TYPE_UNIT,
                           .aux_type = TYPE_NONE};
            ir_val_t uv = lw_emit_inst(l, u, true);
            payload = lw_emit_union_wrap(l, uv, TYPE_UNIT, arm_ty, 1);
        } else {
            type_id_t elem_ty = type_option_elem(&l->check->types, arm_ty);
            ir_val_t pay = lw_maybe_wrap_sum(l, val, val_ty, elem_ty);
            payload = lw_emit_union_wrap(l, pay, elem_ty, arm_ty, 0);
        }
    } else if (arm_ty == TYPE_UNIT) {
        ir_inst_t u = {.op = IR_CONST_UNIT, .tok_op = TOK_EOF, .type = TYPE_UNIT,
                       .aux_type = TYPE_NONE};
        payload = lw_emit_inst(l, u, true);
    } else {
        payload = lw_maybe_wrap_sum(l, val, val_ty, arm_ty);
    }
    return lw_emit_union_wrap(l, payload, arm_ty, eff->bound_ty, is_err ? 1 : 0);
}

/*
 * Emits an option-miss (`none`) exit from inside an `&` effect block.
 * Unwinds active join frames down to the nearest bound `&` block (storing
 * `none` or `ok(none)`), or propagates `none` / `ok(none)` out of the
 * enclosing option-returning function (or exits the outermost `&` block in
 * `<main>` / tasks).
 */
static void lower_effect_none_exit(lower_t *l) {
    size_t target_idx = SIZE_MAX;
    for (size_t i = l->effects.len; i > 0; i--) {
        if (l->effects.items[i - 1].bound) {
            target_idx = i - 1;
            break;
        }
    }

    uint32_t cur_depth = (uint32_t)l->scope_stack.len;
    size_t stop = target_idx == SIZE_MAX ? 0 : target_idx;
    for (size_t i = l->effects.len; i > stop; i--) {
        const effect_lower_ctx_t *eff = &l->effects.items[i - 1];
        if (!eff->is_join) {
            continue;
        }
        lw_emit_unwind_scope_range(l, cur_depth, eff->scope_depth);
        cur_depth = eff->scope_depth;
        (void)emit_join_frame_exit(l, eff->frame_id, TYPE_NEVER, true);
    }

    if (target_idx != SIZE_MAX) {
        effect_lower_ctx_t *eff = &l->effects.items[target_idx];
        lw_emit_unwind_scope_range(l, cur_depth, eff->scope_depth);
        if (eff->bound_ty != TYPE_UNIT) {
            ir_val_t stored = lw_wrap_effect_value(l, eff, IR_VAL_NONE, TYPE_UNIT, false);
            lw_emit_store_slot(l, eff->bound_slot, stored);
        }
        lw_emit_br(l, eff->end_bb);
        eff->end_reachable = true;
        return;
    }

    if (l->is_main || l->info->is_task) {
        effect_lower_ctx_t *outer_eff = &l->effects.items[0];
        lw_emit_unwind_scope_range(l, cur_depth, outer_eff->scope_depth);
        lw_emit_br(l, outer_eff->end_bb);
        outer_eff->end_reachable = true;
        return;
    }

    type_id_t ret_ty = l->inst->return_type;
    if (ret_ty == TYPE_UNIT) {
        lw_emit_unwind_scope_range(l, cur_depth, 0);
        lw_emit_ret(l, IR_VAL_NONE);
        return;
    }
    if (type_is_option(&l->check->types, ret_ty)) {
        ir_inst_t u = {.op = IR_CONST_UNIT, .tok_op = TOK_EOF, .type = TYPE_UNIT,
                       .aux_type = TYPE_NONE};
        ir_val_t uv = lw_emit_inst(l, u, true);
        ir_val_t wrapped = lw_emit_union_wrap(l, uv, TYPE_UNIT, ret_ty, 1);
        lw_emit_unwind_scope_range(l, cur_depth, 0);
        lw_emit_ret(l, wrapped);
        return;
    }
    const result_sig_t *rs = type_result_sig(&l->check->types, ret_ty);
    if (rs != nullptr && type_is_option(&l->check->types, rs->ok)) {
        ir_inst_t u = {.op = IR_CONST_UNIT, .tok_op = TOK_EOF, .type = TYPE_UNIT,
                       .aux_type = TYPE_NONE};
        ir_val_t uv = lw_emit_inst(l, u, true);
        ir_val_t none_v = lw_emit_union_wrap(l, uv, TYPE_UNIT, rs->ok, 1);
        ir_val_t wrapped = lw_emit_union_wrap(l, none_v, rs->ok, ret_ty, 0);
        lw_emit_unwind_scope_range(l, cur_depth, 0);
        lw_emit_ret(l, wrapped);
        return;
    }
    lw_fail(l, "option none propagation in non-option function instance %" PRIu32, l->inst->id);
}

/*
 * Emits a failure exit from inside `&` / `- { ... }` or from a failed `- h` /
 * unbound join block. Unwinds every active join frame (waiting for owned tasks
 * and discarding child errors) down to the nearest bound effect/join block,
 * or all the way out to the enclosing function/task or `<main>`.
 */
static void lower_effect_err_exit(lower_t *l, ir_val_t err_val, type_id_t err_ty) {
    size_t target_idx = SIZE_MAX;
    for (size_t i = l->effects.len; i > 0; i--) {
        if (l->effects.items[i - 1].bound) {
            target_idx = i - 1;
            break;
        }
    }

    uint32_t cur_depth = (uint32_t)l->scope_stack.len;
    size_t stop = target_idx == SIZE_MAX ? 0 : target_idx;
    for (size_t i = l->effects.len; i > stop; i--) {
        const effect_lower_ctx_t *eff = &l->effects.items[i - 1];
        if (!eff->is_join) {
            continue;
        }
        lw_emit_unwind_scope_range(l, cur_depth, eff->scope_depth);
        cur_depth = eff->scope_depth;
        (void)emit_join_frame_exit(l, eff->frame_id, TYPE_NEVER, true);
    }

    if (target_idx != SIZE_MAX) {
        effect_lower_ctx_t *eff = &l->effects.items[target_idx];
        lw_emit_unwind_scope_range(l, cur_depth, eff->scope_depth);
        if (eff->bound_ty != TYPE_UNIT) {
            ir_val_t stored = lw_wrap_effect_value(l, eff, err_val, err_ty, true);
            lw_emit_store_slot(l, eff->bound_slot, stored);
        }
        lw_emit_br(l, eff->end_bb);
        eff->end_reachable = true;
        return;
    }

    if (l->is_main) {
        lower_main_err_exit_from(l, err_val, err_ty, cur_depth);
        return;
    }
    type_id_t ret_ty = l->inst->return_type;
    if (l->info->is_task && !type_is_result(&l->check->types, ret_ty)) {
        /* Error-only task (`ok_type == never`): return the error payload directly. */
        ir_val_t val = lw_maybe_wrap_sum(l, err_val, err_ty, ret_ty);
        lw_emit_unwind_scope_range(l, cur_depth, 0);
        lw_emit_ret(l, val);
        return;
    }
    const result_sig_t *rs = type_result_sig(&l->check->types, ret_ty);
    if (rs == nullptr) {
        lw_fail(l, "error propagation in non-result function instance %" PRIu32, l->inst->id);
        return;
    }
    ir_val_t val = lw_maybe_wrap_sum(l, err_val, err_ty, rs->err);
    val = lw_lower_postconditions(l, val, rs->err, true);
    ir_val_t wrapped = lw_emit_union_wrap(l, val, rs->err, ret_ty, 1);
    lw_emit_unwind_scope_range(l, cur_depth, 0);
    lw_emit_ret(l, wrapped);
}

/*
 * Lowers an expression in an auto-unwrap position inside an `&` effect block.
 * If it is a call returning `result(Ok, Err)`, branches on the tag: the error
 * edge jumps to the effect block's failure exit and the ok edge continues with
 * the ok payload (when `need_val` is true and `Ok != unit`).
 */
ir_val_t lw_lower_effect_rhs(lower_t *l, node_id_t expr_id, type_id_t *out_ty, bool need_val) {
    type_id_t raw_ty = lw_cur_type_of(l, expr_id);
    if (will_unwrap_call(l, expr_id)) {
        if (type_is_option(&l->check->types, raw_ty)) {
            type_id_t elem_ty = type_option_elem(&l->check->types, raw_ty);
            ir_val_t opt_val = lw_lower_expr(l, expr_id);
            if (l->oom || l->error != nullptr) {
                return IR_VAL_NONE;
            }
            ir_slot_id_t opt_slot = lw_alloc_temp_slot(l, raw_ty);
            lw_emit_store_slot(l, opt_slot, opt_val);

            ir_val_t o1 = lw_emit_load_slot(l, opt_slot, raw_ty);
            ir_inst_t tag_in = {.op = IR_UNION_TAG, .tok_op = TOK_EOF, .type = TYPE_UI8,
                                .aux_type = raw_ty, .unop = {.operand = o1}};
            ir_val_t tag = lw_emit_inst(l, tag_in, true);
            ir_inst_t z_in = {.op = IR_CONST_INT, .tok_op = TOK_EOF, .type = TYPE_UI8,
                              .aux_type = TYPE_NONE, .ival = 0};
            ir_val_t zero = lw_emit_inst(l, z_in, true);
            ir_val_t is_some = lw_emit_binop(l, TOK_EQ_EQ, TYPE_UI8, TYPE_BOOL, tag, zero);

            ir_block_id_t some_bb = lw_new_block(l, "eff.some");
            ir_block_id_t none_bb = lw_new_block(l, "eff.none");
            lw_emit_cond_br(l, is_some, some_bb, none_bb);

            l->cur_bb = none_bb;
            lower_effect_none_exit(l);

            l->cur_bb = some_bb;
            if (out_ty != nullptr) {
                *out_ty = elem_ty;
            }
            if (!need_val || elem_ty == TYPE_UNIT) {
                return IR_VAL_NONE;
            }
            ir_val_t o_some = lw_emit_load_slot(l, opt_slot, raw_ty);
            ir_inst_t un_some = {.op = IR_UNION_UNWRAP, .tok_op = TOK_EOF, .type = elem_ty,
                                 .aux_type = raw_ty,
                                 .union_op = {.operand = o_some, .variant_idx = 0}};
            return lw_emit_inst(l, un_some, true);
        }
        const result_sig_t *rs = type_result_sig(&l->check->types, raw_ty);
        if (rs == nullptr) {
            lw_fail(l, "missing result signature for call #%" PRIu32, expr_id);
            return IR_VAL_NONE;
        }
        ir_val_t res_val = lw_lower_expr(l, expr_id);
        if (l->oom || l->error != nullptr) {
            return IR_VAL_NONE;
        }
        ir_slot_id_t res_slot = lw_alloc_temp_slot(l, raw_ty);
        lw_emit_store_slot(l, res_slot, res_val);

        ir_val_t r1 = lw_emit_load_slot(l, res_slot, raw_ty);
        ir_inst_t tag_in = {.op = IR_UNION_TAG, .tok_op = TOK_EOF, .type = TYPE_UI8,
                            .aux_type = raw_ty, .unop = {.operand = r1}};
        ir_val_t tag = lw_emit_inst(l, tag_in, true);
        ir_inst_t z_in = {.op = IR_CONST_INT, .tok_op = TOK_EOF, .type = TYPE_UI8,
                          .aux_type = TYPE_NONE, .ival = 0};
        ir_val_t zero = lw_emit_inst(l, z_in, true);
        ir_val_t is_ok = lw_emit_binop(l, TOK_EQ_EQ, TYPE_UI8, TYPE_BOOL, tag, zero);

        ir_block_id_t ok_bb = lw_new_block(l, "eff.ok");
        ir_block_id_t err_bb = lw_new_block(l, "eff.err");
        lw_emit_cond_br(l, is_ok, ok_bb, err_bb);

        l->cur_bb = err_bb;
        ir_val_t err_val = IR_VAL_NONE;
        if (rs->err == TYPE_UNIT) {
            ir_inst_t u = {.op = IR_CONST_UNIT, .tok_op = TOK_EOF, .type = TYPE_UNIT,
                           .aux_type = TYPE_NONE};
            err_val = lw_emit_inst(l, u, true);
        } else {
            ir_val_t r_err = lw_emit_load_slot(l, res_slot, raw_ty);
            ir_inst_t un_err = {.op = IR_UNION_UNWRAP, .tok_op = TOK_EOF, .type = rs->err,
                                .aux_type = raw_ty,
                                .union_op = {.operand = r_err, .variant_idx = 1}};
            err_val = lw_emit_inst(l, un_err, true);
        }
        lower_effect_err_exit(l, err_val, rs->err);

        l->cur_bb = ok_bb;
        if (type_is_option(&l->check->types, rs->ok)) {
            type_id_t opt_ty = rs->ok;
            type_id_t elem_ty = type_option_elem(&l->check->types, opt_ty);
            ir_val_t r_ok = lw_emit_load_slot(l, res_slot, raw_ty);
            ir_inst_t un_ok = {.op = IR_UNION_UNWRAP, .tok_op = TOK_EOF, .type = opt_ty,
                               .aux_type = raw_ty,
                               .union_op = {.operand = r_ok, .variant_idx = 0}};
            ir_val_t opt_val = lw_emit_inst(l, un_ok, true);
            ir_slot_id_t opt_slot = lw_alloc_temp_slot(l, opt_ty);
            lw_emit_store_slot(l, opt_slot, opt_val);

            ir_val_t o1 = lw_emit_load_slot(l, opt_slot, opt_ty);
            ir_inst_t otag_in = {.op = IR_UNION_TAG, .tok_op = TOK_EOF, .type = TYPE_UI8,
                                 .aux_type = opt_ty, .unop = {.operand = o1}};
            ir_val_t otag = lw_emit_inst(l, otag_in, true);
            ir_inst_t oz_in = {.op = IR_CONST_INT, .tok_op = TOK_EOF, .type = TYPE_UI8,
                               .aux_type = TYPE_NONE, .ival = 0};
            ir_val_t ozero = lw_emit_inst(l, oz_in, true);
            ir_val_t is_some = lw_emit_binop(l, TOK_EQ_EQ, TYPE_UI8, TYPE_BOOL, otag, ozero);

            ir_block_id_t some_bb = lw_new_block(l, "eff.some");
            ir_block_id_t none_bb = lw_new_block(l, "eff.none");
            lw_emit_cond_br(l, is_some, some_bb, none_bb);

            l->cur_bb = none_bb;
            lower_effect_none_exit(l);

            l->cur_bb = some_bb;
            if (out_ty != nullptr) {
                *out_ty = elem_ty;
            }
            if (!need_val || elem_ty == TYPE_UNIT) {
                return IR_VAL_NONE;
            }
            ir_val_t o_some = lw_emit_load_slot(l, opt_slot, opt_ty);
            ir_inst_t un_some = {.op = IR_UNION_UNWRAP, .tok_op = TOK_EOF, .type = elem_ty,
                                 .aux_type = opt_ty,
                                 .union_op = {.operand = o_some, .variant_idx = 0}};
            return lw_emit_inst(l, un_some, true);
        }
        if (out_ty != nullptr) {
            *out_ty = rs->ok;
        }
        if (!need_val || rs->ok == TYPE_UNIT) {
            return IR_VAL_NONE;
        }
        ir_val_t r_ok = lw_emit_load_slot(l, res_slot, raw_ty);
        ir_inst_t un_ok = {.op = IR_UNION_UNWRAP, .tok_op = TOK_EOF, .type = rs->ok,
                           .aux_type = raw_ty,
                           .union_op = {.operand = r_ok, .variant_idx = 0}};
        return lw_emit_inst(l, un_ok, true);
    }
    if (out_ty != nullptr) {
        *out_ty = raw_ty;
    }
    return lw_lower_expr(l, expr_id);
}

/* Lowers a field or nested-field assignment (`~ x.f = v`, `~ x.a.b = v`, `~ .f = v`). */

static void lower_return(lower_t *l, const ast_node_t *node) {
    if (l->effects.len > 0) {
        effect_lower_ctx_t *eff = &l->effects.items[l->effects.len - 1];
        type_id_t val_ty = TYPE_UNIT;
        ir_val_t val = IR_VAL_NONE;
        if (node->a != NODE_NONE) {
            val = lw_lower_effect_rhs(l, node->a, &val_ty, eff->bound);
            if (l->oom || l->error != nullptr) {
                return;
            }
        }
        /* Re-fetch after potential array growth during lowering. */
        eff = &l->effects.items[l->effects.len - 1];
        if (eff->is_join) {
            /*
             * Inside a join block `- { ... }`, capture the yielded value before
             * waiting for owned tasks in `ok_exit_bb`.
             */
            if (eff->bound && eff->ok_slot != UINT32_MAX) {
                if (node->a == NODE_NONE) {
                    ir_inst_t u = {.op = IR_CONST_UNIT, .tok_op = TOK_EOF, .type = TYPE_UNIT,
                                   .aux_type = TYPE_NONE};
                    val = lw_emit_inst(l, u, true);
                    val_ty = TYPE_UNIT;
                }
                ir_val_t stored = lw_maybe_wrap_sum(l, val, val_ty, eff->ok_ty);
                lw_emit_store_slot(l, eff->ok_slot, stored);
            }
            lw_emit_unwind_scopes(l, eff->scope_depth);
            lw_emit_br(l, eff->ok_exit_bb);
            eff->ok_exit_reachable = true;
            return;
        }
        if (eff->bound && eff->bound_ty != TYPE_UNIT) {
            ir_val_t stored = lw_wrap_effect_value(l, eff, val, val_ty, false);
            lw_emit_store_slot(l, eff->bound_slot, stored);
        }
        lw_emit_unwind_scopes(l, eff->scope_depth);
        lw_emit_br(l, eff->end_bb);
        eff->end_reachable = true;
        return;
    }
    type_id_t ret_ty = l->inst->return_type;
    if (!l->is_main && l->inst->is_option && type_is_option(&l->check->types, ret_ty)) {
        ir_val_t wrapped = IR_VAL_NONE;
        if (node->a == NODE_NONE) {
            ir_inst_t u = {.op = IR_CONST_UNIT, .tok_op = TOK_EOF, .type = TYPE_UNIT,
                           .aux_type = TYPE_NONE};
            ir_val_t uv = lw_emit_inst(l, u, true);
            wrapped = lw_emit_union_wrap(l, uv, TYPE_UNIT, ret_ty, 1);
        } else {
            type_id_t elem_ty = type_option_elem(&l->check->types, ret_ty);
            type_id_t expr_ty = lw_cur_type_of(l, node->a);
            ir_val_t payload = lw_lower_expr(l, node->a);
            if (l->oom || l->error != nullptr) {
                return;
            }
            payload = lw_maybe_wrap_sum(l, payload, expr_ty, elem_ty);
            payload = lw_lower_postconditions(l, payload, elem_ty, false);
            wrapped = lw_emit_union_wrap(l, payload, elem_ty, ret_ty, 0);
        }
        lw_emit_unwind_scopes(l, 0);
        lw_emit_ret(l, wrapped);
        return;
    }
    if (!l->is_main && l->inst->has_err_return && type_is_result(&l->check->types, ret_ty)) {
        const result_sig_t *rs = type_result_sig(&l->check->types, ret_ty);
        ir_val_t payload = IR_VAL_NONE;
        type_id_t pty = rs->ok;
        if (l->inst->is_option && type_is_option(&l->check->types, rs->ok)) {
            type_id_t elem_ty = type_option_elem(&l->check->types, rs->ok);
            if (node->a == NODE_NONE) {
                ir_inst_t u = {.op = IR_CONST_UNIT, .tok_op = TOK_EOF, .type = TYPE_UNIT,
                               .aux_type = TYPE_NONE};
                ir_val_t uv = lw_emit_inst(l, u, true);
                payload = lw_emit_union_wrap(l, uv, TYPE_UNIT, rs->ok, 1);
            } else {
                type_id_t expr_ty = lw_cur_type_of(l, node->a);
                ir_val_t inner = lw_lower_expr(l, node->a);
                if (l->oom || l->error != nullptr) {
                    return;
                }
                inner = lw_maybe_wrap_sum(l, inner, expr_ty, elem_ty);
                payload = lw_emit_union_wrap(l, inner, elem_ty, rs->ok, 0);
            }
        } else if (node->a == NODE_NONE || rs->ok == TYPE_UNIT) {
            if (node->a != NODE_NONE) {
                (void)lw_lower_expr(l, node->a);
            }
            ir_inst_t u = {.op = IR_CONST_UNIT, .tok_op = TOK_EOF, .type = TYPE_UNIT,
                           .aux_type = TYPE_NONE};
            payload = lw_emit_inst(l, u, true);
            payload = lw_maybe_wrap_sum(l, payload, TYPE_UNIT, rs->ok);
        } else {
            type_id_t expr_ty = lw_cur_type_of(l, node->a);
            payload = lw_lower_expr(l, node->a);
            if (l->oom || l->error != nullptr) {
                return;
            }
            payload = lw_maybe_wrap_sum(l, payload, expr_ty, rs->ok);
        }
        payload = lw_lower_postconditions(l, payload, pty, false);
        ir_val_t wrapped = lw_emit_union_wrap(l, payload, pty, ret_ty, 0);
        lw_emit_unwind_scopes(l, 0);
        lw_emit_ret(l, wrapped);
        return;
    }
    if (node->a == NODE_NONE || ret_ty == TYPE_UNIT) {
        if (node->a != NODE_NONE) {
            (void)lw_lower_expr(l, node->a);
        }
        if (ret_ty != TYPE_UNIT && type_is_union(&l->check->types, ret_ty)) {
            /* Bare `^` inside a task whose ok type is a union containing `unit`. */
            ir_inst_t u = {.op = IR_CONST_UNIT, .tok_op = TOK_EOF, .type = TYPE_UNIT,
                           .aux_type = TYPE_NONE};
            ir_val_t uv = lw_emit_inst(l, u, true);
            ir_val_t wrapped = lw_maybe_wrap_sum(l, uv, TYPE_UNIT, ret_ty);
            lw_emit_unwind_scopes(l, 0);
            lw_emit_ret(l, wrapped);
            return;
        }
        (void)lw_lower_postconditions(l, IR_VAL_NONE, TYPE_UNIT, false);
        lw_emit_unwind_scopes(l, 0);
        lw_emit_ret(l, IR_VAL_NONE);
        return;
    }
    type_id_t expr_ty = lw_cur_type_of(l, node->a);
    ir_val_t val = lw_lower_expr(l, node->a);
    if (l->oom || l->error != nullptr) {
        return;
    }
    val = lw_maybe_wrap_sum(l, val, expr_ty, ret_ty);
    val = lw_lower_postconditions(l, val, ret_ty, false);
    lw_emit_unwind_scopes(l, 0);
    lw_emit_ret(l, val);
}

static void lower_err_return(lower_t *l, const ast_node_t *node) {
    type_id_t expr_ty = lw_cur_type_of(l, node->a);
    ir_val_t val = lw_lower_expr(l, node->a);
    if (l->oom || l->error != nullptr) {
        return;
    }
    if (l->effects.len > 0) {
        lower_effect_err_exit(l, val, expr_ty);
        return;
    }
    if (l->is_main) {
        lower_main_err_exit(l, val, expr_ty);
        return;
    }
    type_id_t ret_ty = l->inst->return_type;
    if (l->info->is_task && !type_is_result(&l->check->types, ret_ty)) {
        /* Error-only task (`ok_type == never`): return the error payload directly. */
        val = lw_maybe_wrap_sum(l, val, expr_ty, ret_ty);
        lw_emit_unwind_scopes(l, 0);
        lw_emit_ret(l, val);
        return;
    }
    const result_sig_t *rs = type_result_sig(&l->check->types, ret_ty);
    if (rs == nullptr) {
        lw_fail(l, "error return in non-result function instance %" PRIu32, l->inst->id);
        return;
    }
    val = lw_maybe_wrap_sum(l, val, expr_ty, rs->err);
    val = lw_lower_postconditions(l, val, rs->err, true);
    ir_val_t wrapped = lw_emit_union_wrap(l, val, rs->err, ret_ty, 1);
    lw_emit_unwind_scopes(l, 0);
    lw_emit_ret(l, wrapped);
}

static void lower_effect(lower_t *l, node_id_t id, const ast_node_t *node) {
    bool is_bound = node->a != NODE_NONE;
    type_id_t bound_ty = TYPE_NONE;
    ir_slot_id_t bound_slot = UINT32_MAX;
    if (is_bound) {
        symbol_id_t sym_id = check_symbol_of(l->check, l->inst->id, id);
        if (sym_id == SYMBOL_NONE || sym_id >= l->check->names.symbols.len) {
            lw_fail(l, "missing symbol for bound effect block #%" PRIu32, id);
            return;
        }
        const symbol_t *sym = &l->check->names.symbols.items[sym_id];
        if (sym->fn != l->inst->key.fn.node || sym->slot.index >= l->inst->nslots) {
            lw_fail(l, "slot out of range for bound effect block #%" PRIu32, id);
            return;
        }
        bound_slot = sym->slot.index;
        bound_ty = l->inst->slot_types[bound_slot];
    }

    ir_block_id_t end_bb = lw_new_block(l, "effect.end");
    uint32_t outer_depth = (uint32_t)l->scope_stack.len;
    bool wraps_result = is_bound && check_effect_wraps_result(l->check, l->inst->id, id);
    bool wraps_option = is_bound && check_effect_wraps_option(l->check, l->inst->id, id);
    effect_lower_ctx_t ctx = {
        .bound = is_bound,
        .wraps_result = wraps_result,
        .wraps_option = wraps_option,
        .bound_ty = bound_ty,
        .bound_slot = bound_slot,
        .end_bb = end_bb,
        .scope_depth = outer_depth,
        .end_reachable = false,
    };
    if (!array_push(l->arena, &l->effects, ctx)) {
        l->oom = true;
        return;
    }

    const ast_node_t *block = ast_get(l->check->ast, node->b);
    uint32_t scope_id = (block != nullptr && block->kind == AST_BLOCK &&
                         node->b < l->check->ast->nodes.len)
                            ? l->check->names.scope_of[node->b]
                            : UINT32_MAX;
    bool pushed = false;
    if (scope_id != UINT32_MAX) {
        if (!array_push(l->arena, &l->scope_stack, scope_id)) {
            l->oom = true;
            l->effects.len--;
            return;
        }
        lw_emit_scope_enter(l, scope_id);
        pushed = true;
    }

    if (block != nullptr && block->kind == AST_BLOCK) {
        lw_lower_stmts(l, node->b);
    }

    if (!l->oom && l->error == nullptr && !lw_cur_terminated(l)) {
        if (is_bound && bound_ty != TYPE_UNIT) {
            const effect_lower_ctx_t *eff = &l->effects.items[l->effects.len - 1];
            ir_val_t unit_wrapped = lw_wrap_effect_value(l, eff, IR_VAL_NONE, TYPE_UNIT, false);
            lw_emit_store_slot(l, bound_slot, unit_wrapped);
        }
        if (pushed) {
            lw_emit_scope_exit(l, scope_id);
        }
        lw_emit_br(l, end_bb);
        l->effects.items[l->effects.len - 1].end_reachable = true;
    }
    if (pushed) {
        l->scope_stack.len--;
    }

    bool end_reachable = l->effects.items[l->effects.len - 1].end_reachable;
    l->effects.len--;
    if (end_reachable) {
        l->cur_bb = end_bb;
    }
}

/*
 * Computes the raw IR return type of a task with handle type `task(ok, err)`:
 *   - `ok` when `err == never`
 *   - `err` when `ok == never`
 *   - `result(ok, err)` when both exist.
 */
static type_id_t task_raw_outcome_type(lower_t *l, const task_sig_t *ts) {
    if (ts->err == TYPE_NEVER) {
        return ts->ok;
    }
    if (ts->ok == TYPE_NEVER) {
        return ts->err;
    }
    type_id_t rty = type_find_result(l->mod->types, ts->ok, ts->err);
    if (rty == TYPE_NONE) {
        lw_fail(l, "missing interned result(%" PRIu32 ", %" PRIu32 ") for task",
                ts->ok, ts->err);
    }
    return rty;
}

/*
 * Lowers a call-body spawn (`+ f(a, b)`, `+ obj.m(a)`, `+ cl(a)`):
 * evaluates the callee/receiver/arguments in order in the spawner, synthesizes
 * a thin `is_task_call_wrapper` `ir_fn_t` whose captures hold those values,
 * and emits `IR_SPAWN` targeting the wrapper.
 */
static ir_val_t lower_spawn_call(lower_t *l, node_id_t spawn_id, node_id_t call_id,
                                 type_id_t task_ty, const task_sig_t *ts) {
    const ast_t *ast = l->check->ast;
    const ast_node_t *call_node = ast_get(ast, call_id);
    if (call_node == nullptr || call_node->kind != AST_CALL) {
        lw_fail(l, "spawn call body missing AST_CALL at #%" PRIu32, spawn_id);
        return IR_VAL_NONE;
    }

    uint16_t call_flags = lw_cur_flags_of(l, call_id);
    node_list_t arg_nodes = ast_kids(ast, call_id);

    enum {
        WRAP_PRINT,
        WRAP_SLEEP,
        WRAP_NOW,
        WRAP_MAP_NEW,
        WRAP_MAP_OP,
        WRAP_INDIRECT,
        WRAP_DIRECT,
    } kind = WRAP_DIRECT;

    type_id_t call_ret = lw_cur_type_of(l, call_id);
    instance_id_t direct_target = INSTANCE_NONE;
    bool direct_has_env = false;
    bool child_err = false;
    type_id_t indirect_callee_ty = TYPE_NONE;
    type_id_t print_arg_ty = TYPE_NONE;
    ir_op_t map_wrap_op = IR_MAP_LEN;
    bool map_wrap_is_empty = false;
    type_id_t map_wrap_ty = TYPE_NONE;
    type_id_t map_wrap_key_ty = TYPE_NONE;
    type_id_t map_wrap_val_ty = TYPE_NONE;

    array_t(ir_val_t) cap_vals = {0};
    array_t(type_id_t) cap_tys = {0};

    const ast_node_t *mcallee = ast_get(ast, call_node->a);
    type_id_t pre_callee_ty = lw_cur_type_of(l, call_node->a);
    node_id_t pre_callee_fn = type_fn_node(&l->check->types, pre_callee_ty);
    bool is_map_make = (call_flags & RESOLVE_F_MAP_MAKE) != 0 ||
                       (pre_callee_fn != NODE_NONE &&
                        l->check->names.fn_index[pre_callee_fn] != UINT32_MAX &&
                        l->check->names.fns.items[l->check->names.fn_index[pre_callee_fn]].is_map_make &&
                        arg_nodes.len == 0);

    if ((call_flags & RESOLVE_F_BUILTIN_PRINT) != 0) {
        kind = WRAP_PRINT;
        call_ret = TYPE_UNIT;
        if (arg_nodes.len != 1) {
            lw_fail(l, "invalid arity for spawned print");
            return IR_VAL_NONE;
        }
        ir_val_t av = lw_lower_expr(l, arg_nodes.items[0]);
        print_arg_ty = lw_cur_type_of(l, arg_nodes.items[0]);
        if (!array_push(l->arena, &cap_vals, av) ||
            !array_push(l->arena, &cap_tys, print_arg_ty)) {
            l->oom = true;
            return IR_VAL_NONE;
        }
    } else if ((call_flags & RESOLVE_F_SLEEP_MS) != 0) {
        kind = WRAP_SLEEP;
        call_ret = TYPE_UNIT;
        if (arg_nodes.len != 1) {
            lw_fail(l, "invalid arity for spawned runtime.sleep_ms");
            return IR_VAL_NONE;
        }
        ir_val_t av = lw_lower_expr(l, arg_nodes.items[0]);
        if (!array_push(l->arena, &cap_vals, av) ||
            !array_push(l->arena, &cap_tys, TYPE_I64)) {
            l->oom = true;
            return IR_VAL_NONE;
        }
    } else if ((call_flags & RESOLVE_F_NOW_MS) != 0) {
        kind = WRAP_NOW;
        call_ret = TYPE_I64;
    } else if (is_map_make) {
        kind = WRAP_MAP_NEW;
    } else if (mcallee != nullptr && mcallee->kind == AST_FIELD &&
               (lw_cur_flags_of(l, call_node->a) & RESOLVE_F_MOD_REF) == 0 &&
               type_is_map(&l->check->types, lw_cur_type_of(l, mcallee->a))) {
        kind = WRAP_MAP_OP;
        map_wrap_ty = lw_cur_type_of(l, mcallee->a);
        const map_sig_t *ms = type_map_sig(&l->check->types, map_wrap_ty);
        map_wrap_key_ty = ms != nullptr ? ms->key : TYPE_NONE;
        map_wrap_val_ty = ms != nullptr ? ms->val : TYPE_NONE;
        ir_val_t mv = lw_lower_expr(l, mcallee->a);
        if (!array_push(l->arena, &cap_vals, mv) ||
            !array_push(l->arena, &cap_tys, map_wrap_ty)) {
            l->oom = true;
            return IR_VAL_NONE;
        }
        str_t mname = ast_node_text(ast, mcallee->b);
        if (str_eq_cstr(mname, "put")) {
            map_wrap_op = IR_MAP_PUT;
            if (arg_nodes.len >= 2 && ms != nullptr) {
                type_id_t kty = lw_cur_type_of(l, arg_nodes.items[0]);
                type_id_t vty = lw_cur_type_of(l, arg_nodes.items[1]);
                ir_val_t kv = lw_lower_expr(l, arg_nodes.items[0]);
                ir_val_t vv = lw_lower_expr(l, arg_nodes.items[1]);
                if (!l->oom && l->error == nullptr) {
                    kv = lw_maybe_wrap_sum(l, kv, kty, ms->key);
                    vv = lw_maybe_wrap_sum(l, vv, vty, ms->val);
                }
                if (!array_push(l->arena, &cap_vals, kv) ||
                    !array_push(l->arena, &cap_tys, ms->key) ||
                    !array_push(l->arena, &cap_vals, vv) ||
                    !array_push(l->arena, &cap_tys, ms->val)) {
                    l->oom = true;
                    return IR_VAL_NONE;
                }
            }
        } else if (str_eq_cstr(mname, "get") || str_eq_cstr(mname, "remove") ||
                   str_eq_cstr(mname, "has") || str_eq_cstr(mname, "hash_key") ||
                   str_eq_cstr(mname, "bucket_index")) {
            if (str_eq_cstr(mname, "get")) {
                map_wrap_op = IR_MAP_GET;
            } else if (str_eq_cstr(mname, "remove")) {
                map_wrap_op = IR_MAP_REMOVE;
            } else if (str_eq_cstr(mname, "has")) {
                map_wrap_op = IR_MAP_HAS;
            } else if (str_eq_cstr(mname, "hash_key")) {
                map_wrap_op = IR_MAP_HASH_KEY;
            } else {
                map_wrap_op = IR_MAP_BUCKET_INDEX;
            }
            if (arg_nodes.len >= 1 && ms != nullptr) {
                type_id_t kty = lw_cur_type_of(l, arg_nodes.items[0]);
                ir_val_t kv = lw_lower_expr(l, arg_nodes.items[0]);
                if (!l->oom && l->error == nullptr) {
                    kv = lw_maybe_wrap_sum(l, kv, kty, ms->key);
                }
                if (!array_push(l->arena, &cap_vals, kv) ||
                    !array_push(l->arena, &cap_tys, ms->key)) {
                    l->oom = true;
                    return IR_VAL_NONE;
                }
            }
        } else if (str_eq_cstr(mname, "seed")) {
            map_wrap_op = IR_MAP_SEED;
            if (arg_nodes.len >= 2) {
                ir_val_t kv = lw_lower_expr(l, arg_nodes.items[0]);
                ir_val_t vv = lw_lower_expr(l, arg_nodes.items[1]);
                if (!array_push(l->arena, &cap_vals, kv) ||
                    !array_push(l->arena, &cap_tys, TYPE_UI64) ||
                    !array_push(l->arena, &cap_vals, vv) ||
                    !array_push(l->arena, &cap_tys, TYPE_UI64)) {
                    l->oom = true;
                    return IR_VAL_NONE;
                }
            }
        } else if (str_eq_cstr(mname, "is_empty")) {
            map_wrap_is_empty = true;
        } else if (str_eq_cstr(mname, "keys")) {
            map_wrap_op = IR_MAP_KEYS;
        } else if (str_eq_cstr(mname, "values")) {
            map_wrap_op = IR_MAP_VALUES;
        } else if (str_eq_cstr(mname, "entries") || str_eq_cstr(mname, "to_list")) {
            map_wrap_op = IR_MAP_ENTRIES;
        } else {
            map_wrap_op = IR_MAP_LEN;
        }
    } else {
        type_id_t callee_ty = lw_cur_type_of(l, call_node->a);
        if (type_is_closure(&l->check->types, callee_ty)) {
            kind = WRAP_INDIRECT;
            indirect_callee_ty = callee_ty;
            child_err = check_spawn_has_child_err(l->check, l->inst->id, spawn_id);
            ir_val_t cv = lw_lower_expr(l, call_node->a);
            if (!array_push(l->arena, &cap_vals, cv) ||
                !array_push(l->arena, &cap_tys, callee_ty)) {
                l->oom = true;
                return IR_VAL_NONE;
            }
            for (uint32_t i = 0; i < arg_nodes.len; i++) {
                ir_val_t av = lw_lower_expr(l, arg_nodes.items[i]);
                type_id_t aty = lw_cur_type_of(l, arg_nodes.items[i]);
                if (!array_push(l->arena, &cap_vals, av) ||
                    !array_push(l->arena, &cap_tys, aty)) {
                    l->oom = true;
                    return IR_VAL_NONE;
                }
            }
        } else {
            kind = WRAP_DIRECT;
            direct_target = lw_cur_call_target(l, call_id);
            if (direct_target == INSTANCE_NONE || direct_target >= l->check->instances.len) {
                lw_fail(l, "missing call target for spawned call #%" PRIu32, call_id);
                return IR_VAL_NONE;
            }
            const fn_instance_t *tinst = l->check->instances.items[direct_target];
            const fn_info_t *tinfo = &l->check->names.fns.items[tinst->fn_info];
            call_ret = tinst->return_type;
            child_err = tinst->spawned_err_types.len > 0;

            if (tinfo->captures.len > 0) {
                direct_has_env = true;
                bool caller_owns_caps = (l->inst->key.fn.node == tinfo->parent_fn);
                if (!caller_owns_caps && l->info->captures.len > 0) {
                    bool all_match = true;
                    for (size_t ci = 0; ci < tinfo->captures.len; ci++) {
                        symbol_id_t want_root = tinfo->captures.items[ci].root_sym;
                        bool found = false;
                        for (size_t cj = 0; cj < l->info->captures.len; cj++) {
                            if (l->info->captures.items[cj].root_sym == want_root) {
                                found = true;
                                break;
                            }
                        }
                        if (!found) {
                            all_match = false;
                            break;
                        }
                    }
                    caller_owns_caps = all_match;
                }
                ir_val_t env_val = IR_VAL_NONE;
                type_id_t env_ty = callee_ty;
                if (caller_owns_caps) {
                    type_id_t fty = TYPE_NONE;
                    for (size_t ti = 0; ti < l->check->types.types.len; ti++) {
                        if (type_fn_node(&l->check->types, (type_id_t)ti) == tinfo->node) {
                            fty = (type_id_t)ti;
                            break;
                        }
                    }
                    if (fty == TYPE_NONE) {
                        lw_fail(l, "missing function type for spawned capturing fn #%" PRIu32,
                                tinfo->node);
                        return IR_VAL_NONE;
                    }
                    env_ty = fty;
                    env_val = lw_emit_closure_new_for(l, direct_target, fty);
                } else {
                    env_val = lw_lower_expr(l, call_node->a);
                }
                if (!array_push(l->arena, &cap_vals, env_val) ||
                    !array_push(l->arena, &cap_tys, env_ty)) {
                    l->oom = true;
                    return IR_VAL_NONE;
                }
            }

            const ast_node_t *callee = ast_get(ast, call_node->a);
            bool is_method = callee != nullptr &&
                             ((callee->kind == AST_FIELD &&
                               (lw_cur_flags_of(l, call_node->a) & RESOLVE_F_MOD_REF) == 0) ||
                              (callee->kind == AST_RECEIVER && callee->a != NODE_NONE));
            if (is_method) {
                ir_val_t rv = IR_VAL_NONE;
                type_id_t rty = TYPE_NONE;
                if (callee->kind == AST_RECEIVER) {
                    rv = l->in_post ? lw_load_result(l)
                                    : lw_load_receiver(l, lw_cur_shape_of(l, call_node->a));
                    rty = l->in_post ? l->result_type
                                     : lw_lookup_shape_type(l, lw_cur_shape_of(l, call_node->a));
                } else {
                    rv = lw_lower_expr(l, callee->a);
                    rty = lw_cur_type_of(l, callee->a);
                }
                if (!array_push(l->arena, &cap_vals, rv) ||
                    !array_push(l->arena, &cap_tys, rty)) {
                    l->oom = true;
                    return IR_VAL_NONE;
                }
            }
            for (uint32_t i = 0; i < arg_nodes.len; i++) {
                ir_val_t av = lw_lower_expr(l, arg_nodes.items[i]);
                type_id_t aty = lw_cur_type_of(l, arg_nodes.items[i]);
                if (!array_push(l->arena, &cap_vals, av) ||
                    !array_push(l->arena, &cap_tys, aty)) {
                    l->oom = true;
                    return IR_VAL_NONE;
                }
            }
        }
    }
    if (l->oom || l->error != nullptr) {
        return IR_VAL_NONE;
    }

    type_id_t raw_ret = task_raw_outcome_type(l, ts);
    if (l->oom || l->error != nullptr) {
        return IR_VAL_NONE;
    }

    /* Synthesize the wrapper `ir_fn_t` for the call body. */
    instance_id_t wrap_id = (instance_id_t)l->mod->fns.len;
    ir_fn_t w = {
        .id = wrap_id,
        .node = spawn_id,
        .return_type = raw_ret,
        .has_err_return = ts->err != TYPE_NEVER,
        .is_task = true,
        .is_task_call_wrapper = true,
        .has_unjoined_err_children = child_err,
        .task_ok_type = ts->ok,
        .task_err_type = ts->err,
        .shape = SHAPE_NONE,
        .recv_slot = UINT32_MAX,
    };
    uint32_t ncaps = (uint32_t)cap_tys.len;
    if (ncaps > 0) {
        w.captures = arena_alloc(l->arena, ncaps * sizeof *w.captures);
        if (w.captures == nullptr || !array_reserve(l->arena, &w.slots, ncaps)) {
            l->oom = true;
            return IR_VAL_NONE;
        }
        for (uint32_t i = 0; i < ncaps; i++) {
            ir_slot_t sl = {
                .type = cap_tys.items[i],
                .scope_id = 0,
                .kind = BIND_DOLLAR,
                .alloc_kind = IR_ALLOC_NONE,
                .alloc_scope = UINT32_MAX,
            };
            (void)array_push(l->arena, &w.slots, sl);
            w.captures[i] = i;
        }
        w.ncaptures = ncaps;
    }

    /* Build the wrapper body using a temporary sub-lowerer targeting `&w`. */
    lower_t wl = {
        .arena = l->arena,
        .check = l->check,
        .mod = l->mod,
        .fn = &w,
        .node = spawn_id,
        .result_slot = UINT32_MAX,
    };
    wl.cur_bb = lw_new_block(&wl, "entry");
    if (!array_push(l->arena, &wl.scope_stack, 0u)) {
        l->oom = true;
        return IR_VAL_NONE;
    }
    lw_emit_scope_enter(&wl, 0u);

    ir_val_t *loaded = ncaps > 0 ? arena_alloc(l->arena, ncaps * sizeof *loaded) : nullptr;
    if (ncaps > 0 && loaded == nullptr) {
        l->oom = true;
        return IR_VAL_NONE;
    }
    for (uint32_t i = 0; i < ncaps; i++) {
        loaded[i] = lw_emit_load_slot(&wl, i, cap_tys.items[i]);
    }

    ir_val_t rv = IR_VAL_NONE;
    switch (kind) {
    case WRAP_PRINT: {
        ir_inst_t in = {
            .op = IR_PRINT,
            .tok_op = TOK_EOF,
            .type = TYPE_UNIT,
            .aux_type = print_arg_ty,
            .unop = {.operand = loaded[0]},
        };
        (void)lw_emit_inst(&wl, in, false);
        break;
    }
    case WRAP_SLEEP: {
        ir_inst_t in = {
            .op = IR_SLEEP_MS,
            .tok_op = TOK_EOF,
            .type = TYPE_UNIT,
            .aux_type = TYPE_I64,
            .unop = {.operand = loaded[0]},
        };
        (void)lw_emit_inst(&wl, in, false);
        break;
    }
    case WRAP_NOW: {
        ir_inst_t in = {
            .op = IR_NOW_MS,
            .tok_op = TOK_EOF,
            .type = TYPE_I64,
            .aux_type = TYPE_NONE,
        };
        rv = lw_emit_inst(&wl, in, true);
        break;
    }
    case WRAP_MAP_NEW: {
        ir_inst_t in = {
            .op = IR_MAP_NEW,
            .tok_op = TOK_EOF,
            .type = call_ret,
            .aux_type = TYPE_NONE,
            .map_new = {.kind = IR_ALLOC_NONE, .scope_id = UINT32_MAX},
        };
        rv = lw_emit_inst(&wl, in, true);
        break;
    }
    case WRAP_MAP_OP: {
        if (map_wrap_is_empty) {
            ir_val_t lval = lw_emit_inst(&wl, (ir_inst_t){
                .op = IR_MAP_LEN,
                .tok_op = TOK_EOF,
                .type = TYPE_I64,
                .aux_type = map_wrap_ty,
                .map_op = {
                    .map = loaded[0],
                    .key = IR_VAL_NONE,
                    .val = IR_VAL_NONE,
                    .key_type = map_wrap_key_ty,
                    .val_type = map_wrap_val_ty,
                },
            }, true);
            ir_val_t zval = lw_emit_inst(&wl, (ir_inst_t){
                .op = IR_CONST_INT,
                .tok_op = TOK_EOF,
                .type = TYPE_I64,
                .aux_type = TYPE_NONE,
                .ival = 0,
            }, true);
            rv = lw_emit_inst(&wl, (ir_inst_t){
                .op = IR_BINOP,
                .tok_op = TOK_EQ_EQ,
                .type = TYPE_BOOL,
                .aux_type = TYPE_I64,
                .binop = {.lhs = lval, .rhs = zval},
            }, true);
        } else {
            ir_inst_t in = {
                .op = map_wrap_op,
                .tok_op = TOK_EOF,
                .type = call_ret,
                .aux_type = map_wrap_ty,
                .map_op = {
                    .map = loaded[0],
                    .key = ncaps >= 2 ? loaded[1] : IR_VAL_NONE,
                    .val = ncaps >= 3 ? loaded[2] : IR_VAL_NONE,
                    .key_type = map_wrap_key_ty,
                    .val_type = map_wrap_val_ty,
                },
            };
            rv = lw_emit_inst(&wl, in, true);
        }
        break;
    }
    case WRAP_INDIRECT: {
        uint32_t astart = (uint32_t)w.args.len;
        for (uint32_t i = 1; i < ncaps; i++) {
            if (!array_push(l->arena, &w.args, loaded[i])) {
                l->oom = true;
                return IR_VAL_NONE;
            }
        }
        ir_inst_t in = {
            .op = IR_CALL_INDIRECT,
            .tok_op = TOK_EOF,
            .type = call_ret,
            .aux_type = indirect_callee_ty,
            .call_indirect = {
                .callee = loaded[0],
                .arg_start = astart,
                .arg_count = ncaps - 1,
            },
        };
        rv = lw_emit_inst(&wl, in, true);
        break;
    }
    case WRAP_DIRECT: {
        uint32_t first_arg = direct_has_env ? 1u : 0u;
        uint32_t astart = (uint32_t)w.args.len;
        for (uint32_t i = first_arg; i < ncaps; i++) {
            if (!array_push(l->arena, &w.args, loaded[i])) {
                l->oom = true;
                return IR_VAL_NONE;
            }
        }
        ir_inst_t in = {
            .op = IR_CALL,
            .tok_op = TOK_EOF,
            .type = call_ret,
            .aux_type = TYPE_NONE,
            .call = {
                .target = direct_target,
                .arg_start = astart,
                .arg_count = ncaps - first_arg,
                .env = direct_has_env ? loaded[0] : IR_VAL_NONE,
            },
        };
        rv = lw_emit_inst(&wl, in, true);
        break;
    }
    }

    if (raw_ret == call_ret) {
        lw_emit_scope_exit(&wl, 0u);
        lw_emit_ret(&wl, call_ret == TYPE_UNIT ? IR_VAL_NONE : rv);
    } else if (call_ret == TYPE_UNIT) {
        ir_inst_t u = {.op = IR_CONST_UNIT, .tok_op = TOK_EOF, .type = TYPE_UNIT,
                       .aux_type = TYPE_NONE};
        ir_val_t uv = lw_emit_inst(&wl, u, true);
        ir_val_t wrapped = lw_emit_union_wrap(&wl, uv, TYPE_UNIT, raw_ret, 0);
        lw_emit_scope_exit(&wl, 0u);
        lw_emit_ret(&wl, wrapped);
    } else if (!type_is_result(l->mod->types, call_ret)) {
        ir_val_t wrapped = lw_emit_union_wrap(&wl, rv, call_ret, raw_ret, 0);
        lw_emit_scope_exit(&wl, 0u);
        lw_emit_ret(&wl, wrapped);
    } else {
        /* Widen `result(Ok, E)` into `result(Ok, union(E, str))`. */
        const result_sig_t *crs = type_result_sig(l->mod->types, call_ret);
        const result_sig_t *wrs = type_result_sig(l->mod->types, raw_ret);
        ir_slot_id_t res_slot = lw_alloc_temp_slot(&wl, call_ret);
        lw_emit_store_slot(&wl, res_slot, rv);
        ir_val_t r0 = lw_emit_load_slot(&wl, res_slot, call_ret);
        ir_val_t tag = lw_emit_inst(&wl, (ir_inst_t){
            .op = IR_UNION_TAG, .tok_op = TOK_EOF, .type = TYPE_UI8,
            .aux_type = call_ret, .unop = {.operand = r0},
        }, true);
        ir_val_t zero = lw_emit_inst(&wl, (ir_inst_t){
            .op = IR_CONST_INT, .tok_op = TOK_EOF, .type = TYPE_UI8,
            .aux_type = TYPE_NONE, .ival = 0,
        }, true);
        ir_val_t is_ok = lw_emit_binop(&wl, TOK_EQ_EQ, TYPE_UI8, TYPE_BOOL, tag, zero);
        ir_block_id_t ok_bb = lw_new_block(&wl, "wrap.ok");
        ir_block_id_t err_bb = lw_new_block(&wl, "wrap.err");
        lw_emit_cond_br(&wl, is_ok, ok_bb, err_bb);

        wl.cur_bb = ok_bb;
        ir_val_t ok_pay = IR_VAL_NONE;
        if (crs->ok == TYPE_UNIT) {
            ok_pay = lw_emit_inst(&wl, (ir_inst_t){
                .op = IR_CONST_UNIT, .tok_op = TOK_EOF, .type = TYPE_UNIT,
                .aux_type = TYPE_NONE,
            }, true);
        } else {
            ir_val_t r1 = lw_emit_load_slot(&wl, res_slot, call_ret);
            ok_pay = lw_emit_inst(&wl, (ir_inst_t){
                .op = IR_UNION_UNWRAP, .tok_op = TOK_EOF, .type = crs->ok,
                .aux_type = call_ret, .union_op = {.operand = r1, .variant_idx = 0},
            }, true);
        }
        ir_val_t ok_w = lw_emit_union_wrap(&wl, ok_pay, wrs->ok, raw_ret, 0);
        lw_emit_scope_exit(&wl, 0u);
        lw_emit_ret(&wl, ok_w);

        wl.cur_bb = err_bb;
        ir_val_t err_pay = IR_VAL_NONE;
        if (crs->err == TYPE_UNIT) {
            err_pay = lw_emit_inst(&wl, (ir_inst_t){
                .op = IR_CONST_UNIT, .tok_op = TOK_EOF, .type = TYPE_UNIT,
                .aux_type = TYPE_NONE,
            }, true);
        } else {
            ir_val_t r2 = lw_emit_load_slot(&wl, res_slot, call_ret);
            err_pay = lw_emit_inst(&wl, (ir_inst_t){
                .op = IR_UNION_UNWRAP, .tok_op = TOK_EOF, .type = crs->err,
                .aux_type = call_ret, .union_op = {.operand = r2, .variant_idx = 1},
            }, true);
        }
        err_pay = lw_maybe_wrap_sum(&wl, err_pay, crs->err, wrs->err);
        ir_val_t err_w = lw_emit_union_wrap(&wl, err_pay, wrs->err, raw_ret, 1);
        lw_emit_scope_exit(&wl, 0u);
        lw_emit_ret(&wl, err_w);
    }

    lw_finalize_fn(&wl);
    if (wl.oom) {
        l->oom = true;
        return IR_VAL_NONE;
    }
    if (wl.error != nullptr) {
        l->error = wl.error;
        return IR_VAL_NONE;
    }
    if (!array_push(l->arena, &l->mod->fns, w)) {
        l->oom = true;
        return IR_VAL_NONE;
    }
    /* Refresh `l->fn` in case `mod->fns` reallocated. */
    l->fn = &l->mod->fns.items[l->inst->id];

    uint32_t arg_start = (uint32_t)l->fn->args.len;
    for (uint32_t i = 0; i < ncaps; i++) {
        if (!array_push(l->arena, &l->fn->args, cap_vals.items[i])) {
            l->oom = true;
            return IR_VAL_NONE;
        }
    }
    ir_inst_t sin = {
        .op = IR_SPAWN,
        .tok_op = TOK_EOF,
        .type = task_ty,
        .aux_type = TYPE_NONE,
        .spawn = {
            .target = wrap_id,
            .arg_start = arg_start,
            .arg_count = ncaps,
        },
    };
    return lw_emit_inst(l, sin, true);
}

static void lower_spawn(lower_t *l, node_id_t id, const ast_node_t *node) {
    type_id_t task_ty = lw_cur_type_of(l, id);
    const task_sig_t *ts = type_task_sig(&l->check->types, task_ty);
    if (ts == nullptr) {
        lw_fail(l, "spawn #%" PRIu32 " missing task handle type", id);
        return;
    }

    const ast_node_t *body = ast_get(l->check->ast, node->b);
    ir_val_t handle = IR_VAL_NONE;
    if (body != nullptr && (body->kind == AST_BLOCK || body->kind == AST_CLOSURE)) {
        instance_id_t target = lw_cur_call_target(l, id);
        if (target == INSTANCE_NONE || target >= l->check->instances.len) {
            lw_fail(l, "missing task body instance for spawn #%" PRIu32, id);
            return;
        }
        const fn_instance_t *tinst = l->check->instances.items[target];
        const fn_info_t *tinfo = &l->check->names.fns.items[tinst->fn_info];
        uint32_t ncaps = (uint32_t)tinfo->captures.len;
        ir_val_t *vals = ncaps > 0 ? arena_alloc(l->arena, ncaps * sizeof *vals) : nullptr;
        if (ncaps > 0 && vals == nullptr) {
            l->oom = true;
            return;
        }
        for (uint32_t i = 0; i < ncaps; i++) {
            vals[i] = lw_load_capture_arg(l, tinfo->node, i,
                                          tinfo->captures.items[i].outer_sym,
                                          tinfo->captures.items[i].root_sym);
            if (l->oom || l->error != nullptr) {
                return;
            }
        }
        uint32_t arg_start = (uint32_t)l->fn->args.len;
        for (uint32_t i = 0; i < ncaps; i++) {
            if (!array_push(l->arena, &l->fn->args, vals[i])) {
                l->oom = true;
                return;
            }
        }
        ir_inst_t sin = {
            .op = IR_SPAWN,
            .tok_op = TOK_EOF,
            .type = task_ty,
            .aux_type = TYPE_NONE,
            .spawn = {
                .target = target,
                .arg_start = arg_start,
                .arg_count = ncaps,
            },
        };
        handle = lw_emit_inst(l, sin, true);
    } else if (body != nullptr && body->kind == AST_CALL) {
        handle = lower_spawn_call(l, id, node->b, task_ty, ts);
    } else {
        lw_fail(l, "invalid spawn body at #%" PRIu32, id);
        return;
    }

    if (l->oom || l->error != nullptr) {
        return;
    }
    if (node->a != NODE_NONE) {
        symbol_id_t sym_id = check_symbol_of(l->check, l->inst->id, id);
        lw_store_symbol(l, sym_id, handle);
    }
}

static void lower_join_block(lower_t *l, node_id_t id, const ast_node_t *node) {
    bool is_bound = node->a != NODE_NONE;
    type_id_t bound_ty = TYPE_NONE;
    ir_slot_id_t bound_slot = UINT32_MAX;
    if (is_bound) {
        symbol_id_t sym_id = check_symbol_of(l->check, l->inst->id, id);
        if (sym_id == SYMBOL_NONE || sym_id >= l->check->names.symbols.len) {
            lw_fail(l, "missing symbol for bound join block #%" PRIu32, id);
            return;
        }
        const symbol_t *sym = &l->check->names.symbols.items[sym_id];
        if (sym->fn != l->inst->key.fn.node || sym->slot.index >= l->inst->nslots) {
            lw_fail(l, "slot out of range for bound join block #%" PRIu32, id);
            return;
        }
        bound_slot = sym->slot.index;
        bound_ty = l->inst->slot_types[bound_slot];
    }

    type_id_t owned_err_ty = check_join_owned_err(l->check, l->inst->id, id);
    if (owned_err_ty == TYPE_NONE) {
        owned_err_ty = TYPE_NEVER;
    }
    bool wraps_result = is_bound && check_effect_wraps_result(l->check, l->inst->id, id);

    /*
     * Determine the ok value slot (if any) used to hold the block's yielded
     * value while waiting for owned tasks at `IR_JOIN_FRAME_EXIT`.
     */
    type_id_t ok_ty = TYPE_UNIT;
    ir_slot_id_t ok_slot = UINT32_MAX;
    if (is_bound) {
        if (wraps_result) {
            const result_sig_t *rs = type_result_sig(&l->check->types, bound_ty);
            if (rs != nullptr) {
                ok_ty = rs->ok;
            }
        } else if (owned_err_ty == TYPE_NEVER) {
            ok_ty = bound_ty;
        } else {
            ok_ty = TYPE_NEVER;
        }
        if (ok_ty != TYPE_UNIT && ok_ty != TYPE_NEVER && ok_ty != TYPE_NONE) {
            ok_slot = lw_alloc_temp_slot(l, ok_ty);
        }
    }

    uint32_t frame_id = l->next_join_frame++;
    ir_block_id_t ok_exit_bb = lw_new_block(l, "join.ok_exit");
    ir_block_id_t end_bb = lw_new_block(l, "join.end");
    uint32_t outer_depth = (uint32_t)l->scope_stack.len;

    /* Bracket the block's lexical scope with `IR_JOIN_FRAME_ENTER` / `EXIT`. */
    emit_join_frame_enter(l, frame_id);

    effect_lower_ctx_t ctx = {
        .bound = is_bound,
        .is_join = true,
        .wraps_result = wraps_result,
        .frame_id = frame_id,
        .owned_err_ty = owned_err_ty,
        .bound_ty = bound_ty,
        .bound_slot = bound_slot,
        .ok_ty = ok_ty,
        .ok_slot = ok_slot,
        .end_bb = end_bb,
        .ok_exit_bb = ok_exit_bb,
        .scope_depth = outer_depth,
        .end_reachable = false,
        .ok_exit_reachable = false,
    };
    if (!array_push(l->arena, &l->effects, ctx)) {
        l->oom = true;
        return;
    }

    const ast_node_t *block = ast_get(l->check->ast, node->b);
    uint32_t scope_id = (block != nullptr && block->kind == AST_BLOCK &&
                         node->b < l->check->ast->nodes.len)
                            ? l->check->names.scope_of[node->b]
                            : UINT32_MAX;
    bool pushed = false;
    if (scope_id != UINT32_MAX) {
        if (!array_push(l->arena, &l->scope_stack, scope_id)) {
            l->oom = true;
            l->effects.len--;
            return;
        }
        lw_emit_scope_enter(l, scope_id);
        pushed = true;
    }

    if (block != nullptr && block->kind == AST_BLOCK) {
        lw_lower_stmts(l, node->b);
    }

    if (!l->oom && l->error == nullptr && !lw_cur_terminated(l)) {
        if (is_bound && ok_slot != UINT32_MAX) {
            ir_inst_t u = {.op = IR_CONST_UNIT, .tok_op = TOK_EOF, .type = TYPE_UNIT,
                           .aux_type = TYPE_NONE};
            ir_val_t uv = lw_emit_inst(l, u, true);
            ir_val_t stored = lw_maybe_wrap_sum(l, uv, TYPE_UNIT, ok_ty);
            lw_emit_store_slot(l, ok_slot, stored);
        }
        if (pushed) {
            lw_emit_scope_exit(l, scope_id);
        }
        lw_emit_br(l, ok_exit_bb);
        l->effects.items[l->effects.len - 1].ok_exit_reachable = true;
    }
    if (pushed) {
        l->scope_stack.len--;
    }

    /* Pop this join frame before emitting `ok_exit_bb` so unbound owned errors propagate outward. */
    effect_lower_ctx_t done = l->effects.items[--l->effects.len];

    if (!l->oom && l->error == nullptr && done.ok_exit_reachable) {
        l->cur_bb = ok_exit_bb;
        ir_val_t jf = emit_join_frame_exit(l, frame_id, owned_err_ty, false);
        if (owned_err_ty != TYPE_NEVER) {
            type_id_t jf_ty = type_find_result(l->mod->types, TYPE_UNIT, owned_err_ty);
            ir_slot_id_t jf_slot = lw_alloc_temp_slot(l, jf_ty);
            lw_emit_store_slot(l, jf_slot, jf);
            ir_val_t j0 = lw_emit_load_slot(l, jf_slot, jf_ty);
            ir_val_t tag = lw_emit_inst(l, (ir_inst_t){
                .op = IR_UNION_TAG, .tok_op = TOK_EOF, .type = TYPE_UI8,
                .aux_type = jf_ty, .unop = {.operand = j0},
            }, true);
            ir_val_t zero = lw_emit_inst(l, (ir_inst_t){
                .op = IR_CONST_INT, .tok_op = TOK_EOF, .type = TYPE_UI8,
                .aux_type = TYPE_NONE, .ival = 0,
            }, true);
            ir_val_t is_ok = lw_emit_binop(l, TOK_EQ_EQ, TYPE_UI8, TYPE_BOOL, tag, zero);

            ir_block_id_t ok_done_bb = lw_new_block(l, "join.ok_done");
            ir_block_id_t owned_err_bb = lw_new_block(l, "join.owned_err");
            lw_emit_cond_br(l, is_ok, ok_done_bb, owned_err_bb);

            l->cur_bb = owned_err_bb;
            ir_val_t err_val = IR_VAL_NONE;
            if (owned_err_ty == TYPE_UNIT) {
                err_val = lw_emit_inst(l, (ir_inst_t){
                    .op = IR_CONST_UNIT, .tok_op = TOK_EOF, .type = TYPE_UNIT,
                    .aux_type = TYPE_NONE,
                }, true);
            } else {
                ir_val_t j1 = lw_emit_load_slot(l, jf_slot, jf_ty);
                err_val = lw_emit_inst(l, (ir_inst_t){
                    .op = IR_UNION_UNWRAP, .tok_op = TOK_EOF, .type = owned_err_ty,
                    .aux_type = jf_ty, .union_op = {.operand = j1, .variant_idx = 1},
                }, true);
            }
            if (is_bound) {
                if (bound_ty != TYPE_UNIT) {
                    ir_val_t stored = lw_wrap_effect_value(l, &done, err_val, owned_err_ty, true);
                    lw_emit_store_slot(l, bound_slot, stored);
                }
                lw_emit_br(l, end_bb);
                done.end_reachable = true;
            } else {
                lower_effect_err_exit(l, err_val, owned_err_ty);
            }

            l->cur_bb = ok_done_bb;
        }
        if (is_bound && bound_ty != TYPE_UNIT) {
            ir_val_t ok_val = IR_VAL_NONE;
            if (ok_slot != UINT32_MAX) {
                ok_val = lw_emit_load_slot(l, ok_slot, ok_ty);
            }
            ir_val_t stored = lw_wrap_effect_value(l, &done, ok_val, ok_ty, false);
            lw_emit_store_slot(l, bound_slot, stored);
        }
        lw_emit_br(l, end_bb);
        done.end_reachable = true;
    }

    if (done.end_reachable) {
        l->cur_bb = end_bb;
    }
}

static void lower_join_handle(lower_t *l, node_id_t id, const ast_node_t *node) {
    bool is_bound = node->a != NODE_NONE;
    bool unwraps = is_bound && check_join_unwraps(l->check, l->inst->id, id);
    type_id_t handle_ty = lw_cur_type_of(l, node->b);
    const task_sig_t *ts = type_task_sig(&l->check->types, handle_ty);
    if (ts == nullptr) {
        lw_fail(l, "join #%" PRIu32 " expected task handle type", id);
        return;
    }
    ir_val_t handle = lw_lower_expr(l, node->b);
    if (l->oom || l->error != nullptr) {
        return;
    }

    type_id_t raw_ty = task_raw_outcome_type(l, ts);
    if (l->oom || l->error != nullptr) {
        return;
    }
    ir_inst_t jin = {
        .op = IR_JOIN,
        .tok_op = TOK_EOF,
        .type = raw_ty,
        .aux_type = handle_ty,
        .unop = {.operand = handle},
    };
    ir_val_t raw = lw_emit_inst(l, jin, raw_ty != TYPE_UNIT);

    if (ts->err == TYPE_NEVER) {
        if (is_bound && ts->ok != TYPE_UNIT) {
            symbol_id_t sym_id = check_symbol_of(l->check, l->inst->id, id);
            lw_store_symbol(l, sym_id, raw);
        }
        return;
    }
    if (ts->ok == TYPE_NEVER) {
        if (is_bound && !unwraps) {
            symbol_id_t sym_id = check_symbol_of(l->check, l->inst->id, id);
            lw_store_symbol(l, sym_id, raw);
        } else {
            lower_effect_err_exit(l, raw, ts->err);
        }
        return;
    }
    /* Both ok and err exist: `raw` has type `result(Ok, Err)`. */
    if (is_bound && !unwraps) {
        symbol_id_t sym_id = check_symbol_of(l->check, l->inst->id, id);
        lw_store_symbol(l, sym_id, raw);
        return;
    }

    /* Unbound `- h` or auto-unwrapped `- r = h` inside `&`: branch on ok vs err. */
    ir_slot_id_t res_slot = lw_alloc_temp_slot(l, raw_ty);
    lw_emit_store_slot(l, res_slot, raw);
    ir_val_t r0 = lw_emit_load_slot(l, res_slot, raw_ty);
    ir_val_t tag = lw_emit_inst(l, (ir_inst_t){
        .op = IR_UNION_TAG, .tok_op = TOK_EOF, .type = TYPE_UI8,
        .aux_type = raw_ty, .unop = {.operand = r0},
    }, true);
    ir_val_t zero = lw_emit_inst(l, (ir_inst_t){
        .op = IR_CONST_INT, .tok_op = TOK_EOF, .type = TYPE_UI8,
        .aux_type = TYPE_NONE, .ival = 0,
    }, true);
    ir_val_t is_ok = lw_emit_binop(l, TOK_EQ_EQ, TYPE_UI8, TYPE_BOOL, tag, zero);

    ir_block_id_t ok_bb = lw_new_block(l, "join.ok");
    ir_block_id_t err_bb = lw_new_block(l, "join.err");
    lw_emit_cond_br(l, is_ok, ok_bb, err_bb);

    l->cur_bb = err_bb;
    ir_val_t err_val = IR_VAL_NONE;
    if (ts->err == TYPE_UNIT) {
        err_val = lw_emit_inst(l, (ir_inst_t){
            .op = IR_CONST_UNIT, .tok_op = TOK_EOF, .type = TYPE_UNIT,
            .aux_type = TYPE_NONE,
        }, true);
    } else {
        ir_val_t r_err = lw_emit_load_slot(l, res_slot, raw_ty);
        err_val = lw_emit_inst(l, (ir_inst_t){
            .op = IR_UNION_UNWRAP, .tok_op = TOK_EOF, .type = ts->err,
            .aux_type = raw_ty, .union_op = {.operand = r_err, .variant_idx = 1},
        }, true);
    }
    lower_effect_err_exit(l, err_val, ts->err);

    l->cur_bb = ok_bb;
    if (is_bound && ts->ok != TYPE_UNIT) {
        ir_val_t r_ok = lw_emit_load_slot(l, res_slot, raw_ty);
        ir_val_t ok_val = lw_emit_inst(l, (ir_inst_t){
            .op = IR_UNION_UNWRAP, .tok_op = TOK_EOF, .type = ts->ok,
            .aux_type = raw_ty, .union_op = {.operand = r_ok, .variant_idx = 0},
        }, true);
        symbol_id_t sym_id = check_symbol_of(l->check, l->inst->id, id);
        lw_store_symbol(l, sym_id, ok_val);
    }
}

static void lower_join(lower_t *l, node_id_t id, const ast_node_t *node) {
    const ast_node_t *body = ast_get(l->check->ast, node->b);
    if (body != nullptr && body->kind == AST_BLOCK) {
        lower_join_block(l, id, node);
    } else {
        lower_join_handle(l, id, node);
    }
}

/*
 * Unwinds scopes and any intervening `- { ... }` join frames on `<` or `>`.
 * If any exited join frame observes a failed owned task, that failure takes
 * precedence over the loop jump and routes to the join block's error handler.
 */
static void lower_break_or_continue(lower_t *l, node_id_t id, bool is_break) {
    if (l->loops.len == 0) {
        lw_fail(l, "%s outside loop at node #%" PRIu32, is_break ? "break" : "continue", id);
        return;
    }
    loop_ctx_t *loop = &l->loops.items[l->loops.len - 1];
    if (is_break) {
        loop->has_break = true;
    }
    ir_block_id_t target_bb = is_break ? loop->break_bb : loop->continue_bb;
    uint32_t loop_scope_depth = loop->scope_depth;
    uint32_t loop_eff_depth = loop->effect_depth;

    uint32_t cur_depth = (uint32_t)l->scope_stack.len;
    size_t saved_scopes = l->scope_stack.len;
    size_t saved_eff_len = l->effects.len;
    for (size_t ei = saved_eff_len; ei > loop_eff_depth; ei--) {
        effect_lower_ctx_t eff = l->effects.items[ei - 1];
        if (!eff.is_join) {
            continue;
        }
        lw_emit_unwind_scope_range(l, cur_depth, eff.scope_depth);
        cur_depth = eff.scope_depth;
        ir_val_t jf = emit_join_frame_exit(l, eff.frame_id, eff.owned_err_ty, false);
        if (eff.owned_err_ty != TYPE_NEVER) {
            type_id_t jf_ty = type_find_result(l->mod->types, TYPE_UNIT, eff.owned_err_ty);
            l->scope_stack.len = cur_depth;
            ir_slot_id_t jf_slot = lw_alloc_temp_slot(l, jf_ty);
            l->scope_stack.len = saved_scopes;
            lw_emit_store_slot(l, jf_slot, jf);
            ir_val_t j0 = lw_emit_load_slot(l, jf_slot, jf_ty);
            ir_val_t tag = lw_emit_inst(l, (ir_inst_t){
                .op = IR_UNION_TAG, .tok_op = TOK_EOF, .type = TYPE_UI8,
                .aux_type = jf_ty, .unop = {.operand = j0},
            }, true);
            ir_val_t zero = lw_emit_inst(l, (ir_inst_t){
                .op = IR_CONST_INT, .tok_op = TOK_EOF, .type = TYPE_UI8,
                .aux_type = TYPE_NONE, .ival = 0,
            }, true);
            ir_val_t is_ok = lw_emit_binop(l, TOK_EQ_EQ, TYPE_UI8, TYPE_BOOL, tag, zero);

            ir_block_id_t ok_bb = lw_new_block(l, "join.jump_ok");
            ir_block_id_t err_bb = lw_new_block(l, "join.jump_err");
            lw_emit_cond_br(l, is_ok, ok_bb, err_bb);

            l->cur_bb = err_bb;
            ir_val_t err_val = IR_VAL_NONE;
            if (eff.owned_err_ty == TYPE_UNIT) {
                err_val = lw_emit_inst(l, (ir_inst_t){
                    .op = IR_CONST_UNIT, .tok_op = TOK_EOF, .type = TYPE_UNIT,
                    .aux_type = TYPE_NONE,
                }, true);
            } else {
                ir_val_t j1 = lw_emit_load_slot(l, jf_slot, jf_ty);
                err_val = lw_emit_inst(l, (ir_inst_t){
                    .op = IR_UNION_UNWRAP, .tok_op = TOK_EOF, .type = eff.owned_err_ty,
                    .aux_type = jf_ty, .union_op = {.operand = j1, .variant_idx = 1},
                }, true);
            }
            if (eff.bound) {
                if (eff.bound_ty != TYPE_UNIT) {
                    ir_val_t stored = lw_wrap_effect_value(l, &eff, err_val, eff.owned_err_ty, true);
                    lw_emit_store_slot(l, eff.bound_slot, stored);
                }
                lw_emit_br(l, eff.end_bb);
                l->effects.items[ei - 1].end_reachable = true;
            } else {
                /* Shrink `l->effects` and `l->scope_stack` temporarily to reflect already-exited frames. */
                l->effects.len = ei - 1;
                l->scope_stack.len = cur_depth;
                lower_effect_err_exit(l, err_val, eff.owned_err_ty);
                l->scope_stack.len = saved_scopes;
                l->effects.len = saved_eff_len;
            }

            l->cur_bb = ok_bb;
        }
    }
    lw_emit_unwind_scope_range(l, cur_depth, loop_scope_depth);
    lw_emit_br(l, target_bb);
}

void lw_lower_stmts(lower_t *l, node_id_t container_id) {
    const ast_t *ast = l->check->ast;
    node_list_t stmts = ast_kids(ast, container_id);
    uint32_t i = 0;
    while (i < stmts.len && !l->oom && l->error == nullptr) {
        node_id_t id = stmts.items[i];
        if ((l->check->names.flags[id] & RESOLVE_F_UNREACHABLE) != 0) {
            break;
        }
        if (lw_cur_terminated(l)) {
            break;
        }
        const ast_node_t *node = ast_get(ast, id);
        if (node == nullptr) {
            i++;
            continue;
        }
        l->node = id;
        switch (node->kind) {
        case AST_IMPORT:
        case AST_EXPORT:
        case AST_PERCENT_SHAPE:
        case AST_AT_SHAPE:
            i++;
            break;
        case AST_DOLLAR_BIND:
        case AST_TILDE_BIND:
        case AST_HASH_BIND: {
            node_list_t items = ast_kids(ast, id);
            for (uint32_t j = 0; j < items.len && !l->oom && l->error == nullptr; j++) {
                lower_bind_item(l, items.items[j]);
            }
            i++;
            break;
        }
        case AST_ASSIGN: {
            const ast_node_t *target = ast_get(ast, node->a);
            if (target != nullptr && target->kind == AST_INDEX) {
                lw_lower_index_assign(l, node);
                i++;
                break;
            }
            if (target != nullptr && (target->kind == AST_FIELD || target->kind == AST_RECEIVER)) {
                lw_lower_field_assign(l, node);
                i++;
                break;
            }
            type_id_t val_ty = TYPE_NONE;
            ir_val_t val = lw_lower_effect_rhs(l, node->b, &val_ty, true);
            if (l->oom || l->error != nullptr) {
                return;
            }
            symbol_id_t sym_id = check_symbol_of(l->check, l->inst->id, node->a);
            if (sym_id != SYMBOL_NONE && sym_id < l->check->names.symbols.len) {
                const symbol_t *sym = &l->check->names.symbols.items[sym_id];
                if (sym->fn == l->inst->key.fn.node && sym->slot.index < l->inst->nslots) {
                    val = lw_maybe_wrap_sum(l, val, val_ty, l->inst->slot_types[sym->slot.index]);
                }
            }
            lw_store_symbol(l, sym_id, val);
            i++;
            break;
        }
        case AST_IF:
            i = lw_lower_if_chain(l, stmts, i);
            break;
        case AST_LOOP:
            lw_lower_loop(l, node);
            i++;
            break;
        case AST_MATCH:
            lw_lower_match(l, id, node);
            i++;
            break;
        case AST_EFFECT:
            lower_effect(l, id, node);
            i++;
            break;
        case AST_SPAWN:
            lower_spawn(l, id, node);
            i++;
            break;
        case AST_JOIN:
            lower_join(l, id, node);
            i++;
            break;
        case AST_RETURN:
            lower_return(l, node);
            i++;
            break;
        case AST_ERR_RETURN:
            lower_err_return(l, node);
            i++;
            break;
        case AST_BREAK:
            lower_break_or_continue(l, id, true);
            i++;
            break;
        case AST_CONTINUE:
            lower_break_or_continue(l, id, false);
            i++;
            break;
        case AST_EXPR_STMT:
            (void)lw_lower_effect_rhs(l, node->a, nullptr, false);
            i++;
            break;
        default:
            lw_fail(l, "unsupported statement %s (#%" PRIu32 ")", ast_kind_name(node->kind), id);
            return;
        }
    }
}

/* Enters `block_id`'s lexical scope (if recorded), lowers its statements, and exits it. */
void lw_lower_block(lower_t *l, node_id_t block_id) {
    const ast_node_t *block = ast_get(l->check->ast, block_id);
    if (block == nullptr || block->kind != AST_BLOCK) {
        return;
    }
    uint32_t scope_id = block_id < l->check->ast->nodes.len
                            ? l->check->names.scope_of[block_id]
                            : UINT32_MAX;
    bool pushed = false;
    if (scope_id != UINT32_MAX) {
        if (!array_push(l->arena, &l->scope_stack, scope_id)) {
            l->oom = true;
            return;
        }
        lw_emit_scope_enter(l, scope_id);
        pushed = true;
    }

    lw_lower_stmts(l, block_id);

    if (pushed) {
        if (!lw_cur_terminated(l)) {
            lw_emit_scope_exit(l, scope_id);
        }
        l->scope_stack.len--;
    }
}

/* Compacts reachable blocks into dense ids and flattens instructions into `fn->insts`. */
