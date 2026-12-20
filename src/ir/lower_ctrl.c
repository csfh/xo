/*
 * ir/lower_ctrl.c - Control-flow lowering (if/else, for-in, loops, match).
 */

#include "ir/lower_internal.h"

uint32_t lw_lower_if_chain(lower_t *l, node_list_t stmts, uint32_t start) {
    const ast_t *ast = l->check->ast;
    uint32_t end = start + 1;
    while (end < stmts.len) {
        if ((l->check->names.flags[stmts.items[end]] & RESOLVE_F_UNREACHABLE) != 0) {
            break;
        }
        const ast_node_t *next = ast_get(ast, stmts.items[end]);
        if (next == nullptr || next->kind != AST_ELSE) {
            break;
        }
        end++;
    }

    ir_block_id_t merge_bb = lw_new_block(l, "if.end");
    bool merge_reachable = false;
    bool fell_through = true;

    for (uint32_t i = start; i < end && !l->oom && l->error == nullptr; i++) {
        const ast_node_t *branch = ast_get(ast, stmts.items[i]);
        if (branch->a != NODE_NONE) {
            ir_val_t cond = lw_lower_expr(l, branch->a);
            if (l->oom || l->error != nullptr) {
                return end;
            }
            ir_block_id_t then_bb = lw_new_block(l, "if.then");
            ir_block_id_t next_bb = lw_new_block(l, "if.next");
            lw_emit_cond_br(l, cond, then_bb, next_bb);

            l->cur_bb = then_bb;
            lw_lower_block(l, branch->b);
            if (!lw_cur_terminated(l)) {
                lw_emit_br(l, merge_bb);
                merge_reachable = true;
            }
            l->cur_bb = next_bb;
        } else {
            lw_lower_block(l, branch->b);
            if (!lw_cur_terminated(l)) {
                lw_emit_br(l, merge_bb);
                merge_reachable = true;
            }
            fell_through = false;
            break;
        }
    }

    if (fell_through && !lw_cur_terminated(l)) {
        lw_emit_br(l, merge_bb);
        merge_reachable = true;
    }

    if (merge_reachable) {
        l->cur_bb = merge_bb;
    }
    return end;
}


/*
 * Lowers a for-in loop (`* x: a..b { ... }` or `* x: xs { ... }`).
 *
 * Range loops guard against overflow at the integer maximum by checking
 * `cur <= end` on entry and `cur < end` in the latch BEFORE incrementing `cur`.
 * Descending ranges (`5..1`) run zero iterations. List loops read `list.len`
 * on every header check so appends during the loop are visible.
 */
