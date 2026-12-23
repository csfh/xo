/*
 * ir/rc/analyze.c - `may_be_rc` dataflow and borrow-safety queries for RC
 * insertion.
 */

#include "ir/rc/internal.h"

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

static bool is_capture_slot(const ir_fn_t *fn, ir_slot_id_t slot) {
    for (uint32_t c = 0; c < fn->ncaptures; c++) {
        if (fn->captures[c] == slot) {
            return true;
        }
    }
    return false;
}

bool rc_param_is_borrowed(const ir_fn_t *fn, const bool *const *param_borrowed,
                              ir_slot_id_t slot) {
    if (is_capture_slot(fn, slot)) {
        /* Capture slots are owned by the closure env and freed by xo.env.drop. */
        return true;
    }
    if (param_borrowed == nullptr || fn->id >= 0xFFFFFFFFu) {
        return false;
    }
    int32_t p = -1;
    if (!is_param_slot(fn, slot, &p)) {
        return false;
    }
    return param_borrowed[fn->id] != nullptr && param_borrowed[fn->id][p];
}

bool rc_inst_borrows_only_val(const ir_module_t *mod, const ir_fn_t *fn,
                                  const ir_inst_t *in, ir_val_t v,
                                  const bool *const *param_borrowed) {
    switch (in->op) {
    case IR_STORE_SLOT:
        return in->slot_op.val != v;
    case IR_STRUCT_INIT:
    case IR_TUPLE_INIT:
        for (uint32_t k = 0; k < in->struct_init.arg_count; k++) {
            if (fn->args.items[in->struct_init.arg_start + k] == v) return false;
        }
        return true;
    case IR_LIST_NEW:
        for (uint32_t k = 0; k < in->list_new.arg_count; k++) {
            if (fn->args.items[in->list_new.arg_start + k] == v) return false;
        }
        return true;
    case IR_CLOSURE_NEW:
        for (uint32_t k = 0; k < in->closure_new.arg_count; k++) {
            if (fn->args.items[in->closure_new.arg_start + k] == v) return false;
        }
        return true;
    case IR_SPAWN:
        /* `IR_SPAWN` transfers ownership of every captured/argument value into the task env. */
        for (uint32_t k = 0; k < in->spawn.arg_count; k++) {
            if (fn->args.items[in->spawn.arg_start + k] == v) return false;
        }
        return true;
    case IR_JOIN:
        /* `IR_JOIN` borrows the handle without consuming it. */
        return true;
    case IR_UNION_WRAP:
        return in->union_op.operand != v;
    case IR_UNION_TAG:
    case IR_UNION_UNWRAP:
        return true;
    case IR_CALL_INDIRECT:
        /* Indirect calls borrow both callee and all args (thunk retains owned args). */
        return true;
    case IR_FIELD_SET:
        return in->field_set.val != v;
    case IR_LIST_SET:
        /* Borrowing the list target is fine; storing `v` as the element transfers it. */
        return in->list_set.val != v;
    case IR_LIST_PUSH:
        return in->binop.rhs != v;
    case IR_MAP_PUT:
        return in->map_op.key != v && in->map_op.val != v;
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
bool rc_inst_may_clobber_slot(const ir_module_t *mod, const ir_fn_t *fn,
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
    /* Writing an RC-capable element into a list, map, or shape field might drop an
     * aliased container stored elsewhere; scalar writes (e.g. [i64]) cannot. */
    if ((in->op == IR_LIST_SET || in->op == IR_FIELD_SET) &&
        ir_type_is_rc_capable(mod, in->aux_type)) {
        return true;
    }
    if ((in->op == IR_MAP_PUT || in->op == IR_MAP_REMOVE) &&
        (ir_type_is_rc_capable(mod, in->map_op.key_type) ||
         ir_type_is_rc_capable(mod, in->map_op.val_type))) {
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
                if ((cin->op == IR_MAP_PUT || cin->op == IR_MAP_REMOVE) &&
                    (ir_type_is_rc_capable(mod, cin->map_op.key_type) ||
                     ir_type_is_rc_capable(mod, cin->map_op.val_type))) {
                    return true;
                }
            }
        }
        (void)fn;
    }
    if (in->op == IR_CALL_INDIRECT || in->op == IR_SPAWN || in->op == IR_JOIN ||
        in->op == IR_JOIN_FRAME_EXIT) {
        return true;
    }
    return false;
}

