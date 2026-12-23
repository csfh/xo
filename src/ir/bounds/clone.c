/*
 * ir/bounds/clone.c - Shared IR helpers, `ver.guard` emitters, and fast-loop
 * block cloning for bounds-check versioning.
 */

#include "ir/bounds/internal.h"

#include <string.h>

bool bounds_is_label(const ir_block_t *blk, const char *name) {
    return blk->label != nullptr && strcmp(blk->label, name) == 0;
}

bool bounds_slot_is_written(const ir_inst_t *in, ir_slot_id_t slot) {
    return (in->op == IR_STORE_SLOT || in->op == IR_RELEASE_SLOT || in->op == IR_FIELD_SET) &&
           in->slot_op.slot == slot;
}

ir_slot_id_t bounds_trace_load_slot(const ir_fn_t *fn, uint32_t first, uint32_t limit,
                                    ir_val_t val) {
    for (uint32_t j = limit; j-- > 0; ) {
        const ir_inst_t *def = &fn->insts.items[first + j];
        if (def->result == val) {
            return def->op == IR_LOAD_SLOT ? def->slot_op.slot : UINT32_MAX;
        }
    }
    return UINT32_MAX;
}

ir_val_t bounds_emit_inst(arena_t *arena, ir_fn_t *fn, ir_inst_t in, bool yields_val, bool *oom) {
    in.result = yields_val ? fn->nvalues++ : IR_VAL_NONE;
    if (!array_push(arena, &fn->insts, in)) {
        *oom = true;
        return IR_VAL_NONE;
    }
    return in.result;
}

/*
 * Casts an integer value `v` of type `src_ty` to `TYPE_UI64` for range checks.
 * Narrow signed integers are sign-extended to `i64` first so negative values
 * become large unsigned values and fail `< (ui64)len`.
 */
ir_val_t bounds_emit_to_ui64(arena_t *arena, ir_fn_t *fn, ir_val_t v, type_id_t src_ty, bool *oom) {
    if (src_ty == TYPE_UI64) {
        return v;
    }
    if (type_is_signed_int(src_ty) && src_ty != TYPE_I64) {
        v = bounds_emit_inst(arena, fn, (ir_inst_t){
            .op = IR_CAST, .tok_op = TOK_EOF, .type = TYPE_I64, .aux_type = src_ty,
            .unop = {.operand = v},
        }, true, oom);
        src_ty = TYPE_I64;
    }
    return bounds_emit_inst(arena, fn, (ir_inst_t){
        .op = IR_CAST, .tok_op = TOK_EOF, .type = TYPE_UI64, .aux_type = src_ty,
        .unop = {.operand = v},
    }, true, oom);
}

bool bounds_add_unique_slot(arena_t *arena, slot_id_array_t *out, ir_slot_id_t slot, bool *oom) {
    for (size_t i = 0; i < out->len; i++) {
        if (out->items[i] == slot) {
            return true;
        }
    }
    if (!array_push(arena, out, slot)) {
        *oom = true;
        return false;
    }
    return true;
}

