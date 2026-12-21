/*
 * ir/lower/const.c - Compile-time constant expression lowering.
 */

#include "ir/lower/internal.h"

static type_id_t const_expr_type(lower_t *l, node_id_t id, type_id_t int_hint) {
    const ast_t *ast = l->check->ast;
    const ast_node_t *node = ast_get(ast, id);
    if (node == nullptr) {
        return TYPE_NONE;
    }
    switch (node->kind) {
    case AST_TRUE:
    case AST_FALSE:
        return TYPE_BOOL;
    case AST_STRING:
        return TYPE_STR;
    case AST_NUMBER:
    case AST_TAGGED: {
        if (node->kind == AST_NUMBER && type_is_int_literal(ast, id) && type_is_int(int_hint)) {
            return int_hint;
        }
        type_id_t ty = TYPE_ERROR;
        if (type_check_literal(ast, id, false, &ty) == LITERAL_OK) {
            return ty;
        }
        return TYPE_NONE;
    }
    case AST_GROUP:
        return const_expr_type(l, node->a, int_hint);
    case AST_UNARY: {
        node_id_t lit = NODE_NONE;
        if (lw_is_negated_number(ast, id, &lit)) {
            if (type_is_int_literal(ast, lit) && type_is_int(int_hint)) {
                return int_hint;
            }
            type_id_t ty = TYPE_ERROR;
            if (type_check_literal(ast, lit, true, &ty) == LITERAL_OK) {
                return ty;
            }
            return TYPE_NONE;
        }
        if (node->op == TOK_BANG) {
            return TYPE_BOOL;
        }
        return const_expr_type(l, node->a, int_hint);
    }
    case AST_CAST:
        return type_from_width_name(ast_node_text(ast, node->a));
    case AST_BINARY: {
        token_kind_t op = (token_kind_t)node->op;
        if (op == TOK_AMP_AMP || op == TOK_PIPE_PIPE || op == TOK_LT || op == TOK_LT_EQ ||
            op == TOK_GT || op == TOK_GT_EQ || op == TOK_EQ_EQ || op == TOK_BANG_EQ ||
            op == TOK_EQ_EQ_EQ || op == TOK_BANG_EQ_EQ) {
            return TYPE_BOOL;
        }
        bool lit_l = lw_is_int_literal_expr(ast, node->a);
        bool lit_r = lw_is_int_literal_expr(ast, node->b);
        if (lit_l != lit_r) {
            type_id_t other = const_expr_type(l, lit_l ? node->b : node->a, TYPE_NONE);
            return type_is_int(other) ? other : const_expr_type(l, lit_l ? node->a : node->b, TYPE_NONE);
        }
        return const_expr_type(l, node->a, int_hint);
    }
    case AST_IDENT: {
        symbol_id_t sym_id = l->check->names.symbol_of[id];
        if (sym_id == SYMBOL_NONE) {
            return TYPE_NONE;
        }
        const symbol_t *sym = &l->check->names.symbols.items[sym_id];
        if (sym->fn_value != NODE_NONE) {
            return TYPE_NONE;
        }
        const ast_node_t *decl = ast_get(ast, sym->decl);
        if (decl == nullptr || decl->kind != AST_BIND_ITEM) {
            return TYPE_NONE;
        }
        return const_expr_type(l, decl->b, TYPE_NONE);
    }
    default:
        return TYPE_NONE;
    }
}

/* Lowers a `#` constant expression (or shape field default) into IR. */
ir_val_t lw_lower_const_expr(lower_t *l, node_id_t id, type_id_t int_hint, type_id_t *ty_out);

