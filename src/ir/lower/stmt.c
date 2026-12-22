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
    type_id_t val_ty = lw_cur_type_of(l, item->b);
    ir_val_t val = lw_lower_expr(l, item->b);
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

/* Lowers an index or append assignment (`~ xs[i] = v`, `~ xs[] = v`, `~ obj.f[] = v`, `~ .f[i] = v`). */
void lw_lower_index_assign(lower_t *l, const ast_node_t *node) {
    const ast_t *ast = l->check->ast;
    const ast_node_t *leaf = ast_get(ast, node->a);
    bool is_append = (leaf->flags & AST_F_APPEND) != 0;
    ir_val_t list_val = lw_lower_expr(l, leaf->a);
    ir_val_t idx_val = is_append ? IR_VAL_NONE : lw_lower_expr(l, leaf->b);
    ir_val_t rhs = lw_lower_expr(l, node->b);
    if (l->oom || l->error != nullptr) {
        return;
    }
    type_id_t list_ty = check_type_of(l->check, l->inst->id, leaf->a);
    type_id_t elem_ty = type_list_elem(&l->check->types, list_ty);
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
        type_id_t idx_ty = check_type_of(l->check, l->inst->id, leaf->b);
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

/* Lowers a field or nested-field assignment (`~ x.f = v`, `~ x.a.b = v`, `~ .f = v`). */

static void lower_return(lower_t *l, const ast_node_t *node) {
    type_id_t ret_ty = l->inst->return_type;
    if (!l->is_main && type_is_result(&l->check->types, ret_ty)) {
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
    if (l->is_main) {
        /* ir_rc releases unused RC temporaries and live slots on scope.exit. */
        (void)val;
        lw_emit_unwind_scopes(l, 0);
        lw_set_term(l, (ir_term_t){.kind = IR_TERM_RET, .cond = IR_VAL_NONE,
                                   .ret_val = IR_VAL_NONE, .err_exit = true});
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
            type_id_t val_ty = lw_cur_type_of(l, node->b);
            ir_val_t val = lw_lower_expr(l, node->b);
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
            (void)lw_lower_expr(l, node->a);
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
