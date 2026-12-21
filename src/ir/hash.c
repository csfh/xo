/*
 * ir/hash.c - Per-function canonical BLAKE3 content hashing for xo IR.
 *
 * Hash input layout
 * -----------------
 * 1. Salt (`hash_salt`):
 *      u32(XO_IR_CACHE_SCHEMA), u32(XO_FN_OBJ_VERSION),
 *      bytes(xo_version), bytes(llvm_version), bytes(target_triple),
 *      bytes(cpu), bytes(features), bytes(opt_pipeline),
 *      u32(ptr_bits), u8(endianness)
 *    (All `bytes(...)` calls are length-prefixed by `xo_blake3_bytes`.)
 *
 * 2. Function body stream (`hash_fn_stream`):
 *      - signature: u32(nparams), [u32(canon_slot), type] * nparams, return_type
 *        (function name is never hashed);
 *      - blocks in deterministic DFS preorder from entry block 0 (visiting
 *        `target`, then `else_bb`), followed by any unvisited unreachable
 *        blocks in ascending index order;
 *      - for each block: u32(canon_bb), u32(inst_count), instructions, term;
 *      - each instruction: u8(op), u8(tok_op), u8(flags), u32(canon_result),
 *        type, aux_type, plus opcode-specific payload:
 *          * IR_CONST_FLOAT: raw uint64_t bit pattern (preserves NaN/-0.0)
 *          * IR_CONST_STR / IR_STR_BUILD literals: raw string bytes
 *          * IR_FIELD_GET: base value id, shape structure, field_index
 *          * IR_STRUCT_INIT: shape structure, arg value ids
 *          * IR_ALLOC / IR_LIST_NEW / IR_STR_BUILD: alloc kind + canon scope
 *          * IR_CALL: call-edge tag + payload (never raw fn_id):
 *              - pending prelim round:  'P'
 *              - refinement round:      'R' + u32(prev_rank[callee])
 *              - finalized intra-SCC:   'L' + u32(local_idx[callee])
 *              - finalized external:    'E' + 32-byte fn_hash[callee]
 *          * IR_CONST_FN: carries no target function id today (emits null);
 *            if closures/fn-refs ever add a target id, wire it into both the
 *            call-graph collector and this switch.
 *      - canonicalized slot metadata emitted in canonical slot id order
 *        (0..slots.next-1): canon_id, type, canon owning scope, alloc_kind,
 *        canon alloc_scope (when region).
 *
 * 3. SCC finalization (Tarjan reverse topological order):
 *      - Single-member SCCs trivially get local_idx = 0.
 *      - Multi-member SCCs (mutual recursion):
 *          a. Preliminary digest per member with intra-SCC calls tagged 'P'.
 *          b. Sort members by digest (`memcmp`); tied digests share a rank.
 *          c. Bounded refinement (up to min(k, 16) rounds, stopping early when
 *             all ranks are unique or no group splits): hash prev_rank[self]
 *             plus body with intra-SCC calls tagged 'R' + prev_rank[callee],
 *             re-sort by (prev_rank[self], digest), and reassign ranks.
 *          d. Assign final local_idx = 0..k-1 in sorted order.
 *      - Collect SCC-wide external callee hashes (deduplicated, sorted by
 *        `memcmp`).
 *      - Member signature:
 *          sig[i] = BLAKE3("XO_MEM_V1", salt, u32(k), u32(i), body_stream)
 *      - Shared SCC digest (ensures editing ANY member or ANY external callee
 *        called by ANY member invalidates the entire SCC so no member retains
 *        a stale `xo.h.<old>` call target):
 *          scc_hash = BLAKE3("XO_SCC_V1", salt, u32(k), u32(n_ext),
 *                            ext_hashes[0..n_ext-1], sig[0..k-1])
 *      - Final member digest:
 *          out[m] = BLAKE3("XO_FN_V1", scc_hash, u32(local_idx[m]))
 *
 * Per-function ABI facts check
 * ----------------------------
 * Borrowed-parameter flags, region/RC promotions, IR leaf inlining, and
 * bounds-check elimination (`IR_F_UNCHECKED`) are all materialized directly
 * into each function's IR before `ir_verify()`. `llvmgen` inspects no other
 * module-level ABI tables (no indirect/sret flags; `fn->id == 0` `main.exit`
 * is omitted in per-function emission).
 */

#include "ir/hash.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static constexpr uint32_t MAX_SCC_REFINE_ROUNDS = 16;

