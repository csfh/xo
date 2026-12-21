/*
 * ir/verify.c - Structural, type, scope, and region verifier for xo IR.
 */

#include "ir/ir.h"

#include <inttypes.h>
#include <stdarg.h>
#include <string.h>

/* Appends a formatted IR verifier diagnostic to `diags`. */
[[gnu::format(printf, 3, 4)]]
static void ir_report(arena_t *arena, diag_array_t *diags, const char *fmt, ...) {
    if (diags == nullptr || arena == nullptr) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    va_list copy;
    va_copy(copy, args);
    int len = vsnprintf(nullptr, 0, fmt, copy);
    va_end(copy);
    char *msg = len < 0 ? nullptr : arena_alloc(arena, (size_t)len + 1);
    if (msg != nullptr) {
        vsnprintf(msg, (size_t)len + 1, fmt, args);
    }
    va_end(args);
    if (msg != nullptr) {
        diag_t d = {.line = 1, .col = 1, .message = msg};
        (void)array_push(arena, diags, d);
    }
}

/* True when `op` is a valid IR_BINOP operator for `op_ty`, storing result type in `*res_ty`. */
static bool verify_binop_types(const ir_module_t *mod, token_kind_t op, type_id_t op_ty,
                               type_id_t *res_ty) {
    switch (op) {
    case TOK_PLUS:
    case TOK_MINUS:
    case TOK_STAR:
    case TOK_SLASH:
        if (!type_is_numeric(op_ty)) {
            return false;
        }
        *res_ty = op_ty;
        return true;
    case TOK_PERCENT:
    case TOK_AMP:
    case TOK_PIPE:
    case TOK_CARET:
    case TOK_LT_LT:
    case TOK_GT_GT:
        if (!type_is_int(op_ty)) {
            return false;
        }
        *res_ty = op_ty;
        return true;
    case TOK_LT:
    case TOK_LT_EQ:
    case TOK_GT:
    case TOK_GT_EQ:
        if (!type_is_numeric(op_ty)) {
            return false;
        }
        *res_ty = TYPE_BOOL;
        return true;
    case TOK_EQ_EQ:
    case TOK_BANG_EQ:
    case TOK_EQ_EQ_EQ:
    case TOK_BANG_EQ_EQ:
        if (!type_is_primitive(op_ty) && op_ty != TYPE_STR &&
            !type_is_list(mod->types, op_ty)) {
            return false;
        }
        *res_ty = TYPE_BOOL;
        return true;
    default:
        (void)mod;
        return false;
    }
}

/* Checks that value `v` is in bounds and was defined earlier in `bb`. */
static bool check_val_use(const ir_module_t *mod, const ir_fn_t *fn, ir_block_id_t bb,
                          const ir_block_id_t *def_bb, const type_id_t *val_ty, ir_val_t v,
                          type_id_t want_ty, diag_array_t *diags, const char *ctx_name) {
    if (v >= fn->nvalues || def_bb[v] != bb) {
        ir_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                  ": %s uses undefined or cross-block value %%%" PRIu32,
                  fn->id, bb, ctx_name, v);
        return false;
    }
    if (want_ty != TYPE_NONE && val_ty[v] != want_ty) {
        char a[32];
        char b[32];
        ir_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                  ": %s expects %s, got %s (%%%" PRIu32 ")",
                  fn->id, bb, ctx_name, type_name(mod->types, want_ty, a, sizeof a),
                  type_name(mod->types, val_ty[v], b, sizeof b), v);
        return false;
    }
    return true;
}

/* Validates placement enum/scope consistency. */
static bool verify_alloc_placement(ir_alloc_kind_t kind, uint32_t scope_id) {
    switch (kind) {
    case IR_ALLOC_NONE:
        return true;
    case IR_ALLOC_REGION:
        return scope_id != UINT32_MAX;
    case IR_ALLOC_RC:
        return scope_id == UINT32_MAX;
    default:
        return false;
    }
}

/* True when `scope_id` appears in `stk[0..len-1]`. */
static bool stack_contains(const uint32_t *stk, size_t len, uint32_t scope_id) {
    for (size_t i = 0; i < len; i++) {
        if (stk[i] == scope_id) {
            return true;
        }
    }
    return false;
}

