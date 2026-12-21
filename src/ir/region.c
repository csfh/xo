/*
 * ir/region.c - Scope-tree derivation, natural loop detection, call-graph
 * parameter escape summaries, points-to fixpoint, region marker insertion,
 * and explicit RC retain/release insertion.
 */

#include "ir/borrow.h"
#include "ir/bounds.h"
#include "ir/inline.h"
#include "ir/presize.h"
#include "ir/rc.h"
#include "ir/region.h"

#include <inttypes.h>
#include <stdint.h>
#include <string.h>

/* ---- Small arena-backed bitset helpers ---- */

static size_t bitset_words(size_t nbits) {
    return (nbits + 63) / 64;
}

static uint64_t *bitset_alloc(arena_t *arena, size_t nbits) {
    size_t w = bitset_words(nbits);
    return w > 0 ? arena_alloc_zeroed(arena, w * sizeof(uint64_t)) : nullptr;
}

static bool bitset_test(const uint64_t *bs, size_t bit) {
    return (bs[bit / 64] & (UINT64_C(1) << (bit % 64))) != 0;
}

static bool bitset_set(uint64_t *bs, size_t bit) {
    uint64_t mask = UINT64_C(1) << (bit % 64);
    uint64_t *word = &bs[bit / 64];
    if ((*word & mask) != 0) {
        return false;
    }
    *word |= mask;
    return true;
}

static bool bitset_or(uint64_t *dst, const uint64_t *src, size_t nwords) {
    bool changed = false;
    for (size_t i = 0; i < nwords; i++) {
        uint64_t next = dst[i] | src[i];
        if (next != dst[i]) {
            dst[i] = next;
            changed = true;
        }
    }
    return changed;
}

static bool bitset_and(uint64_t *dst, const uint64_t *src, size_t nwords) {
    bool changed = false;
    for (size_t i = 0; i < nwords; i++) {
        uint64_t next = dst[i] & src[i];
        if (next != dst[i]) {
            dst[i] = next;
            changed = true;
        }
    }
    return changed;
}

/* ---- Call-graph SCCs (Tarjan) and interprocedural parameter escape summaries ---- */

