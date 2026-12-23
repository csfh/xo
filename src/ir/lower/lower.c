/*
 * ir/lower/lower.c - Lowering checked xo AST (`check_t`) into typed xo IR.
 *
 * Structure
 * ---------
 * 1. String pool interning (deduplicated byte slices, first-appearance order).
 * 2. Per-function block/instruction builders (instructions accumulate per block
 *    during lowering so switching between CFG targets never interleaves ranges,
 *    then reachable blocks are compacted and flattened into `ir_fn_t.insts`).
 * 3. Compile-time constant expression lowering (for `#` constants and shape
 *    field defaults, mirroring types/check.c).
 * 4. Expression lowering (literals, unary `-` folding, binary ops, short-
 *    circuit `&&`/`||` via temporary bool slots, casts, shapes, fields,
 *    receivers, calls, builtin `print`).
 * 5. Statement and control-flow lowering (bindings, assignments, `?`/`:` chains,
 *    `*` loops with `<`/`>`, `|` matches, `^` returns, lexical scope markers).
 */


#include "ir/lower/internal.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "modules/loader.h"

void lw_finalize_fn(lower_t *l) {
    uint32_t n = (uint32_t)l->blocks.len;
    if (n == 0) {
        return;
    }
    bool *reach = arena_alloc_zeroed(l->arena, n * sizeof *reach);
    ir_block_id_t *queue = arena_alloc(l->arena, n * sizeof *queue);
    ir_block_id_t *remap = arena_alloc(l->arena, n * sizeof *remap);
    if (reach == nullptr || queue == nullptr || remap == nullptr) {
        l->oom = true;
        return;
    }
    for (uint32_t i = 0; i < n; i++) {
        remap[i] = UINT32_MAX;
    }
    reach[0] = true;
    uint32_t head = 0;
    uint32_t tail = 0;
    queue[tail++] = 0;
    while (head < tail) {
        ir_block_id_t b = queue[head++];
        const blk_build_t *bb = &l->blocks.items[b];
        if (!bb->has_term) {
            continue;
        }
        if (bb->term.kind == IR_TERM_BR) {
            if (bb->term.target < n && !reach[bb->term.target]) {
                reach[bb->term.target] = true;
                queue[tail++] = bb->term.target;
            }
        } else if (bb->term.kind == IR_TERM_COND_BR) {
            if (bb->term.target < n && !reach[bb->term.target]) {
                reach[bb->term.target] = true;
                queue[tail++] = bb->term.target;
            }
            if (bb->term.else_bb < n && !reach[bb->term.else_bb]) {
                reach[bb->term.else_bb] = true;
                queue[tail++] = bb->term.else_bb;
            }
        }
    }

    uint32_t next_id = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (reach[i]) {
            remap[i] = next_id++;
        } else if (l->blocks.items[i].insts.len > 0) {
            /* Keep any block that unexpectedly defined values so nvalues stays consistent. */
            reach[i] = true;
            remap[i] = next_id++;
        }
    }

    for (uint32_t i = 0; i < n; i++) {
        if (!reach[i]) {
            continue;
        }
        blk_build_t *src = &l->blocks.items[i];
        uint32_t first_inst = (uint32_t)l->fn->insts.len;
        for (size_t k = 0; k < src->insts.len; k++) {
            if (!array_push(l->arena, &l->fn->insts, src->insts.items[k])) {
                l->oom = true;
                return;
            }
        }
        ir_term_t term = src->term;
        if (term.kind == IR_TERM_BR && term.target < n && remap[term.target] != UINT32_MAX) {
            term.target = remap[term.target];
        } else if (term.kind == IR_TERM_COND_BR) {
            if (term.target < n && remap[term.target] != UINT32_MAX) {
                term.target = remap[term.target];
            }
            if (term.else_bb < n && remap[term.else_bb] != UINT32_MAX) {
                term.else_bb = remap[term.else_bb];
            }
        }
        ir_block_t out = {
            .label = src->label,
            .first_inst = first_inst,
            .inst_count = (uint32_t)src->insts.len,
            .term = term,
            .has_term = src->has_term,
        };
        if (!array_push(l->arena, &l->fn->blocks, out)) {
            l->oom = true;
            return;
        }
    }

    for (size_t i = 0; i < l->fn->loops.len; i++) {
        ir_loop_t *loop = &l->fn->loops.items[i];
        if (loop->header < n && remap[loop->header] != UINT32_MAX) {
            loop->header = remap[loop->header];
        }
    }
}

