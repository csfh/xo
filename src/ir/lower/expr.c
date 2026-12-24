/*
 * ir/lower/expr.c - Expression lowering from checked AST to xo IR.
 */

#include "ir/lower/internal.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "modules/loader.h"

ir_val_t lw_lower_expr(lower_t *l, node_id_t id);

static ir_val_t lower_logical_binary(lower_t *l, node_id_t left_id, node_id_t right_id,
                                     bool is_and) {
    ir_val_t lhs = lw_lower_expr(l, left_id);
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
    ir_val_t rhs = lw_lower_expr(l, right_id);
    lw_emit_store_slot(l, tmp, rhs);
    lw_emit_br(l, end_bb);

    l->cur_bb = end_bb;
    return lw_emit_load_slot(l, tmp, TYPE_BOOL);
}

/* Lowers a named shape literal `name{ f: v, ... }`, filling defaults for omitted fields. */

static bool is_fn_type(const lower_t *l, type_id_t id) {
    const type_t *t = type_get(&l->check->types, id);
    return t != nullptr && t->kind == TYPE_KIND_FN;
}

ir_val_t lw_load_capture_arg(lower_t *l, node_id_t fn_node, uint32_t cap_idx,
                             symbol_id_t outer_sym, symbol_id_t root_sym) {
    for (size_t i = 0; i < l->cap_snaps.len; i++) {
        if (l->cap_snaps.items[i].fn_node == fn_node &&
            l->cap_snaps.items[i].cap_idx == cap_idx) {
            ir_slot_id_t slot = l->cap_snaps.items[i].slot;
            return lw_emit_load_slot(l, slot, l->fn->slots.items[slot].type);
        }
    }
    const symbol_t *osym = &l->check->names.symbols.items[outer_sym];
    if (osym->fn == l->inst->key.fn.node && osym->slot.index < l->inst->nslots) {
        return lw_emit_load_slot(l, osym->slot.index, l->inst->slot_types[osym->slot.index]);
    }
    /* Sibling capturing fn: match by root_sym in the caller's own captures. */
    for (size_t c = 0; c < l->info->captures.len; c++) {
        if (l->info->captures.items[c].root_sym == root_sym) {
            ir_slot_id_t cslot = l->info->captures.items[c].slot_index;
            return lw_emit_load_slot(l, cslot, l->inst->slot_types[cslot]);
        }
    }
    lw_fail(l, "missing capture slot %" PRIu32 " for symbol %" PRIu32 " in instance %" PRIu32,
            osym->slot.index, outer_sym, l->inst->id);
    return IR_VAL_NONE;
}

static instance_id_t find_cap_instance(const lower_t *l, node_id_t fn_node) {
    for (size_t i = 0; i < l->check->instances.len; i++) {
        if (l->check->instances.items[i]->key.fn.node == fn_node) {
            return (instance_id_t)i;
        }
    }
    return INSTANCE_NONE;
}

ir_val_t lw_emit_closure_new_for(lower_t *l, instance_id_t target, type_id_t ty) {
    if (target == INSTANCE_NONE || target >= l->check->instances.len) {
        return lw_emit_const_fn(l, ty, INSTANCE_NONE);
    }
    const fn_instance_t *tinst = l->check->instances.items[target];
    const fn_info_t *tinfo = &l->check->names.fns.items[tinst->fn_info];
    if (tinfo->captures.len == 0) {
        return lw_emit_const_fn(l, ty, target);
    }
    uint32_t ncaps = (uint32_t)tinfo->captures.len;
    ir_val_t *vals = arena_alloc(l->arena, ncaps * sizeof *vals);
    if (vals == nullptr) {
        l->oom = true;
        return IR_VAL_NONE;
    }
    for (uint32_t i = 0; i < ncaps; i++) {
        vals[i] = lw_load_capture_arg(l, tinfo->node, i,
                                      tinfo->captures.items[i].outer_sym,
                                      tinfo->captures.items[i].root_sym);
        if (l->oom || l->error != nullptr) {
            return IR_VAL_NONE;
        }
    }
    uint32_t arg_start = (uint32_t)l->fn->args.len;
    for (uint32_t i = 0; i < ncaps; i++) {
        if (!array_push(l->arena, &l->fn->args, vals[i])) {
            l->oom = true;
            return IR_VAL_NONE;
        }
    }
    ir_inst_t in = {
        .op = IR_CLOSURE_NEW,
        .tok_op = TOK_EOF,
        .type = ty,
        .aux_type = TYPE_NONE,
        .closure_new = {
            .target = target,
            .arg_start = arg_start,
            .arg_count = ncaps,
            .kind = IR_ALLOC_NONE,
            .scope_id = UINT32_MAX,
        },
    };
    return lw_emit_inst(l, in, true);
}

/*
 * Whether the function being lowered can build the environment of `target`: it
 * declares it, or captures all that `target` does, as when one closure passes
 * another on.
 */
static bool can_build_closure(const lower_t *l, const fn_info_t *target) {
    if (l->inst->key.fn.node == target->parent_fn) {
        return true;
    }
    for (size_t i = 0; i < target->captures.len; i++) {
        bool found = false;
        for (size_t j = 0; j < l->info->captures.len && !found; j++) {
            found = l->info->captures.items[j].root_sym == target->captures.items[i].root_sym;
        }
        if (!found) {
            return false;
        }
    }
    return true;
}

