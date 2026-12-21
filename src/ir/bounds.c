/*
 * ir/bounds.c - Minimal sound bounds-check elimination on xo IR.
 */

#include "ir/bounds.h"

#include <string.h>

static bool is_label(const ir_block_t *blk, const char *name) {
    return blk->label != nullptr && strcmp(blk->label, name) == 0;
}

static void elim_bounds_fn(ir_fn_t *fn) {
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
            bool list_ok = false;
            bool idx_ok = false;
            for (uint32_t j = i; j-- > 0; ) {
                const ir_inst_t *def = &fn->insts.items[body->first_inst + j];
                if (def->result == in->binop.lhs && def->op == IR_LOAD_SLOT &&
                    def->slot_op.slot == list_slot) {
                    list_ok = true;
                }
                if (def->result == in->binop.rhs && def->op == IR_LOAD_SLOT &&
                    def->slot_op.slot == idx_slot) {
                    idx_ok = true;
                }
            }
            if (list_ok && idx_ok) {
                in->flags |= IR_F_UNCHECKED;
                break;
            }
        }
    }
}

void ir_elim_bounds_checks(ir_module_t *mod) {
    if (mod == nullptr || !mod->ok || mod->oom) {
        return;
    }
    for (size_t f = 0; f < mod->fns.len; f++) {
        elim_bounds_fn(&mod->fns.items[f]);
    }
}