typedef struct canon_map_t {
    uint32_t *map;
    size_t cap;
    uint32_t next;
} canon_map_t;

static bool canon_init(arena_t *arena, canon_map_t *c, size_t cap) {
    c->cap = cap;
    c->next = 0;
    if (cap == 0) {
        c->map = nullptr;
        return true;
    }
    c->map = arena_alloc(arena, cap * sizeof(uint32_t));
    if (c->map == nullptr) {
        return false;
    }
    for (size_t i = 0; i < cap; i++) {
        c->map[i] = UINT32_MAX;
    }
    return true;
}

static uint32_t canon_id(canon_map_t *c, uint32_t raw) {
    if (raw == UINT32_MAX || (size_t)raw >= c->cap) {
        return UINT32_MAX;
    }
    if (c->map[raw] == UINT32_MAX) {
        c->map[raw] = c->next++;
    }
    return c->map[raw];
}

static void hash_cstr(xo_blake3_t *h, const char *s) {
    xo_blake3_bytes(h, s != nullptr ? s : "", s != nullptr ? strlen(s) : 0);
}

static void hash_salt(xo_blake3_t *h, const ir_hash_salt_t *salt) {
    xo_blake3_u32(h, XO_IR_CACHE_SCHEMA);
    xo_blake3_u32(h, XO_FN_OBJ_VERSION);
    hash_cstr(h, salt->xo_version);
    hash_cstr(h, salt->llvm_version);
    hash_cstr(h, salt->target_triple);
    hash_cstr(h, salt->cpu);
    hash_cstr(h, salt->features);
    hash_cstr(h, salt->opt_pipeline);
    xo_blake3_u32(h, salt->ptr_bits);
    xo_blake3_u8(h, salt->endianness);
}

static void hash_type(xo_blake3_t *h, const ir_module_t *mod, type_id_t tid, uint32_t depth);

static void hash_shape(xo_blake3_t *h, const ir_module_t *mod, shape_id_t sid, uint32_t depth) {
    xo_blake3_u8(h, 'S');
    if (mod->shapes != nullptr && sid < mod->shapes->len) {
        const shape_info_t *sh = &mod->shapes->items[sid];
        /* Shape and field names affect print() / interpolation formatting output. */
        xo_blake3_bytes(h, sh->name.ptr, sh->name.len);
        xo_blake3_u32(h, sh->nfields);
        for (uint32_t f = 0; f < sh->nfields; f++) {
            const shape_member_t *mem = &sh->members.items[f];
            xo_blake3_bytes(h, mem->name.ptr, mem->name.len);
            hash_type(h, mod, ir_field_type(mod, sid, f), depth + 1);
        }
    } else {
        xo_blake3_u32(h, sid);
    }
}

static void hash_type(xo_blake3_t *h, const ir_module_t *mod, type_id_t tid, uint32_t depth) {
    if (depth > 64) {
        xo_blake3_u8(h, 0xFE);
        return;
    }
    if (type_is_list(mod->types, tid)) {
        xo_blake3_u8(h, 'L');
        hash_type(h, mod, type_list_elem(mod->types, tid), depth + 1);
        return;
    }
    if (type_is_shape(mod->types, tid)) {
        hash_shape(h, mod, type_shape_id(mod->types, tid), depth);
        return;
    }
    const type_t *t = type_get(mod->types, tid);
    if (t != nullptr && t->kind == TYPE_KIND_FN) {
        xo_blake3_u8(h, 'F');
        xo_blake3_u32(h, 0); /* fn placeholder has opaque ptr ABI */
        return;
    }
    xo_blake3_u8(h, 'P');
    xo_blake3_u32(h, tid);
}

static void hash_str_id(xo_blake3_t *h, const ir_module_t *mod, uint32_t sid) {
    if (sid < mod->strings.len) {
        ir_str_t s = mod->strings.items[sid];
        xo_blake3_bytes(h, s.ptr, s.len);
    } else {
        xo_blake3_u64(h, UINT64_MAX);
    }
}

typedef enum : uint8_t {
    CALL_ENC_PENDING, /* prelim SCC round: intra-SCC target omitted */
    CALL_ENC_RANK,    /* refinement round: intra-SCC target encoded by prev rank */
    CALL_ENC_FINAL,   /* final signature: intra-SCC target encoded by local_idx */
    CALL_ENC_SLOT,    /* hot-swap mode: callee encoded by stable dispatch slot id */
} call_enc_mode_t;

