/*
 * ir/lower/shapes.c - Named shape literals, receiver loads, and field writes.
 */

#include "ir/lower/internal.h"

ir_val_t lw_lower_named_struct(lower_t *l, node_id_t id, const ast_node_t *node, type_id_t ty) {
    const ast_t *ast = lw_cur_ast(l);
    shape_id_t sid = type_shape_id(&l->check->types, ty);
    if (sid == SHAPE_NONE && l->hole_ast == nullptr) {
        sid = l->check->names.shape_of[id];
    }
    if (sid == SHAPE_NONE || (size_t)sid >= l->check->names.shapes.len) {
        lw_fail(l, "missing shape for struct literal #%" PRIu32, id);
        return IR_VAL_NONE;
    }
    const shape_info_t *shape = &l->check->names.shapes.items[sid];
    ir_val_t *field_vals = shape->nfields > 0
                               ? arena_alloc_zeroed(l->arena, shape->nfields * sizeof *field_vals)
                               : nullptr;
    bool *set = shape->nfields > 0 ? arena_alloc_zeroed(l->arena, shape->nfields * sizeof *set)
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
                lw_fail(l, "invalid field '%.*s' in shape '%.*s'", STR_ARG(key),
                     STR_ARG(shape->name));
                return IR_VAL_NONE;
            }
            type_id_t ety = lw_cur_type_of(l, f->b);
            ir_val_t v = lw_lower_expr(l, f->b);
            if (l->oom || l->error != nullptr) {
                return IR_VAL_NONE;
            }
            type_id_t fty = check_field_type(l->check, sid, mem->field_index);
            v = lw_maybe_wrap_sum(l, v, ety, fty);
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
            lw_fail(l, "missing required field '%.*s' in shape '%.*s'", STR_ARG(mem->name),
                 STR_ARG(shape->name));
            return IR_VAL_NONE;
        }
        type_id_t ft = check_field_type(l->check, sid, mem->field_index);
        type_id_t dummy = TYPE_NONE;
        const ast_t *saved_hole = l->hole_ast;
        l->hole_ast = nullptr;
        ir_val_t v = lw_lower_const_expr(l, mem->default_expr, type_is_int(ft) ? ft : TYPE_NONE,
                                      &dummy);
        l->hole_ast = saved_hole;
        if (l->oom || l->error != nullptr) {
            return IR_VAL_NONE;
        }
        v = lw_maybe_wrap_sum(l, v, dummy, ft);
        field_vals[mem->field_index] = v;
    }

    uint32_t arg_start = (uint32_t)l->fn->args.len;
    for (uint32_t f = 0; f < shape->nfields; f++) {
        if (!array_push(l->arena, &l->fn->args, field_vals[f])) {
            l->oom = true;
            return IR_VAL_NONE;
        }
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

ir_val_t lw_lower_object(lower_t *l, node_id_t id, type_id_t ty) {
    const ast_t *ast = lw_cur_ast(l);
    shape_id_t sid = type_shape_id(&l->check->types, ty);
    if (sid == SHAPE_NONE || (size_t)sid >= l->check->names.shapes.len) {
        lw_fail(l, "missing shape for object literal #%" PRIu32, id);
        return IR_VAL_NONE;
    }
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
            lw_fail(l, "invalid field '%.*s' in object literal", STR_ARG(key));
            return IR_VAL_NONE;
        }
        type_id_t ety = lw_cur_type_of(l, f->b);
        ir_val_t v = lw_lower_expr(l, f->b);
        if (l->oom || l->error != nullptr) {
            return IR_VAL_NONE;
        }
        type_id_t fty = check_field_type(l->check, sid, mem->field_index);
        v = lw_maybe_wrap_sum(l, v, ety, fty);
        field_vals[mem->field_index] = v;
    }
    uint32_t arg_start = (uint32_t)l->fn->args.len;
    for (uint32_t f = 0; f < shape->nfields; f++) {
        if (!array_push(l->arena, &l->fn->args, field_vals[f])) {
            l->oom = true;
            return IR_VAL_NONE;
        }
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


type_id_t lw_lookup_shape_type(const lower_t *l, shape_id_t sid) {
    const type_table_t *tt = &l->check->types;
    for (type_id_t i = TYPE_FIRST_FN; i < tt->types.len; i++) {
        const type_t *t = &tt->types.items[i];
        if (t->kind == TYPE_KIND_SHAPE && t->shape_id == sid) {
            return i;
        }
    }
    return TYPE_NONE;
}

ir_val_t lw_load_receiver(lower_t *l, shape_id_t sid) {
    for (size_t i = l->recv_stack.len; i-- > 0;) {
        if (l->recv_stack.items[i].sid == sid) {
            type_id_t sty = lw_lookup_shape_type(l, sid);
            return lw_emit_load_slot(l, l->recv_stack.items[i].slot, sty);
        }
    }
    if (!l->info->is_method || l->info->recv_sym == SYMBOL_NONE) {
        lw_fail(l, "receiver used outside method in instance %" PRIu32, l->inst->id);
        return IR_VAL_NONE;
    }
    const symbol_t *rsym = &l->check->names.symbols.items[l->info->recv_sym];
    if (rsym->slot.index >= l->inst->nslots) {
        lw_fail(l, "missing receiver slot in instance %" PRIu32, l->inst->id);
        return IR_VAL_NONE;
    }
    type_id_t rty = l->inst->slot_types[rsym->slot.index];
    (void)sid;
    return lw_emit_load_slot(l, rsym->slot.index, rty);
}


void lw_lower_field_assign(lower_t *l, const ast_node_t *node) {
    const ast_t *ast = l->check->ast;
    array_t(node_id_t) rev_nodes = {0};
    node_id_t cur_id = node->a;
    const ast_node_t *cur = ast_get(ast, cur_id);
    while (cur != nullptr && cur->kind == AST_FIELD) {
        if (!array_push(l->arena, &rev_nodes, cur_id)) {
            l->oom = true;
            return;
        }
        cur_id = cur->a;
        cur = ast_get(ast, cur_id);
    }
    if (cur == nullptr) {
        lw_fail(l, "missing field assignment target");
        return;
    }

    ir_slot_id_t root_slot = 0;
    shape_id_t sid = SHAPE_NONE;
    type_id_t field_ty = TYPE_NONE;
    array_t(uint32_t) path = {0};

    /* When an index step precedes `.field` steps, read-modify-write the element. */
    bool indexed_root = false;
    ir_slot_id_t list_slot = UINT32_MAX;
    ir_slot_id_t idx_slot = UINT32_MAX;
    type_id_t list_ty = TYPE_NONE;
    type_id_t elem_ty = TYPE_NONE;
    type_id_t idx_ty = TYPE_NONE;

    if (cur->kind == AST_INDEX) {
        indexed_root = true;
        list_ty = check_type_of(l->check, l->inst->id, cur->a);
        elem_ty = type_list_elem(&l->check->types, list_ty);
        idx_ty = check_type_of(l->check, l->inst->id, cur->b);
        ir_val_t list_val = lw_lower_expr(l, cur->a);
        ir_val_t idx_val = lw_lower_expr(l, cur->b);
        if (l->oom || l->error != nullptr) {
            return;
        }
        ir_inst_t get_in = {
            .op = IR_LIST_GET,
            .tok_op = TOK_EOF,
            .type = elem_ty,
            .aux_type = idx_ty,
            .binop = {.lhs = list_val, .rhs = idx_val},
        };
        ir_val_t elem_val = lw_emit_inst(l, get_in, true);
        list_slot = lw_alloc_temp_slot(l, list_ty);
        idx_slot = lw_alloc_temp_slot(l, idx_ty);
        root_slot = lw_alloc_temp_slot(l, elem_ty);
        lw_emit_store_slot(l, list_slot, list_val);
        lw_emit_store_slot(l, idx_slot, idx_val);
        lw_emit_store_slot(l, root_slot, elem_val);
        sid = type_shape_id(&l->check->types, elem_ty);
    } else if (cur->kind == AST_RECEIVER) {
        if (!l->info->is_method || l->info->recv_sym == SYMBOL_NONE) {
            lw_fail(l, "receiver assignment outside method in instance %" PRIu32, l->inst->id);
            return;
        }
        const symbol_t *rsym = &l->check->names.symbols.items[l->info->recv_sym];
        root_slot = rsym->slot.index;
        sid = l->check->names.shape_of[cur_id];
        str_t fname = ast_node_text(ast, cur->a);
        const shape_member_t *mem = resolve_find_member(&l->check->names, sid, fname);
        if (mem == nullptr || mem->kind != MEMBER_FIELD) {
            lw_fail(l, "missing receiver field '%.*s'", STR_ARG(fname));
            return;
        }
        if (!array_push(l->arena, &path, mem->field_index)) {
            l->oom = true;
            return;
        }
        field_ty = check_field_type(l->check, sid, mem->field_index);
        sid = type_shape_id(&l->check->types, field_ty);
    } else if (cur->kind == AST_IDENT) {
        symbol_id_t sym_id = check_symbol_of(l->check, l->inst->id, cur_id);
        if (sym_id == SYMBOL_NONE) {
            lw_fail(l, "missing symbol for field assignment root #%" PRIu32, cur_id);
            return;
        }
        const symbol_t *sym = &l->check->names.symbols.items[sym_id];
        root_slot = sym->slot.index;
        sid = type_shape_id(&l->check->types, l->inst->slot_types[root_slot]);
    } else {
        lw_fail(l, "unsupported field assignment root %s (#%" PRIu32 ")", ast_kind_name(cur->kind),
             cur_id);
        return;
    }

    for (size_t i = rev_nodes.len; i-- > 0;) {
        const ast_node_t *step = ast_get(ast, rev_nodes.items[i]);
        str_t fname = ast_node_text(ast, step->b);
        const shape_member_t *mem = resolve_find_member(&l->check->names, sid, fname);
        if (mem == nullptr || mem->kind != MEMBER_FIELD) {
            lw_fail(l, "missing field '%.*s' in assignment path", STR_ARG(fname));
            return;
        }
        if (!array_push(l->arena, &path, mem->field_index)) {
            l->oom = true;
            return;
        }
        field_ty = check_field_type(l->check, sid, mem->field_index);
        sid = type_shape_id(&l->check->types, field_ty);
    }

    type_id_t val_ty = TYPE_NONE;
    ir_val_t val = lw_lower_effect_rhs(l, node->b, &val_ty, true);
    if (l->oom || l->error != nullptr) {
        return;
    }
    if (field_ty != TYPE_NONE) {
        val = lw_maybe_wrap_sum(l, val, val_ty, field_ty);
    }

    uint32_t path_start = (uint32_t)l->fn->field_paths.len;
    for (size_t i = 0; i < path.len; i++) {
        if (!array_push(l->arena, &l->fn->field_paths, path.items[i])) {
            l->oom = true;
            return;
        }
    }
    ir_inst_t in = {
        .op = IR_FIELD_SET,
        .tok_op = TOK_EOF,
        .type = TYPE_UNIT,
        .aux_type = TYPE_NONE,
        .field_set = {
            .slot = root_slot,
            .path_start = path_start,
            .path_len = (uint32_t)path.len,
            .val = val,
        },
    };
    (void)lw_emit_inst(l, in, false);
    lw_check_shape_path(l, root_slot, path.items, (uint32_t)path.len);
    if (indexed_root) {
        ir_val_t lv = lw_emit_load_slot(l, list_slot, list_ty);
        ir_val_t iv = lw_emit_load_slot(l, idx_slot, idx_ty);
        ir_val_t updated = lw_emit_load_slot(l, root_slot, elem_ty);
        ir_inst_t set_in = {
            .op = IR_LIST_SET,
            .tok_op = TOK_EOF,
            .type = TYPE_UNIT,
            .aux_type = elem_ty,
            .list_set = {
                .list = lv,
                .index = iv,
                .val = updated,
                .index_type = idx_ty,
            },
        };
        (void)lw_emit_inst(l, set_in, false);
    }
}

/* Lowers a `^` return statement, unwinding every active lexical scope first. */
