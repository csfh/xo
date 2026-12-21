/*
 * ir/bounds.c - Sound bounds-check elimination and loop versioning on xo IR.
 */

#include "ir/bounds.h"

#include <limits.h>
#include <stdint.h>
#include <string.h>

static bool is_label(const ir_block_t *blk, const char *name) {
    return blk->label != nullptr && strcmp(blk->label, name) == 0;
}

static bool slot_is_written(const ir_inst_t *in, ir_slot_id_t slot) {
    return (in->op == IR_STORE_SLOT || in->op == IR_RELEASE_SLOT || in->op == IR_FIELD_SET) &&
           in->slot_op.slot == slot;
}

/*
 * Traces `val` back to an `IR_LOAD_SLOT` within `[first, first + limit)` of a
 * block, returning `UINT32_MAX` when `val` is not a direct slot load.
 */
static ir_slot_id_t trace_load_slot(const ir_fn_t *fn, uint32_t first, uint32_t limit,
                                    ir_val_t val) {
    for (uint32_t j = limit; j-- > 0; ) {
        const ir_inst_t *def = &fn->insts.items[first + j];
        if (def->result == val) {
            return def->op == IR_LOAD_SLOT ? def->slot_op.slot : UINT32_MAX;
        }
    }
    return UINT32_MAX;
}

static ir_val_t emit_inst(arena_t *arena, ir_fn_t *fn, ir_inst_t in, bool yields_val, bool *oom) {
    in.result = yields_val ? fn->nvalues++ : IR_VAL_NONE;
    if (!array_push(arena, &fn->insts, in)) {
        *oom = true;
        return IR_VAL_NONE;
    }
    return in.result;
}

/*
 * Casts an integer value `v` of type `src_ty` to `TYPE_UI64` for range checks.
 * Narrow signed integers are sign-extended to `i64` first so negative values
 * become large unsigned values and fail `< (ui64)len`.
 */
static ir_val_t emit_to_ui64(arena_t *arena, ir_fn_t *fn, ir_val_t v, type_id_t src_ty,
                             bool *oom) {
    if (src_ty == TYPE_UI64) {
        return v;
    }
    if (type_is_signed_int(src_ty) && src_ty != TYPE_I64) {
        v = emit_inst(arena, fn, (ir_inst_t){
            .op = IR_CAST, .tok_op = TOK_EOF, .type = TYPE_I64, .aux_type = src_ty,
            .unop = {.operand = v},
        }, true, oom);
        src_ty = TYPE_I64;
    }
    return emit_inst(arena, fn, (ir_inst_t){
        .op = IR_CAST, .tok_op = TOK_EOF, .type = TYPE_UI64, .aux_type = src_ty,
        .unop = {.operand = v},
    }, true, oom);
}

typedef array_t(ir_slot_id_t) slot_id_array_t;
typedef array_t(ir_block_id_t) block_id_array_t;

static bool add_unique_slot(arena_t *arena, slot_id_array_t *out, ir_slot_id_t slot,
                            bool *oom) {
    for (size_t i = 0; i < out->len; i++) {
        if (out->items[i] == slot) {
            return true;
        }
    }
    if (!array_push(arena, out, slot)) {
        *oom = true;
        return false;
    }
    return true;
}

/*
 * Records a matched `(block, inst_offset)` pair whose `IR_LIST_GET` or
 * `IR_LIST_SET` instruction may be marked `IR_F_UNCHECKED` inside the cloned
 * fast loop.
 */
typedef struct inst_mark_t {
    ir_block_id_t orig_bb;
    uint32_t offset;
} inst_mark_t;

typedef array_t(inst_mark_t) inst_mark_array_t;

static bool is_marked(const inst_mark_array_t *marks, ir_block_id_t bb, uint32_t off) {
    for (size_t i = 0; i < marks->len; i++) {
        if (marks->items[i].orig_bb == bb && marks->items[i].offset == off) {
            return true;
        }
    }
    return false;
}

/*
 * Clones the blocks listed in `orig_bbs` into fresh `ver.*` blocks appended to
 * `fn->blocks`. All block-local value IDs are freshly allocated and remapped;
 * any branch target in `orig_bbs` is remapped to its cloned block, while edges
 * leaving the loop keep their original targets. Instructions listed in `marks`
 * get `IR_F_UNCHECKED` only in the fast clone.
 *
 * Returns `false` on arena OOM (setting `*oom = true`).
 */
