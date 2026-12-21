/*
 * ir/bounds/counter.c - Pass 3: Single-block `i64` counter `while` loop
 * versioning (`* m <= lim { ... xs[m] ... ~ m = m + step }`).
 *
 * Guard chain (outside the loop, jumping to the original `loop.cond` on fail):
 *   1. m >= 0
 *   2. step > 0
 *   3. lim <= INT64_MAX - step   (guarantees `m + step` never overflows)
 *   4. for each target list xs: (ui64)lim < (ui64)xs.len
 */

#include "ir/bounds/internal.h"

#include <limits.h>

static bool emit_counter_guard_cmp(arena_t *arena, ir_fn_t *fn,
                                   ir_inst_t lhs_in, ir_inst_t rhs_in, token_kind_t op,
                                   ir_block_id_t ok_bb, ir_block_id_t fail_bb, bool *oom) {
    ir_block_t blk = {.label = "ver.guard", .first_inst = (uint32_t)fn->insts.len};
    ir_val_t vl = bounds_emit_inst(arena, fn, lhs_in, true, oom);
    ir_val_t vr = bounds_emit_inst(arena, fn, rhs_in, true, oom);
    ir_val_t vcmp = bounds_emit_inst(arena, fn, (ir_inst_t){
        .op = IR_BINOP, .tok_op = op, .type = TYPE_BOOL, .aux_type = TYPE_I64,
        .binop = {.lhs = vl, .rhs = vr},
    }, true, oom);
    if (*oom) {
        return false;
    }
    blk.inst_count = (uint32_t)fn->insts.len - blk.first_inst;
    blk.has_term = true;
    blk.term = (ir_term_t){
        .kind = IR_TERM_COND_BR,
        .cond = vcmp,
        .target = ok_bb,
        .else_bb = fail_bb,
    };
    if (!array_push(arena, &fn->blocks, blk)) {
        *oom = true;
        return false;
    }
    return true;
}

