/*
 * ir/hash/encode.c - Canonical IR stream encoding for per-function BLAKE3
 * content hashing.
 */

#include "ir/hash/internal.h"

#include <stdint.h>
#include <string.h>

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

void hash_salt(xo_blake3_t *h, const ir_hash_salt_t *salt) {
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
    if (mod->shapes != nullptr && sid < mod->shapes->len) {
        const shape_info_t *sh = &mod->shapes->items[sid];
        xo_blake3_u8(h, sh->is_anon ? 'A' : 'S');
        /* Shape and field names affect print() / interpolation formatting output. */
        xo_blake3_bytes(h, sh->name.ptr, sh->name.len);
        xo_blake3_u32(h, sh->nfields);
        for (uint32_t f = 0; f < sh->nfields; f++) {
            const shape_member_t *mem = &sh->members.items[f];
            xo_blake3_bytes(h, mem->name.ptr, mem->name.len);
            hash_type(h, mod, ir_field_type(mod, sid, f), depth + 1);
        }
    } else {
        xo_blake3_u8(h, 'S');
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
    if (type_is_map(mod->types, tid)) {
        const map_sig_t *ms = type_map_sig(mod->types, tid);
        xo_blake3_u8(h, 'M');
        if (ms != nullptr) {
            hash_type(h, mod, ms->key, depth + 1);
            hash_type(h, mod, ms->val, depth + 1);
        } else {
            xo_blake3_u32(h, UINT32_MAX);
        }
        return;
    }
    if (type_is_shape(mod->types, tid)) {
        hash_shape(h, mod, type_shape_id(mod->types, tid), depth);
        return;
    }
    const type_t *t = type_get(mod->types, tid);
    if (t != nullptr && t->kind == TYPE_KIND_TUPLE) {
        const tuple_sig_t *ts = type_tuple_sig(mod->types, tid);
        xo_blake3_u8(h, 'X');
        if (ts != nullptr) {
            xo_blake3_u32(h, ts->nelems);
            for (uint32_t i = 0; i < ts->nelems; i++) {
                hash_type(h, mod, ts->elems[i], depth + 1);
            }
        } else {
            xo_blake3_u32(h, 0);
        }
        return;
    }
    if (t != nullptr && t->kind == TYPE_KIND_OPTION) {
        xo_blake3_u8(h, 'O');
        hash_type(h, mod, t->elem_type, depth + 1);
        return;
    }
    if (t != nullptr && t->kind == TYPE_KIND_RESULT) {
        const result_sig_t *rs = type_result_sig(mod->types, tid);
        xo_blake3_u8(h, 'R');
        if (rs != nullptr) {
            hash_type(h, mod, rs->ok, depth + 1);
            hash_type(h, mod, rs->err, depth + 1);
        } else {
            xo_blake3_u32(h, UINT32_MAX);
        }
        return;
    }
    if (t != nullptr && t->kind == TYPE_KIND_TASK) {
        const task_sig_t *ts = type_task_sig(mod->types, tid);
        xo_blake3_u8(h, 'T');
        if (ts != nullptr) {
            hash_type(h, mod, ts->ok, depth + 1);
            hash_type(h, mod, ts->err, depth + 1);
        } else {
            xo_blake3_u32(h, UINT32_MAX);
        }
        return;
    }
    if (t != nullptr && t->kind == TYPE_KIND_NEVER) {
        xo_blake3_u8(h, 'V');
        return;
    }
    if (t != nullptr && t->kind == TYPE_KIND_UNION) {
        const union_sig_t *us = type_union_sig(mod->types, tid);
        xo_blake3_u8(h, 'U');
        if (us != nullptr) {
            xo_blake3_u32(h, us->nvariants);
            for (uint32_t v = 0; v < us->nvariants; v++) {
                hash_type(h, mod, us->variants[v], depth + 1);
            }
        } else {
            xo_blake3_u32(h, UINT32_MAX);
        }
        return;
    }
    if (t != nullptr && t->kind == TYPE_KIND_CLOSURE) {
        const closure_sig_t *cs = type_closure_sig(mod->types, tid);
        xo_blake3_u8(h, 'C');
        if (cs != nullptr) {
            xo_blake3_u32(h, cs->nparams);
            for (uint32_t p = 0; p < cs->nparams; p++) {
                hash_type(h, mod, cs->params[p], depth + 1);
            }
            hash_type(h, mod, cs->ret, depth + 1);
        } else {
            xo_blake3_u32(h, UINT32_MAX);
        }
        return;
    }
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

void hash_fn_stream(arena_t *arena, xo_blake3_t *h, const ir_module_t *mod,
                           const ir_fn_t *fn, const call_enc_ctx_t *cc, bool *ok) {
    /* Discover max scope id and join-frame id present in this function for remapping. */
    uint32_t max_scope = 0;
    uint32_t max_jframe = 0;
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
        } else if ((in->op == IR_JOIN_FRAME_ENTER || in->op == IR_JOIN_FRAME_EXIT) &&
                   in->scope_id != UINT32_MAX && in->scope_id > max_jframe) {
            max_jframe = in->scope_id;
        }
    }

    canon_map_t slots = {0}, vals = {0}, blocks = {0}, scopes = {0}, jframes = {0};
    uint32_t *block_order = nullptr;
    size_t nblocks = 0;
    if (!canon_init(arena, &slots, fn->slots.len) ||
        !canon_init(arena, &vals, fn->nvalues) ||
        !canon_init(arena, &blocks, fn->blocks.len) ||
        !canon_init(arena, &scopes, (size_t)max_scope + 1) ||
        !canon_init(arena, &jframes, (size_t)max_jframe + 1) ||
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
    xo_blake3_u32(h, fn->ncaptures);
    for (uint32_t c = 0; c < fn->ncaptures; c++) {
        ir_slot_id_t cs = fn->captures[c];
        xo_blake3_u32(h, canon_id(&slots, cs));
        hash_type(h, mod, cs < fn->slots.len ? fn->slots.items[cs].type : TYPE_NONE, 0);
    }
    hash_type(h, mod, fn->return_type, 0);
    /* Task metadata affects runner thunk codegen and error wrapping. */
    xo_blake3_u8(h, fn->is_task ? 1u : 0u);
    if (fn->is_task) {
        xo_blake3_u8(h, fn->is_task_call_wrapper ? 1u : 0u);
        xo_blake3_u8(h, fn->has_unjoined_err_children ? 1u : 0u);
        hash_type(h, mod, fn->task_ok_type, 0);
        hash_type(h, mod, fn->task_err_type, 0);
    }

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
                break;
            case IR_MAP_NEW:
                xo_blake3_u8(h, (uint8_t)in->map_new.kind);
                xo_blake3_u32(h, in->map_new.kind == IR_ALLOC_REGION
                                     ? canon_id(&scopes, in->map_new.scope_id)
                                     : UINT32_MAX);
                break;
            case IR_MAP_PUT:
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
                hash_type(h, mod, in->map_op.key_type, 0);
                hash_type(h, mod, in->map_op.val_type, 0);
                xo_blake3_u32(h, canon_id(&vals, in->map_op.map));
                xo_blake3_u32(h, in->map_op.key == IR_VAL_NONE
                                     ? UINT32_MAX
                                     : canon_id(&vals, in->map_op.key));
                xo_blake3_u32(h, in->map_op.val == IR_VAL_NONE
                                     ? UINT32_MAX
                                     : canon_id(&vals, in->map_op.val));
                break;
            case IR_CONST_FN:
                if (in->fn_ref.target != INSTANCE_NONE) {
                    xo_blake3_u8(h, 'T');
                    hash_call_target(h, cc, in->fn_ref.target);
                } else {
                    xo_blake3_u8(h, 'N');
                }
                break;
            case IR_CLOSURE_NEW:
                hash_call_target(h, cc, in->closure_new.target);
                xo_blake3_u8(h, (uint8_t)in->closure_new.kind);
                xo_blake3_u32(h, in->closure_new.kind == IR_ALLOC_REGION
                                     ? canon_id(&scopes, in->closure_new.scope_id)
                                     : UINT32_MAX);
                xo_blake3_u32(h, in->closure_new.arg_count);
                for (uint32_t k = 0; k < in->closure_new.arg_count; k++) {
                    xo_blake3_u32(h, canon_id(&vals, fn->args.items[in->closure_new.arg_start + k]));
                }
                break;
            case IR_CALL_INDIRECT:
                xo_blake3_u32(h, canon_id(&vals, in->call_indirect.callee));
                xo_blake3_u32(h, in->call_indirect.arg_count);
                for (uint32_t k = 0; k < in->call_indirect.arg_count; k++) {
                    xo_blake3_u32(h, canon_id(&vals, fn->args.items[in->call_indirect.arg_start + k]));
                }
                break;
            case IR_SPAWN:
                hash_call_target(h, cc, in->spawn.target);
                xo_blake3_u32(h, in->spawn.arg_count);
                for (uint32_t k = 0; k < in->spawn.arg_count; k++) {
                    xo_blake3_u32(h, canon_id(&vals, fn->args.items[in->spawn.arg_start + k]));
                }
                break;
            case IR_JOIN:
                xo_blake3_u32(h, canon_id(&vals, in->unop.operand));
                break;
            case IR_JOIN_FRAME_ENTER:
            case IR_JOIN_FRAME_EXIT:
                xo_blake3_u32(h, canon_id(&jframes, in->scope_id));
                break;
            case IR_UNION_WRAP:
            case IR_UNION_UNWRAP:
                xo_blake3_u32(h, in->union_op.variant_idx);
                xo_blake3_u32(h, canon_id(&vals, in->union_op.operand));
                break;
            case IR_UNION_TAG:
                xo_blake3_u32(h, canon_id(&vals, in->unop.operand));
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
            case IR_RTCALL:
                xo_blake3_u32(h, in->rtcall.id);
                xo_blake3_u32(h, in->rtcall.nargs);
                for (uint32_t k = 0; k < in->rtcall.nargs; k++) {
                    xo_blake3_u32(h, canon_id(&vals, in->rtcall.args[k]));
                }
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
            case IR_STR_LEN:
            case IR_STR_PARSE_INT:
            case IR_STR_PARSE_FLOAT:
                xo_blake3_u32(h, canon_id(&vals, in->unop.operand));
                break;
            case IR_STR_GET:
                xo_blake3_u32(h, canon_id(&vals, in->binop.lhs));
                xo_blake3_u32(h, canon_id(&vals, in->binop.rhs));
                break;
            case IR_STR_SLICE:
                xo_blake3_u32(h, canon_id(&vals, in->str_slice.str));
                xo_blake3_u32(h, canon_id(&vals, in->str_slice.start));
                xo_blake3_u32(h, canon_id(&vals, in->str_slice.end));
                break;
            case IR_STR_CASE:
            case IR_STR_REPEAT:
            case IR_STR_JOIN:
                xo_blake3_u8(h, (uint8_t)in->str_alloc.kind);
                xo_blake3_u8(h, in->str_alloc.subop);
                xo_blake3_u32(h, in->str_alloc.kind == IR_ALLOC_REGION
                                     ? canon_id(&scopes, in->str_alloc.scope_id)
                                     : UINT32_MAX);
                xo_blake3_u32(h, canon_id(&vals, in->str_alloc.a));
                xo_blake3_u32(h, in->str_alloc.b != IR_VAL_NONE ? canon_id(&vals, in->str_alloc.b)
                                                                : UINT32_MAX);
                break;
            case IR_LOAD_SLOT:
            case IR_RELEASE_SLOT:
                xo_blake3_u32(h, canon_id(&slots, in->slot_op.slot));
                break;
            case IR_STORE_SLOT:
                xo_blake3_u32(h, canon_id(&slots, in->slot_op.slot));
                xo_blake3_u32(h, canon_id(&vals, in->slot_op.val));
                break;
            case IR_CHECK: {
                /* The message (file, line and clause) is compiled into the object. */
                const ir_clause_t *clause = &mod->clauses.items[in->check.clause];
                xo_blake3_u32(h, canon_id(&vals, in->check.operand));
                xo_blake3_u8(h, (uint8_t)clause->kind);
                hash_str_id(h, mod, clause->msg);
                break;
            }
            case IR_TUPLE_INIT:
                xo_blake3_u32(h, in->struct_init.arg_count);
                for (uint32_t k = 0; k < in->struct_init.arg_count; k++) {
                    xo_blake3_u32(h, canon_id(&vals, fn->args.items[in->struct_init.arg_start + k]));
                }
                break;
            case IR_STRUCT_INIT:
                hash_shape(h, mod, in->struct_init.shape, 0);
                xo_blake3_u32(h, in->struct_init.arg_count);
                for (uint32_t k = 0; k < in->struct_init.arg_count; k++) {
                    xo_blake3_u32(h, canon_id(&vals, fn->args.items[in->struct_init.arg_start + k]));
                }
                break;
            case IR_TUPLE_GET:
                xo_blake3_u32(h, canon_id(&vals, in->field_get.base));
                xo_blake3_u32(h, in->field_get.field_index);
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
                xo_blake3_u8(h, in->call.env != IR_VAL_NONE ? 1u : 0u);
                if (in->call.env != IR_VAL_NONE) {
                    xo_blake3_u32(h, canon_id(&vals, in->call.env));
                }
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
            xo_blake3_u8(h, blk->term.err_exit ? 1u : 0u);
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