static bool clone_loop_unchecked(arena_t *arena, ir_fn_t *fn,
                                 const block_id_array_t *orig_bbs,
                                 const inst_mark_array_t *marks,
                                 ir_block_id_t *fast_entry_out, bool *oom) {
    size_t nblocks = fn->blocks.len;
    ir_block_id_t *bb_map = arena_alloc_zeroed(arena, nblocks * sizeof(ir_block_id_t));
    if (bb_map == nullptr) {
        *oom = true;
        return false;
    }
    for (size_t i = 0; i < nblocks; i++) {
        bb_map[i] = UINT32_MAX;
    }
    for (size_t i = 0; i < orig_bbs->len; i++) {
        ir_block_id_t ob = orig_bbs->items[i];
        bb_map[ob] = (ir_block_id_t)(nblocks + i);
    }

    uint32_t orig_nvals = fn->nvalues;
    ir_val_t *val_map = arena_alloc_zeroed(arena,
                                           (orig_nvals > 0 ? orig_nvals : 1) * sizeof(ir_val_t));
    if (val_map == nullptr) {
        *oom = true;
        return false;
    }
    for (uint32_t i = 0; i < orig_nvals; i++) {
        val_map[i] = IR_VAL_NONE;
    }

#define RM(v) ((v) != IR_VAL_NONE && (v) < orig_nvals && val_map[(v)] != IR_VAL_NONE \
                   ? val_map[(v)] : (v))

    for (size_t bi = 0; bi < orig_bbs->len; bi++) {
        ir_block_id_t ob = orig_bbs->items[bi];
        /* Copy header metadata by value because `array_push` may realloc. */
        const char *orig_label = fn->blocks.items[ob].label;
        uint32_t orig_first = fn->blocks.items[ob].first_inst;
        uint32_t orig_count = fn->blocks.items[ob].inst_count;
        ir_term_t orig_term = fn->blocks.items[ob].term;
        bool orig_has_term = fn->blocks.items[ob].has_term;

        const char *new_label = "ver.blk";
        if (orig_label != nullptr) {
            if (strcmp(orig_label, "for.body") == 0) new_label = "ver.for.body";
            else if (strcmp(orig_label, "for.latch") == 0) new_label = "ver.for.latch";
            else if (strcmp(orig_label, "for.inc") == 0) new_label = "ver.for.inc";
            else if (strcmp(orig_label, "loop.cond") == 0) new_label = "ver.loop.cond";
            else if (strcmp(orig_label, "loop.body") == 0) new_label = "ver.loop.body";
        }

        ir_block_t nb = {
            .label = new_label,
            .first_inst = (uint32_t)fn->insts.len,
        };

        for (uint32_t k = 0; k < orig_count; k++) {
            ir_inst_t in = fn->insts.items[orig_first + k];
            ir_val_t orig_res = in.result;
            bool yields = orig_res != IR_VAL_NONE;

            switch (in.op) {
            case IR_CONST_INT:
            case IR_CONST_FLOAT:
            case IR_CONST_BOOL:
            case IR_CONST_STR:
            case IR_CONST_UNIT:
            case IR_CONST_FN:
            case IR_ALLOC:
            case IR_LOAD_SLOT:
            case IR_RELEASE_SLOT:
            case IR_SCOPE_ENTER:
            case IR_SCOPE_EXIT:
            case IR_REGION_ENTER:
            case IR_REGION_EXIT:
                break;
            case IR_LIST_LEN:
            case IR_RETAIN:
            case IR_RELEASE:
            case IR_PTR_LOAD:
            case IR_UNOP:
            case IR_CAST:
            case IR_PRINT:
                in.unop.operand = RM(in.unop.operand);
                break;
            case IR_LIST_GET:
            case IR_LIST_PUSH:
            case IR_LIST_RESERVE:
            case IR_PTR_STORE:
            case IR_BINOP:
                in.binop.lhs = RM(in.binop.lhs);
                in.binop.rhs = RM(in.binop.rhs);
                break;
            case IR_LIST_SET:
                in.list_set.list = RM(in.list_set.list);
                in.list_set.index = RM(in.list_set.index);
                in.list_set.val = RM(in.list_set.val);
                break;
            case IR_STORE_SLOT:
                in.slot_op.val = RM(in.slot_op.val);
                break;
            case IR_FIELD_GET:
                in.field_get.base = RM(in.field_get.base);
                break;
            case IR_FIELD_SET:
                in.field_set.val = RM(in.field_set.val);
                break;
            case IR_LIST_NEW: {
                uint32_t start = (uint32_t)fn->args.len;
                uint32_t orig_start = in.list_new.arg_start;
                uint32_t count = in.list_new.arg_count;
                for (uint32_t a = 0; a < count; a++) {
                    ir_val_t av = fn->args.items[orig_start + a];
                    if (!array_push(arena, &fn->args, RM(av))) {
                        *oom = true;
                        return false;
                    }
                }
                in.list_new.arg_start = start;
                break;
            }
            case IR_STRUCT_INIT: {
                uint32_t start = (uint32_t)fn->args.len;
                uint32_t orig_start = in.struct_init.arg_start;
                uint32_t count = in.struct_init.arg_count;
                for (uint32_t a = 0; a < count; a++) {
                    ir_val_t av = fn->args.items[orig_start + a];
                    if (!array_push(arena, &fn->args, RM(av))) {
                        *oom = true;
                        return false;
                    }
                }
                in.struct_init.arg_start = start;
                break;
            }
            case IR_CALL: {
                uint32_t start = (uint32_t)fn->args.len;
                uint32_t orig_start = in.call.arg_start;
                uint32_t count = in.call.arg_count;
                for (uint32_t a = 0; a < count; a++) {
                    ir_val_t av = fn->args.items[orig_start + a];
                    if (!array_push(arena, &fn->args, RM(av))) {
                        *oom = true;
                        return false;
                    }
                }
                in.call.arg_start = start;
                break;
            }
            case IR_STR_BUILD: {
                uint32_t start = (uint32_t)fn->str_parts.len;
                uint32_t orig_start = in.str_build.part_start;
                uint32_t count = in.str_build.part_count;
                for (uint32_t p = 0; p < count; p++) {
                    ir_str_part_t part = fn->str_parts.items[orig_start + p];
                    if (part.is_hole) {
                        part.val = RM(part.val);
                    }
                    if (!array_push(arena, &fn->str_parts, part)) {
                        *oom = true;
                        return false;
                    }
                }
                in.str_build.part_start = start;
                break;
            }
            }

            if ((in.op == IR_LIST_GET || in.op == IR_LIST_SET) && is_marked(marks, ob, k)) {
                in.flags |= IR_F_UNCHECKED;
            }

            ir_val_t new_res = emit_inst(arena, fn, in, yields, oom);
            if (*oom) {
                return false;
            }
            if (yields && orig_res < orig_nvals) {
                val_map[orig_res] = new_res;
            }
        }

        nb.inst_count = (uint32_t)fn->insts.len - nb.first_inst;
        nb.has_term = orig_has_term;
        nb.term = orig_term;
        if (nb.has_term) {
            switch (nb.term.kind) {
            case IR_TERM_BR:
                if (nb.term.target < nblocks && bb_map[nb.term.target] != UINT32_MAX) {
                    nb.term.target = bb_map[nb.term.target];
                }
                break;
            case IR_TERM_COND_BR:
                nb.term.cond = RM(nb.term.cond);
                if (nb.term.target < nblocks && bb_map[nb.term.target] != UINT32_MAX) {
                    nb.term.target = bb_map[nb.term.target];
                }
                if (nb.term.else_bb < nblocks && bb_map[nb.term.else_bb] != UINT32_MAX) {
                    nb.term.else_bb = bb_map[nb.term.else_bb];
                }
                break;
            case IR_TERM_RET:
                if (nb.term.ret_val != IR_VAL_NONE) {
                    nb.term.ret_val = RM(nb.term.ret_val);
                }
                break;
            case IR_TERM_NONE:
            case IR_TERM_UNREACHABLE:
                break;
            }
        }

        if (!array_push(arena, &fn->blocks, nb)) {
            *oom = true;
            return false;
        }
    }

