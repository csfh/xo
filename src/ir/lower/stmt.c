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
    const ast_node_t *init = ast_get(l->check->ast, item->b);
    if (init == nullptr) {
        lw_fail(l, "bind item #%" PRIu32 " has no initializer", item_id);
        return;
    }
    /*
     * A `$ f = (...) { ... }` literal binds no runtime value, EXCEPT that any
     * mutable outer binding (`~` or param) it captures must be snapshotted at
     * this declaration statement so later outer mutations do not affect it.
     */
    if (init->kind == AST_FUNCTION) {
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
    symbol_id_t sym_id = check_symbol_of(l->check, l->inst->id, item_id);
    if (sym_id != SYMBOL_NONE && sym_id < l->check->names.symbols.len) {
        const symbol_t *sym = &l->check->names.symbols.items[sym_id];
        if (sym->fn == l->inst->key.fn.node && sym->slot.index < l->inst->nslots) {
            val = lw_maybe_wrap_sum(l, val, val_ty, l->inst->slot_types[sym->slot.index]);
        }
    }
    lw_store_symbol(l, sym_id, val);
}

/* True when `expr_id` will auto-unwrap a `result(Ok, Err)` call in an effect block. */
static bool will_unwrap_call(const lower_t *l, node_id_t expr_id) {
    if (l->effects.len == 0) {
        return false;
    }
    const ast_node_t *expr = ast_get(lw_cur_ast(l), expr_id);
    if (expr == nullptr || expr->kind != AST_CALL) {
        return false;
    }
    return type_is_result(&l->check->types, lw_cur_type_of(l, expr_id));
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
        t->kind == TYPE_KIND_FN_PENDING) {
        return false;
    }
    if (t->kind == TYPE_KIND_LIST) {
        return is_printable_type(types, t->elem_type);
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

/* Reports an unhandled top-level error payload to stderr, unwinds scopes, and exits 1. */
static void lower_main_err_exit(lower_t *l, ir_val_t val, type_id_t val_ty) {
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
    lw_emit_unwind_scopes(l, 0);
    lw_set_term(l, (ir_term_t){.kind = IR_TERM_RET, .cond = IR_VAL_NONE,
                               .ret_val = IR_VAL_NONE, .err_exit = true});
}

/* Wraps an effect exit value into its bound result or plain/union target type. */
static ir_val_t lw_wrap_effect_value(lower_t *l, const effect_lower_ctx_t *eff,
                                     ir_val_t val, type_id_t val_ty, bool is_err) {
    if (!eff->wraps_result) {
        return lw_maybe_wrap_sum(l, val, val_ty, eff->bound_ty);
    }
    const result_sig_t *rs = type_result_sig(&l->check->types, eff->bound_ty);
    if (rs == nullptr) {
        lw_fail(l, "bound effect block expected result type %" PRIu32, eff->bound_ty);
        return IR_VAL_NONE;
    }
    type_id_t arm_ty = is_err ? rs->err : rs->ok;
    ir_val_t payload = val;
    if (arm_ty == TYPE_UNIT) {
        ir_inst_t u = {.op = IR_CONST_UNIT, .tok_op = TOK_EOF, .type = TYPE_UNIT,
                       .aux_type = TYPE_NONE};
        payload = lw_emit_inst(l, u, true);
    } else {
        payload = lw_maybe_wrap_sum(l, val, val_ty, arm_ty);
    }
    return lw_emit_union_wrap(l, payload, arm_ty, eff->bound_ty, is_err ? 1 : 0);
}

/* Emits the failure exit from inside an `&` effect block. */
static void lower_effect_err_exit(lower_t *l, ir_val_t err_val, type_id_t err_ty) {
    for (size_t i = l->effects.len; i > 0; i--) {
        effect_lower_ctx_t *eff = &l->effects.items[i - 1];
        if (!eff->bound) {
            continue;
        }
        if (eff->bound_ty != TYPE_UNIT) {
            ir_val_t stored = lw_wrap_effect_value(l, eff, err_val, err_ty, true);
            lw_emit_store_slot(l, eff->bound_slot, stored);
        }
        lw_emit_unwind_scopes(l, eff->scope_depth);
        lw_emit_br(l, eff->end_bb);
        eff->end_reachable = true;
        return;
    }
    if (l->is_main) {
        lower_main_err_exit(l, err_val, err_ty);
        return;
    }
    type_id_t ret_ty = l->inst->return_type;
    const result_sig_t *rs = type_result_sig(&l->check->types, ret_ty);
    if (rs == nullptr) {
        lw_fail(l, "error propagation in non-result function instance %" PRIu32, l->inst->id);
        return;
    }
    ir_val_t val = lw_maybe_wrap_sum(l, err_val, err_ty, rs->err);
    val = lw_lower_postconditions(l, val, rs->err, true);
    ir_val_t wrapped = lw_emit_union_wrap(l, val, rs->err, ret_ty, 1);
    lw_emit_unwind_scopes(l, 0);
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
    if (!l->is_main && l->inst->has_err_return && type_is_result(&l->check->types, ret_ty)) {
        const result_sig_t *rs = type_result_sig(&l->check->types, ret_ty);
        ir_val_t payload = IR_VAL_NONE;
        type_id_t pty = rs->ok;
        if (node->a == NODE_NONE || rs->ok == TYPE_UNIT) {
            if (node->a != NODE_NONE) {
                (void)lw_lower_expr(l, node->a);
            }
            ir_inst_t u = {.op = IR_CONST_UNIT, .tok_op = TOK_EOF, .type = TYPE_UNIT,
                           .aux_type = TYPE_NONE};
            payload = lw_emit_inst(l, u, true);
            pty = TYPE_UNIT;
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
    effect_lower_ctx_t ctx = {
        .bound = is_bound,
        .wraps_result = wraps_result,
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
        case AST_RETURN:
            lower_return(l, node);
            i++;
            break;
        case AST_ERR_RETURN:
            lower_err_return(l, node);
            i++;
            break;
        case AST_BREAK: {
            if (l->loops.len == 0) {
                lw_fail(l, "break outside loop at node #%" PRIu32, id);
                return;
            }
            loop_ctx_t *loop = &l->loops.items[l->loops.len - 1];
            loop->has_break = true;
            lw_emit_unwind_scopes(l, loop->scope_depth);
            lw_emit_br(l, loop->break_bb);
            i++;
            break;
        }
        case AST_CONTINUE: {
            if (l->loops.len == 0) {
                lw_fail(l, "continue outside loop at node #%" PRIu32, id);
                return;
            }
            loop_ctx_t *loop = &l->loops.items[l->loops.len - 1];
            lw_emit_unwind_scopes(l, loop->scope_depth);
            lw_emit_br(l, loop->continue_bb);
            i++;
            break;
        }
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
