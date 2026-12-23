/*
 * ir/borrow.c - Interprocedural borrowed-parameter analysis on xo IR.
 *
 * Overview
 * --------
 * Starts every RC-capable parameter as borrowed (`true`) and monotonically
 * disqualifies (`false`) any parameter whose slot is:
 *   - overwritten by `IR_STORE_SLOT`,
 *   - loaded into a value that is returned (`IR_TERM_RET`),
 *   - stored into another slot, struct literal, shape field, list literal,
 *     list element value (`IR_LIST_SET.val`), or list push value
 *     (`IR_LIST_PUSH.rhs`), or
 *   - passed as an argument to a callee parameter that is not itself borrowed.
 *
 * Mutating a borrowed list or shape *in place* (e.g. `swap(xs, i, j)` or
 * `push_rc(xs, v)`) does not capture ownership of the container itself, so
 * container parameters remain borrowed. Recursive call cycles (such as
 * `qsort(xs, lo, p - 1)`) converge cleanly under the optimistic fixpoint.
 */

#include "ir/borrow.h"

#include <stdint.h>

static int32_t find_param_index(const ir_fn_t *fn, ir_slot_id_t slot) {
    for (uint32_t p = 0; p < fn->nparams; p++) {
        if (fn->params[p] == slot) {
            return (int32_t)p;
        }
    }
    return -1;
}

