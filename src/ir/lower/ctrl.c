/*
 * ir/lower/ctrl.c - Control-flow lowering (if/else, for-in, loops, match).
 */

#include "ir/lower/internal.h"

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


void lw_lower_tuple_pat_store(lower_t *l, node_id_t pat_id, ir_val_t val, type_id_t val_ty) {
    const ast_node_t *pat = ast_get(l->check->ast, pat_id);
    if (pat == nullptr || pat->kind != AST_TUPLE_PAT) {
        return;
    }
    const tuple_sig_t *ts = type_tuple_sig(&l->check->types, val_ty);
    if (ts == nullptr) {
        lw_fail(l, "tuple destructuring on non-tuple type %" PRIu32, val_ty);
        return;
    }
    node_list_t elems = ast_kids(l->check->ast, pat_id);
    for (uint32_t i = 0; i < elems.len && i < ts->nelems; i++) {
        const ast_node_t *el = ast_get(l->check->ast, elems.items[i]);
        if (el == nullptr || el->kind == AST_FALSE) {
            continue;
        }
        type_id_t et = ts->elems[i];
        ir_inst_t get_in = {
            .op = IR_TUPLE_GET,
            .tok_op = TOK_EOF,
            .type = et,
            .aux_type = val_ty,
            .field_get = {.base = val, .shape = SHAPE_NONE, .field_index = i},
        };
        ir_val_t ev = lw_emit_inst(l, get_in, true);
        if (el->kind == AST_TUPLE_PAT) {
            lw_lower_tuple_pat_store(l, elems.items[i], ev, et);
        } else if (el->kind == AST_IDENT) {
            symbol_id_t s = l->check->names.symbol_of[elems.items[i]];
            if (s != SYMBOL_NONE && s < l->check->names.symbols.len) {
                const symbol_t *sym = &l->check->names.symbols.items[s];
                if (sym->fn == l->inst->key.fn.node && sym->slot.index < l->inst->nslots) {
                    type_id_t st = l->inst->slot_types[sym->slot.index];
                    ev = lw_maybe_wrap_sum(l, ev, et, st);
                }
            }
            lw_store_symbol(l, s, ev);
        }
    }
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
    const ast_node_t *pat_node = ast_get(ast, node->a);
    bool is_pat = pat_node != nullptr && pat_node->kind == AST_TUPLE_PAT;
    const symbol_t *sym = nullptr;
    type_id_t elem_ty = TYPE_NONE;
    if (is_pat) {
        elem_ty = check_type_of(l->check, l->inst->id, node->a);
    } else {
        symbol_id_t vsym = l->check->names.symbol_of[node->a];
        if (vsym == SYMBOL_NONE) {
            lw_fail(l, "missing symbol for for-in variable #%" PRIu32, node->a);
            return;
        }
        sym = &l->check->names.symbols.items[vsym];
        elem_ty = l->inst->slot_types[sym->slot.index];
    }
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
        ir_clause_list_t inv = lw_loop_invariants(l, l->node);
        lw_check_clauses(l, &inv);

        ir_block_id_t body_bb = lw_new_block(l, "for.body");
        ir_block_id_t latch_bb = lw_new_block(l, "for.latch");
        ir_block_id_t inc_bb = lw_new_block(l, "for.inc");
        ir_block_id_t exit_bb = lw_new_block(l, "for.end");
        lw_add_loop(l, (ir_loop_t){.header = body_bb, .invariants = inv, .counter = cur_slot,
                                   .end = end_slot});

        ir_val_t c0 = lw_emit_load_slot(l, cur_slot, elem_ty);
        ir_val_t e0 = lw_emit_load_slot(l, end_slot, elem_ty);
        ir_val_t enter_ok = lw_emit_binop(l, TOK_LT_EQ, elem_ty, TYPE_BOOL, c0, e0);
        lw_emit_cond_br(l, enter_ok, body_bb, exit_bb);

        loop_ctx_t ctx = {
            .continue_bb = latch_bb,
            .break_bb = exit_bb,
            .scope_depth = outer_depth,
            .effect_depth = (uint32_t)l->effects.len,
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
        lw_check_clauses(l, &inv);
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

    /* List `[T]`, `str`, or `bytes` iterable. */
    type_id_t list_ty = check_type_of(l->check, l->inst->id, node->b);
    bool is_str = list_ty == TYPE_STR || list_ty == TYPE_BYTES;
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
    ir_clause_list_t inv = lw_loop_invariants(l, l->node);
    lw_check_clauses(l, &inv);

    ir_block_id_t cond_bb = lw_new_block(l, "for.cond");
    ir_block_id_t body_bb = lw_new_block(l, "for.body");
    ir_block_id_t latch_bb = lw_new_block(l, "for.latch");
    ir_block_id_t exit_bb = lw_new_block(l, "for.end");
    lw_add_loop(l, (ir_loop_t){.header = cond_bb, .invariants = inv, .counter = idx_slot,
                               .end = UINT32_MAX});

    lw_emit_br(l, cond_bb);
    l->cur_bb = cond_bb;
    ir_val_t lv = lw_emit_load_slot(l, list_slot, list_ty);
    ir_inst_t len_in = {.op = is_str ? IR_STR_LEN : IR_LIST_LEN,
                        .tok_op = TOK_EOF,
                        .type = TYPE_I64,
                        .aux_type = list_ty,
                        .unop = {.operand = lv}};
    ir_val_t len_v = lw_emit_inst(l, len_in, true);
    ir_val_t iv = lw_emit_load_slot(l, idx_slot, TYPE_I64);
    ir_val_t ok = lw_emit_binop(l, TOK_LT, TYPE_I64, TYPE_BOOL, iv, len_v);
    lw_emit_cond_br(l, ok, body_bb, exit_bb);

    loop_ctx_t ctx = {
        .continue_bb = latch_bb,
        .break_bb = exit_bb,
        .scope_depth = outer_depth,
        .effect_depth = (uint32_t)l->effects.len,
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
    ir_inst_t get_in = {.op = is_str ? IR_STR_GET : IR_LIST_GET,
                        .tok_op = TOK_EOF,
                        .type = elem_ty,
                        .aux_type = TYPE_I64,
                        .binop = {.lhs = blv, .rhs = biv}};
    ir_val_t elem_v = lw_emit_inst(l, get_in, true);
    if (is_pat) {
        lw_lower_tuple_pat_store(l, node->a, elem_v, elem_ty);
    } else {
        lw_emit_store_slot(l, sym->slot.index, elem_v);
    }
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
    lw_check_clauses(l, &inv);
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
    /* With invariants, iterations end in a latch block that checks them. */
    ir_clause_list_t inv = lw_loop_invariants(l, l->node);
    lw_check_clauses(l, &inv);
    ir_block_id_t cond_bb = has_cond ? lw_new_block(l, "loop.cond") : 0;
    ir_block_id_t body_bb = lw_new_block(l, "loop.body");
    ir_block_id_t exit_bb = lw_new_block(l, "loop.end");
    ir_block_id_t latch_bb = inv.len > 0 ? lw_new_block(l, "loop.latch") : 0;
    ir_block_id_t again_bb = has_cond ? cond_bb : body_bb;
    lw_add_loop(l, (ir_loop_t){.header = again_bb, .invariants = inv, .counter = UINT32_MAX,
                               .end = UINT32_MAX});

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
        .continue_bb = inv.len > 0 ? latch_bb : again_bb,
        .break_bb = exit_bb,
        .scope_depth = (uint32_t)l->scope_stack.len,
        .effect_depth = (uint32_t)l->effects.len,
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

    /* A body that never comes back leaves the latch empty, and dropped. */
    bool latch_used = false;
    for (size_t i = 0; inv.len > 0 && i < l->blocks.len; i++) {
        const blk_build_t *bb = &l->blocks.items[i];
        latch_used = latch_used || (bb->has_term && bb->term.kind == IR_TERM_BR &&
                                    bb->term.target == latch_bb);
    }
    if (latch_used) {
        l->cur_bb = latch_bb;
        lw_check_clauses(l, &inv);
        lw_emit_br(l, again_bb);
    }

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

    symbol_id_t subj_sym = SYMBOL_NONE;
    const ast_node_t *subj_node = ast_get(ast, node->a);
    if (subj_node != nullptr && subj_node->kind == AST_IDENT) {
        subj_sym = lw_cur_symbol_of(l, node->a);
    }

    node_list_t arms = ast_kids(ast, id);
    ir_block_id_t merge_bb = lw_new_block(l, "match.end");
    bool merge_reachable = false;
    bool saw_default = false;
    bool saw_true = false;
    bool saw_false = false;
    bool saw_dollar = false;
    bool saw_bang = false;
    uint32_t percent_seen = 0;

    for (uint32_t i = 0; i < arms.len && !l->oom && l->error == nullptr; i++) {
        node_id_t arm_id = arms.items[i];
        if ((l->check->names.flags[arm_id] & RESOLVE_F_UNREACHABLE) != 0) {
            break;
        }
        const ast_node_t *arm = ast_get(ast, arm_id);
        if (arm == nullptr) {
            continue;
        }

        if (arm->kind == AST_ARM_COLON) {
            lw_lower_block(l, arm->a);
            if (!lw_cur_terminated(l)) {
                lw_emit_br(l, merge_bb);
                merge_reachable = true;
            }
            saw_default = true;
            break;
        }
        if ((arm->kind == AST_ARM_PIPE && saw_false) ||
            (arm->kind == AST_ARM_FALSE && saw_true)) {
            lw_lower_block(l, arm->a);
            if (!lw_cur_terminated(l)) {
                lw_emit_br(l, merge_bb);
                merge_reachable = true;
            }
            saw_default = true;
            break;
        }

        if (arm->kind == AST_ARM_DOLLAR || arm->kind == AST_ARM_BANG) {
            bool is_ok = arm->kind == AST_ARM_DOLLAR;
            uint32_t vidx = is_ok ? 0 : 1;
            bool is_opt = type_is_option(&l->check->types, subj_ty);
            type_id_t bind_ty = TYPE_ERROR;
            if (is_opt && is_ok) {
                bind_ty = type_option_elem(&l->check->types, subj_ty);
            } else {
                const result_sig_t *rs = type_result_sig(&l->check->types, subj_ty);
                if (rs == nullptr) {
                    lw_fail(l, "result match arm on non-result subject at #%" PRIu32, arm_id);
                    return;
                }
                bind_ty = is_ok ? rs->ok : rs->err;
            }
            bool is_last = (is_ok && saw_bang) || (!is_ok && saw_dollar);
            if (is_ok) {
                saw_dollar = true;
            } else {
                saw_bang = true;
            }
            ir_block_id_t arm_bb = lw_new_block(l, is_ok ? "match.ok" : "match.err");
            ir_block_id_t next_bb = is_last ? merge_bb : lw_new_block(l, "match.next");
            if (is_last) {
                lw_emit_br(l, arm_bb);
                saw_default = true;
            } else {
                ir_val_t s = lw_emit_load_slot(l, subj_slot, subj_ty);
                ir_inst_t tag_in = {.op = IR_UNION_TAG, .tok_op = TOK_EOF, .type = TYPE_UI8,
                                    .aux_type = subj_ty, .unop = {.operand = s}};
                ir_val_t tag = lw_emit_inst(l, tag_in, true);
                ir_inst_t k_in = {.op = IR_CONST_INT, .tok_op = TOK_EOF, .type = TYPE_UI8,
                                  .aux_type = TYPE_NONE, .ival = vidx};
                ir_val_t kv = lw_emit_inst(l, k_in, true);
                ir_val_t eq = lw_emit_binop(l, TOK_EQ_EQ, TYPE_UI8, TYPE_BOOL, tag, kv);
                lw_emit_cond_br(l, eq, arm_bb, next_bb);
            }
            l->cur_bb = arm_bb;
            uint32_t scope_id = arm->b < ast->nodes.len
                                    ? l->check->names.scope_of[arm->b]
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
            if (bind_ty != TYPE_UNIT) {
                ir_val_t s2 = lw_emit_load_slot(l, subj_slot, subj_ty);
                ir_inst_t un_in = {.op = IR_UNION_UNWRAP, .tok_op = TOK_EOF, .type = bind_ty,
                                   .aux_type = subj_ty,
                                   .union_op = {.operand = s2, .variant_idx = vidx}};
                ir_val_t payload = lw_emit_inst(l, un_in, true);
                symbol_id_t bsym = check_symbol_of(l->check, l->inst->id, arm->a);
                lw_store_symbol(l, bsym, payload);
            }
            lw_lower_stmts(l, arm->b);
            if (pushed) {
                if (!lw_cur_terminated(l)) {
                    lw_emit_scope_exit(l, scope_id);
                }
                l->scope_stack.len--;
            }
            if (!lw_cur_terminated(l)) {
                lw_emit_br(l, merge_bb);
                merge_reachable = true;
            }
            if (is_last) {
                break;
            }
            l->cur_bb = next_bb;
            continue;
        }

        if (arm->kind == AST_ARM_PERCENT) {
            shape_id_t sid = l->check->names.shape_of[arm_id];
            type_id_t arm_ty = lw_lookup_shape_type(l, sid);
            bool is_uni = type_is_union(&l->check->types, subj_ty);
            uint32_t vidx = is_uni ? type_union_variant_index(&l->check->types, subj_ty, arm_ty) : 0;
            if (is_uni && vidx == UINT32_MAX) {
                lw_fail(l, "shape variant not in union at #%" PRIu32, arm_id);
                return;
            }
            percent_seen++;
            bool is_last_variant = !is_uni || (percent_seen == type_sum_variant_count(&l->check->types, subj_ty));
            ir_block_id_t arm_bb = lw_new_block(l, "match.shape");
            ir_block_id_t next_bb = is_last_variant ? merge_bb : lw_new_block(l, "match.next");
            if (!is_last_variant) {
                ir_val_t s = lw_emit_load_slot(l, subj_slot, subj_ty);
                ir_inst_t tag_in = {.op = IR_UNION_TAG, .tok_op = TOK_EOF, .type = TYPE_UI8,
                                    .aux_type = subj_ty, .unop = {.operand = s}};
                ir_val_t tag = lw_emit_inst(l, tag_in, true);
                ir_inst_t k_in = {.op = IR_CONST_INT, .tok_op = TOK_EOF, .type = TYPE_UI8,
                                  .aux_type = TYPE_NONE, .ival = vidx};
                ir_val_t kv = lw_emit_inst(l, k_in, true);
                ir_val_t eq = lw_emit_binop(l, TOK_EQ_EQ, TYPE_UI8, TYPE_BOOL, tag, kv);
                lw_emit_cond_br(l, eq, arm_bb, next_bb);
            } else {
                lw_emit_br(l, arm_bb);
                saw_default = true;
            }
            l->cur_bb = arm_bb;
            ir_slot_id_t arm_slot = lw_alloc_temp_slot(l, arm_ty);
            uint32_t scope_id = arm->b < ast->nodes.len
                                    ? l->check->names.scope_of[arm->b]
                                    : UINT32_MAX;
            bool pushed_scope = false;
            if (scope_id != UINT32_MAX) {
                if (!array_push(l->arena, &l->scope_stack, scope_id)) {
                    l->oom = true;
                    return;
                }
                lw_emit_scope_enter(l, scope_id);
                pushed_scope = true;
            }
            ir_val_t s2 = lw_emit_load_slot(l, subj_slot, subj_ty);
            ir_val_t payload = s2;
            if (is_uni) {
                ir_inst_t un_in = {.op = IR_UNION_UNWRAP, .tok_op = TOK_EOF, .type = arm_ty,
                                   .aux_type = subj_ty,
                                   .union_op = {.operand = s2, .variant_idx = vidx}};
                payload = lw_emit_inst(l, un_in, true);
            }
            lw_emit_store_slot(l, arm_slot, payload);
            lw_recv_t recv_e = {.sid = sid, .slot = arm_slot};
            if (!array_push(l->arena, &l->recv_stack, recv_e)) {
                l->oom = true;
                return;
            }
            bool pushed_narrow = false;
            if (subj_sym != SYMBOL_NONE) {
                lw_narrow_t ne = {.sym = subj_sym, .slot = arm_slot, .type = arm_ty};
                if (!array_push(l->arena, &l->narrow_stack, ne)) {
                    l->oom = true;
                    return;
                }
                pushed_narrow = true;
            }
            lw_lower_stmts(l, arm->b);
            if (pushed_narrow) {
                l->narrow_stack.len--;
            }
            l->recv_stack.len--;
            if (pushed_scope) {
                if (!lw_cur_terminated(l)) {
                    lw_emit_scope_exit(l, scope_id);
                }
                l->scope_stack.len--;
            }
            if (!lw_cur_terminated(l)) {
                lw_emit_br(l, merge_bb);
                merge_reachable = true;
            }
            if (is_last_variant) {
                break;
            }
            l->cur_bb = next_bb;
            continue;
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
