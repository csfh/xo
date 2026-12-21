/*
 * ir/bounds/range_cursor.c - Reachability, clobber, and monotonic secondary
 * cursor analysis for range `for-in` loop versioning.
 */

#include "ir/bounds/internal.h"

#include <string.h>

/*
 * Returns true if `target_bb` is reachable from `start_bb` staying strictly
 * inside `in_set` (excluding `latch_bb`/`inc_bb`).
 */
bool bounds_reachable_in_body(arena_t *arena, const ir_fn_t *fn, const bool *in_set,
                              size_t nblocks, ir_block_id_t start_bb, ir_block_id_t target_bb,
                              ir_block_id_t latch_bb, ir_block_id_t inc_bb, bool *oom) {
    bool *seen = arena_alloc_zeroed(arena, nblocks * sizeof(bool));
    if (seen == nullptr) {
        *oom = true;
        return false;
    }
    block_id_array_t q = {0};
    const ir_block_t *sb = &fn->blocks.items[start_bb];
    if (!sb->has_term) {
        return false;
    }
    ir_block_id_t init[2];
    uint32_t ni = 0;
    if (sb->term.kind == IR_TERM_BR) {
        init[ni++] = sb->term.target;
    } else if (sb->term.kind == IR_TERM_COND_BR) {
        init[ni++] = sb->term.target;
        init[ni++] = sb->term.else_bb;
    }
    for (uint32_t i = 0; i < ni; i++) {
        ir_block_id_t s = init[i];
        if (s == target_bb) {
            return true;
        }
        if (s < nblocks && in_set[s] && s != latch_bb && s != inc_bb && !seen[s]) {
            seen[s] = true;
            if (!array_push(arena, &q, s)) {
                *oom = true;
                return false;
            }
        }
    }
    for (size_t qi = 0; qi < q.len; qi++) {
        const ir_block_t *blk = &fn->blocks.items[q.items[qi]];
        if (!blk->has_term) {
            continue;
        }
        ir_block_id_t succs[2];
        uint32_t ns = 0;
        if (blk->term.kind == IR_TERM_BR) {
            succs[ns++] = blk->term.target;
        } else if (blk->term.kind == IR_TERM_COND_BR) {
            succs[ns++] = blk->term.target;
            succs[ns++] = blk->term.else_bb;
        }
        for (uint32_t i = 0; i < ns; i++) {
            ir_block_id_t s = succs[i];
            if (s == target_bb) {
                return true;
            }
            if (s < nblocks && in_set[s] && s != latch_bb && s != inc_bb && !seen[s]) {
                seen[s] = true;
                if (!array_push(arena, &q, s)) {
                    *oom = true;
                    return false;
                }
            }
        }
    }
    return false;
}

static bool slot_owned_in_loop(const ir_fn_t *fn, const block_id_array_t *loop_bbs,
                               ir_slot_id_t slot) {
    uint32_t s_scope = fn->slots.items[slot].scope_id;
    for (size_t bi = 0; bi < loop_bbs->len; bi++) {
        const ir_block_t *blk = &fn->blocks.items[loop_bbs->items[bi]];
        for (uint32_t k = 0; k < blk->inst_count; k++) {
            const ir_inst_t *in = &fn->insts.items[blk->first_inst + k];
            if (in->op == IR_SCOPE_ENTER && in->scope_id == s_scope) {
                return true;
            }
        }
    }
    return false;
}

bool bounds_list_slot_clobbered(const ir_fn_t *fn, const block_id_array_t *loop_bbs,
                                ir_slot_id_t lslot) {
    for (size_t bi = 0; bi < loop_bbs->len; bi++) {
        const ir_block_t *blk = &fn->blocks.items[loop_bbs->items[bi]];
        for (uint32_t k = 0; k < blk->inst_count; k++) {
            if (bounds_slot_is_written(&fn->insts.items[blk->first_inst + k], lslot)) {
                return true;
            }
        }
    }
    return false;
}

/*
 * Checks whether `cand_slot` is a monotonic secondary cursor incremented by 1
 * exactly once in an acyclic block of `loop_bbs`. If so, fills `*out`.
 */
bool bounds_check_monotonic_cursor(arena_t *arena, const ir_fn_t *fn,
                                   const block_id_array_t *loop_bbs, const bool *in_set,
                                   size_t nblocks, ir_block_id_t latch_bb, ir_block_id_t inc_bb,
                                   ir_slot_id_t cand_slot, type_id_t elem_ty,
                                   cursor_info_t *out, bool *oom) {
    if (cand_slot >= fn->slots.len || fn->slots.items[cand_slot].type != elem_ty) {
        return false;
    }
    if (slot_owned_in_loop(fn, loop_bbs, cand_slot)) {
        return false;
    }
    uint32_t writes = 0;
    ir_block_id_t w_bb = UINT32_MAX;
    uint32_t w_off = UINT32_MAX;
    for (size_t bi = 0; bi < loop_bbs->len; bi++) {
        ir_block_id_t cb = loop_bbs->items[bi];
        const ir_block_t *blk = &fn->blocks.items[cb];
        for (uint32_t k = 0; k < blk->inst_count; k++) {
            const ir_inst_t *in = &fn->insts.items[blk->first_inst + k];
            if (!bounds_slot_is_written(in, cand_slot)) {
                continue;
            }
            writes++;
            if (in->op != IR_STORE_SLOT || writes > 1) {
                return false;
            }
            w_bb = cb;
            w_off = k;
        }
    }
    if (writes != 1 || w_bb == latch_bb || w_bb == inc_bb) {
        return false;
    }

    /* Confirm the single write is `store cand_slot, (load cand_slot) + 1`. */
    const ir_block_t *wb = &fn->blocks.items[w_bb];
    ir_val_t val = fn->insts.items[wb->first_inst + w_off].slot_op.val;
    const ir_inst_t *add_in = nullptr;
    for (uint32_t j = w_off; j-- > 0; ) {
        const ir_inst_t *def = &fn->insts.items[wb->first_inst + j];
        if (def->result == val) {
            add_in = def;
            break;
        }
    }
    if (add_in == nullptr || add_in->op != IR_BINOP || add_in->tok_op != TOK_PLUS ||
        add_in->aux_type != elem_ty || add_in->type != elem_ty) {
        return false;
    }
    ir_slot_id_t ls = bounds_trace_load_slot(fn, wb->first_inst, w_off, add_in->binop.lhs);
    ir_slot_id_t rs = bounds_trace_load_slot(fn, wb->first_inst, w_off, add_in->binop.rhs);
    ir_val_t other = IR_VAL_NONE;
    if (ls == cand_slot) {
        other = add_in->binop.rhs;
    } else if (rs == cand_slot) {
        other = add_in->binop.lhs;
    } else {
        return false;
    }
    bool is_one = false;
    for (uint32_t j = w_off; j-- > 0; ) {
        const ir_inst_t *def = &fn->insts.items[wb->first_inst + j];
        if (def->result == other) {
            is_one = (def->op == IR_CONST_INT && def->type == elem_ty && def->ival == 1);
            break;
        }
    }
    if (!is_one) {
        return false;
    }

    /* Confirm `w_bb` cannot reach itself inside the loop body (at most once per iter). */
    bool cycle = bounds_reachable_in_body(arena, fn, in_set, nblocks, w_bb, w_bb,
                                          latch_bb, inc_bb, oom);
    if (*oom || cycle) {
        return false;
    }

    out->slot = cand_slot;
    out->inc_bb = w_bb;
    out->inc_off = w_off;
    out->used = false;
    return true;
}