typedef struct call_enc_ctx_t {
    call_enc_mode_t mode;
    uint32_t scc_id;
    const uint32_t *fn_scc;
    const uint32_t *fn_local_or_rank;
    const uint32_t *fn_slots;
    uint8_t (*fn_hashes)[XO_BLAKE3_OUT_LEN];
    size_t nfns;
} call_enc_ctx_t;

static void hash_call_target(xo_blake3_t *h, const call_enc_ctx_t *cc, uint32_t tgt) {
    if (tgt >= cc->nfns) {
        xo_blake3_u8(h, 'U');
        xo_blake3_u32(h, tgt);
        return;
    }
    if (cc->mode == CALL_ENC_SLOT) {
        xo_blake3_u8(h, 'S');
        xo_blake3_u32(h, cc->fn_slots[tgt]);
        return;
    }
    if (cc->fn_scc[tgt] != cc->scc_id) {
        xo_blake3_u8(h, 'E');
        xo_blake3_update(h, cc->fn_hashes[tgt], XO_BLAKE3_OUT_LEN);
        return;
    }
    switch (cc->mode) {
    case CALL_ENC_PENDING:
        xo_blake3_u8(h, 'P');
        break;
    case CALL_ENC_RANK:
        xo_blake3_u8(h, 'R');
        xo_blake3_u32(h, cc->fn_local_or_rank[tgt]);
        break;
    case CALL_ENC_FINAL:
        xo_blake3_u8(h, 'L');
        xo_blake3_u32(h, cc->fn_local_or_rank[tgt]);
        break;
    case CALL_ENC_SLOT:
        xo_blake3_u8(h, 'S');
        xo_blake3_u32(h, cc->fn_slots[tgt]);
        break;
    }
}

/*
 * Computes a deterministic DFS preorder over `fn->blocks` starting at entry
 * block 0 (visiting `target`, then `else_bb`). Any unvisited unreachable blocks
 * are appended in ascending index order.
 */
static bool build_block_order(arena_t *arena, const ir_fn_t *fn,
                              uint32_t **out_order, size_t *out_len) {
    size_t nb = fn->blocks.len;
    *out_len = nb;
    if (nb == 0) {
        *out_order = nullptr;
        return true;
    }
    uint32_t *order = arena_alloc(arena, nb * sizeof(uint32_t));
    uint32_t *stack = arena_alloc(arena, nb * sizeof(uint32_t));
    bool *seen = arena_alloc_zeroed(arena, nb * sizeof(bool));
    if (order == nullptr || stack == nullptr || seen == nullptr) {
        return false;
    }

    size_t olen = 0;
    size_t sp = 0;
    seen[0] = true;
    stack[sp++] = 0;
    while (sp > 0) {
        uint32_t b = stack[--sp];
        order[olen++] = b;
        const ir_term_t *term = &fn->blocks.items[b].term;
        if (term->kind == IR_TERM_COND_BR) {
            /* Push else_bb first so target is popped/visited first. */
            if (term->else_bb < nb && !seen[term->else_bb]) {
                seen[term->else_bb] = true;
                stack[sp++] = term->else_bb;
            }
            if (term->target < nb && !seen[term->target]) {
                seen[term->target] = true;
                stack[sp++] = term->target;
            }
        } else if (term->kind == IR_TERM_BR) {
            if (term->target < nb && !seen[term->target]) {
                seen[term->target] = true;
                stack[sp++] = term->target;
            }
        }
    }
    for (size_t b = 0; b < nb; b++) {
        if (!seen[b]) {
            order[olen++] = (uint32_t)b;
        }
    }
    *out_order = order;
    return true;
}