void lw_lower_for_in(lower_t *l, const ast_node_t *node) {
    const ast_t *ast = l->check->ast;
    const ast_node_t *iter = ast_get(ast, node->b);
    symbol_id_t vsym = l->check->names.symbol_of[node->a];
    if (vsym == SYMBOL_NONE) {
        lw_fail(l, "missing symbol for for-in variable #%" PRIu32, node->a);
        return;
    }
    const symbol_t *sym = &l->check->names.symbols.items[vsym];
    type_id_t elem_ty = l->inst->slot_types[sym->slot.index];
    uint32_t body_scope = node->c < ast->nodes.len ? l->check->names.scope_of[node->c] : UINT32_MAX;
    uint32_t outer_depth = (uint32_t)l->scope_stack.len;

    if (iter != nullptr && iter->kind == AST_BINARY && iter->op == TOK_DOT_DOT) {
        ir_val_t start_v = lw_lower_expr(l, iter->a);
        ir_val_t end_v = lw_lower_expr(l, iter->b);
        if (l->oom || l->error != nullptr) {
            return;
        }
        ir_slot_id_t cur_slot = lw_alloc_temp_slot(l, elem_ty);
        ir_slot_id_t end_slot = lw_alloc_temp_slot(l, elem_ty);
        lw_emit_store_slot(l, cur_slot, start_v);
        lw_emit_store_slot(l, end_slot, end_v);

        ir_block_id_t body_bb = lw_new_block(l, "for.body");
        ir_block_id_t latch_bb = lw_new_block(l, "for.latch");
        ir_block_id_t inc_bb = lw_new_block(l, "for.inc");
        ir_block_id_t exit_bb = lw_new_block(l, "for.end");

        ir_val_t c0 = lw_emit_load_slot(l, cur_slot, elem_ty);
        ir_val_t e0 = lw_emit_load_slot(l, end_slot, elem_ty);
        ir_val_t enter_ok = lw_emit_binop(l, TOK_LT_EQ, elem_ty, TYPE_BOOL, c0, e0);
        lw_emit_cond_br(l, enter_ok, body_bb, exit_bb);

        loop_ctx_t ctx = {
            .continue_bb = latch_bb,
            .break_bb = exit_bb,
            .scope_depth = outer_depth,
            .has_break = true,
        };
        if (!array_push(l->arena, &l->loops, ctx)) {
            l->oom = true;
            return;
        }

        l->cur_bb = body_bb;
        bool pushed = false;
        if (body_scope != UINT32_MAX) {
            if (!array_push(l->arena, &l->scope_stack, body_scope)) {
                l->oom = true;
                return;
            }
            lw_emit_scope_enter(l, body_scope);
            pushed = true;
        }
        ir_val_t cur_val = lw_emit_load_slot(l, cur_slot, elem_ty);
        lw_emit_store_slot(l, sym->slot.index, cur_val);
        lw_lower_stmts(l, node->c);
        if (pushed) {
            if (!lw_cur_terminated(l)) {
                lw_emit_scope_exit(l, body_scope);
            }
            l->scope_stack.len--;
        }
        if (!lw_cur_terminated(l)) {
            lw_emit_br(l, latch_bb);
        }
        l->loops.len--;

        l->cur_bb = latch_bb;
        ir_val_t cl = lw_emit_load_slot(l, cur_slot, elem_ty);
        ir_val_t el = lw_emit_load_slot(l, end_slot, elem_ty);
        ir_val_t more = lw_emit_binop(l, TOK_LT, elem_ty, TYPE_BOOL, cl, el);
        lw_emit_cond_br(l, more, inc_bb, exit_bb);

        l->cur_bb = inc_bb;
        ir_val_t ci = lw_emit_load_slot(l, cur_slot, elem_ty);
        ir_inst_t one_in = {.op = IR_CONST_INT, .tok_op = TOK_EOF, .type = elem_ty,
                            .aux_type = TYPE_NONE, .ival = 1};
        ir_val_t one = lw_emit_inst(l, one_in, true);
        ir_val_t next = lw_emit_binop(l, TOK_PLUS, elem_ty, elem_ty, ci, one);
        lw_emit_store_slot(l, cur_slot, next);
        lw_emit_br(l, body_bb);

        l->cur_bb = exit_bb;
        return;
    }

    /* List iterable `[T]`. */
    type_id_t list_ty = check_type_of(l->check, l->inst->id, node->b);
    ir_val_t list_val = lw_lower_expr(l, node->b);
    if (l->oom || l->error != nullptr) {
        return;
    }
    ir_slot_id_t list_slot = lw_alloc_temp_slot(l, list_ty);
    ir_slot_id_t idx_slot = lw_alloc_temp_slot(l, TYPE_I64);
    lw_emit_store_slot(l, list_slot, list_val);
    ir_inst_t zero_in = {.op = IR_CONST_INT, .tok_op = TOK_EOF, .type = TYPE_I64,
                         .aux_type = TYPE_NONE, .ival = 0};
    lw_emit_store_slot(l, idx_slot, lw_emit_inst(l, zero_in, true));

    ir_block_id_t cond_bb = lw_new_block(l, "for.cond");
    ir_block_id_t body_bb = lw_new_block(l, "for.body");
    ir_block_id_t latch_bb = lw_new_block(l, "for.latch");
    ir_block_id_t exit_bb = lw_new_block(l, "for.end");

    lw_emit_br(l, cond_bb);
    l->cur_bb = cond_bb;
    ir_val_t lv = lw_emit_load_slot(l, list_slot, list_ty);
    ir_inst_t len_in = {.op = IR_LIST_LEN, .tok_op = TOK_EOF, .type = TYPE_I64,
                        .aux_type = list_ty, .unop = {.operand = lv}};
    ir_val_t len_v = lw_emit_inst(l, len_in, true);
    ir_val_t iv = lw_emit_load_slot(l, idx_slot, TYPE_I64);
    ir_val_t ok = lw_emit_binop(l, TOK_LT, TYPE_I64, TYPE_BOOL, iv, len_v);
    lw_emit_cond_br(l, ok, body_bb, exit_bb);

    loop_ctx_t ctx = {
        .continue_bb = latch_bb,
        .break_bb = exit_bb,
        .scope_depth = outer_depth,
        .has_break = true,
    };
    if (!array_push(l->arena, &l->loops, ctx)) {
        l->oom = true;
        return;
    }

    l->cur_bb = body_bb;
    bool pushed = false;
    if (body_scope != UINT32_MAX) {
        if (!array_push(l->arena, &l->scope_stack, body_scope)) {
            l->oom = true;
            return;
        }
        lw_emit_scope_enter(l, body_scope);
        pushed = true;
    }
    ir_val_t blv = lw_emit_load_slot(l, list_slot, list_ty);
    ir_val_t biv = lw_emit_load_slot(l, idx_slot, TYPE_I64);
    ir_inst_t get_in = {.op = IR_LIST_GET, .tok_op = TOK_EOF, .type = elem_ty,
                        .aux_type = TYPE_I64, .binop = {.lhs = blv, .rhs = biv}};
    lw_emit_store_slot(l, sym->slot.index, lw_emit_inst(l, get_in, true));
    lw_lower_stmts(l, node->c);
    if (pushed) {
        if (!lw_cur_terminated(l)) {
            lw_emit_scope_exit(l, body_scope);
        }
        l->scope_stack.len--;
    }
    if (!lw_cur_terminated(l)) {
        lw_emit_br(l, latch_bb);
    }
    l->loops.len--;

    l->cur_bb = latch_bb;
    ir_val_t li = lw_emit_load_slot(l, idx_slot, TYPE_I64);
    ir_inst_t one_in = {.op = IR_CONST_INT, .tok_op = TOK_EOF, .type = TYPE_I64,
                        .aux_type = TYPE_NONE, .ival = 1};
    ir_val_t one = lw_emit_inst(l, one_in, true);
    ir_val_t next = lw_emit_binop(l, TOK_PLUS, TYPE_I64, TYPE_I64, li, one);
    lw_emit_store_slot(l, idx_slot, next);
    lw_emit_br(l, cond_bb);

    l->cur_bb = exit_bb;
}

