/*
 * ir/hash/scc.c - Tarjan SCC decomposition over the call graph in reverse
 * topological order (callees before callers).
 */

#include "ir/hash/internal.h"

#include <stdint.h>

void hash_tarjan_visit(hash_tarjan_t *t, uint32_t f) {
    t->index[f] = t->index_counter;
    t->lowlink[f] = t->index_counter;
    t->index_counter++;
    t->stack[t->stack_len++] = f;
    t->on_stack[f] = true;

    size_t nfns = t->mod->fns.len;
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
        if (g >= nfns) {
            continue;
        }
        if (t->index[g] == UINT32_MAX) {
            hash_tarjan_visit(t, g);
            if (t->lowlink[g] < t->lowlink[f]) {
                t->lowlink[f] = t->lowlink[g];
            }
        } else if (t->on_stack[g] && t->index[g] < t->lowlink[f]) {
            t->lowlink[f] = t->index[g];
        }
    }

    if (t->lowlink[f] == t->index[f]) {
        uint32_t sid = t->scc_count++;
        uint32_t start = t->member_len;
        for (;;) {
            uint32_t w = t->stack[--t->stack_len];
            t->on_stack[w] = false;
            t->fn_scc[w] = sid;
            t->scc_members[t->member_len++] = w;
            if (w == f) {
                break;
            }
        }
        t->sccs[sid] = (scc_group_t){.start = start, .count = t->member_len - start};
    }
}

typedef struct scc_sort_item_t {
    uint32_t fn_idx;
    uint32_t prev_rank;
    uint8_t digest[XO_BLAKE3_OUT_LEN];
} scc_sort_item_t;


bool hash_compute_sccs(arena_t *arena, const ir_module_t *mod,
                       hash_tarjan_t *tj, uint32_t **fn_local_out) {
    size_t nfns = mod->fns.len;
    *tj = (hash_tarjan_t){
        .mod = mod,
        .index = arena_alloc(arena, nfns * sizeof(uint32_t)),
        .lowlink = arena_alloc_zeroed(arena, nfns * sizeof(uint32_t)),
        .on_stack = arena_alloc_zeroed(arena, nfns * sizeof(bool)),
        .stack = arena_alloc(arena, nfns * sizeof(uint32_t)),
        .fn_scc = arena_alloc_zeroed(arena, nfns * sizeof(uint32_t)),
        .scc_members = arena_alloc(arena, nfns * sizeof(uint32_t)),
        .sccs = arena_alloc(arena, nfns * sizeof(scc_group_t)),
    };
    uint32_t *fn_local = arena_alloc_zeroed(arena, nfns * sizeof(uint32_t));
    if (tj->index == nullptr || tj->lowlink == nullptr || tj->on_stack == nullptr ||
        tj->stack == nullptr || tj->fn_scc == nullptr || tj->scc_members == nullptr ||
        tj->sccs == nullptr || fn_local == nullptr) {
        return false;
    }
    for (size_t f = 0; f < nfns; f++) {
        tj->index[f] = UINT32_MAX;
    }
    for (size_t f = 0; f < nfns; f++) {
        if (tj->index[f] == UINT32_MAX) {
            hash_tarjan_visit(tj, (uint32_t)f);
        }
    }
    *fn_local_out = fn_local;
    return true;
}