/* Builds display name for a function or method instance. */
static str_t make_fn_name(const fn_info_t *info, instance_id_t id) {
    if (id == 0) {
        return (str_t){.ptr = "<main>", .len = 6};
    }
    return info->name;
}

static void lower_fn(lower_t *l, const fn_instance_t *inst, ir_fn_t *fn) {
    const fn_info_t *info = &l->check->names.fns.items[inst->fn_info];
    l->inst = inst;
    l->info = info;
    l->fn = fn;
    l->is_main = inst->id == 0;
    l->blocks = (blk_build_array_t){0};
    l->defs = (val_def_array_t){0};
    l->scope_stack.len = 0;
    l->loops.len = 0;
    l->effects.len = 0;
    l->cap_snaps.len = 0;
    l->next_join_frame = 0;
    l->node = NODE_NONE;
    l->in_post = false;
    l->use_entry = false;
    l->result_slot = UINT32_MAX;
    l->entry_slots = nullptr;

    fn->id = inst->id;
    fn->node = l->is_main ? NODE_NONE : info->node;
    fn->name = make_fn_name(info, inst->id);
    fn->return_type = inst->return_type;
    fn->has_err_return = inst->has_err_return;
    fn->is_method = info->is_method;
    fn->is_task = info->is_task;
    fn->is_task_call_wrapper = false;
    fn->has_unjoined_err_children = inst->has_unjoined_err_children;
    fn->task_ok_type = info->is_task ? inst->ok_type : TYPE_NONE;
    fn->task_err_type = info->is_task ? inst->err_type : TYPE_NONE;
    fn->shape = info->shape;
    fn->falls_off = info->falls_off;
    fn->recv_slot = UINT32_MAX;

    /* Populate declared frame slots. */
    if (inst->nslots > 0) {
        if (!array_reserve(l->arena, &fn->slots, inst->nslots)) {
            l->oom = true;
            return;
        }
        for (uint32_t s = 0; s < inst->nslots; s++) {
            ir_slot_t sl = {
                .type = inst->slot_types[s],
                .scope_id = UINT32_MAX,
                .kind = BIND_DOLLAR,
                .alloc_kind = IR_ALLOC_NONE,
                .alloc_scope = UINT32_MAX,
            };
            (void)array_push(l->arena, &fn->slots, sl);
        }
        for (size_t i = 0; i < l->check->names.symbols.len; i++) {
            const symbol_t *sym = &l->check->names.symbols.items[i];
            if (sym->fn != inst->key.fn.node || sym->slot.index >= inst->nslots) {
                continue;
            }
            ir_slot_t *sl = &fn->slots.items[sym->slot.index];
            sl->scope_id = sym->slot.scope;
            sl->name = sym->name;
            sl->kind = sym->kind;
            sl->is_receiver = info->is_method && (symbol_id_t)i == info->recv_sym;
            if (sl->is_receiver) {
                fn->recv_slot = sym->slot.index;
            }
        }
    }

    /*
     * Record parameter slots in ABI order (receiver first for methods).
     * When a parameter's local slot was widened by a reassignment in the body
     * (e.g. `fn#N` -> `TYPE_KIND_CLOSURE`, or shape -> `TYPE_KIND_UNION`),
     * keep the ABI parameter slot at `inst->key.args[p]` and initialize the
     * widened local slot at function entry.
     */
    typedef struct widened_param_t {
        ir_slot_id_t abi_slot;
        ir_slot_id_t local_slot;
        node_id_t pnode;
        type_id_t abi_ty;
        type_id_t local_ty;
    } widened_param_t;
    widened_param_t *widened = nullptr;
    uint32_t nwidened = 0;

    node_id_t body_id = l->is_main ? 0 : info->body;
    uint32_t body_scope = body_id < l->check->ast->nodes.len
                              ? l->check->names.scope_of[body_id]
                              : UINT32_MAX;

    if (!l->is_main && inst->key.nargs > 0) {
        fn->params = arena_alloc(l->arena, inst->key.nargs * sizeof *fn->params);
        if (fn->params == nullptr) {
            l->oom = true;
            return;
        }
        uint32_t p = 0;
        if (info->is_method && info->recv_sym != SYMBOL_NONE) {
            fn->params[p++] = l->check->names.symbols.items[info->recv_sym].slot.index;
        }
        node_list_t pnodes = ast_kids(l->check->ast, info->node);
        for (uint32_t i = 0; i < pnodes.len && p < inst->key.nargs; i++) {
            symbol_id_t sym_id = l->check->names.symbol_of[pnodes.items[i]];
            if (sym_id == SYMBOL_NONE) {
                continue;
            }
            ir_slot_id_t local_slot = l->check->names.symbols.items[sym_id].slot.index;
            type_id_t abi_ty = inst->key.args[p];
            type_id_t local_ty =
                local_slot < inst->nslots ? inst->slot_types[local_slot] : abi_ty;
            if (abi_ty != local_ty &&
                (type_is_closure(&l->check->types, local_ty) ||
                 type_is_union(&l->check->types, local_ty))) {
                ir_slot_t abi_sl = {
                    .type = abi_ty,
                    .scope_id = body_scope,
                    .kind = BIND_PARAM,
                    .alloc_kind = IR_ALLOC_NONE,
                    .alloc_scope = UINT32_MAX,
                };
                ir_slot_id_t abi_slot = (ir_slot_id_t)fn->slots.len;
                if (!array_push(l->arena, &fn->slots, abi_sl)) {
                    l->oom = true;
                    return;
                }
                fn->slots.items[local_slot].kind = BIND_TILDE;
                fn->params[p++] = abi_slot;
                if (widened == nullptr) {
                    widened = arena_alloc(l->arena, inst->key.nargs * sizeof *widened);
                    if (widened == nullptr) {
                        l->oom = true;
                        return;
                    }
                }
                widened[nwidened++] = (widened_param_t){
                    .abi_slot = abi_slot,
                    .local_slot = local_slot,
                    .pnode = pnodes.items[i],
                    .abi_ty = abi_ty,
                    .local_ty = local_ty,
                };
            } else {
                fn->params[p++] = local_slot;
            }
        }
        fn->nparams = p;
    }

    /* Record capture slots in fn_info_t.captures order. */
    if (!l->is_main && info->captures.len > 0) {
        fn->captures = arena_alloc(l->arena, info->captures.len * sizeof *fn->captures);
        if (fn->captures == nullptr) {
            l->oom = true;
            return;
        }
        for (size_t i = 0; i < info->captures.len; i++) {
            fn->captures[i] = info->captures.items[i].slot_index;
        }
        fn->ncaptures = (uint32_t)info->captures.len;
    }

    l->cur_bb = lw_new_block(l, "entry");
    bool pushed = false;
    if (body_scope != UINT32_MAX) {
        if (!array_push(l->arena, &l->scope_stack, body_scope)) {
            l->oom = true;
            return;
        }
        lw_emit_scope_enter(l, body_scope);
        pushed = true;
    }
    for (uint32_t w = 0; w < nwidened; w++) {
        widened_param_t wp = widened[w];
        l->node = wp.pnode;
        if (type_is_closure(&l->check->types, wp.local_ty) &&
            type_fn_node(&l->check->types, wp.abi_ty) != NODE_NONE) {
            instance_id_t target = lw_cur_call_target(l, wp.pnode);
            if (target == INSTANCE_NONE || target >= l->check->instances.len) {
                lw_fail(l, "missing closure target for parameter node #%" PRIu32
                           " in instance %" PRIu32,
                        wp.pnode, inst->id);
                return;
            }
            ir_val_t cv = lw_emit_closure_new_for(l, target, wp.local_ty);
            lw_emit_store_slot(l, wp.local_slot, cv);
        } else if (type_is_union(&l->check->types, wp.local_ty)) {
            ir_val_t raw = lw_emit_load_slot(l, wp.abi_slot, wp.abi_ty);
            ir_val_t wrapped = lw_maybe_wrap_sum(l, raw, wp.abi_ty, wp.local_ty);
            lw_emit_store_slot(l, wp.local_slot, wrapped);
        }
    }
    const ast_node_t *self_node = ast_get(l->check->ast, info->node);
    if (!l->is_main && self_node != nullptr && self_node->kind == AST_CONTRACT) {
        /* A shape invariant's method: its body is the clause. */
        l->node = info->node;
        ir_val_t v = lw_lower_expr(l, self_node->a);
        if (pushed) {
            lw_emit_scope_exit(l, body_scope);
            l->scope_stack.len--;
        }
        lw_emit_ret(l, v);
        lw_finalize_fn(l);
        return;
    }
    lw_lower_entry_contracts(l);
    if (l->is_main && l->check->names.mods != nullptr) {
        const module_graph_t *mods = l->check->names.mods;
        for (uint32_t ti = 0; ti < mods->ntopo && !l->oom && l->error == nullptr; ti++) {
            module_id_t mi = mods->topo_order[ti];
            const xo_module_t *mod = &mods->modules.items[mi];
            if (mod->is_entry || mod->is_virtual_runtime) {
                continue;
            }
            lw_lower_stmts(l, mod->file_node);
            if (lw_cur_terminated(l)) {
                break;
            }
        }
    }
    if (!lw_cur_terminated(l)) {
        lw_lower_stmts(l, body_id);
    }
    if (l->oom || l->error != nullptr) {
        return;
    }

    if (!lw_cur_terminated(l)) {
        if (inst->return_type == TYPE_UNIT) {
            (void)lw_lower_postconditions(l, IR_VAL_NONE, TYPE_UNIT, false);
            if (pushed) {
                lw_emit_scope_exit(l, body_scope);
            }
            lw_emit_ret(l, IR_VAL_NONE);
        } else if (!l->is_main && inst->is_option &&
                   type_is_option(&l->check->types, inst->return_type)) {
            /* Option-shaped function falling off the end returns `none`. */
            ir_inst_t u = {.op = IR_CONST_UNIT, .tok_op = TOK_EOF, .type = TYPE_UNIT,
                           .aux_type = TYPE_NONE};
            ir_val_t unit_v = lw_emit_inst(l, u, true);
            ir_val_t wrapped = lw_emit_union_wrap(l, unit_v, TYPE_UNIT, inst->return_type, 1);
            if (pushed) {
                lw_emit_scope_exit(l, body_scope);
            }
            lw_emit_ret(l, wrapped);
        } else if (!l->is_main && inst->has_err_return &&
                   type_is_result(&l->check->types, inst->return_type) &&
                   type_is_option(&l->check->types,
                                  type_result_sig(&l->check->types, inst->return_type)->ok) &&
                   inst->is_option) {
            /* Result-of-option function falling off the end returns `ok(none)`. */
            type_id_t opt_ty = type_result_sig(&l->check->types, inst->return_type)->ok;
            ir_inst_t u = {.op = IR_CONST_UNIT, .tok_op = TOK_EOF, .type = TYPE_UNIT,
                           .aux_type = TYPE_NONE};
            ir_val_t unit_v = lw_emit_inst(l, u, true);
            ir_val_t none_v = lw_emit_union_wrap(l, unit_v, TYPE_UNIT, opt_ty, 1);
            ir_val_t wrapped = lw_emit_union_wrap(l, none_v, opt_ty, inst->return_type, 0);
            if (pushed) {
                lw_emit_scope_exit(l, body_scope);
            }
            lw_emit_ret(l, wrapped);
        } else if (!l->is_main && inst->has_err_return &&
                   type_is_result(&l->check->types, inst->return_type) &&
                   (type_result_sig(&l->check->types, inst->return_type)->ok == TYPE_UNIT ||
                    (info->is_task &&
                     type_is_union(&l->check->types,
                                   type_result_sig(&l->check->types, inst->return_type)->ok)))) {
            type_id_t ok_ty = type_result_sig(&l->check->types, inst->return_type)->ok;
            (void)lw_lower_postconditions(l, IR_VAL_NONE, TYPE_UNIT, false);
            ir_inst_t u = {.op = IR_CONST_UNIT, .tok_op = TOK_EOF, .type = TYPE_UNIT,
                           .aux_type = TYPE_NONE};
            ir_val_t unit_v = lw_emit_inst(l, u, true);
            ir_val_t ok_v = lw_maybe_wrap_sum(l, unit_v, TYPE_UNIT, ok_ty);
            ir_val_t wrapped = lw_emit_union_wrap(l, ok_v, ok_ty, inst->return_type, 0);
            if (pushed) {
                lw_emit_scope_exit(l, body_scope);
            }
            lw_emit_ret(l, wrapped);
        } else if (info->is_task && type_is_union(&l->check->types, inst->return_type)) {
            /* Infallible task with a union return type containing `unit`. */
            ir_inst_t u = {.op = IR_CONST_UNIT, .tok_op = TOK_EOF, .type = TYPE_UNIT,
                           .aux_type = TYPE_NONE};
            ir_val_t unit_v = lw_emit_inst(l, u, true);
            ir_val_t wrapped = lw_maybe_wrap_sum(l, unit_v, TYPE_UNIT, inst->return_type);
            if (pushed) {
                lw_emit_scope_exit(l, body_scope);
            }
            lw_emit_ret(l, wrapped);
        } else if (info->is_method && info->falls_off && info->recv_sym != SYMBOL_NONE) {
            /* Plain method falling off the end returns its receiver `.` before leaving scope. */
            ir_val_t self = lw_load_receiver(l, info->shape);
            self = lw_lower_postconditions(l, self, inst->return_type, false);
            if (pushed) {
                lw_emit_scope_exit(l, body_scope);
            }
            lw_emit_ret(l, self);
        } else {
            if (pushed) {
                lw_emit_scope_exit(l, body_scope);
            }
            lw_emit_unreachable(l);
        }
    }
    if (pushed) {
        l->scope_stack.len--;
    }

    lw_finalize_fn(l);
}

