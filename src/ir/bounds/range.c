/*
 * ir/bounds/range.c - Pass 2: Range `for-in` loop versioning with support for
 * monotonic secondary cursors (e.g. `i` in `quicksort.xo`'s `partition`).
 *
 * Matches the preheader (`cur <= end`), `for.body` (optionally multi-block),
 * `for.latch` (`cur < end`), and `for.inc` (`cur = cur + 1`).
 *
 * For every invariant list slot indexed by `i` (or `cur`), emits short-circuit
 * guards:
 *   (ui64)cur < (ui64)xs.len && (ui64)end < (ui64)xs.len
 *
 * In addition, if a distinct slot `c` (same integer type `elem_ty`) is:
 *   - owned outside the loop body,
 *   - incremented exactly once in an acyclic block inside `loop_bbs` via
 *     `c = c + 1` (and never written anywhere else in `loop_bbs`), and
 *   - used to index an invariant list slot only before that increment can run,
 * then emitting one extra guard `c == cur` proves by induction that on every
 * iteration (before `c` is incremented) `lo <= c <= cur <= end < xs.len`, so
 * those `list.get`/`list.set` accesses are also marked `IR_F_UNCHECKED` inside
 * the cloned `ver.*` fast loop.
 */

#include "ir/bounds/internal.h"

#include <string.h>

typedef struct cursor_info_t {
    ir_slot_id_t slot;
    ir_block_id_t inc_bb;
    uint32_t inc_off;
    bool used;
} cursor_info_t;

typedef array_t(cursor_info_t) cursor_array_t;

/*
 * Returns true if `target_bb` is reachable from `start_bb` staying strictly
 * inside `in_set` (excluding `latch_bb`/`inc_bb`).
 */