bool bounds_emit_guard_lt_len(arena_t *arena, ir_fn_t *fn,
                              ir_slot_id_t idx_slot, type_id_t idx_ty,
                              bool idx_is_const, uint64_t idx_const,
                              ir_slot_id_t list_slot,
                              ir_block_id_t ok_bb, ir_block_id_t fail_bb,
                              bool *oom) {
    type_id_t list_ty = fn->slots.items[list_slot].type;
    ir_block_t blk = {.label = "ver.guard", .first_inst = (uint32_t)fn->insts.len};

    ir_val_t v_idx = idx_is_const
        ? bounds_emit_inst(arena, fn, (ir_inst_t){
            .op = IR_CONST_INT, .tok_op = TOK_EOF, .type = idx_ty, .aux_type = TYPE_NONE,
            .ival = idx_const,
        }, true, oom)
        : bounds_emit_inst(arena, fn, (ir_inst_t){
            .op = IR_LOAD_SLOT, .tok_op = TOK_EOF, .type = idx_ty, .aux_type = TYPE_NONE,
            .slot_op = {.slot = idx_slot},
        }, true, oom);
    ir_val_t v_idx_u = bounds_emit_to_ui64(arena, fn, v_idx, idx_ty, oom);
    ir_val_t v_ls = bounds_emit_inst(arena, fn, (ir_inst_t){
        .op = IR_LOAD_SLOT, .tok_op = TOK_EOF, .type = list_ty, .aux_type = TYPE_NONE,
        .slot_op = {.slot = list_slot},
    }, true, oom);
    ir_val_t v_len = bounds_emit_inst(arena, fn, (ir_inst_t){
        .op = IR_LIST_LEN, .tok_op = TOK_EOF, .type = TYPE_I64, .aux_type = list_ty,
        .unop = {.operand = v_ls},
    }, true, oom);
    ir_val_t v_len_u = bounds_emit_to_ui64(arena, fn, v_len, TYPE_I64, oom);
    ir_val_t v_ok = bounds_emit_inst(arena, fn, (ir_inst_t){
        .op = IR_BINOP, .tok_op = TOK_LT, .type = TYPE_BOOL, .aux_type = TYPE_UI64,
        .binop = {.lhs = v_idx_u, .rhs = v_len_u},
    }, true, oom);
    if (*oom) {
        return false;
    }

    blk.inst_count = (uint32_t)fn->insts.len - blk.first_inst;
    blk.has_term = true;
    blk.term = (ir_term_t){
        .kind = IR_TERM_COND_BR,
        .cond = v_ok,
        .target = ok_bb,
        .else_bb = fail_bb,
    };
    if (!array_push(arena, &fn->blocks, blk)) {
        *oom = true;
        return false;
    }
    return true;
}

bool bounds_emit_guard_eq_slot(arena_t *arena, ir_fn_t *fn,
                               ir_slot_id_t slot_a, ir_slot_id_t slot_b,
                               type_id_t ty,
                               ir_block_id_t ok_bb, ir_block_id_t fail_bb,
                               bool *oom) {
    ir_block_t blk = {.label = "ver.guard", .first_inst = (uint32_t)fn->insts.len};
    ir_val_t va = bounds_emit_inst(arena, fn, (ir_inst_t){
        .op = IR_LOAD_SLOT, .tok_op = TOK_EOF, .type = ty, .aux_type = TYPE_NONE,
        .slot_op = {.slot = slot_a},
    }, true, oom);
    ir_val_t vb = bounds_emit_inst(arena, fn, (ir_inst_t){
        .op = IR_LOAD_SLOT, .tok_op = TOK_EOF, .type = ty, .aux_type = TYPE_NONE,
        .slot_op = {.slot = slot_b},
    }, true, oom);
    ir_val_t v_eq = bounds_emit_inst(arena, fn, (ir_inst_t){
        .op = IR_BINOP, .tok_op = TOK_EQ_EQ, .type = TYPE_BOOL, .aux_type = ty,
        .binop = {.lhs = va, .rhs = vb},
    }, true, oom);
    if (*oom) {
        return false;
    }
    blk.inst_count = (uint32_t)fn->insts.len - blk.first_inst;
    blk.has_term = true;
    blk.term = (ir_term_t){
        .kind = IR_TERM_COND_BR,
        .cond = v_eq,
        .target = ok_bb,
        .else_bb = fail_bb,
    };
    if (!array_push(arena, &fn->blocks, blk)) {
        *oom = true;
        return false;
    }
    return true;
}

static bool is_marked(const inst_mark_array_t *marks, ir_block_id_t bb, uint32_t off) {
    for (size_t i = 0; i < marks->len; i++) {
        if (marks->items[i].orig_bb == bb && marks->items[i].offset == off) {
            return true;
        }
    }
    return false;
}

