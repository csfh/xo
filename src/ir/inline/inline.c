/*
 * ir/inline/inline.c - Small straight-line leaf-function inliner on xo IR.
 *
 * Eligibility criteria for a callee (strictly conservative for soundness):
 *   - Not recursive (`callee->id != caller->id`)
 *   - Single basic block (`blocks.len == 1`) ending in `IR_TERM_RET`
 *   - Small (`inst_count <= INLINE_MAX_INSTS`)
 *   - At most one balanced outer lexical scope (`scope.enter S` ... `scope.exit S`)
 *   - No calls, allocations, region markers, prints, or RC retain/release ops
 *   - No `IR_LIST_NEW` / `IR_STRUCT_INIT` / `IR_STR_BUILD` (already excluded)
 *
 * Read-only parameter slots are substituted directly with the caller's argument
 * `ir_val_t` so subsequent passes (notably `bounds/range.c`) can trace list and
 * index operands straight back to the caller's frame slots.
 */

#include "ir/inline.h"
#include "ir/inline/internal.h"

#include <string.h>

bool inline_analyze_leaf(arena_t *arena, const ir_fn_t *fn, leaf_info_t *out, bool *oom) {
    memset(out, 0, sizeof(*out));
    if (fn->blocks.len != 1 || fn->is_method || fn->is_task || fn->ncaptures > 0) {
        return true;
    }
    const ir_block_t *blk = &fn->blocks.items[0];
    if (!blk->has_term || blk->term.kind != IR_TERM_RET || blk->inst_count > INLINE_MAX_INSTS) {
        return true;
    }

    uint32_t start = 0;
    uint32_t end = blk->inst_count;
    if (end >= 2) {
        const ir_inst_t *first = &fn->insts.items[blk->first_inst];
        const ir_inst_t *last = &fn->insts.items[blk->first_inst + end - 1];
        if (first->op == IR_SCOPE_ENTER && last->op == IR_SCOPE_EXIT &&
            first->scope_id == last->scope_id) {
            start = 1;
            end = end - 1;
        }
    }

    bool has_list_access = false;
    for (uint32_t k = start; k < end; k++) {
        const ir_inst_t *in = &fn->insts.items[blk->first_inst + k];
        switch (in->op) {
        case IR_LIST_GET:
        case IR_LIST_SET:
            has_list_access = true;
            break;
        case IR_CALL:
        case IR_CLOSURE_NEW:
        case IR_CALL_INDIRECT:
        case IR_SPAWN:
        case IR_JOIN:
        case IR_JOIN_FRAME_ENTER:
        case IR_JOIN_FRAME_EXIT:
        case IR_UNION_WRAP:
        case IR_UNION_TAG:
        case IR_UNION_UNWRAP:
        case IR_ALLOC:
        case IR_LIST_NEW:
        case IR_MAP_NEW:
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
        case IR_STR_BUILD:
        case IR_STR_LEN:
        case IR_STR_GET:
        case IR_STR_SLICE:
        case IR_STR_CASE:
        case IR_STR_REPEAT:
        case IR_STR_JOIN:
        case IR_STR_PARSE_INT:
        case IR_STR_PARSE_FLOAT:
        case IR_CHECK:
        case IR_PRINT:
        case IR_SLEEP_MS:
        case IR_NOW_MS:
        case IR_RTCALL:
        case IR_RETAIN:
        case IR_RELEASE:
        case IR_RELEASE_SLOT:
        case IR_SCOPE_ENTER:
        case IR_SCOPE_EXIT:
        case IR_REGION_ENTER:
        case IR_REGION_EXIT:
            return true;
        default:
            break;
        }
    }
    if (!has_list_access) {
        return true;
    }

    bool *ro = nullptr;
    if (fn->nparams > 0) {
        ro = arena_alloc_zeroed(arena, fn->nparams * sizeof(bool));
        if (ro == nullptr) {
            *oom = true;
            return false;
        }
        for (uint32_t p = 0; p < fn->nparams; p++) {
            ro[p] = true;
        }
        for (uint32_t k = start; k < end; k++) {
            const ir_inst_t *in = &fn->insts.items[blk->first_inst + k];
            if (in->op != IR_STORE_SLOT && in->op != IR_FIELD_SET) {
                continue;
            }
            for (uint32_t p = 0; p < fn->nparams; p++) {
                if (in->slot_op.slot == fn->params[p]) {
                    ro[p] = false;
                }
            }
        }
    }

    out->eligible = true;
    out->body_start = blk->first_inst + start;
    out->body_end = blk->first_inst + end;
    out->param_readonly = ro;
    return true;
}