static void hash_fn_stream(arena_t *arena, xo_blake3_t *h, const ir_module_t *mod,
                           const ir_fn_t *fn, const call_enc_ctx_t *cc, bool *ok) {
    /* Discover max scope id present in this function for remapping. */
    uint32_t max_scope = 0;
    for (size_t s = 0; s < fn->slots.len; s++) {
        if (fn->slots.items[s].scope_id != UINT32_MAX && fn->slots.items[s].scope_id > max_scope) {
            max_scope = fn->slots.items[s].scope_id;
        }
    }
    for (size_t i = 0; i < fn->insts.len; i++) {
        const ir_inst_t *in = &fn->insts.items[i];
        if ((in->op == IR_SCOPE_ENTER || in->op == IR_SCOPE_EXIT ||
             in->op == IR_REGION_ENTER || in->op == IR_REGION_EXIT) &&
            in->scope_id != UINT32_MAX && in->scope_id > max_scope) {
            max_scope = in->scope_id;
        }
    }

    canon_map_t slots = {0}, vals = {0}, blocks = {0}, scopes = {0};
    uint32_t *block_order = nullptr;
    size_t nblocks = 0;
    if (!canon_init(arena, &slots, fn->slots.len) ||
        !canon_init(arena, &vals, fn->nvalues) ||
        !canon_init(arena, &blocks, fn->blocks.len) ||
        !canon_init(arena, &scopes, (size_t)max_scope + 1) ||
        !build_block_order(arena, fn, &block_order, &nblocks)) {
        *ok = false;
        return;
    }

    /* Signature (intentionally omits function name). */
    xo_blake3_u32(h, fn->nparams);
    for (uint32_t p = 0; p < fn->nparams; p++) {
        ir_slot_id_t ps = fn->params[p];
        xo_blake3_u32(h, canon_id(&slots, ps));
        hash_type(h, mod, ps < fn->slots.len ? fn->slots.items[ps].type : TYPE_NONE, 0);
    }
    hash_type(h, mod, fn->return_type, 0);

    /* Assign canonical block ids in deterministic DFS preorder from entry block 0. */
    for (size_t bi = 0; bi < nblocks; bi++) {
        (void)canon_id(&blocks, block_order[bi]);
    }

    xo_blake3_u32(h, (uint32_t)nblocks);
    for (size_t bi = 0; bi < nblocks; bi++) {
        uint32_t raw_b = block_order[bi];
        const ir_block_t *blk = &fn->blocks.items[raw_b];
        xo_blake3_u32(h, canon_id(&blocks, raw_b));
        xo_blake3_u32(h, blk->inst_count);

        for (uint32_t i = 0; i < blk->inst_count; i++) {
            const ir_inst_t *in = &fn->insts.items[blk->first_inst + i];
            xo_blake3_u8(h, (uint8_t)in->op);
            xo_blake3_u8(h, (uint8_t)in->tok_op);
            xo_blake3_u8(h, in->flags);
            xo_blake3_u32(h, in->result == IR_VAL_NONE ? UINT32_MAX : canon_id(&vals, in->result));
            hash_type(h, mod, in->type, 0);
            hash_type(h, mod, in->aux_type, 0);

            switch (in->op) {
            case IR_CONST_INT:
                xo_blake3_u64(h, in->ival);
                break;
            case IR_CONST_FLOAT: {
                uint64_t fbits = 0;
                memcpy(&fbits, &in->fval, sizeof fbits);
                xo_blake3_u64(h, fbits);
                break;
            }
            case IR_CONST_BOOL:
                xo_blake3_u8(h, in->bval ? 1u : 0u);
                break;
            case IR_CONST_STR:
                hash_str_id(h, mod, in->str_id);
                break;
            case IR_CONST_UNIT:
            case IR_CONST_FN:
                /* IR_CONST_FN has no target function id today (emits null). */
                break;
            case IR_SCOPE_ENTER:
            case IR_SCOPE_EXIT:
            case IR_REGION_ENTER:
            case IR_REGION_EXIT:
                xo_blake3_u32(h, canon_id(&scopes, in->scope_id));
                break;
            case IR_ALLOC:
                xo_blake3_u8(h, (uint8_t)in->alloc.kind);
                xo_blake3_u32(h, in->alloc.kind == IR_ALLOC_REGION
                                     ? canon_id(&scopes, in->alloc.scope_id)
                                     : UINT32_MAX);
                break;
            case IR_LIST_NEW:
                xo_blake3_u8(h, (uint8_t)in->list_new.kind);
                xo_blake3_u32(h, in->list_new.kind == IR_ALLOC_REGION
                                     ? canon_id(&scopes, in->list_new.scope_id)
                                     : UINT32_MAX);
                xo_blake3_u32(h, in->list_new.arg_count);
                for (uint32_t k = 0; k < in->list_new.arg_count; k++) {
                    xo_blake3_u32(h, canon_id(&vals, fn->args.items[in->list_new.arg_start + k]));
                }
                break;
            case IR_LIST_LEN:
            case IR_PTR_LOAD:
            case IR_RETAIN:
            case IR_RELEASE:
            case IR_UNOP:
            case IR_CAST:
            case IR_PRINT:
            case IR_SLEEP_MS:
                xo_blake3_u32(h, canon_id(&vals, in->unop.operand));
                break;
            case IR_NOW_MS:
                break;
            case IR_LIST_GET:
            case IR_LIST_PUSH:
            case IR_LIST_RESERVE:
            case IR_PTR_STORE:
            case IR_BINOP:
                xo_blake3_u32(h, canon_id(&vals, in->binop.lhs));
                xo_blake3_u32(h, canon_id(&vals, in->binop.rhs));
                break;
            case IR_LIST_SET:
                xo_blake3_u32(h, canon_id(&vals, in->list_set.list));
                xo_blake3_u32(h, canon_id(&vals, in->list_set.index));
                xo_blake3_u32(h, canon_id(&vals, in->list_set.val));
                hash_type(h, mod, in->list_set.index_type, 0);
                break;
            case IR_STR_BUILD:
                xo_blake3_u8(h, (uint8_t)in->str_build.kind);
                xo_blake3_u32(h, in->str_build.kind == IR_ALLOC_REGION
                                     ? canon_id(&scopes, in->str_build.scope_id)
                                     : UINT32_MAX);
                xo_blake3_u32(h, in->str_build.part_count);
                for (uint32_t k = 0; k < in->str_build.part_count; k++) {
                    ir_str_part_t part = fn->str_parts.items[in->str_build.part_start + k];
                    xo_blake3_u8(h, part.is_hole ? 1u : 0u);
                    if (part.is_hole) {
                        xo_blake3_u32(h, canon_id(&vals, part.val));
                        hash_type(h, mod, part.type, 0);
                    } else {
                        hash_str_id(h, mod, part.str_id);
                    }
                }
                break;
            case IR_LOAD_SLOT:
            case IR_RELEASE_SLOT:
                xo_blake3_u32(h, canon_id(&slots, in->slot_op.slot));
                break;
            case IR_STORE_SLOT:
                xo_blake3_u32(h, canon_id(&slots, in->slot_op.slot));
                xo_blake3_u32(h, canon_id(&vals, in->slot_op.val));
                break;
            case IR_STRUCT_INIT:
                hash_shape(h, mod, in->struct_init.shape, 0);
                xo_blake3_u32(h, in->struct_init.arg_count);
                for (uint32_t k = 0; k < in->struct_init.arg_count; k++) {
                    xo_blake3_u32(h, canon_id(&vals, fn->args.items[in->struct_init.arg_start + k]));
                }
                break;
            case IR_FIELD_GET:
                xo_blake3_u32(h, canon_id(&vals, in->field_get.base));
                hash_shape(h, mod, in->field_get.shape, 0);
                xo_blake3_u32(h, in->field_get.field_index);
                break;
            case IR_FIELD_SET:
                xo_blake3_u32(h, canon_id(&slots, in->field_set.slot));
                xo_blake3_u32(h, in->field_set.path_len);
                for (uint32_t k = 0; k < in->field_set.path_len; k++) {
                    xo_blake3_u32(h, fn->field_paths.items[in->field_set.path_start + k]);
                }
                xo_blake3_u32(h, canon_id(&vals, in->field_set.val));
                break;
            case IR_CALL:
                hash_call_target(h, cc, in->call.target);
                xo_blake3_u32(h, in->call.arg_count);
                for (uint32_t k = 0; k < in->call.arg_count; k++) {
                    xo_blake3_u32(h, canon_id(&vals, fn->args.items[in->call.arg_start + k]));
                }
                break;
            }
        }

        xo_blake3_u8(h, (uint8_t)blk->term.kind);
        switch (blk->term.kind) {
        case IR_TERM_BR:
            xo_blake3_u32(h, canon_id(&blocks, blk->term.target));
            break;
        case IR_TERM_COND_BR:
            xo_blake3_u32(h, canon_id(&vals, blk->term.cond));
            xo_blake3_u32(h, canon_id(&blocks, blk->term.target));
            xo_blake3_u32(h, canon_id(&blocks, blk->term.else_bb));
            break;
        case IR_TERM_RET:
            xo_blake3_u32(h, blk->term.ret_val == IR_VAL_NONE
                                 ? UINT32_MAX
                                 : canon_id(&vals, blk->term.ret_val));
            break;
        case IR_TERM_NONE:
        case IR_TERM_UNREACHABLE:
            break;
        }
    }

    /* Emit canonicalized slot metadata in canonical id order (0..slots.next-1). */
    xo_blake3_u32(h, slots.next);
    if (slots.next > 0) {
        uint32_t *canon_to_raw = arena_alloc(arena, (size_t)slots.next * sizeof(uint32_t));
        if (canon_to_raw == nullptr) {
            *ok = false;
            return;
        }
        for (size_t s = 0; s < fn->slots.len; s++) {
            if (slots.map[s] != UINT32_MAX) {
                canon_to_raw[slots.map[s]] = (uint32_t)s;
            }
        }
        for (uint32_t cid = 0; cid < slots.next; cid++) {
            const ir_slot_t *sl = &fn->slots.items[canon_to_raw[cid]];
            xo_blake3_u32(h, cid);
            hash_type(h, mod, sl->type, 0);
            xo_blake3_u32(h, sl->scope_id == UINT32_MAX ? UINT32_MAX : canon_id(&scopes, sl->scope_id));
            xo_blake3_u8(h, (uint8_t)sl->alloc_kind);
            xo_blake3_u32(h, sl->alloc_kind == IR_ALLOC_REGION
                                 ? canon_id(&scopes, sl->alloc_scope)
                                 : UINT32_MAX);
        }
    }
}