static bool reachable_in_body(arena_t *arena, const ir_fn_t *fn, const bool *in_set,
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

static bool list_slot_clobbered(const ir_fn_t *fn, const block_id_array_t *loop_bbs,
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
static bool check_monotonic_cursor(arena_t *arena, const ir_fn_t *fn,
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
    bool cycle = reachable_in_body(arena, fn, in_set, nblocks, w_bb, w_bb, latch_bb, inc_bb, oom);
    if (*oom || cycle) {
        return false;
    }

    out->slot = cand_slot;
    out->inc_bb = w_bb;
    out->inc_off = w_off;
    out->used = false;
    return true;
}

bool bounds_version_range_loops(arena_t *arena, const ir_module_t *mod, ir_fn_t *fn, bool *oom) {
    size_t orig_blocks = fn->blocks.len;
    for (size_t b = 0; b < orig_blocks; b++) {
        const ir_block_t *pre = &fn->blocks.items[b];
        if (!pre->has_term || pre->term.kind != IR_TERM_COND_BR || pre->inst_count < 3) {
            continue;
        }
        ir_block_id_t body_bb = pre->term.target;
        ir_block_id_t exit_bb = pre->term.else_bb;
        if (body_bb >= fn->blocks.len || exit_bb >= fn->blocks.len) {
            continue;
        }
        const ir_block_t *body = &fn->blocks.items[body_bb];
        if (!bounds_is_label(body, "for.body")) {
            /* Skips already-versioned `ver.*` blocks and `presize` `for.pre` headers. */
            continue;
        }

        /* Match the final 3 instructions of `pre`: load cur, load end, binop <=. */
        const ir_inst_t *i_cmp = &fn->insts.items[pre->first_inst + pre->inst_count - 1];
        const ir_inst_t *i_end = &fn->insts.items[pre->first_inst + pre->inst_count - 2];
        const ir_inst_t *i_cur = &fn->insts.items[pre->first_inst + pre->inst_count - 3];
        if (i_cmp->op != IR_BINOP || i_cmp->tok_op != TOK_LT_EQ ||
            pre->term.cond != i_cmp->result ||
            i_end->op != IR_LOAD_SLOT || i_cur->op != IR_LOAD_SLOT ||
            i_cmp->binop.lhs != i_cur->result || i_cmp->binop.rhs != i_end->result) {
            continue;
        }
        type_id_t elem_ty = i_cmp->aux_type;
        if (!type_is_int(elem_ty) || i_cur->type != elem_ty || i_end->type != elem_ty) {
            continue;
        }
        ir_slot_id_t cur_slot = i_cur->slot_op.slot;
        ir_slot_id_t end_slot = i_end->slot_op.slot;
        if (cur_slot >= fn->slots.len || end_slot >= fn->slots.len || cur_slot == end_slot) {
            continue;
        }

        /* Collect loop body blocks via BFS from `body_bb`, stopping at `exit_bb`/`for.latch`. */
        size_t nblocks = fn->blocks.len;
        bool *in_set = arena_alloc_zeroed(arena, nblocks * sizeof(bool));
        if (in_set == nullptr) {
            *oom = true;
            return false;
        }
        block_id_array_t loop_bbs = {0};
        if (!array_push(arena, &loop_bbs, body_bb)) {
            *oom = true;
            return false;
        }
        in_set[body_bb] = true;

        ir_block_id_t latch_bb = UINT32_MAX;
        ir_block_id_t inc_bb = UINT32_MAX;
        bool bad_cfg = false;

        for (size_t qi = 0; qi < loop_bbs.len && !bad_cfg; qi++) {
            ir_block_id_t cur_bb = loop_bbs.items[qi];
            const ir_block_t *blk = &fn->blocks.items[cur_bb];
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
            for (uint32_t s = 0; s < ns; s++) {
                ir_block_id_t t = succs[s];
                if (t >= nblocks || t == (ir_block_id_t)b) {
                    bad_cfg = true;
                    break;
                }
                if (t == exit_bb || in_set[t]) {
                    continue;
                }
                const ir_block_t *tb = &fn->blocks.items[t];
                if (bounds_is_label(tb, "for.latch") && tb->has_term &&
                    tb->term.kind == IR_TERM_COND_BR && tb->term.else_bb == exit_bb &&
                    tb->inst_count == 3) {
                    if (latch_bb == UINT32_MAX) {
                        latch_bb = t;
                    } else if (latch_bb != t) {
                        bad_cfg = true;
                        break;
                    }
                    continue;
                }
                in_set[t] = true;
                if (!array_push(arena, &loop_bbs, t)) {
                    *oom = true;
                    return false;
                }
            }
        }
        if (bad_cfg || latch_bb == UINT32_MAX) {
            continue;
        }

        /* Verify `latch_bb` compares `cur_slot < end_slot` and branches to `for.inc`. */
        const ir_block_t *latch = &fn->blocks.items[latch_bb];
        const ir_inst_t *l_cur = &fn->insts.items[latch->first_inst];
        const ir_inst_t *l_end = &fn->insts.items[latch->first_inst + 1];
        const ir_inst_t *l_cmp = &fn->insts.items[latch->first_inst + 2];
        inc_bb = latch->term.target;
        if (l_cur->op != IR_LOAD_SLOT || l_cur->slot_op.slot != cur_slot ||
            l_end->op != IR_LOAD_SLOT || l_end->slot_op.slot != end_slot ||
            l_cmp->op != IR_BINOP || l_cmp->tok_op != TOK_LT ||
            l_cmp->binop.lhs != l_cur->result || l_cmp->binop.rhs != l_end->result ||
            latch->term.cond != l_cmp->result ||
            inc_bb >= nblocks || in_set[inc_bb]) {
            continue;
        }

        /* Verify `inc_bb` adds 1 to `cur_slot` and jumps back to `body_bb`. */
        const ir_block_t *inc = &fn->blocks.items[inc_bb];
        if (!bounds_is_label(inc, "for.inc") || !inc->has_term || inc->term.kind != IR_TERM_BR ||
            inc->term.target != body_bb || inc->inst_count != 4) {
            continue;
        }
        const ir_inst_t *n_ld = &fn->insts.items[inc->first_inst];
        const ir_inst_t *n_one = &fn->insts.items[inc->first_inst + 1];
        const ir_inst_t *n_add = &fn->insts.items[inc->first_inst + 2];
        const ir_inst_t *n_st = &fn->insts.items[inc->first_inst + 3];
        if (n_ld->op != IR_LOAD_SLOT || n_ld->slot_op.slot != cur_slot ||
            n_one->op != IR_CONST_INT || n_one->ival != 1 ||
            n_add->op != IR_BINOP || n_add->tok_op != TOK_PLUS ||
            n_add->binop.lhs != n_ld->result || n_add->binop.rhs != n_one->result ||
            n_st->op != IR_STORE_SLOT || n_st->slot_op.slot != cur_slot ||
            n_st->slot_op.val != n_add->result) {
            continue;
        }

        in_set[latch_bb] = true;
        in_set[inc_bb] = true;
        if (!array_push(arena, &loop_bbs, latch_bb) || !array_push(arena, &loop_bbs, inc_bb)) {
            *oom = true;
            return false;
        }

        /* Verify single entry: no block outside `in_set` enters any block except `body_bb`. */
        for (size_t p = 0; p < nblocks && !bad_cfg; p++) {
            if (in_set[p]) {
                continue;
            }
            const ir_block_t *pb = &fn->blocks.items[p];
            if (!pb->has_term) {
                continue;
            }
            if (pb->term.kind == IR_TERM_BR) {
                ir_block_id_t t = pb->term.target;
                if (t < nblocks && in_set[t] && t != body_bb) {
                    bad_cfg = true;
                }
            } else if (pb->term.kind == IR_TERM_COND_BR) {
                ir_block_id_t t1 = pb->term.target;
                ir_block_id_t t2 = pb->term.else_bb;
                if ((t1 < nblocks && in_set[t1] && t1 != body_bb) ||
                    (t2 < nblocks && in_set[t2] && t2 != body_bb)) {
                    bad_cfg = true;
                }
            }
        }
        if (bad_cfg) {
            continue;
        }

        /* Detect the loop variable initialization `idx_slot = cur_slot` in `body_bb`. */
        ir_slot_id_t idx_slot = UINT32_MAX;
        uint32_t idx_init_off = UINT32_MAX;
        for (uint32_t k = 0; k < body->inst_count; k++) {
            const ir_inst_t *in = &fn->insts.items[body->first_inst + k];
            if (in->op == IR_STORE_SLOT && in->slot_op.slot != cur_slot &&
                in->slot_op.slot != end_slot &&
                bounds_trace_load_slot(fn, body->first_inst, k, in->slot_op.val) == cur_slot) {
                idx_slot = in->slot_op.slot;
                idx_init_off = k;
                break;
            }
            if (in->op == IR_LIST_GET || in->op == IR_LIST_SET || in->op == IR_CALL) {
                break;
            }
        }

        /* Verify `cur_slot`, `end_slot`, and `idx_slot` are never clobbered in the body. */
        bool clobbered_idx = false;
        for (size_t bi = 0; bi < loop_bbs.len && !clobbered_idx; bi++) {
            ir_block_id_t cb = loop_bbs.items[bi];
            if (cb == inc_bb) {
                continue;
            }
            const ir_block_t *blk = &fn->blocks.items[cb];
            for (uint32_t k = 0; k < blk->inst_count; k++) {
                const ir_inst_t *in = &fn->insts.items[blk->first_inst + k];
                if (bounds_slot_is_written(in, cur_slot) || bounds_slot_is_written(in, end_slot)) {
                    clobbered_idx = true;
                    break;
                }
                if (idx_slot != UINT32_MAX && bounds_slot_is_written(in, idx_slot) &&
                    !(cb == body_bb && k == idx_init_off)) {
                    clobbered_idx = true;
                    break;
                }
            }
        }
        if (clobbered_idx) {
            continue;
        }

        /* Match `IR_LIST_GET`/`IR_LIST_SET` indexed by `cur`, `idx`, or a monotonic cursor. */
        slot_id_array_t list_slots = {0};
        cursor_array_t cursors = {0};
        inst_mark_array_t marks = {0};
        for (size_t bi = 0; bi < loop_bbs.len; bi++) {
            ir_block_id_t cb = loop_bbs.items[bi];
            if (cb == latch_bb || cb == inc_bb) {
                continue;
            }
            const ir_block_t *blk = &fn->blocks.items[cb];
            for (uint32_t k = 0; k < blk->inst_count; k++) {
                const ir_inst_t *in = &fn->insts.items[blk->first_inst + k];
                if ((in->flags & IR_F_UNCHECKED) != 0) {
                    continue;
                }
                ir_val_t list_v = IR_VAL_NONE;
                ir_val_t idx_v = IR_VAL_NONE;
                type_id_t idx_ty = TYPE_NONE;
                if (in->op == IR_LIST_GET) {
                    list_v = in->binop.lhs;
                    idx_v = in->binop.rhs;
                    idx_ty = in->aux_type;
                } else if (in->op == IR_LIST_SET) {
                    list_v = in->list_set.list;
                    idx_v = in->list_set.index;
                    idx_ty = in->list_set.index_type;
                } else {
                    continue;
                }
                if (idx_ty != elem_ty) {
                    continue;
                }
                ir_slot_id_t lslot = bounds_trace_load_slot(fn, blk->first_inst, k, list_v);
                ir_slot_id_t islot = bounds_trace_load_slot(fn, blk->first_inst, k, idx_v);
                if (lslot == UINT32_MAX || islot == UINT32_MAX || lslot >= fn->slots.len ||
                    !type_is_list(mod->types, fn->slots.items[lslot].type) ||
                    list_slot_clobbered(fn, &loop_bbs, lslot)) {
                    continue;
                }

                bool matched = false;
                if (islot == cur_slot || (idx_slot != UINT32_MAX && islot == idx_slot)) {
                    if (!(cb == body_bb && islot == idx_slot && k <= idx_init_off)) {
                        matched = true;
                    }
                } else if (islot != end_slot) {
                    /* Check cached monotonic cursor info or inspect `islot`. */
                    size_t ci = SIZE_MAX;
                    for (size_t j = 0; j < cursors.len; j++) {
                        if (cursors.items[j].slot == islot) {
                            ci = j;
                            break;
                        }
                    }
                    if (ci == SIZE_MAX) {
                        cursor_info_t info = {0};
                        if (check_monotonic_cursor(arena, fn, &loop_bbs, in_set, nblocks,
                                                   latch_bb, inc_bb, islot, elem_ty,
                                                   &info, oom)) {
                            ci = cursors.len;
                            if (!array_push(arena, &cursors, info)) {
                                *oom = true;
                                return false;
                            }
                        } else if (*oom) {
                            return false;
                        }
                    }
                    if (ci != SIZE_MAX) {
                        const cursor_info_t *info = &cursors.items[ci];
                        bool before_inc = (cb == info->inc_bb)
                            ? (k < info->inc_off)
                            : !reachable_in_body(arena, fn, in_set, nblocks, info->inc_bb, cb,
                                                 latch_bb, inc_bb, oom);
                        if (*oom) {
                            return false;
                        }
                        if (before_inc) {
                            cursors.items[ci].used = true;
                            matched = true;
                        }
                    }
                }

                if (!matched) {
                    continue;
                }
                if (!bounds_add_unique_slot(arena, &list_slots, lslot, oom)) {
                    return false;
                }
                inst_mark_t mk = {.orig_bb = cb, .offset = k};
                if (!array_push(arena, &marks, mk)) {
                    *oom = true;
                    return false;
                }
            }
        }
        if (marks.len == 0 || list_slots.len == 0) {
            continue;
        }

        /* Clone the loop body into `ver.*` fast blocks with `IR_F_UNCHECKED`. */
        ir_block_id_t fast_body_bb = UINT32_MAX;
        if (!bounds_clone_loop_unchecked(arena, fn, &loop_bbs, &marks, &fast_body_bb, oom)) {
            return false;
        }

        /*
         * Emit short-circuit guard chain outside `for.body`'s scope:
         *   for each used cursor c: c == cur
         *   for each list slot xs:  (ui64)cur < (ui64)xs.len && (ui64)end < (ui64)xs.len
         */
        ir_block_id_t first_guard = (ir_block_id_t)fn->blocks.len;
        size_t n_cursor_guards = 0;
        for (size_t ci = 0; ci < cursors.len; ci++) {
            if (cursors.items[ci].used) {
                n_cursor_guards++;
            }
        }
        size_t total_guards = n_cursor_guards + list_slots.len * 2;
        size_t emitted = 0;

        for (size_t ci = 0; ci < cursors.len; ci++) {
            if (!cursors.items[ci].used) {
                continue;
            }
            ir_block_id_t next_ok = (++emitted < total_guards)
                ? (ir_block_id_t)(fn->blocks.len + 1)
                : fast_body_bb;
            if (!bounds_emit_guard_eq_slot(arena, fn, cursors.items[ci].slot, cur_slot, elem_ty,
                                           next_ok, body_bb, oom)) {
                return false;
            }
        }
        for (size_t li = 0; li < list_slots.len; li++) {
            ir_slot_id_t lslot = list_slots.items[li];
            ir_block_id_t ok1 = (++emitted < total_guards)
                ? (ir_block_id_t)(fn->blocks.len + 1)
                : fast_body_bb;
            if (!bounds_emit_guard_lt_len(arena, fn, cur_slot, elem_ty, false, 0, lslot,
                                          ok1, body_bb, oom)) {
                return false;
            }
            ir_block_id_t ok2 = (++emitted < total_guards)
                ? (ir_block_id_t)(fn->blocks.len + 1)
                : fast_body_bb;
            if (!bounds_emit_guard_lt_len(arena, fn, end_slot, elem_ty, false, 0, lslot,
                                          ok2, body_bb, oom)) {
                return false;
            }
        }

        /* Redirect preheader's entry edge through the guard chain. */
        fn->blocks.items[b].term.target = first_guard;
    }
    return true;
}
