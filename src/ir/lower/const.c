/*
 * ir/lower/const.c - Compile-time constant expression lowering.
 */

#include "ir/lower/internal.h"

/* The kind of a constant's node, where `module.X` reads a name as `X` does. */
static ast_kind_t const_kind(const lower_t *l, node_id_t id) {
    bool in_module = (l->check->names.flags[id] & RESOLVE_F_MOD_REF) != 0;
    return in_module ? AST_IDENT : ast_get(l->check->ast, id)->kind;
}

static type_id_t const_expr_type(lower_t *l, node_id_t id, type_id_t int_hint) {
    const ast_t *ast = l->check->ast;
    const ast_node_t *node = ast_get(ast, id);
    if (node == nullptr) {
        return TYPE_NONE;
    }
    switch (const_kind(l, id)) {
    case AST_TRUE:
    case AST_FALSE:
        return TYPE_BOOL;
    case AST_STRING:
        return TYPE_STR;
    case AST_BYTES:
        return TYPE_BYTES;
    case AST_LOCATOR:
        return TYPE_LOCATOR;
    case AST_DURATION:
        return TYPE_DURATION;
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
    case AST_OBJECT:
    case AST_NAMED_STRUCT: {
        shape_id_t sid = l->check->names.shape_of[id];
        if (sid == SHAPE_NONE || (size_t)sid >= l->check->names.shapes.len) {
            return TYPE_NONE;
        }
        return lw_lookup_shape_type(l, sid);
    }
    case AST_FIELD: {
        type_id_t base_ty = const_expr_type(l, node->a, TYPE_NONE);
        if (!type_is_shape(&l->check->types, base_ty)) {
            return TYPE_NONE;
        }
        shape_id_t sid = type_shape_id(&l->check->types, base_ty);
        str_t fname = ast_node_text(ast, node->b);
        const shape_member_t *mem = resolve_find_member(&l->check->names, sid, fname);
        if (mem == nullptr || mem->kind != MEMBER_FIELD) {
            return TYPE_NONE;
        }
        return check_field_type(l->check, sid, mem->field_index);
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
    switch (const_kind(l, id)) {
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
    case AST_BYTES:
    case AST_LOCATOR:
        if (ty_out != nullptr) {
            *ty_out = node->kind == AST_BYTES
                          ? TYPE_BYTES
                          : (node->kind == AST_LOCATOR ? TYPE_LOCATOR : TYPE_STR);
        }
        return lw_lower_str_literal(l, id);
    case AST_DURATION: {
        int64_t ns = 0;
        if (!type_parse_duration(ast, id, false, &ns)) {
            lw_fail(l, "invalid constant duration at node #%" PRIu32, id);
            return IR_VAL_NONE;
        }
        if (ty_out != nullptr) {
            *ty_out = TYPE_DURATION;
        }
        ir_inst_t in = {
            .op = IR_CONST_INT,
            .tok_op = TOK_EOF,
            .type = TYPE_DURATION,
            .aux_type = TYPE_NONE,
            .ival = (uint64_t)ns,
        };
        return lw_emit_inst(l, in, true);
    }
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
    case AST_OBJECT: {
        shape_id_t sid = l->check->names.shape_of[id];
        if (sid == SHAPE_NONE || (size_t)sid >= l->check->names.shapes.len) {
            lw_fail(l, "missing shape for constant object literal #%" PRIu32, id);
            return IR_VAL_NONE;
        }
        type_id_t ty = lw_lookup_shape_type(l, sid);
        const shape_info_t *shape = &l->check->names.shapes.items[sid];
        ir_val_t *field_vals = shape->nfields > 0
                                   ? arena_alloc_zeroed(l->arena, shape->nfields * sizeof *field_vals)
                                   : nullptr;
        if (shape->nfields > 0 && field_vals == nullptr) {
            l->oom = true;
            return IR_VAL_NONE;
        }
        node_list_t fields = ast_kids(ast, id);
        for (uint32_t i = 0; i < fields.len; i++) {
            const ast_node_t *f = ast_get(ast, fields.items[i]);
            if (f == nullptr || f->kind != AST_OBJ_FIELD) {
                continue;
            }
            str_t key = ast_node_text(ast, f->a);
            const shape_member_t *mem = resolve_find_member(&l->check->names, sid, key);
            if (mem == nullptr || mem->kind != MEMBER_FIELD) {
                lw_fail(l, "invalid field '%.*s' in constant object", STR_ARG(key));
                return IR_VAL_NONE;
            }
            type_id_t ft = check_field_type(l->check, sid, mem->field_index);
            type_id_t ety = TYPE_NONE;
            ir_val_t v = lw_lower_const_expr(l, f->b, type_is_int(ft) ? ft : TYPE_NONE, &ety);
            if (l->oom || l->error != nullptr) {
                return IR_VAL_NONE;
            }
            v = lw_maybe_wrap_sum(l, v, ety, ft);
            field_vals[mem->field_index] = v;
        }
        uint32_t arg_start = (uint32_t)l->fn->args.len;
        for (uint32_t f = 0; f < shape->nfields; f++) {
            if (!array_push(l->arena, &l->fn->args, field_vals[f])) {
                l->oom = true;
                return IR_VAL_NONE;
            }
        }
        if (ty_out != nullptr) {
            *ty_out = ty;
        }
        ir_inst_t in = {
            .op = IR_STRUCT_INIT,
            .tok_op = TOK_EOF,
            .type = ty,
            .aux_type = TYPE_NONE,
            .struct_init = {.shape = sid, .arg_start = arg_start, .arg_count = shape->nfields},
        };
        return lw_emit_inst(l, in, true);
    }
    case AST_NAMED_STRUCT: {
        shape_id_t sid = l->check->names.shape_of[id];
        if (sid == SHAPE_NONE || (size_t)sid >= l->check->names.shapes.len) {
            lw_fail(l, "missing shape for constant struct literal #%" PRIu32, id);
            return IR_VAL_NONE;
        }
        type_id_t ty = lw_lookup_shape_type(l, sid);
        const shape_info_t *shape = &l->check->names.shapes.items[sid];
        ir_val_t *field_vals = shape->nfields > 0
                                   ? arena_alloc_zeroed(l->arena, shape->nfields * sizeof *field_vals)
                                   : nullptr;
        bool *set = shape->nfields > 0
                        ? arena_alloc_zeroed(l->arena, shape->nfields * sizeof *set)
                        : nullptr;
        if (shape->nfields > 0 && (field_vals == nullptr || set == nullptr)) {
            l->oom = true;
            return IR_VAL_NONE;
        }
        const ast_node_t *obj = ast_get(ast, node->b);
        if (obj != nullptr && obj->kind == AST_OBJECT) {
            node_list_t fields = ast_kids(ast, node->b);
            for (uint32_t i = 0; i < fields.len; i++) {
                const ast_node_t *f = ast_get(ast, fields.items[i]);
                if (f == nullptr || f->kind != AST_OBJ_FIELD) {
                    continue;
                }
                str_t key = ast_node_text(ast, f->a);
                const shape_member_t *mem = resolve_find_member(&l->check->names, sid, key);
                if (mem == nullptr || mem->kind != MEMBER_FIELD) {
                    lw_fail(l, "invalid field '%.*s' in constant shape '%.*s'", STR_ARG(key),
                            STR_ARG(shape->name));
                    return IR_VAL_NONE;
                }
                type_id_t ft = check_field_type(l->check, sid, mem->field_index);
                type_id_t ety = TYPE_NONE;
                ir_val_t v = lw_lower_const_expr(l, f->b, type_is_int(ft) ? ft : TYPE_NONE, &ety);
                if (l->oom || l->error != nullptr) {
                    return IR_VAL_NONE;
                }
                v = lw_maybe_wrap_sum(l, v, ety, ft);
                field_vals[mem->field_index] = v;
                set[mem->field_index] = true;
            }
        }
        for (size_t i = 0; i < shape->members.len; i++) {
            const shape_member_t *mem = &shape->members.items[i];
            if (mem->kind != MEMBER_FIELD || set[mem->field_index]) {
                continue;
            }
            if (mem->default_expr == NODE_NONE) {
                lw_fail(l, "missing required field '%.*s' in constant shape '%.*s'",
                        STR_ARG(mem->name), STR_ARG(shape->name));
                return IR_VAL_NONE;
            }
            type_id_t ft = check_field_type(l->check, sid, mem->field_index);
            type_id_t ety = TYPE_NONE;
            ir_val_t v = lw_lower_const_expr(l, mem->default_expr,
                                             type_is_int(ft) ? ft : TYPE_NONE, &ety);
            if (l->oom || l->error != nullptr) {
                return IR_VAL_NONE;
            }
            v = lw_maybe_wrap_sum(l, v, ety, ft);
            field_vals[mem->field_index] = v;
        }
        uint32_t arg_start = (uint32_t)l->fn->args.len;
        for (uint32_t f = 0; f < shape->nfields; f++) {
            if (!array_push(l->arena, &l->fn->args, field_vals[f])) {
                l->oom = true;
                return IR_VAL_NONE;
            }
        }
        if (ty_out != nullptr) {
            *ty_out = ty;
        }
        ir_inst_t in = {
            .op = IR_STRUCT_INIT,
            .tok_op = TOK_EOF,
            .type = ty,
            .aux_type = TYPE_NONE,
            .struct_init = {.shape = sid, .arg_start = arg_start, .arg_count = shape->nfields},
        };
        return lw_check_shape(l, sid, ty, lw_emit_inst(l, in, true));
    }
    case AST_FIELD: {
        type_id_t base_ty = TYPE_NONE;
        ir_val_t base = lw_lower_const_expr(l, node->a, TYPE_NONE, &base_ty);
        if (l->oom || l->error != nullptr) {
            return IR_VAL_NONE;
        }
        if (!type_is_shape(&l->check->types, base_ty)) {
            lw_fail(l, "field access on non-shape constant at node #%" PRIu32, id);
            return IR_VAL_NONE;
        }
        shape_id_t sid = type_shape_id(&l->check->types, base_ty);
        str_t fname = ast_node_text(ast, node->b);
        const shape_member_t *mem = resolve_find_member(&l->check->names, sid, fname);
        if (mem == nullptr || mem->kind != MEMBER_FIELD) {
            lw_fail(l, "unknown field '%.*s' on constant shape at node #%" PRIu32,
                    STR_ARG(fname), id);
            return IR_VAL_NONE;
        }
        type_id_t fty = check_field_type(l->check, sid, mem->field_index);
        if (ty_out != nullptr) {
            *ty_out = fty;
        }
        ir_inst_t in = {
            .op = IR_FIELD_GET,
            .tok_op = TOK_EOF,
            .type = fty,
            .aux_type = base_ty,
            .field_get = {.base = base, .shape = sid, .field_index = mem->field_index},
        };
        return lw_emit_inst(l, in, true);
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
