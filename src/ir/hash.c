/*
 * ir/hash.c - Canonical BLAKE3 content hashing for verified xo IR modules.
 */

#include "ir/hash.h"

#include <stdint.h>
#include <string.h>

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
        shape_id_t sid = type_shape_id(mod->types, tid);
        xo_blake3_u8(h, 'S');
        if (mod->shapes != nullptr && sid < mod->shapes->len) {
            const shape_info_t *sh = &mod->shapes->items[sid];
            /* Shape and field names affect print() / <main> formatting output. */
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

static void hash_fn_stream(arena_t *arena, xo_blake3_t *h, const ir_module_t *mod,
                           const ir_fn_t *fn, const uint32_t *fn_map, bool *ok) {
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
    if (!canon_init(arena, &slots, fn->slots.len) ||
        !canon_init(arena, &vals, fn->nvalues) ||
        !canon_init(arena, &blocks, fn->blocks.len) ||
        !canon_init(arena, &scopes, (size_t)max_scope + 1)) {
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

    /* Canonical block ordering: always start from entry block 0. */
    for (size_t b = 0; b < fn->blocks.len; b++) {
        (void)canon_id(&blocks, (uint32_t)b);
    }

    xo_blake3_u32(h, (uint32_t)fn->blocks.len);
    for (size_t b = 0; b < fn->blocks.len; b++) {
        const ir_block_t *blk = &fn->blocks.items[b];
        xo_blake3_u32(h, canon_id(&blocks, (uint32_t)b));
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
                xo_blake3_u32(h, canon_id(&vals, in->unop.operand));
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
                hash_type(h, mod, in->type, 0);
                xo_blake3_u32(h, in->struct_init.arg_count);
                for (uint32_t k = 0; k < in->struct_init.arg_count; k++) {
                    xo_blake3_u32(h, canon_id(&vals, fn->args.items[in->struct_init.arg_start + k]));
                }
                break;
            case IR_FIELD_GET:
                xo_blake3_u32(h, canon_id(&vals, in->field_get.base));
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
            case IR_CALL: {
                uint32_t tgt = in->call.target;
                uint32_t c_tgt = (fn_map != nullptr && tgt < mod->fns.len) ? fn_map[tgt] : tgt;
                xo_blake3_u32(h, c_tgt);
                xo_blake3_u32(h, in->call.arg_count);
                for (uint32_t k = 0; k < in->call.arg_count; k++) {
                    xo_blake3_u32(h, canon_id(&vals, fn->args.items[in->call.arg_start + k]));
                }
                break;
            }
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

    /* Hash canonicalized slot metadata (types, owning scope, placement — NO names). */
    xo_blake3_u32(h, slots.next);
    for (size_t s = 0; s < fn->slots.len; s++) {
        if (slots.map[s] == UINT32_MAX) {
            continue;
        }
        const ir_slot_t *sl = &fn->slots.items[s];
        xo_blake3_u32(h, slots.map[s]);
        hash_type(h, mod, sl->type, 0);
        xo_blake3_u32(h, sl->scope_id == UINT32_MAX ? UINT32_MAX : canon_id(&scopes, sl->scope_id));
        xo_blake3_u8(h, (uint8_t)sl->alloc_kind);
        xo_blake3_u32(h, sl->alloc_kind == IR_ALLOC_REGION
                             ? canon_id(&scopes, sl->alloc_scope)
                             : UINT32_MAX);
    }
}

bool ir_hash_fn(arena_t *arena, const ir_module_t *mod, const ir_fn_t *fn,
                const uint32_t *fn_map, uint8_t out[XO_BLAKE3_OUT_LEN]) {
    if (arena == nullptr || mod == nullptr || fn == nullptr || out == nullptr) {
        return false;
    }
    xo_blake3_t h;
    xo_blake3_init(&h);
    bool ok = true;
    hash_fn_stream(arena, &h, mod, fn, fn_map, &ok);
    if (!ok) {
        return false;
    }
    xo_blake3_final(&h, out);
    return true;
}

bool ir_hash_module_key(arena_t *arena, const ir_module_t *mod, char mode,
                        const char *compiler_id, const char *target_triple,
                        const char *cpu, const char *features,
                        const char *opt_pipeline,
                        uint8_t out[XO_BLAKE3_OUT_LEN]) {
    if (arena == nullptr || mod == nullptr || mod->fns.len == 0 || out == nullptr) {
        return false;
    }

    size_t nfns = mod->fns.len;
    uint32_t *fn_map = arena_alloc(arena, nfns * sizeof(uint32_t));
    uint32_t *order = arena_alloc(arena, nfns * sizeof(uint32_t));
    if (fn_map == nullptr || order == nullptr) {
        return false;
    }
    for (size_t i = 0; i < nfns; i++) {
        fn_map[i] = UINT32_MAX;
    }

    /* Canonical BFS discovery from fn 0 (<main>) so helper declaration order
     * does not change the module hash. */
    size_t qlen = 0;
    fn_map[0] = 0;
    order[qlen++] = 0;
    for (size_t qi = 0; qi < qlen; qi++) {
        const ir_fn_t *fn = &mod->fns.items[order[qi]];
        for (size_t i = 0; i < fn->insts.len; i++) {
            const ir_inst_t *in = &fn->insts.items[i];
            if (in->op == IR_CALL && in->call.target < nfns &&
                fn_map[in->call.target] == UINT32_MAX) {
                fn_map[in->call.target] = (uint32_t)qlen;
                order[qlen++] = in->call.target;
            }
        }
    }

    xo_blake3_t h;
    xo_blake3_init(&h);
    xo_blake3_u32(&h, XO_IR_CACHE_SCHEMA);
    xo_blake3_u8(&h, (uint8_t)mode);
    xo_blake3_bytes(&h, compiler_id, compiler_id != nullptr ? strlen(compiler_id) : 0);
    xo_blake3_bytes(&h, target_triple, target_triple != nullptr ? strlen(target_triple) : 0);
    xo_blake3_bytes(&h, cpu, cpu != nullptr ? strlen(cpu) : 0);
    xo_blake3_bytes(&h, features, features != nullptr ? strlen(features) : 0);
    xo_blake3_bytes(&h, opt_pipeline, opt_pipeline != nullptr ? strlen(opt_pipeline) : 0);
    hash_type(&h, mod, mod->fns.items[0].return_type, 0);

    xo_blake3_u32(&h, (uint32_t)qlen);
    bool ok = true;
    for (size_t qi = 0; qi < qlen && ok; qi++) {
        uint8_t fn_digest[XO_BLAKE3_OUT_LEN];
        if (!ir_hash_fn(arena, mod, &mod->fns.items[order[qi]], fn_map, fn_digest)) {
            return false;
        }
        xo_blake3_update(&h, fn_digest, sizeof fn_digest);
    }
    xo_blake3_final(&h, out);
    return ok;
}