static ir_val_t lower_fn_value(lower_t *l, node_id_t id, type_id_t ty) {
    if (type_is_closure(&l->check->types, ty)) {
        instance_id_t target = lw_cur_call_target(l, id);
        if (target == INSTANCE_NONE || target >= l->check->instances.len) {
            lw_fail(l, "missing closure target for node #%" PRIu32 " in instance %" PRIu32,
                    id, l->inst->id);
            return IR_VAL_NONE;
        }
        return lw_emit_closure_new_for(l, target, ty);
    }
    node_id_t fn_node = type_fn_node(&l->check->types, ty);
    if (fn_node != NODE_NONE) {
        uint32_t fi = l->check->names.fn_index[fn_node];
        if (fi != UINT32_MAX && l->check->names.fns.items[fi].captures.len > 0) {
            const fn_info_t *tinfo = &l->check->names.fns.items[fi];
            if (can_build_closure(l, tinfo)) {
                instance_id_t target = lw_cur_call_target(l, id);
                if (target == INSTANCE_NONE) {
                    target = find_cap_instance(l, fn_node);
                }
                return lw_emit_closure_new_for(l, target, ty);
            }
        }
    }
    return lw_emit_const_fn(l, ty, INSTANCE_NONE);
}

static ir_val_t lower_symbol_ref(lower_t *l, node_id_t id, symbol_id_t sym_id, type_id_t ty) {
    if (sym_id == SYMBOL_NONE) {
        lw_fail(l, "missing symbol for ident #%" PRIu32, id);
        return IR_VAL_NONE;
    }
    for (size_t i = l->narrow_stack.len; i-- > 0;) {
        if (l->narrow_stack.items[i].sym == sym_id) {
            return lw_emit_load_slot(l, l->narrow_stack.items[i].slot,
                                     l->narrow_stack.items[i].type);
        }
    }
    const symbol_t *sym = &l->check->names.symbols.items[sym_id];
    if (sym->fn_value != NODE_NONE) {
        if (type_is_closure(&l->check->types, ty) || is_fn_type(l, ty)) {
            return lower_fn_value(l, id, ty);
        }
        return lw_emit_const_fn(l, ty, INSTANCE_NONE);
    }
    if (type_is_closure(&l->check->types, ty) &&
        sym->fn == l->inst->key.fn.node && sym->slot.index < l->inst->nslots &&
        is_fn_type(l, l->inst->slot_types[sym->slot.index])) {
        /*
         * A mutable `~` binding or parameter whose slot holds a static
         * `TYPE_KIND_FN` was coerced at this use site to an erased
         * `TYPE_KIND_CLOSURE` (e.g. `~ cb = (t) { ... }; ~ xs = [cb]`).
         * Materialize the closure value from the coerced target instead of
         * emitting a mismatched `load` of the `fn#N` slot.
         */
        return lower_fn_value(l, id, ty);
    }
    if (is_fn_type(l, ty)) {
        /* Parameter or binding holding a capturing TYPE_KIND_FN closure struct. */
        node_id_t fn_node = type_fn_node(&l->check->types, ty);
        uint32_t fi = fn_node != NODE_NONE ? l->check->names.fn_index[fn_node] : UINT32_MAX;
        if (fi != UINT32_MAX && l->check->names.fns.items[fi].captures.len > 0 &&
            sym->fn == l->inst->key.fn.node && sym->slot.index < l->inst->nslots) {
            return lw_emit_load_slot(l, sym->slot.index, ty);
        }
        return lw_emit_const_fn(l, ty, INSTANCE_NONE);
    }
    if (sym->kind == BIND_HASH &&
        (l->check->names.flags[sym->decl] & RESOLVE_F_CONSTANT) != 0) {
        const ast_node_t *decl = ast_get(l->check->ast, sym->decl);
        if (decl == nullptr || decl->kind != AST_BIND_ITEM) {
            lw_fail(l, "invalid '#' constant declaration #%" PRIu32, sym->decl);
            return IR_VAL_NONE;
        }
        type_id_t dummy = TYPE_NONE;
        const ast_t *saved_hole = l->hole_ast;
        l->hole_ast = nullptr;
        ir_val_t cv = lw_lower_const_expr(l, decl->b, TYPE_NONE, &dummy);
        l->hole_ast = saved_hole;
        return cv;
    }
    if (sym->fn != l->inst->key.fn.node || sym->slot.index >= l->inst->nslots) {
        lw_fail(l, "missing slot %" PRIu32 " for symbol %" PRIu32 " in instance %" PRIu32,
             sym->slot.index, sym_id, l->inst->id);
        return IR_VAL_NONE;
    }
    ir_slot_id_t slot = sym->slot.index;
    if (l->use_entry && l->entry_slots != nullptr && l->entry_slots[slot] != UINT32_MAX) {
        slot = l->entry_slots[slot];
    }
    return lw_emit_load_slot(l, slot, ty);
}

static ir_val_t lower_expr(lower_t *l, node_id_t id);

ir_val_t lw_lower_expr(lower_t *l, node_id_t id) {
    node_id_t outer = l->node;
    /* A hole's nodes are in a tree of their own: keep the string's. */
    if (l->hole_ast == nullptr) {
        l->node = id;
    }
    ir_val_t v = lower_expr(l, id);
    l->node = outer;
    return v;
}

