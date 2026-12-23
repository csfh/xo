/*
 * ir/region/points_to.c - Intra-function points-to and escape fixpoint solver
 * for region inference.
 */

#include "ir/region/internal.h"

#include <stdint.h>

bool region_solve_points_to(fn_ctx_t *ctx, const call_summary_t *summaries, region_pts_t *st) {
    ir_module_t *mod = ctx->mod;
    ir_fn_t *fn = ctx->fn;
    uint32_t nalloc = st->nalloc;
    uint32_t *inst_alloc_idx = st->inst_alloc_idx;
    uint32_t *create_ls = st->create_ls;
    ir_alloc_kind_t *place_kind = st->place_kind;
    uint32_t *place_ls = st->place_ls;
    size_t ns = st->ns;
    uint32_t *slot_ls = st->slot_ls;
    size_t nw = st->nw;
    uint64_t *pts_val = st->pts_val;
    uint64_t *pts_slot = st->pts_slot;
    uint64_t *stored_pts = st->stored_pts;
    bool *is_rc_val = st->is_rc_val;
    bool *is_rc_slot = st->is_rc_slot;

    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t b = 0; b < fn->blocks.len; b++) {
            const ir_block_t *blk = &fn->blocks.items[b];
            for (uint32_t i = 0; i < blk->inst_count; i++) {
                uint32_t idx = blk->first_inst + i;
                const ir_inst_t *in = &fn->insts.items[idx];
                if (ir_inst_allocates(in)) {
                    uint32_t a = inst_alloc_idx[idx];
                    if (in->result < fn->nvalues && place_kind[a] == IR_ALLOC_RC &&
                        !is_rc_val[in->result]) {
                        is_rc_val[in->result] = true;
                        changed = true;
                    }
                    if (in->op == IR_LIST_NEW) {
                        for (uint32_t k = 0; k < in->list_new.arg_count; k++) {
                            ir_val_t av = fn->args.items[in->list_new.arg_start + k];
                            if (av >= fn->nvalues) {
                                continue;
                            }
                            changed |= bitset_or(&stored_pts[a * nw], &pts_val[av * nw], nw);
                            /*
                             * Region lists never run a drop_fn on destroy, so any
                             * list that may hold an RC-owned element is promoted to RC.
                             */
                            if (is_rc_val[av]) {
                                changed |= region_promote_alloc_to_rc(a, place_kind, place_ls);
                            }
                        }
                    } else if (in->op == IR_CLOSURE_NEW) {
                        /*
                         * Erased TYPE_KIND_CLOSURE values participate in RC
                         * retain/release, so their env must always be RC-allocated
                         * (never a region bump pointer).
                         */
                        if (type_is_closure(mod->types, in->type)) {
                            changed |= region_promote_alloc_to_rc(a, place_kind, place_ls);
                        }
                        for (uint32_t k = 0; k < in->closure_new.arg_count; k++) {
                            ir_val_t av = fn->args.items[in->closure_new.arg_start + k];
                            if (av >= fn->nvalues) {
                                continue;
                            }
                            changed |= bitset_or(&stored_pts[a * nw], &pts_val[av * nw], nw);
                            if (is_rc_val[av]) {
                                changed |= region_promote_alloc_to_rc(a, place_kind, place_ls);
                            }
                        }
                    }
                }
                switch (in->op) {
                case IR_LOAD_SLOT:
                    if (in->result < fn->nvalues && in->slot_op.slot < ns) {
                        changed |= bitset_or(&pts_val[in->result * nw],
                                             &pts_slot[in->slot_op.slot * nw], nw);
                        if (is_rc_slot[in->slot_op.slot] && !is_rc_val[in->result]) {
                            is_rc_val[in->result] = true;
                            changed = true;
                        }
                    }
                    break;
                case IR_STORE_SLOT:
                    if (in->slot_op.slot < ns && in->slot_op.val < fn->nvalues) {
                        uint32_t s = in->slot_op.slot;
                        uint32_t v = in->slot_op.val;
                        changed |= bitset_or(&pts_slot[s * nw], &pts_val[v * nw], nw);
                        if (is_rc_val[v] && !is_rc_slot[s]) {
                            is_rc_slot[s] = true;
                            changed = true;
                        }
                        for (uint32_t a = 0; a < nalloc; a++) {
                            if (!bitset_test(&pts_val[v * nw], a)) {
                                continue;
                            }
                            if (is_rc_slot[s]) {
                                changed |= region_promote_alloc_to_rc(a, place_kind, place_ls);
                            } else {
                                changed |= region_promote_alloc_for_slot(ctx, a, create_ls, slot_ls[s],
                                                                  place_kind, place_ls);
                            }
                        }
                    }
                    break;
                case IR_STRUCT_INIT:
                case IR_TUPLE_INIT:
                    if (in->result < fn->nvalues) {
                        uint64_t *dst = &pts_val[in->result * nw];
                        for (uint32_t k = 0; k < in->struct_init.arg_count; k++) {
                            ir_val_t av = fn->args.items[in->struct_init.arg_start + k];
                            if (av >= fn->nvalues) {
                                continue;
                            }
                            changed |= bitset_or(dst, &pts_val[av * nw], nw);
                            if (is_rc_val[av] && !is_rc_val[in->result]) {
                                is_rc_val[in->result] = true;
                                changed = true;
                            }
                        }
                        for (uint32_t a = 0; a < nalloc; a++) {
                            if (bitset_test(dst, a) && is_rc_val[in->result]) {
                                changed |= region_promote_alloc_to_rc(a, place_kind, place_ls);
                            }
                        }
                    }
                    break;
                case IR_FIELD_GET:
                case IR_TUPLE_GET:
                    if (in->result < fn->nvalues && in->field_get.base < fn->nvalues) {
                        changed |= bitset_or(&pts_val[in->result * nw],
                                             &pts_val[in->field_get.base * nw], nw);
                        if (is_rc_val[in->field_get.base] && !is_rc_val[in->result]) {
                            is_rc_val[in->result] = true;
                            changed = true;
                        }
                    }
                    break;
                case IR_UNION_WRAP:
                    if (in->result < fn->nvalues && in->union_op.operand < fn->nvalues) {
                        changed |= bitset_or(&pts_val[in->result * nw],
                                             &pts_val[in->union_op.operand * nw], nw);
                        if (is_rc_val[in->union_op.operand] && !is_rc_val[in->result]) {
                            is_rc_val[in->result] = true;
                            changed = true;
                        }
                        for (uint32_t a = 0; a < nalloc; a++) {
                            if (bitset_test(&pts_val[in->result * nw], a) &&
                                is_rc_val[in->result]) {
                                changed |= region_promote_alloc_to_rc(a, place_kind, place_ls);
                            }
                        }
                    }
                    break;
                case IR_UNION_UNWRAP:
                    if (in->result < fn->nvalues && in->union_op.operand < fn->nvalues) {
                        changed |= bitset_or(&pts_val[in->result * nw],
                                             &pts_val[in->union_op.operand * nw], nw);
                        if (is_rc_val[in->union_op.operand] && !is_rc_val[in->result]) {
                            is_rc_val[in->result] = true;
                            changed = true;
                        }
                    }
                    break;
                case IR_FIELD_SET:
                    if (in->field_set.slot < ns && in->field_set.val < fn->nvalues) {
                        uint32_t s = in->field_set.slot;
                        uint32_t v = in->field_set.val;
                        changed |= bitset_or(&pts_slot[s * nw], &pts_val[v * nw], nw);
                        if (is_rc_val[v] && !is_rc_slot[s]) {
                            is_rc_slot[s] = true;
                            changed = true;
                        }
                        bool container_rc = is_rc_slot[s];
                        uint32_t container_ls = slot_ls[s];
                        for (uint32_t c = 0; c < nalloc; c++) {
                            if (!bitset_test(&pts_slot[s * nw], c)) {
                                continue;
                            }
                            if (place_kind[c] == IR_ALLOC_RC) {
                                container_rc = true;
                                break;
                            }
                            container_ls = container_ls == UINT32_MAX
                                               ? place_ls[c]
                                               : region_lca_local_scope(ctx, container_ls, place_ls[c]);
                        }
                        for (uint32_t a = 0; a < nalloc; a++) {
                            if (!bitset_test(&pts_slot[s * nw], a)) {
                                continue;
                            }
                            if (container_rc) {
                                changed |= region_promote_alloc_to_rc(a, place_kind, place_ls);
                            } else {
                                changed |= region_promote_alloc_for_slot(ctx, a, create_ls, container_ls,
                                                                  place_kind, place_ls);
                            }
                        }
                    }
                    break;
                case IR_LIST_GET:
                    if (in->result < fn->nvalues && in->binop.lhs < fn->nvalues) {
                        uint32_t lv = in->binop.lhs;
                        for (uint32_t c = 0; c < nalloc; c++) {
                            if (bitset_test(&pts_val[lv * nw], c)) {
                                changed |= bitset_or(&pts_val[in->result * nw],
                                                     &stored_pts[c * nw], nw);
                            }
                        }
                        if (is_rc_val[lv] && ir_type_is_rc_capable(mod, in->type) &&
                            !is_rc_val[in->result]) {
                            is_rc_val[in->result] = true;
                            changed = true;
                        }
                    }
                    break;
                case IR_LIST_SET:
                case IR_LIST_PUSH: {
                    ir_val_t lv = in->op == IR_LIST_SET ? in->list_set.list : in->binop.lhs;
                    ir_val_t vv = in->op == IR_LIST_SET ? in->list_set.val : in->binop.rhs;
                    if (lv < fn->nvalues && vv < fn->nvalues) {
                        /* Storing a local allocation into an external container
                         * (parameter or call result) escapes the callee's frame. */
                        if (is_rc_val[lv]) {
                            for (uint32_t a = 0; a < nalloc; a++) {
                                if (bitset_test(&pts_val[vv * nw], a)) {
                                    changed |= region_promote_alloc_to_rc(a, place_kind, place_ls);
                                }
                            }
                        }
                        for (uint32_t c = 0; c < nalloc; c++) {
                            if (!bitset_test(&pts_val[lv * nw], c)) {
                                continue;
                            }
                            changed |= bitset_or(&stored_pts[c * nw], &pts_val[vv * nw], nw);
                            if (is_rc_val[vv]) {
                                changed |= region_promote_alloc_to_rc(c, place_kind, place_ls);
                            }
                            for (uint32_t a = 0; a < nalloc; a++) {
                                if (!bitset_test(&pts_val[vv * nw], a)) {
                                    continue;
                                }
                                if (is_rc_val[lv] || place_kind[c] == IR_ALLOC_RC) {
                                    changed |= region_promote_alloc_to_rc(a, place_kind, place_ls);
                                } else {
                                    changed |= region_promote_alloc_to_scope(ctx, a, place_ls[c],
                                                                      place_kind, place_ls);
                                }
                            }
                        }
                    }
                    break;
                }
                case IR_MAP_PUT: {
                    ir_val_t mv = in->map_op.map;
                    ir_val_t kv = in->map_op.key;
                    ir_val_t vv = in->map_op.val;
                    if (mv < fn->nvalues && in->result < fn->nvalues) {
                        changed |= bitset_or(&pts_val[in->result * nw], &pts_val[mv * nw], nw);
                        if (is_rc_val[mv] && !is_rc_val[in->result]) {
                            is_rc_val[in->result] = true;
                            changed = true;
                        }
                    }
                    ir_val_t elems[2] = {kv, vv};
                    for (uint32_t ei = 0; ei < 2 && mv < fn->nvalues; ei++) {
                        ir_val_t ev = elems[ei];
                        if (ev >= fn->nvalues) {
                            continue;
                        }
                        if (is_rc_val[mv]) {
                            for (uint32_t a = 0; a < nalloc; a++) {
                                if (bitset_test(&pts_val[ev * nw], a)) {
                                    changed |= region_promote_alloc_to_rc(a, place_kind, place_ls);
                                }
                            }
                        }
                        for (uint32_t c = 0; c < nalloc; c++) {
                            if (!bitset_test(&pts_val[mv * nw], c)) {
                                continue;
                            }
                            changed |= bitset_or(&stored_pts[c * nw], &pts_val[ev * nw], nw);
                            if (is_rc_val[ev]) {
                                changed |= region_promote_alloc_to_rc(c, place_kind, place_ls);
                            }
                            for (uint32_t a = 0; a < nalloc; a++) {
                                if (!bitset_test(&pts_val[ev * nw], a)) {
                                    continue;
                                }
                                if (is_rc_val[mv] || place_kind[c] == IR_ALLOC_RC) {
                                    changed |= region_promote_alloc_to_rc(a, place_kind, place_ls);
                                } else {
                                    changed |= region_promote_alloc_to_scope(ctx, a, place_ls[c],
                                                                      place_kind, place_ls);
                                }
                            }
                        }
                    }
                    break;
                }
                case IR_MAP_SEED:
                    if (in->result < fn->nvalues && in->map_op.map < fn->nvalues) {
                        ir_val_t mv = in->map_op.map;
                        changed |= bitset_or(&pts_val[in->result * nw], &pts_val[mv * nw], nw);
                        if (is_rc_val[mv] && !is_rc_val[in->result]) {
                            is_rc_val[in->result] = true;
                            changed = true;
                        }
                        for (uint32_t a = 0; a < nalloc; a++) {
                            if (bitset_test(&pts_val[in->result * nw], a) &&
                                is_rc_val[in->result]) {
                                changed |= region_promote_alloc_to_rc(a, place_kind, place_ls);
                            }
                        }
                    }
                    break;
                case IR_STR_SLICE:
                    if (in->result < fn->nvalues && in->str_slice.str < fn->nvalues) {
                        ir_val_t sv = in->str_slice.str;
                        changed |= bitset_or(&pts_val[in->result * nw], &pts_val[sv * nw], nw);
                        if (is_rc_val[sv] && !is_rc_val[in->result]) {
                            is_rc_val[in->result] = true;
                            changed = true;
                        }
                        for (uint32_t a = 0; a < nalloc; a++) {
                            if (bitset_test(&pts_val[in->result * nw], a) &&
                                is_rc_val[in->result]) {
                                changed |= region_promote_alloc_to_rc(a, place_kind, place_ls);
                            }
                        }
                    }
                    break;
                case IR_MAP_GET:
                case IR_MAP_REMOVE:
                    if (in->result < fn->nvalues && in->map_op.map < fn->nvalues) {
                        ir_val_t mv = in->map_op.map;
                        for (uint32_t c = 0; c < nalloc; c++) {
                            if (bitset_test(&pts_val[mv * nw], c)) {
                                changed |= bitset_or(&pts_val[in->result * nw],
                                                     &stored_pts[c * nw], nw);
                            }
                        }
                        if (is_rc_val[mv] && ir_type_is_rc_capable(mod, in->type) &&
                            !is_rc_val[in->result]) {
                            is_rc_val[in->result] = true;
                            changed = true;
                        }
                    }
                    break;
                case IR_RTCALL:
                    if (in->result < fn->nvalues && ir_type_is_rc_capable(mod, in->type) &&
                        !is_rc_val[in->result]) {
                        is_rc_val[in->result] = true;
                        changed = true;
                    }
                    break;
                case IR_MAP_KEYS:
                case IR_MAP_VALUES:
                case IR_MAP_ENTRIES:
                    if (in->result < fn->nvalues) {
                        if (!is_rc_val[in->result]) {
                            is_rc_val[in->result] = true;
                            changed = true;
                        }
                        ir_val_t mv = in->map_op.map;
                        if (mv < fn->nvalues) {
                            for (uint32_t c = 0; c < nalloc; c++) {
                                if (!bitset_test(&pts_val[mv * nw], c)) {
                                    continue;
                                }
                                for (uint32_t a = 0; a < nalloc; a++) {
                                    if (bitset_test(&stored_pts[c * nw], a)) {
                                        changed |= region_promote_alloc_to_rc(a, place_kind, place_ls);
                                    }
                                }
                            }
                        }
                    }
                    break;
                case IR_PTR_STORE:
                    if (in->binop.lhs < fn->nvalues && in->binop.rhs < fn->nvalues) {
                        uint32_t pv = in->binop.lhs;
                        uint32_t vv = in->binop.rhs;
                        for (uint32_t c = 0; c < nalloc; c++) {
                            if (!bitset_test(&pts_val[pv * nw], c)) {
                                continue;
                            }
                            changed |= bitset_or(&stored_pts[c * nw], &pts_val[vv * nw], nw);
                            for (uint32_t a = 0; a < nalloc; a++) {
                                if (!bitset_test(&pts_val[vv * nw], a)) {
                                    continue;
                                }
                                if (is_rc_val[pv] || place_kind[c] == IR_ALLOC_RC) {
                                    changed |= region_promote_alloc_to_rc(a, place_kind, place_ls);
                                } else {
                                    changed |= region_promote_alloc_to_scope(ctx, a, place_ls[c],
                                                                      place_kind, place_ls);
                                }
                            }
                        }
                    }
                    break;
                case IR_PTR_LOAD:
                    if (in->result < fn->nvalues && in->unop.operand < fn->nvalues) {
                        uint32_t pv = in->unop.operand;
                        for (uint32_t c = 0; c < nalloc; c++) {
                            if (bitset_test(&pts_val[pv * nw], c)) {
                                changed |= bitset_or(&pts_val[in->result * nw],
                                                     &stored_pts[c * nw], nw);
                            }
                        }
                    }
                    break;
                case IR_CALL: {
                    instance_id_t g = in->call.target;
                    if (g < mod->fns.len) {
                        for (uint32_t k = 0; k < in->call.arg_count; k++) {
                            ir_val_t av = fn->args.items[in->call.arg_start + k];
                            if (av >= fn->nvalues) {
                                continue;
                            }
                            bool esc = k >= mod->fns.items[g].nparams ||
                                       summaries->param_escapes[g][k];
                            if (!esc) {
                                continue;
                            }
                            for (uint32_t a = 0; a < nalloc; a++) {
                                if (bitset_test(&pts_val[av * nw], a)) {
                                    changed |= region_promote_alloc_to_rc(a, place_kind, place_ls);
                                }
                            }
                        }
                    }
                    if (in->result < fn->nvalues && ir_type_is_rc_capable(mod, in->type) &&
                        !is_rc_val[in->result]) {
                        is_rc_val[in->result] = true;
                        changed = true;
                    }
                    break;
                }
                case IR_CALL_INDIRECT:
                    for (uint32_t k = 0; k < in->call_indirect.arg_count; k++) {
                        ir_val_t av = fn->args.items[in->call_indirect.arg_start + k];
                        if (av >= fn->nvalues) {
                            continue;
                        }
                        for (uint32_t a = 0; a < nalloc; a++) {
                            if (bitset_test(&pts_val[av * nw], a)) {
                                changed |= region_promote_alloc_to_rc(a, place_kind, place_ls);
                            }
                        }
                    }
                    if (in->result < fn->nvalues && ir_type_is_rc_capable(mod, in->type) &&
                        !is_rc_val[in->result]) {
                        is_rc_val[in->result] = true;
                        changed = true;
                    }
                    break;
                case IR_SPAWN:
                    /* Every capture / call-body arg escapes across threads onto the RC heap. */
                    for (uint32_t k = 0; k < in->spawn.arg_count; k++) {
                        ir_val_t av = fn->args.items[in->spawn.arg_start + k];
                        if (av >= fn->nvalues) {
                            continue;
                        }
                        for (uint32_t a = 0; a < nalloc; a++) {
                            if (bitset_test(&pts_val[av * nw], a)) {
                                changed |= region_promote_alloc_to_rc(a, place_kind, place_ls);
                            }
                        }
                    }
                    if (in->result < fn->nvalues && !is_rc_val[in->result]) {
                        is_rc_val[in->result] = true;
                        changed = true;
                    }
                    break;
                case IR_JOIN:
                case IR_JOIN_FRAME_EXIT:
                    /* Task outcomes and child task errors live on the RC heap. */
                    if (in->result < fn->nvalues && ir_type_is_rc_capable(mod, in->type) &&
                        !is_rc_val[in->result]) {
                        is_rc_val[in->result] = true;
                        changed = true;
                    }
                    break;
                default:
                    break;
                }
            }
            if (blk->term.kind == IR_TERM_RET && blk->term.ret_val != IR_VAL_NONE &&
                blk->term.ret_val < fn->nvalues) {
                uint32_t rv = blk->term.ret_val;
                for (uint32_t a = 0; a < nalloc; a++) {
                    if (bitset_test(&pts_val[rv * nw], a)) {
                        changed |= region_promote_alloc_to_rc(a, place_kind, place_ls);
                    }
                }
            }
        }

        /* Propagate container promotions into allocations stored inside containers. */
        for (uint32_t c = 0; c < nalloc; c++) {
            for (uint32_t a = 0; a < nalloc; a++) {
                if (!bitset_test(&stored_pts[c * nw], a)) {
                    continue;
                }
                if (place_kind[c] == IR_ALLOC_RC) {
                    changed |= region_promote_alloc_to_rc(a, place_kind, place_ls);
                } else {
                    changed |= region_promote_alloc_to_scope(ctx, a, place_ls[c],
                                                      place_kind, place_ls);
                }
            }
        }
    }

    return true;
}