#undef RM

    *fast_entry_out = bb_map[orig_bbs->items[0]];
    return true;
}

/*
 * Pass 1: Eliminates the redundant `list.get` bounds check inside a `for-in`
 * list-iteration loop (`* x: xs { ... }`).
 */
static void elim_for_in_list_reads(ir_fn_t *fn) {
    for (size_t b = 0; b < fn->blocks.len; b++) {
        const ir_block_t *cond = &fn->blocks.items[b];
        if (!is_label(cond, "for.cond") || !cond->has_term ||
            cond->term.kind != IR_TERM_COND_BR || cond->inst_count < 4) {
            continue;
        }
        ir_block_id_t body_bb = cond->term.target;
        if (body_bb >= fn->blocks.len) {
            continue;
        }
        const ir_block_t *body = &fn->blocks.items[body_bb];
        if (!is_label(body, "for.body")) {
            continue;
        }

        /* Match the exact `for.cond` sequence emitted by lower_ctrl.c. */
        const ir_inst_t *c_ld_l = &fn->insts.items[cond->first_inst];
        const ir_inst_t *c_len = &fn->insts.items[cond->first_inst + 1];
        const ir_inst_t *c_ld_i = &fn->insts.items[cond->first_inst + 2];
        const ir_inst_t *c_cmp = &fn->insts.items[cond->first_inst + 3];
        if (c_ld_l->op != IR_LOAD_SLOT || c_len->op != IR_LIST_LEN ||
            c_len->unop.operand != c_ld_l->result ||
            c_ld_i->op != IR_LOAD_SLOT ||
            c_cmp->op != IR_BINOP || c_cmp->tok_op != TOK_LT ||
            c_cmp->binop.lhs != c_ld_i->result || c_cmp->binop.rhs != c_len->result ||
            cond->term.cond != c_cmp->result) {
            continue;
        }
        ir_slot_id_t list_slot = c_ld_l->slot_op.slot;
        ir_slot_id_t idx_slot = c_ld_i->slot_op.slot;

        /*
         * Inside `for.body`, find the first `list.get` loading directly from
         * `list_slot` and `idx_slot` before either slot can be modified.
         */
        for (uint32_t i = 0; i < body->inst_count; i++) {
            ir_inst_t *in = &fn->insts.items[body->first_inst + i];
            if (in->op == IR_CALL ||
                ((in->op == IR_STORE_SLOT || in->op == IR_RELEASE_SLOT) &&
                 (in->slot_op.slot == list_slot || in->slot_op.slot == idx_slot))) {
                break;
            }
            if (in->op != IR_LIST_GET) {
                continue;
            }
            ir_slot_id_t lslot = trace_load_slot(fn, body->first_inst, i, in->binop.lhs);
            ir_slot_id_t islot = trace_load_slot(fn, body->first_inst, i, in->binop.rhs);
            if (lslot == list_slot && islot == idx_slot) {
                in->flags |= IR_F_UNCHECKED;
                break;
            }
        }
    }
}

/*
 * Pass 2: Versions range `for-in` loops (`* i: lo..hi { ... xs[i] ... }`).
 *
 * Matches the preheader (`cur <= end`), `for.body` (optionally multi-block,
 * e.g. `if` statements inside `sieve`'s collect loop and `qsort`'s `partition`
 * loop), `for.latch` (`cur < end`), and `for.inc` (`cur = cur + 1`).
 *
 * For every invariant list slot indexed by `i` (or `cur`), emits short-circuit
 * guard blocks:
 *   (ui64)cur < (ui64)xs.len && (ui64)end < (ui64)xs.len
 * Because `pre` already established `cur <= end`, both checks passing proves
 * every iteration index lies in `[0, xs.len)` (even for narrow signed types,
 * since `emit_to_ui64` sign-extends to `i64` first).
 */