typedef struct scope_snap_t {
    uint32_t *items;
    uint32_t len;
    uint32_t *regions;
    uint32_t rlen;
    bool set;
} scope_snap_t;

static bool verify_fn(const ir_module_t *mod, const ir_fn_t *fn, diag_array_t *diags) {
    bool ok = true;
    if (fn->blocks.len == 0) {
        ir_report(mod->arena, diags, "ir verify: fn %" PRIu32 " has no basic blocks", fn->id);
        return false;
    }
    for (uint32_t i = 0; i < fn->nparams; i++) {
        if (fn->params == nullptr || fn->params[i] >= fn->slots.len) {
            ir_report(mod->arena, diags, "ir verify: fn %" PRIu32 " param %" PRIu32
                      " has invalid slot", fn->id, i);
            ok = false;
        }
    }
    for (size_t s = 0; s < fn->slots.len; s++) {
        const ir_slot_t *sl = &fn->slots.items[s];
        if (!verify_alloc_placement(sl->alloc_kind, sl->alloc_scope)) {
            ir_report(mod->arena, diags, "ir verify: fn %" PRIu32 " slot %zu"
                      " has invalid alloc placement", fn->id, s);
            ok = false;
        }
    }

    size_t nv = fn->nvalues == 0 ? 1 : fn->nvalues;
    ir_block_id_t *def_bb = arena_alloc(mod->arena, nv * sizeof *def_bb);
    type_id_t *val_ty = arena_alloc(mod->arena, nv * sizeof *val_ty);
    if (def_bb == nullptr || val_ty == nullptr) {
        ir_report(mod->arena, diags, "ir verify: out of memory");
        return false;
    }
    for (size_t i = 0; i < nv; i++) {
        def_bb[i] = UINT32_MAX;
        val_ty[i] = TYPE_NONE;
    }

    /* Validate every block's instructions, def-before-use, types, and terminator. */
    uint32_t seen_values = 0;
    for (uint32_t b = 0; b < fn->blocks.len; b++) {
        const ir_block_t *blk = &fn->blocks.items[b];
        if (blk->first_inst > fn->insts.len || blk->inst_count > fn->insts.len - blk->first_inst) {
            ir_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                      " instruction range out of bounds", fn->id, b);
            return false;
        }
        for (uint32_t i = 0; i < blk->inst_count; i++) {
            const ir_inst_t *in = &fn->insts.items[blk->first_inst + i];
            bool produces_val = true;
            switch (in->op) {
            case IR_CONST_INT:
                if (!type_is_int(in->type)) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " const.int has non-integer type", fn->id);
                    ok = false;
                }
                break;
            case IR_CONST_FLOAT:
                if (!type_is_float(in->type)) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " const.float has non-float type", fn->id);
                    ok = false;
                }
                break;
            case IR_CONST_BOOL:
                if (in->type != TYPE_BOOL) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " const.bool must have type bool", fn->id);
                    ok = false;
                }
                break;
            case IR_CONST_STR:
                if (in->type != TYPE_STR || in->str_id >= mod->strings.len) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " const.str invalid type or pool id %" PRIu32, fn->id, in->str_id);
                    ok = false;
                }
                break;
            case IR_CONST_UNIT:
                if (in->type != TYPE_UNIT) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " const.unit must have type unit", fn->id);
                    ok = false;
                }
                break;
            case IR_CONST_FN: {
                const type_t *t = type_get(mod->types, in->type);
                if (t == nullptr || t->kind != TYPE_KIND_FN) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " const.fn must have function type", fn->id);
                    ok = false;
                }
                break;
            }
            case IR_ALLOC:
                if (in->type == TYPE_NONE || in->type == TYPE_UNIT ||
                    type_is_sentinel(in->type)) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " alloc has invalid type", fn->id);
                    ok = false;
                }
                if (!verify_alloc_placement(in->alloc.kind, in->alloc.scope_id)) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " alloc has invalid placement", fn->id);
                    ok = false;
                }
                break;
            case IR_LIST_NEW: {
                type_id_t elem = type_list_elem(mod->types, in->type);
                if (elem == TYPE_NONE ||
                    !verify_alloc_placement(in->list_new.kind, in->list_new.scope_id) ||
                    in->list_new.arg_start > fn->args.len ||
                    in->list_new.arg_count > fn->args.len - in->list_new.arg_start) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " list.new invalid type, placement, or args", fn->id);
                    ok = false;
                    break;
                }
                for (uint32_t k = 0; k < in->list_new.arg_count; k++) {
                    ir_val_t ev = fn->args.items[in->list_new.arg_start + k];
                    if (!check_val_use(mod, fn, b, def_bb, val_ty, ev, elem, diags, "list.new")) {
                        ok = false;
                    }
                }
                break;
            }
            case IR_LIST_LEN:
                if (in->type != TYPE_I64 || !type_is_list(mod->types, in->aux_type) ||
                    !check_val_use(mod, fn, b, def_bb, val_ty, in->unop.operand, in->aux_type,
                                   diags, "list.len")) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " list.len invalid operand or type", fn->id);
                    ok = false;
                }
                break;
            case IR_LIST_GET: {
                if (in->binop.lhs >= fn->nvalues || def_bb[in->binop.lhs] != b ||
                    !type_is_list(mod->types, val_ty[in->binop.lhs]) ||
                    type_list_elem(mod->types, val_ty[in->binop.lhs]) != in->type) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " list.get invalid list or element type", fn->id);
                    ok = false;
                }
                if (!type_is_int(in->aux_type) ||
                    !check_val_use(mod, fn, b, def_bb, val_ty, in->binop.rhs, in->aux_type, diags,
                                   "list.get idx")) {
                    ok = false;
                }
                break;
            }
            case IR_LIST_SET: {
                produces_val = false;
                if (in->list_set.list >= fn->nvalues || def_bb[in->list_set.list] != b ||
                    !type_is_list(mod->types, val_ty[in->list_set.list]) ||
                    type_list_elem(mod->types, val_ty[in->list_set.list]) != in->aux_type) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " list.set invalid list or element type", fn->id);
                    ok = false;
                }
                if (!type_is_int(in->list_set.index_type) ||
                    !check_val_use(mod, fn, b, def_bb, val_ty, in->list_set.index,
                                   in->list_set.index_type, diags, "list.set idx") ||
                    !check_val_use(mod, fn, b, def_bb, val_ty, in->list_set.val,
                                   in->aux_type, diags, "list.set val")) {
                    ok = false;
                }
                break;
            }
            case IR_LIST_PUSH:
                produces_val = false;
                if (in->binop.lhs >= fn->nvalues || def_bb[in->binop.lhs] != b ||
                    !type_is_list(mod->types, val_ty[in->binop.lhs]) ||
                    type_list_elem(mod->types, val_ty[in->binop.lhs]) != in->aux_type) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " list.push invalid list or element type", fn->id);
                    ok = false;
                }
                if (!check_val_use(mod, fn, b, def_bb, val_ty, in->binop.rhs, in->aux_type, diags,
                                   "list.push val")) {
                    ok = false;
                }
                break;
            case IR_LIST_RESERVE:
                produces_val = false;
                if (in->binop.lhs >= fn->nvalues || def_bb[in->binop.lhs] != b ||
                    !type_is_list(mod->types, val_ty[in->binop.lhs]) ||
                    type_list_elem(mod->types, val_ty[in->binop.lhs]) != in->aux_type) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " list.reserve invalid list or element type", fn->id);
                    ok = false;
                }
                if (!check_val_use(mod, fn, b, def_bb, val_ty, in->binop.rhs, TYPE_I64, diags,
                                   "list.reserve cap")) {
                    ok = false;
                }
                break;
            case IR_STR_BUILD: {
                if (in->type != TYPE_STR ||
                    !verify_alloc_placement(in->str_build.kind, in->str_build.scope_id) ||
                    in->str_build.part_start > fn->str_parts.len ||
                    in->str_build.part_count > fn->str_parts.len - in->str_build.part_start) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " str.build invalid type, placement, or parts", fn->id);
                    ok = false;
                    break;
                }
                for (uint32_t k = 0; k < in->str_build.part_count; k++) {
                    ir_str_part_t p = fn->str_parts.items[in->str_build.part_start + k];
                    if (!p.is_hole) {
                        if (p.str_id >= mod->strings.len) {
                            ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                                      " str.build bad str id %" PRIu32, fn->id, p.str_id);
                            ok = false;
                        }
                    } else {
                        if (!check_val_use(mod, fn, b, def_bb, val_ty, p.val, p.type, diags,
                                           "str.build hole")) {
                            ok = false;
                        }
                    }
                }
                break;
            }
            case IR_RETAIN:
            case IR_RELEASE:
                produces_val = false;
                if (!ir_type_is_rc_capable(mod, in->aux_type)) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " retain/release on non-RC-capable type", fn->id);
                    ok = false;
                }
                if (!check_val_use(mod, fn, b, def_bb, val_ty, in->unop.operand, in->aux_type,
                                   diags, in->op == IR_RETAIN ? "retain" : "release")) {
                    ok = false;
                }
                break;
            case IR_RELEASE_SLOT:
                produces_val = false;
                if (in->slot_op.slot >= fn->slots.len ||
                    !ir_type_is_rc_capable(mod, fn->slots.items[in->slot_op.slot].type)) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " release.slot invalid slot or type", fn->id);
                    ok = false;
                }
                break;
            case IR_PTR_LOAD:
                if (in->type == TYPE_NONE || in->type == TYPE_UNIT ||
                    type_is_sentinel(in->type)) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " ptr.load has invalid type", fn->id);
                    ok = false;
                }
                if (!check_val_use(mod, fn, b, def_bb, val_ty, in->unop.operand, in->type, diags,
                                   "ptr.load")) {
                    ok = false;
                }
                break;
            case IR_PTR_STORE:
                produces_val = false;
                if (in->aux_type == TYPE_NONE || in->aux_type == TYPE_UNIT ||
                    type_is_sentinel(in->aux_type)) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " ptr.store has invalid type", fn->id);
                    ok = false;
                }
                if (!check_val_use(mod, fn, b, def_bb, val_ty, in->binop.lhs, in->aux_type, diags,
                                   "ptr.store ptr") ||
                    !check_val_use(mod, fn, b, def_bb, val_ty, in->binop.rhs, in->aux_type, diags,
                                   "ptr.store val")) {
                    ok = false;
                }
                break;
            case IR_LOAD_SLOT:
                if (in->slot_op.slot >= fn->slots.len) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " load slot %" PRIu32 " out of bounds", fn->id, in->slot_op.slot);
                    ok = false;
                } else {
                    type_id_t st = fn->slots.items[in->slot_op.slot].type;
                    if (st == TYPE_NONE || st == TYPE_UNIT || type_is_sentinel(st) ||
                        st != in->type) {
                        ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                                  " load slot %" PRIu32 " type mismatch", fn->id, in->slot_op.slot);
                        ok = false;
                    }
                }
                break;
            case IR_STORE_SLOT:
                produces_val = false;
                if (in->slot_op.slot >= fn->slots.len) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " store slot %" PRIu32 " out of bounds", fn->id, in->slot_op.slot);
                    ok = false;
                } else {
                    type_id_t st = fn->slots.items[in->slot_op.slot].type;
                    if (!check_val_use(mod, fn, b, def_bb, val_ty, in->slot_op.val, st, diags,
                                       "store")) {
                        ok = false;
                    }
                }
                break;
            case IR_STRUCT_INIT: {
                shape_id_t sid = in->struct_init.shape;
                if (mod->shapes == nullptr || sid == SHAPE_NONE || sid >= mod->shapes->len) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " struct.init invalid shape %" PRIu32, fn->id, sid);
                    ok = false;
                    break;
                }
                const shape_info_t *shape = &mod->shapes->items[sid];
                if (type_shape_id(mod->types, in->type) != sid ||
                    in->struct_init.arg_count != shape->nfields ||
                    in->struct_init.arg_start > fn->args.len ||
                    in->struct_init.arg_count > fn->args.len - in->struct_init.arg_start) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " struct.init mismatch for shape %.*s", fn->id,
                              STR_ARG(shape->name));
                    ok = false;
                    break;
                }
                for (uint32_t f = 0; f < shape->nfields; f++) {
                    ir_val_t fv = fn->args.items[in->struct_init.arg_start + f];
                    type_id_t ft = ir_field_type(mod, sid, f);
                    if (!check_val_use(mod, fn, b, def_bb, val_ty, fv, ft, diags, "struct.init")) {
                        ok = false;
                    }
                }
                break;
            }
            case IR_FIELD_GET: {
                shape_id_t sid = in->field_get.shape;
                if (mod->shapes == nullptr || sid == SHAPE_NONE || sid >= mod->shapes->len ||
                    in->field_get.field_index >= mod->shapes->items[sid].nfields) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " field.get invalid shape/field", fn->id);
                    ok = false;
                    break;
                }
                type_id_t ft = ir_field_type(mod, sid, in->field_get.field_index);
                if (in->type != ft) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " field.get result type mismatch", fn->id);
                    ok = false;
                }
                if (in->field_get.base >= fn->nvalues || def_bb[in->field_get.base] != b ||
                    type_shape_id(mod->types, val_ty[in->field_get.base]) != sid) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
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
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " field.set invalid slot or path", fn->id);
                    ok = false;
                    break;
                }
                type_id_t cur_ty = fn->slots.items[in->field_set.slot].type;
                bool path_ok = true;
                for (uint32_t p = 0; p < in->field_set.path_len; p++) {
                    if (!type_is_shape(mod->types, cur_ty)) {
                        ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                                  " field.set traverses non-shape", fn->id);
                        ok = false;
                        path_ok = false;
                        break;
                    }
                    shape_id_t sid = type_shape_id(mod->types, cur_ty);
                    uint32_t fi = fn->field_paths.items[in->field_set.path_start + p];
                    if (fi >= mod->shapes->items[sid].nfields) {
                        ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                                  " field.set field index %" PRIu32 " out of bounds", fn->id, fi);
                        ok = false;
                        path_ok = false;
                        break;
                    }
                    cur_ty = ir_field_type(mod, sid, fi);
                }
                if (path_ok && !check_val_use(mod, fn, b, def_bb, val_ty, in->field_set.val,
                                              cur_ty, diags, "field.set")) {
                    ok = false;
                }
                break;
            }
            case IR_BINOP: {
                type_id_t want_res = TYPE_NONE;
                if (!verify_binop_types(mod, in->tok_op, in->aux_type, &want_res) ||
                    in->type != want_res) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " binop '%s' invalid operand/result types",
                              fn->id, token_kind_name(in->tok_op));
                    ok = false;
                }
                if (!check_val_use(mod, fn, b, def_bb, val_ty, in->binop.lhs, in->aux_type, diags,
                                   "binop lhs") ||
                    !check_val_use(mod, fn, b, def_bb, val_ty, in->binop.rhs, in->aux_type, diags,
                                   "binop rhs")) {
                    ok = false;
                }
                break;
            }
            case IR_UNOP: {
                bool valid_op = (in->tok_op == TOK_MINUS &&
                                 (type_is_signed_int(in->type) || type_is_float(in->type))) ||
                                (in->tok_op == TOK_BANG && in->type == TYPE_BOOL) ||
                                (in->tok_op == TOK_TILDE && type_is_int(in->type));
                if (!valid_op) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " unop '%s' invalid type", fn->id, token_kind_name(in->tok_op));
                    ok = false;
                }
                if (!check_val_use(mod, fn, b, def_bb, val_ty, in->unop.operand, in->type, diags,
                                   "unop")) {
                    ok = false;
                }
                break;
            }
            case IR_CAST:
                if (!type_is_numeric(in->aux_type) || !type_is_numeric(in->type)) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " cast requires numeric types", fn->id);
                    ok = false;
                }
                if (!check_val_use(mod, fn, b, def_bb, val_ty, in->unop.operand, in->aux_type,
                                   diags, "cast")) {
                    ok = false;
                }
                break;
            case IR_CALL: {
                if (in->call.target >= mod->fns.len) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " call target %" PRIu32 " out of bounds", fn->id, in->call.target);
                    ok = false;
                    break;
                }
                const ir_fn_t *callee = &mod->fns.items[in->call.target];
                if (in->type != callee->return_type || in->call.arg_count != callee->nparams ||
                    in->call.arg_start > fn->args.len ||
                    in->call.arg_count > fn->args.len - in->call.arg_start) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " call signature mismatch for fn %" PRIu32, fn->id, callee->id);
                    ok = false;
                    break;
                }
                for (uint32_t a = 0; a < callee->nparams; a++) {
                    type_id_t pt = callee->slots.items[callee->params[a]].type;
                    ir_val_t av = fn->args.items[in->call.arg_start + a];
                    if (!check_val_use(mod, fn, b, def_bb, val_ty, av, pt, diags, "call arg")) {
                        ok = false;
                    }
                }
                break;
            }
            case IR_PRINT: {
                produces_val = false;
                const type_t *pt = type_get(mod->types, in->aux_type);
                if (in->aux_type == TYPE_UNIT || pt == nullptr || pt->kind == TYPE_KIND_FN ||
                    type_is_sentinel(in->aux_type)) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " print has non-printable type", fn->id);
                    ok = false;
                }
                if (!check_val_use(mod, fn, b, def_bb, val_ty, in->unop.operand, in->aux_type,
                                   diags, "print")) {
                    ok = false;
                }
                break;
            }
            case IR_SLEEP_MS:
                produces_val = false;
                if (!check_val_use(mod, fn, b, def_bb, val_ty, in->unop.operand, TYPE_I64,
                                   diags, "sleep_ms")) {
                    ok = false;
                }
                break;
            case IR_NOW_MS:
                if (in->type != TYPE_I64) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " now_ms must have type i64", fn->id);
                    ok = false;
                }
                break;
            case IR_SCOPE_ENTER:
            case IR_SCOPE_EXIT:
            case IR_REGION_ENTER:
            case IR_REGION_EXIT:
                produces_val = false;
                break;
            default:
                ir_report(mod->arena, diags, "ir verify: fn %" PRIu32 " unknown op %d",
                          fn->id, (int)in->op);
                ok = false;
                produces_val = false;
                break;
            }

            if (produces_val) {
                if (in->result >= fn->nvalues || def_bb[in->result] != UINT32_MAX) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                              " invalid or duplicate value id %%%" PRIu32, fn->id, in->result);
                    ok = false;
                } else {
                    def_bb[in->result] = b;
                    val_ty[in->result] = in->type;
                    seen_values++;
                }
            } else if (in->result != IR_VAL_NONE) {
                ir_report(mod->arena, diags, "ir verify: fn %" PRIu32
                          " void instruction must have IR_VAL_NONE result", fn->id);
                ok = false;
            }
        }

        if (!blk->has_term || blk->term.kind == IR_TERM_NONE) {
            ir_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                      " is missing a terminator", fn->id, b);
            ok = false;
            continue;
        }
        switch (blk->term.kind) {
        case IR_TERM_BR:
            if (blk->term.target >= fn->blocks.len) {
                ir_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                          " br target %" PRIu32 " out of bounds", fn->id, b, blk->term.target);
                ok = false;
            }
            break;
        case IR_TERM_COND_BR:
            if (!check_val_use(mod, fn, b, def_bb, val_ty, blk->term.cond, TYPE_BOOL, diags,
                               "cond_br")) {
                ok = false;
            }
            if (blk->term.target >= fn->blocks.len || blk->term.else_bb >= fn->blocks.len) {
                ir_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                          " cond_br target out of bounds", fn->id, b);
                ok = false;
            }
            break;
        case IR_TERM_RET:
            if (fn->return_type == TYPE_UNIT) {
                if (blk->term.ret_val != IR_VAL_NONE) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                              " unit function ret must carry no value", fn->id, b);
                    ok = false;
                }
            } else if (!check_val_use(mod, fn, b, def_bb, val_ty, blk->term.ret_val,
                                      fn->return_type, diags, "ret")) {
                ok = false;
            }
            break;
        case IR_TERM_UNREACHABLE:
            break;
        default:
            ok = false;
            break;
        }
    }

    if (seen_values != fn->nvalues) {
        ir_report(mod->arena, diags, "ir verify: fn %" PRIu32 " declared %" PRIu32
                  " values but defined %" PRIu32, fn->id, fn->nvalues, seen_values);
        ok = false;
    }

    /* Verify scope and region enter/exit balance along every reachable CFG path. */
    if (ok) {
        scope_snap_t *entry = arena_alloc_zeroed(mod->arena, fn->blocks.len * sizeof *entry);
        ir_block_id_t *queue = arena_alloc(mod->arena, fn->blocks.len * sizeof *queue);
        array_t(uint32_t) stk = {0};
        array_t(uint32_t) rstk = {0};
        if (entry == nullptr || queue == nullptr) {
            ir_report(mod->arena, diags, "ir verify: out of memory");
            return false;
        }
        entry[0].set = true;
        uint32_t head = 0;
        uint32_t tail = 0;
        queue[tail++] = 0;

        while (head < tail) {
            ir_block_id_t b = queue[head++];
            const ir_block_t *blk = &fn->blocks.items[b];
            stk.len = 0;
            rstk.len = 0;
            if (entry[b].len > 0) {
                if (!array_reserve(mod->arena, &stk, entry[b].len)) {
                    ir_report(mod->arena, diags, "ir verify: out of memory");
                    return false;
                }
                memcpy(stk.items, entry[b].items, entry[b].len * sizeof(uint32_t));
                stk.len = entry[b].len;
            }
            if (entry[b].rlen > 0) {
                if (!array_reserve(mod->arena, &rstk, entry[b].rlen)) {
                    ir_report(mod->arena, diags, "ir verify: out of memory");
                    return false;
                }
                memcpy(rstk.items, entry[b].regions, entry[b].rlen * sizeof(uint32_t));
                rstk.len = entry[b].rlen;
            }
            for (uint32_t i = 0; i < blk->inst_count; i++) {
                const ir_inst_t *in = &fn->insts.items[blk->first_inst + i];
                if (in->op == IR_SCOPE_ENTER) {
                    if (!array_push(mod->arena, &stk, in->scope_id)) {
                        ir_report(mod->arena, diags, "ir verify: out of memory");
                        return false;
                    }
                } else if (in->op == IR_SCOPE_EXIT) {
                    if (stack_contains(rstk.items, rstk.len, in->scope_id)) {
                        ir_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                                  " scope.exit %" PRIu32 " before region.exit %" PRIu32,
                                  fn->id, b, in->scope_id, in->scope_id);
                        return false;
                    }
                    if (stk.len == 0 || stk.items[stk.len - 1] != in->scope_id) {
                        ir_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                                  " unbalanced scope.exit %" PRIu32, fn->id, b, in->scope_id);
                        return false;
                    }
                    stk.len--;
                } else if (in->op == IR_REGION_ENTER) {
                    if (!stack_contains(stk.items, stk.len, in->scope_id)) {
                        ir_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                                  " region.enter %" PRIu32 " outside scope %" PRIu32,
                                  fn->id, b, in->scope_id, in->scope_id);
                        return false;
                    }
                    if (stack_contains(rstk.items, rstk.len, in->scope_id)) {
                        ir_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                                  " duplicate region.enter %" PRIu32, fn->id, b, in->scope_id);
                        return false;
                    }
                    if (!array_push(mod->arena, &rstk, in->scope_id)) {
                        ir_report(mod->arena, diags, "ir verify: out of memory");
                        return false;
                    }
                } else if (in->op == IR_REGION_EXIT) {
                    if (!stack_contains(stk.items, stk.len, in->scope_id)) {
                        ir_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                                  " region.exit %" PRIu32 " outside scope %" PRIu32,
                                  fn->id, b, in->scope_id, in->scope_id);
                        return false;
                    }
                    if (rstk.len == 0 || rstk.items[rstk.len - 1] != in->scope_id) {
                        ir_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                                  " unbalanced region.exit %" PRIu32, fn->id, b, in->scope_id);
                        return false;
                    }
                    rstk.len--;
                } else if (ir_inst_allocates(in) &&
                           ir_inst_alloc_kind(in) == IR_ALLOC_REGION) {
                    uint32_t rs = ir_inst_alloc_scope(in);
                    if (!stack_contains(rstk.items, rstk.len, rs)) {
                        ir_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                                  " alloc references inactive region %" PRIu32,
                                  fn->id, b, rs);
                        return false;
                    }
                }
            }
            if (blk->term.kind == IR_TERM_RET) {
                if (rstk.len != 0) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                              " ret with %" PRIu32 " unclosed region(s)",
                              fn->id, b, (uint32_t)rstk.len);
                    return false;
                }
                if (stk.len != 0) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                              " ret with %" PRIu32 " unclosed scope(s)",
                              fn->id, b, (uint32_t)stk.len);
                    return false;
                }
                continue;
            }
            if (blk->term.kind == IR_TERM_UNREACHABLE) {
                if (rstk.len != 0) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                              " unreachable with %" PRIu32 " unclosed region(s)",
                              fn->id, b, (uint32_t)rstk.len);
                    return false;
                }
                continue;
            }
            ir_block_id_t succs[2];
            uint32_t nsucc = 0;
            if (blk->term.kind == IR_TERM_BR) {
                succs[nsucc++] = blk->term.target;
            } else if (blk->term.kind == IR_TERM_COND_BR) {
                succs[nsucc++] = blk->term.target;
                succs[nsucc++] = blk->term.else_bb;
            }
            for (uint32_t s = 0; s < nsucc; s++) {
                ir_block_id_t t = succs[s];
                if (!entry[t].set) {
                    entry[t].set = true;
                    entry[t].len = (uint32_t)stk.len;
                    entry[t].rlen = (uint32_t)rstk.len;
                    if (stk.len > 0) {
                        entry[t].items = arena_alloc(mod->arena, stk.len * sizeof(uint32_t));
                        if (entry[t].items == nullptr) {
                            ir_report(mod->arena, diags, "ir verify: out of memory");
                            return false;
                        }
                        memcpy(entry[t].items, stk.items, stk.len * sizeof(uint32_t));
                    }
                    if (rstk.len > 0) {
                        entry[t].regions = arena_alloc(mod->arena, rstk.len * sizeof(uint32_t));
                        if (entry[t].regions == nullptr) {
                            ir_report(mod->arena, diags, "ir verify: out of memory");
                            return false;
                        }
                        memcpy(entry[t].regions, rstk.items, rstk.len * sizeof(uint32_t));
                    }
                    queue[tail++] = t;
                } else if (entry[t].len != stk.len ||
                           (stk.len > 0 &&
                            memcmp(entry[t].items, stk.items, stk.len * sizeof(uint32_t)) != 0)) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                              " scope stack mismatch on edge to block %" PRIu32,
                              fn->id, b, t);
                    return false;
                } else if (entry[t].rlen != rstk.len ||
                           (rstk.len > 0 &&
                            memcmp(entry[t].regions, rstk.items,
                                   rstk.len * sizeof(uint32_t)) != 0)) {
                    ir_report(mod->arena, diags, "ir verify: fn %" PRIu32 " block %" PRIu32
                              " region stack mismatch on edge to block %" PRIu32,
                              fn->id, b, t);
                    return false;
                }
            }
        }
    }
    return ok;
}

bool ir_verify(const ir_module_t *mod, diag_array_t *diags) {
    if (mod == nullptr || !mod->ok || mod->oom || mod->fns.len == 0) {
        if (mod != nullptr && mod->arena != nullptr) {
            ir_report(mod->arena, diags, "ir verify: invalid or empty IR module");
        }
        return false;
    }
    bool ok = true;
    for (size_t i = 0; i < mod->fns.len; i++) {
        if (!verify_fn(mod, &mod->fns.items[i], diags)) {
            ok = false;
        }
    }
    return ok;
}