ir_module_t ir_lower(arena_t *arena, const check_t *check) {
    ir_module_t mod = {0};
    if (arena == nullptr || check == nullptr || check->oom || check->has_errors ||
        check->instances.len == 0) {
        if (arena != nullptr) {
            mod.error = "cannot lower an unchecked or erroneous program";
        }
        return mod;
    }

    type_table_t *types_copy = arena_new(arena, type_table_t);
    shape_info_array_t *shapes_copy = arena_new(arena, shape_info_array_t);
    if (types_copy == nullptr || shapes_copy == nullptr) {
        mod.oom = true;
        return mod;
    }
    *types_copy = check->types;
    *shapes_copy = check->names.shapes;

    mod.arena = arena;
    mod.types = types_copy;
    mod.shapes = shapes_copy;
    mod.shape_field_types = check->shape_field_types;
    map_init(&mod.str_map, arena);

    uint32_t ncap_fns = 0;
    for (size_t i = 0; i < check->names.fns.len; i++) {
        if (check->names.fns.items[i].captures.len > 0) {
            ncap_fns++;
        }
    }
    if (ncap_fns > 0) {
        node_id_t *cap_nodes = arena_alloc(arena, ncap_fns * sizeof *cap_nodes);
        if (cap_nodes == nullptr) {
            mod.oom = true;
            return mod;
        }
        uint32_t k = 0;
        for (size_t i = 0; i < check->names.fns.len; i++) {
            if (check->names.fns.items[i].captures.len > 0) {
                cap_nodes[k++] = check->names.fns.items[i].node;
            }
        }
        mod.cap_fn_nodes = cap_nodes;
        mod.n_cap_fn_nodes = ncap_fns;
    }

    size_t ninst = check->instances.len;
    if (!array_reserve(arena, &mod.fns, ninst)) {
        mod.oom = true;
        return mod;
    }
    for (size_t i = 0; i < ninst; i++) {
        ir_fn_t empty = {0};
        (void)array_push(arena, &mod.fns, empty);
    }

    lower_t l = {
        .arena = arena,
        .check = check,
        .mod = &mod,
        .node = NODE_NONE,
        .result_slot = UINT32_MAX,
    };
    /* Before any function: its constructions check them. */
    lw_register_shape_invariants(&l);
    for (size_t i = 0; i < ninst && !l.oom && l.error == nullptr; i++) {
        lower_fn(&l, check->instances.items[i], &mod.fns.items[i]);
    }

    if (l.oom) {
        mod.oom = true;
        return mod;
    }
    if (l.error != nullptr) {
        mod.error = l.error;
        return mod;
    }
    mod.ok = true;
    return mod;
}