static bool version_range_loops(arena_t *arena, const ir_module_t *mod, ir_fn_t *fn, bool *oom) {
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
        if (!is_label(body, "for.body")) {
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

        /*
         * Collect all blocks belonging to the loop body via BFS from `body_bb`,
         * stopping at `exit_bb` and any `for.latch` that matches `(cur < end)`.
         */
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
                if (is_label(tb, "for.latch") && tb->has_term &&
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
        if (!is_label(inc, "for.inc") || !inc->has_term || inc->term.kind != IR_TERM_BR ||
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

        /*
         * Detect the loop variable initialization `idx_slot = cur_slot` at the
         * start of `body_bb` (before any `list.get`/`list.set` or branch).
         */
        ir_slot_id_t idx_slot = UINT32_MAX;
        uint32_t idx_init_off = UINT32_MAX;
        for (uint32_t k = 0; k < body->inst_count; k++) {
            const ir_inst_t *in = &fn->insts.items[body->first_inst + k];
            if (in->op == IR_STORE_SLOT && in->slot_op.slot != cur_slot &&
                in->slot_op.slot != end_slot &&
                trace_load_slot(fn, body->first_inst, k, in->slot_op.val) == cur_slot) {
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
                if (slot_is_written(in, cur_slot) || slot_is_written(in, end_slot)) {
                    clobbered_idx = true;
                    break;
                }
                if (idx_slot != UINT32_MAX && slot_is_written(in, idx_slot) &&
                    !(cb == body_bb && k == idx_init_off)) {
                    clobbered_idx = true;
                    break;
                }
            }
        }
        if (clobbered_idx) {
            continue;
        }

        /* Find candidate `IR_LIST_GET`/`IR_LIST_SET` indexed by `idx_slot` or `cur_slot`. */
        slot_id_array_t list_slots = {0};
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
                ir_slot_id_t lslot = trace_load_slot(fn, blk->first_inst, k, list_v);
                ir_slot_id_t islot = trace_load_slot(fn, blk->first_inst, k, idx_v);
                if (lslot == UINT32_MAX || lslot >= fn->slots.len ||
                    !type_is_list(mod->types, fn->slots.items[lslot].type)) {
                    continue;
                }
                if (islot != cur_slot && !(idx_slot != UINT32_MAX && islot == idx_slot)) {
                    continue;
                }
                if (cb == body_bb && islot == idx_slot && k <= idx_init_off) {
                    continue;
                }
                /* Reject list slots that are overwritten or released inside the loop. */
                bool list_clobbered = false;
                for (size_t bi2 = 0; bi2 < loop_bbs.len && !list_clobbered; bi2++) {
                    const ir_block_t *blk2 = &fn->blocks.items[loop_bbs.items[bi2]];
                    for (uint32_t k2 = 0; k2 < blk2->inst_count; k2++) {
                        if (slot_is_written(&fn->insts.items[blk2->first_inst + k2], lslot)) {
                            list_clobbered = true;
                            break;
                        }
                    }
                }
                if (list_clobbered) {
                    continue;
                }
                if (!add_unique_slot(arena, &list_slots, lslot, oom)) {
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
        if (!clone_loop_unchecked(arena, fn, &loop_bbs, &marks, &fast_body_bb, oom)) {
            return false;
        }

        /*
         * Build short-circuit guard chain outside `for.body`'s scope:
         *   for each list slot xs: (ui64)cur < (ui64)xs.len && (ui64)end < (ui64)xs.len
         * Passing all guards enters `fast_body_bb`; failing any enters `body_bb`.
         */
        ir_block_id_t first_guard = (ir_block_id_t)fn->blocks.len;
        for (size_t li = 0; li < list_slots.len; li++) {
            ir_slot_id_t lslot = list_slots.items[li];
            type_id_t list_ty = fn->slots.items[lslot].type;
            ir_block_id_t g_cur_bb = (ir_block_id_t)fn->blocks.len;
            ir_block_id_t g_end_bb = g_cur_bb + 1;
            ir_block_id_t next_ok = (li + 1 < list_slots.len) ? g_end_bb + 1 : fast_body_bb;

            /* Guard 1: (ui64)cur < (ui64)xs.len */
            ir_block_t gc = {.label = "ver.guard", .first_inst = (uint32_t)fn->insts.len};
            ir_val_t v_cur = emit_inst(arena, fn, (ir_inst_t){
                .op = IR_LOAD_SLOT, .tok_op = TOK_EOF, .type = elem_ty, .aux_type = TYPE_NONE,
                .slot_op = {.slot = cur_slot},
            }, true, oom);
            ir_val_t v_cur_u = emit_to_ui64(arena, fn, v_cur, elem_ty, oom);
            ir_val_t v_ls1 = emit_inst(arena, fn, (ir_inst_t){
                .op = IR_LOAD_SLOT, .tok_op = TOK_EOF, .type = list_ty, .aux_type = TYPE_NONE,
                .slot_op = {.slot = lslot},
            }, true, oom);
            ir_val_t v_len1 = emit_inst(arena, fn, (ir_inst_t){
                .op = IR_LIST_LEN, .tok_op = TOK_EOF, .type = TYPE_I64, .aux_type = list_ty,
                .unop = {.operand = v_ls1},
            }, true, oom);
            ir_val_t v_len1_u = emit_to_ui64(arena, fn, v_len1, TYPE_I64, oom);
            ir_val_t v_ok1 = emit_inst(arena, fn, (ir_inst_t){
                .op = IR_BINOP, .tok_op = TOK_LT, .type = TYPE_BOOL, .aux_type = TYPE_UI64,
                .binop = {.lhs = v_cur_u, .rhs = v_len1_u},
            }, true, oom);
            if (*oom) return false;
            gc.inst_count = (uint32_t)fn->insts.len - gc.first_inst;
            gc.has_term = true;
            gc.term = (ir_term_t){
                .kind = IR_TERM_COND_BR,
                .cond = v_ok1,
                .target = g_end_bb,
                .else_bb = body_bb,
            };
            if (!array_push(arena, &fn->blocks, gc)) {
                *oom = true;
                return false;
            }

            /* Guard 2: (ui64)end < (ui64)xs.len */
            ir_block_t ge = {.label = "ver.guard", .first_inst = (uint32_t)fn->insts.len};
            ir_val_t v_end = emit_inst(arena, fn, (ir_inst_t){
                .op = IR_LOAD_SLOT, .tok_op = TOK_EOF, .type = elem_ty, .aux_type = TYPE_NONE,
                .slot_op = {.slot = end_slot},
            }, true, oom);
            ir_val_t v_end_u = emit_to_ui64(arena, fn, v_end, elem_ty, oom);
            ir_val_t v_ls2 = emit_inst(arena, fn, (ir_inst_t){
                .op = IR_LOAD_SLOT, .tok_op = TOK_EOF, .type = list_ty, .aux_type = TYPE_NONE,
                .slot_op = {.slot = lslot},
            }, true, oom);
            ir_val_t v_len2 = emit_inst(arena, fn, (ir_inst_t){
                .op = IR_LIST_LEN, .tok_op = TOK_EOF, .type = TYPE_I64, .aux_type = list_ty,
                .unop = {.operand = v_ls2},
            }, true, oom);
            ir_val_t v_len2_u = emit_to_ui64(arena, fn, v_len2, TYPE_I64, oom);
            ir_val_t v_ok2 = emit_inst(arena, fn, (ir_inst_t){
                .op = IR_BINOP, .tok_op = TOK_LT, .type = TYPE_BOOL, .aux_type = TYPE_UI64,
                .binop = {.lhs = v_end_u, .rhs = v_len2_u},
            }, true, oom);
            if (*oom) return false;
            ge.inst_count = (uint32_t)fn->insts.len - ge.first_inst;
            ge.has_term = true;
            ge.term = (ir_term_t){
                .kind = IR_TERM_COND_BR,
                .cond = v_ok2,
                .target = next_ok,
                .else_bb = body_bb,
            };
            if (!array_push(arena, &fn->blocks, ge)) {
                *oom = true;
                return false;
            }
        }

        /* Redirect preheader's entry edge through the guard chain. */
        fn->blocks.items[b].term.target = first_guard;
    }
    return true;
}

/*
 * Pass 3: Versions single-block `i64` counter `while` loops:
 *   * m <= limit { ... xs[m] ... ~ m = m + step }
 *
 * Guard chain (outside the loop, jumping to the original `loop.cond` on fail):
 *   1. m >= 0
 *   2. step > 0
 *   3. limit <= INT64_MAX - step   (guarantees `m + step` never overflows)
 *   4. for each target list xs: (ui64)limit < (ui64)xs.len
 */
static bool version_counter_loops(arena_t *arena, const ir_module_t *mod, ir_fn_t *fn, bool *oom) {
    size_t orig_blocks = fn->blocks.len;
    for (size_t b = 0; b < orig_blocks; b++) {
        const ir_block_t *cond = &fn->blocks.items[b];
        if (!is_label(cond, "loop.cond") || !cond->has_term ||
            cond->term.kind != IR_TERM_COND_BR || cond->inst_count != 3) {
            continue;
        }
        ir_block_id_t cond_bb = (ir_block_id_t)b;
        ir_block_id_t body_bb = cond->term.target;
        ir_block_id_t exit_bb = cond->term.else_bb;
        if (body_bb >= fn->blocks.len || exit_bb >= fn->blocks.len) {
            continue;
        }

        /* Match `loop.cond`: load m, (load lim | const lim), binop <=. */
        const ir_inst_t *c_m = &fn->insts.items[cond->first_inst];
        const ir_inst_t *c_lim = &fn->insts.items[cond->first_inst + 1];
        const ir_inst_t *c_cmp = &fn->insts.items[cond->first_inst + 2];
        if (c_cmp->op != IR_BINOP || c_cmp->tok_op != TOK_LT_EQ ||
            c_cmp->aux_type != TYPE_I64 || cond->term.cond != c_cmp->result ||
            c_m->op != IR_LOAD_SLOT || c_m->type != TYPE_I64 ||
            c_cmp->binop.lhs != c_m->result || c_cmp->binop.rhs != c_lim->result) {
            continue;
        }
        bool lim_is_const = false;
        uint64_t lim_const = 0;
        ir_slot_id_t lim_slot = UINT32_MAX;
        if (c_lim->op == IR_LOAD_SLOT && c_lim->type == TYPE_I64) {
            lim_slot = c_lim->slot_op.slot;
        } else if (c_lim->op == IR_CONST_INT && c_lim->type == TYPE_I64) {
            lim_is_const = true;
            lim_const = c_lim->ival;
        } else {
            continue;
        }
        ir_slot_id_t m_slot = c_m->slot_op.slot;
        if (m_slot >= fn->slots.len || (!lim_is_const && (lim_slot >= fn->slots.len || lim_slot == m_slot))) {
            continue;
        }

        /* Match single-block `loop.body` jumping directly back to `cond_bb`. */
        const ir_block_t *body = &fn->blocks.items[body_bb];
        if (!is_label(body, "loop.body") || !body->has_term ||
            body->term.kind != IR_TERM_BR || body->term.target != cond_bb) {
            continue;
        }

        /* Find the unique increment `store m_slot, m + step` in `loop.body`. */
        uint32_t inc_store_off = UINT32_MAX;
        uint32_t write_count = 0;
        for (uint32_t k = 0; k < body->inst_count; k++) {
            const ir_inst_t *in = &fn->insts.items[body->first_inst + k];
            if (slot_is_written(in, m_slot)) {
                write_count++;
                if (in->op == IR_STORE_SLOT) {
                    inc_store_off = k;
                }
            }
            if (!lim_is_const && slot_is_written(in, lim_slot)) {
                write_count = 99;
                break;
            }
        }
        if (write_count != 1 || inc_store_off == UINT32_MAX) {
            continue;
        }

        /* Trace the stored value back to `binop + i64 (load m_slot), step`. */
        ir_val_t inc_val = fn->insts.items[body->first_inst + inc_store_off].slot_op.val;
        const ir_inst_t *add_in = nullptr;
        for (uint32_t j = inc_store_off; j-- > 0; ) {
            const ir_inst_t *def = &fn->insts.items[body->first_inst + j];
            if (def->result == inc_val) {
                add_in = def;
                break;
            }
        }
        if (add_in == nullptr || add_in->op != IR_BINOP || add_in->tok_op != TOK_PLUS ||
            add_in->aux_type != TYPE_I64 || add_in->type != TYPE_I64) {
            continue;
        }
        ir_val_t lhs = add_in->binop.lhs;
        ir_val_t rhs = add_in->binop.rhs;
        ir_slot_id_t lhs_slot = trace_load_slot(fn, body->first_inst, inc_store_off, lhs);
        ir_slot_id_t rhs_slot = trace_load_slot(fn, body->first_inst, inc_store_off, rhs);
        ir_val_t step_v = IR_VAL_NONE;
        if (lhs_slot == m_slot) {
            step_v = rhs;
        } else if (rhs_slot == m_slot) {
            step_v = lhs;
        } else {
            continue;
        }

        bool step_is_const = false;
        uint64_t step_const = 0;
        ir_slot_id_t step_slot = UINT32_MAX;
        for (uint32_t j = inc_store_off; j-- > 0; ) {
            const ir_inst_t *def = &fn->insts.items[body->first_inst + j];
            if (def->result == step_v) {
                if (def->op == IR_LOAD_SLOT && def->type == TYPE_I64) {
                    step_slot = def->slot_op.slot;
                } else if (def->op == IR_CONST_INT && def->type == TYPE_I64) {
                    step_is_const = true;
                    step_const = def->ival;
                }
                break;
            }
        }
        if (!step_is_const && (step_slot == UINT32_MAX || step_slot >= fn->slots.len || step_slot == m_slot)) {
            continue;
        }
        if (!step_is_const) {
            bool step_written = false;
            for (uint32_t k = 0; k < body->inst_count; k++) {
                if (slot_is_written(&fn->insts.items[body->first_inst + k], step_slot)) {
                    step_written = true;
                    break;
                }
            }
            if (step_written) {
                continue;
            }
        }

        /* Collect candidate `IR_LIST_GET`/`IR_LIST_SET` using `m_slot` before `inc_store_off`. */
        slot_id_array_t list_slots = {0};
        inst_mark_array_t marks = {0};
        for (uint32_t k = 0; k < inc_store_off; k++) {
            const ir_inst_t *in = &fn->insts.items[body->first_inst + k];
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
            if (idx_ty != TYPE_I64) {
                continue;
            }
            ir_slot_id_t lslot = trace_load_slot(fn, body->first_inst, k, list_v);
            ir_slot_id_t islot = trace_load_slot(fn, body->first_inst, k, idx_v);
            if (islot != m_slot || lslot == UINT32_MAX || lslot >= fn->slots.len ||
                !type_is_list(mod->types, fn->slots.items[lslot].type)) {
                continue;
            }
            bool list_clobbered = false;
            for (uint32_t k2 = 0; k2 < body->inst_count; k2++) {
                if (slot_is_written(&fn->insts.items[body->first_inst + k2], lslot)) {
                    list_clobbered = true;
                    break;
                }
            }
            if (list_clobbered) {
                continue;
            }
            if (!add_unique_slot(arena, &list_slots, lslot, oom)) {
                return false;
            }
            inst_mark_t mk = {.orig_bb = body_bb, .offset = k};
            if (!array_push(arena, &marks, mk)) {
                *oom = true;
                return false;
            }
        }
        if (marks.len == 0 || list_slots.len == 0) {
            continue;
        }

        /* Ensure at least one external predecessor jumps to `cond_bb`. */
        bool has_ext_pred = false;
        size_t nblocks = fn->blocks.len;
        for (size_t p = 0; p < nblocks; p++) {
            if (p == body_bb) {
                continue;
            }
            const ir_block_t *pb = &fn->blocks.items[p];
            if (!pb->has_term) {
                continue;
            }
            if ((pb->term.kind == IR_TERM_BR && pb->term.target == cond_bb) ||
                (pb->term.kind == IR_TERM_COND_BR &&
                 (pb->term.target == cond_bb || pb->term.else_bb == cond_bb))) {
                has_ext_pred = true;
                break;
            }
        }
        if (!has_ext_pred) {
            continue;
        }

        /* Reject if any guarded slot is owned by a scope entered inside `body_bb`. */
        bool local_slot = false;
        for (uint32_t k = 0; k < body->inst_count; k++) {
            const ir_inst_t *in = &fn->insts.items[body->first_inst + k];
            if (in->op != IR_SCOPE_ENTER) {
                continue;
            }
            uint32_t sid = in->scope_id;
            if (fn->slots.items[m_slot].scope_id == sid ||
                (!lim_is_const && fn->slots.items[lim_slot].scope_id == sid) ||
                (!step_is_const && fn->slots.items[step_slot].scope_id == sid)) {
                local_slot = true;
                break;
            }
            for (size_t li = 0; li < list_slots.len; li++) {
                if (fn->slots.items[list_slots.items[li]].scope_id == sid) {
                    local_slot = true;
                    break;
                }
            }
            if (local_slot) {
                break;
            }
        }
        if (local_slot) {
            continue;
        }

        /* Clone `{cond_bb, body_bb}` into `ver.*` fast blocks. */
        block_id_array_t loop_bbs = {0};
        if (!array_push(arena, &loop_bbs, cond_bb) || !array_push(arena, &loop_bbs, body_bb)) {
            *oom = true;
            return false;
        }
        ir_block_id_t fast_cond_bb = UINT32_MAX;
        if (!clone_loop_unchecked(arena, fn, &loop_bbs, &marks, &fast_cond_bb, oom)) {
            return false;
        }

        /*
         * Emit guard chain (each failing edge jumps to original `cond_bb`):
         *   g0: m >= 0
         *   g1: step > 0
         *   g2: lim <= INT64_MAX - step
         *   g3..: (ui64)lim < (ui64)xs.len
         */
        ir_block_id_t first_guard = (ir_block_id_t)fn->blocks.len;

        /* Guard 0: m >= 0 */
        ir_block_id_t g1_bb = first_guard + 1;
        ir_block_t g0 = {.label = "ver.guard", .first_inst = (uint32_t)fn->insts.len};
        ir_val_t v_m0 = emit_inst(arena, fn, (ir_inst_t){
            .op = IR_LOAD_SLOT, .tok_op = TOK_EOF, .type = TYPE_I64, .aux_type = TYPE_NONE,
            .slot_op = {.slot = m_slot},
        }, true, oom);
        ir_val_t v_zero = emit_inst(arena, fn, (ir_inst_t){
            .op = IR_CONST_INT, .tok_op = TOK_EOF, .type = TYPE_I64, .aux_type = TYPE_NONE,
            .ival = 0,
        }, true, oom);
        ir_val_t v_m_ge0 = emit_inst(arena, fn, (ir_inst_t){
            .op = IR_BINOP, .tok_op = TOK_GT_EQ, .type = TYPE_BOOL, .aux_type = TYPE_I64,
            .binop = {.lhs = v_m0, .rhs = v_zero},
        }, true, oom);
        if (*oom) return false;
        g0.inst_count = (uint32_t)fn->insts.len - g0.first_inst;
        g0.has_term = true;
        g0.term = (ir_term_t){
            .kind = IR_TERM_COND_BR,
            .cond = v_m_ge0,
            .target = g1_bb,
            .else_bb = cond_bb,
        };
        if (!array_push(arena, &fn->blocks, g0)) {
            *oom = true;
            return false;
        }

        /* Guard 1: step > 0 */
        ir_block_id_t g2_bb = g1_bb + 1;
        ir_block_t g1 = {.label = "ver.guard", .first_inst = (uint32_t)fn->insts.len};
        ir_val_t v_step1 = step_is_const
            ? emit_inst(arena, fn, (ir_inst_t){
                .op = IR_CONST_INT, .tok_op = TOK_EOF, .type = TYPE_I64, .aux_type = TYPE_NONE,
                .ival = step_const,
            }, true, oom)
            : emit_inst(arena, fn, (ir_inst_t){
                .op = IR_LOAD_SLOT, .tok_op = TOK_EOF, .type = TYPE_I64, .aux_type = TYPE_NONE,
                .slot_op = {.slot = step_slot},
            }, true, oom);
        ir_val_t v_zero1 = emit_inst(arena, fn, (ir_inst_t){
            .op = IR_CONST_INT, .tok_op = TOK_EOF, .type = TYPE_I64, .aux_type = TYPE_NONE,
            .ival = 0,
        }, true, oom);
        ir_val_t v_step_pos = emit_inst(arena, fn, (ir_inst_t){
            .op = IR_BINOP, .tok_op = TOK_GT, .type = TYPE_BOOL, .aux_type = TYPE_I64,
            .binop = {.lhs = v_step1, .rhs = v_zero1},
        }, true, oom);
        if (*oom) return false;
        g1.inst_count = (uint32_t)fn->insts.len - g1.first_inst;
        g1.has_term = true;
        g1.term = (ir_term_t){
            .kind = IR_TERM_COND_BR,
            .cond = v_step_pos,
            .target = g2_bb,
            .else_bb = cond_bb,
        };
        if (!array_push(arena, &fn->blocks, g1)) {
            *oom = true;
            return false;
        }

        /* Guard 2: lim <= INT64_MAX - step */
        ir_block_id_t g3_bb = g2_bb + 1;
        ir_block_t g2 = {.label = "ver.guard", .first_inst = (uint32_t)fn->insts.len};
        ir_val_t v_lim2 = lim_is_const
            ? emit_inst(arena, fn, (ir_inst_t){
                .op = IR_CONST_INT, .tok_op = TOK_EOF, .type = TYPE_I64, .aux_type = TYPE_NONE,
                .ival = lim_const,
            }, true, oom)
            : emit_inst(arena, fn, (ir_inst_t){
                .op = IR_LOAD_SLOT, .tok_op = TOK_EOF, .type = TYPE_I64, .aux_type = TYPE_NONE,
                .slot_op = {.slot = lim_slot},
            }, true, oom);
        ir_val_t v_max = emit_inst(arena, fn, (ir_inst_t){
            .op = IR_CONST_INT, .tok_op = TOK_EOF, .type = TYPE_I64, .aux_type = TYPE_NONE,
            .ival = (uint64_t)INT64_MAX,
        }, true, oom);
        ir_val_t v_step2 = step_is_const
            ? emit_inst(arena, fn, (ir_inst_t){
                .op = IR_CONST_INT, .tok_op = TOK_EOF, .type = TYPE_I64, .aux_type = TYPE_NONE,
                .ival = step_const,
            }, true, oom)
            : emit_inst(arena, fn, (ir_inst_t){
                .op = IR_LOAD_SLOT, .tok_op = TOK_EOF, .type = TYPE_I64, .aux_type = TYPE_NONE,
                .slot_op = {.slot = step_slot},
            }, true, oom);
        ir_val_t v_safe_max = emit_inst(arena, fn, (ir_inst_t){
            .op = IR_BINOP, .tok_op = TOK_MINUS, .type = TYPE_I64, .aux_type = TYPE_I64,
            .binop = {.lhs = v_max, .rhs = v_step2},
        }, true, oom);
        ir_val_t v_no_ovf = emit_inst(arena, fn, (ir_inst_t){
            .op = IR_BINOP, .tok_op = TOK_LT_EQ, .type = TYPE_BOOL, .aux_type = TYPE_I64,
            .binop = {.lhs = v_lim2, .rhs = v_safe_max},
        }, true, oom);
        if (*oom) return false;
        g2.inst_count = (uint32_t)fn->insts.len - g2.first_inst;
        g2.has_term = true;
        g2.term = (ir_term_t){
            .kind = IR_TERM_COND_BR,
            .cond = v_no_ovf,
            .target = g3_bb,
            .else_bb = cond_bb,
        };
        if (!array_push(arena, &fn->blocks, g2)) {
            *oom = true;
            return false;
        }

        /* Guards 3+: (ui64)lim < (ui64)xs.len for each target list slot. */
        for (size_t li = 0; li < list_slots.len; li++) {
            ir_slot_id_t lslot = list_slots.items[li];
            type_id_t list_ty = fn->slots.items[lslot].type;
            ir_block_id_t cur_g = (ir_block_id_t)fn->blocks.len;
            ir_block_id_t next_ok = (li + 1 < list_slots.len) ? cur_g + 1 : fast_cond_bb;

            ir_block_t gl = {.label = "ver.guard", .first_inst = (uint32_t)fn->insts.len};
            ir_val_t v_lim = lim_is_const
                ? emit_inst(arena, fn, (ir_inst_t){
                    .op = IR_CONST_INT, .tok_op = TOK_EOF, .type = TYPE_I64, .aux_type = TYPE_NONE,
                    .ival = lim_const,
                }, true, oom)
                : emit_inst(arena, fn, (ir_inst_t){
                    .op = IR_LOAD_SLOT, .tok_op = TOK_EOF, .type = TYPE_I64, .aux_type = TYPE_NONE,
                    .slot_op = {.slot = lim_slot},
                }, true, oom);
            ir_val_t v_lim_u = emit_to_ui64(arena, fn, v_lim, TYPE_I64, oom);
            ir_val_t v_ls = emit_inst(arena, fn, (ir_inst_t){
                .op = IR_LOAD_SLOT, .tok_op = TOK_EOF, .type = list_ty, .aux_type = TYPE_NONE,
                .slot_op = {.slot = lslot},
            }, true, oom);
            ir_val_t v_len = emit_inst(arena, fn, (ir_inst_t){
                .op = IR_LIST_LEN, .tok_op = TOK_EOF, .type = TYPE_I64, .aux_type = list_ty,
                .unop = {.operand = v_ls},
            }, true, oom);
            ir_val_t v_len_u = emit_to_ui64(arena, fn, v_len, TYPE_I64, oom);
            ir_val_t v_ok = emit_inst(arena, fn, (ir_inst_t){
                .op = IR_BINOP, .tok_op = TOK_LT, .type = TYPE_BOOL, .aux_type = TYPE_UI64,
                .binop = {.lhs = v_lim_u, .rhs = v_len_u},
            }, true, oom);
            if (*oom) return false;
            gl.inst_count = (uint32_t)fn->insts.len - gl.first_inst;
            gl.has_term = true;
            gl.term = (ir_term_t){
                .kind = IR_TERM_COND_BR,
                .cond = v_ok,
                .target = next_ok,
                .else_bb = cond_bb,
            };
            if (!array_push(arena, &fn->blocks, gl)) {
                *oom = true;
                return false;
            }
        }

        /* Redirect external entry predecessors of `cond_bb` through `first_guard`. */
        for (size_t p = 0; p < nblocks; p++) {
            if (p == body_bb) {
                continue;
            }
            ir_block_t *pb = &fn->blocks.items[p];
            if (!pb->has_term) {
                continue;
            }
            if (pb->term.kind == IR_TERM_BR && pb->term.target == cond_bb) {
                pb->term.target = first_guard;
            } else if (pb->term.kind == IR_TERM_COND_BR) {
                if (pb->term.target == cond_bb) {
                    pb->term.target = first_guard;
                }
                if (pb->term.else_bb == cond_bb) {
                    pb->term.else_bb = first_guard;
                }
            }
        }
    }
    return true;
}

bool ir_elim_bounds_checks(ir_module_t *mod) {
    if (mod == nullptr || !mod->ok || mod->oom || mod->arena == nullptr) {
        return false;
    }
    bool oom = false;
    for (size_t f = 0; f < mod->fns.len; f++) {
        ir_fn_t *fn = &mod->fns.items[f];
        elim_for_in_list_reads(fn);
        if (!version_range_loops(mod->arena, mod, fn, &oom) ||
            !version_counter_loops(mod->arena, mod, fn, &oom)) {
            if (oom) {
                mod->oom = true;
            }
            return false;
        }
    }
    return true;
}