bool rc_inst_uses_val(const ir_fn_t *fn, const ir_inst_t *in, ir_val_t v) {
    switch (in->op) {
    case IR_STORE_SLOT:
        return in->slot_op.val == v;
    case IR_STRUCT_INIT:
    case IR_TUPLE_INIT:
        for (uint32_t k = 0; k < in->struct_init.arg_count; k++) {
            if (fn->args.items[in->struct_init.arg_start + k] == v) return true;
        }
        return false;
    case IR_LIST_NEW:
        for (uint32_t k = 0; k < in->list_new.arg_count; k++) {
            if (fn->args.items[in->list_new.arg_start + k] == v) return true;
        }
        return false;
    case IR_CLOSURE_NEW:
        for (uint32_t k = 0; k < in->closure_new.arg_count; k++) {
            if (fn->args.items[in->closure_new.arg_start + k] == v) return true;
        }
        return false;
    case IR_SPAWN:
        for (uint32_t k = 0; k < in->spawn.arg_count; k++) {
            if (fn->args.items[in->spawn.arg_start + k] == v) return true;
        }
        return false;
    case IR_JOIN:
        return in->unop.operand == v;
    case IR_CALL_INDIRECT:
        if (in->call_indirect.callee == v) return true;
        for (uint32_t k = 0; k < in->call_indirect.arg_count; k++) {
            if (fn->args.items[in->call_indirect.arg_start + k] == v) return true;
        }
        return false;
    case IR_UNION_WRAP:
    case IR_UNION_UNWRAP:
        return in->union_op.operand == v;
    case IR_UNION_TAG:
    case IR_LIST_LEN:
    case IR_STR_LEN:
    case IR_STR_PARSE_INT:
    case IR_STR_PARSE_FLOAT:
    case IR_PRINT:
    case IR_SLEEP_MS:
        return in->unop.operand == v;
    case IR_LIST_GET:
    case IR_STR_GET:
    case IR_LIST_PUSH:
    case IR_BINOP:
        return in->binop.lhs == v || in->binop.rhs == v;
    case IR_STR_SLICE:
        return in->str_slice.str == v || in->str_slice.start == v || in->str_slice.end == v;
    case IR_STR_CASE:
    case IR_STR_REPEAT:
    case IR_STR_JOIN:
        return in->str_alloc.a == v ||
               (in->str_alloc.b != IR_VAL_NONE && in->str_alloc.b == v);
    case IR_LIST_SET:
        return in->list_set.list == v || in->list_set.index == v || in->list_set.val == v;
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
        return in->map_op.map == v ||
               (in->map_op.key != IR_VAL_NONE && in->map_op.key == v) ||
               (in->map_op.val != IR_VAL_NONE && in->map_op.val == v);
    case IR_RTCALL:
        for (uint32_t k = 0; k < in->rtcall.nargs; k++) {
            if (in->rtcall.args[k] == v) return true;
        }
        return false;
    case IR_FIELD_GET:
    case IR_TUPLE_GET:
        return in->field_get.base == v;
    case IR_CHECK:
        return in->check.operand == v;
    case IR_FIELD_SET:
        return in->field_set.val == v;
    case IR_STR_BUILD:
        for (uint32_t k = 0; k < in->str_build.part_count; k++) {
            ir_str_part_t p = fn->str_parts.items[in->str_build.part_start + k];
            if (p.is_hole && p.val == v) return true;
        }
        return false;
    case IR_CALL:
        if (in->call.env == v) return true;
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
bool rc_compute_may_be_rc(arena_t *arena, const ir_module_t *mod,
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
    case IR_TUPLE_INIT:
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
                    case IR_UNION_WRAP:
                        if (in->result < fn->nvalues && in->union_op.operand < fn->nvalues &&
                            vr[in->union_op.operand] && ir_type_is_rc_capable(mod, in->type) &&
                            !vr[in->result]) {
                            vr[in->result] = true;
                            changed = true;
                        }
                        break;
                    case IR_UNION_UNWRAP:
                        if (in->result < fn->nvalues && in->union_op.operand < fn->nvalues &&
                            vr[in->union_op.operand] && ir_type_is_rc_capable(mod, in->type) &&
                            !vr[in->result]) {
                            vr[in->result] = true;
                            changed = true;
                        }
                        break;
                    case IR_FIELD_GET:
    case IR_TUPLE_GET:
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
                    case IR_STR_SLICE:
                        if (in->result < fn->nvalues && in->str_slice.str < fn->nvalues &&
                            vr[in->str_slice.str] && !vr[in->result]) {
                            vr[in->result] = true;
                            changed = true;
                        }
                        break;
                    case IR_MAP_PUT:
                    case IR_MAP_SEED:
                    case IR_MAP_GET:
                    case IR_MAP_REMOVE:
                        if (in->result < fn->nvalues && in->map_op.map < fn->nvalues &&
                            vr[in->map_op.map] && ir_type_is_rc_capable(mod, in->type) &&
                            !vr[in->result]) {
                            vr[in->result] = true;
                            changed = true;
                        }
                        break;
                    case IR_RTCALL:
                        if (!ir_type_is_rc_capable(mod, in->type)) {
                            break;
                        }
                        [[fallthrough]];
                    case IR_MAP_KEYS:
                    case IR_MAP_VALUES:
                    case IR_MAP_ENTRIES:
                        if (in->result < fn->nvalues && !vr[in->result]) {
                            vr[in->result] = true;
                            changed = true;
                        }
                        break;
                    case IR_CLOSURE_NEW: {
                        instance_id_t g = in->closure_new.target;
                        if (g < nfns) {
                            const ir_fn_t *callee = &mod->fns.items[g];
                            for (uint32_t k = 0; k < in->closure_new.arg_count && k < callee->ncaptures; k++) {
                                ir_val_t av = fn->args.items[in->closure_new.arg_start + k];
                                ir_slot_id_t cs = callee->captures[k];
                                if (av < fn->nvalues && vr[av] && cs < callee->slots.len &&
                                    ir_type_is_rc_capable(mod, callee->slots.items[cs].type) &&
                                    !slot_rc[g][cs]) {
                                    slot_rc[g][cs] = true;
                                    changed = true;
                                }
                            }
                        }
                        break;
                    }
                    case IR_SPAWN: {
                        if (in->result < fn->nvalues && !vr[in->result]) {
                            vr[in->result] = true;
                            changed = true;
                        }
                        instance_id_t g = in->spawn.target;
                        if (g < nfns) {
                            const ir_fn_t *callee = &mod->fns.items[g];
                            for (uint32_t k = 0; k < in->spawn.arg_count && k < callee->ncaptures; k++) {
                                ir_val_t av = fn->args.items[in->spawn.arg_start + k];
                                ir_slot_id_t cs = callee->captures[k];
                                if (av < fn->nvalues && vr[av] && cs < callee->slots.len &&
                                    ir_type_is_rc_capable(mod, callee->slots.items[cs].type) &&
                                    !slot_rc[g][cs]) {
                                    slot_rc[g][cs] = true;
                                    changed = true;
                                }
                            }
                        }
                        break;
                    }
                    case IR_JOIN:
                    case IR_JOIN_FRAME_EXIT:
                        if (in->result < fn->nvalues && ir_type_is_rc_capable(mod, in->type) &&
                            !vr[in->result]) {
                            vr[in->result] = true;
                            changed = true;
                        }
                        break;
                    case IR_CALL_INDIRECT:
                        if (in->result < fn->nvalues && ir_type_is_rc_capable(mod, in->type) &&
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

