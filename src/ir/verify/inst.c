/*
 * ir/verify/inst.c - Per-instruction structural, type, and def-before-use
 * verification for xo IR.
 */

#include "ir/verify/internal.h"

#include <inttypes.h>

bool ir_verify_inst(const ir_module_t *mod, const ir_fn_t *fn, ir_block_id_t b,
                    const ir_inst_t *in, ir_block_id_t *def_bb, type_id_t *val_ty,
                    uint32_t *seen_values, diag_array_t *diags) {
    bool ok = true;
    bool produces_val = true;
    switch (in->op) {
    case IR_CONST_INT:
        if (!type_is_int(in->type) && in->type != TYPE_DURATION) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " const.int has non-integer type", fn->id);
            ok = false;
        }
        break;
    case IR_CONST_FLOAT:
        if (!type_is_float(in->type)) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " const.float has non-float type", fn->id);
            ok = false;
        }
        break;
    case IR_CONST_BOOL:
        if (in->type != TYPE_BOOL) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " const.bool must have type bool", fn->id);
            ok = false;
        }
        break;
    case IR_CONST_STR:
        if (!type_is_str_like(in->type) || in->str_id >= mod->strings.len) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " const.str invalid type or pool id %" PRIu32, fn->id, in->str_id);
            ok = false;
        }
        break;
    case IR_CONST_UNIT:
        if (in->type != TYPE_UNIT) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " const.unit must have type unit", fn->id);
            ok = false;
        }
        break;
    case IR_CONST_FN: {
        const type_t *t = type_get(mod->types, in->type);
        if (t == nullptr || (t->kind != TYPE_KIND_FN && t->kind != TYPE_KIND_CLOSURE)) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " const.fn must have function or closure type", fn->id);
            ok = false;
        }
        if (in->fn_ref.target != INSTANCE_NONE && in->fn_ref.target >= mod->fns.len) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " const.fn target %" PRIu32 " out of bounds", fn->id, in->fn_ref.target);
            ok = false;
        }
        break;
    }
    case IR_ALLOC:
    case IR_LIST_NEW:
    case IR_LIST_LEN:
    case IR_LIST_GET:
    case IR_LIST_SET:
    case IR_LIST_PUSH:
    case IR_LIST_RESERVE:
    case IR_MAP_NEW:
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
    case IR_MAP_ENTRIES:
    case IR_STR_BUILD:
    case IR_STR_LEN:
    case IR_STR_GET:
    case IR_STR_SLICE:
    case IR_STR_CASE:
    case IR_STR_REPEAT:
    case IR_STR_JOIN:
    case IR_STR_PARSE_INT:
    case IR_STR_PARSE_FLOAT:
    case IR_CLOSURE_NEW:
        (void)ir_verify_inst_mem(mod, fn, b, in, def_bb, val_ty, diags, &produces_val, &ok);
        break;
    case IR_RETAIN:
    case IR_RELEASE:
        produces_val = false;
        if (!ir_type_is_rc_capable(mod, in->aux_type)) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " retain/release on non-RC-capable type", fn->id);
            ok = false;
        }
        if (!ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->unop.operand, in->aux_type,
                           diags, in->op == IR_RETAIN ? "retain" : "release")) {
            ok = false;
        }
        break;
    case IR_RELEASE_SLOT:
        produces_val = false;
        if (in->slot_op.slot >= fn->slots.len ||
            !ir_type_is_rc_capable(mod, fn->slots.items[in->slot_op.slot].type)) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " release.slot invalid slot or type", fn->id);
            ok = false;
        }
        break;
    case IR_PTR_LOAD:
        if (in->type == TYPE_NONE || in->type == TYPE_UNIT ||
            type_is_sentinel(in->type)) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " ptr.load has invalid type", fn->id);
            ok = false;
        }
        if (!ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->unop.operand, in->type, diags,
                           "ptr.load")) {
            ok = false;
        }
        break;
    case IR_PTR_STORE:
        produces_val = false;
        if (in->aux_type == TYPE_NONE || in->aux_type == TYPE_UNIT ||
            type_is_sentinel(in->aux_type)) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " ptr.store has invalid type", fn->id);
            ok = false;
        }
        if (!ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->binop.lhs, in->aux_type, diags,
                           "ptr.store ptr") ||
            !ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->binop.rhs, in->aux_type, diags,
                           "ptr.store val")) {
            ok = false;
        }
        break;
    case IR_LOAD_SLOT:
        if (in->slot_op.slot >= fn->slots.len) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " load slot %" PRIu32 " out of bounds", fn->id, in->slot_op.slot);
            ok = false;
        } else {
            type_id_t st = fn->slots.items[in->slot_op.slot].type;
            if (st == TYPE_NONE || st == TYPE_UNIT || type_is_sentinel(st) ||
                st != in->type) {
                ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                          " load slot %" PRIu32 " type mismatch", fn->id, in->slot_op.slot);
                ok = false;
            }
        }
        break;
    case IR_STORE_SLOT:
        produces_val = false;
        if (in->slot_op.slot >= fn->slots.len) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " store slot %" PRIu32 " out of bounds", fn->id, in->slot_op.slot);
            ok = false;
        } else {
            type_id_t st = fn->slots.items[in->slot_op.slot].type;
            if (!ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->slot_op.val, st, diags,
                               "store")) {
                ok = false;
            }
        }
        break;
    case IR_TUPLE_INIT: {
        const tuple_sig_t *ts = type_tuple_sig(mod->types, in->type);
        if (ts == nullptr || in->struct_init.arg_count != ts->nelems ||
            in->struct_init.arg_start > fn->args.len ||
            in->struct_init.arg_count > fn->args.len - in->struct_init.arg_start) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                             " tuple.init invalid type/arity", fn->id);
            ok = false;
            break;
        }
        for (uint32_t f = 0; f < ts->nelems; f++) {
            ir_val_t fv = fn->args.items[in->struct_init.arg_start + f];
            if (!ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, fv, ts->elems[f], diags,
                                         "tuple.init")) {
                ok = false;
            }
        }
        break;
    }
    case IR_TUPLE_GET: {
        const tuple_sig_t *ts = type_tuple_sig(mod->types, in->aux_type);
        if (ts == nullptr || in->field_get.field_index >= ts->nelems) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                             " tuple.get invalid tuple/index", fn->id);
            ok = false;
            break;
        }
        if (in->type != ts->elems[in->field_get.field_index]) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                             " tuple.get result type mismatch", fn->id);
            ok = false;
        }
        if (!ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->field_get.base,
                                     in->aux_type, diags, "tuple.get")) {
            ok = false;
        }
        break;
    }
    case IR_STRUCT_INIT: {
        shape_id_t sid = in->struct_init.shape;
        if (mod->shapes == nullptr || sid == SHAPE_NONE || sid >= mod->shapes->len) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " struct.init invalid shape %" PRIu32, fn->id, sid);
            ok = false;
            break;
        }
        const shape_info_t *shape = &mod->shapes->items[sid];
        if (type_shape_id(mod->types, in->type) != sid ||
            in->struct_init.arg_count != shape->nfields ||
            in->struct_init.arg_start > fn->args.len ||
            in->struct_init.arg_count > fn->args.len - in->struct_init.arg_start) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " struct.init mismatch for shape %.*s", fn->id,
                      STR_ARG(shape->name));
            ok = false;
            break;
        }
        for (uint32_t f = 0; f < shape->nfields; f++) {
            ir_val_t fv = fn->args.items[in->struct_init.arg_start + f];
            type_id_t ft = ir_field_type(mod, sid, f);
            if (!ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, fv, ft, diags, "struct.init")) {
                ok = false;
            }
        }
        break;
    }
    case IR_FIELD_GET: {
        shape_id_t sid = in->field_get.shape;
        if (mod->shapes == nullptr || sid == SHAPE_NONE || sid >= mod->shapes->len ||
            in->field_get.field_index >= mod->shapes->items[sid].nfields) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " field.get invalid shape/field", fn->id);
            ok = false;
            break;
        }
        type_id_t ft = ir_field_type(mod, sid, in->field_get.field_index);
        if (in->type != ft) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " field.get result type mismatch", fn->id);
            ok = false;
        }
        if (in->field_get.base >= fn->nvalues || def_bb[in->field_get.base] != b ||
            type_shape_id(mod->types, val_ty[in->field_get.base]) != sid) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " field.get invalid base value", fn->id);
            ok = false;
        }
        break;
    }
    case IR_FIELD_SET: {
        produces_val = false;
        if (in->field_set.slot >= fn->slots.len || in->field_set.path_len == 0 ||
            in->field_set.path_start > fn->field_paths.len ||
            in->field_set.path_len > fn->field_paths.len - in->field_set.path_start) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " field.set invalid slot or path", fn->id);
            ok = false;
            break;
        }
        type_id_t cur_ty = fn->slots.items[in->field_set.slot].type;
        bool path_ok = true;
        for (uint32_t p = 0; p < in->field_set.path_len; p++) {
            if (!type_is_shape(mod->types, cur_ty)) {
                ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                          " field.set traverses non-shape", fn->id);
                ok = false;
                path_ok = false;
                break;
            }
            shape_id_t sid = type_shape_id(mod->types, cur_ty);
            uint32_t fi = fn->field_paths.items[in->field_set.path_start + p];
            if (fi >= mod->shapes->items[sid].nfields) {
                ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                          " field.set field index %" PRIu32 " out of bounds", fn->id, fi);
                ok = false;
                path_ok = false;
                break;
            }
            cur_ty = ir_field_type(mod, sid, fi);
        }
        if (path_ok && !ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->field_set.val,
                                      cur_ty, diags, "field.set")) {
            ok = false;
        }
        break;
    }
    case IR_BINOP: {
        type_id_t want_res = TYPE_NONE;
        if (!ir_verify_binop_types(mod, in->tok_op, in->aux_type, &want_res) ||
            in->type != want_res) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " binop '%s' invalid operand/result types",
                      fn->id, token_kind_name(in->tok_op));
            ok = false;
        }
        if (!ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->binop.lhs, in->aux_type, diags,
                           "binop lhs") ||
            !ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->binop.rhs, in->aux_type, diags,
                           "binop rhs")) {
            ok = false;
        }
        break;
    }
    case IR_UNOP: {
        bool valid_op = (in->tok_op == TOK_MINUS &&
                         (type_is_signed_int(in->type) || type_is_float(in->type) ||
                          in->type == TYPE_DURATION)) ||
                        (in->tok_op == TOK_BANG && in->type == TYPE_BOOL) ||
                        (in->tok_op == TOK_TILDE && type_is_int(in->type));
        if (!valid_op) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " unop '%s' invalid type", fn->id, token_kind_name(in->tok_op));
            ok = false;
        }
        if (!ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->unop.operand, in->type, diags,
                           "unop")) {
            ok = false;
        }
        break;
    }
    case IR_CAST:
        if (!type_is_numeric(in->aux_type) || !type_is_numeric(in->type)) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " cast requires numeric types", fn->id);
            ok = false;
        }
        if (!ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->unop.operand, in->aux_type,
                           diags, "cast")) {
            ok = false;
        }
        break;
    case IR_CALL: {
        if (in->call.target >= mod->fns.len) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " call target %" PRIu32 " out of bounds", fn->id, in->call.target);
            ok = false;
            break;
        }
        const ir_fn_t *callee = &mod->fns.items[in->call.target];
        if (in->type != callee->return_type || in->call.arg_count != callee->nparams ||
            in->call.arg_start > fn->args.len ||
            in->call.arg_count > fn->args.len - in->call.arg_start) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " call signature mismatch for fn %" PRIu32, fn->id, callee->id);
            ok = false;
            break;
        }
        if (callee->ncaptures > 0) {
            if (in->call.env == IR_VAL_NONE || in->call.env >= fn->nvalues ||
                def_bb[in->call.env] != b) {
                ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                          " call to capturing fn %" PRIu32 " missing valid env",
                          fn->id, callee->id);
                ok = false;
            }
        }
        for (uint32_t a = 0; a < callee->nparams; a++) {
            type_id_t pt = callee->slots.items[callee->params[a]].type;
            ir_val_t av = fn->args.items[in->call.arg_start + a];
            if (!ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, av, pt, diags, "call arg")) {
                ok = false;
            }
        }
        break;
    }
    case IR_CALL_INDIRECT: {
        const closure_sig_t *cs = type_closure_sig(mod->types, in->aux_type);
        if (cs == nullptr || in->type != cs->ret || in->call_indirect.arg_count != cs->nparams ||
            in->call_indirect.arg_start > fn->args.len ||
            in->call_indirect.arg_count > fn->args.len - in->call_indirect.arg_start) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " call.indirect invalid closure signature", fn->id);
            ok = false;
            break;
        }
        if (!ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->call_indirect.callee,
                                     in->aux_type, diags, "call.indirect callee")) {
            ok = false;
        }
        for (uint32_t a = 0; a < cs->nparams; a++) {
            ir_val_t av = fn->args.items[in->call_indirect.arg_start + a];
            if (!ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, av, cs->params[a], diags,
                                         "call.indirect arg")) {
                ok = false;
            }
        }
        break;
    }
    case IR_SPAWN: {
        const task_sig_t *ts = type_task_sig(mod->types, in->type);
        if (ts == nullptr || in->spawn.target >= mod->fns.len ||
            in->spawn.arg_start > fn->args.len ||
            in->spawn.arg_count > fn->args.len - in->spawn.arg_start) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " spawn invalid handle type, target, or args", fn->id);
            ok = false;
            break;
        }
        const ir_fn_t *callee = &mod->fns.items[in->spawn.target];
        if (!callee->is_task || in->spawn.arg_count != callee->ncaptures) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " spawn target %" PRIu32 " is not a matching task body",
                      fn->id, callee->id);
            ok = false;
            break;
        }
        for (uint32_t k = 0; k < in->spawn.arg_count; k++) {
            ir_val_t av = fn->args.items[in->spawn.arg_start + k];
            type_id_t ct = callee->slots.items[callee->captures[k]].type;
            if (!ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, av, ct, diags,
                                         "spawn capture")) {
                ok = false;
            }
        }
        break;
    }
    case IR_JOIN: {
        const task_sig_t *ts = type_task_sig(mod->types, in->aux_type);
        if (ts == nullptr) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " join expects task handle aux_type", fn->id);
            ok = false;
            produces_val = in->type != TYPE_UNIT;
            break;
        }
        type_id_t want_ty = ts->err == TYPE_NEVER
                                ? ts->ok
                                : (ts->ok == TYPE_NEVER
                                       ? ts->err
                                       : type_find_result(mod->types, ts->ok, ts->err));
        if (in->type != want_ty) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " join result type mismatch", fn->id);
            ok = false;
        }
        if (!ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->unop.operand, in->aux_type,
                                     diags, "join handle")) {
            ok = false;
        }
        produces_val = in->type != TYPE_UNIT;
        break;
    }
    case IR_JOIN_FRAME_ENTER:
        produces_val = false;
        break;
    case IR_JOIN_FRAME_EXIT: {
        produces_val = in->type != TYPE_UNIT;
        if (produces_val) {
            const result_sig_t *rs = type_result_sig(mod->types, in->type);
            if (rs == nullptr || rs->ok != TYPE_UNIT) {
                ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                          " join.frame.exit invalid result type", fn->id);
                ok = false;
            }
        }
        break;
    }
    case IR_UNION_WRAP: {
        if (in->union_op.variant_idx == UINT32_MAX) {
            const union_sig_t *us = type_union_sig(mod->types, in->aux_type);
            if (!type_is_union(mod->types, in->type) || !type_is_union(mod->types, in->aux_type) ||
                us == nullptr || us->nvariants == 0) {
                ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                          " union.wrap invalid union widening types", fn->id);
                ok = false;
                break;
            }
            for (uint32_t v = 0; v < us->nvariants; v++) {
                if (type_union_variant_index(mod->types, in->type, us->variants[v]) == UINT32_MAX) {
                    ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " union.wrap variant missing from target union", fn->id);
                    ok = false;
                    break;
                }
            }
            if (!ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->union_op.operand,
                                         in->aux_type, diags, "union.wrap")) {
                ok = false;
            }
            break;
        }
        uint32_t nv = type_sum_variant_count(mod->types, in->type);
        if (nv == 0 || in->union_op.variant_idx >= nv) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " union.wrap invalid sum type or variant index %" PRIu32,
                      fn->id, in->union_op.variant_idx);
            ok = false;
            break;
        }
        type_id_t want_ty = type_sum_variant_type(mod->types, in->type, in->union_op.variant_idx);
        if (in->aux_type != want_ty) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " union.wrap aux_type mismatch", fn->id);
            ok = false;
        }
        if (!ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->union_op.operand, want_ty,
                                     diags, "union.wrap")) {
            ok = false;
        }
        break;
    }
    case IR_UNION_TAG: {
        if (!type_is_sum(mod->types, in->aux_type) || in->type != TYPE_UI8) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " union.tag invalid sum or result type", fn->id);
            ok = false;
            break;
        }
        if (!ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->unop.operand, in->aux_type,
                                     diags, "union.tag")) {
            ok = false;
        }
        break;
    }
    case IR_UNION_UNWRAP: {
        uint32_t nv = type_sum_variant_count(mod->types, in->aux_type);
        if (nv == 0 || in->union_op.variant_idx >= nv) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " union.unwrap invalid sum type or variant index %" PRIu32,
                      fn->id, in->union_op.variant_idx);
            ok = false;
            break;
        }
        type_id_t want_ty = type_sum_variant_type(mod->types, in->aux_type, in->union_op.variant_idx);
        if (in->type != want_ty) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " union.unwrap result type mismatch", fn->id);
            ok = false;
        }
        if (!ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->union_op.operand, in->aux_type,
                                     diags, "union.unwrap")) {
            ok = false;
        }
        break;
    }
    case IR_CHECK: {
        produces_val = false;
        if (in->check.clause >= mod->clauses.len) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " check names a missing clause", fn->id);
            ok = false;
        }
        if (!ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->check.operand, TYPE_BOOL,
                           diags, "check")) {
            ok = false;
        }
        break;
    }
    case IR_PRINT: {
        produces_val = false;
        const type_t *pt = type_get(mod->types, in->aux_type);
        if (in->aux_type == TYPE_UNIT || pt == nullptr || pt->kind == TYPE_KIND_FN ||
            pt->kind == TYPE_KIND_CLOSURE || pt->kind == TYPE_KIND_TASK ||
            pt->kind == TYPE_KIND_NEVER || type_is_sentinel(in->aux_type)) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " print has non-printable type", fn->id);
            ok = false;
        }
        if (!ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->unop.operand, in->aux_type,
                           diags, "print")) {
            ok = false;
        }
        break;
    }
    case IR_SLEEP_MS:
        produces_val = false;
        if (!ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->unop.operand, TYPE_I64,
                           diags, "sleep_ms")) {
            ok = false;
        }
        break;
    case IR_NOW_MS:
        if (in->type != TYPE_I64) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " now_ms must have type i64", fn->id);
            ok = false;
        }
        break;
    case IR_RTCALL: {
        const rtcall_t *call = rtcall_get(in->rtcall.id);
        if (call == nullptr || in->rtcall.nargs != call->nargs ||
            !rtcall_returns(mod->types, call, in->type)) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " rtcall has invalid id, arity, or type", fn->id);
            ok = false;
            break;
        }
        produces_val = call->ret != RTCALL_UNIT;
        for (uint32_t k = 0; k < call->nargs; k++) {
            if (!ir_verify_check_val_use(mod, fn, b, def_bb, val_ty, in->rtcall.args[k],
                                         call->args[k], diags, call->name)) {
                ok = false;
            }
        }
        break;
    }
    case IR_SCOPE_ENTER:
    case IR_SCOPE_EXIT:
    case IR_REGION_ENTER:
    case IR_REGION_EXIT:
        produces_val = false;
        break;
    default:
        ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32 " unknown op %d",
                  fn->id, (int)in->op);
        ok = false;
        produces_val = false;
        break;
    }

    if (produces_val) {
        if (in->result >= fn->nvalues || def_bb[in->result] != UINT32_MAX) {
            ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                      " invalid or duplicate value id %%%" PRIu32, fn->id, in->result);
            ok = false;
        } else {
            def_bb[in->result] = b;
            val_ty[in->result] = in->type;
            (*seen_values)++;
        }
    } else if (in->result != IR_VAL_NONE) {
        ir_verify_report(mod->arena, diags, "ir verify: fn %" PRIu32
                  " void instruction must have IR_VAL_NONE result", fn->id);
        ok = false;
    }
    return ok;
}
