/*
 * ir/rc/rc.c - `may_be_rc` analysis, borrow elision, and RC op insertion.
 *
 * Ownership convention
 * --------------------
 * - Allocators (`IR_ALLOC`, `IR_LIST_NEW`, `IR_STR_BUILD`) placed in RC and
 *   non-borrowed call results yield 1 owned reference.
 * - Borrowed parameters (from `ir_compute_borrowed_params`) are neither
 *   released at callee exit nor transferred by callers.
 * - For `val = IR_LOAD_SLOT(s)` where `slot_rc[s]` is true, if every use of
 *   `val` in the same block is a borrowing op and no instruction between the
 *   load and the last use can overwrite or drop slot `s`, both the `retain`
 *   and matching `release` are elided.
 *   The same goes for a field or tuple element of such a value, as slots hold
 *   shapes and tuples by value: the slot is what owns it.
 * - Otherwise, loads/field gets/list gets retain to produce an owned ref,
 *   multi-use values emit `uses - 1` extra retains, 0-use values emit a
 *   release, slot overwrites and scope exits emit `release.slot`, and
 *   non-transferring consumers release borrowed operands after use.
 */

#include "ir/rc/internal.h"

#include <stdint.h>

static bool push_release(arena_t *arena, ir_inst_array_t *out, ir_val_t v, type_id_t ty) {
    ir_inst_t rel = {
        .op = IR_RELEASE,
        .tok_op = TOK_EOF,
        .result = IR_VAL_NONE,
        .type = TYPE_UNIT,
        .aux_type = ty,
        .unop = {.operand = v},
    };
    return array_push(arena, out, rel);
}

static bool push_retain(arena_t *arena, ir_inst_array_t *out, ir_val_t v, type_id_t ty) {
    ir_inst_t rt = {
        .op = IR_RETAIN,
        .tok_op = TOK_EOF,
        .result = IR_VAL_NONE,
        .type = TYPE_UNIT,
        .aux_type = ty,
        .unop = {.operand = v},
    };
    return array_push(arena, out, rt);
}

static bool push_release_slot(arena_t *arena, ir_inst_array_t *out, ir_slot_id_t s, type_id_t ty) {
    ir_inst_t rs = {
        .op = IR_RELEASE_SLOT,
        .tok_op = TOK_EOF,
        .result = IR_VAL_NONE,
        .type = TYPE_UNIT,
        .aux_type = ty,
        .slot_op = {.slot = s, .val = IR_VAL_NONE},
    };
    return array_push(arena, out, rs);
}

/*
 * Inserts explicit `IR_RETAIN`, `IR_RELEASE`, and `IR_RELEASE_SLOT` ops for
 * `may_be_rc` values and slots, eliding borrows when safe.
 */