/*
 * Re-numbers value IDs across every block of `fn` densely from `0..next-1`
 * after inlining drops dead `call` / `load` results.
 */
static bool compact_values(arena_t *arena, ir_fn_t *fn, bool *oom) {
    uint32_t old_n = fn->nvalues;
    ir_val_t *map = arena_alloc_zeroed(arena, (old_n > 0 ? old_n : 1) * sizeof(ir_val_t));
    if (map == nullptr) {
        *oom = true;
        return false;
    }
    for (uint32_t i = 0; i < old_n; i++) {
        map[i] = IR_VAL_NONE;
    }

#define RM(v) ((v) != IR_VAL_NONE && (v) < old_n && map[(v)] != IR_VAL_NONE ? map[(v)] : (v))

    uint32_t next = 0;
    for (size_t b = 0; b < fn->blocks.len; b++) {
        ir_block_t *blk = &fn->blocks.items[b];
        for (uint32_t k = 0; k < blk->inst_count; k++) {
            ir_inst_t *in = &fn->insts.items[blk->first_inst + k];
            switch (in->op) {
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
                in->union_op.operand = RM(in->union_op.operand);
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
                in->unop.operand = RM(in->unop.operand);
                break;
            case IR_RTCALL:
                for (uint32_t a = 0; a < in->rtcall.nargs; a++) {
                    in->rtcall.args[a] = RM(in->rtcall.args[a]);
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
                if (in->map_op.map != IR_VAL_NONE) {
                    in->map_op.map = RM(in->map_op.map);
                }
                if (in->map_op.key != IR_VAL_NONE) {
                    in->map_op.key = RM(in->map_op.key);
                }
                if (in->map_op.val != IR_VAL_NONE) {
                    in->map_op.val = RM(in->map_op.val);
                }
                break;
            case IR_LIST_GET:
            case IR_LIST_PUSH:
            case IR_LIST_RESERVE:
            case IR_PTR_STORE:
            case IR_BINOP:
                in->binop.lhs = RM(in->binop.lhs);
                in->binop.rhs = RM(in->binop.rhs);
                break;
            case IR_LIST_SET:
                in->list_set.list = RM(in->list_set.list);
                in->list_set.index = RM(in->list_set.index);
                in->list_set.val = RM(in->list_set.val);
                break;
            case IR_CHECK:
                in->check.operand = RM(in->check.operand);
                break;
            case IR_STORE_SLOT:
                in->slot_op.val = RM(in->slot_op.val);
                break;
            case IR_TUPLE_GET:
            case IR_FIELD_GET:
                in->field_get.base = RM(in->field_get.base);
                break;
            case IR_FIELD_SET:
                in->field_set.val = RM(in->field_set.val);
                break;
            case IR_LIST_NEW:
                for (uint32_t a = 0; a < in->list_new.arg_count; a++) {
                    ir_val_t *av = &fn->args.items[in->list_new.arg_start + a];
                    *av = RM(*av);
                }
                break;
            case IR_TUPLE_INIT:
            case IR_STRUCT_INIT:
                for (uint32_t a = 0; a < in->struct_init.arg_count; a++) {
                    ir_val_t *av = &fn->args.items[in->struct_init.arg_start + a];
                    *av = RM(*av);
                }
                break;
            case IR_CALL:
                if (in->call.env != IR_VAL_NONE) {
                    in->call.env = RM(in->call.env);
                }
                for (uint32_t a = 0; a < in->call.arg_count; a++) {
                    ir_val_t *av = &fn->args.items[in->call.arg_start + a];
                    *av = RM(*av);
                }
                break;
            case IR_CLOSURE_NEW:
                for (uint32_t a = 0; a < in->closure_new.arg_count; a++) {
                    ir_val_t *av = &fn->args.items[in->closure_new.arg_start + a];
                    *av = RM(*av);
                }
                break;
            case IR_SPAWN:
                for (uint32_t a = 0; a < in->spawn.arg_count; a++) {
                    ir_val_t *av = &fn->args.items[in->spawn.arg_start + a];
                    *av = RM(*av);
                }
                break;
            case IR_CALL_INDIRECT:
                in->call_indirect.callee = RM(in->call_indirect.callee);
                for (uint32_t a = 0; a < in->call_indirect.arg_count; a++) {
                    ir_val_t *av = &fn->args.items[in->call_indirect.arg_start + a];
                    *av = RM(*av);
                }
                break;
            case IR_STR_BUILD:
                for (uint32_t p = 0; p < in->str_build.part_count; p++) {
                    ir_str_part_t *part = &fn->str_parts.items[in->str_build.part_start + p];
                    if (part->is_hole) {
                        part->val = RM(part->val);
                    }
                }
                break;
            case IR_STR_LEN:
            case IR_STR_PARSE_INT:
            case IR_STR_PARSE_FLOAT:
                in->unop.operand = RM(in->unop.operand);
                break;
            case IR_STR_GET:
                in->binop.lhs = RM(in->binop.lhs);
                in->binop.rhs = RM(in->binop.rhs);
                break;
            case IR_STR_SLICE:
                in->str_slice.str = RM(in->str_slice.str);
                in->str_slice.start = RM(in->str_slice.start);
                in->str_slice.end = RM(in->str_slice.end);
                break;
            case IR_STR_CASE:
            case IR_STR_REPEAT:
            case IR_STR_JOIN:
                in->str_alloc.a = RM(in->str_alloc.a);
                if (in->str_alloc.b != IR_VAL_NONE) {
                    in->str_alloc.b = RM(in->str_alloc.b);
                }
                break;
            }
            if (in->result != IR_VAL_NONE) {
                if (in->result < old_n) {
                    map[in->result] = next;
                }
                in->result = next++;
            }
        }
        if (blk->has_term) {
            if (blk->term.kind == IR_TERM_COND_BR) {
                blk->term.cond = RM(blk->term.cond);
            } else if (blk->term.kind == IR_TERM_RET && blk->term.ret_val != IR_VAL_NONE) {
                blk->term.ret_val = RM(blk->term.ret_val);
            }
        }
    }
#undef RM
    fn->nvalues = next;
    return true;
}

bool ir_inline_leaves(ir_module_t *mod) {
    if (mod == nullptr || !mod->ok || mod->oom || mod->arena == nullptr) {
        return false;
    }
    if (mod->fns.len == 0) {
        return true;
    }
    leaf_info_t *leaves = arena_alloc_zeroed(mod->arena, mod->fns.len * sizeof(leaf_info_t));
    if (leaves == nullptr) {
        mod->oom = true;
        return false;
    }
    bool oom = false;
    for (size_t f = 0; f < mod->fns.len; f++) {
        if (!inline_analyze_leaf(mod->arena, &mod->fns.items[f], &leaves[f], &oom)) {
            if (oom) {
                mod->oom = true;
            }
            return false;
        }
    }
    for (size_t f = 0; f < mod->fns.len; f++) {
        ir_fn_t *caller = &mod->fns.items[f];
        bool did_inline = false;
        for (size_t bb = 0; bb < caller->blocks.len; bb++) {
            if (!inline_block(mod->arena, mod, caller, bb, leaves, &did_inline, &oom)) {
                if (oom) {
                    mod->oom = true;
                }
                return false;
            }
        }
        if (did_inline && !compact_values(mod->arena, caller, &oom)) {
            if (oom) {
                mod->oom = true;
            }
            return false;
        }
    }
    return true;
}
