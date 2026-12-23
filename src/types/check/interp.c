/*
 * types/check/interp.c - Type checking for interpolated rich strings.
 */

#include "types/check/internal.h"

#include <inttypes.h>

/* Type-checks an interpolated rich string's holes against the current instance. */
type_id_t ck_check_interp_string(checker_t *k, node_id_t id) {
    const ast_node_t *snode = ast_get(k->c->ast, id);
    type_id_t res_ty = (snode != nullptr && snode->kind == AST_BYTES)
                           ? TYPE_BYTES
                           : ((snode != nullptr && snode->kind == AST_LOCATOR) ? TYPE_LOCATOR
                                                                               : TYPE_STR);
    const interp_info_t *info = k->c->names.interp_of != nullptr
                                    ? k->c->names.interp_of[id]
                                    : nullptr;
    if (info == nullptr) {
        return res_ty;
    }
    interp_instance_t *inst_info = arena_new(k->c->arena, interp_instance_t);
    if (inst_info == nullptr) {
        ck_set_oom(k);
        return res_ty;
    }
    inst_info->nholes = info->npieces;
    if (info->npieces > 0) {
        inst_info->holes = arena_alloc_zeroed(k->c->arena, info->npieces * sizeof *inst_info->holes);
        if (inst_info->holes == nullptr) {
            ck_set_oom(k);
            return res_ty;
        }
    }
    fn_instance_t *inst = k->inst;
    if (inst->interp_types == nullptr) {
        inst->interp_types = arena_alloc_zeroed(k->c->arena,
                                                inst->count * sizeof *inst->interp_types);
        if (inst->interp_types == nullptr) {
            ck_set_oom(k);
            return res_ty;
        }
    }
    if (id >= inst->lo && id - inst->lo < inst->count) {
        inst->interp_types[id - inst->lo] = inst_info;
    }

    for (uint32_t i = 0; i < info->npieces && !k->c->oom; i++) {
        const interp_piece_t *p = &info->pieces[i];
        interp_hole_types_t *ht = &inst_info->holes[i];
        if (!p->is_hole || p->hole_expr == NODE_NONE) {
            continue;
        }
        size_t hn = p->hole_ast.nodes.len;
        ht->count = (uint32_t)hn;
        ht->types = ck_alloc_u32(k->c->arena, hn);
        ht->targets = ck_alloc_u32(k->c->arena, hn);
        if (ht->types == nullptr || ht->targets == nullptr) {
            ck_set_oom(k);
            return res_ty;
        }
        ck_fill_u32(ht->types, hn, TYPE_NONE);
        ck_fill_u32(ht->targets, hn, INSTANCE_NONE);

        const ast_t *saved_ast = k->c->ast;
        symbol_id_t *saved_sym = k->c->names.symbol_of;
        shape_id_t *saved_shape = k->c->names.shape_of;
        uint32_t *saved_mem = k->c->names.member_of;
        uint32_t *saved_scope = k->c->names.scope_of;
        interp_info_t **saved_interp = k->c->names.interp_of;
        uint16_t *saved_flags = k->c->names.flags;
        node_id_t saved_lo = inst->lo;
        uint32_t saved_count = inst->count;
        type_id_t *saved_types = inst->types;
        instance_id_t *saved_targets = inst->targets;
        diag_array_t saved_diags = inst->diags;
        bool saved_in_hole = k->in_hole;

        if (!saved_in_hole) {
            k->main_ast = saved_ast;
            k->main_symbol_of = saved_sym;
            k->main_shape_of = saved_shape;
            k->main_member_of = saved_mem;
            k->main_scope_of = saved_scope;
            k->main_interp_of = saved_interp;
            k->main_flags = saved_flags;
            k->in_hole = true;
        }

        diag_array_t hole_diags = {0};
        k->c->ast = &p->hole_ast;
        k->c->names.symbol_of = p->symbol_of;
        k->c->names.shape_of = p->shape_of;
        k->c->names.member_of = p->member_of;
        k->c->names.scope_of = p->scope_of;
        k->c->names.interp_of = arena_alloc_zeroed(k->c->arena, hn * sizeof *k->c->names.interp_of);
        k->c->names.flags = p->flags;
        inst->lo = 0;
        inst->count = (uint32_t)hn;
        inst->types = ht->types;
        inst->targets = ht->targets;
        inst->diags = hole_diags;

        type_id_t hty = ck_check_expr(k, p->hole_expr);
        ht->expr_type = hty;
        if (hty == TYPE_UNKNOWN) {
            ck_saw_unknown(k);
        } else if (hty == TYPE_UNIT) {
            REPORT(k, p->hole_expr, "cannot interpolate a value of type unit");
        } else if (hty != TYPE_ERROR) {
            const type_t *t = type_get(&k->c->types, hty);
            if (t != nullptr && (t->kind == TYPE_KIND_FN || t->kind == TYPE_KIND_CLOSURE ||
                                 t->kind == TYPE_KIND_FN_PENDING)) {
                REPORT(k, p->hole_expr, "cannot interpolate a function value");
            } else if (t != nullptr && t->kind == TYPE_KIND_TASK) {
                REPORT(k, p->hole_expr, "cannot interpolate a task handle");
            } else if (!ck_is_printable_type(&k->c->types, hty)) {
                char buf[128];
                REPORT(k, p->hole_expr, "cannot interpolate a value of type %s",
                       type_name(&k->c->types, hty, buf, sizeof buf));
            }
        }
        hole_diags = inst->diags;

        k->c->ast = saved_ast;
        k->c->names.symbol_of = saved_sym;
        k->c->names.shape_of = saved_shape;
        k->c->names.member_of = saved_mem;
        k->c->names.scope_of = saved_scope;
        k->c->names.interp_of = saved_interp;
        k->c->names.flags = saved_flags;
        inst->lo = saved_lo;
        inst->count = saved_count;
        inst->types = saved_types;
        inst->targets = saved_targets;
        inst->diags = saved_diags;
        k->in_hole = saved_in_hole;

        for (size_t d = 0; d < hole_diags.len; d++) {
            diag_t dg = hole_diags.items[d];
            dg.offset += p->offset;
            if (dg.line == 1) {
                dg.col += p->col > 0 ? p->col - 1 : 0;
            }
            dg.line += p->line > 0 ? p->line - 1 : 0;
            if (!array_push(k->c->arena, &inst->diags, dg)) {
                ck_set_oom(k);
                return res_ty;
            }
        }
    }
    return res_ty;
}

/* The type of expression `id`, without recording it. */
