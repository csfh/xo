/*
 * ir/borrow.c - Which parameters a function only borrows.
 *
 * A borrowed parameter costs the caller nothing: the caller keeps its count for
 * as long as the call takes. Where a function returns, stores or captures what
 * is in such a parameter, `ir/rc` retains it at that point. So only a function
 * that writes to the slot of a parameter, and so drops what the caller put
 * there, has to own it. Changing a list in place does not write to the slot.
 */

#include "ir/borrow.h"

#include <stdint.h>

static void disown(const ir_fn_t *fn, ir_slot_id_t slot, bool *borrowed) {
    for (uint32_t p = 0; p < fn->nparams; p++) {
        if (fn->params[p] == slot) {
            borrowed[p] = false;
        }
    }
}

bool ir_compute_borrowed_params(arena_t *arena, const ir_module_t *mod, bool ***out_borrowed) {
    bool **borrowed = arena_alloc_zeroed(arena, mod->fns.len * sizeof *borrowed);
    if (borrowed == nullptr) {
        return false;
    }
    for (size_t f = 0; f < mod->fns.len; f++) {
        const ir_fn_t *fn = &mod->fns.items[f];
        borrowed[f] = arena_alloc_zeroed(arena, (fn->nparams > 0 ? fn->nparams : 1) * sizeof(bool));
        if (borrowed[f] == nullptr) {
            return false;
        }
        for (uint32_t p = 0; p < fn->nparams; p++) {
            ir_slot_id_t s = fn->params[p];
            borrowed[f][p] = s < fn->slots.len && ir_type_is_rc_capable(mod, fn->slots.items[s].type);
        }
        for (size_t b = 0; b < fn->blocks.len; b++) {
            const ir_block_t *blk = &fn->blocks.items[b];
            for (uint32_t i = 0; i < blk->inst_count; i++) {
                const ir_inst_t *in = &fn->insts.items[blk->first_inst + i];
                if (in->op == IR_STORE_SLOT) {
                    disown(fn, in->slot_op.slot, borrowed[f]);
                } else if (in->op == IR_FIELD_SET && ir_type_is_rc_capable(mod, in->aux_type)) {
                    disown(fn, in->field_set.slot, borrowed[f]);
                }
            }
        }
    }
    *out_borrowed = borrowed;
    return true;
}
