/*
 * ir/rc.c - `may_be_rc` analysis, borrow elision, and RC op insertion.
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
 * - Otherwise, loads/field gets/list gets retain to produce an owned ref,
 *   multi-use values emit `uses - 1` extra retains, 0-use values emit a
 *   release, slot overwrites and scope exits emit `release.slot`, and
 *   non-transferring consumers release borrowed operands after use.
 */

#include "ir/rc.h"

#include <stdint.h>

static bool is_param_slot(const ir_fn_t *fn, ir_slot_id_t slot, int32_t *out_idx) {
    for (uint32_t p = 0; p < fn->nparams; p++) {
        if (fn->params[p] == slot) {
            if (out_idx != nullptr) {
                *out_idx = (int32_t)p;
            }
            return true;
        }
    }
    return false;
}

static bool param_is_borrowed(const ir_fn_t *fn, const bool *const *param_borrowed,
                              ir_slot_id_t slot) {
    if (param_borrowed == nullptr || fn->id >= 0xFFFFFFFFu) {
        return false;
    }
    int32_t p = -1;
    if (!is_param_slot(fn, slot, &p)) {
        return false;
    }
    return param_borrowed[fn->id] != nullptr && param_borrowed[fn->id][p];
}

static bool inst_borrows_only_val(const ir_module_t *mod, const ir_fn_t *fn,
                                  const ir_inst_t *in, ir_val_t v,
                                  const bool *const *param_borrowed) {
    switch (in->op) {
    case IR_STORE_SLOT:
        return in->slot_op.val != v;
    case IR_STRUCT_INIT:
        for (uint32_t k = 0; k < in->struct_init.arg_count; k++) {
            if (fn->args.items[in->struct_init.arg_start + k] == v) return false;
        }
        return true;
    case IR_LIST_NEW:
        for (uint32_t k = 0; k < in->list_new.arg_count; k++) {
            if (fn->args.items[in->list_new.arg_start + k] == v) return false;
        }
        return true;
    case IR_FIELD_SET:
        return in->field_set.val != v;
    case IR_LIST_SET:
        /* Borrowing the list target is fine; storing `v` as the element transfers it. */
        return in->list_set.val != v;
    case IR_LIST_PUSH:
        return in->binop.rhs != v;
    case IR_CALL: {
        instance_id_t g = in->call.target;
        for (uint32_t k = 0; k < in->call.arg_count; k++) {
            if (fn->args.items[in->call.arg_start + k] == v) {
                bool cb = (param_borrowed != nullptr && g < mod->fns.len &&
                           k < mod->fns.items[g].nparams && param_borrowed[g][k]);
                if (!cb) {
                    return false;
                }
            }
        }
        return true;
    }
    default:
        /* IR_LIST_LEN, IR_LIST_GET, IR_FIELD_GET, IR_PRINT, IR_BINOP, IR_STR_BUILD */
        return true;
    }
}

/*
 * True if instruction `in` can invalidate or release slot `s` while a borrowed
 * load from `s` is live.
 */