static bool insert_rc_for_fn(arena_t *arena, const ir_module_t *mod, ir_fn_t *fn,
                             const bool *val_rc, const bool *slot_rc,
                             const bool *const *param_borrowed) {
    bool any = false;
    for (size_t s = 0; s < fn->slots.len; s++) {
        if (slot_rc[s]) {
            any = true;
            break;
        }
    }
    if (!any) {
        for (uint32_t v = 0; v < fn->nvalues; v++) {
            if (val_rc[v]) {
                any = true;
                break;
            }
        }
    }
    if (!any) {
        return true;
    }

    size_t nv = fn->nvalues > 0 ? fn->nvalues : 1;
    type_id_t *val_ty = arena_alloc_zeroed(arena, nv * sizeof(type_id_t));
    uint32_t *total_uses = arena_alloc_zeroed(arena, nv * sizeof(uint32_t));
    bool *elided_borrow = arena_alloc_zeroed(arena, nv * sizeof(bool));
    ir_slot_id_t *owner = arena_alloc(arena, nv * sizeof(ir_slot_id_t)); /* of an elided borrow */
    if (val_ty == nullptr || total_uses == nullptr || elided_borrow == nullptr ||
        owner == nullptr) {
        return false;
    }

    /* Count all value uses and record value types. */
    for (size_t b = 0; b < fn->blocks.len; b++) {
        const ir_block_t *blk = &fn->blocks.items[b];
        for (uint32_t i = 0; i < blk->inst_count; i++) {
            const ir_inst_t *in = &fn->insts.items[blk->first_inst + i];
            if (in->result < fn->nvalues) {
                val_ty[in->result] = in->type;
            }
            switch (in->op) {
            case IR_STORE_SLOT:
                if (in->slot_op.val < fn->nvalues) total_uses[in->slot_op.val]++;
                break;
            case IR_STRUCT_INIT:
            case IR_TUPLE_INIT:
                for (uint32_t k = 0; k < in->struct_init.arg_count; k++) {
                    ir_val_t av = fn->args.items[in->struct_init.arg_start + k];
                    if (av < fn->nvalues) total_uses[av]++;
                }
                break;
            case IR_LIST_NEW:
                for (uint32_t k = 0; k < in->list_new.arg_count; k++) {
                    ir_val_t av = fn->args.items[in->list_new.arg_start + k];
                    if (av < fn->nvalues) total_uses[av]++;
                }
                break;
            case IR_CLOSURE_NEW:
                for (uint32_t k = 0; k < in->closure_new.arg_count; k++) {
                    ir_val_t av = fn->args.items[in->closure_new.arg_start + k];
                    if (av < fn->nvalues) total_uses[av]++;
                }
                break;
            case IR_SPAWN:
                for (uint32_t k = 0; k < in->spawn.arg_count; k++) {
                    ir_val_t av = fn->args.items[in->spawn.arg_start + k];
                    if (av < fn->nvalues) total_uses[av]++;
                }
                break;
            case IR_JOIN:
                if (in->unop.operand < fn->nvalues) total_uses[in->unop.operand]++;
                break;
            case IR_CALL_INDIRECT:
                if (in->call_indirect.callee < fn->nvalues) {
                    total_uses[in->call_indirect.callee]++;
                }
                for (uint32_t k = 0; k < in->call_indirect.arg_count; k++) {
                    ir_val_t av = fn->args.items[in->call_indirect.arg_start + k];
                    if (av < fn->nvalues) total_uses[av]++;
                }
                break;
            case IR_UNION_WRAP:
            case IR_UNION_UNWRAP:
                if (in->union_op.operand < fn->nvalues) total_uses[in->union_op.operand]++;
                break;
            case IR_UNION_TAG:
            case IR_LIST_LEN:
            case IR_STR_LEN:
            case IR_STR_PARSE_INT:
            case IR_STR_PARSE_FLOAT:
            case IR_PRINT:
            case IR_SLEEP_MS:
                if (in->unop.operand < fn->nvalues) total_uses[in->unop.operand]++;
                break;
            case IR_LIST_GET:
            case IR_STR_GET:
            case IR_LIST_PUSH:
            case IR_BINOP:
                if (in->binop.lhs < fn->nvalues) total_uses[in->binop.lhs]++;
                if (in->binop.rhs < fn->nvalues) total_uses[in->binop.rhs]++;
                break;
            case IR_STR_SLICE:
                if (in->str_slice.str < fn->nvalues) total_uses[in->str_slice.str]++;
                if (in->str_slice.start < fn->nvalues) total_uses[in->str_slice.start]++;
                if (in->str_slice.end < fn->nvalues) total_uses[in->str_slice.end]++;
                break;
            case IR_STR_CASE:
            case IR_STR_REPEAT:
            case IR_STR_JOIN:
                if (in->str_alloc.a < fn->nvalues) total_uses[in->str_alloc.a]++;
                if (in->str_alloc.b != IR_VAL_NONE && in->str_alloc.b < fn->nvalues) {
                    total_uses[in->str_alloc.b]++;
                }
                break;
            case IR_LIST_SET:
                if (in->list_set.list < fn->nvalues) total_uses[in->list_set.list]++;
                if (in->list_set.index < fn->nvalues) total_uses[in->list_set.index]++;
                if (in->list_set.val < fn->nvalues) total_uses[in->list_set.val]++;
                break;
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
                if (in->map_op.map < fn->nvalues) total_uses[in->map_op.map]++;
                if (in->map_op.key != IR_VAL_NONE && in->map_op.key < fn->nvalues) {
                    total_uses[in->map_op.key]++;
                }
                if (in->map_op.val != IR_VAL_NONE && in->map_op.val < fn->nvalues) {
                    total_uses[in->map_op.val]++;
                }
                break;
            case IR_RTCALL:
                for (uint32_t k = 0; k < in->rtcall.nargs; k++) {
                    if (in->rtcall.args[k] < fn->nvalues) total_uses[in->rtcall.args[k]]++;
                }
                break;
            case IR_FIELD_GET:
            case IR_TUPLE_GET:
                if (in->field_get.base < fn->nvalues) total_uses[in->field_get.base]++;
                break;
            case IR_CHECK:
                if (in->check.operand < fn->nvalues) total_uses[in->check.operand]++;
                break;
            case IR_FIELD_SET:
                if (in->field_set.val < fn->nvalues) total_uses[in->field_set.val]++;
                break;
            case IR_STR_BUILD:
                for (uint32_t k = 0; k < in->str_build.part_count; k++) {
                    ir_str_part_t p = fn->str_parts.items[in->str_build.part_start + k];
                    if (p.is_hole && p.val < fn->nvalues) total_uses[p.val]++;
                }
                break;
            case IR_CALL:
                if (in->call.env != IR_VAL_NONE && in->call.env < fn->nvalues) {
                    total_uses[in->call.env]++;
                }
                for (uint32_t k = 0; k < in->call.arg_count; k++) {
                    ir_val_t av = fn->args.items[in->call.arg_start + k];
                    if (av < fn->nvalues) total_uses[av]++;
                }
                break;
            default:
                break;
            }
        }
        if (blk->term.kind == IR_TERM_RET && blk->term.ret_val != IR_VAL_NONE &&
            blk->term.ret_val < fn->nvalues) {
            total_uses[blk->term.ret_val]++;
        }
    }

    /* Identify intra-block loads of slots, and of parts of them, that can be borrowed with zero
     * retain/release. */
    for (size_t b = 0; b < fn->blocks.len; b++) {
        const ir_block_t *blk = &fn->blocks.items[b];
        for (uint32_t i = 0; i < blk->inst_count; i++) {
            const ir_inst_t *in = &fn->insts.items[blk->first_inst + i];
            if (in->result >= fn->nvalues || !val_rc[in->result]) {
                continue;
            }
            ir_val_t v = in->result;
            ir_slot_id_t s = 0;
            if (in->op == IR_LOAD_SLOT) {
                s = in->slot_op.slot;
            } else if ((in->op == IR_FIELD_GET || in->op == IR_TUPLE_GET) &&
                       in->field_get.base < fn->nvalues && elided_borrow[in->field_get.base]) {
                s = owner[in->field_get.base];
            } else {
                continue;
            }
            if (total_uses[v] == 0) {
                continue;
            }
            if (blk->term.kind == IR_TERM_RET && blk->term.ret_val == v) {
                continue;
            }
            if (blk->term.kind == IR_TERM_COND_BR && blk->term.cond == v) {
                continue;
            }
            uint32_t seen = 0;
            bool ok = true;
            for (uint32_t j = i + 1; j < blk->inst_count && seen < total_uses[v]; j++) {
                const ir_inst_t *cur = &fn->insts.items[blk->first_inst + j];
                if (rc_inst_uses_val(fn, cur, v)) {
                    if (!rc_inst_borrows_only_val(mod, fn, cur, v, param_borrowed)) {
                        ok = false;
                        break;
                    }
                    seen++;
                }
                if (seen < total_uses[v] && rc_inst_may_clobber_slot(cur, s)) {
                    ok = false;
                    break;
                }
            }
            if (ok && seen == total_uses[v]) {
                elided_borrow[v] = true;
                owner[v] = s;
            }
        }
    }

    ir_inst_array_t rebuilt = {0};
    if (!array_reserve(arena, &rebuilt, fn->insts.len + fn->slots.len * 4 + 16)) {
        return false;
    }

    for (size_t b = 0; b < fn->blocks.len; b++) {
        ir_block_t *blk = &fn->blocks.items[b];
        uint32_t new_first = (uint32_t)rebuilt.len;
        for (uint32_t i = 0; i < blk->inst_count; i++) {
            ir_inst_t in = fn->insts.items[blk->first_inst + i];

            /* Release existing RC value held in slot before overwriting it. */
            if (in.op == IR_STORE_SLOT && in.slot_op.slot < fn->slots.len &&
                slot_rc[in.slot_op.slot] &&
                !rc_param_is_borrowed(fn, param_borrowed, in.slot_op.slot)) {
                if (!push_release_slot(arena, &rebuilt, in.slot_op.slot,
                                       fn->slots.items[in.slot_op.slot].type)) {
                    return false;
                }
            }

            /* Release every owned RC slot of scope `S` before `region.exit S` / `scope.exit S`. */
            if (in.op == IR_REGION_EXIT || in.op == IR_SCOPE_EXIT) {
                bool region_exists_for_scope = false;
                if (in.op == IR_SCOPE_EXIT) {
                    if (i > 0 && fn->insts.items[blk->first_inst + i - 1].op == IR_REGION_EXIT &&
                        fn->insts.items[blk->first_inst + i - 1].scope_id == in.scope_id) {
                        region_exists_for_scope = true;
                    }
                }
                if (!region_exists_for_scope) {
                    for (size_t s = 0; s < fn->slots.len; s++) {
                        if (slot_rc[s] && fn->slots.items[s].scope_id == in.scope_id &&
                            !rc_param_is_borrowed(fn, param_borrowed, (ir_slot_id_t)s)) {
                            if (!push_release_slot(arena, &rebuilt, (ir_slot_id_t)s,
                                                   fn->slots.items[s].type)) {
                                return false;
                            }
                        }
                    }
                }
            }

            if (!array_push(arena, &rebuilt, in)) {
                return false;
            }

            /* Copies out of slots/fields/tuples/lists/maps produce a fresh owned ref via retain,
             * unless the load was proven to be a safe intra-block borrow. */
            if ((in.op == IR_LOAD_SLOT || in.op == IR_FIELD_GET || in.op == IR_TUPLE_GET ||
                 in.op == IR_LIST_GET || in.op == IR_MAP_GET || in.op == IR_UNION_UNWRAP) &&
                in.result < fn->nvalues && val_rc[in.result] && !elided_borrow[in.result]) {
                if (!push_retain(arena, &rebuilt, in.result, in.type)) {
                    return false;
                }
            }

            /* Extra retains for non-elided values used multiple times; release for 0 uses. */
            if (in.result < fn->nvalues && val_rc[in.result] && !elided_borrow[in.result] &&
                ir_type_is_rc_capable(mod, in.type)) {
                uint32_t nu = total_uses[in.result];
                if (nu == 0) {
                    if (!push_release(arena, &rebuilt, in.result, in.type)) {
                        return false;
                    }
                } else {
                    for (uint32_t k = 1; k < nu; k++) {
                        if (!push_retain(arena, &rebuilt, in.result, in.type)) {
                            return false;
                        }
                    }
                }
            }

            /* Release non-elided borrowed operands after non-transferring consumers. */
            switch (in.op) {
            case IR_PRINT:
            case IR_SLEEP_MS:
            case IR_UNION_TAG:
            case IR_LIST_LEN:
            case IR_STR_LEN:
            case IR_STR_PARSE_INT:
            case IR_STR_PARSE_FLOAT:
            case IR_JOIN:
                if (in.unop.operand < fn->nvalues && val_rc[in.unop.operand] &&
                    !elided_borrow[in.unop.operand]) {
                    if (!push_release(arena, &rebuilt, in.unop.operand, val_ty[in.unop.operand])) {
                        return false;
                    }
                }
                break;
            case IR_STR_SLICE:
                if (in.str_slice.str < fn->nvalues && val_rc[in.str_slice.str] &&
                    !elided_borrow[in.str_slice.str]) {
                    if (!push_release(arena, &rebuilt, in.str_slice.str,
                                      val_ty[in.str_slice.str])) {
                        return false;
                    }
                }
                break;
            case IR_STR_CASE:
            case IR_STR_REPEAT:
            case IR_STR_JOIN:
                if (in.str_alloc.a < fn->nvalues && val_rc[in.str_alloc.a] &&
                    !elided_borrow[in.str_alloc.a]) {
                    if (!push_release(arena, &rebuilt, in.str_alloc.a, val_ty[in.str_alloc.a])) {
                        return false;
                    }
                }
                if (in.str_alloc.b != IR_VAL_NONE && in.str_alloc.b < fn->nvalues &&
                    val_rc[in.str_alloc.b] && !elided_borrow[in.str_alloc.b]) {
                    if (!push_release(arena, &rebuilt, in.str_alloc.b, val_ty[in.str_alloc.b])) {
                        return false;
                    }
                }
                break;
            case IR_UNION_UNWRAP:
                if (in.union_op.operand < fn->nvalues && val_rc[in.union_op.operand] &&
                    !elided_borrow[in.union_op.operand]) {
                    if (!push_release(arena, &rebuilt, in.union_op.operand,
                                      val_ty[in.union_op.operand])) {
                        return false;
                    }
                }
                break;
            case IR_LIST_GET:
            case IR_STR_GET:
            case IR_LIST_PUSH:
                if (in.binop.lhs < fn->nvalues && val_rc[in.binop.lhs] &&
                    !elided_borrow[in.binop.lhs]) {
                    if (!push_release(arena, &rebuilt, in.binop.lhs, val_ty[in.binop.lhs])) {
                        return false;
                    }
                }
                break;
            case IR_LIST_SET:
                if (in.list_set.list < fn->nvalues && val_rc[in.list_set.list] &&
                    !elided_borrow[in.list_set.list]) {
                    if (!push_release(arena, &rebuilt, in.list_set.list, val_ty[in.list_set.list])) {
                        return false;
                    }
                }
                break;
            case IR_MAP_PUT:
            case IR_MAP_LEN:
            case IR_MAP_SEED:
            case IR_MAP_KEYS:
            case IR_MAP_VALUES:
            case IR_MAP_ENTRIES:
                if (in.map_op.map < fn->nvalues && val_rc[in.map_op.map] &&
                    !elided_borrow[in.map_op.map]) {
                    if (!push_release(arena, &rebuilt, in.map_op.map, val_ty[in.map_op.map])) {
                        return false;
                    }
                }
                break;
            case IR_MAP_GET:
            case IR_MAP_REMOVE:
            case IR_MAP_HAS:
            case IR_MAP_HASH_KEY:
            case IR_MAP_BUCKET_INDEX:
                if (in.map_op.map < fn->nvalues && val_rc[in.map_op.map] &&
                    !elided_borrow[in.map_op.map]) {
                    if (!push_release(arena, &rebuilt, in.map_op.map, val_ty[in.map_op.map])) {
                        return false;
                    }
                }
                if (in.map_op.key != IR_VAL_NONE && in.map_op.key < fn->nvalues &&
                    val_rc[in.map_op.key] && !elided_borrow[in.map_op.key]) {
                    if (!push_release(arena, &rebuilt, in.map_op.key, val_ty[in.map_op.key])) {
                        return false;
                    }
                }
                break;
            case IR_RTCALL:
                for (uint32_t k = 0; k < in.rtcall.nargs; k++) {
                    ir_val_t av = in.rtcall.args[k];
                    if (av < fn->nvalues && val_rc[av] && !elided_borrow[av] &&
                        !push_release(arena, &rebuilt, av, val_ty[av])) {
                        return false;
                    }
                }
                break;
            case IR_FIELD_GET:
            case IR_TUPLE_GET:
                if (in.field_get.base < fn->nvalues && val_rc[in.field_get.base] &&
                    !elided_borrow[in.field_get.base]) {
                    if (!push_release(arena, &rebuilt, in.field_get.base, val_ty[in.field_get.base])) {
                        return false;
                    }
                }
                break;
            case IR_BINOP:
                if (in.binop.lhs < fn->nvalues && val_rc[in.binop.lhs] &&
                    !elided_borrow[in.binop.lhs]) {
                    if (!push_release(arena, &rebuilt, in.binop.lhs, val_ty[in.binop.lhs])) {
                        return false;
                    }
                }
                if (in.binop.rhs < fn->nvalues && val_rc[in.binop.rhs] &&
                    !elided_borrow[in.binop.rhs]) {
                    if (!push_release(arena, &rebuilt, in.binop.rhs, val_ty[in.binop.rhs])) {
                        return false;
                    }
                }
                break;
            case IR_STR_BUILD:
                for (uint32_t k = 0; k < in.str_build.part_count; k++) {
                    ir_str_part_t p = fn->str_parts.items[in.str_build.part_start + k];
                    if (p.is_hole && p.val < fn->nvalues && val_rc[p.val] &&
                        !elided_borrow[p.val]) {
                        if (!push_release(arena, &rebuilt, p.val, p.type)) {
                            return false;
                        }
                    }
                }
                break;
            case IR_CALL_INDIRECT:
                if (in.call_indirect.callee < fn->nvalues && val_rc[in.call_indirect.callee] &&
                    !elided_borrow[in.call_indirect.callee]) {
                    if (!push_release(arena, &rebuilt, in.call_indirect.callee,
                                      val_ty[in.call_indirect.callee])) {
                        return false;
                    }
                }
                for (uint32_t k = 0; k < in.call_indirect.arg_count; k++) {
                    ir_val_t av = fn->args.items[in.call_indirect.arg_start + k];
                    if (av < fn->nvalues && val_rc[av] && !elided_borrow[av]) {
                        if (!push_release(arena, &rebuilt, av, val_ty[av])) {
                            return false;
                        }
                    }
                }
                break;
            case IR_CALL: {
                if (in.call.env != IR_VAL_NONE && in.call.env < fn->nvalues &&
                    val_rc[in.call.env] && !elided_borrow[in.call.env]) {
                    if (!push_release(arena, &rebuilt, in.call.env, val_ty[in.call.env])) {
                        return false;
                    }
                }
                /* Release non-elided args passed to borrowed parameters (caller retains ownership). */
                instance_id_t g = in.call.target;
                if (param_borrowed != nullptr && g < mod->fns.len) {
                    for (uint32_t k = 0; k < in.call.arg_count && k < mod->fns.items[g].nparams; k++) {
                        ir_val_t av = fn->args.items[in.call.arg_start + k];
                        if (param_borrowed[g][k] && av < fn->nvalues && val_rc[av] &&
                            !elided_borrow[av]) {
                            if (!push_release(arena, &rebuilt, av, val_ty[av])) {
                                return false;
                            }
                        }
                    }
                }
                break;
            }
            default:
                break;
            }
        }
        blk->first_inst = new_first;
        blk->inst_count = (uint32_t)(rebuilt.len - new_first);
    }
    fn->insts = rebuilt;
    return true;
}

bool ir_insert_rc(arena_t *arena, ir_module_t *mod, const bool *const *param_borrowed) {
    bool **val_rc = nullptr;
    bool **slot_rc = nullptr;
    if (!rc_compute_may_be_rc(arena, mod, &val_rc, &slot_rc)) {
        mod->oom = true;
        return false;
    }
    for (size_t f = 0; f < mod->fns.len; f++) {
        if (!insert_rc_for_fn(arena, mod, &mod->fns.items[f], val_rc[f], slot_rc[f],
                              param_borrowed)) {
            mod->oom = true;
            return false;
        }
    }
    return true;
}