/* Lowers a `*` loop (infinite, conditional, or for-in). */
void lw_lower_loop(lower_t *l, const ast_node_t *node) {
    if (node->a != NODE_NONE) {
        lw_lower_for_in(l, node);
        return;
    }
    bool has_cond = node->b != NODE_NONE;
    ir_block_id_t cond_bb = has_cond ? lw_new_block(l, "loop.cond") : 0;
    ir_block_id_t body_bb = lw_new_block(l, "loop.body");
    ir_block_id_t exit_bb = lw_new_block(l, "loop.end");

    if (has_cond) {
        lw_emit_br(l, cond_bb);
        l->cur_bb = cond_bb;
        ir_val_t cond = lw_lower_expr(l, node->b);
        if (l->oom || l->error != nullptr) {
            return;
        }
        lw_emit_cond_br(l, cond, body_bb, exit_bb);
    } else {
        lw_emit_br(l, body_bb);
    }

    loop_ctx_t ctx = {
        .continue_bb = has_cond ? cond_bb : body_bb,
        .break_bb = exit_bb,
        .scope_depth = (uint32_t)l->scope_stack.len,
        .has_break = has_cond,
    };
    if (!array_push(l->arena, &l->loops, ctx)) {
        l->oom = true;
        return;
    }

    l->cur_bb = body_bb;
    lw_lower_block(l, node->c);
    if (!lw_cur_terminated(l)) {
        lw_emit_br(l, ctx.continue_bb);
    }

    bool exit_reachable = l->loops.items[l->loops.len - 1].has_break;
    l->loops.len--;

    if (exit_reachable) {
        l->cur_bb = exit_bb;
    }
}

