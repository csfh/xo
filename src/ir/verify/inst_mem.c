/*
 * ir/verify/inst_mem.c - Heap allocation, list, and string-build
 * instruction verification for xo IR.
 */

#include "ir/verify/internal.h"

#include <inttypes.h>

bool ir_verify_inst_mem(const ir_module_t *mod, const ir_fn_t *fn, ir_block_id_t b,
                        const ir_inst_t *in, const ir_block_id_t *def_bb,
                        const type_id_t *val_ty, diag_array_t *diags,
                        bool *produces_val, bool *ok) {
    switch (in->op) {
    case IR_ALLOC:
        if (in->type == TYPE_NONE || in->type == TYPE_UNIT ||
            type_is_sentinel(in->type)) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " alloc has invalid type", fn->id);
            *ok = false;
        }
        if (!ir_verify_alloc_placement(in->alloc.kind, in->alloc.scope_id)) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " alloc has invalid placement", fn->id);
            *ok = false;
        }
        break;
    case IR_LIST_NEW: {
        type_id_t elem = type_list_elem(mod->types, in->type);
        if (elem == TYPE_NONE ||
            !ir_verify_alloc_placement(in->list_new.kind, in->list_new.scope_id) ||
            in->list_new.arg_start > fn->args.len ||
            in->list_new.arg_count > fn->args.len - in->list_new.arg_start) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " list.new invalid type, placement, or args", fn->id);
            *ok = false;
            break;
        }
        for (uint32_t k = 0; k < in->list_new.arg_count; k++) {
            ir_val_t ev = fn->args.items[in->list_new.arg_start + k];
            if (!ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, ev, elem, diags, "list.new")) {
                *ok = false;
            }
        }
        break;
    }
    case IR_LIST_LEN:
        if (in->type != TYPE_I64 || !type_is_list(mod->types, in->aux_type) ||
            !ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->unop.operand, in->aux_type,
                           diags, "list.len")) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " list.len invalid operand or type", fn->id);
            *ok = false;
        }
        break;
    case IR_LIST_GET: {
        if (in->binop.lhs >= fn->nvalues || def_bb[in->binop.lhs] != b ||
            !type_is_list(mod->types, val_ty[in->binop.lhs]) ||
            type_list_elem(mod->types, val_ty[in->binop.lhs]) != in->type) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " list.get invalid list or element type", fn->id);
            *ok = false;
        }
        if (!type_is_int(in->aux_type) ||
            !ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->binop.rhs, in->aux_type, diags,
                           "list.get idx")) {
            *ok = false;
        }
        break;
    }
    case IR_LIST_SET: {
        *produces_val = false;
        if (in->list_set.list >= fn->nvalues || def_bb[in->list_set.list] != b ||
            !type_is_list(mod->types, val_ty[in->list_set.list]) ||
            type_list_elem(mod->types, val_ty[in->list_set.list]) != in->aux_type) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " list.set invalid list or element type", fn->id);
            *ok = false;
        }
        if (!type_is_int(in->list_set.index_type) ||
            !ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->list_set.index,
                           in->list_set.index_type, diags, "list.set idx") ||
            !ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->list_set.val,
                           in->aux_type, diags, "list.set val")) {
            *ok = false;
        }
        break;
    }
    case IR_LIST_PUSH:
        *produces_val = false;
        if (in->binop.lhs >= fn->nvalues || def_bb[in->binop.lhs] != b ||
            !type_is_list(mod->types, val_ty[in->binop.lhs]) ||
            type_list_elem(mod->types, val_ty[in->binop.lhs]) != in->aux_type) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " list.push invalid list or element type", fn->id);
            *ok = false;
        }
        if (!ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->binop.rhs, in->aux_type, diags,
                           "list.push val")) {
            *ok = false;
        }
        break;
    case IR_LIST_RESERVE:
        *produces_val = false;
        if (in->binop.lhs >= fn->nvalues || def_bb[in->binop.lhs] != b ||
            !type_is_list(mod->types, val_ty[in->binop.lhs]) ||
            type_list_elem(mod->types, val_ty[in->binop.lhs]) != in->aux_type) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " list.reserve invalid list or element type", fn->id);
            *ok = false;
        }
        if (!ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->binop.rhs, TYPE_I64, diags,
                           "list.reserve cap")) {
            *ok = false;
        }
        break;
    case IR_STR_BUILD: {
        if (in->type != TYPE_STR ||
            !ir_verify_alloc_placement(in->str_build.kind, in->str_build.scope_id) ||
            in->str_build.part_start > fn->str_parts.len ||
            in->str_build.part_count > fn->str_parts.len - in->str_build.part_start) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " str.build invalid type, placement, or parts", fn->id);
            *ok = false;
            break;
        }
        for (uint32_t k = 0; k < in->str_build.part_count; k++) {
            ir_str_part_t p = fn->str_parts.items[in->str_build.part_start + k];
            if (!p.is_hole) {
                if (p.str_id >= mod->strings.len) {
                    ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " str.build bad str id %" PRIu32, fn->id, p.str_id);
                    *ok = false;
                }
            } else {
                if (!ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, p.val, p.type, diags,
                                   "str.build hole")) {
                    *ok = false;
                }
            }
        }
        break;
    }
    case IR_CLOSURE_NEW: {
        const type_t *t = type_get(mod->types, in->type);
        if (t == nullptr || (t->kind != TYPE_KIND_CLOSURE && t->kind != TYPE_KIND_FN) ||
            in->closure_new.target >= mod->fns.len ||
            !ir_verify_alloc_placement(in->closure_new.kind, in->closure_new.scope_id) ||
            in->closure_new.arg_start > fn->args.len ||
            in->closure_new.arg_count > fn->args.len - in->closure_new.arg_start) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " closure.new invalid type, target, placement, or args", fn->id);
            *ok = false;
            break;
        }
        const ir_fn_t *callee = &mod->fns.items[in->closure_new.target];
        if (in->closure_new.arg_count != callee->ncaptures) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " closure.new capture count mismatch for fn %" PRIu32,
                      fn->id, callee->id);
            *ok = false;
            break;
        }
        for (uint32_t k = 0; k < in->closure_new.arg_count; k++) {
            ir_val_t av = fn->args.items[in->closure_new.arg_start + k];
            type_id_t ct = callee->slots.items[callee->captures[k]].type;
            if (!ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, av, ct, diags,
                                         "closure.new cap")) {
                *ok = false;
            }
        }
        break;
    }
    default:
        return false;
    }
    return true;
}