static bool inst_may_clobber_slot(const ir_module_t *mod, const ir_fn_t *fn,
                                  const ir_inst_t *in, ir_slot_id_t s,
                                  const bool *const *param_borrowed) {
    if (in->op == IR_STORE_SLOT && in->slot_op.slot == s) {
        return true;
    }
    if (in->op == IR_RELEASE_SLOT && in->slot_op.slot == s) {
        return true;
    }
    if (in->op == IR_FIELD_SET && in->field_set.slot == s) {
        return true;
    }
    if (in->op == IR_REGION_EXIT || in->op == IR_SCOPE_EXIT) {
        return true;
    }
    /* Writing an RC-capable element into a list or shape field might drop an
     * aliased container stored elsewhere; scalar writes (e.g. [i64]) cannot. */
    if ((in->op == IR_LIST_SET || in->op == IR_FIELD_SET) &&
        ir_type_is_rc_capable(mod, in->aux_type)) {
        return true;
    }
    /* A call where every RC argument is borrowed cannot release the caller's
     * slot `s` except via writing an RC element into an aliased container. */
    if (in->op == IR_CALL) {
        instance_id_t g = in->call.target;
        if (g >= mod->fns.len || param_borrowed == nullptr) {
            return true;
        }
        const ir_fn_t *callee = &mod->fns.items[g];
        for (uint32_t k = 0; k < callee->nparams; k++) {
            ir_slot_id_t ps = callee->params[k];
            if (ps < callee->slots.len &&
                ir_type_is_rc_capable(mod, callee->slots.items[ps].type) &&
                !param_borrowed[g][k]) {
                return true;
            }
        }
        /* Conservatively treat a callee that writes RC elements to a list/field
         * as potentially releasing an aliased slot. */
        for (size_t cb = 0; cb < callee->blocks.len; cb++) {
            const ir_block_t *cblk = &callee->blocks.items[cb];
            for (uint32_t ci = 0; ci < cblk->inst_count; ci++) {
                const ir_inst_t *cin = &callee->insts.items[cblk->first_inst + ci];
                if ((cin->op == IR_LIST_SET || cin->op == IR_FIELD_SET) &&
                    ir_type_is_rc_capable(mod, cin->aux_type)) {
                    return true;
                }
            }
        }
        (void)fn;
    }
    return false;
}

static bool inst_uses_val(const ir_fn_t *fn, const ir_inst_t *in, ir_val_t v) {
    switch (in->op) {
    case IR_STORE_SLOT:
        return in->slot_op.val == v;
    case IR_STRUCT_INIT:
        for (uint32_t k = 0; k < in->struct_init.arg_count; k++) {
            if (fn->args.items[in->struct_init.arg_start + k] == v) return true;
        }
        return false;
    case IR_LIST_NEW:
        for (uint32_t k = 0; k < in->list_new.arg_count; k++) {
            if (fn->args.items[in->list_new.arg_start + k] == v) return true;
        }
        return false;
    case IR_LIST_LEN:
    case IR_PRINT:
    case IR_SLEEP_MS:
        return in->unop.operand == v;
    case IR_LIST_GET:
    case IR_LIST_PUSH:
    case IR_BINOP:
        return in->binop.lhs == v || in->binop.rhs == v;
    case IR_LIST_SET:
        return in->list_set.list == v || in->list_set.index == v || in->list_set.val == v;
    case IR_FIELD_GET:
        return in->field_get.base == v;
    case IR_FIELD_SET:
        return in->field_set.val == v;
    case IR_STR_BUILD:
        for (uint32_t k = 0; k < in->str_build.part_count; k++) {
            ir_str_part_t p = fn->str_parts.items[in->str_build.part_start + k];
            if (p.is_hole && p.val == v) return true;
        }
        return false;
    case IR_CALL:
        for (uint32_t k = 0; k < in->call.arg_count; k++) {
            if (fn->args.items[in->call.arg_start + k] == v) return true;
        }
        return false;
    default:
        return false;
    }
}

/*
 * Computes per-function `may_be_rc` flags for values and slots across the
 * entire module.
 *
 * Literal strings (owner == NULL) and region-only allocations leave
 * `may_be_rc == false`, so literal-string and pure-region programs emit zero
 * `retain`/`release` instructions.
 */
