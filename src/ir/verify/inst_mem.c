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
    case IR_MAP_NEW: {
        const map_sig_t *ms = type_map_sig(mod->types, in->type);
        if (ms == nullptr || type_is_sentinel(ms->key) || type_is_sentinel(ms->val) ||
            ms->key == TYPE_NONE || ms->val == TYPE_NONE ||
            ms->key == TYPE_UNIT || ms->val == TYPE_UNIT ||
            !ir_verify_alloc_placement(in->map_new.kind, in->map_new.scope_id)) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " map.new invalid type or placement", fn->id);
            *ok = false;
        }
        break;
    }
    case IR_MAP_PUT:
    case IR_MAP_GET:
    case IR_MAP_REMOVE:
    case IR_MAP_HAS:
    case IR_MAP_LEN:
    case IR_MAP_SEED:
    case IR_MAP_HASH_KEY:
    case IR_MAP_BUCKET_INDEX:
    case IR_MAP_KEYS:
    case IR_MAP_VALUES:
    case IR_MAP_ENTRIES: {
        const map_sig_t *ms = type_map_sig(mod->types, in->aux_type);
        if (ms == nullptr || in->map_op.key_type != ms->key || in->map_op.val_type != ms->val) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " map op %" PRIu32 " invalid map aux_type", fn->id, (uint32_t)in->op);
            *ok = false;
            break;
        }
        if (!ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->map_op.map, in->aux_type,
                                     diags, "map receiver")) {
            *ok = false;
        }
        switch (in->op) {
        case IR_MAP_PUT:
            if (in->type != in->aux_type) {
                ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                          " map.put result type mismatch", fn->id);
                *ok = false;
            }
            if (!ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->map_op.key, ms->key,
                                         diags, "map.put key") ||
                !ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->map_op.val, ms->val,
                                         diags, "map.put val")) {
                *ok = false;
            }
            break;
        case IR_MAP_GET:
        case IR_MAP_REMOVE:
            if (!type_is_option(mod->types, in->type) ||
                type_option_elem(mod->types, in->type) != ms->val ||
                in->map_op.val != IR_VAL_NONE) {
                ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                          " map.get/remove invalid type or operands", fn->id);
                *ok = false;
            }
            if (!ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->map_op.key, ms->key,
                                         diags, "map.get/remove key")) {
                *ok = false;
            }
            break;
        case IR_MAP_HAS:
        case IR_MAP_HASH_KEY:
        case IR_MAP_BUCKET_INDEX: {
            type_id_t want_ret = in->op == IR_MAP_HAS
                                     ? TYPE_BOOL
                                     : (in->op == IR_MAP_HASH_KEY ? TYPE_UI64 : TYPE_I64);
            if (in->type != want_ret || in->map_op.val != IR_VAL_NONE) {
                ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                          " map query invalid result type or operands", fn->id);
                *ok = false;
            }
            if (!ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->map_op.key, ms->key,
                                         diags, "map query key")) {
                *ok = false;
            }
            break;
        }
        case IR_MAP_LEN:
            if (in->type != TYPE_I64 || in->map_op.key != IR_VAL_NONE ||
                in->map_op.val != IR_VAL_NONE) {
                ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                          " map.len invalid type or operands", fn->id);
                *ok = false;
            }
            break;
        case IR_MAP_SEED: {
            const result_sig_t *rs = type_result_sig(mod->types, in->type);
            if (rs == nullptr || rs->ok != in->aux_type || rs->err != TYPE_STR) {
                ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                          " map.seed invalid result type", fn->id);
                *ok = false;
            }
            if (!ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->map_op.key, TYPE_UI64,
                                         diags, "map.seed k0") ||
                !ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->map_op.val, TYPE_UI64,
                                         diags, "map.seed k1")) {
                *ok = false;
            }
            break;
        }
        case IR_MAP_KEYS:
            if (!type_is_list(mod->types, in->type) ||
                type_list_elem(mod->types, in->type) != ms->key ||
                in->map_op.key != IR_VAL_NONE || in->map_op.val != IR_VAL_NONE) {
                ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                          " map.keys invalid type or operands", fn->id);
                *ok = false;
            }
            break;
        case IR_MAP_VALUES:
            if (!type_is_list(mod->types, in->type) ||
                type_list_elem(mod->types, in->type) != ms->val ||
                in->map_op.key != IR_VAL_NONE || in->map_op.val != IR_VAL_NONE) {
                ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                          " map.values invalid type or operands", fn->id);
                *ok = false;
            }
            break;
        case IR_MAP_ENTRIES: {
            const tuple_sig_t *ts = type_is_list(mod->types, in->type)
                                        ? type_tuple_sig(mod->types,
                                                         type_list_elem(mod->types, in->type))
                                        : nullptr;
            if (ts == nullptr || ts->nelems != 2 || ts->elems[0] != ms->key ||
                ts->elems[1] != ms->val || in->map_op.key != IR_VAL_NONE ||
                in->map_op.val != IR_VAL_NONE) {
                ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                          " map.entries invalid type or operands", fn->id);
                *ok = false;
            }
            break;
        }
        default:
            break;
        }
        break;
    }
    case IR_STR_BUILD: {
        if (!type_is_str_like(in->type) ||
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
    case IR_STR_LEN: {
        if (in->type != TYPE_I64 || !type_is_str_like(in->aux_type) ||
            !ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->unop.operand, in->aux_type,
                                     diags, "str.len")) {
            *ok = false;
        }
        break;
    }
    case IR_STR_GET: {
        type_id_t lhs_ty = in->binop.lhs < fn->nvalues ? val_ty[in->binop.lhs] : TYPE_NONE;
        if (in->type != TYPE_UI8 || !type_is_int(in->aux_type) ||
            (lhs_ty != TYPE_STR && lhs_ty != TYPE_BYTES) ||
            !ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->binop.lhs, lhs_ty, diags,
                                     "str.get str") ||
            !ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->binop.rhs, in->aux_type,
                                     diags, "str.get idx")) {
            *ok = false;
        }
        break;
    }
    case IR_STR_SLICE: {
        const result_sig_t *rs = type_result_sig(mod->types, in->type);
        if (rs == nullptr || rs->ok != TYPE_STR || rs->err != TYPE_STR ||
            !ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->str_slice.str, TYPE_STR,
                                     diags, "str.slice str") ||
            !ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->str_slice.start, TYPE_I64,
                                     diags, "str.slice start") ||
            !ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->str_slice.end, TYPE_I64,
                                     diags, "str.slice end")) {
            *ok = false;
        }
        break;
    }
    case IR_STR_CASE: {
        if (in->type != TYPE_STR ||
            !ir_verify_alloc_placement(in->str_alloc.kind, in->str_alloc.scope_id) ||
            !ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->str_alloc.a, TYPE_STR, diags,
                                     "str.case")) {
            *ok = false;
        }
        break;
    }
    case IR_STR_REPEAT: {
        if (in->type != TYPE_STR ||
            !ir_verify_alloc_placement(in->str_alloc.kind, in->str_alloc.scope_id) ||
            !ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->str_alloc.a, TYPE_STR, diags,
                                     "str.repeat str") ||
            !ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->str_alloc.b, TYPE_I64, diags,
                                     "str.repeat count")) {
            *ok = false;
        }
        break;
    }
    case IR_STR_JOIN: {
        if (in->type != TYPE_STR || !type_is_list(mod->types, in->aux_type) ||
            type_list_elem(mod->types, in->aux_type) != TYPE_STR ||
            !ir_verify_alloc_placement(in->str_alloc.kind, in->str_alloc.scope_id) ||
            !ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->str_alloc.a, in->aux_type,
                                     diags, "str.join parts") ||
            !ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->str_alloc.b, TYPE_STR, diags,
                                     "str.join sep")) {
            *ok = false;
        }
        break;
    }
    case IR_STR_PARSE_INT:
    case IR_STR_PARSE_FLOAT: {
        const result_sig_t *rs = type_result_sig(mod->types, in->type);
        type_id_t want_ok = in->op == IR_STR_PARSE_INT ? TYPE_I64 : TYPE_F64;
        if (rs == nullptr || rs->ok != want_ok || rs->err != TYPE_STR ||
            !ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->unop.operand, TYPE_STR, diags,
                                     "str.parse")) {
            *ok = false;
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