/* Lowers short-circuiting `&&` / `||` over constant expressions using a temp bool slot. */
static ir_val_t lower_const_logical(lower_t *l, node_id_t left_id, node_id_t right_id,
                                    bool is_and) {
    type_id_t dummy = TYPE_NONE;
    ir_val_t lhs = lw_lower_const_expr(l, left_id, TYPE_NONE, &dummy);
    if (l->oom || l->error != nullptr) {
        return IR_VAL_NONE;
    }
    ir_slot_id_t tmp = lw_alloc_temp_slot(l, TYPE_BOOL);
    ir_block_id_t short_bb = lw_new_block(l, is_and ? "and.short" : "or.short");
    ir_block_id_t rhs_bb = lw_new_block(l, is_and ? "and.rhs" : "or.rhs");
    ir_block_id_t end_bb = lw_new_block(l, is_and ? "and.end" : "or.end");
    if (is_and) {
        lw_emit_cond_br(l, lhs, rhs_bb, short_bb);
    } else {
        lw_emit_cond_br(l, lhs, short_bb, rhs_bb);
    }

    l->cur_bb = short_bb;
    ir_val_t sv = lw_emit_const_bool(l, !is_and);
    lw_emit_store_slot(l, tmp, sv);
    lw_emit_br(l, end_bb);

    l->cur_bb = rhs_bb;
    ir_val_t rhs = lw_lower_const_expr(l, right_id, TYPE_NONE, &dummy);
    lw_emit_store_slot(l, tmp, rhs);
    lw_emit_br(l, end_bb);

    l->cur_bb = end_bb;
    return lw_emit_load_slot(l, tmp, TYPE_BOOL);
}