/* Lowers a `|` match statement. First matching arm wins; `:` is default. */
void lw_lower_match(lower_t *l, node_id_t id, const ast_node_t *node) {
    const ast_t *ast = l->check->ast;
    type_id_t subj_ty = check_type_of(l->check, l->inst->id, node->a);
    ir_val_t subj = lw_lower_expr(l, node->a);
    if (l->oom || l->error != nullptr) {
        return;
    }

    /* Store the scrutinee in a temp slot so every arm block reloads it locally
     * (xo IR values are block-local and may not cross CFG edges). */
    ir_slot_id_t subj_slot = lw_alloc_temp_slot(l, subj_ty);
    lw_emit_store_slot(l, subj_slot, subj);

    node_list_t arms = ast_kids(ast, id);
    ir_block_id_t merge_bb = lw_new_block(l, "match.end");
    bool merge_reachable = false;
    bool saw_default = false;
    bool saw_true = false;
    bool saw_false = false;

    for (uint32_t i = 0; i < arms.len && !l->oom && l->error == nullptr; i++) {
        node_id_t arm_id = arms.items[i];
        if ((l->check->names.flags[arm_id] & RESOLVE_F_UNREACHABLE) != 0) {
            break;
        }
        const ast_node_t *arm = ast_get(ast, arm_id);
        if (arm == nullptr) {
            continue;
        }

        if (arm->kind == AST_ARM_COLON ||
            (arm->kind == AST_ARM_PIPE && saw_false) ||
            (arm->kind == AST_ARM_FALSE && saw_true)) {
            lw_lower_block(l, arm->a);
            if (!lw_cur_terminated(l)) {
                lw_emit_br(l, merge_bb);
                merge_reachable = true;
            }
            saw_default = true;
            break;
        }

        ir_block_id_t arm_bb = lw_new_block(l, "match.arm");
        ir_block_id_t next_bb = lw_new_block(l, "match.next");

        if (arm->kind == AST_ARM_PIPE || arm->kind == AST_ARM_FALSE) {
            bool want_true = arm->kind == AST_ARM_PIPE;
            if (want_true) {
                saw_true = true;
            } else {
                saw_false = true;
            }
            ir_val_t s = lw_emit_load_slot(l, subj_slot, subj_ty);
            ir_val_t cond = want_true ? s : lw_emit_unop(l, TOK_BANG, TYPE_BOOL, s);
            lw_emit_cond_br(l, cond, arm_bb, next_bb);
        } else if (arm->kind == AST_ARM_COND) {
            node_list_t conds = ast_kids(ast, arm_id);
            for (uint32_t j = 0; j < conds.len; j++) {
                ir_val_t s = lw_emit_load_slot(l, subj_slot, subj_ty);
                ir_val_t cv = lw_lower_expr(l, conds.items[j]);
                if (l->oom || l->error != nullptr) {
                    return;
                }
                ir_val_t eq = lw_emit_binop(l, TOK_EQ_EQ, subj_ty, TYPE_BOOL, s, cv);
                if (j + 1 < conds.len) {
                    ir_block_id_t try_next = lw_new_block(l, "match.or");
                    lw_emit_cond_br(l, eq, arm_bb, try_next);
                    l->cur_bb = try_next;
                } else {
                    lw_emit_cond_br(l, eq, arm_bb, next_bb);
                }
            }
        } else {
            lw_fail(l, "unsupported match arm %s (#%" PRIu32 ")", ast_kind_name(arm->kind), arm_id);
            return;
        }

        l->cur_bb = arm_bb;
        lw_lower_block(l, arm->a);
        if (!lw_cur_terminated(l)) {
            lw_emit_br(l, merge_bb);
            merge_reachable = true;
        }
        l->cur_bb = next_bb;
    }

    if (!saw_default && !lw_cur_terminated(l)) {
        lw_emit_br(l, merge_bb);
        merge_reachable = true;
    }

    if (merge_reachable) {
        l->cur_bb = merge_bb;
    }
}

/* Lowers one `AST_BIND_ITEM` of a `$`, `~`, or `#` statement. */
