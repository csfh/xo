/*
 * ir/region/summary.c - Call-graph Tarjan SCCs and interprocedural parameter
 * escape summaries for region inference.
 */

#include "ir/region/internal.h"

#include <stdint.h>

typedef struct tarjan_t {
    arena_t *arena;
    const ir_module_t *mod;
    uint32_t index_counter;
    uint32_t scc_counter;
    uint32_t *index;
    uint32_t *lowlink;
    bool *on_stack;
    uint32_t *stack;
    uint32_t stack_len;
    uint32_t *scc_id;
    uint32_t *scc_size;
    bool *self_edge;
} tarjan_t;

static void tarjan_visit(tarjan_t *t, uint32_t f) {
    t->index[f] = t->index_counter;
    t->lowlink[f] = t->index_counter;
    t->index_counter++;
    t->stack[t->stack_len++] = f;
    t->on_stack[f] = true;

    const ir_fn_t *fn = &t->mod->fns.items[f];
    for (size_t i = 0; i < fn->insts.len; i++) {
        const ir_inst_t *in = &fn->insts.items[i];
        uint32_t g = UINT32_MAX;
        if (in->op == IR_CALL) {
            g = in->call.target;
        } else if (in->op == IR_CONST_FN && in->fn_ref.target != INSTANCE_NONE) {
            g = in->fn_ref.target;
        } else if (in->op == IR_CLOSURE_NEW) {
            g = in->closure_new.target;
        } else if (in->op == IR_SPAWN) {
            g = in->spawn.target;
        }
        if (g >= t->mod->fns.len) {
            continue;
        }
        if (g == f) {
            t->self_edge[f] = true;
        }
        if (t->index[g] == UINT32_MAX) {
            tarjan_visit(t, g);
            if (t->lowlink[g] < t->lowlink[f]) {
                t->lowlink[f] = t->lowlink[g];
            }
        } else if (t->on_stack[g] && t->index[g] < t->lowlink[f]) {
            t->lowlink[f] = t->index[g];
        }
    }

    if (t->lowlink[f] == t->index[f]) {
        uint32_t sid = t->scc_counter++;
        uint32_t sz = 0;
        for (;;) {
            uint32_t w = t->stack[--t->stack_len];
            t->on_stack[w] = false;
            t->scc_id[w] = sid;
            sz++;
            if (w == f) {
                break;
            }
        }
        t->scc_size[sid] = sz;
    }
}

static bool mark_taint_escaping(const ir_fn_t *fn, const uint64_t *vt, size_t nw,
                                ir_val_t v, bool *escapes) {
    if (v >= fn->nvalues) {
        return false;
    }
    bool changed = false;
    for (uint32_t p = 0; p < fn->nparams; p++) {
        if (bitset_test(&vt[v * nw], p) && !escapes[p]) {
            escapes[p] = true;
            changed = true;
        }
    }
    return changed;
}

/*
 * Computes parameter-escape summaries for every function instance in `mod`.
 *
 * A parameter `p` is proven non-escaping only when values derived from it are
 * never returned, never stored into another object (`IR_STRUCT_INIT`,
 * `IR_FIELD_SET`, `IR_PTR_STORE`, `IR_LIST_NEW`, `IR_LIST_SET`, `IR_LIST_PUSH`),
 * and never passed to a callee parameter that escapes (or to a function in the
 * same recursive call-graph SCC, which starts from "escapes" for soundness).
 */