bool bounds_clone_loop_unchecked(arena_t *arena, ir_fn_t *fn,
                                 const block_id_array_t *orig_bbs,
                                 const inst_mark_array_t *marks,
                                 ir_block_id_t *fast_entry_out, bool *oom) {
    size_t nblocks = fn->blocks.len;
    ir_block_id_t *bb_map = arena_alloc_zeroed(arena, nblocks * sizeof(ir_block_id_t));
    if (bb_map == nullptr) {
        *oom = true;
        return false;
    }
    for (size_t i = 0; i < nblocks; i++) {
        bb_map[i] = UINT32_MAX;
    }
    for (size_t i = 0; i < orig_bbs->len; i++) {
        bb_map[orig_bbs->items[i]] = (ir_block_id_t)(nblocks + i);
    }

    uint32_t orig_nvals = fn->nvalues;
    ir_val_t *val_map = arena_alloc_zeroed(arena,
                                           (orig_nvals > 0 ? orig_nvals : 1) * sizeof(ir_val_t));
    if (val_map == nullptr) {
        *oom = true;
        return false;
    }
    for (uint32_t i = 0; i < orig_nvals; i++) {
        val_map[i] = IR_VAL_NONE;
    }

#define RM(v) ((v) != IR_VAL_NONE && (v) < orig_nvals && val_map[(v)] != IR_VAL_NONE \
                   ? val_map[(v)] : (v))

    for (size_t bi = 0; bi < orig_bbs->len; bi++) {
        ir_block_id_t ob = orig_bbs->items[bi];
        /* Copy header metadata by value because `array_push` may realloc. */
        const char *orig_label = fn->blocks.items[ob].label;
        uint32_t orig_first = fn->blocks.items[ob].first_inst;
        uint32_t orig_count = fn->blocks.items[ob].inst_count;
        ir_term_t orig_term = fn->blocks.items[ob].term;
        bool orig_has_term = fn->blocks.items[ob].has_term;

        const char *new_label = "ver.blk";
        if (orig_label != nullptr) {
            if (strcmp(orig_label, "for.body") == 0) new_label = "ver.for.body";
            else if (strcmp(orig_label, "for.latch") == 0) new_label = "ver.for.latch";
            else if (strcmp(orig_label, "for.inc") == 0) new_label = "ver.for.inc";
            else if (strcmp(orig_label, "loop.cond") == 0) new_label = "ver.loop.cond";
            else if (strcmp(orig_label, "loop.body") == 0) new_label = "ver.loop.body";
        }

        ir_block_t nb = {.label = new_label, .first_inst = (uint32_t)fn->insts.len};

        for (uint32_t k = 0; k < orig_count; k++) {
            ir_inst_t in = fn->insts.items[orig_first + k];
            ir_val_t orig_res = in.result;
            bool yields = orig_res != IR_VAL_NONE;

            switch (in.op) {
            case IR_CONST_INT:
            case IR_CONST_FLOAT:
            case IR_CONST_BOOL:
            case IR_CONST_STR:
            case IR_CONST_UNIT:
            case IR_CONST_FN:
            case IR_ALLOC:
            case IR_LOAD_SLOT:
            case IR_RELEASE_SLOT:
            case IR_SCOPE_ENTER:
            case IR_SCOPE_EXIT:
            case IR_REGION_ENTER:
            case IR_REGION_EXIT:
            case IR_JOIN_FRAME_ENTER:
            case IR_JOIN_FRAME_EXIT:
                break;
            case IR_UNION_WRAP:
            case IR_UNION_UNWRAP:
                in.union_op.operand = RM(in.union_op.operand);
                break;
            case IR_UNION_TAG:
            case IR_LIST_LEN:
            case IR_RETAIN:
            case IR_RELEASE:
            case IR_PTR_LOAD:
            case IR_UNOP:
            case IR_CAST:
            case IR_PRINT:
            case IR_SLEEP_MS:
            case IR_JOIN:
                in.unop.operand = RM(in.unop.operand);
                break;
            case IR_RTCALL:
                for (uint32_t a = 0; a < in.rtcall.nargs; a++) {
                    in.rtcall.args[a] = RM(in.rtcall.args[a]);
                }
                break;
            case IR_NOW_MS:
            case IR_MAP_NEW:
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
                if (in.map_op.map != IR_VAL_NONE) {
                    in.map_op.map = RM(in.map_op.map);
                }
                if (in.map_op.key != IR_VAL_NONE) {
                    in.map_op.key = RM(in.map_op.key);
                }
                if (in.map_op.val != IR_VAL_NONE) {
                    in.map_op.val = RM(in.map_op.val);
                }
                break;
            case IR_LIST_GET:
            case IR_LIST_PUSH:
            case IR_LIST_RESERVE:
            case IR_PTR_STORE:
            case IR_BINOP:
                in.binop.lhs = RM(in.binop.lhs);
                in.binop.rhs = RM(in.binop.rhs);
                break;
            case IR_LIST_SET:
                in.list_set.list = RM(in.list_set.list);
                in.list_set.index = RM(in.list_set.index);
                in.list_set.val = RM(in.list_set.val);
                break;
            case IR_CHECK:
                in.check.operand = RM(in.check.operand);
                break;
            case IR_STORE_SLOT:
                in.slot_op.val = RM(in.slot_op.val);
                break;
            case IR_TUPLE_GET:
            case IR_FIELD_GET:
                in.field_get.base = RM(in.field_get.base);
                break;
            case IR_FIELD_SET:
                in.field_set.val = RM(in.field_set.val);
                break;
            case IR_LIST_NEW: {
                uint32_t start = (uint32_t)fn->args.len;
                uint32_t orig_start = in.list_new.arg_start;
                uint32_t count = in.list_new.arg_count;
                for (uint32_t a = 0; a < count; a++) {
                    ir_val_t av = fn->args.items[orig_start + a];
                    if (!array_push(arena, &fn->args, RM(av))) {
                        *oom = true;
                        return false;
                    }
                }
                in.list_new.arg_start = start;
                break;
            }
            case IR_TUPLE_INIT:
            case IR_STRUCT_INIT: {
                uint32_t start = (uint32_t)fn->args.len;
                uint32_t orig_start = in.struct_init.arg_start;
                uint32_t count = in.struct_init.arg_count;
                for (uint32_t a = 0; a < count; a++) {
                    ir_val_t av = fn->args.items[orig_start + a];
                    if (!array_push(arena, &fn->args, RM(av))) {
                        *oom = true;
                        return false;
                    }
                }
                in.struct_init.arg_start = start;
                break;
            }
            case IR_CALL: {
                if (in.call.env != IR_VAL_NONE) {
                    in.call.env = RM(in.call.env);
                }
                uint32_t start = (uint32_t)fn->args.len;
                uint32_t orig_start = in.call.arg_start;
                uint32_t count = in.call.arg_count;
                for (uint32_t a = 0; a < count; a++) {
                    ir_val_t av = fn->args.items[orig_start + a];
                    if (!array_push(arena, &fn->args, RM(av))) {
                        *oom = true;
                        return false;
                    }
                }
                in.call.arg_start = start;
                break;
            }
            case IR_CLOSURE_NEW: {
                uint32_t start = (uint32_t)fn->args.len;
                uint32_t orig_start = in.closure_new.arg_start;
                uint32_t count = in.closure_new.arg_count;
                for (uint32_t a = 0; a < count; a++) {
                    ir_val_t av = fn->args.items[orig_start + a];
                    if (!array_push(arena, &fn->args, RM(av))) {
                        *oom = true;
                        return false;
                    }
                }
                in.closure_new.arg_start = start;
                break;
            }
            case IR_SPAWN: {
                uint32_t start = (uint32_t)fn->args.len;
                uint32_t orig_start = in.spawn.arg_start;
                uint32_t count = in.spawn.arg_count;
                for (uint32_t a = 0; a < count; a++) {
                    ir_val_t av = fn->args.items[orig_start + a];
                    if (!array_push(arena, &fn->args, RM(av))) {
                        *oom = true;
                        return false;
                    }
                }
                in.spawn.arg_start = start;
                break;
            }
            case IR_CALL_INDIRECT: {
                in.call_indirect.callee = RM(in.call_indirect.callee);
                uint32_t start = (uint32_t)fn->args.len;
                uint32_t orig_start = in.call_indirect.arg_start;
                uint32_t count = in.call_indirect.arg_count;
                for (uint32_t a = 0; a < count; a++) {
                    ir_val_t av = fn->args.items[orig_start + a];
                    if (!array_push(arena, &fn->args, RM(av))) {
                        *oom = true;
                        return false;
                    }
                }
                in.call_indirect.arg_start = start;
                break;
            }
            case IR_STR_BUILD: {
                uint32_t start = (uint32_t)fn->str_parts.len;
                uint32_t orig_start = in.str_build.part_start;
                uint32_t count = in.str_build.part_count;
                for (uint32_t p = 0; p < count; p++) {
                    ir_str_part_t part = fn->str_parts.items[orig_start + p];
                    if (part.is_hole) {
                        part.val = RM(part.val);
                    }
                    if (!array_push(arena, &fn->str_parts, part)) {
                        *oom = true;
                        return false;
                    }
                }
                in.str_build.part_start = start;
                break;
            }
            case IR_STR_LEN:
            case IR_STR_PARSE_INT:
            case IR_STR_PARSE_FLOAT:
                in.unop.operand = RM(in.unop.operand);
                break;
            case IR_STR_GET:
                in.binop.lhs = RM(in.binop.lhs);
                in.binop.rhs = RM(in.binop.rhs);
                break;
            case IR_STR_SLICE:
                in.str_slice.str = RM(in.str_slice.str);
                in.str_slice.start = RM(in.str_slice.start);
                in.str_slice.end = RM(in.str_slice.end);
                break;
            case IR_STR_CASE:
            case IR_STR_REPEAT:
            case IR_STR_JOIN:
                in.str_alloc.a = RM(in.str_alloc.a);
                if (in.str_alloc.b != IR_VAL_NONE) {
                    in.str_alloc.b = RM(in.str_alloc.b);
                }
                break;
            }

            if ((in.op == IR_LIST_GET || in.op == IR_LIST_SET) && is_marked(marks, ob, k)) {
                in.flags |= IR_F_UNCHECKED;
            }

            ir_val_t new_res = bounds_emit_inst(arena, fn, in, yields, oom);
            if (*oom) {
                return false;
            }
            if (yields && orig_res < orig_nvals) {
                val_map[orig_res] = new_res;
            }
        }

        nb.inst_count = (uint32_t)fn->insts.len - nb.first_inst;
        nb.has_term = orig_has_term;
        nb.term = orig_term;
        if (nb.has_term) {
            switch (nb.term.kind) {
            case IR_TERM_BR:
                if (nb.term.target < nblocks && bb_map[nb.term.target] != UINT32_MAX) {
                    nb.term.target = bb_map[nb.term.target];
                }
                break;
            case IR_TERM_COND_BR:
                nb.term.cond = RM(nb.term.cond);
                if (nb.term.target < nblocks && bb_map[nb.term.target] != UINT32_MAX) {
                    nb.term.target = bb_map[nb.term.target];
                }
                if (nb.term.else_bb < nblocks && bb_map[nb.term.else_bb] != UINT32_MAX) {
                    nb.term.else_bb = bb_map[nb.term.else_bb];
                }
                break;
            case IR_TERM_RET:
                if (nb.term.ret_val != IR_VAL_NONE) {
                    nb.term.ret_val = RM(nb.term.ret_val);
                }
                break;
            case IR_TERM_NONE:
            case IR_TERM_UNREACHABLE:
                break;
            }
        }

        if (!array_push(arena, &fn->blocks, nb)) {
            *oom = true;
            return false;
        }
    }

#undef RM

    *fast_entry_out = bb_map[orig_bbs->items[0]];
    return true;
}