typedef struct call_summary_t {
    /* Per function: param_escapes[f][p] is true when param p may escape callee f. */
    bool **param_escapes;
    /* Per function: Tarjan SCC id and whether that SCC is part of a cycle. */
    uint32_t *scc_id;
    bool *in_cycle;
} call_summary_t;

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
        if (in->op != IR_CALL || in->call.target >= t->mod->fns.len) {
            continue;
        }
        uint32_t g = in->call.target;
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
static bool compute_call_summaries(arena_t *arena, const ir_module_t *mod,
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
                        case IR_STRUCT_INIT:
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
                        case IR_FIELD_SET:
                            changed |= mark_taint_escaping(fn, vt, nw, in->field_set.val,
                                                           out->param_escapes[f]);
                            break;
                        case IR_PTR_STORE:
                            changed |= mark_taint_escaping(fn, vt, nw, in->binop.rhs,
                                                           out->param_escapes[f]);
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

/* ---- Per-function scope tree, natural loops, and points-to inference ---- */

typedef struct loop_info_t {
    ir_block_id_t header;
    uint64_t *body_blocks; /* bitset over 0..nblocks-1 */
    uint64_t *body_scopes; /* bitset over local scope indices 0..nscopes-1 */
} loop_info_t;

typedef struct scope_entry_t {
    uint32_t *items;
    uint32_t len;
    bool set;
} scope_entry_t;

typedef struct fn_ctx_t {
    arena_t *arena;
    ir_module_t *mod;
    ir_fn_t *fn;

    array_t(uint32_t) scope_ids;
    array_t(uint32_t) scope_parent;
    array_t(uint32_t) scope_depth;
    array_t(loop_info_t) loops;
} fn_ctx_t;

static uint32_t find_local_scope(const fn_ctx_t *ctx, uint32_t scope_id) {
    for (size_t i = 0; i < ctx->scope_ids.len; i++) {
        if (ctx->scope_ids.items[i] == scope_id) {
            return (uint32_t)i;
        }
    }
    return UINT32_MAX;
}

static uint32_t intern_local_scope(fn_ctx_t *ctx, uint32_t scope_id) {
    uint32_t found = find_local_scope(ctx, scope_id);
    if (found != UINT32_MAX) {
        return found;
    }
    uint32_t id = (uint32_t)ctx->scope_ids.len;
    if (!array_push(ctx->arena, &ctx->scope_ids, scope_id) ||
        !array_push(ctx->arena, &ctx->scope_parent, UINT32_MAX) ||
        !array_push(ctx->arena, &ctx->scope_depth, UINT32_MAX)) {
        return UINT32_MAX;
    }
    return id;
}

static uint32_t lca_local_scope(const fn_ctx_t *ctx, uint32_t a, uint32_t b) {
    if (a == UINT32_MAX || b == UINT32_MAX) {
        return UINT32_MAX;
    }
    while (ctx->scope_depth.items[a] > ctx->scope_depth.items[b]) {
        a = ctx->scope_parent.items[a];
        if (a == UINT32_MAX) {
            return UINT32_MAX;
        }
    }
    while (ctx->scope_depth.items[b] > ctx->scope_depth.items[a]) {
        b = ctx->scope_parent.items[b];
        if (b == UINT32_MAX) {
            return UINT32_MAX;
        }
    }
    while (a != b) {
        a = ctx->scope_parent.items[a];
        b = ctx->scope_parent.items[b];
        if (a == UINT32_MAX || b == UINT32_MAX) {
            return UINT32_MAX;
        }
    }
    return a;
}

static bool derive_scope_tree_and_loops(fn_ctx_t *ctx, uint32_t *alloc_create_ls,
                                        const uint32_t *inst_alloc_idx) {
    const ir_fn_t *fn = ctx->fn;
    uint32_t nb = (uint32_t)fn->blocks.len;
    if (nb == 0) {
        return true;
    }

    scope_entry_t *entry = arena_alloc_zeroed(ctx->arena, nb * sizeof *entry);
    ir_block_id_t *queue = arena_alloc(ctx->arena, nb * sizeof *queue);
    bool *reach = arena_alloc_zeroed(ctx->arena, nb * sizeof *reach);
    array_t(uint32_t) stk = {0};
    if (entry == nullptr || queue == nullptr || reach == nullptr) {
        return false;
    }
    entry[0].set = true;
    reach[0] = true;
    uint32_t head = 0;
    uint32_t tail = 0;
    queue[tail++] = 0;

    while (head < tail) {
        ir_block_id_t b = queue[head++];
        const ir_block_t *blk = &fn->blocks.items[b];
        stk.len = 0;
        if (entry[b].len > 0) {
            if (!array_reserve(ctx->arena, &stk, entry[b].len)) {
                return false;
            }
            memcpy(stk.items, entry[b].items, entry[b].len * sizeof(uint32_t));
            stk.len = entry[b].len;
        }
        for (uint32_t i = 0; i < blk->inst_count; i++) {
            uint32_t idx = blk->first_inst + i;
            const ir_inst_t *in = &fn->insts.items[idx];
            if (in->op == IR_SCOPE_ENTER) {
                uint32_t ls = intern_local_scope(ctx, in->scope_id);
                if (ls == UINT32_MAX) {
                    return false;
                }
                if (ctx->scope_depth.items[ls] == UINT32_MAX) {
                    ctx->scope_parent.items[ls] = stk.len > 0 ? stk.items[stk.len - 1] : UINT32_MAX;
                    ctx->scope_depth.items[ls] = (uint32_t)stk.len;
                }
                if (!array_push(ctx->arena, &stk, ls)) {
                    return false;
                }
            } else if (in->op == IR_SCOPE_EXIT) {
                if (stk.len > 0) {
                    stk.len--;
                }
            } else if (ir_inst_allocates(in)) {
                uint32_t ai = inst_alloc_idx[idx];
                alloc_create_ls[ai] = stk.len > 0 ? stk.items[stk.len - 1] : UINT32_MAX;
            }
        }
        ir_block_id_t succs[2];
        uint32_t nsucc = 0;
        if (blk->term.kind == IR_TERM_BR && blk->term.target < nb) {
            succs[nsucc++] = blk->term.target;
        } else if (blk->term.kind == IR_TERM_COND_BR) {
            if (blk->term.target < nb) {
                succs[nsucc++] = blk->term.target;
            }
            if (blk->term.else_bb < nb) {
                succs[nsucc++] = blk->term.else_bb;
            }
        }
        for (uint32_t s = 0; s < nsucc; s++) {
            ir_block_id_t t = succs[s];
            if (!entry[t].set) {
                entry[t].set = true;
                reach[t] = true;
                entry[t].len = (uint32_t)stk.len;
                if (stk.len > 0) {
                    entry[t].items = arena_alloc(ctx->arena, stk.len * sizeof(uint32_t));
                    if (entry[t].items == nullptr) {
                        return false;
                    }
                    memcpy(entry[t].items, stk.items, stk.len * sizeof(uint32_t));
                }
                queue[tail++] = t;
            }
        }
    }

    typedef array_t(ir_block_id_t) pred_list_t;
    pred_list_t *preds = arena_alloc_zeroed(ctx->arena, nb * sizeof *preds);
    if (preds == nullptr) {
        return false;
    }
    for (uint32_t b = 0; b < nb; b++) {
        if (!reach[b]) {
            continue;
        }
        const ir_block_t *blk = &fn->blocks.items[b];
        if (blk->term.kind == IR_TERM_BR && blk->term.target < nb) {
            if (!array_push(ctx->arena, &preds[blk->term.target], b)) {
                return false;
            }
        } else if (blk->term.kind == IR_TERM_COND_BR) {
            if (blk->term.target < nb && !array_push(ctx->arena, &preds[blk->term.target], b)) {
                return false;
            }
            if (blk->term.else_bb < nb && blk->term.else_bb != blk->term.target &&
                !array_push(ctx->arena, &preds[blk->term.else_bb], b)) {
                return false;
            }
        }
    }

    size_t dom_words = bitset_words(nb);
    uint64_t *dom = arena_alloc_zeroed(ctx->arena, nb * dom_words * sizeof(uint64_t));
    uint64_t *tmp = arena_alloc_zeroed(ctx->arena, dom_words * sizeof(uint64_t));
    if (dom == nullptr || tmp == nullptr) {
        return false;
    }
    bitset_set(&dom[0], 0);
    for (uint32_t b = 1; b < nb; b++) {
        if (!reach[b]) {
            continue;
        }
        for (size_t w = 0; w < dom_words; w++) {
            dom[b * dom_words + w] = UINT64_MAX;
        }
    }

    bool changed = true;
    while (changed) {
        changed = false;
        for (uint32_t b = 1; b < nb; b++) {
            if (!reach[b] || preds[b].len == 0) {
                continue;
            }
            memcpy(tmp, &dom[preds[b].items[0] * dom_words], dom_words * sizeof(uint64_t));
            for (size_t p = 1; p < preds[b].len; p++) {
                bitset_and(tmp, &dom[preds[b].items[p] * dom_words], dom_words);
            }
            bitset_set(tmp, b);
            uint64_t *cur = &dom[b * dom_words];
            for (size_t w = 0; w < dom_words; w++) {
                if (cur[w] != tmp[w]) {
                    cur[w] = tmp[w];
                    changed = true;
                }
            }
        }
    }

    size_t nls = ctx->scope_ids.len;
    size_t scope_words = bitset_words(nls);
    for (uint32_t u = 0; u < nb; u++) {
        if (!reach[u]) {
            continue;
        }
        const ir_block_t *blk = &fn->blocks.items[u];
        ir_block_id_t succs[2];
        uint32_t nsucc = 0;
        if (blk->term.kind == IR_TERM_BR && blk->term.target < nb) {
            succs[nsucc++] = blk->term.target;
        } else if (blk->term.kind == IR_TERM_COND_BR) {
            if (blk->term.target < nb) {
                succs[nsucc++] = blk->term.target;
            }
            if (blk->term.else_bb < nb && blk->term.else_bb != blk->term.target) {
                succs[nsucc++] = blk->term.else_bb;
            }
        }
        for (uint32_t s = 0; s < nsucc; s++) {
            ir_block_id_t h = succs[s];
            if (!bitset_test(&dom[u * dom_words], h)) {
                continue;
            }
            uint64_t *body_blocks = bitset_alloc(ctx->arena, nb);
            uint64_t *body_scopes = scope_words > 0 ? bitset_alloc(ctx->arena, nls) : nullptr;
            if (body_blocks == nullptr || (scope_words > 0 && body_scopes == nullptr)) {
                return false;
            }
            bitset_set(body_blocks, h);
            if (u != h) {
                uint32_t qh = 0;
                uint32_t qt = 0;
                bitset_set(body_blocks, u);
                queue[qt++] = u;
                while (qh < qt) {
                    ir_block_id_t x = queue[qh++];
                    for (size_t p = 0; p < preds[x].len; p++) {
                        ir_block_id_t pr = preds[x].items[p];
                        if (bitset_set(body_blocks, pr)) {
                            queue[qt++] = pr;
                        }
                    }
                }
            }
            for (uint32_t b = 0; b < nb; b++) {
                if (!bitset_test(body_blocks, b)) {
                    continue;
                }
                const ir_block_t *bb = &fn->blocks.items[b];
                for (uint32_t i = 0; i < bb->inst_count; i++) {
                    const ir_inst_t *in = &fn->insts.items[bb->first_inst + i];
                    if (in->op != IR_SCOPE_ENTER) {
                        continue;
                    }
                    uint32_t ls = find_local_scope(ctx, in->scope_id);
                    if (ls == UINT32_MAX) {
                        continue;
                    }
                    bool in_header = false;
                    for (uint32_t k = 0; k < entry[h].len; k++) {
                        if (entry[h].items[k] == ls) {
                            in_header = true;
                            break;
                        }
                    }
                    if (!in_header && body_scopes != nullptr) {
                        bitset_set(body_scopes, ls);
                    }
                }
            }
            loop_info_t li = {
                .header = h,
                .body_blocks = body_blocks,
                .body_scopes = body_scopes,
            };
            if (!array_push(ctx->arena, &ctx->loops, li)) {
                return false;
            }
        }
    }
    return true;
}

static bool promote_alloc_to_rc(uint32_t a, ir_alloc_kind_t *place_kind, uint32_t *place_ls) {
    if (place_kind[a] == IR_ALLOC_RC) {
        return false;
    }
    place_kind[a] = IR_ALLOC_RC;
    place_ls[a] = UINT32_MAX;
    return true;
}

static bool promote_alloc_to_scope(const fn_ctx_t *ctx, uint32_t a, uint32_t target_ls,
                                   ir_alloc_kind_t *place_kind, uint32_t *place_ls) {
    if (place_kind[a] == IR_ALLOC_RC) {
        return false;
    }
    if (target_ls == UINT32_MAX) {
        return promote_alloc_to_rc(a, place_kind, place_ls);
    }
    uint32_t next = lca_local_scope(ctx, place_ls[a], target_ls);
    if (next == UINT32_MAX) {
        return promote_alloc_to_rc(a, place_kind, place_ls);
    }
    if (next != place_ls[a]) {
        place_ls[a] = next;
        return true;
    }
    return false;
}

static bool promote_alloc_for_slot(const fn_ctx_t *ctx, uint32_t a, const uint32_t *create_ls,
                                   uint32_t slot_ls, ir_alloc_kind_t *place_kind,
                                   uint32_t *place_ls) {
    bool changed = promote_alloc_to_scope(ctx, a, slot_ls, place_kind, place_ls);
    if (place_kind[a] == IR_ALLOC_RC || create_ls[a] == UINT32_MAX) {
        return changed;
    }
    for (size_t li = 0; li < ctx->loops.len; li++) {
        const uint64_t *bscopes = ctx->loops.items[li].body_scopes;
        if (bscopes == nullptr) {
            continue;
        }
        bool alloc_in_loop = bitset_test(bscopes, create_ls[a]);
        bool slot_in_loop = slot_ls != UINT32_MAX && bitset_test(bscopes, slot_ls);
        if (!alloc_in_loop || slot_in_loop) {
            continue;
        }
        while (place_ls[a] != UINT32_MAX && bitset_test(bscopes, place_ls[a])) {
            place_ls[a] = ctx->scope_parent.items[place_ls[a]];
            changed = true;
        }
        if (place_ls[a] == UINT32_MAX) {
            changed |= promote_alloc_to_rc(a, place_kind, place_ls);
            break;
        }
    }
    return changed;
}

static bool infer_fn(arena_t *arena, ir_module_t *mod, ir_fn_t *fn,
                     const call_summary_t *summaries) {
    uint32_t ninst = (uint32_t)fn->insts.len;
    uint32_t *inst_alloc_idx = ninst > 0 ? arena_alloc(arena, ninst * sizeof *inst_alloc_idx)
                                         : nullptr;
    if (ninst > 0 && inst_alloc_idx == nullptr) {
        return false;
    }
    uint32_t nalloc = 0;
    for (uint32_t i = 0; i < ninst; i++) {
        if (ir_inst_allocates(&fn->insts.items[i])) {
            inst_alloc_idx[i] = nalloc++;
        } else {
            inst_alloc_idx[i] = UINT32_MAX;
        }
    }
    if (nalloc == 0) {
        return true;
    }

    uint32_t *alloc_inst = arena_alloc(arena, nalloc * sizeof *alloc_inst);
    uint32_t *create_ls = arena_alloc(arena, nalloc * sizeof *create_ls);
    ir_alloc_kind_t *place_kind = arena_alloc(arena, nalloc * sizeof *place_kind);
    uint32_t *place_ls = arena_alloc(arena, nalloc * sizeof *place_ls);
    if (alloc_inst == nullptr || create_ls == nullptr || place_kind == nullptr ||
        place_ls == nullptr) {
        return false;
    }
    for (uint32_t i = 0; i < ninst; i++) {
        if (inst_alloc_idx[i] != UINT32_MAX) {
            alloc_inst[inst_alloc_idx[i]] = i;
            create_ls[inst_alloc_idx[i]] = UINT32_MAX;
        }
    }

    fn_ctx_t ctx = {.arena = arena, .mod = mod, .fn = fn};
    if (!derive_scope_tree_and_loops(&ctx, create_ls, inst_alloc_idx)) {
        return false;
    }

    for (uint32_t a = 0; a < nalloc; a++) {
        if (create_ls[a] == UINT32_MAX) {
            place_kind[a] = IR_ALLOC_RC;
            place_ls[a] = UINT32_MAX;
        } else {
            place_kind[a] = IR_ALLOC_REGION;
            place_ls[a] = create_ls[a];
        }
    }

    size_t ns = fn->slots.len;
    uint32_t *slot_ls = ns > 0 ? arena_alloc(arena, ns * sizeof *slot_ls) : nullptr;
    if (ns > 0 && slot_ls == nullptr) {
        return false;
    }
    for (size_t s = 0; s < ns; s++) {
        slot_ls[s] = fn->slots.items[s].scope_id != UINT32_MAX
                         ? find_local_scope(&ctx, fn->slots.items[s].scope_id)
                         : UINT32_MAX;
    }

    size_t nw = bitset_words(nalloc);
    size_t nv = fn->nvalues > 0 ? fn->nvalues : 1;
    size_t nsa = ns > 0 ? ns : 1;
    uint64_t *pts_val = arena_alloc_zeroed(arena, nv * nw * sizeof(uint64_t));
    uint64_t *pts_slot = arena_alloc_zeroed(arena, nsa * nw * sizeof(uint64_t));
    uint64_t *stored_pts = arena_alloc_zeroed(arena, nalloc * nw * sizeof(uint64_t));
    bool *is_rc_val = arena_alloc_zeroed(arena, nv * sizeof(bool));
    bool *is_rc_slot = arena_alloc_zeroed(arena, nsa * sizeof(bool));
    if (pts_val == nullptr || pts_slot == nullptr || stored_pts == nullptr ||
        is_rc_val == nullptr || is_rc_slot == nullptr) {
        return false;
    }

    /* Seed every allocating instruction's result with its own allocation bit. */
    for (uint32_t a = 0; a < nalloc; a++) {
        const ir_inst_t *in = &fn->insts.items[alloc_inst[a]];
        if (in->result < fn->nvalues) {
            bitset_set(&pts_val[in->result * nw], a);
        }
    }
    /* Parameters of RC-capable types may carry external RC-owned values. */
    for (uint32_t p = 0; p < fn->nparams; p++) {
        ir_slot_id_t ps = fn->params[p];
        if (ps < ns && ir_type_is_rc_capable(mod, fn->slots.items[ps].type)) {
            is_rc_slot[ps] = true;
        }
    }

    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t b = 0; b < fn->blocks.len; b++) {
            const ir_block_t *blk = &fn->blocks.items[b];
            for (uint32_t i = 0; i < blk->inst_count; i++) {
                uint32_t idx = blk->first_inst + i;
                const ir_inst_t *in = &fn->insts.items[idx];
                if (ir_inst_allocates(in)) {
                    uint32_t a = inst_alloc_idx[idx];
                    if (in->result < fn->nvalues && place_kind[a] == IR_ALLOC_RC &&
                        !is_rc_val[in->result]) {
                        is_rc_val[in->result] = true;
                        changed = true;
                    }
                    if (in->op == IR_LIST_NEW) {
                        for (uint32_t k = 0; k < in->list_new.arg_count; k++) {
                            ir_val_t av = fn->args.items[in->list_new.arg_start + k];
                            if (av >= fn->nvalues) {
                                continue;
                            }
                            changed |= bitset_or(&stored_pts[a * nw], &pts_val[av * nw], nw);
                            /*
                             * Region lists never run a drop_fn on destroy, so any
                             * list that may hold an RC-owned element is promoted to RC.
                             */
                            if (is_rc_val[av]) {
                                changed |= promote_alloc_to_rc(a, place_kind, place_ls);
                            }
                        }
                    }
                }
                switch (in->op) {
                case IR_LOAD_SLOT:
                    if (in->result < fn->nvalues && in->slot_op.slot < ns) {
                        changed |= bitset_or(&pts_val[in->result * nw],
                                             &pts_slot[in->slot_op.slot * nw], nw);
                        if (is_rc_slot[in->slot_op.slot] && !is_rc_val[in->result]) {
                            is_rc_val[in->result] = true;
                            changed = true;
                        }
                    }
                    break;
                case IR_STORE_SLOT:
                    if (in->slot_op.slot < ns && in->slot_op.val < fn->nvalues) {
                        uint32_t s = in->slot_op.slot;
                        uint32_t v = in->slot_op.val;
                        changed |= bitset_or(&pts_slot[s * nw], &pts_val[v * nw], nw);
                        if (is_rc_val[v] && !is_rc_slot[s]) {
                            is_rc_slot[s] = true;
                            changed = true;
                        }
                        for (uint32_t a = 0; a < nalloc; a++) {
                            if (!bitset_test(&pts_val[v * nw], a)) {
                                continue;
                            }
                            if (is_rc_slot[s]) {
                                changed |= promote_alloc_to_rc(a, place_kind, place_ls);
                            } else {
                                changed |= promote_alloc_for_slot(&ctx, a, create_ls, slot_ls[s],
                                                                  place_kind, place_ls);
                            }
                        }
                    }
                    break;
                case IR_STRUCT_INIT:
                    if (in->result < fn->nvalues) {
                        uint64_t *dst = &pts_val[in->result * nw];
                        for (uint32_t k = 0; k < in->struct_init.arg_count; k++) {
                            ir_val_t av = fn->args.items[in->struct_init.arg_start + k];
                            if (av >= fn->nvalues) {
                                continue;
                            }
                            changed |= bitset_or(dst, &pts_val[av * nw], nw);
                            if (is_rc_val[av] && !is_rc_val[in->result]) {
                                is_rc_val[in->result] = true;
                                changed = true;
                            }
                        }
                        for (uint32_t a = 0; a < nalloc; a++) {
                            if (bitset_test(dst, a) && is_rc_val[in->result]) {
                                changed |= promote_alloc_to_rc(a, place_kind, place_ls);
                            }
                        }
                    }
                    break;
                case IR_FIELD_GET:
                    if (in->result < fn->nvalues && in->field_get.base < fn->nvalues) {
                        changed |= bitset_or(&pts_val[in->result * nw],
                                             &pts_val[in->field_get.base * nw], nw);
                        if (is_rc_val[in->field_get.base] && !is_rc_val[in->result]) {
                            is_rc_val[in->result] = true;
                            changed = true;
                        }
                    }
                    break;
                case IR_FIELD_SET:
                    if (in->field_set.slot < ns && in->field_set.val < fn->nvalues) {
                        uint32_t s = in->field_set.slot;
                        uint32_t v = in->field_set.val;
                        changed |= bitset_or(&pts_slot[s * nw], &pts_val[v * nw], nw);
                        if (is_rc_val[v] && !is_rc_slot[s]) {
                            is_rc_slot[s] = true;
                            changed = true;
                        }
                        bool container_rc = is_rc_slot[s];
                        uint32_t container_ls = slot_ls[s];
                        for (uint32_t c = 0; c < nalloc; c++) {
                            if (!bitset_test(&pts_slot[s * nw], c)) {
                                continue;
                            }
                            if (place_kind[c] == IR_ALLOC_RC) {
                                container_rc = true;
                                break;
                            }
                            container_ls = container_ls == UINT32_MAX
                                               ? place_ls[c]
                                               : lca_local_scope(&ctx, container_ls, place_ls[c]);
                        }
                        for (uint32_t a = 0; a < nalloc; a++) {
                            if (!bitset_test(&pts_slot[s * nw], a)) {
                                continue;
                            }
                            if (container_rc) {
                                changed |= promote_alloc_to_rc(a, place_kind, place_ls);
                            } else {
                                changed |= promote_alloc_for_slot(&ctx, a, create_ls, container_ls,
                                                                  place_kind, place_ls);
                            }
                        }
                    }
                    break;
                case IR_LIST_GET:
                    if (in->result < fn->nvalues && in->binop.lhs < fn->nvalues) {
                        uint32_t lv = in->binop.lhs;
                        for (uint32_t c = 0; c < nalloc; c++) {
                            if (bitset_test(&pts_val[lv * nw], c)) {
                                changed |= bitset_or(&pts_val[in->result * nw],
                                                     &stored_pts[c * nw], nw);
                            }
                        }
                        if (is_rc_val[lv] && ir_type_is_rc_capable(mod, in->type) &&
                            !is_rc_val[in->result]) {
                            is_rc_val[in->result] = true;
                            changed = true;
                        }
                    }
                    break;
                case IR_LIST_SET:
                case IR_LIST_PUSH: {
                    ir_val_t lv = in->op == IR_LIST_SET ? in->list_set.list : in->binop.lhs;
                    ir_val_t vv = in->op == IR_LIST_SET ? in->list_set.val : in->binop.rhs;
                    if (lv < fn->nvalues && vv < fn->nvalues) {
                        /* Storing a local allocation into an external container
                         * (parameter or call result) escapes the callee's frame. */
                        if (is_rc_val[lv]) {
                            for (uint32_t a = 0; a < nalloc; a++) {
                                if (bitset_test(&pts_val[vv * nw], a)) {
                                    changed |= promote_alloc_to_rc(a, place_kind, place_ls);
                                }
                            }
                        }
                        for (uint32_t c = 0; c < nalloc; c++) {
                            if (!bitset_test(&pts_val[lv * nw], c)) {
                                continue;
                            }
                            changed |= bitset_or(&stored_pts[c * nw], &pts_val[vv * nw], nw);
                            if (is_rc_val[vv]) {
                                changed |= promote_alloc_to_rc(c, place_kind, place_ls);
                            }
                            for (uint32_t a = 0; a < nalloc; a++) {
                                if (!bitset_test(&pts_val[vv * nw], a)) {
                                    continue;
                                }
                                if (is_rc_val[lv] || place_kind[c] == IR_ALLOC_RC) {
                                    changed |= promote_alloc_to_rc(a, place_kind, place_ls);
                                } else {
                                    changed |= promote_alloc_to_scope(&ctx, a, place_ls[c],
                                                                      place_kind, place_ls);
                                }
                            }
                        }
                    }
                    break;
                }
                case IR_PTR_STORE:
                    if (in->binop.lhs < fn->nvalues && in->binop.rhs < fn->nvalues) {
                        uint32_t pv = in->binop.lhs;
                        uint32_t vv = in->binop.rhs;
                        for (uint32_t c = 0; c < nalloc; c++) {
                            if (!bitset_test(&pts_val[pv * nw], c)) {
                                continue;
                            }
                            changed |= bitset_or(&stored_pts[c * nw], &pts_val[vv * nw], nw);
                            for (uint32_t a = 0; a < nalloc; a++) {
                                if (!bitset_test(&pts_val[vv * nw], a)) {
                                    continue;
                                }
                                if (is_rc_val[pv] || place_kind[c] == IR_ALLOC_RC) {
                                    changed |= promote_alloc_to_rc(a, place_kind, place_ls);
                                } else {
                                    changed |= promote_alloc_to_scope(&ctx, a, place_ls[c],
                                                                      place_kind, place_ls);
                                }
                            }
                        }
                    }
                    break;
                case IR_PTR_LOAD:
                    if (in->result < fn->nvalues && in->unop.operand < fn->nvalues) {
                        uint32_t pv = in->unop.operand;
                        for (uint32_t c = 0; c < nalloc; c++) {
                            if (bitset_test(&pts_val[pv * nw], c)) {
                                changed |= bitset_or(&pts_val[in->result * nw],
                                                     &stored_pts[c * nw], nw);
                            }
                        }
                    }
                    break;
                case IR_CALL: {
                    instance_id_t g = in->call.target;
                    if (g < mod->fns.len) {
                        for (uint32_t k = 0; k < in->call.arg_count; k++) {
                            ir_val_t av = fn->args.items[in->call.arg_start + k];
                            if (av >= fn->nvalues) {
                                continue;
                            }
                            bool esc = k >= mod->fns.items[g].nparams ||
                                       summaries->param_escapes[g][k];
                            if (!esc) {
                                continue;
                            }
                            for (uint32_t a = 0; a < nalloc; a++) {
                                if (bitset_test(&pts_val[av * nw], a)) {
                                    changed |= promote_alloc_to_rc(a, place_kind, place_ls);
                                }
                            }
                        }
                    }
                    if (in->result < fn->nvalues && ir_type_is_rc_capable(mod, in->type) &&
                        !is_rc_val[in->result]) {
                        is_rc_val[in->result] = true;
                        changed = true;
                    }
                    break;
                }
                default:
                    break;
                }
            }
            if (blk->term.kind == IR_TERM_RET && blk->term.ret_val != IR_VAL_NONE &&
                blk->term.ret_val < fn->nvalues) {
                uint32_t rv = blk->term.ret_val;
                for (uint32_t a = 0; a < nalloc; a++) {
                    if (bitset_test(&pts_val[rv * nw], a)) {
                        changed |= promote_alloc_to_rc(a, place_kind, place_ls);
                    }
                }
            }
        }

        /* Propagate container promotions into allocations stored inside containers. */
        for (uint32_t c = 0; c < nalloc; c++) {
            for (uint32_t a = 0; a < nalloc; a++) {
                if (!bitset_test(&stored_pts[c * nw], a)) {
                    continue;
                }
                if (place_kind[c] == IR_ALLOC_RC) {
                    changed |= promote_alloc_to_rc(a, place_kind, place_ls);
                } else {
                    changed |= promote_alloc_to_scope(&ctx, a, place_ls[c],
                                                      place_kind, place_ls);
                }
            }
        }
    }

    size_t nls = ctx.scope_ids.len;
    bool *needs_region = nls > 0 ? arena_alloc_zeroed(arena, nls * sizeof *needs_region) : nullptr;
    if (nls > 0 && needs_region == nullptr) {
        return false;
    }
    bool any_region = false;
    for (uint32_t a = 0; a < nalloc; a++) {
        ir_inst_t *in = &fn->insts.items[alloc_inst[a]];
        if (place_kind[a] == IR_ALLOC_REGION && place_ls[a] < nls) {
            ir_inst_set_alloc(in, IR_ALLOC_REGION, ctx.scope_ids.items[place_ls[a]]);
            needs_region[place_ls[a]] = true;
            any_region = true;
        } else {
            ir_inst_set_alloc(in, IR_ALLOC_RC, UINT32_MAX);
        }
    }

    for (size_t s = 0; s < ns; s++) {
        ir_slot_t *sl = &fn->slots.items[s];
        bool any = false;
        bool rc = false;
        uint32_t joined_ls = UINT32_MAX;
        for (uint32_t a = 0; a < nalloc; a++) {
            if (!bitset_test(&pts_slot[s * nw], a)) {
                continue;
            }
            any = true;
            if (place_kind[a] == IR_ALLOC_RC) {
                rc = true;
                break;
            }
            joined_ls = joined_ls == UINT32_MAX ? place_ls[a]
                                                : lca_local_scope(&ctx, joined_ls, place_ls[a]);
        }
        if (!any) {
            sl->alloc_kind = IR_ALLOC_NONE;
            sl->alloc_scope = UINT32_MAX;
        } else if (rc || joined_ls == UINT32_MAX) {
            sl->alloc_kind = IR_ALLOC_RC;
            sl->alloc_scope = UINT32_MAX;
        } else {
            sl->alloc_kind = IR_ALLOC_REGION;
            sl->alloc_scope = ctx.scope_ids.items[joined_ls];
        }
    }

    if (!any_region) {
        return true;
    }

    ir_inst_array_t rebuilt = {0};
    if (!array_reserve(arena, &rebuilt, fn->insts.len + 2 * nls)) {
        return false;
    }
    for (size_t b = 0; b < fn->blocks.len; b++) {
        ir_block_t *blk = &fn->blocks.items[b];
        uint32_t new_first = (uint32_t)rebuilt.len;
        for (uint32_t i = 0; i < blk->inst_count; i++) {
            ir_inst_t in = fn->insts.items[blk->first_inst + i];
            if (in.op == IR_SCOPE_EXIT) {
                uint32_t ls = find_local_scope(&ctx, in.scope_id);
                if (ls != UINT32_MAX && needs_region[ls]) {
                    ir_inst_t rex = {
                        .op = IR_REGION_EXIT,
                        .tok_op = TOK_EOF,
                        .result = IR_VAL_NONE,
                        .type = TYPE_UNIT,
                        .aux_type = TYPE_NONE,
                        .scope_id = in.scope_id,
                    };
                    if (!array_push(arena, &rebuilt, rex)) {
                        return false;
                    }
                }
            }
            if (!array_push(arena, &rebuilt, in)) {
                return false;
            }
            if (in.op == IR_SCOPE_ENTER) {
                uint32_t ls = find_local_scope(&ctx, in.scope_id);
                if (ls != UINT32_MAX && needs_region[ls]) {
                    ir_inst_t ren = {
                        .op = IR_REGION_ENTER,
                        .tok_op = TOK_EOF,
                        .result = IR_VAL_NONE,
                        .type = TYPE_UNIT,
                        .aux_type = TYPE_NONE,
                        .scope_id = in.scope_id,
                    };
                    if (!array_push(arena, &rebuilt, ren)) {
                        return false;
                    }
                }
            }
        }
        blk->first_inst = new_first;
        blk->inst_count = (uint32_t)(rebuilt.len - new_first);
    }
    fn->insts = rebuilt;
    return true;
}

