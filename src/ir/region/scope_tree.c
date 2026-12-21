/*
 * ir/region/scope_tree.c - Per-function scope tree, natural loop detection,
 * and allocation promotion helpers for region inference.
 */

#include "ir/region/internal.h"

#include <stdint.h>
#include <string.h>

uint32_t region_find_local_scope(const fn_ctx_t *ctx, uint32_t scope_id) {
    for (size_t i = 0; i < ctx->scope_ids.len; i++) {
        if (ctx->scope_ids.items[i] == scope_id) {
            return (uint32_t)i;
        }
    }
    return UINT32_MAX;
}

uint32_t region_intern_local_scope(fn_ctx_t *ctx, uint32_t scope_id) {
    uint32_t found = region_find_local_scope(ctx, scope_id);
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

uint32_t region_lca_local_scope(const fn_ctx_t *ctx, uint32_t a, uint32_t b) {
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

bool region_derive_scope_tree_and_loops(fn_ctx_t *ctx, uint32_t *alloc_create_ls,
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
                uint32_t ls = region_intern_local_scope(ctx, in->scope_id);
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
                    uint32_t ls = region_find_local_scope(ctx, in->scope_id);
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

bool region_promote_alloc_to_rc(uint32_t a, ir_alloc_kind_t *place_kind, uint32_t *place_ls) {
    if (place_kind[a] == IR_ALLOC_RC) {
        return false;
    }
    place_kind[a] = IR_ALLOC_RC;
    place_ls[a] = UINT32_MAX;
    return true;
}

bool region_promote_alloc_to_scope(const fn_ctx_t *ctx, uint32_t a, uint32_t target_ls,
                                   ir_alloc_kind_t *place_kind, uint32_t *place_ls) {
    if (place_kind[a] == IR_ALLOC_RC) {
        return false;
    }
    if (target_ls == UINT32_MAX) {
        return region_promote_alloc_to_rc(a, place_kind, place_ls);
    }
    uint32_t next = region_lca_local_scope(ctx, place_ls[a], target_ls);
    if (next == UINT32_MAX) {
        return region_promote_alloc_to_rc(a, place_kind, place_ls);
    }
    if (next != place_ls[a]) {
        place_ls[a] = next;
        return true;
    }
    return false;
}

bool region_promote_alloc_for_slot(const fn_ctx_t *ctx, uint32_t a, const uint32_t *create_ls,
                                   uint32_t slot_ls, ir_alloc_kind_t *place_kind,
                                   uint32_t *place_ls) {
    bool changed = region_promote_alloc_to_scope(ctx, a, slot_ls, place_kind, place_ls);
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
            changed |= region_promote_alloc_to_rc(a, place_kind, place_ls);
            break;
        }
    }
    return changed;
}

