/*
 * ir/hash/hash.c - Per-function canonical BLAKE3 content hashing for xo IR.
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
 *          * IR_CONST_FN: 'T' + hash_call_target when target != INSTANCE_NONE, else 'N'
 *          * IR_CLOSURE_NEW: hash_call_target + alloc_kind + canon scope + capture args
 *          * IR_CALL_INDIRECT: canon callee + args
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
#include "ir/hash/internal.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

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

    hash_tarjan_t tj = {0};
    uint32_t *fn_local = nullptr;
    if (!hash_compute_sccs(arena, mod, &tj, &fn_local)) {
        return false;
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
                uint32_t tgt = UINT32_MAX;
                if (in->op == IR_CALL) {
                    tgt = in->call.target;
                } else if (in->op == IR_CONST_FN && in->fn_ref.target != INSTANCE_NONE) {
                    tgt = in->fn_ref.target;
                } else if (in->op == IR_CLOSURE_NEW) {
                    tgt = in->closure_new.target;
                } else if (in->op == IR_SPAWN) {
                    tgt = in->spawn.target;
                }
                if (tgt < nfns && tj.fn_scc[tgt] != sid) {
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
                    uint32_t tgt = UINT32_MAX;
                    if (in->op == IR_CALL) {
                        tgt = in->call.target;
                    } else if (in->op == IR_CONST_FN && in->fn_ref.target != INSTANCE_NONE) {
                        tgt = in->fn_ref.target;
                    } else if (in->op == IR_CLOSURE_NEW) {
                        tgt = in->closure_new.target;
                    } else if (in->op == IR_SPAWN) {
                        tgt = in->spawn.target;
                    }
                    if (tgt < nfns && tj.fn_scc[tgt] != sid) {
                        memcpy(ext_hashes[n_ext++], out[tgt], XO_BLAKE3_OUT_LEN);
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