bool ir_infer_regions_ex(ir_module_t *mod, bool allow_inline) {
    if (mod == nullptr || !mod->ok || mod->oom || mod->arena == nullptr) {
        if (mod != nullptr && !mod->oom && mod->error == nullptr) {
            mod->error = "cannot run region inference on invalid IR module";
        }
        return false;
    }
    if (mod->fns.len == 0) {
        return true;
    }
    call_summary_t summaries = {0};
    if (!compute_call_summaries(mod->arena, mod, &summaries)) {
        mod->oom = true;
        return false;
    }
    for (size_t f = 0; f < mod->fns.len; f++) {
        if (!infer_fn(mod->arena, mod, &mod->fns.items[f], &summaries)) {
            mod->oom = true;
            return false;
        }
    }
    bool **param_borrowed = nullptr;
    if (!ir_compute_borrowed_params(mod->arena, mod, &param_borrowed)) {
        mod->oom = true;
        return false;
    }
    if (!ir_insert_rc(mod->arena, mod, (const bool *const *)param_borrowed)) {
        return false;
    }
    if (!ir_presize_lists(mod)) {
        return false;
    }
    if (allow_inline && !ir_inline_leaves(mod)) {
        return false;
    }
    if (!ir_elim_bounds_checks(mod)) {
        return false;
    }
    return true;
}

bool ir_infer_regions(ir_module_t *mod) {
    return ir_infer_regions_ex(mod, true);
}