/* ---- Tarjan SCC decomposition in reverse topological order ---- */

typedef struct scc_group_t {
    uint32_t start; /* offset inside `scc_members` */
    uint32_t count;
} scc_group_t;

typedef struct hash_tarjan_t {
    const ir_module_t *mod;
    uint32_t index_counter;
    uint32_t *index;
    uint32_t *lowlink;
    bool *on_stack;
    uint32_t *stack;
    uint32_t stack_len;
    uint32_t *fn_scc;
    uint32_t *scc_members;
    uint32_t member_len;
    scc_group_t *sccs;
    uint32_t scc_count;
} hash_tarjan_t;

static void hash_tarjan_visit(hash_tarjan_t *t, uint32_t f) {
    t->index[f] = t->index_counter;
    t->lowlink[f] = t->index_counter;
    t->index_counter++;
    t->stack[t->stack_len++] = f;
    t->on_stack[f] = true;

    size_t nfns = t->mod->fns.len;
    const ir_fn_t *fn = &t->mod->fns.items[f];
    for (size_t i = 0; i < fn->insts.len; i++) {
        const ir_inst_t *in = &fn->insts.items[i];
        /* Wire any future fn-reference opcode targets (e.g. IR_CONST_FN) here too. */
        if (in->op != IR_CALL || in->call.target >= nfns) {
            continue;
        }
        uint32_t g = in->call.target;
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

static int cmp_scc_item(const void *a, const void *b) {
    const scc_sort_item_t *x = a;
    const scc_sort_item_t *y = b;
    if (x->prev_rank != y->prev_rank) {
        return x->prev_rank < y->prev_rank ? -1 : 1;
    }
    int c = memcmp(x->digest, y->digest, XO_BLAKE3_OUT_LEN);
    if (c != 0) {
        return c;
    }
    /* Strict total order for true graph automorphisms independent of qsort stability. */
    return x->fn_idx < y->fn_idx ? -1 : (x->fn_idx > y->fn_idx ? 1 : 0);
}

static int cmp_digest(const void *a, const void *b) {
    return memcmp(a, b, XO_BLAKE3_OUT_LEN);
}

bool ir_hash_functions(arena_t *arena, const ir_module_t *mod,
                       const ir_hash_salt_t *salt,
                       uint8_t (*out)[XO_BLAKE3_OUT_LEN]) {
    if (arena == nullptr || mod == nullptr || salt == nullptr || out == nullptr) {
        return false;
    }
    size_t nfns = mod->fns.len;
    if (nfns == 0) {
        return true;
    }

    hash_tarjan_t tj = {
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
    if (tj.index == nullptr || tj.lowlink == nullptr || tj.on_stack == nullptr ||
        tj.stack == nullptr || tj.fn_scc == nullptr || tj.scc_members == nullptr ||
        tj.sccs == nullptr || fn_local == nullptr) {
        return false;
    }
    for (size_t f = 0; f < nfns; f++) {
        tj.index[f] = UINT32_MAX;
    }
    for (size_t f = 0; f < nfns; f++) {
        if (tj.index[f] == UINT32_MAX) {
            hash_tarjan_visit(&tj, (uint32_t)f);
        }
    }

    /* Tarjan pops SCCs in reverse topological order: callees before callers. */
    for (uint32_t sid = 0; sid < tj.scc_count; sid++) {
        const scc_group_t grp = tj.sccs[sid];
        const uint32_t k = grp.count;
        const uint32_t *members = &tj.scc_members[grp.start];

        uint32_t *ordered = arena_alloc(arena, (size_t)k * sizeof(uint32_t));
        if (ordered == nullptr) {
            return false;
        }

        if (k == 1) {
            ordered[0] = members[0];
            fn_local[members[0]] = 0;
        } else {
            scc_sort_item_t *items = arena_alloc(arena, (size_t)k * sizeof(scc_sort_item_t));
            if (items == nullptr) {
                return false;
            }
            call_enc_ctx_t cc = {
                .mode = CALL_ENC_PENDING,
                .scc_id = sid,
                .fn_scc = tj.fn_scc,
                .fn_local_or_rank = fn_local,
                .fn_hashes = out,
                .nfns = nfns,
            };

            /* Preliminary digest with intra-SCC callees replaced by 'P'. */
            for (uint32_t i = 0; i < k; i++) {
                uint32_t m = members[i];
                items[i].fn_idx = m;
                items[i].prev_rank = 0;
                xo_blake3_t h;
                xo_blake3_init(&h);
                xo_blake3_bytes(&h, "XO_PRE_V1", 9);
                hash_salt(&h, salt);
                bool ok = true;
                hash_fn_stream(arena, &h, mod, &mod->fns.items[m], &cc, &ok);
                if (!ok) {
                    return false;
                }
                xo_blake3_final(&h, items[i].digest);
            }

            qsort(items, k, sizeof *items, cmp_scc_item);
            uint32_t nclasses = 0;
            for (uint32_t i = 0; i < k; i++) {
                if (i == 0 || memcmp(items[i].digest, items[i - 1].digest, XO_BLAKE3_OUT_LEN) != 0) {
                    nclasses = i;
                }
                fn_local[items[i].fn_idx] = nclasses;
            }
            uint32_t distinct = 1;
            for (uint32_t i = 1; i < k; i++) {
                if (fn_local[items[i].fn_idx] != fn_local[items[i - 1].fn_idx]) {
                    distinct++;
                }
            }

            /* Bounded rank refinement using neighbor ranks to break prelim ties. */
            uint32_t max_rounds = k < MAX_SCC_REFINE_ROUNDS ? k : MAX_SCC_REFINE_ROUNDS;
            cc.mode = CALL_ENC_RANK;
            for (uint32_t round = 0; round < max_rounds && distinct < k; round++) {
                for (uint32_t i = 0; i < k; i++) {
                    uint32_t m = items[i].fn_idx;
                    items[i].prev_rank = fn_local[m];
                    xo_blake3_t h;
                    xo_blake3_init(&h);
                    xo_blake3_bytes(&h, "XO_REF_V1", 9);
                    hash_salt(&h, salt);
                    xo_blake3_u32(&h, items[i].prev_rank);
                    bool ok = true;
                    hash_fn_stream(arena, &h, mod, &mod->fns.items[m], &cc, &ok);
                    if (!ok) {
                        return false;
                    }
                    xo_blake3_final(&h, items[i].digest);
                }

                qsort(items, k, sizeof *items, cmp_scc_item);
                uint32_t next_distinct = 1;
                for (uint32_t i = 0; i < k; i++) {
                    bool same = i > 0 &&
                                items[i].prev_rank == items[i - 1].prev_rank &&
                                memcmp(items[i].digest, items[i - 1].digest, XO_BLAKE3_OUT_LEN) == 0;
                    if (i > 0 && !same) {
                        next_distinct++;
                    }
                    fn_local[items[i].fn_idx] = same ? fn_local[items[i - 1].fn_idx] : i;
                }
                if (next_distinct == distinct) {
                    break;
                }
                distinct = next_distinct;
            }

            for (uint32_t i = 0; i < k; i++) {
                ordered[i] = items[i].fn_idx;
                fn_local[ordered[i]] = i;
            }
        }

        /* Collect SCC-wide external callee hashes (sorted and deduplicated). */
        size_t ext_cap = 0;
        for (uint32_t i = 0; i < k; i++) {
            const ir_fn_t *fn = &mod->fns.items[ordered[i]];
            for (size_t j = 0; j < fn->insts.len; j++) {
                const ir_inst_t *in = &fn->insts.items[j];
                if (in->op == IR_CALL && in->call.target < nfns &&
                    tj.fn_scc[in->call.target] != sid) {
                    ext_cap++;
                }
            }
        }
        uint8_t (*ext_hashes)[XO_BLAKE3_OUT_LEN] = nullptr;
        size_t n_ext = 0;
        if (ext_cap > 0) {
            ext_hashes = arena_alloc(arena, ext_cap * XO_BLAKE3_OUT_LEN);
            if (ext_hashes == nullptr) {
                return false;
            }
            for (uint32_t i = 0; i < k; i++) {
                const ir_fn_t *fn = &mod->fns.items[ordered[i]];
                for (size_t j = 0; j < fn->insts.len; j++) {
                    const ir_inst_t *in = &fn->insts.items[j];
                    if (in->op == IR_CALL && in->call.target < nfns &&
                        tj.fn_scc[in->call.target] != sid) {
                        memcpy(ext_hashes[n_ext++], out[in->call.target], XO_BLAKE3_OUT_LEN);
                    }
                }
            }
            qsort(ext_hashes, n_ext, XO_BLAKE3_OUT_LEN, cmp_digest);
            size_t u = 0;
            for (size_t i = 0; i < n_ext; i++) {
                if (u == 0 || memcmp(ext_hashes[i], ext_hashes[u - 1], XO_BLAKE3_OUT_LEN) != 0) {
                    if (u != i) {
                        memcpy(ext_hashes[u], ext_hashes[i], XO_BLAKE3_OUT_LEN);
                    }
                    u++;
                }
            }
            n_ext = u;
        }

        /* Step A: member signatures with finalized intra-SCC local indices. */
        call_enc_ctx_t final_cc = {
            .mode = CALL_ENC_FINAL,
            .scc_id = sid,
            .fn_scc = tj.fn_scc,
            .fn_local_or_rank = fn_local,
            .fn_hashes = out,
            .nfns = nfns,
        };
        xo_blake3_t scc_h;
        xo_blake3_init(&scc_h);
        xo_blake3_bytes(&scc_h, "XO_SCC_V1", 9);
        hash_salt(&scc_h, salt);
        xo_blake3_u32(&scc_h, k);
        xo_blake3_u32(&scc_h, (uint32_t)n_ext);
        for (size_t i = 0; i < n_ext; i++) {
            xo_blake3_update(&scc_h, ext_hashes[i], XO_BLAKE3_OUT_LEN);
        }

        for (uint32_t i = 0; i < k; i++) {
            uint32_t m = ordered[i];
            xo_blake3_t mh;
            xo_blake3_init(&mh);
            xo_blake3_bytes(&mh, "XO_MEM_V1", 9);
            hash_salt(&mh, salt);
            xo_blake3_u32(&mh, k);
            xo_blake3_u32(&mh, i);
            bool ok = true;
            hash_fn_stream(arena, &mh, mod, &mod->fns.items[m], &final_cc, &ok);
            if (!ok) {
                return false;
            }
            uint8_t sig[XO_BLAKE3_OUT_LEN];
            xo_blake3_final(&mh, sig);
            xo_blake3_update(&scc_h, sig, XO_BLAKE3_OUT_LEN);
        }

        /* Step B & C: shared SCC hash -> final member hash. */
        uint8_t scc_digest[XO_BLAKE3_OUT_LEN];
        xo_blake3_final(&scc_h, scc_digest);
        for (uint32_t i = 0; i < k; i++) {
            uint32_t m = ordered[i];
            xo_blake3_t fh;
            xo_blake3_init(&fh);
            xo_blake3_bytes(&fh, "XO_FN_V1", 8);
            xo_blake3_update(&fh, scc_digest, XO_BLAKE3_OUT_LEN);
            xo_blake3_u32(&fh, i);
            xo_blake3_final(&fh, out[m]);
        }
    }

    return true;
}

bool ir_hash_functions_hotswap(arena_t *arena, const ir_module_t *mod,
                               const ir_hash_salt_t *salt,
                               const uint32_t *fn_slots,
                               uint8_t (*out)[XO_BLAKE3_OUT_LEN]) {
    if (arena == nullptr || mod == nullptr || salt == nullptr ||
        fn_slots == nullptr || out == nullptr) {
        return false;
    }
    size_t nfns = mod->fns.len;
    call_enc_ctx_t cc = {
        .mode = CALL_ENC_SLOT,
        .fn_slots = fn_slots,
        .nfns = nfns,
    };
    for (size_t f = 0; f < nfns; f++) {
        xo_blake3_t h;
        xo_blake3_init(&h);
        xo_blake3_bytes(&h, "XO_HS_V1", 8);
        xo_blake3_u8(&h, 1u); /* dispatch_mode = 1 (indirect slot dispatch) */
        hash_salt(&h, salt);
        bool ok = true;
        hash_fn_stream(arena, &h, mod, &mod->fns.items[f], &cc, &ok);
        if (!ok) {
            return false;
        }
        xo_blake3_final(&h, out[f]);
    }
    return true;
}
