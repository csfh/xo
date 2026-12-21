/*
 * ir/hash/internal.h - Shared types and helpers for per-function BLAKE3
 * content hashing.
 */

#ifndef XO_IR_HASH_INTERNAL_H
#define XO_IR_HASH_INTERNAL_H

#include "ir/hash.h"

static constexpr uint32_t MAX_SCC_REFINE_ROUNDS = 16;

typedef struct canon_map_t {
    uint32_t *map;
    size_t cap;
    uint32_t next;
} canon_map_t;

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

typedef struct scc_group_t {
    uint32_t start; /* offset inside `scc_members` */
    uint32_t count;
} scc_group_t;

typedef struct scc_sort_item_t {
    uint32_t fn_idx;
    uint32_t prev_rank;
    uint8_t digest[XO_BLAKE3_OUT_LEN];
} scc_sort_item_t;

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

void hash_salt(xo_blake3_t *h, const ir_hash_salt_t *salt);
void hash_fn_stream(arena_t *arena, xo_blake3_t *h, const ir_module_t *mod,
                    const ir_fn_t *fn, const call_enc_ctx_t *cc, bool *ok);
void hash_tarjan_visit(hash_tarjan_t *t, uint32_t f);
bool hash_compute_sccs(arena_t *arena, const ir_module_t *mod,
                       hash_tarjan_t *tj, uint32_t **fn_local_out);

#endif