bool region_compute_call_summaries(arena_t *arena, const ir_module_t *mod,
                                   call_summary_t *out) {
    size_t nfns = mod->fns.len;
    out->param_escapes = arena_alloc_zeroed(arena, nfns * sizeof *out->param_escapes);
    out->scc_id = arena_alloc_zeroed(arena, nfns * sizeof *out->scc_id);
    out->in_cycle = arena_alloc_zeroed(arena, nfns * sizeof *out->in_cycle);
    if (out->param_escapes == nullptr || out->scc_id == nullptr || out->in_cycle == nullptr) {
        return false;
    }

    tarjan_t tj = {
        .arena = arena,
        .mod = mod,
        .index = arena_alloc(arena, nfns * sizeof(uint32_t)),
        .lowlink = arena_alloc_zeroed(arena, nfns * sizeof(uint32_t)),
        .on_stack = arena_alloc_zeroed(arena, nfns * sizeof(bool)),
        .stack = arena_alloc(arena, nfns * sizeof(uint32_t)),
        .scc_id = out->scc_id,
        .scc_size = arena_alloc_zeroed(arena, nfns * sizeof(uint32_t)),
        .self_edge = arena_alloc_zeroed(arena, nfns * sizeof(bool)),
    };
    if (tj.index == nullptr || tj.lowlink == nullptr || tj.on_stack == nullptr ||
        tj.stack == nullptr || tj.scc_size == nullptr || tj.self_edge == nullptr) {
        return false;
    }
    for (size_t f = 0; f < nfns; f++) {
        tj.index[f] = UINT32_MAX;
        const ir_fn_t *fn = &mod->fns.items[f];
        if (fn->nparams > 0) {
            out->param_escapes[f] = arena_alloc_zeroed(arena, fn->nparams * sizeof(bool));
            if (out->param_escapes[f] == nullptr) {
                return false;
            }
        }
    }
    for (size_t f = 0; f < nfns; f++) {
        if (tj.index[f] == UINT32_MAX) {
            tarjan_visit(&tj, (uint32_t)f);
        }
    }
    for (size_t f = 0; f < nfns; f++) {
        uint32_t sid = out->scc_id[f];
        out->in_cycle[f] = tj.scc_size[sid] > 1 || tj.self_edge[f];
    }

    uint64_t **val_taint = arena_alloc_zeroed(arena, nfns * sizeof *val_taint);
    uint64_t **slot_taint = arena_alloc_zeroed(arena, nfns * sizeof *slot_taint);
    size_t *nwords = arena_alloc_zeroed(arena, nfns * sizeof *nwords);
    if (val_taint == nullptr || slot_taint == nullptr || nwords == nullptr) {
        return false;
    }
    for (size_t f = 0; f < nfns; f++) {
        const ir_fn_t *fn = &mod->fns.items[f];
        if (fn->nparams == 0) {
            continue;
        }
        size_t nw = bitset_words(fn->nparams);
        nwords[f] = nw;
        size_t nv = fn->nvalues > 0 ? fn->nvalues : 1;
        size_t ns = fn->slots.len > 0 ? fn->slots.len : 1;
        val_taint[f] = arena_alloc_zeroed(arena, nv * nw * sizeof(uint64_t));
        slot_taint[f] = arena_alloc_zeroed(arena, ns * nw * sizeof(uint64_t));
        if (val_taint[f] == nullptr || slot_taint[f] == nullptr) {
            return false;
        }
        for (uint32_t p = 0; p < fn->nparams; p++) {
            ir_slot_id_t sl = fn->params[p];
            if (sl < fn->slots.len) {
                bitset_set(&slot_taint[f][sl * nw], p);
            }
        }
    }

    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t f = 0; f < nfns; f++) {
            const ir_fn_t *fn = &mod->fns.items[f];
            if (fn->nparams == 0) {
                continue;
            }
            size_t nw = nwords[f];
            uint64_t *vt = val_taint[f];
            uint64_t *st = slot_taint[f];

            bool local_changed = true;
            while (local_changed) {
                local_changed = false;
                for (size_t b = 0; b < fn->blocks.len; b++) {
                    const ir_block_t *blk = &fn->blocks.items[b];
                    for (uint32_t i = 0; i < blk->inst_count; i++) {
                        const ir_inst_t *in = &fn->insts.items[blk->first_inst + i];
                        switch (in->op) {
                        case IR_LOAD_SLOT:
                            if (in->result < fn->nvalues && in->slot_op.slot < fn->slots.len) {
                                local_changed |= bitset_or(&vt[in->result * nw],
                                                           &st[in->slot_op.slot * nw], nw);
                            }
                            break;
                        case IR_STORE_SLOT:
                            if (in->slot_op.slot < fn->slots.len && in->slot_op.val < fn->nvalues) {
                                local_changed |= bitset_or(&st[in->slot_op.slot * nw],
                                                           &vt[in->slot_op.val * nw], nw);
                            }
                            break;
                        case IR_FIELD_GET:
                        case IR_TUPLE_GET:
                            if (in->result < fn->nvalues && in->field_get.base < fn->nvalues) {
                                local_changed |= bitset_or(&vt[in->result * nw],
                                                           &vt[in->field_get.base * nw], nw);
                            }
                            break;
                        case IR_LIST_GET:
                            if (in->result < fn->nvalues && in->binop.lhs < fn->nvalues) {
                                local_changed |= bitset_or(&vt[in->result * nw],
                                                           &vt[in->binop.lhs * nw], nw);
                            }
                            break;
                        case IR_STR_SLICE:
                            /* A slice shares the source string's backing buffer and owner. */
                            if (in->result < fn->nvalues && in->str_slice.str < fn->nvalues) {
                                local_changed |= bitset_or(&vt[in->result * nw],
                                                           &vt[in->str_slice.str * nw], nw);
                            }
                            break;
                        case IR_UNION_WRAP:
                        case IR_UNION_UNWRAP:
                            if (in->result < fn->nvalues && in->union_op.operand < fn->nvalues) {
                                local_changed |= bitset_or(&vt[in->result * nw],
                                                           &vt[in->union_op.operand * nw], nw);
                            }
                            break;
                        case IR_STRUCT_INIT:
                        case IR_TUPLE_INIT:
                            for (uint32_t k = 0; k < in->struct_init.arg_count; k++) {
                                ir_val_t av = fn->args.items[in->struct_init.arg_start + k];
                                changed |= mark_taint_escaping(fn, vt, nw, av,
                                                               out->param_escapes[f]);
                            }
                            break;
                        case IR_LIST_NEW:
                            for (uint32_t k = 0; k < in->list_new.arg_count; k++) {
                                ir_val_t av = fn->args.items[in->list_new.arg_start + k];
                                changed |= mark_taint_escaping(fn, vt, nw, av,
                                                               out->param_escapes[f]);
                            }
                            break;
                        case IR_LIST_SET:
                            changed |= mark_taint_escaping(fn, vt, nw, in->list_set.val,
                                                           out->param_escapes[f]);
                            if (ir_type_is_rc_capable(mod, in->aux_type)) {
                                changed |= mark_taint_escaping(fn, vt, nw, in->list_set.list,
                                                               out->param_escapes[f]);
                            }
                            break;
                        case IR_LIST_PUSH:
                            changed |= mark_taint_escaping(fn, vt, nw, in->binop.rhs,
                                                           out->param_escapes[f]);
                            if (ir_type_is_rc_capable(mod, in->aux_type)) {
                                changed |= mark_taint_escaping(fn, vt, nw, in->binop.lhs,
                                                               out->param_escapes[f]);
                            }
                            break;
                        case IR_MAP_PUT:
                            if (in->result < fn->nvalues && in->map_op.map < fn->nvalues) {
                                local_changed |= bitset_or(&vt[in->result * nw],
                                                           &vt[in->map_op.map * nw], nw);
                            }
                            changed |= mark_taint_escaping(fn, vt, nw, in->map_op.key,
                                                           out->param_escapes[f]);
                            changed |= mark_taint_escaping(fn, vt, nw, in->map_op.val,
                                                           out->param_escapes[f]);
                            if (ir_type_is_rc_capable(mod, in->map_op.key_type) ||
                                ir_type_is_rc_capable(mod, in->map_op.val_type)) {
                                changed |= mark_taint_escaping(fn, vt, nw, in->map_op.map,
                                                               out->param_escapes[f]);
                            }
                            break;
                        case IR_MAP_SEED:
                        case IR_MAP_GET:
                        case IR_MAP_REMOVE:
                            if (in->result < fn->nvalues && in->map_op.map < fn->nvalues) {
                                local_changed |= bitset_or(&vt[in->result * nw],
                                                           &vt[in->map_op.map * nw], nw);
                            }
                            break;
                        case IR_MAP_KEYS:
                        case IR_MAP_VALUES:
                        case IR_MAP_ENTRIES:
                            if (in->result < fn->nvalues && in->map_op.map < fn->nvalues) {
                                local_changed |= bitset_or(&vt[in->result * nw],
                                                           &vt[in->map_op.map * nw], nw);
                            }
                            if (ir_type_is_rc_capable(mod, type_list_elem(mod->types, in->type))) {
                                changed |= mark_taint_escaping(fn, vt, nw, in->map_op.map,
                                                               out->param_escapes[f]);
                            }
                            break;
                        case IR_FIELD_SET:
                            changed |= mark_taint_escaping(fn, vt, nw, in->field_set.val,
                                                           out->param_escapes[f]);
                            break;
                        case IR_PTR_STORE:
                            changed |= mark_taint_escaping(fn, vt, nw, in->binop.rhs,
                                                           out->param_escapes[f]);
                            break;
                        case IR_CLOSURE_NEW:
                            for (uint32_t k = 0; k < in->closure_new.arg_count; k++) {
                                ir_val_t av = fn->args.items[in->closure_new.arg_start + k];
                                changed |= mark_taint_escaping(fn, vt, nw, av,
                                                               out->param_escapes[f]);
                            }
                            break;
                        case IR_SPAWN:
                            /* Task captures and call-body arguments escape to the spawned task. */
                            for (uint32_t k = 0; k < in->spawn.arg_count; k++) {
                                ir_val_t av = fn->args.items[in->spawn.arg_start + k];
                                changed |= mark_taint_escaping(fn, vt, nw, av,
                                                               out->param_escapes[f]);
                            }
                            break;
                        case IR_CALL_INDIRECT:
                            for (uint32_t k = 0; k < in->call_indirect.arg_count; k++) {
                                ir_val_t av = fn->args.items[in->call_indirect.arg_start + k];
                                changed |= mark_taint_escaping(fn, vt, nw, av,
                                                               out->param_escapes[f]);
                            }
                            break;
                        case IR_CALL: {
                            instance_id_t g = in->call.target;
                            if (g >= nfns) {
                                break;
                            }
                            bool same_rec = out->in_cycle[f] && out->scc_id[f] == out->scc_id[g];
                            for (uint32_t k = 0; k < in->call.arg_count; k++) {
                                ir_val_t av = fn->args.items[in->call.arg_start + k];
                                bool callee_esc = same_rec ||
                                                  (k < mod->fns.items[g].nparams &&
                                                   out->param_escapes[g][k]);
                                if (callee_esc) {
                                    changed |= mark_taint_escaping(fn, vt, nw, av,
                                                                   out->param_escapes[f]);
                                }
                            }
                            break;
                        }
                        default:
                            break;
                        }
                    }
                    if (blk->term.kind == IR_TERM_RET && blk->term.ret_val != IR_VAL_NONE) {
                        changed |= mark_taint_escaping(fn, vt, nw, blk->term.ret_val,
                                                       out->param_escapes[f]);
                    }
                }
            }
        }
    }
    return true;
}

