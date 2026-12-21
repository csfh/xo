/*
 * ir/presize.c - Automatic list pre-sizing for range-fill `for-in` loops.
 */

#include "ir/presize.h"

#include <stdint.h>
#include <string.h>

/* Skip pre-sizing if span >= 1 Gi elements (avoids overflow on huge/ui64_max ranges). */
static constexpr uint64_t PRESIZE_MAX_SPAN = 1ull << 30;

static bool is_label(const ir_block_t *blk, const char *name) {
    return blk->label != nullptr && strcmp(blk->label, name) == 0;
}

static bool match_range_preheader(const ir_fn_t *fn, ir_block_id_t pre_bb,
                                  ir_slot_id_t *cur_slot_out, ir_slot_id_t *end_slot_out,
                                  type_id_t *elem_ty_out, ir_block_id_t *body_bb_out,
                                  ir_block_id_t *exit_bb_out, ir_block_id_t *latch_bb_out) {
    const ir_block_t *pre = &fn->blocks.items[pre_bb];
    if (!pre->has_term || pre->term.kind != IR_TERM_COND_BR || pre->inst_count < 3) {
        return false;
    }
    ir_block_id_t body_bb = pre->term.target;
    ir_block_id_t exit_bb = pre->term.else_bb;
    if (body_bb >= fn->blocks.len || exit_bb >= fn->blocks.len) {
        return false;
    }
    const ir_block_t *body = &fn->blocks.items[body_bb];
    if (!is_label(body, "for.body") || !body->has_term || body->term.kind != IR_TERM_BR) {
        return false;
    }
    ir_block_id_t latch_bb = body->term.target;
    if (latch_bb >= fn->blocks.len) {
        return false;
    }
    const ir_block_t *latch = &fn->blocks.items[latch_bb];
    if (!is_label(latch, "for.latch") || !latch->has_term ||
        latch->term.kind != IR_TERM_COND_BR || latch->term.else_bb != exit_bb) {
        return false;
    }
    ir_block_id_t inc_bb = latch->term.target;
    if (inc_bb >= fn->blocks.len) {
        return false;
    }
    const ir_block_t *inc = &fn->blocks.items[inc_bb];
    if (!is_label(inc, "for.inc") || !inc->has_term || inc->term.kind != IR_TERM_BR ||
        inc->term.target != body_bb) {
        return false;
    }

    /* Check the final 3 instructions of `pre`: load cur, load end, binop <=. */
    const ir_inst_t *i_cmp = &fn->insts.items[pre->first_inst + pre->inst_count - 1];
    const ir_inst_t *i_end = &fn->insts.items[pre->first_inst + pre->inst_count - 2];
    const ir_inst_t *i_cur = &fn->insts.items[pre->first_inst + pre->inst_count - 3];
    if (i_cmp->op != IR_BINOP || i_cmp->tok_op != TOK_LT_EQ ||
        i_end->op != IR_LOAD_SLOT || i_cur->op != IR_LOAD_SLOT ||
        i_cmp->binop.lhs != i_cur->result || i_cmp->binop.rhs != i_end->result) {
        return false;
    }
    type_id_t elem_ty = i_cmp->aux_type;
    if (!type_is_int(elem_ty) || i_cur->type != elem_ty || i_end->type != elem_ty) {
        return false;
    }
    ir_slot_id_t cur_slot = i_cur->slot_op.slot;
    ir_slot_id_t end_slot = i_end->slot_op.slot;
    if (cur_slot >= fn->slots.len || end_slot >= fn->slots.len || cur_slot == end_slot) {
        return false;
    }

    /* Confirm `latch` compares `cur_slot < end_slot`. */
    if (latch->inst_count != 3) {
        return false;
    }
    const ir_inst_t *l_cur = &fn->insts.items[latch->first_inst];
    const ir_inst_t *l_end = &fn->insts.items[latch->first_inst + 1];
    const ir_inst_t *l_cmp = &fn->insts.items[latch->first_inst + 2];
    if (l_cur->op != IR_LOAD_SLOT || l_cur->slot_op.slot != cur_slot ||
        l_end->op != IR_LOAD_SLOT || l_end->slot_op.slot != end_slot ||
        l_cmp->op != IR_BINOP || l_cmp->tok_op != TOK_LT ||
        l_cmp->binop.lhs != l_cur->result || l_cmp->binop.rhs != l_end->result ||
        latch->term.cond != l_cmp->result) {
        return false;
    }

    /* Confirm `inc` adds 1 to `cur_slot`. */
    if (inc->inst_count != 4) {
        return false;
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
        return false;
    }

    /* Confirm `body_bb` never overwrites `cur_slot` or `end_slot`. */
    for (uint32_t i = 0; i < body->inst_count; i++) {
        const ir_inst_t *in = &fn->insts.items[body->first_inst + i];
        if ((in->op == IR_STORE_SLOT || in->op == IR_RELEASE_SLOT || in->op == IR_FIELD_SET) &&
            (in->slot_op.slot == cur_slot || in->slot_op.slot == end_slot)) {
            return false;
        }
    }

    *cur_slot_out = cur_slot;
    *end_slot_out = end_slot;
    *elem_ty_out = elem_ty;
    *body_bb_out = body_bb;
    *exit_bb_out = exit_bb;
    *latch_bb_out = latch_bb;
    return true;
}