bool bounds_version_counter_loops(arena_t *arena, const ir_module_t *mod, ir_fn_t *fn, bool *oom) {
    size_t orig_blocks = fn->blocks.len;
    for (size_t b = 0; b < orig_blocks; b++) {
        const ir_block_t *cond = &fn->blocks.items[b];
        if (!bounds_is_label(cond, "loop.cond") || !cond->has_term ||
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
        if (m_slot >= fn->slots.len ||
            (!lim_is_const && (lim_slot >= fn->slots.len || lim_slot == m_slot))) {
            continue;
        }

        /* Match single-block `loop.body` jumping directly back to `cond_bb`. */
        const ir_block_t *body = &fn->blocks.items[body_bb];
        if (!bounds_is_label(body, "loop.body") || !body->has_term ||
            body->term.kind != IR_TERM_BR || body->term.target != cond_bb) {
            continue;
        }

        /* Find the unique increment `store m_slot, m + step` in `loop.body`. */
        uint32_t inc_store_off = UINT32_MAX;
        uint32_t write_count = 0;
        for (uint32_t k = 0; k < body->inst_count; k++) {
            const ir_inst_t *in = &fn->insts.items[body->first_inst + k];
            if (bounds_slot_is_written(in, m_slot)) {
                write_count++;
                if (in->op == IR_STORE_SLOT) {
                    inc_store_off = k;
                }
            }
            if (!lim_is_const && bounds_slot_is_written(in, lim_slot)) {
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
        ir_slot_id_t ls = bounds_trace_load_slot(fn, body->first_inst, inc_store_off,
                                                 add_in->binop.lhs);
        ir_slot_id_t rs = bounds_trace_load_slot(fn, body->first_inst, inc_store_off,
                                                 add_in->binop.rhs);
        ir_val_t step_v = IR_VAL_NONE;
        if (ls == m_slot) {
            step_v = add_in->binop.rhs;
        } else if (rs == m_slot) {
            step_v = add_in->binop.lhs;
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
        if (!step_is_const &&
            (step_slot == UINT32_MAX || step_slot >= fn->slots.len || step_slot == m_slot)) {
            continue;
        }
        if (!step_is_const) {
            bool step_written = false;
            for (uint32_t k = 0; k < body->inst_count; k++) {
                if (bounds_slot_is_written(&fn->insts.items[body->first_inst + k], step_slot)) {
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
            ir_slot_id_t lslot = bounds_trace_load_slot(fn, body->first_inst, k, list_v);
            ir_slot_id_t islot = bounds_trace_load_slot(fn, body->first_inst, k, idx_v);
            if (islot != m_slot || lslot == UINT32_MAX || lslot >= fn->slots.len ||
                !type_is_list(mod->types, fn->slots.items[lslot].type)) {
                continue;
            }
            bool clobbered = false;
            for (uint32_t k2 = 0; k2 < body->inst_count; k2++) {
                if (bounds_slot_is_written(&fn->insts.items[body->first_inst + k2], lslot)) {
                    clobbered = true;
                    break;
                }
            }
            if (clobbered) {
                continue;
            }
            if (!bounds_add_unique_slot(arena, &list_slots, lslot, oom)) {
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
        size_t nblocks = fn->blocks.len;
        bool has_ext_pred = false;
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
        if (!bounds_clone_loop_unchecked(arena, fn, &loop_bbs, &marks, &fast_cond_bb, oom)) {
            return false;
        }

        /* Emit guard chain: m >= 0 && step > 0 && lim <= INT64_MAX - step && (ui64)lim < len. */
        ir_block_id_t first_guard = (ir_block_id_t)fn->blocks.len;
        ir_inst_t m_ld = {.op = IR_LOAD_SLOT, .tok_op = TOK_EOF, .type = TYPE_I64,
                          .aux_type = TYPE_NONE, .slot_op = {.slot = m_slot}};
        ir_inst_t zero = {.op = IR_CONST_INT, .tok_op = TOK_EOF, .type = TYPE_I64,
                          .aux_type = TYPE_NONE, .ival = 0};
        ir_inst_t step_in = step_is_const
            ? (ir_inst_t){.op = IR_CONST_INT, .tok_op = TOK_EOF, .type = TYPE_I64,
                          .aux_type = TYPE_NONE, .ival = step_const}
            : (ir_inst_t){.op = IR_LOAD_SLOT, .tok_op = TOK_EOF, .type = TYPE_I64,
                          .aux_type = TYPE_NONE, .slot_op = {.slot = step_slot}};
        ir_inst_t lim_in = lim_is_const
            ? (ir_inst_t){.op = IR_CONST_INT, .tok_op = TOK_EOF, .type = TYPE_I64,
                          .aux_type = TYPE_NONE, .ival = lim_const}
            : (ir_inst_t){.op = IR_LOAD_SLOT, .tok_op = TOK_EOF, .type = TYPE_I64,
                          .aux_type = TYPE_NONE, .slot_op = {.slot = lim_slot}};

        if (!emit_counter_guard_cmp(arena, fn, m_ld, zero, TOK_GT_EQ,
                                    first_guard + 1, cond_bb, oom) ||
            !emit_counter_guard_cmp(arena, fn, step_in, zero, TOK_GT,
                                    first_guard + 2, cond_bb, oom)) {
            return false;
        }

        /* Guard 2: lim <= INT64_MAX - step */
        ir_block_t g2 = {.label = "ver.guard", .first_inst = (uint32_t)fn->insts.len};
        ir_val_t v_lim2 = bounds_emit_inst(arena, fn, lim_in, true, oom);
        ir_val_t v_max = bounds_emit_inst(arena, fn, (ir_inst_t){
            .op = IR_CONST_INT, .tok_op = TOK_EOF, .type = TYPE_I64,
            .aux_type = TYPE_NONE, .ival = (uint64_t)INT64_MAX,
        }, true, oom);
        ir_val_t v_step2 = bounds_emit_inst(arena, fn, step_in, true, oom);
        ir_val_t v_safe = bounds_emit_inst(arena, fn, (ir_inst_t){
            .op = IR_BINOP, .tok_op = TOK_MINUS, .type = TYPE_I64, .aux_type = TYPE_I64,
            .binop = {.lhs = v_max, .rhs = v_step2},
        }, true, oom);
        ir_val_t v_no_ovf = bounds_emit_inst(arena, fn, (ir_inst_t){
            .op = IR_BINOP, .tok_op = TOK_LT_EQ, .type = TYPE_BOOL, .aux_type = TYPE_I64,
            .binop = {.lhs = v_lim2, .rhs = v_safe},
        }, true, oom);
        if (*oom) {
            return false;
        }
        g2.inst_count = (uint32_t)fn->insts.len - g2.first_inst;
        g2.has_term = true;
        g2.term = (ir_term_t){
            .kind = IR_TERM_COND_BR,
            .cond = v_no_ovf,
            .target = first_guard + 3,
            .else_bb = cond_bb,
        };
        if (!array_push(arena, &fn->blocks, g2)) {
            *oom = true;
            return false;
        }

        /* Guards 3+: (ui64)lim < (ui64)xs.len for each target list slot. */
        for (size_t li = 0; li < list_slots.len; li++) {
            ir_block_id_t next_ok = (li + 1 < list_slots.len)
                ? (ir_block_id_t)(fn->blocks.len + 1)
                : fast_cond_bb;
            if (!bounds_emit_guard_lt_len(arena, fn, lim_slot, TYPE_I64, lim_is_const, lim_const,
                                          list_slots.items[li], next_ok, cond_bb, oom)) {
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