static bool compute_may_be_rc(arena_t *arena, const ir_module_t *mod,
                              bool ***val_rc_out, bool ***slot_rc_out) {
    size_t nfns = mod->fns.len;
    bool **val_rc = arena_alloc_zeroed(arena, nfns * sizeof *val_rc);
    bool **slot_rc = arena_alloc_zeroed(arena, nfns * sizeof *slot_rc);
    if (val_rc == nullptr || slot_rc == nullptr) {
        return false;
    }
    for (size_t f = 0; f < nfns; f++) {
        const ir_fn_t *fn = &mod->fns.items[f];
        size_t nv = fn->nvalues > 0 ? fn->nvalues : 1;
        size_t ns = fn->slots.len > 0 ? fn->slots.len : 1;
        val_rc[f] = arena_alloc_zeroed(arena, nv * sizeof(bool));
        slot_rc[f] = arena_alloc_zeroed(arena, ns * sizeof(bool));
        if (val_rc[f] == nullptr || slot_rc[f] == nullptr) {
            return false;
        }
    }

    bool *fn_ret_rc = arena_alloc_zeroed(arena, nfns * sizeof(bool));
    if (fn_ret_rc == nullptr) {
        return false;
    }

    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t f = 0; f < nfns; f++) {
            const ir_fn_t *fn = &mod->fns.items[f];
            bool *vr = val_rc[f];
            bool *sr = slot_rc[f];

            for (size_t b = 0; b < fn->blocks.len; b++) {
                const ir_block_t *blk = &fn->blocks.items[b];
                for (uint32_t i = 0; i < blk->inst_count; i++) {
                    const ir_inst_t *in = &fn->insts.items[blk->first_inst + i];
                    if (ir_inst_allocates(in) && ir_inst_alloc_kind(in) == IR_ALLOC_RC &&
                        ir_type_is_rc_capable(mod, in->type) && in->result < fn->nvalues) {
                        if (!vr[in->result]) {
                            vr[in->result] = true;
                            changed = true;
                        }
                    }
                    switch (in->op) {
                    case IR_LOAD_SLOT:
                        if (in->result < fn->nvalues && in->slot_op.slot < fn->slots.len &&
                            sr[in->slot_op.slot] && ir_type_is_rc_capable(mod, in->type) &&
                            !vr[in->result]) {
                            vr[in->result] = true;
                            changed = true;
                        }
                        break;
                    case IR_STORE_SLOT:
                        if (in->slot_op.slot < fn->slots.len && in->slot_op.val < fn->nvalues &&
                            vr[in->slot_op.val] &&
                            ir_type_is_rc_capable(mod, fn->slots.items[in->slot_op.slot].type) &&
                            !sr[in->slot_op.slot]) {
                            sr[in->slot_op.slot] = true;
                            changed = true;
                        }
                        break;
                    case IR_STRUCT_INIT:
                        if (in->result < fn->nvalues && ir_type_is_rc_capable(mod, in->type)) {
                            for (uint32_t k = 0; k < in->struct_init.arg_count; k++) {
                                ir_val_t av = fn->args.items[in->struct_init.arg_start + k];
                                if (av < fn->nvalues && vr[av] && !vr[in->result]) {
                                    vr[in->result] = true;
                                    changed = true;
                                }
                            }
                        }
                        break;
                    case IR_FIELD_GET:
                        if (in->result < fn->nvalues && in->field_get.base < fn->nvalues &&
                            vr[in->field_get.base] && ir_type_is_rc_capable(mod, in->type) &&
                            !vr[in->result]) {
                            vr[in->result] = true;
                            changed = true;
                        }
                        break;
                    case IR_FIELD_SET:
                        if (in->field_set.slot < fn->slots.len && in->field_set.val < fn->nvalues &&
                            vr[in->field_set.val] &&
                            ir_type_is_rc_capable(mod, fn->slots.items[in->field_set.slot].type) &&
                            !sr[in->field_set.slot]) {
                            sr[in->field_set.slot] = true;
                            changed = true;
                        }
                        break;
                    case IR_LIST_GET:
                        if (in->result < fn->nvalues && in->binop.lhs < fn->nvalues &&
                            vr[in->binop.lhs] && ir_type_is_rc_capable(mod, in->type) &&
                            !vr[in->result]) {
                            vr[in->result] = true;
                            changed = true;
                        }
                        break;
                    case IR_CALL: {
                        instance_id_t g = in->call.target;
                        if (g < nfns) {
                            const ir_fn_t *callee = &mod->fns.items[g];
                            for (uint32_t k = 0; k < in->call.arg_count && k < callee->nparams; k++) {
                                ir_val_t av = fn->args.items[in->call.arg_start + k];
                                ir_slot_id_t ps = callee->params[k];
                                if (av < fn->nvalues && vr[av] && ps < callee->slots.len &&
                                    ir_type_is_rc_capable(mod, callee->slots.items[ps].type) &&
                                    !slot_rc[g][ps]) {
                                    slot_rc[g][ps] = true;
                                    changed = true;
                                }
                            }
                            if (in->result < fn->nvalues && fn_ret_rc[g] &&
                                ir_type_is_rc_capable(mod, in->type) && !vr[in->result]) {
                                vr[in->result] = true;
                                changed = true;
                            }
                        }
                        break;
                    }
                    default:
                        break;
                    }
                }
                if (blk->term.kind == IR_TERM_RET && blk->term.ret_val != IR_VAL_NONE &&
                    blk->term.ret_val < fn->nvalues && vr[blk->term.ret_val] && !fn_ret_rc[f]) {
                    fn_ret_rc[f] = true;
                    changed = true;
                }
            }
        }
    }

    *val_rc_out = val_rc;
    *slot_rc_out = slot_rc;
    return true;
}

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
    if (val_ty == nullptr || total_uses == nullptr || elided_borrow == nullptr) {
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
            case IR_LIST_LEN:
            case IR_PRINT:
            case IR_SLEEP_MS:
                if (in->unop.operand < fn->nvalues) total_uses[in->unop.operand]++;
                break;
            case IR_LIST_GET:
            case IR_LIST_PUSH:
            case IR_BINOP:
                if (in->binop.lhs < fn->nvalues) total_uses[in->binop.lhs]++;
                if (in->binop.rhs < fn->nvalues) total_uses[in->binop.rhs]++;
                break;
            case IR_LIST_SET:
                if (in->list_set.list < fn->nvalues) total_uses[in->list_set.list]++;
                if (in->list_set.index < fn->nvalues) total_uses[in->list_set.index]++;
                if (in->list_set.val < fn->nvalues) total_uses[in->list_set.val]++;
                break;
            case IR_FIELD_GET:
                if (in->field_get.base < fn->nvalues) total_uses[in->field_get.base]++;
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

    /* Identify intra-block slot loads that can be borrowed with zero retain/release. */
    for (size_t b = 0; b < fn->blocks.len; b++) {
        const ir_block_t *blk = &fn->blocks.items[b];
        for (uint32_t i = 0; i < blk->inst_count; i++) {
            const ir_inst_t *in = &fn->insts.items[blk->first_inst + i];
            if (in->op != IR_LOAD_SLOT || in->result >= fn->nvalues || !val_rc[in->result]) {
                continue;
            }
            ir_val_t v = in->result;
            ir_slot_id_t s = in->slot_op.slot;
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
                if (inst_uses_val(fn, cur, v)) {
                    if (!inst_borrows_only_val(mod, fn, cur, v, param_borrowed)) {
                        ok = false;
                        break;
                    }
                    seen++;
                }
                if (seen < total_uses[v] && inst_may_clobber_slot(mod, fn, cur, s, param_borrowed)) {
                    ok = false;
                    break;
                }
            }
            if (ok && seen == total_uses[v]) {
                elided_borrow[v] = true;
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
                !param_is_borrowed(fn, param_borrowed, in.slot_op.slot)) {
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
                            !param_is_borrowed(fn, param_borrowed, (ir_slot_id_t)s)) {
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

            /* Copies out of slots/fields/lists produce a fresh owned ref via retain,
             * unless the load was proven to be a safe intra-block borrow. */
            if ((in.op == IR_LOAD_SLOT || in.op == IR_FIELD_GET || in.op == IR_LIST_GET) &&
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
            case IR_LIST_LEN:
                if (in.unop.operand < fn->nvalues && val_rc[in.unop.operand] &&
                    !elided_borrow[in.unop.operand]) {
                    if (!push_release(arena, &rebuilt, in.unop.operand, val_ty[in.unop.operand])) {
                        return false;
                    }
                }
                break;
            case IR_LIST_GET:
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
            case IR_FIELD_GET:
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
            case IR_CALL: {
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
    if (!compute_may_be_rc(arena, mod, &val_rc, &slot_rc)) {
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
