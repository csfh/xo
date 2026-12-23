/*
 * ir/lower/interp.c - Interpolated string lowering into IR_STR_BUILD.
 */

#include "ir/lower/internal.h"

/* Lowers an interpolated rich string into `IR_STR_BUILD`. */
ir_val_t lw_lower_interp_string(lower_t *l, node_id_t id) {
    const interp_info_t *info = check_interp_of(l->check, id);
    const interp_instance_t *inst_info = check_interp_instance(l->check, l->inst->id, id);
    if (info == nullptr || inst_info == nullptr) {
        lw_fail(l, "missing interpolation info for string #%" PRIu32, id);
        return IR_VAL_NONE;
    }
    ir_str_part_t *parts = info->npieces > 0
                               ? arena_alloc_zeroed(l->arena, info->npieces * sizeof *parts)
                               : nullptr;
    if (info->npieces > 0 && parts == nullptr) {
        l->oom = true;
        return IR_VAL_NONE;
    }
    for (uint32_t i = 0; i < info->npieces && !l->oom && l->error == nullptr; i++) {
        const interp_piece_t *p = &info->pieces[i];
        if (!p->is_hole) {
            uint32_t sid = lw_intern_string(l, p->text);
            parts[i] = (ir_str_part_t){.is_hole = false, .str_id = sid};
            continue;
        }
        const interp_hole_types_t *ht = &inst_info->holes[i];
        const ast_t *saved_ast = l->hole_ast;
        const symbol_id_t *saved_sym = l->hole_symbols;
        const shape_id_t *saved_shape = l->hole_shapes;
        const uint16_t *saved_flags = l->hole_flags;
        const type_id_t *saved_types = l->hole_types;
        const instance_id_t *saved_targets = l->hole_targets;
        uint32_t saved_count = l->hole_count;

        l->hole_ast = &p->hole_ast;
        l->hole_symbols = p->symbol_of;
        l->hole_shapes = p->shape_of;
        l->hole_flags = p->flags;
        l->hole_types = ht->types;
        l->hole_targets = ht->targets;
        l->hole_count = ht->count;

        ir_val_t hv = lw_lower_expr(l, p->hole_expr);

        l->hole_ast = saved_ast;
        l->hole_symbols = saved_sym;
        l->hole_shapes = saved_shape;
        l->hole_flags = saved_flags;
        l->hole_types = saved_types;
        l->hole_targets = saved_targets;
        l->hole_count = saved_count;

        parts[i] = (ir_str_part_t){.is_hole = true, .val = hv, .type = ht->expr_type};
    }
    if (l->oom || l->error != nullptr) {
        return IR_VAL_NONE;
    }
    uint32_t start = (uint32_t)l->fn->str_parts.len;
    for (uint32_t i = 0; i < info->npieces; i++) {
        if (!array_push(l->arena, &l->fn->str_parts, parts[i])) {
            l->oom = true;
            return IR_VAL_NONE;
        }
    }
    const ast_node_t *snode = ast_get(l->check->ast, id);
    type_id_t res_ty = (snode != nullptr && snode->kind == AST_BYTES)
                           ? TYPE_BYTES
                           : ((snode != nullptr && snode->kind == AST_LOCATOR) ? TYPE_LOCATOR
                                                                               : TYPE_STR);
    ir_inst_t in = {
        .op = IR_STR_BUILD,
        .tok_op = TOK_EOF,
        .type = res_ty,
        .aux_type = TYPE_NONE,
        .str_build = {
            .part_start = start,
            .part_count = info->npieces,
            .kind = IR_ALLOC_NONE,
            .scope_id = UINT32_MAX,
        },
    };
    return lw_emit_inst(l, in, true);
}

/* Computes the type of a `#` constant expression directly from the AST. */
