/*
 * ir/inline.c - Small straight-line leaf-function inliner on xo IR.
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

#include <string.h>

static constexpr uint32_t INLINE_MAX_INSTS = 32;

typedef struct leaf_info_t {
    bool eligible;
    uint32_t body_start;
    uint32_t body_end;
    bool *param_readonly;
} leaf_info_t;

static bool analyze_leaf(arena_t *arena, const ir_fn_t *fn, leaf_info_t *out, bool *oom) {
    memset(out, 0, sizeof(*out));
    if (fn->blocks.len != 1 || fn->is_method) {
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
        case IR_ALLOC:
        case IR_LIST_NEW:
        case IR_STR_BUILD:
        case IR_PRINT:
        case IR_SLEEP_MS:
        case IR_NOW_MS:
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

static bool emit_remapped(arena_t *arena, ir_fn_t *caller, ir_inst_t in,
                          const ir_val_t *val_map, uint32_t orig_nvals, bool *oom) {
#define RM(v) ((v) != IR_VAL_NONE && (v) < orig_nvals && val_map[(v)] != IR_VAL_NONE \
                   ? val_map[(v)] : (v))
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
        break;
    case IR_LIST_LEN:
    case IR_RETAIN:
    case IR_RELEASE:
    case IR_PTR_LOAD:
    case IR_UNOP:
    case IR_CAST:
    case IR_PRINT:
    case IR_SLEEP_MS:
        in.unop.operand = RM(in.unop.operand);
        break;
    case IR_NOW_MS:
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
    case IR_STORE_SLOT:
        in.slot_op.val = RM(in.slot_op.val);
        break;
    case IR_FIELD_GET:
        in.field_get.base = RM(in.field_get.base);
        break;
    case IR_FIELD_SET:
        in.field_set.val = RM(in.field_set.val);
        break;
    case IR_LIST_NEW: {
        uint32_t start = (uint32_t)caller->args.len;
        for (uint32_t a = 0; a < in.list_new.arg_count; a++) {
            ir_val_t av = caller->args.items[in.list_new.arg_start + a];
            if (!array_push(arena, &caller->args, RM(av))) {
                *oom = true;
                return false;
            }
        }
        in.list_new.arg_start = start;
        break;
    }
    case IR_STRUCT_INIT: {
        uint32_t start = (uint32_t)caller->args.len;
        for (uint32_t a = 0; a < in.struct_init.arg_count; a++) {
            ir_val_t av = caller->args.items[in.struct_init.arg_start + a];
            if (!array_push(arena, &caller->args, RM(av))) {
                *oom = true;
                return false;
            }
        }
        in.struct_init.arg_start = start;
        break;
    }
    case IR_CALL: {
        uint32_t start = (uint32_t)caller->args.len;
        for (uint32_t a = 0; a < in.call.arg_count; a++) {
            ir_val_t av = caller->args.items[in.call.arg_start + a];
            if (!array_push(arena, &caller->args, RM(av))) {
                *oom = true;
                return false;
            }
        }
        in.call.arg_start = start;
        break;
    }
    case IR_STR_BUILD: {
        uint32_t start = (uint32_t)caller->str_parts.len;
        for (uint32_t p = 0; p < in.str_build.part_count; p++) {
            ir_str_part_t part = caller->str_parts.items[in.str_build.part_start + p];
            if (part.is_hole) {
                part.val = RM(part.val);
            }
            if (!array_push(arena, &caller->str_parts, part)) {
                *oom = true;
                return false;
            }
        }
        in.str_build.part_start = start;
        break;
    }
    }
#undef RM
    if (!array_push(arena, &caller->insts, in)) {
        *oom = true;
        return false;
    }
    return true;
}

static bool inline_block(arena_t *arena, const ir_module_t *mod, ir_fn_t *caller,
                         size_t bb, const leaf_info_t *leaves, bool *did_inline, bool *oom) {
    uint32_t orig_first = caller->blocks.items[bb].first_inst;
    uint32_t orig_count = caller->blocks.items[bb].inst_count;

    /* Quick check: does this block contain any eligible leaf call? */
    bool has_target = false;
    for (uint32_t k = 0; k < orig_count; k++) {
        const ir_inst_t *in = &caller->insts.items[orig_first + k];
        if (in->op == IR_CALL && in->call.target != caller->id &&
            in->call.target < mod->fns.len && leaves[in->call.target].eligible) {
            has_target = true;
            break;
        }
    }
    if (!has_target) {
        return true;
    }
    *did_inline = true;

    uint32_t orig_nvals = caller->nvalues;
    ir_val_t *caller_map = arena_alloc_zeroed(
        arena, (orig_nvals > 0 ? orig_nvals : 1) * sizeof(ir_val_t));
    if (caller_map == nullptr) {
        *oom = true;
        return false;
    }
    for (uint32_t i = 0; i < orig_nvals; i++) {
        caller_map[i] = IR_VAL_NONE;
    }

    /* Rebuild block instructions at the tail of `caller->insts`. */
    uint32_t new_first = (uint32_t)caller->insts.len;
    array_t(uint32_t) scopes = {0};
    uint32_t cur_scope = 0;

    for (uint32_t k = 0; k < orig_count; k++) {
        ir_inst_t in = caller->insts.items[orig_first + k];
        if (in.op == IR_SCOPE_ENTER) {
            if (!array_push(arena, &scopes, in.scope_id)) {
                *oom = true;
                return false;
            }
            cur_scope = in.scope_id;
        } else if (in.op == IR_SCOPE_EXIT && scopes.len > 0) {
            scopes.len--;
            cur_scope = scopes.len > 0 ? scopes.items[scopes.len - 1] : 0;
        }
        if (in.op != IR_CALL || in.call.target == caller->id ||
            in.call.target >= mod->fns.len || !leaves[in.call.target].eligible) {
            if (!emit_remapped(arena, caller, in, caller_map, orig_nvals, oom)) {
                return false;
            }
            continue;
        }

        const ir_fn_t *callee = &mod->fns.items[in.call.target];
        const leaf_info_t *info = &leaves[in.call.target];
        if (in.call.arg_count != callee->nparams) {
            if (!emit_remapped(arena, caller, in, caller_map, orig_nvals, oom)) {
                return false;
            }
            continue;
        }

        /* Resolve caller argument values (applying any prior replacements). */
        ir_val_t *call_args = nullptr;
        if (callee->nparams > 0) {
            call_args = arena_alloc_zeroed(arena, callee->nparams * sizeof(ir_val_t));
            if (call_args == nullptr) {
                *oom = true;
                return false;
            }
            for (uint32_t p = 0; p < callee->nparams; p++) {
                ir_val_t av = caller->args.items[in.call.arg_start + p];
                if (av < orig_nvals && caller_map[av] != IR_VAL_NONE) {
                    av = caller_map[av];
                }
                call_args[p] = av;
            }
        }

        /* Allocate caller slots for callee locals and any writable params. */
        size_t cslots = callee->slots.len;
        ir_slot_id_t *slot_map = nullptr;
        if (cslots > 0) {
            slot_map = arena_alloc_zeroed(arena, cslots * sizeof(ir_slot_id_t));
            if (slot_map == nullptr) {
                *oom = true;
                return false;
            }
            for (size_t s = 0; s < cslots; s++) {
                slot_map[s] = UINT32_MAX;
            }
            for (size_t s = 0; s < cslots; s++) {
                bool is_ro_param = false;
                for (uint32_t p = 0; p < callee->nparams; p++) {
                    if (callee->params[p] == (ir_slot_id_t)s && info->param_readonly[p]) {
                        is_ro_param = true;
                        break;
                    }
                }
                if (is_ro_param || callee->slots.items[s].type == TYPE_NONE) {
                    continue;
                }
                ir_slot_t ns = callee->slots.items[s];
                ns.scope_id = cur_scope;
                ns.alloc_kind = IR_ALLOC_NONE;
                ns.alloc_scope = UINT32_MAX;
                ir_slot_id_t new_id = (ir_slot_id_t)caller->slots.len;
                if (!array_push(arena, &caller->slots, ns)) {
                    *oom = true;
                    return false;
                }
                slot_map[s] = new_id;
            }
        }

        /* Store caller arguments into writable parameter slots. */
        for (uint32_t p = 0; p < callee->nparams; p++) {
            if (info->param_readonly[p]) {
                continue;
            }
            ir_inst_t st = {
                .op = IR_STORE_SLOT,
                .tok_op = TOK_EOF,
                .result = IR_VAL_NONE,
                .type = TYPE_UNIT,
                .aux_type = TYPE_NONE,
                .slot_op = {.slot = slot_map[callee->params[p]], .val = call_args[p]},
            };
            if (!array_push(arena, &caller->insts, st)) {
                *oom = true;
                return false;
            }
        }

        /* Splice callee body instructions with fresh value IDs and substituted params. */
        uint32_t cnvals = callee->nvalues;
        ir_val_t *callee_map = arena_alloc_zeroed(
            arena, (cnvals > 0 ? cnvals : 1) * sizeof(ir_val_t));
        if (callee_map == nullptr) {
            *oom = true;
            return false;
        }
        for (uint32_t i = 0; i < cnvals; i++) {
            callee_map[i] = IR_VAL_NONE;
        }

        for (uint32_t ck = info->body_start; ck < info->body_end; ck++) {
            ir_inst_t cin = callee->insts.items[ck];
            ir_val_t cres = cin.result;

            /* Substitute loads of read-only parameters directly with caller args. */
            if (cin.op == IR_LOAD_SLOT) {
                bool subbed = false;
                for (uint32_t p = 0; p < callee->nparams; p++) {
                    if (callee->params[p] == cin.slot_op.slot && info->param_readonly[p]) {
                        if (cres < cnvals) {
                            callee_map[cres] = call_args[p];
                        }
                        subbed = true;
                        break;
                    }
                }
                if (subbed) {
                    continue;
                }
                cin.slot_op.slot = slot_map[cin.slot_op.slot];
            } else if (cin.op == IR_STORE_SLOT || cin.op == IR_FIELD_SET) {
                cin.slot_op.slot = slot_map[cin.slot_op.slot];
            }

            if (cres != IR_VAL_NONE) {
                cin.result = caller->nvalues++;
                if (cres < cnvals) {
                    callee_map[cres] = cin.result;
                }
            }
            if (cin.op == IR_FIELD_SET) {
                uint32_t start = (uint32_t)caller->field_paths.len;
                for (uint32_t p = 0; p < cin.field_set.path_len; p++) {
                    uint32_t idx = callee->field_paths.items[cin.field_set.path_start + p];
                    if (!array_push(arena, &caller->field_paths, idx)) {
                        *oom = true;
                        return false;
                    }
                }
                cin.field_set.path_start = start;
            }
            if (cin.op == IR_STRUCT_INIT && cin.struct_init.arg_count > 0) {
                uint32_t start = (uint32_t)caller->args.len;
                for (uint32_t a = 0; a < cin.struct_init.arg_count; a++) {
                    ir_val_t av = callee->args.items[cin.struct_init.arg_start + a];
                    if (av < cnvals && callee_map[av] != IR_VAL_NONE) {
                        av = callee_map[av];
                    }
                    if (!array_push(arena, &caller->args, av)) {
                        *oom = true;
                        return false;
                    }
                }
                cin.struct_init.arg_start = start;
            } else {
                if (!emit_remapped(arena, caller, cin, callee_map, cnvals, oom)) {
                    return false;
                }
                continue;
            }
            if (!array_push(arena, &caller->insts, cin)) {
                *oom = true;
                return false;
            }
        }

        /* Map the original call result to the callee's return value (or const.unit). */
        if (in.result != IR_VAL_NONE && in.result < orig_nvals) {
            ir_val_t rv = callee->blocks.items[0].term.ret_val;
            if (rv != IR_VAL_NONE && rv < cnvals && callee_map[rv] != IR_VAL_NONE) {
                caller_map[in.result] = callee_map[rv];
            } else {
                ir_val_t u = caller->nvalues++;
                ir_inst_t unit_in = {
                    .op = IR_CONST_UNIT,
                    .tok_op = TOK_EOF,
                    .result = u,
                    .type = TYPE_UNIT,
                    .aux_type = TYPE_NONE,
                };
                if (!array_push(arena, &caller->insts, unit_in)) {
                    *oom = true;
                    return false;
                }
                caller_map[in.result] = u;
            }
        }
    }

    ir_block_t *blk = &caller->blocks.items[bb];
    blk->first_inst = new_first;
    blk->inst_count = (uint32_t)caller->insts.len - new_first;
    if (blk->has_term) {
        if (blk->term.kind == IR_TERM_COND_BR && blk->term.cond < orig_nvals &&
            caller_map[blk->term.cond] != IR_VAL_NONE) {
            blk->term.cond = caller_map[blk->term.cond];
        } else if (blk->term.kind == IR_TERM_RET && blk->term.ret_val != IR_VAL_NONE &&
                   blk->term.ret_val < orig_nvals &&
                   caller_map[blk->term.ret_val] != IR_VAL_NONE) {
            blk->term.ret_val = caller_map[blk->term.ret_val];
        }
    }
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
                break;
            case IR_LIST_LEN:
            case IR_RETAIN:
            case IR_RELEASE:
            case IR_PTR_LOAD:
            case IR_UNOP:
            case IR_CAST:
            case IR_PRINT:
            case IR_SLEEP_MS:
                in->unop.operand = RM(in->unop.operand);
                break;
            case IR_NOW_MS:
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
            case IR_STORE_SLOT:
                in->slot_op.val = RM(in->slot_op.val);
                break;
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
            case IR_STRUCT_INIT:
                for (uint32_t a = 0; a < in->struct_init.arg_count; a++) {
                    ir_val_t *av = &fn->args.items[in->struct_init.arg_start + a];
                    *av = RM(*av);
                }
                break;
            case IR_CALL:
                for (uint32_t a = 0; a < in->call.arg_count; a++) {
                    ir_val_t *av = &fn->args.items[in->call.arg_start + a];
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
        if (!analyze_leaf(mod->arena, &mod->fns.items[f], &leaves[f], &oom)) {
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
