/*
 * ir/rc/analyze.c - `may_be_rc` dataflow, and what instructions do with the
 * values, slots and lists they are given.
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

bool rc_inst_uses(arena_t *arena, const ir_module_t *mod, const ir_fn_t *fn, const ir_inst_t *in,
                  const bool *const *param_borrowed, rc_use_array_t *uses) {
    uses->len = 0;
    bool ok = true;
#define USE(v, t) (ok = ok && ((v) >= fn->nvalues || \
                               array_push(arena, uses, ((rc_use_t){.val = (v), .takes = (t)}))))
#define USE_ARGS(op, t)                                         \
    for (uint32_t k = 0; k < in->op.arg_count; k++) {           \
        USE(fn->args.items[in->op.arg_start + k], (t));         \
    }
    switch (in->op) {
    case IR_STORE_SLOT:
        USE(in->slot_op.val, true);
        break;
    case IR_FIELD_SET:
        USE(in->field_set.val, true);
        break;
    case IR_STRUCT_INIT:
    case IR_TUPLE_INIT:
        USE_ARGS(struct_init, true)
        break;
    case IR_LIST_NEW:
        USE_ARGS(list_new, true)
        break;
    case IR_CLOSURE_NEW:
        USE_ARGS(closure_new, true)
        break;
    case IR_SPAWN:
        USE_ARGS(spawn, true)
        break;
    case IR_CALL: {
        USE(in->call.env, false);
        instance_id_t g = in->call.target;
        bool known = param_borrowed != nullptr && g < mod->fns.len;
        USE_ARGS(call, !(known && k < mod->fns.items[g].nparams && param_borrowed[g][k]))
        break;
    }
    case IR_CALL_INDIRECT:
        /* The thunk retains the arguments that its function has to own. */
        USE(in->call_indirect.callee, false);
        USE_ARGS(call_indirect, false)
        break;
    case IR_UNION_WRAP:
        USE(in->union_op.operand, true);
        break;
    case IR_UNION_UNWRAP:
        USE(in->union_op.operand, false);
        break;
    case IR_JOIN:
    case IR_UNION_TAG:
    case IR_LIST_LEN:
    case IR_STR_LEN:
    case IR_STR_PARSE_INT:
    case IR_STR_PARSE_FLOAT:
    case IR_PRINT:
    case IR_SLEEP_MS:
        USE(in->unop.operand, false);
        break;
    case IR_LIST_PUSH:
        USE(in->binop.lhs, false);
        USE(in->binop.rhs, true);
        break;
    case IR_LIST_GET:
    case IR_STR_GET:
    case IR_BINOP:
        USE(in->binop.lhs, false);
        USE(in->binop.rhs, false);
        break;
    case IR_LIST_SET:
        USE(in->list_set.list, false);
        USE(in->list_set.val, true);
        break;
    case IR_STR_SLICE:
        USE(in->str_slice.str, false);
        break;
    case IR_STR_CASE:
    case IR_STR_REPEAT:
    case IR_STR_JOIN:
        USE(in->str_alloc.a, false);
        USE(in->str_alloc.b, false);
        break;
    case IR_MAP_PUT:
        USE(in->map_op.map, false);
        USE(in->map_op.key, true);
        USE(in->map_op.val, true);
        break;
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
        USE(in->map_op.map, false);
        USE(in->map_op.key, false);
        break;
    case IR_RTCALL:
        for (uint32_t k = 0; k < in->rtcall.nargs; k++) {
            USE(in->rtcall.args[k], false);
        }
        break;
    case IR_FIELD_GET:
    case IR_TUPLE_GET:
        USE(in->field_get.base, false);
        break;
    case IR_STR_BUILD:
        for (uint32_t k = 0; k < in->str_build.part_count; k++) {
            ir_str_part_t part = fn->str_parts.items[in->str_build.part_start + k];
            if (part.is_hole) {
                USE(part.val, false);
            }
        }
        break;
    default:
        break;
    }
#undef USE_ARGS
#undef USE
    return ok;
}

/* True if `in` can replace an element of a list, or let other code do so. */
bool rc_inst_may_change_list(const ir_inst_t *in) {
    switch (in->op) {
    case IR_LIST_SET:
    case IR_CALL:
    case IR_CALL_INDIRECT:
    case IR_SPAWN:
    case IR_JOIN:
    case IR_JOIN_FRAME_ENTER:
    case IR_JOIN_FRAME_EXIT:
    case IR_SLEEP_MS:
        return true;
    default:
        return false;
    }
}

/*
 * True if instruction `in` can take away what slot `s` holds.
 *
 * A slot owns its value and only its function writes it: closures capture by
 * value, and elements of lists and maps are retained when read. So whatever a
 * call or a write to a container drops, the count of the slot itself stays.
 */
bool rc_inst_may_clobber_slot(const ir_inst_t *in, ir_slot_id_t s) {
    switch (in->op) {
    case IR_STORE_SLOT:
    case IR_RELEASE_SLOT:
        return in->slot_op.slot == s;
    case IR_FIELD_SET:
        return in->field_set.slot == s;
    case IR_REGION_EXIT:
    case IR_SCOPE_EXIT:
        return true;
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