ir_val_t lw_lower_const_expr(lower_t *l, node_id_t id, type_id_t int_hint, type_id_t *ty_out) {
    const ast_t *ast = l->check->ast;
    const ast_node_t *node = ast_get(ast, id);
    if (node == nullptr) {
        lw_fail(l, "invalid constant node #%" PRIu32, id);
        return IR_VAL_NONE;
    }
    switch (node->kind) {
    case AST_TRUE:
        if (ty_out != nullptr) {
            *ty_out = TYPE_BOOL;
        }
        return lw_emit_const_bool(l, true);
    case AST_FALSE:
        if (ty_out != nullptr) {
            *ty_out = TYPE_BOOL;
        }
        return lw_emit_const_bool(l, false);
    case AST_STRING:
        if (ty_out != nullptr) {
            *ty_out = TYPE_STR;
        }
        return lw_lower_str_literal(l, id);
    case AST_NUMBER:
    case AST_TAGGED: {
        type_id_t ty = const_expr_type(l, id, int_hint);
        if (ty_out != nullptr) {
            *ty_out = ty;
        }
        return lw_lower_literal(l, id, false, ty);
    }
    case AST_GROUP:
        return lw_lower_const_expr(l, node->a, int_hint, ty_out);
    case AST_UNARY: {
        node_id_t lit = NODE_NONE;
        if (lw_is_negated_number(ast, id, &lit)) {
            type_id_t ty = const_expr_type(l, id, int_hint);
            if (ty_out != nullptr) {
                *ty_out = ty;
            }
            return lw_lower_literal(l, lit, true, ty);
        }
        type_id_t op_ty = TYPE_NONE;
        ir_val_t operand = lw_lower_const_expr(l, node->a, int_hint, &op_ty);
        if (l->oom || l->error != nullptr) {
            return IR_VAL_NONE;
        }
        type_id_t res_ty = node->op == TOK_BANG ? TYPE_BOOL : op_ty;
        if (ty_out != nullptr) {
            *ty_out = res_ty;
        }
        return lw_emit_unop(l, (token_kind_t)node->op, res_ty, operand);
    }
    case AST_CAST: {
        type_id_t dst = type_from_width_name(ast_node_text(ast, node->a));
        type_id_t src = TYPE_NONE;
        ir_val_t operand = lw_lower_const_expr(l, node->b, TYPE_NONE, &src);
        if (l->oom || l->error != nullptr) {
            return IR_VAL_NONE;
        }
        if (ty_out != nullptr) {
            *ty_out = dst;
        }
        ir_inst_t in = {
            .op = IR_CAST,
            .tok_op = TOK_EOF,
            .type = dst,
            .aux_type = src,
            .unop = {.operand = operand},
        };
        return lw_emit_inst(l, in, true);
    }
    case AST_BINARY: {
        token_kind_t op = (token_kind_t)node->op;
        if (op == TOK_AMP_AMP || op == TOK_PIPE_PIPE) {
            if (ty_out != nullptr) {
                *ty_out = TYPE_BOOL;
            }
            return lower_const_logical(l, node->a, node->b, op == TOK_AMP_AMP);
        }
        bool lit_l = lw_is_int_literal_expr(ast, node->a);
        bool lit_r = lw_is_int_literal_expr(ast, node->b);
        type_id_t op_ty = TYPE_NONE;
        ir_val_t lhs = IR_VAL_NONE;
        ir_val_t rhs = IR_VAL_NONE;
        if (lit_l != lit_r) {
            if (lit_l) {
                rhs = lw_lower_const_expr(l, node->b, TYPE_NONE, &op_ty);
                type_id_t lty = TYPE_NONE;
                lhs = lw_lower_const_expr(l, node->a, type_is_int(op_ty) ? op_ty : TYPE_NONE, &lty);
                if (op_ty == TYPE_NONE) {
                    op_ty = lty;
                }
            } else {
                lhs = lw_lower_const_expr(l, node->a, TYPE_NONE, &op_ty);
                type_id_t rty = TYPE_NONE;
                rhs = lw_lower_const_expr(l, node->b, type_is_int(op_ty) ? op_ty : TYPE_NONE, &rty);
                if (op_ty == TYPE_NONE) {
                    op_ty = rty;
                }
            }
        } else {
            lhs = lw_lower_const_expr(l, node->a, TYPE_NONE, &op_ty);
            type_id_t rty = TYPE_NONE;
            rhs = lw_lower_const_expr(l, node->b, TYPE_NONE, &rty);
        }
        if (l->oom || l->error != nullptr) {
            return IR_VAL_NONE;
        }
        type_id_t res_ty = const_expr_type(l, id, int_hint);
        if (ty_out != nullptr) {
            *ty_out = res_ty;
        }
        return lw_emit_binop(l, op, op_ty, res_ty, lhs, rhs);
    }
    case AST_IDENT: {
        symbol_id_t sym_id = l->check->names.symbol_of[id];
        if (sym_id == SYMBOL_NONE) {
            lw_fail(l, "unresolved constant identifier at node #%" PRIu32, id);
            return IR_VAL_NONE;
        }
        const symbol_t *sym = &l->check->names.symbols.items[sym_id];
        if (sym->fn_value != NODE_NONE) {
            type_id_t fty = check_type_of(l->check, l->inst->id, id);
            if (ty_out != nullptr) {
                *ty_out = fty;
            }
            return lw_emit_const_fn(l, fty, check_call_target(l->check, l->inst->id, id));
        }
        const ast_node_t *decl = ast_get(ast, sym->decl);
        if (decl == nullptr || decl->kind != AST_BIND_ITEM) {
            lw_fail(l, "invalid constant declaration at node #%" PRIu32, sym->decl);
            return IR_VAL_NONE;
        }
        return lw_lower_const_expr(l, decl->b, int_hint, ty_out);
    }
    case AST_FUNCTION: {
        type_id_t fty = check_type_of(l->check, l->inst->id, id);
        if (ty_out != nullptr) {
            *ty_out = fty;
        }
        return lw_emit_const_fn(l, fty, check_call_target(l->check, l->inst->id, id));
    }
    default:
        lw_fail(l, "unsupported constant node %s (#%" PRIu32 ")", ast_kind_name(node->kind), id);
        return IR_VAL_NONE;
    }
}

/* Lowers short-circuiting `&&` / `||` into CFG blocks backed by a temp bool slot. */