typedef struct push_target_t {
    ir_slot_id_t slot;
    type_id_t list_ty;
    type_id_t elem_ty;
} push_target_t;

typedef array_t(push_target_t) push_target_array_t;

static ir_val_t emit_inst(arena_t *arena, ir_fn_t *fn, ir_inst_t in, bool yields_val, bool *oom) {
    if (yields_val) {
        in.result = fn->nvalues++;
    } else {
        in.result = IR_VAL_NONE;
    }
    if (!array_push(arena, &fn->insts, in)) {
        *oom = true;
        return IR_VAL_NONE;
    }
    return in.result;
}

static bool presize_fn(arena_t *arena, ir_fn_t *fn, bool *oom) {
    /* Only scan blocks that existed before we append pre-sizing blocks. */
    size_t orig_blocks = fn->blocks.len;
    for (size_t b = 0; b < orig_blocks; b++) {
        ir_slot_id_t cur_slot = 0, end_slot = 0;
        type_id_t elem_ty = TYPE_NONE;
        ir_block_id_t body_bb = 0, exit_bb = 0, latch_bb = 0;
        if (!match_range_preheader(fn, (ir_block_id_t)b, &cur_slot, &end_slot, &elem_ty,
                                   &body_bb, &exit_bb, &latch_bb)) {
            continue;
        }
        (void)exit_bb;
        (void)latch_bb;

        /* Find unique list slots appended directly inside `for.body`. */
        const ir_block_t *body = &fn->blocks.items[body_bb];
        push_target_array_t targets = {0};
        for (uint32_t i = 0; i < body->inst_count; i++) {
            const ir_inst_t *in = &fn->insts.items[body->first_inst + i];
            if (in->op != IR_LIST_PUSH) {
                continue;
            }
            /* Trace `in->binop.lhs` back to its `IR_LOAD_SLOT` in the same block. */
            ir_val_t lv = in->binop.lhs;
            ir_slot_id_t list_slot = UINT32_MAX;
            type_id_t list_ty = TYPE_NONE;
            for (uint32_t j = i; j-- > 0; ) {
                const ir_inst_t *def = &fn->insts.items[body->first_inst + j];
                if (def->result == lv) {
                    if (def->op == IR_LOAD_SLOT) {
                        list_slot = def->slot_op.slot;
                        list_ty = def->type;
                    }
                    break;
                }
            }
            if (list_slot == UINT32_MAX || list_slot >= fn->slots.len) {
                continue;
            }
            /* Require the list slot itself not to be overwritten or released inside `body`. */
            bool clobbered = false;
            for (uint32_t k = 0; k < body->inst_count; k++) {
                const ir_inst_t *op = &fn->insts.items[body->first_inst + k];
                if ((op->op == IR_STORE_SLOT || op->op == IR_RELEASE_SLOT) &&
                    op->slot_op.slot == list_slot) {
                    clobbered = true;
                    break;
                }
            }
            if (clobbered) {
                continue;
            }
            bool dup = false;
            for (size_t t = 0; t < targets.len; t++) {
                if (targets.items[t].slot == list_slot) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                push_target_t pt = {.slot = list_slot, .list_ty = list_ty, .elem_ty = in->aux_type};
                if (!array_push(arena, &targets, pt)) {
                    *oom = true;
                    return false;
                }
            }
        }
        if (targets.len == 0) {
            continue;
        }

        /*
         * Create two tiny blocks outside `for.body`'s scope:
         *   for.pre: compute widened span = (u64)end - (u64)cur, check span < PRESIZE_MAX_SPAN
         *   for.res: for each target slot, reserve (list.len + span + 1)
         *
         * Both `for.pre` and `for.res` sit outside `for.body`'s scope/region, so
         * existing scope/region stacks stay balanced on every path.
         */
        ir_block_id_t pre_bb = (ir_block_id_t)fn->blocks.len;
        ir_block_id_t res_bb = pre_bb + 1;
        ir_block_t pre_blk = {.label = "for.pre", .first_inst = (uint32_t)fn->insts.len};

        ir_val_t v_cur = emit_inst(arena, fn, (ir_inst_t){
            .op = IR_LOAD_SLOT, .tok_op = TOK_EOF, .type = elem_ty, .aux_type = TYPE_NONE,
            .slot_op = {.slot = cur_slot},
        }, true, oom);
        ir_val_t v_end = emit_inst(arena, fn, (ir_inst_t){
            .op = IR_LOAD_SLOT, .tok_op = TOK_EOF, .type = elem_ty, .aux_type = TYPE_NONE,
            .slot_op = {.slot = end_slot},
        }, true, oom);

        /* Widen before subtracting so narrow signed ranges (e.g. -128..127) never wrap. */
        type_id_t wide_ty = type_is_signed_int(elem_ty) ? TYPE_I64 : TYPE_UI64;
        if (elem_ty != wide_ty) {
            v_cur = emit_inst(arena, fn, (ir_inst_t){
                .op = IR_CAST, .tok_op = TOK_EOF, .type = wide_ty, .aux_type = elem_ty,
                .unop = {.operand = v_cur},
            }, true, oom);
            v_end = emit_inst(arena, fn, (ir_inst_t){
                .op = IR_CAST, .tok_op = TOK_EOF, .type = wide_ty, .aux_type = elem_ty,
                .unop = {.operand = v_end},
            }, true, oom);
        }
        ir_val_t v_span_w = emit_inst(arena, fn, (ir_inst_t){
            .op = IR_BINOP, .tok_op = TOK_MINUS, .type = wide_ty, .aux_type = wide_ty,
            .binop = {.lhs = v_end, .rhs = v_cur},
        }, true, oom);
        ir_val_t v_span_u = v_span_w;
        if (wide_ty != TYPE_UI64) {
            v_span_u = emit_inst(arena, fn, (ir_inst_t){
                .op = IR_CAST, .tok_op = TOK_EOF, .type = TYPE_UI64, .aux_type = wide_ty,
                .unop = {.operand = v_span_w},
            }, true, oom);
        }
        ir_val_t v_max = emit_inst(arena, fn, (ir_inst_t){
            .op = IR_CONST_INT, .tok_op = TOK_EOF, .type = TYPE_UI64, .aux_type = TYPE_NONE,
            .ival = PRESIZE_MAX_SPAN,
        }, true, oom);
        ir_val_t v_ok = emit_inst(arena, fn, (ir_inst_t){
            .op = IR_BINOP, .tok_op = TOK_LT, .type = TYPE_BOOL, .aux_type = TYPE_UI64,
            .binop = {.lhs = v_span_u, .rhs = v_max},
        }, true, oom);
        if (*oom) return false;

        pre_blk.inst_count = (uint32_t)fn->insts.len - pre_blk.first_inst;
        pre_blk.has_term = true;
        pre_blk.term = (ir_term_t){
            .kind = IR_TERM_COND_BR,
            .cond = v_ok,
            .target = res_bb,
            .else_bb = body_bb,
        };

        /* Emit `for.res`: recompute widened count inside block (non-SSA rule: block-local vals). */
        ir_block_t res_blk = {.label = "for.res", .first_inst = (uint32_t)fn->insts.len};
        ir_val_t r_cur = emit_inst(arena, fn, (ir_inst_t){
            .op = IR_LOAD_SLOT, .tok_op = TOK_EOF, .type = elem_ty, .aux_type = TYPE_NONE,
            .slot_op = {.slot = cur_slot},
        }, true, oom);
        ir_val_t r_end = emit_inst(arena, fn, (ir_inst_t){
            .op = IR_LOAD_SLOT, .tok_op = TOK_EOF, .type = elem_ty, .aux_type = TYPE_NONE,
            .slot_op = {.slot = end_slot},
        }, true, oom);
        if (elem_ty != wide_ty) {
            r_cur = emit_inst(arena, fn, (ir_inst_t){
                .op = IR_CAST, .tok_op = TOK_EOF, .type = wide_ty, .aux_type = elem_ty,
                .unop = {.operand = r_cur},
            }, true, oom);
            r_end = emit_inst(arena, fn, (ir_inst_t){
                .op = IR_CAST, .tok_op = TOK_EOF, .type = wide_ty, .aux_type = elem_ty,
                .unop = {.operand = r_end},
            }, true, oom);
        }
        ir_val_t r_span = emit_inst(arena, fn, (ir_inst_t){
            .op = IR_BINOP, .tok_op = TOK_MINUS, .type = wide_ty, .aux_type = wide_ty,
            .binop = {.lhs = r_end, .rhs = r_cur},
        }, true, oom);
        if (wide_ty != TYPE_I64) {
            r_span = emit_inst(arena, fn, (ir_inst_t){
                .op = IR_CAST, .tok_op = TOK_EOF, .type = TYPE_I64, .aux_type = wide_ty,
                .unop = {.operand = r_span},
            }, true, oom);
        }
        ir_val_t r_one = emit_inst(arena, fn, (ir_inst_t){
            .op = IR_CONST_INT, .tok_op = TOK_EOF, .type = TYPE_I64, .aux_type = TYPE_NONE,
            .ival = 1,
        }, true, oom);
        ir_val_t r_cnt = emit_inst(arena, fn, (ir_inst_t){
            .op = IR_BINOP, .tok_op = TOK_PLUS, .type = TYPE_I64, .aux_type = TYPE_I64,
            .binop = {.lhs = r_span, .rhs = r_one},
        }, true, oom);

        for (size_t t = 0; t < targets.len; t++) {
            push_target_t pt = targets.items[t];
            ir_val_t lv = emit_inst(arena, fn, (ir_inst_t){
                .op = IR_LOAD_SLOT, .tok_op = TOK_EOF, .type = pt.list_ty, .aux_type = TYPE_NONE,
                .slot_op = {.slot = pt.slot},
            }, true, oom);
            ir_val_t old_len = emit_inst(arena, fn, (ir_inst_t){
                .op = IR_LIST_LEN, .tok_op = TOK_EOF, .type = TYPE_I64, .aux_type = pt.list_ty,
                .unop = {.operand = lv},
            }, true, oom);
            ir_val_t need = emit_inst(arena, fn, (ir_inst_t){
                .op = IR_BINOP, .tok_op = TOK_PLUS, .type = TYPE_I64, .aux_type = TYPE_I64,
                .binop = {.lhs = old_len, .rhs = r_cnt},
            }, true, oom);
            (void)emit_inst(arena, fn, (ir_inst_t){
                .op = IR_LIST_RESERVE, .tok_op = TOK_EOF, .type = TYPE_UNIT,
                .aux_type = pt.elem_ty,
                .binop = {.lhs = lv, .rhs = need},
            }, false, oom);
        }
        if (*oom) return false;

        res_blk.inst_count = (uint32_t)fn->insts.len - res_blk.first_inst;
        res_blk.has_term = true;
        res_blk.term = (ir_term_t){
            .kind = IR_TERM_BR,
            .target = body_bb,
        };

        if (!array_push(arena, &fn->blocks, pre_blk) ||
            !array_push(arena, &fn->blocks, res_blk)) {
            *oom = true;
            return false;
        }
        /* Redirect preheader's entry edge through `for.pre` (back-edge from `for.inc` stays). */
        fn->blocks.items[b].term.target = pre_bb;
    }
    return true;
}

bool ir_presize_lists(ir_module_t *mod) {
    if (mod == nullptr || !mod->ok || mod->oom || mod->arena == nullptr) {
        return false;
    }
    bool oom = false;
    for (size_t f = 0; f < mod->fns.len; f++) {
        if (!presize_fn(mod->arena, &mod->fns.items[f], &oom)) {
            if (oom) mod->oom = true;
            return false;
        }
    }
    return true;
}