bool ir_compute_borrowed_params(arena_t *arena, const ir_module_t *mod,
                                bool ***out_borrowed) {
    size_t nfns = mod->fns.len;
    bool **borrowed = arena_alloc_zeroed(arena, nfns * sizeof *borrowed);
    int32_t **val_param = arena_alloc_zeroed(arena, nfns * sizeof *val_param);
    if (borrowed == nullptr || val_param == nullptr) {
        return false;
    }

    for (size_t f = 0; f < nfns; f++) {
        const ir_fn_t *fn = &mod->fns.items[f];
        size_t np = fn->nparams > 0 ? fn->nparams : 1;
        size_t nv = fn->nvalues > 0 ? fn->nvalues : 1;
        borrowed[f] = arena_alloc_zeroed(arena, np * sizeof(bool));
        val_param[f] = arena_alloc(arena, nv * sizeof(int32_t));
        if (borrowed[f] == nullptr || val_param[f] == nullptr) {
            return false;
        }
        for (uint32_t p = 0; p < fn->nparams; p++) {
            ir_slot_id_t ps = fn->params[p];
            if (ps < fn->slots.len && ir_type_is_rc_capable(mod, fn->slots.items[ps].type)) {
                borrowed[f][p] = true;
            }
        }
        for (uint32_t v = 0; v < fn->nvalues; v++) {
            val_param[f][v] = -1;
        }
        /* Record values loaded directly from a parameter slot. */
        for (size_t b = 0; b < fn->blocks.len; b++) {
            const ir_block_t *blk = &fn->blocks.items[b];
            for (uint32_t i = 0; i < blk->inst_count; i++) {
                const ir_inst_t *in = &fn->insts.items[blk->first_inst + i];
                if (in->op == IR_LOAD_SLOT && in->result < fn->nvalues) {
                    int32_t p = find_param_index(fn, in->slot_op.slot);
                    if (p >= 0) {
                        val_param[f][in->result] = p;
                    }
                }
            }
        }
    }

    /* Pass 1: local disqualifications (reassignment, escape, field/list capture). */
    for (size_t f = 0; f < nfns; f++) {
        const ir_fn_t *fn = &mod->fns.items[f];
        const int32_t *vp = val_param[f];
        bool *br = borrowed[f];

        for (size_t b = 0; b < fn->blocks.len; b++) {
            const ir_block_t *blk = &fn->blocks.items[b];
            for (uint32_t i = 0; i < blk->inst_count; i++) {
                const ir_inst_t *in = &fn->insts.items[blk->first_inst + i];
                switch (in->op) {
                case IR_STORE_SLOT: {
                    int32_t dst_p = find_param_index(fn, in->slot_op.slot);
                    if (dst_p >= 0) {
                        br[dst_p] = false;
                    }
                    if (in->slot_op.val < fn->nvalues && vp[in->slot_op.val] >= 0) {
                        br[vp[in->slot_op.val]] = false;
                    }
                    break;
                }
                case IR_STRUCT_INIT:
                case IR_TUPLE_INIT:
                    for (uint32_t k = 0; k < in->struct_init.arg_count; k++) {
                        ir_val_t av = fn->args.items[in->struct_init.arg_start + k];
                        if (av < fn->nvalues && vp[av] >= 0) {
                            br[vp[av]] = false;
                        }
                    }
                    break;
                case IR_LIST_NEW:
                    for (uint32_t k = 0; k < in->list_new.arg_count; k++) {
                        ir_val_t av = fn->args.items[in->list_new.arg_start + k];
                        if (av < fn->nvalues && vp[av] >= 0) {
                            br[vp[av]] = false;
                        }
                    }
                    break;
                case IR_CLOSURE_NEW:
                    for (uint32_t k = 0; k < in->closure_new.arg_count; k++) {
                        ir_val_t av = fn->args.items[in->closure_new.arg_start + k];
                        if (av < fn->nvalues && vp[av] >= 0) {
                            br[vp[av]] = false;
                        }
                    }
                    break;
                case IR_SPAWN:
                    for (uint32_t k = 0; k < in->spawn.arg_count; k++) {
                        ir_val_t av = fn->args.items[in->spawn.arg_start + k];
                        if (av < fn->nvalues && vp[av] >= 0) {
                            br[vp[av]] = false;
                        }
                    }
                    break;
                case IR_FIELD_SET: {
                    /* Storing into a field of a param still borrows the param if non-capturing,
                     * but storing the param *value* captures it. */
                    if (in->field_set.val < fn->nvalues && vp[in->field_set.val] >= 0) {
                        br[vp[in->field_set.val]] = false;
                    }
                    break;
                }
                case IR_LIST_SET:
                    if (in->list_set.val < fn->nvalues && vp[in->list_set.val] >= 0) {
                        br[vp[in->list_set.val]] = false;
                    }
                    break;
                case IR_LIST_PUSH:
                    if (in->binop.rhs < fn->nvalues && vp[in->binop.rhs] >= 0) {
                        br[vp[in->binop.rhs]] = false;
                    }
                    break;
                case IR_MAP_PUT:
                    if (in->map_op.key < fn->nvalues && vp[in->map_op.key] >= 0) {
                        br[vp[in->map_op.key]] = false;
                    }
                    if (in->map_op.val < fn->nvalues && vp[in->map_op.val] >= 0) {
                        br[vp[in->map_op.val]] = false;
                    }
                    break;
                default:
                    break;
                }
            }
            if (blk->term.kind == IR_TERM_RET && blk->term.ret_val != IR_VAL_NONE &&
                blk->term.ret_val < fn->nvalues && vp[blk->term.ret_val] >= 0) {
                br[vp[blk->term.ret_val]] = false;
            }
        }
    }

    /* Pass 2: monotonic fixpoint over calls (forwarding to non-borrowed param disqualifies). */
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t f = 0; f < nfns; f++) {
            const ir_fn_t *fn = &mod->fns.items[f];
            const int32_t *vp = val_param[f];
            bool *br = borrowed[f];

            for (size_t b = 0; b < fn->blocks.len; b++) {
                const ir_block_t *blk = &fn->blocks.items[b];
                for (uint32_t i = 0; i < blk->inst_count; i++) {
                    const ir_inst_t *in = &fn->insts.items[blk->first_inst + i];
                    if (in->op != IR_CALL) {
                        continue;
                    }
                    instance_id_t g = in->call.target;
                    for (uint32_t k = 0; k < in->call.arg_count; k++) {
                        ir_val_t av = fn->args.items[in->call.arg_start + k];
                        if (av >= fn->nvalues || vp[av] < 0) {
                            continue;
                        }
                        int32_t p = vp[av];
                        if (!br[p]) {
                            continue;
                        }
                        bool callee_borrows =
                            (g < nfns && k < mod->fns.items[g].nparams && borrowed[g][k]);
                        if (!callee_borrows) {
                            br[p] = false;
                            changed = true;
                        }
                    }
                }
            }
        }
    }

    *out_borrowed = borrowed;
    return true;
}