static ir_val_t lower_expr(lower_t *l, node_id_t id) {
    const ast_t *ast = lw_cur_ast(l);
    const ast_node_t *node = ast_get(ast, id);
    if (node == nullptr) {
        lw_fail(l, "missing AST node #%" PRIu32, id);
        return IR_VAL_NONE;
    }
    type_id_t ty = lw_cur_type_of(l, id);
    if (ty == TYPE_NONE || type_is_sentinel(ty)) {
        lw_fail(l, "missing checked type for %s (#%" PRIu32 ") in instance %" PRIu32,
             ast_kind_name(node->kind), id, l->inst->id);
        return IR_VAL_NONE;
    }

    switch (node->kind) {
    case AST_NUMBER:
    case AST_TAGGED: {
        literal_val_t val = {0};
        literal_status_t st = type_eval_literal(ast, id, false,
                                                type_is_int(ty) ? ty : TYPE_NONE, &val);
        if (st != LITERAL_OK) {
            lw_fail(l, "failed to evaluate literal at node #%" PRIu32 " (status %d)", id, (int)st);
            return IR_VAL_NONE;
        }
        if (type_is_float(ty)) {
            ir_inst_t in = {.op = IR_CONST_FLOAT, .tok_op = TOK_EOF, .type = ty,
                            .aux_type = TYPE_NONE, .fval = val.f};
            return lw_emit_inst(l, in, true);
        }
        ir_inst_t in = {.op = IR_CONST_INT, .tok_op = TOK_EOF, .type = ty,
                        .aux_type = TYPE_NONE, .ival = val.u};
        return lw_emit_inst(l, in, true);
    }
    case AST_TRUE:
        return lw_emit_const_bool(l, true);
    case AST_FALSE:
        return lw_emit_const_bool(l, false);
    case AST_STRING:
    case AST_BYTES:
    case AST_LOCATOR:
        if (l->hole_ast == nullptr && check_interp_of(l->check, id) != nullptr) {
            return lw_lower_interp_string(l, id);
        }
        return lw_lower_str_literal(l, id);
    case AST_DURATION: {
        int64_t ns = 0;
        if (!type_parse_duration(ast, id, false, &ns)) {
            lw_fail(l, "invalid duration literal at node #%" PRIu32, id);
            return IR_VAL_NONE;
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
    case AST_LIST: {
        node_list_t elems = ast_kids(ast, id);
        ir_val_t *vals = elems.len > 0 ? arena_alloc(l->arena, elems.len * sizeof *vals) : nullptr;
        if (elems.len > 0 && vals == nullptr) {
            l->oom = true;
            return IR_VAL_NONE;
        }
        type_id_t elem_ty = type_list_elem(&l->check->types, ty);
        for (uint32_t i = 0; i < elems.len; i++) {
            type_id_t ety = lw_cur_type_of(l, elems.items[i]);
            vals[i] = lw_lower_expr(l, elems.items[i]);
            if (l->oom || l->error != nullptr) {
                return IR_VAL_NONE;
            }
            vals[i] = lw_maybe_wrap_sum(l, vals[i], ety, elem_ty);
        }
        uint32_t start = (uint32_t)l->fn->args.len;
        for (uint32_t i = 0; i < elems.len; i++) {
            if (!array_push(l->arena, &l->fn->args, vals[i])) {
                l->oom = true;
                return IR_VAL_NONE;
            }
        }
        ir_inst_t in = {
            .op = IR_LIST_NEW,
            .tok_op = TOK_EOF,
            .type = ty,
            .aux_type = TYPE_NONE,
            .list_new = {
                .arg_start = start,
                .arg_count = elems.len,
                .kind = IR_ALLOC_NONE,
                .scope_id = UINT32_MAX,
            },
        };
        return lw_emit_inst(l, in, true);
    }
    case AST_INDEX: {
        ir_val_t base = lw_lower_expr(l, node->a);
        ir_val_t idx = lw_lower_expr(l, node->b);
        if (l->oom || l->error != nullptr) {
            return IR_VAL_NONE;
        }
        type_id_t base_ty = lw_cur_type_of(l, node->a);
        type_id_t idx_ty = lw_cur_type_of(l, node->b);
        ir_inst_t in = {
            .op = (base_ty == TYPE_STR || base_ty == TYPE_BYTES) ? IR_STR_GET : IR_LIST_GET,
            .tok_op = TOK_EOF,
            .type = ty,
            .aux_type = idx_ty,
            .binop = {.lhs = base, .rhs = idx},
        };
        return lw_emit_inst(l, in, true);
    }
    case AST_GROUP:
        return lw_lower_expr(l, node->a);
    case AST_FUNCTION:
        return lower_fn_value(l, id, ty);
    case AST_IDENT:
        return lower_symbol_ref(l, id, lw_cur_symbol_of(l, id), ty);
    case AST_UNARY: {
        node_id_t lit = NODE_NONE;
        if (lw_is_negated_number(ast, id, &lit)) {
            literal_val_t val = {0};
            literal_status_t st = type_eval_literal(ast, lit, true,
                                                    type_is_int(ty) ? ty : TYPE_NONE, &val);
            if (st != LITERAL_OK) {
                lw_fail(l, "failed to evaluate negated literal at node #%" PRIu32, lit);
                return IR_VAL_NONE;
            }
            if (type_is_float(ty)) {
                ir_inst_t in = {.op = IR_CONST_FLOAT, .tok_op = TOK_EOF, .type = ty,
                                .aux_type = TYPE_NONE, .fval = val.f};
                return lw_emit_inst(l, in, true);
            }
            ir_inst_t in = {.op = IR_CONST_INT, .tok_op = TOK_EOF, .type = ty,
                            .aux_type = TYPE_NONE, .ival = val.u};
            return lw_emit_inst(l, in, true);
        }
        ir_val_t operand = lw_lower_expr(l, node->a);
        if (l->oom || l->error != nullptr) {
            return IR_VAL_NONE;
        }
        return lw_emit_unop(l, (token_kind_t)node->op, ty, operand);
    }
    case AST_BINARY: {
        token_kind_t op = (token_kind_t)node->op;
        if (op == TOK_AMP_AMP || op == TOK_PIPE_PIPE) {
            return lower_logical_binary(l, node->a, node->b, op == TOK_AMP_AMP);
        }
        ir_val_t lhs = lw_lower_expr(l, node->a);
        ir_val_t rhs = lw_lower_expr(l, node->b);
        if (l->oom || l->error != nullptr) {
            return IR_VAL_NONE;
        }
        type_id_t op_ty = lw_cur_type_of(l, node->a);
        if (op == TOK_PLUS && (op_ty == TYPE_STR || op_ty == TYPE_BYTES)) {
            uint32_t part_start = (uint32_t)l->fn->str_parts.len;
            ir_str_part_t p0 = {.is_hole = true, .val = lhs, .type = op_ty};
            ir_str_part_t p1 = {.is_hole = true, .val = rhs, .type = op_ty};
            if (!array_push(l->arena, &l->fn->str_parts, p0) ||
                !array_push(l->arena, &l->fn->str_parts, p1)) {
                l->oom = true;
                return IR_VAL_NONE;
            }
            ir_inst_t in = {
                .op = IR_STR_BUILD,
                .tok_op = TOK_EOF,
                .type = op_ty,
                .aux_type = TYPE_NONE,
                .str_build = {
                    .part_start = part_start,
                    .part_count = 2,
                    .kind = IR_ALLOC_NONE,
                    .scope_id = UINT32_MAX,
                },
            };
            return lw_emit_inst(l, in, true);
        }
        return lw_emit_binop(l, op, op_ty, ty, lhs, rhs);
    }
    case AST_CAST: {
        ir_val_t operand = lw_lower_expr(l, node->b);
        if (l->oom || l->error != nullptr) {
            return IR_VAL_NONE;
        }
        type_id_t src = lw_cur_type_of(l, node->b);
        ir_inst_t in = {
            .op = IR_CAST,
            .tok_op = TOK_EOF,
            .type = ty,
            .aux_type = src,
            .unop = {.operand = operand},
        };
        return lw_emit_inst(l, in, true);
    }
    case AST_NAMED_STRUCT:
        return lw_lower_named_struct(l, id, node, ty);
    case AST_OBJECT:
        return lw_lower_object(l, id, ty);
    case AST_FIELD: {
        if ((lw_cur_flags_of(l, id) & RESOLVE_F_MOD_REF) != 0) {
            return lower_symbol_ref(l, id, lw_cur_symbol_of(l, id), ty);
        }
        ir_val_t base = lw_lower_expr(l, node->a);
        if (l->oom || l->error != nullptr) {
            return IR_VAL_NONE;
        }
        type_id_t base_ty = lw_cur_type_of(l, node->a);
        str_t fname = ast_node_text(ast, node->b);
        if ((type_is_list(&l->check->types, base_ty) || type_is_str_like(base_ty)) &&
            str_eq_cstr(fname, "len")) {
            ir_inst_t in = {
                .op = type_is_str_like(base_ty) ? IR_STR_LEN : IR_LIST_LEN,
                .tok_op = TOK_EOF,
                .type = TYPE_I64,
                .aux_type = base_ty,
                .unop = {.operand = base},
            };
            return lw_emit_inst(l, in, true);
        }
        shape_id_t sid = type_shape_id(&l->check->types, base_ty);
        const shape_member_t *mem = resolve_find_member(&l->check->names, sid, fname);
        if (mem == nullptr || mem->kind != MEMBER_FIELD) {
            lw_fail(l, "missing field '%.*s' at node #%" PRIu32, STR_ARG(fname), id);
            return IR_VAL_NONE;
        }
        return lw_emit_field_get(l, base, sid, mem->field_index, ty);
    }
    case AST_RECEIVER: {
        shape_id_t sid = lw_cur_shape_of(l, id);
        ir_val_t self = IR_VAL_NONE;
        if (l->in_post) {
            self = lw_load_result(l);
            sid = type_shape_id(&l->check->types, l->result_type);
        } else {
            self = lw_load_receiver(l, sid);
        }
        if (l->oom || l->error != nullptr || node->a == NODE_NONE) {
            return self;
        }
        str_t fname = ast_node_text(ast, node->a);
        if (l->in_post &&
            (type_is_list(&l->check->types, l->result_type) ||
             type_is_str_like(l->result_type)) &&
            str_eq_cstr(fname, "len")) {
            ir_inst_t in = {
                .op = type_is_str_like(l->result_type) ? IR_STR_LEN : IR_LIST_LEN,
                .tok_op = TOK_EOF,
                .type = TYPE_I64,
                .aux_type = l->result_type,
                .unop = {.operand = self},
            };
            return lw_emit_inst(l, in, true);
        }
        const shape_member_t *mem = resolve_find_member(&l->check->names, sid, fname);
        if (mem == nullptr || mem->kind != MEMBER_FIELD) {
            lw_fail(l, "missing receiver field '%.*s' at node #%" PRIu32, STR_ARG(fname), id);
            return IR_VAL_NONE;
        }
        return lw_emit_field_get(l, self, sid, mem->field_index, ty);
    }
    case AST_CALL: {
        if ((lw_cur_flags_of(l, id) & RESOLVE_F_BUILTIN_PRINT) != 0) {
            node_list_t arg_nodes = ast_kids(ast, id);
            if (arg_nodes.len != 1) {
                lw_fail(l, "invalid arity for builtin print");
                return IR_VAL_NONE;
            }
            ir_val_t arg = lw_lower_expr(l, arg_nodes.items[0]);
            if (l->oom || l->error != nullptr) {
                return IR_VAL_NONE;
            }
            type_id_t aty = lw_cur_type_of(l, arg_nodes.items[0]);
            ir_inst_t in = {
                .op = IR_PRINT,
                .tok_op = TOK_EOF,
                .type = TYPE_UNIT,
                .aux_type = aty,
                .unop = {.operand = arg},
            };
            (void)lw_emit_inst(l, in, false);
            return IR_VAL_NONE;
        }
        if ((lw_cur_flags_of(l, id) & RESOLVE_F_SLEEP_MS) != 0) {
            node_list_t arg_nodes = ast_kids(ast, id);
            if (arg_nodes.len != 1) {
                lw_fail(l, "invalid arity for runtime.sleep_ms");
                return IR_VAL_NONE;
            }
            ir_val_t arg = lw_lower_expr(l, arg_nodes.items[0]);
            if (l->oom || l->error != nullptr) {
                return IR_VAL_NONE;
            }
            ir_inst_t in = {
                .op = IR_SLEEP_MS,
                .tok_op = TOK_EOF,
                .type = TYPE_UNIT,
                .aux_type = TYPE_I64,
                .unop = {.operand = arg},
            };
            (void)lw_emit_inst(l, in, false);
            return IR_VAL_NONE;
        }
        if ((lw_cur_flags_of(l, id) & RESOLVE_F_NOW_MS) != 0) {
            ir_inst_t in = {
                .op = IR_NOW_MS,
                .tok_op = TOK_EOF,
                .type = TYPE_I64,
                .aux_type = TYPE_NONE,
            };
            return lw_emit_inst(l, in, true);
        }
        if ((lw_cur_flags_of(l, id) & RESOLVE_F_MAP_MAKE) != 0) {
            ir_inst_t in = {
                .op = IR_MAP_NEW,
                .tok_op = TOK_EOF,
                .type = ty,
                .aux_type = TYPE_NONE,
                .map_new = {.kind = IR_ALLOC_NONE, .scope_id = UINT32_MAX},
            };
            return lw_emit_inst(l, in, true);
        }
        if ((lw_cur_flags_of(l, id) & RESOLVE_F_RTCALL) != 0) {
            node_list_t arg_nodes = ast_kids(ast, id);
            uint32_t rid = rtcall_find(ast_node_text(ast, ast_get(ast, node->a)->b));
            const rtcall_t *call = rtcall_get(rid);
            if (call == nullptr || arg_nodes.len != call->nargs) {
                lw_fail(l, "invalid runtime call at node #%" PRIu32, id);
                return IR_VAL_NONE;
            }
            ir_inst_t in = {
                .op = IR_RTCALL,
                .tok_op = TOK_EOF,
                .type = ty,
                .aux_type = TYPE_NONE,
                .rtcall = {.id = rid, .nargs = arg_nodes.len},
            };
            for (uint32_t i = 0; i < arg_nodes.len; i++) {
                in.rtcall.args[i] = lw_lower_expr(l, arg_nodes.items[i]);
                if (l->oom || l->error != nullptr) {
                    return IR_VAL_NONE;
                }
            }
            return lw_emit_inst(l, in, call->ret != RTCALL_UNIT);
        }
        if ((lw_cur_flags_of(l, id) & RESOLVE_F_STR_INTRINSIC) != 0) {
            const ast_node_t *scallee = ast_get(ast, node->a);
            str_t mname = scallee != nullptr ? ast_node_text(ast, scallee->b) : STR("");
            node_list_t arg_nodes = ast_kids(ast, id);
            if (str_eq_cstr(mname, "str_slice")) {
                ir_val_t sv = lw_lower_expr(l, arg_nodes.items[0]);
                ir_val_t st = lw_lower_expr(l, arg_nodes.items[1]);
                ir_val_t en = lw_lower_expr(l, arg_nodes.items[2]);
                if (l->oom || l->error != nullptr) return IR_VAL_NONE;
                ir_inst_t in = {
                    .op = IR_STR_SLICE,
                    .tok_op = TOK_EOF,
                    .type = ty,
                    .aux_type = TYPE_STR,
                    .str_slice = {.str = sv, .start = st, .end = en},
                };
                return lw_emit_inst(l, in, true);
            }
            if (str_eq_cstr(mname, "str_to_lower") || str_eq_cstr(mname, "str_to_upper")) {
                ir_val_t sv = lw_lower_expr(l, arg_nodes.items[0]);
                if (l->oom || l->error != nullptr) return IR_VAL_NONE;
                ir_inst_t in = {
                    .op = IR_STR_CASE,
                    .tok_op = TOK_EOF,
                    .type = TYPE_STR,
                    .aux_type = TYPE_STR,
                    .str_alloc = {
                        .a = sv,
                        .b = IR_VAL_NONE,
                        .kind = IR_ALLOC_NONE,
                        .scope_id = UINT32_MAX,
                        .subop = str_eq_cstr(mname, "str_to_upper") ? 1u : 0u,
                    },
                };
                return lw_emit_inst(l, in, true);
            }
            if (str_eq_cstr(mname, "str_repeat")) {
                ir_val_t sv = lw_lower_expr(l, arg_nodes.items[0]);
                ir_val_t nv = lw_lower_expr(l, arg_nodes.items[1]);
                if (l->oom || l->error != nullptr) return IR_VAL_NONE;
                ir_inst_t in = {
                    .op = IR_STR_REPEAT,
                    .tok_op = TOK_EOF,
                    .type = TYPE_STR,
                    .aux_type = TYPE_STR,
                    .str_alloc = {
                        .a = sv,
                        .b = nv,
                        .kind = IR_ALLOC_NONE,
                        .scope_id = UINT32_MAX,
                    },
                };
                return lw_emit_inst(l, in, true);
            }
            if (str_eq_cstr(mname, "str_join")) {
                ir_val_t pv = lw_lower_expr(l, arg_nodes.items[0]);
                ir_val_t sepv = lw_lower_expr(l, arg_nodes.items[1]);
                if (l->oom || l->error != nullptr) return IR_VAL_NONE;
                type_id_t pty = lw_cur_type_of(l, arg_nodes.items[0]);
                ir_inst_t in = {
                    .op = IR_STR_JOIN,
                    .tok_op = TOK_EOF,
                    .type = TYPE_STR,
                    .aux_type = pty,
                    .str_alloc = {
                        .a = pv,
                        .b = sepv,
                        .kind = IR_ALLOC_NONE,
                        .scope_id = UINT32_MAX,
                    },
                };
                return lw_emit_inst(l, in, true);
            }
            if (str_eq_cstr(mname, "str_parse_int") || str_eq_cstr(mname, "str_parse_float")) {
                ir_val_t sv = lw_lower_expr(l, arg_nodes.items[0]);
                if (l->oom || l->error != nullptr) return IR_VAL_NONE;
                ir_inst_t in = {
                    .op = str_eq_cstr(mname, "str_parse_int") ? IR_STR_PARSE_INT
                                                              : IR_STR_PARSE_FLOAT,
                    .tok_op = TOK_EOF,
                    .type = ty,
                    .aux_type = TYPE_STR,
                    .unop = {.operand = sv},
                };
                return lw_emit_inst(l, in, true);
            }
        }
        /* Map method calls (`m.put`, `m.get`, `m.remove`, `m.has`, `m.len`, ...). */
        const ast_node_t *mcallee = ast_get(ast, node->a);
        if (mcallee != nullptr && mcallee->kind == AST_FIELD &&
            (lw_cur_flags_of(l, node->a) & RESOLVE_F_MOD_REF) == 0 &&
            type_is_map(&l->check->types, lw_cur_type_of(l, mcallee->a))) {
            type_id_t mty = lw_cur_type_of(l, mcallee->a);
            const map_sig_t *ms = type_map_sig(&l->check->types, mty);
            ir_val_t mval = lw_lower_expr(l, mcallee->a);
            str_t mname = ast_node_text(ast, mcallee->b);
            node_list_t arg_nodes = ast_kids(ast, id);
            ir_op_t mop = IR_MAP_LEN;
            ir_val_t kval = IR_VAL_NONE;
            ir_val_t vval = IR_VAL_NONE;
            if (str_eq_cstr(mname, "put")) {
                mop = IR_MAP_PUT;
                if (arg_nodes.len >= 2 && ms != nullptr) {
                    type_id_t kty = lw_cur_type_of(l, arg_nodes.items[0]);
                    type_id_t vty = lw_cur_type_of(l, arg_nodes.items[1]);
                    kval = lw_lower_expr(l, arg_nodes.items[0]);
                    vval = lw_lower_expr(l, arg_nodes.items[1]);
                    if (!l->oom && l->error == nullptr) {
                        kval = lw_maybe_wrap_sum(l, kval, kty, ms->key);
                        vval = lw_maybe_wrap_sum(l, vval, vty, ms->val);
                    }
                }
            } else if (str_eq_cstr(mname, "get") || str_eq_cstr(mname, "remove") ||
                       str_eq_cstr(mname, "has") || str_eq_cstr(mname, "hash_key") ||
                       str_eq_cstr(mname, "bucket_index")) {
                if (str_eq_cstr(mname, "get")) {
                    mop = IR_MAP_GET;
                } else if (str_eq_cstr(mname, "remove")) {
                    mop = IR_MAP_REMOVE;
                } else if (str_eq_cstr(mname, "has")) {
                    mop = IR_MAP_HAS;
                } else if (str_eq_cstr(mname, "hash_key")) {
                    mop = IR_MAP_HASH_KEY;
                } else {
                    mop = IR_MAP_BUCKET_INDEX;
                }
                if (arg_nodes.len >= 1 && ms != nullptr) {
                    type_id_t kty = lw_cur_type_of(l, arg_nodes.items[0]);
                    kval = lw_lower_expr(l, arg_nodes.items[0]);
                    if (!l->oom && l->error == nullptr) {
                        kval = lw_maybe_wrap_sum(l, kval, kty, ms->key);
                    }
                }
            } else if (str_eq_cstr(mname, "len")) {
                mop = IR_MAP_LEN;
            } else if (str_eq_cstr(mname, "is_empty")) {
                ir_inst_t len_in = {
                    .op = IR_MAP_LEN,
                    .tok_op = TOK_EOF,
                    .type = TYPE_I64,
                    .aux_type = mty,
                    .map_op = {
                        .map = mval,
                        .key = IR_VAL_NONE,
                        .val = IR_VAL_NONE,
                        .key_type = ms != nullptr ? ms->key : TYPE_NONE,
                        .val_type = ms != nullptr ? ms->val : TYPE_NONE,
                    },
                };
                ir_val_t lval = lw_emit_inst(l, len_in, true);
                ir_val_t zval = lw_emit_inst(l, (ir_inst_t){
                    .op = IR_CONST_INT,
                    .tok_op = TOK_EOF,
                    .type = TYPE_I64,
                    .aux_type = TYPE_NONE,
                    .ival = 0,
                }, true);
                return lw_emit_inst(l, (ir_inst_t){
                    .op = IR_BINOP,
                    .tok_op = TOK_EQ_EQ,
                    .type = TYPE_BOOL,
                    .aux_type = TYPE_I64,
                    .binop = {.lhs = lval, .rhs = zval},
                }, true);
            } else if (str_eq_cstr(mname, "seed")) {
                mop = IR_MAP_SEED;
                if (arg_nodes.len >= 2) {
                    kval = lw_lower_expr(l, arg_nodes.items[0]);
                    vval = lw_lower_expr(l, arg_nodes.items[1]);
                }
            } else if (str_eq_cstr(mname, "keys")) {
                mop = IR_MAP_KEYS;
            } else if (str_eq_cstr(mname, "values")) {
                mop = IR_MAP_VALUES;
            } else if (str_eq_cstr(mname, "entries") || str_eq_cstr(mname, "to_list")) {
                mop = IR_MAP_ENTRIES;
            }
            if (l->oom || l->error != nullptr) {
                return IR_VAL_NONE;
            }
            ir_inst_t in = {
                .op = mop,
                .tok_op = TOK_EOF,
                .type = ty,
                .aux_type = mty,
                .map_op = {
                    .map = mval,
                    .key = kval,
                    .val = vval,
                    .key_type = ms != nullptr ? ms->key : TYPE_NONE,
                    .val_type = ms != nullptr ? ms->val : TYPE_NONE,
                },
            };
            return lw_emit_inst(l, in, true);
        }
        /* Direct `map.make()` call specialized per call site. */
        type_id_t callee_ty = lw_cur_type_of(l, node->a);
        node_id_t callee_fn_node = type_fn_node(&l->check->types, callee_ty);
        if (callee_fn_node != NODE_NONE) {
            uint32_t fi = l->check->names.fn_index[callee_fn_node];
            if (fi != UINT32_MAX && l->check->names.fns.items[fi].is_map_make &&
                ast_kids(ast, id).len == 0) {
                ir_inst_t in = {
                    .op = IR_MAP_NEW,
                    .tok_op = TOK_EOF,
                    .type = ty,
                    .aux_type = TYPE_NONE,
                    .map_new = {.kind = IR_ALLOC_NONE, .scope_id = UINT32_MAX},
                };
                return lw_emit_inst(l, in, true);
            }
        }
        /* Erased closure call: `TYPE_KIND_CLOSURE`. */
        if (type_is_closure(&l->check->types, callee_ty)) {
            ir_val_t callee_val = lw_lower_expr(l, node->a);
            node_list_t arg_nodes = ast_kids(ast, id);
            ir_val_t *vals = arg_nodes.len > 0
                                 ? arena_alloc(l->arena, arg_nodes.len * sizeof *vals)
                                 : nullptr;
            if (arg_nodes.len > 0 && vals == nullptr) {
                l->oom = true;
                return IR_VAL_NONE;
            }
            for (uint32_t i = 0; i < arg_nodes.len; i++) {
                vals[i] = lw_lower_expr(l, arg_nodes.items[i]);
            }
            if (l->oom || l->error != nullptr) {
                return IR_VAL_NONE;
            }
            uint32_t arg_start = (uint32_t)l->fn->args.len;
            for (uint32_t i = 0; i < arg_nodes.len; i++) {
                if (!array_push(l->arena, &l->fn->args, vals[i])) {
                    l->oom = true;
                    return IR_VAL_NONE;
                }
            }
            ir_inst_t in = {
                .op = IR_CALL_INDIRECT,
                .tok_op = TOK_EOF,
                .type = ty,
                .aux_type = callee_ty,
                .call_indirect = {
                    .callee = callee_val,
                    .arg_start = arg_start,
                    .arg_count = arg_nodes.len,
                },
            };
            return lw_emit_inst(l, in, true);
        }
        instance_id_t target = lw_cur_call_target(l, id);
        if (target == INSTANCE_NONE || target >= l->check->instances.len) {
            lw_fail(l, "missing call target for call #%" PRIu32 " in instance %" PRIu32,
                 id, l->inst->id);
            return IR_VAL_NONE;
        }
        const fn_instance_t *tinst = l->check->instances.items[target];
        const fn_info_t *tinfo = &l->check->names.fns.items[tinst->fn_info];
        ir_val_t call_env = IR_VAL_NONE;
        if (tinfo->captures.len > 0) {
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
            if (caller_owns_caps) {
                type_id_t fty = TYPE_NONE;
                for (size_t ti = 0; ti < l->check->types.types.len; ti++) {
                    if (type_fn_node(&l->check->types, (type_id_t)ti) == tinfo->node) {
                        fty = (type_id_t)ti;
                        break;
                    }
                }
                if (fty == TYPE_NONE) {
                    lw_fail(l, "missing function type for capturing fn node #%" PRIu32, tinfo->node);
                    return IR_VAL_NONE;
                }
                call_env = lw_emit_closure_new_for(l, target, fty);
            } else {
                call_env = lw_lower_expr(l, node->a);
            }
            if (l->oom || l->error != nullptr) {
                return IR_VAL_NONE;
            }
        }
        const ast_node_t *callee = ast_get(ast, node->a);
        bool is_method = callee != nullptr &&
                         ((callee->kind == AST_FIELD &&
                           (lw_cur_flags_of(l, node->a) & RESOLVE_F_MOD_REF) == 0) ||
                          (callee->kind == AST_RECEIVER && callee->a != NODE_NONE));
        node_list_t arg_nodes = ast_kids(ast, id);
        uint32_t total = arg_nodes.len + (is_method ? 1u : 0u);
        ir_val_t *vals = total > 0 ? arena_alloc(l->arena, total * sizeof *vals) : nullptr;
        if (total > 0 && vals == nullptr) {
            l->oom = true;
            return IR_VAL_NONE;
        }
        uint32_t base = 0;
        if (is_method) {
            if (callee->kind == AST_RECEIVER) {
                vals[0] = l->in_post ? lw_load_result(l)
                                     : lw_load_receiver(l, lw_cur_shape_of(l, node->a));
            } else {
                vals[0] = lw_lower_expr(l, callee->a);
            }
            base = 1;
        }
        for (uint32_t i = 0; i < arg_nodes.len; i++) {
            vals[base + i] = lw_lower_expr(l, arg_nodes.items[i]);
        }
        if (l->oom || l->error != nullptr) {
            return IR_VAL_NONE;
        }
        uint32_t arg_start = (uint32_t)l->fn->args.len;
        for (uint32_t i = 0; i < total; i++) {
            if (!array_push(l->arena, &l->fn->args, vals[i])) {
                l->oom = true;
                return IR_VAL_NONE;
            }
        }
        ir_inst_t in = {
            .op = IR_CALL,
            .tok_op = TOK_EOF,
            .type = ty,
            .aux_type = TYPE_NONE,
            .call = {
                .target = target,
                .arg_start = arg_start,
                .arg_count = total,
                .env = call_env,
            },
        };
        return lw_emit_inst(l, in, true);
    }
    case AST_TUPLE: {
        node_list_t elems = ast_kids(ast, id);
        ir_val_t *vals = elems.len > 0 ? arena_alloc(l->arena, elems.len * sizeof *vals) : nullptr;
        if (elems.len > 0 && vals == nullptr) {
            l->oom = true;
            return IR_VAL_NONE;
        }
        for (uint32_t i = 0; i < elems.len; i++) {
            vals[i] = lw_lower_expr(l, elems.items[i]);
        }
        if (l->oom || l->error != nullptr) {
            return IR_VAL_NONE;
        }
        uint32_t arg_start = (uint32_t)l->fn->args.len;
        for (uint32_t i = 0; i < elems.len; i++) {
            if (!array_push(l->arena, &l->fn->args, vals[i])) {
                l->oom = true;
                return IR_VAL_NONE;
            }
        }
        ir_inst_t in = {
            .op = IR_TUPLE_INIT,
            .tok_op = TOK_EOF,
            .type = ty,
            .aux_type = TYPE_NONE,
            .struct_init = {.shape = SHAPE_NONE, .arg_start = arg_start, .arg_count = elems.len},
        };
        return lw_emit_inst(l, in, true);
    }
    case AST_TUPLE_INDEX: {
        type_id_t base_ty = lw_cur_type_of(l, node->a);
        ir_val_t base = lw_lower_expr(l, node->a);
        if (l->oom || l->error != nullptr) {
            return IR_VAL_NONE;
        }
        ir_inst_t in = {
            .op = IR_TUPLE_GET,
            .tok_op = TOK_EOF,
            .type = ty,
            .aux_type = base_ty,
            .field_get = {.base = base, .shape = SHAPE_NONE, .field_index = node->aux_token},
        };
        return lw_emit_inst(l, in, true);
    }
    default:
        lw_fail(l, "unsupported expression %s (#%" PRIu32 ")", ast_kind_name(node->kind), id);
        return IR_VAL_NONE;
    }
}

