/*
 * types/check/stmt.c - Conditions, blocks, bindings, returns, match, and
 * statement checking.
 */

#include "types/check/internal.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "modules/loader.h"

/* Checks a condition, which must be bool. */
static void check_cond(checker_t *k, node_id_t id) {
    type_id_t type = ck_check_expr(k, id);
    if (!type_is_sentinel(type) && type != TYPE_BOOL) {
        char a[32];
        REPORT(k, id, "condition must be bool, found %s", ck_tname(k, type, a));
    }
}

/* Checks a block's statements. Scopes were the resolve pass's concern. */
void ck_check_block(checker_t *k, node_id_t id) {
    const ast_node_t *node = ast_get(k->c->ast, id);
    if (node != nullptr && node->kind == AST_BLOCK) {
        ck_check_stmts(k, id);
    }
}

/* Records a widened type hint for a slot in the active instance and schedules a re-check. */
static void record_slot_hint(checker_t *k, symbol_id_t symbol, type_id_t hint) {
    const symbol_t *sym = &k->c->names.symbols.items[symbol];
    if (sym->fn != k->inst->key.fn.node || sym->slot.index >= k->inst->nslots) {
        return;
    }
    if (k->inst->slot_hints == nullptr) {
        k->inst->slot_hints = ck_alloc_u32(k->c->arena, k->inst->nslots);
        if (k->inst->slot_hints == nullptr) {
            ck_set_oom(k);
            return;
        }
        ck_fill_u32(k->inst->slot_hints, k->inst->nslots, TYPE_NONE);
    }
    if (k->inst->slot_hints[sym->slot.index] != hint) {
        k->inst->slot_hints[sym->slot.index] = hint;
        k->field_progress = true;
        ck_saw_unknown(k);
    }
}

/* Reports at `at` when a value of type `value` cannot be stored in `target`. */
void ck_check_assign_types(checker_t *k, node_id_t at, symbol_id_t symbol, type_id_t target,
                               type_id_t value) {
    if (type_is_sentinel(target) || type_is_sentinel(value) || target == value) {
        return;
    }
    type_id_t sunified = ck_unify_shape_types(k, target, value);
    if (sunified != TYPE_NONE && sunified != TYPE_ERROR) {
        const symbol_t *sym = &k->c->names.symbols.items[symbol];
        if (sym->fn == k->inst->key.fn.node) {
            k->inst->slot_types[sym->slot.index] = sunified;
        }
        record_slot_hint(k, symbol, sunified);
        return;
    }
    if (sunified == TYPE_ERROR) {
        return;
    }
    if (ck_is_map_like(&k->c->types, target) && ck_is_map_like(&k->c->types, value)) {
        type_id_t um = ck_unify_map_types(k, at, target, value);
        if (um != TYPE_ERROR) {
            const symbol_t *sym = &k->c->names.symbols.items[symbol];
            if (sym->fn == k->inst->key.fn.node) {
                k->inst->slot_types[sym->slot.index] = um;
            }
        }
        return;
    }
    if (ck_is_callable_type(&k->c->types, target) && ck_is_callable_type(&k->c->types, value)) {
        type_id_t unified = ck_unify_callable(k, at, target, value);
        if (unified != TYPE_ERROR && unified != TYPE_UNKNOWN) {
            const symbol_t *sym = &k->c->names.symbols.items[symbol];
            if (sym->fn == k->inst->key.fn.node) {
                k->inst->slot_types[sym->slot.index] = unified;
            }
            type_id_t unwrapped = ck_unwrap_pending(k, unified);
            record_slot_hint(k, symbol, unwrapped);
            if (type_is_closure(&k->c->types, unwrapped)) {
                const ast_node_t *stmt = ast_get(k->c->ast, at);
                node_id_t rhs = stmt != nullptr ? stmt->b : NODE_NONE;
                if (rhs != NODE_NONE) {
                    (void)ck_coerce_expr_to_closure(k, rhs, value, unwrapped);
                }
            }
            return;
        }
        if (unified == TYPE_UNKNOWN) {
            return;
        }
        return;
    }
    char a[32];
    char b[32];
    const symbol_t *sym = &k->c->names.symbols.items[symbol];
    REPORT(k, at, "cannot assign %s to '%.*s' of type %s", ck_tname(k, value, a),
           STR_ARG(sym->name), ck_tname(k, target, b));
}

/*
 * Checks `value`, assigned to a binding of type `target`: an untagged
 * integer literal adopts the target's integer type.
 */
type_id_t ck_check_assigned(checker_t *k, node_id_t value, type_id_t target) {
    if (ck_int_literal(k, value) != NODE_NONE) {
        if (type_is_int(target)) {
            return ck_check_literal_as(k, value, target);
        }
        if (target == TYPE_UNKNOWN) {
            ck_saw_unknown(k);
            return ck_literal_pending(k, value);
        }
        if (target == TYPE_ERROR) {
            return ck_literal_pending(k, value);
        }
    }
    return ck_check_expr_hint(k, value,
                              (type_is_list(&k->c->types, target) ||
                               ck_is_map_like(&k->c->types, target) ||
                               type_is_closure(&k->c->types, target))
                                  ? target
                                  : TYPE_NONE);
}

static void check_err_return(checker_t *k, node_id_t id, node_id_t expr, type_id_t type);
static void check_literal_err_return(checker_t *k, node_id_t id, node_id_t value);

/* True when an `&` effect block is active in the current function (enables auto-unwrap). */
static bool in_effect_block(const checker_t *k) {
    for (size_t i = k->effects.len; i > k->effect_base; i--) {
        if (!k->effects.items[i - 1].is_join) {
            return true;
        }
    }
    return false;
}

/* True when any `&` effect block or `- { ... }` join block is active in the current function. */
static bool in_exit_block(const checker_t *k) {
    return k->effects.len > k->effect_base;
}

static effect_ctx_t *find_bound_effect(checker_t *k, size_t *out_depth) {
    for (size_t i = k->effects.len; i > k->effect_base; i--) {
        if (k->effects.items[i - 1].bound) {
            if (out_depth != nullptr) {
                *out_depth = i;
            }
            return &k->effects.items[i - 1];
        }
    }
    return nullptr;
}

static effect_ctx_t *find_join_block(checker_t *k) {
    for (size_t i = k->effects.len; i > k->effect_base; i--) {
        if (k->effects.items[i - 1].is_join) {
            return &k->effects.items[i - 1];
        }
    }
    return nullptr;
}

void ck_set_join_owned_err(checker_t *k, node_id_t node, type_id_t err_ty) {
    fn_instance_t *inst = k->inst;
    if (node < inst->lo || node - inst->lo >= inst->count) {
        return;
    }
    if (inst->join_err_types == nullptr) {
        inst->join_err_types = ck_alloc_u32(k->c->arena, inst->count);
        if (inst->join_err_types == nullptr) {
            ck_set_oom(k);
            return;
        }
        ck_fill_u32(inst->join_err_types, inst->count, TYPE_NONE);
    }
    if (err_ty != TYPE_NONE && err_ty != TYPE_NEVER && !type_is_sentinel(err_ty)) {
        /* Pre-intern `result(unit, err_ty)` for `IR_JOIN_FRAME_EXIT` lowering. */
        if (type_result(&k->c->types, TYPE_UNIT, err_ty) == TYPE_NONE) {
            ck_set_oom(k);
        }
    }
    inst->join_err_types[node - inst->lo] = err_ty;
}

void ck_record_spawned_task(checker_t *k, symbol_id_t sym, type_id_t err_ty) {
    if (err_ty == TYPE_ERROR || err_ty == TYPE_NEVER || err_ty == TYPE_NONE) {
        return;
    }
    effect_ctx_t *jb = find_join_block(k);
    if (err_ty == TYPE_UNKNOWN) {
        if (jb != nullptr) {
            jb->saw_spawn_unknown = true;
        } else {
            k->fn_spawn_unknown = true;
        }
        ck_saw_unknown(k);
        return;
    }
    spawned_handle_t entry = {
        .sym = sym,
        .err_ty = err_ty,
        .branch_depth = k->branch_depth,
        .effect_depth = k->effects.len,
        .maybe_bypassed = false,
        .joined = false,
    };
    spawned_handle_array_t *dst = jb != nullptr ? &jb->spawned : &k->fn_spawned;
    if (!array_push(k->c->arena, dst, entry)) {
        ck_set_oom(k);
    }
}

/*
 * Marks any currently-unjoined spawned tasks at `effect_depth >= target_effect_depth`
 * as potentially bypassed by an early exit (`^`, `<`, `>`, or an error caught by an
 * inner bound `&` block), so a subsequent `- h` cannot mark `h` unconditionally joined.
 */
static void mark_spawned_maybe_bypassed(checker_t *k, size_t target_effect_depth) {
    for (size_t i = k->effects.len; i > k->effect_base; i--) {
        effect_ctx_t *ctx = &k->effects.items[i - 1];
        if (!ctx->is_join) {
            continue;
        }
        for (size_t j = 0; j < ctx->spawned.len; j++) {
            spawned_handle_t *sh = &ctx->spawned.items[j];
            if (!sh->joined && sh->effect_depth >= target_effect_depth) {
                sh->maybe_bypassed = true;
            }
        }
    }
    if (target_effect_depth <= k->effect_base) {
        for (size_t j = 0; j < k->fn_spawned.len; j++) {
            if (!k->fn_spawned.items[j].joined) {
                k->fn_spawned.items[j].maybe_bypassed = true;
            }
        }
    }
}

static void mark_spawned_joined(checker_t *k, symbol_id_t sym) {
    if (sym == SYMBOL_NONE) {
        return;
    }
    for (size_t i = k->effects.len; i > k->effect_base; i--) {
        effect_ctx_t *ctx = &k->effects.items[i - 1];
        if (!ctx->is_join) {
            continue;
        }
        for (size_t j = ctx->spawned.len; j-- > 0;) {
            spawned_handle_t *sh = &ctx->spawned.items[j];
            if (sh->sym == sym && !sh->joined) {
                if (!sh->maybe_bypassed && sh->branch_depth == k->branch_depth &&
                    sh->effect_depth == k->effects.len) {
                    sh->joined = true;
                }
                return;
            }
        }
    }
    for (size_t j = k->fn_spawned.len; j-- > 0;) {
        spawned_handle_t *sh = &k->fn_spawned.items[j];
        if (sh->sym == sym && !sh->joined) {
            if (!sh->maybe_bypassed && sh->branch_depth == k->branch_depth &&
                sh->effect_depth == k->effects.len) {
                sh->joined = true;
            }
            return;
        }
    }
}

void ck_propagate_callee_spawns(checker_t *k, const fn_instance_t *callee) {
    if (callee == nullptr) {
        return;
    }
    if (callee->spawned_unknown) {
        ck_record_spawned_task(k, SYMBOL_NONE, TYPE_UNKNOWN);
    }
    for (size_t i = 0; i < callee->spawned_err_types.len; i++) {
        ck_record_spawned_task(k, SYMBOL_NONE, callee->spawned_err_types.items[i]);
    }
}

void ck_clear_joined_sym(checker_t *k, symbol_id_t sym) {
    if (sym == SYMBOL_NONE) {
        return;
    }
    for (size_t i = 0; i < k->joined_syms.len; i++) {
        if (k->joined_syms.items[i] == sym) {
            k->joined_syms.items[i] = SYMBOL_NONE;
        }
    }
}

static bool has_joined_sym(const checker_t *k, symbol_id_t sym) {
    if (sym == SYMBOL_NONE) {
        return false;
    }
    for (size_t i = 0; i < k->joined_syms.len; i++) {
        if (k->joined_syms.items[i] == sym) {
            return true;
        }
    }
    return false;
}

/* Saves `joined_syms` before a non-straight-line branch/loop, preserving outer clears. */
static void check_block_branch(checker_t *k, node_id_t block_id) {
    size_t saved_len = k->joined_syms.len;
    k->branch_depth++;
    ck_check_block(k, block_id);
    k->branch_depth--;
    /* Any symbol added inside the branch does not carry past it; outer clears survive. */
    k->joined_syms.len = saved_len;
}

static void add_exit_to_list(checker_t *k, effect_exit_array_t *list, bool *saw_err,
                             bool *saw_unk, node_id_t at_id, node_id_t expr_id,
                             type_id_t ty) {
    if (ty == TYPE_ERROR) {
        *saw_err = true;
        return;
    }
    if (ty == TYPE_UNKNOWN) {
        *saw_unk = true;
        ck_saw_unknown(k);
        return;
    }
    ty = ck_unwrap_pending(k, ty);
    if (ty == TYPE_ERROR) {
        *saw_err = true;
        return;
    }
    if (*saw_err && ck_is_callable_type(&k->c->types, ty)) {
        return;
    }
    type_id_t hint = TYPE_NONE;
    for (size_t i = 0; i < list->len; i++) {
        type_id_t uw = ck_unwrap_pending(k, list->items[i].type);
        if (type_is_closure(&k->c->types, uw)) {
            hint = uw;
            break;
        }
    }
    if (type_fn_node(&k->c->types, ty) != NODE_NONE &&
        ck_fn_has_captures(k, type_fn_node(&k->c->types, ty))) {
        ty = ck_wrap_escaping_closure(k, expr_id != NODE_NONE ? expr_id : at_id, ty, hint);
        if (ty == TYPE_ERROR) {
            *saw_err = true;
            return;
        }
        if (ty == TYPE_UNKNOWN) {
            *saw_unk = true;
            ck_saw_unknown(k);
            return;
        }
    }
    if (ck_type_has_pending(&k->c->types, ty)) {
        ck_saw_unknown(k);
    }
    for (size_t i = 0; i < list->len; i++) {
        type_id_t existing = ck_unwrap_pending(k, list->items[i].type);
        if (existing == ty) {
            list->items[i].type = existing;
            if (type_is_closure(&k->c->types, existing) && expr_id != NODE_NONE) {
                type_id_t raw = check_type_of(k->c, k->inst->id, expr_id);
                if (type_fn_node(&k->c->types, raw) != NODE_NONE) {
                    ck_record_coerced_target(k, expr_id, raw, existing);
                }
            }
            if (type_fn_node(&k->c->types, existing) != NODE_NONE &&
                expr_id != NODE_NONE && expr_id != list->items[i].expr) {
                /* Keep distinct bare-fn exit expressions so later unification coerces all of them. */
                continue;
            }
            return;
        }
        if (ck_is_callable_type(&k->c->types, existing) &&
            ck_is_callable_type(&k->c->types, ty)) {
            type_id_t unified = ck_unify_callable(k, at_id, existing, ty);
            if (unified == TYPE_ERROR) {
                *saw_err = true;
                list->items[i].type = TYPE_ERROR;
                return;
            }
            if (unified == TYPE_UNKNOWN) {
                *saw_unk = true;
                ck_saw_unknown(k);
                return;
            }
            if (type_is_closure(&k->c->types, unified)) {
                for (size_t j = 0; j < list->len; j++) {
                    if (!ck_is_callable_type(&k->c->types,
                                             ck_unwrap_pending(k, list->items[j].type))) {
                        continue;
                    }
                    list->items[j].type = unified;
                    if (list->items[j].expr != NODE_NONE) {
                        type_id_t raw = check_type_of(k->c, k->inst->id, list->items[j].expr);
                        if (type_fn_node(&k->c->types, raw) != NODE_NONE) {
                            ck_record_coerced_target(k, list->items[j].expr, raw, unified);
                        }
                    }
                }
                if (expr_id != NODE_NONE) {
                    type_id_t raw = check_type_of(k->c, k->inst->id, expr_id);
                    if (type_fn_node(&k->c->types, raw) != NODE_NONE) {
                        ck_record_coerced_target(k, expr_id, raw, unified);
                    }
                }
            } else {
                if (ck_type_has_pending(&k->c->types, unified)) {
                    ck_saw_unknown(k);
                }
                for (size_t j = 0; j < list->len; j++) {
                    if (ck_is_callable_type(&k->c->types,
                                            ck_unwrap_pending(k, list->items[j].type))) {
                        list->items[j].type = unified;
                    }
                }
            }
            return;
        }
    }
    effect_exit_t entry = {.type = ty, .expr = expr_id};
    if (!array_push(k->c->arena, list, entry)) {
        ck_set_oom(k);
    }
}

void ck_task_add_exit(checker_t *k, node_id_t at_id, node_id_t expr_id, type_id_t ty, bool is_err) {
    effect_exit_array_t *list = is_err ? &k->task_err_exits : &k->task_ok_exits;
    bool *unk_flag = is_err ? &k->inst->returned_err_unknown : &k->inst->returned_unknown;
    add_exit_to_list(k, list, &k->inst->returned_error, unk_flag, at_id, expr_id, ty);
}

static void effect_add_exit_type(checker_t *k, effect_ctx_t *eff, node_id_t at_id,
                                 node_id_t expr_id, type_id_t ty, bool is_err) {
    effect_exit_array_t *list = is_err ? &eff->err_exits : &eff->ok_exits;
    add_exit_to_list(k, list, &eff->saw_error, &eff->saw_unknown, at_id, expr_id, ty);
}

type_id_t ck_join_exit_types(checker_t *k, const effect_exit_array_t *list, bool *saw_pending) {
    if (list->len == 0) {
        return TYPE_NONE;
    }
    if (list->len == 1) {
        return ck_unwrap_pending(k, list->items[0].type);
    }
    type_id_t stack_buf[16];
    type_id_t *types = list->len <= 16
                           ? stack_buf
                           : arena_alloc(k->c->arena, list->len * sizeof(type_id_t));
    if (types == nullptr) {
        ck_set_oom(k);
        return TYPE_ERROR;
    }
    for (size_t i = 0; i < list->len; i++) {
        type_id_t ty = ck_unwrap_pending(k, list->items[i].type);
        if (ty == TYPE_ERROR) {
            return TYPE_ERROR;
        }
        if (type_is_fn_pending(&k->c->types, ty) || type_is_map_pending(&k->c->types, ty)) {
            *saw_pending = true;
            ck_saw_unknown(k);
            return TYPE_UNKNOWN;
        }
        types[i] = ty;
    }
    type_id_t u = type_union(&k->c->types, types, (uint32_t)list->len);
    if (u == TYPE_NONE) {
        ck_set_oom(k);
        return TYPE_ERROR;
    }
    return u;
}

static void record_effect_err(checker_t *k, node_id_t at_id, node_id_t expr_id, type_id_t err_ty) {
    size_t bound_depth = 0;
    effect_ctx_t *bound = find_bound_effect(k, &bound_depth);
    if (bound != nullptr) {
        effect_add_exit_type(k, bound, at_id, expr_id, err_ty, true);
        if (!bound->is_join) {
            mark_spawned_maybe_bypassed(k, bound_depth);
        }
        return;
    }
    if (ck_inst_info(k, k->inst)->is_task) {
        ck_task_add_exit(k, at_id, expr_id, err_ty, true);
        return;
    }
    if (ck_is_main(k->inst)) {
        return;
    }
    if (!k->inst->has_err_return) {
        k->inst->has_err_return = true;
        k->inst->return_type = TYPE_UNKNOWN;
        ck_saw_unknown(k);
    }
    if (expr_id != NODE_NONE && ck_int_literal(k, expr_id) != NODE_NONE) {
        check_literal_err_return(k, at_id, expr_id);
    } else {
        check_err_return(k, at_id, expr_id, err_ty);
    }
}

static void record_effect_none(checker_t *k) {
    size_t bound_depth = 0;
    effect_ctx_t *bound = find_bound_effect(k, &bound_depth);
    if (bound != nullptr) {
        bound->saw_none = true;
        if (!bound->is_join) {
            mark_spawned_maybe_bypassed(k, bound_depth);
        }
        return;
    }
    if (ck_inst_info(k, k->inst)->is_task || ck_is_main(k->inst)) {
        return;
    }
    if (!k->inst->is_option) {
        k->inst->is_option = true;
        if (!k->inst->has_err_return) {
            k->inst->return_type = TYPE_UNKNOWN;
        }
        ck_saw_unknown(k);
    }
}

/*
 * Checks an expression in an auto-unwrap position inside an `&` effect block
 * (`$`/`~` RHS, expression statement, or `^` operand). A direct or method call
 * returning `result(Ok, Err)` is unwrapped to `Ok`, recording `Err` on the
 * enclosing bound effect block or propagating to the enclosing function.
 * Likewise, a call returning `option(T)` is unwrapped to `T`, recording `none`.
 */
type_id_t ck_check_effect_rhs(checker_t *k, node_id_t expr_id, type_id_t hint) {
    if (in_effect_block(k)) {
        const ast_node_t *expr = ast_get(k->c->ast, expr_id);
        if (expr != nullptr && expr->kind == AST_CALL) {
            type_id_t raw = ck_check_expr_hint(k, expr_id, TYPE_NONE);
            if (raw == TYPE_UNKNOWN) {
                effect_ctx_t *bound = find_bound_effect(k, nullptr);
                if (bound != nullptr) {
                    bound->saw_unknown = true;
                }
                ck_saw_unknown(k);
                return TYPE_UNKNOWN;
            }
            if (raw == TYPE_ERROR) {
                effect_ctx_t *bound = find_bound_effect(k, nullptr);
                if (bound != nullptr) {
                    bound->saw_error = true;
                }
                return TYPE_ERROR;
            }
            if (type_is_result(&k->c->types, raw)) {
                const result_sig_t *rs = type_result_sig(&k->c->types, raw);
                if (rs == nullptr) {
                    return TYPE_ERROR;
                }
                record_effect_err(k, expr_id, NODE_NONE, rs->err);
                if (type_is_option(&k->c->types, rs->ok)) {
                    record_effect_none(k);
                    return type_option_elem(&k->c->types, rs->ok);
                }
                return rs->ok;
            }
            if (type_is_option(&k->c->types, raw)) {
                record_effect_none(k);
                return type_option_elem(&k->c->types, raw);
            }
            return raw;
        }
    }
    return ck_check_expr_hint(k, expr_id, hint);
}

type_id_t ck_check_effect_assigned(checker_t *k, node_id_t value, type_id_t target) {
    if (in_effect_block(k)) {
        const ast_node_t *expr = ast_get(k->c->ast, value);
        if (expr != nullptr && expr->kind == AST_CALL) {
            return ck_check_effect_rhs(k, value, TYPE_NONE);
        }
    }
    return ck_check_assigned(k, value, target);
}

static void check_tuple_pat_types(checker_t *k, node_id_t pat_id, type_id_t val_ty) {
    const ast_node_t *pat = ast_get(k->c->ast, pat_id);
    if (pat == nullptr || pat->kind != AST_TUPLE_PAT) {
        return;
    }
    node_list_t elems = ast_kids(k->c->ast, pat_id);
    if (type_is_sentinel(val_ty)) {
        if (val_ty == TYPE_UNKNOWN) {
            ck_saw_unknown(k);
        }
        for (uint32_t i = 0; i < elems.len; i++) {
            const ast_node_t *el = ast_get(k->c->ast, elems.items[i]);
            if (el == nullptr) continue;
            if (el->kind == AST_TUPLE_PAT) {
                check_tuple_pat_types(k, elems.items[i], val_ty);
            } else if (el->kind == AST_IDENT) {
                symbol_id_t s = k->c->names.symbol_of[elems.items[i]];
                if (s != SYMBOL_NONE) {
                    const symbol_t *sym = &k->c->names.symbols.items[s];
                    if (sym->fn == k->inst->key.fn.node) {
                        k->inst->slot_types[sym->slot.index] = val_ty;
                    }
                }
                ck_set_type(k, elems.items[i], val_ty);
            }
        }
        return;
    }
    if (!type_is_tuple(&k->c->types, val_ty)) {
        char a[64];
        REPORT(k, pat_id, "cannot destructure value of type %s as a tuple",
               ck_tname(k, val_ty, a));
        return;
    }
    const tuple_sig_t *ts = type_tuple_sig(&k->c->types, val_ty);
    if (ts == nullptr || elems.len != ts->nelems) {
        char a[64];
        REPORT(k, pat_id, "tuple pattern has %" PRIu32 " elements, expected %" PRIu32 " for %s",
               elems.len, ts != nullptr ? ts->nelems : 0, ck_tname(k, val_ty, a));
        return;
    }
    for (uint32_t i = 0; i < elems.len; i++) {
        const ast_node_t *el = ast_get(k->c->ast, elems.items[i]);
        if (el == nullptr) continue;
        type_id_t et = ts->elems[i];
        if (el->kind == AST_TUPLE_PAT) {
            check_tuple_pat_types(k, elems.items[i], et);
        } else if (el->kind == AST_IDENT) {
            node_id_t eid = elems.items[i];
            symbol_id_t s = k->c->names.symbol_of[eid];
            if ((k->c->names.flags[eid] & RESOLVE_F_ASSIGN) != 0) {
                type_id_t target = ck_symbol_type(k, s);
                ck_set_type(k, eid, target);
                ck_check_assign_types(k, eid, s, target, et);
                ck_clear_joined_sym(k, s);
            } else {
                if (s != SYMBOL_NONE) {
                    const symbol_t *sym = &k->c->names.symbols.items[s];
                    if (sym->fn == k->inst->key.fn.node) {
                        k->inst->slot_types[sym->slot.index] = et;
                    }
                }
                ck_set_type(k, eid, et);
            }
        }
    }
    ck_set_type(k, pat_id, val_ty);
}

/* Checks one item of a `$`, `~`, or `#` statement. */
static void check_bind_item(checker_t *k, ast_kind_t stmt_kind, node_id_t id) {
    const ast_node_t *item = ast_get(k->c->ast, id);
    if (item == nullptr || item->kind != AST_BIND_ITEM) {
        return;
    }
    const ast_node_t *name_node = ast_get(k->c->ast, item->a);
    if (name_node != nullptr && name_node->kind == AST_TUPLE_PAT) {
        if (stmt_kind == AST_HASH_BIND) {
            if (item->b != NODE_NONE) {
                (void)ck_check_expr_hint(k, item->b, TYPE_NONE);
            }
            ck_set_type(k, id, TYPE_ERROR);
            return;
        }
        type_id_t rhs_ty = item->b != NODE_NONE ? ck_check_effect_rhs(k, item->b, TYPE_NONE)
                                                : TYPE_ERROR;
        check_tuple_pat_types(k, item->a, rhs_ty);
        ck_set_type(k, id, rhs_ty);
        return;
    }
    symbol_id_t symbol = k->c->names.symbol_of[id];
    if ((k->c->names.flags[id] & RESOLVE_F_ASSIGN) != 0) {
        type_id_t target = ck_symbol_type(k, symbol);
        type_id_t value = ck_check_effect_assigned(k, item->b, target);
        ck_set_type(k, id, target);
        ck_check_assign_types(k, id, symbol, target, value);
        ck_clear_joined_sym(k, symbol);
        return;
    }
    type_id_t shint = TYPE_NONE;
    if (k->inst->slot_hints != nullptr && symbol != SYMBOL_NONE) {
        const symbol_t *sym = &k->c->names.symbols.items[symbol];
        if (sym->fn == k->inst->key.fn.node && sym->slot.index < k->inst->nslots) {
            shint = ck_unwrap_pending(k, k->inst->slot_hints[sym->slot.index]);
        }
    }
    type_id_t type = TYPE_ERROR;
    if (item->b != NODE_NONE) {
        type = stmt_kind == AST_HASH_BIND ? ck_check_expr_hint(k, item->b, shint)
                                          : ck_check_effect_rhs(k, item->b, shint);
        if (stmt_kind == AST_HASH_BIND) {
            ck_check_constant(k, id);
        }
    }
    if (shint != TYPE_NONE && ck_is_callable_type(&k->c->types, type) &&
        ck_is_callable_type(&k->c->types, shint)) {
        if (type_is_closure(&k->c->types, shint)) {
            type = ck_coerce_expr_to_closure(k, item->b, type, shint);
        } else {
            type = ck_unify_callable(k, item->b, shint, type);
        }
    } else if (shint != TYPE_NONE && type_is_union(&k->c->types, shint)) {
        type_id_t sunified = ck_unify_shape_types(k, shint, type);
        if (sunified == shint) {
            type = shint;
        }
    }
    if (type == TYPE_UNIT) {
        /* Nothing can use a unit value, so binding one is a mistake. */
        str_t name = ast_node_text(k->c->ast, item->a);
        REPORT(k, item->b, "cannot bind a value of type unit to '%.*s'", STR_ARG(name));
        type = TYPE_ERROR;
    }
    if (symbol != SYMBOL_NONE) {
        const symbol_t *sym = &k->c->names.symbols.items[symbol];
        if (sym->fn == k->inst->key.fn.node) {
            k->inst->slot_types[sym->slot.index] = type;
        }
    }
    ck_set_type(k, id, type);
}

/*
 * Checks `^ value` where `value` is an untagged integer literal: it adopts
 * the return type when that is a known integer type. While the return type
 * is still unknown the literal does not decide it, since another `^` may
 * give a narrower one (`^ 1` before `^ n` with n i32): the check records
 * that it saw one and, once every `^` has a type or none can get one, an
 * otherwise unknown return type is i64. The literal is typed i64 for now,
 * and ck_saw_unknown() gets it checked again with the final type. Next to a
 * TYPE_ERROR return type it adopts nothing and reports nothing.
 */
static void check_literal_return(checker_t *k, node_id_t id, node_id_t value);

/* Folds the type of one `^` or `!` return into the active instance's slot. */
static void fold_return_slot(checker_t *k, node_id_t id, node_id_t expr, type_id_t type,
                             type_id_t *slot, bool *unknown_flag, bool is_err) {
    fn_instance_t *inst = k->inst;
    if (type == TYPE_ERROR) {
        inst->returned_error = true;
        return;
    }
    if (type == TYPE_UNKNOWN) {
        *unknown_flag = true;
        ck_saw_unknown(k);
        return;
    }
    /* A capturing closure escaping via `^` or `!` must be erased to TYPE_KIND_CLOSURE. */
    if (!ck_is_main(inst) && type_fn_node(&k->c->types, type) != NODE_NONE &&
        ck_fn_has_captures(k, type_fn_node(&k->c->types, type))) {
        type_id_t slot_uw = ck_unwrap_pending(k, *slot);
        type_id_t hint = type_is_closure(&k->c->types, slot_uw) ? slot_uw : TYPE_NONE;
        type = ck_wrap_escaping_closure(k, expr != NODE_NONE ? expr : id, type, hint);
        if (type == TYPE_ERROR) {
            inst->returned_error = true;
            return;
        }
        if (type == TYPE_UNKNOWN) {
            *unknown_flag = true;
            ck_saw_unknown(k);
            return;
        }
    }
    if (*slot == TYPE_UNKNOWN) {
        *slot = ck_unwrap_pending(k, type);
        if (ck_type_has_pending(&k->c->types, *slot)) {
            ck_saw_unknown(k);
        }
    } else if (*slot != TYPE_ERROR && *slot != type) {
        type_id_t uw_ret = ck_unwrap_pending(k, *slot);
        type_id_t uw_ty = ck_unwrap_pending(k, type);
        if (uw_ret == uw_ty) {
            *slot = uw_ret;
            if (ck_type_has_pending(&k->c->types, uw_ret)) {
                ck_saw_unknown(k);
            }
            if (type_is_closure(&k->c->types, uw_ret) && expr != NODE_NONE) {
                type_id_t raw = check_type_of(k->c, inst->id, expr);
                if (type_fn_node(&k->c->types, raw) != NODE_NONE) {
                    ck_record_coerced_target(k, expr, raw, uw_ret);
                }
            }
            return;
        }
        type_id_t sunified = ck_unify_shape_types(k, uw_ret, uw_ty);
        if (sunified != TYPE_NONE && sunified != TYPE_ERROR) {
            if (sunified != *slot) {
                *slot = sunified;
                ck_saw_unknown(k);
            }
            return;
        }
        if (ck_is_map_like(&k->c->types, *slot) && ck_is_map_like(&k->c->types, type)) {
            type_id_t um = ck_unify_map_types(k, id, *slot, type);
            if (um == TYPE_ERROR) {
                inst->returned_error = true;
            } else if (um != *slot) {
                *slot = um;
                ck_saw_unknown(k);
            }
            return;
        }
        if (ck_is_callable_type(&k->c->types, *slot) &&
            ck_is_callable_type(&k->c->types, type)) {
            type_id_t unified = ck_unify_callable(k, id, *slot, type);
            if (unified == TYPE_ERROR) {
                inst->returned_error = true;
            } else if (unified == TYPE_UNKNOWN) {
                *unknown_flag = true;
                ck_saw_unknown(k);
            } else {
                if (unified != *slot) {
                    *slot = unified;
                    /* Re-check this instance so earlier return sites coerce to `unified`. */
                    ck_saw_unknown(k);
                }
                if (type_is_closure(&k->c->types, unified) && expr != NODE_NONE) {
                    (void)ck_coerce_expr_to_closure(k, expr, type, unified);
                }
            }
            return;
        }
        char a[64];
        char b[64];
        const char *who = ck_fn_label(k, inst);
        if (is_err) {
            const ast_node_t *at_node = ast_get(k->c->ast, id);
            bool from_call = at_node != nullptr && at_node->kind == AST_CALL;
            if (from_call) {
                REPORT(k, id,
                       "error return type mismatch: this unwrapped call returns error %s, "
                       "but %s returns error %s",
                       ck_tname(k, type, a), who, ck_tname(k, *slot, b));
            } else {
                REPORT(k, id,
                       "error return type mismatch: this '!' returns %s, but %s returns error %s",
                       ck_tname(k, type, a), who, ck_tname(k, *slot, b));
            }
        } else {
            REPORT(k, id, "return type mismatch: this '^' returns %s, but %s returns %s",
                   ck_tname(k, type, a), who, ck_tname(k, *slot, b));
        }
    } else if (type_is_closure(&k->c->types, *slot) && expr != NODE_NONE) {
        type_id_t raw = check_type_of(k->c, inst->id, expr);
        if (type_fn_node(&k->c->types, raw) != NODE_NONE) {
            ck_record_coerced_target(k, expr, raw, *slot);
        }
    }
}

/* Folds the type of one `!` error return into the current instance's err_type. */
static void check_err_return(checker_t *k, node_id_t id, node_id_t expr, type_id_t type) {
    fn_instance_t *inst = k->inst;
    if (ck_is_main(inst)) {
        /* `<main>` exits with status 1 on `!`, regardless of payload type. */
        (void)expr;
        return;
    }
    fold_return_slot(k, id, expr, type, &inst->err_type, &inst->returned_err_unknown, true);
}

/* Folds the type of one `^` into the current instance's return (or ok) type. */
static void check_return(checker_t *k, node_id_t id, node_id_t expr, type_id_t type) {
    fn_instance_t *inst = k->inst;
    bool is_sum_ret = (inst->has_err_return || inst->is_option) && !ck_is_main(inst);
    type_id_t *slot = is_sum_ret ? &inst->ok_type : &inst->return_type;
    fold_return_slot(k, id, expr, type, slot, &inst->returned_unknown, false);
}

static void check_literal_return(checker_t *k, node_id_t id, node_id_t value) {
    fn_instance_t *inst = k->inst;
    type_id_t cur = ((inst->has_err_return || inst->is_option) && !ck_is_main(inst))
                        ? inst->ok_type
                        : inst->return_type;
    if (cur == TYPE_ERROR) {
        (void)ck_literal_pending(k, value);
        return;
    }
    if (type_is_int(cur)) {
        if (ck_check_literal_as(k, value, cur) == TYPE_ERROR) {
            inst->returned_error = true;
        }
        return;
    }
    if (cur == TYPE_UNKNOWN) {
        if (ck_literal_pending(k, value) == TYPE_ERROR) {
            inst->returned_error = true;
            return;
        }
        inst->returned_literal = true;
        ck_saw_unknown(k);
        return;
    }
    check_return(k, id, value, ck_check_expr(k, value));
}

static void check_literal_err_return(checker_t *k, node_id_t id, node_id_t value) {
    fn_instance_t *inst = k->inst;
    if (ck_is_main(inst)) {
        (void)ck_check_expr(k, value);
        return;
    }
    if (inst->err_type == TYPE_ERROR) {
        (void)ck_literal_pending(k, value);
        return;
    }
    if (type_is_int(inst->err_type)) {
        if (ck_check_literal_as(k, value, inst->err_type) == TYPE_ERROR) {
            inst->returned_error = true;
        }
        return;
    }
    if (inst->err_type == TYPE_UNKNOWN) {
        if (ck_literal_pending(k, value) == TYPE_ERROR) {
            inst->returned_error = true;
            return;
        }
        inst->returned_err_literal = true;
        ck_saw_unknown(k);
        return;
    }
    check_err_return(k, id, value, ck_check_expr(k, value));
}

static void check_match(checker_t *k, node_id_t id, const ast_node_t *node) {
    type_id_t subject = ck_check_expr(k, node->a);
    char a[64];
    char b[64];
    bool is_res = type_is_result(&k->c->types, subject);
    bool is_opt = type_is_option(&k->c->types, subject);
    bool is_uni = type_is_union(&k->c->types, subject);
    bool is_shp = type_is_shape(&k->c->types, subject);
    if (!type_is_sentinel(subject) && !type_is_primitive(subject) &&
        !type_is_str_like(subject) && subject != TYPE_DURATION &&
        !is_res && !is_opt && !is_uni && !is_shp) {
        REPORT(k, node->a, "cannot match on a value of type %s", ck_tname(k, subject, a));
        subject = TYPE_ERROR;
    }
    symbol_id_t subj_sym = SYMBOL_NONE;
    const ast_node_t *subj_node = ast_get(k->c->ast, node->a);
    if (subj_node != nullptr && subj_node->kind == AST_IDENT) {
        subj_sym = k->c->names.symbol_of[node->a];
    }
    bool has_default = false;
    bool has_dollar = false;
    bool has_bang = false;
    bool has_percent = false;
    array_t(shape_id_t) covered = {0};
    node_list_t arms = ast_kids(k->c->ast, id);
    for (uint32_t i = 0; i < arms.len; i++) {
        node_id_t arm_id = arms.items[i];
        const ast_node_t *arm = ast_get(k->c->ast, arm_id);
        if (arm == nullptr ||
            (k->c->names.flags[arm_id] & RESOLVE_F_UNREACHABLE) != 0 ||
            resolve_unsupported(k->c->ast, arm_id) != nullptr) {
            continue;
        }
        if (arm->kind == AST_ARM_COLON) {
            has_default = true;
            check_block_branch(k, arm->a);
            continue;
        }
        if (arm->kind == AST_ARM_DOLLAR || arm->kind == AST_ARM_BANG) {
            bool is_ok = arm->kind == AST_ARM_DOLLAR;
            if (is_ok) {
                has_dollar = true;
            } else {
                has_bang = true;
            }
            type_id_t bind_ty = TYPE_ERROR;
            if (!type_is_sentinel(subject) && !(is_res || (is_ok && is_opt))) {
                REPORT(k, arm_id, "'%s' arm matches a %s, but the matched value has type %s",
                       is_ok ? "$" : "!", is_ok ? "result or option" : "result",
                       ck_tname(k, subject, a));
            } else if (is_res) {
                const result_sig_t *rs = type_result_sig(&k->c->types, subject);
                bind_ty = rs != nullptr ? (is_ok ? rs->ok : rs->err) : TYPE_ERROR;
            } else if (is_opt && is_ok) {
                bind_ty = type_option_elem(&k->c->types, subject);
            } else if (subject == TYPE_UNKNOWN) {
                bind_ty = TYPE_UNKNOWN;
                ck_saw_unknown(k);
            }
            symbol_id_t bsym = k->c->names.symbol_of[arm->a];
            if (bsym != SYMBOL_NONE) {
                const symbol_t *sym = &k->c->names.symbols.items[bsym];
                if (sym->fn == k->inst->key.fn.node) {
                    k->inst->slot_types[sym->slot.index] = bind_ty;
                }
                ck_set_type(k, arm->a, bind_ty);
            }
            check_block_branch(k, arm->b);
            continue;
        }
        if (arm->kind == AST_ARM_PERCENT) {
            has_percent = true;
            shape_id_t sid = k->c->names.shape_of[arm_id];
            if (!type_is_sentinel(subject) && !is_uni && !is_shp) {
                REPORT(k, arm_id, "'%%' arm matches a shape or union, but the matched value has type %s",
                       ck_tname(k, subject, a));
            } else if (sid != SHAPE_NONE) {
                type_id_t arm_ty = type_shape(&k->c->types, sid);
                bool valid = false;
                if (is_shp) {
                    valid = subject == arm_ty;
                } else if (is_uni) {
                    valid = type_union_variant_index(&k->c->types, subject, arm_ty) != UINT32_MAX;
                } else {
                    valid = true;
                }
                if (!valid && !type_is_sentinel(subject)) {
                    REPORT(k, arm->a, "shape '%.*s' is not a variant of %s",
                           STR_ARG(k->c->names.shapes.items[sid].name),
                           ck_tname(k, subject, a));
                } else if (!array_push(k->c->arena, &covered, sid)) {
                    ck_set_oom(k);
                }
                bool pushed = false;
                if (subj_sym != SYMBOL_NONE && arm_ty != TYPE_NONE) {
                    narrow_entry_t ne = {.sym = subj_sym, .type = arm_ty};
                    if (!array_push(k->c->arena, &k->narrow_stack, ne)) {
                        ck_set_oom(k);
                    } else {
                        pushed = true;
                    }
                }
                check_block_branch(k, arm->b);
                if (pushed) {
                    k->narrow_stack.len--;
                }
                continue;
            }
            check_block_branch(k, arm->b);
            continue;
        }
        if (arm->kind == AST_ARM_COND) {
            if (is_shp && !ck_sum_supports_eq(k, subject)) {
                REPORT(k, arm_id,
                       "operator '==' is not supported on %s (contains non-comparable variant)",
                       ck_tname(k, subject, a));
            }
            node_list_t conds = ast_kids(k->c->ast, arm_id);
            for (uint32_t j = 0; j < conds.len; j++) {
                type_id_t type = ck_check_assigned(k, conds.items[j], subject);
                if (!type_is_sentinel(subject) && !type_is_sentinel(type) && type != subject) {
                    REPORT(k, conds.items[j],
                           "match arm value has type %s, but the matched value has type %s",
                           ck_tname(k, type, a), ck_tname(k, subject, b));
                }
            }
        } else if ((arm->kind == AST_ARM_PIPE || arm->kind == AST_ARM_FALSE) &&
                   !type_is_sentinel(subject) && subject != TYPE_BOOL) {
            REPORT(k, arm_id, "'%s' arm matches a bool, but the matched value has type %s",
                   arm->kind == AST_ARM_PIPE ? "|" : "_", ck_tname(k, subject, a));
        }
        check_block_branch(k, arm->a);
    }
    if (!type_is_sentinel(subject) && is_opt && !(has_dollar && has_default)) {
        if (!has_dollar && !has_default) {
            REPORT(k, id, "non-exhaustive match on %s: missing '$' and ':' arms",
                   ck_tname(k, subject, a));
        } else if (!has_dollar) {
            REPORT(k, id, "non-exhaustive match on %s: missing '$' arm",
                   ck_tname(k, subject, a));
        } else {
            REPORT(k, id, "non-exhaustive match on %s: missing ':' arm",
                   ck_tname(k, subject, a));
        }
    } else if (!has_default && !type_is_sentinel(subject)) {
        if (is_res && (has_dollar || has_bang) && !(has_dollar && has_bang)) {
            REPORT(k, id, "non-exhaustive match on %s: missing '%s' arm",
                   ck_tname(k, subject, a), !has_dollar ? "$" : "!");
        } else if (is_res && !has_dollar && !has_bang) {
            REPORT(k, id, "non-exhaustive match on %s: missing '$' and '!' arms",
                   ck_tname(k, subject, a));
        } else if (is_uni && has_percent) {
            const union_sig_t *us = type_union_sig(&k->c->types, subject);
            if (us != nullptr) {
                for (uint32_t v = 0; v < us->nvariants; v++) {
                    if (!type_is_shape(&k->c->types, us->variants[v])) {
                        REPORT(k, id,
                               "non-exhaustive match on %s: missing ':' arm for non-shape variant %s",
                               ck_tname(k, subject, a), ck_tname(k, us->variants[v], b));
                        continue;
                    }
                    shape_id_t vsid = type_shape_id(&k->c->types, us->variants[v]);
                    bool found = false;
                    for (size_t c = 0; c < covered.len; c++) {
                        if (covered.items[c] == vsid) {
                            found = true;
                            break;
                        }
                    }
                    if (!found) {
                        REPORT(k, id, "non-exhaustive match on %s: missing '%% %.*s' arm",
                               ck_tname(k, subject, a),
                               STR_ARG(k->c->names.shapes.items[vsid].name));
                    }
                }
            }
        } else if (is_uni && !has_percent) {
            REPORT(k, id, "non-exhaustive match on %s: missing variant '%%' arms",
                   ck_tname(k, subject, a));
        }
    }
}


static void check_effect(checker_t *k, node_id_t id, const ast_node_t *node) {
    bool is_bound = node->a != NODE_NONE;
    effect_ctx_t ctx = {.node = id, .bound = is_bound, .is_join = false};
    if (!array_push(k->c->arena, &k->effects, ctx)) {
        ck_set_oom(k);
        return;
    }
    ck_check_block(k, node->b);
    effect_ctx_t done = k->effects.items[--k->effects.len];
    if (!is_bound) {
        return;
    }
    if ((k->c->names.flags[id] & RESOLVE_F_FALLS_OFF) != 0) {
        effect_add_exit_type(k, &done, id, NODE_NONE, TYPE_UNIT, false);
    }
    type_id_t bound_ty = TYPE_ERROR;
    bool wraps_result = false;
    bool wraps_option = false;
    if (done.saw_error) {
        bound_ty = TYPE_ERROR;
    } else if (done.saw_unknown) {
        bound_ty = TYPE_UNKNOWN;
        ck_saw_unknown(k);
    } else {
        bool saw_pending = false;
        type_id_t ok_ty = ck_join_exit_types(k, &done.ok_exits, &saw_pending);
        type_id_t err_ty = ck_join_exit_types(k, &done.err_exits, &saw_pending);
        if (ok_ty == TYPE_ERROR || err_ty == TYPE_ERROR) {
            bound_ty = TYPE_ERROR;
        } else if (saw_pending) {
            bound_ty = TYPE_UNKNOWN;
            ck_saw_unknown(k);
        } else if (err_ty == TYPE_NONE) {
            if (done.saw_none && ok_ty != TYPE_NONE && ok_ty != TYPE_UNIT) {
                bound_ty = type_option(&k->c->types, ok_ty);
                if (bound_ty == TYPE_NONE) {
                    ck_set_oom(k);
                    bound_ty = TYPE_ERROR;
                } else {
                    wraps_option = true;
                }
            } else {
                bound_ty = ok_ty == TYPE_NONE ? TYPE_UNIT : ok_ty;
            }
        } else if (ok_ty == TYPE_NONE) {
            bound_ty = err_ty;
        } else {
            type_id_t ok_final = ok_ty;
            if (done.saw_none && ok_final != TYPE_UNIT) {
                ok_final = type_option(&k->c->types, ok_final);
                if (ok_final == TYPE_NONE) {
                    ck_set_oom(k);
                    bound_ty = TYPE_ERROR;
                } else {
                    wraps_option = true;
                }
            }
            if (ok_final != TYPE_ERROR) {
                bound_ty = type_result(&k->c->types, ok_final, err_ty);
                if (bound_ty == TYPE_NONE) {
                    ck_set_oom(k);
                    bound_ty = TYPE_ERROR;
                } else {
                    wraps_result = true;
                }
            }
        }
        if (ck_type_has_pending(&k->c->types, bound_ty)) {
            ck_saw_unknown(k);
        }
    }
    if (bound_ty == TYPE_UNIT) {
        str_t name = ast_node_text(k->c->ast, node->a);
        REPORT(k, id, "cannot bind a value of type unit to '%.*s'", STR_ARG(name));
        bound_ty = TYPE_ERROR;
    }
    if (id >= k->inst->lo && id - k->inst->lo < k->inst->count) {
        if (wraps_result) {
            k->inst->node_flags[id - k->inst->lo] |= CHECK_F_EFFECT_RESULT;
        }
        if (wraps_option) {
            k->inst->node_flags[id - k->inst->lo] |= CHECK_F_EFFECT_OPTION;
        }
    }
    symbol_id_t sym_id = k->c->names.symbol_of[id];
    if (sym_id != SYMBOL_NONE) {
        const symbol_t *sym = &k->c->names.symbols.items[sym_id];
        if (sym->fn == k->inst->key.fn.node) {
            k->inst->slot_types[sym->slot.index] = bound_ty;
        }
    }
    ck_set_type(k, id, bound_ty);
}

static void check_spawn(checker_t *k, node_id_t id, const ast_node_t *node) {
    symbol_id_t sym_id = node->a != NODE_NONE ? k->c->names.symbol_of[id] : SYMBOL_NONE;
    if ((k->c->names.flags[id] & RESOLVE_F_REJECTED) != 0) {
        if (sym_id != SYMBOL_NONE) {
            const symbol_t *sym = &k->c->names.symbols.items[sym_id];
            if (sym->fn == k->inst->key.fn.node) {
                k->inst->slot_types[sym->slot.index] = TYPE_ERROR;
            }
        }
        ck_set_type(k, id, TYPE_ERROR);
        return;
    }
    const ast_node_t *body = ast_get(k->c->ast, node->b);
    type_id_t task_ty = TYPE_ERROR;
    if (body != nullptr && (body->kind == AST_BLOCK || body->kind == AST_CLOSURE)) {
        const type_id_t *caps = nullptr;
        uint32_t ncaps = 0;
        type_id_t cst = ck_collect_cap_types(k, id, &caps, &ncaps);
        if (cst == TYPE_UNKNOWN) {
            task_ty = TYPE_UNKNOWN;
            ck_saw_unknown(k);
        } else if (cst == TYPE_NONE) {
            fn_instance_t *tinst = ck_specialize_caps(k, id, id, nullptr, 0, caps, ncaps);
            if (tinst != nullptr) {
                if (id >= k->inst->lo && id - k->inst->lo < k->inst->count) {
                    k->inst->targets[id - k->inst->lo] = tinst->id;
                }
                if (tinst->return_type == TYPE_ERROR || tinst->ok_type == TYPE_ERROR ||
                    tinst->err_type == TYPE_ERROR) {
                    task_ty = TYPE_ERROR;
                } else if (tinst->return_type == TYPE_UNKNOWN ||
                           tinst->ok_type == TYPE_UNKNOWN ||
                           tinst->err_type == TYPE_UNKNOWN) {
                    task_ty = TYPE_UNKNOWN;
                    ck_saw_unknown(k);
                } else {
                    type_id_t ok_ty = ck_unwrap_pending(k, tinst->ok_type);
                    type_id_t err_ty = ck_unwrap_pending(k, tinst->err_type);
                    if (ok_ty == TYPE_ERROR || err_ty == TYPE_ERROR) {
                        task_ty = TYPE_ERROR;
                    } else {
                        task_ty = type_task(&k->c->types, ok_ty, err_ty);
                        if (task_ty == TYPE_NONE) {
                            ck_set_oom(k);
                            task_ty = TYPE_ERROR;
                        } else if (ck_type_has_pending(&k->c->types, task_ty)) {
                            ck_saw_unknown(k);
                        }
                    }
                }
            }
        }
    } else if (body != nullptr && body->kind == AST_CALL) {
        bool prev_spawn_call = k->in_spawn_call;
        k->in_spawn_call = true;
        type_id_t call_ret = ck_unwrap_pending(k, ck_check_expr(k, node->b));
        k->in_spawn_call = prev_spawn_call;
        instance_id_t callee_id = check_call_target(k->c, k->inst->id, node->b);
        bool child_err = false;
        bool child_unk = false;
        if (callee_id != INSTANCE_NONE) {
            child_err = k->c->instances.items[callee_id]->spawned_err_types.len > 0;
            child_unk = k->c->instances.items[callee_id]->spawned_unknown;
        } else {
            type_id_t callee_ty = check_type_of(k->c, k->inst->id, body->a);
            if (type_is_closure(&k->c->types, callee_ty)) {
                ck_closure_spawn_status(k, callee_ty, &child_err, &child_unk);
            }
        }
        if (child_err && id >= k->inst->lo && id - k->inst->lo < k->inst->count) {
            k->inst->node_flags[id - k->inst->lo] |= CHECK_F_SPAWN_CHILD_ERR;
        }
        if (call_ret == TYPE_ERROR) {
            task_ty = TYPE_ERROR;
        } else if (call_ret == TYPE_UNKNOWN || child_unk) {
            task_ty = TYPE_UNKNOWN;
            ck_saw_unknown(k);
        } else {
            type_id_t ok_ty = call_ret;
            type_id_t err_ty = TYPE_NEVER;
            if (type_is_result(&k->c->types, call_ret)) {
                const result_sig_t *rs = type_result_sig(&k->c->types, call_ret);
                if (rs != nullptr) {
                    ok_ty = rs->ok;
                    err_ty = rs->err;
                }
            }
            if (child_err) {
                if (err_ty == TYPE_NEVER) {
                    err_ty = TYPE_STR;
                } else if (err_ty != TYPE_STR) {
                    type_id_t pair[2] = {err_ty, TYPE_STR};
                    err_ty = type_union(&k->c->types, pair, 2);
                    if (err_ty == TYPE_NONE) {
                        ck_set_oom(k);
                        err_ty = TYPE_ERROR;
                    }
                }
            }
            if (err_ty == TYPE_ERROR) {
                task_ty = TYPE_ERROR;
            } else {
                task_ty = type_task(&k->c->types, ok_ty, err_ty);
                if (task_ty == TYPE_NONE) {
                    ck_set_oom(k);
                    task_ty = TYPE_ERROR;
                } else if (ck_type_has_pending(&k->c->types, task_ty)) {
                    ck_saw_unknown(k);
                }
            }
        }
    }
    if (sym_id != SYMBOL_NONE) {
        const symbol_t *sym = &k->c->names.symbols.items[sym_id];
        if (sym->fn == k->inst->key.fn.node) {
            k->inst->slot_types[sym->slot.index] = task_ty;
        }
    }
    ck_set_type(k, id, task_ty);
    if (task_ty == TYPE_UNKNOWN) {
        ck_record_spawned_task(k, sym_id, TYPE_UNKNOWN);
    } else if (type_is_task(&k->c->types, task_ty)) {
        const task_sig_t *ts = type_task_sig(&k->c->types, task_ty);
        if (ts != nullptr && ts->err != TYPE_NEVER) {
            ck_record_spawned_task(k, sym_id, ts->err);
        }
    }
}

static void check_join(checker_t *k, node_id_t id, const ast_node_t *node) {
    bool is_bound = node->a != NODE_NONE;
    symbol_id_t sym_id = is_bound ? k->c->names.symbol_of[id] : SYMBOL_NONE;
    if ((k->c->names.flags[id] & RESOLVE_F_REJECTED) != 0) {
        if (sym_id != SYMBOL_NONE) {
            const symbol_t *sym = &k->c->names.symbols.items[sym_id];
            if (sym->fn == k->inst->key.fn.node) {
                k->inst->slot_types[sym->slot.index] = TYPE_ERROR;
            }
        }
        ck_set_type(k, id, TYPE_ERROR);
        return;
    }
    const ast_node_t *body = ast_get(k->c->ast, node->b);
    if (body != nullptr && body->kind == AST_BLOCK) {
        effect_ctx_t ctx = {.node = id, .bound = is_bound, .is_join = true};
        if (!array_push(k->c->arena, &k->effects, ctx)) {
            ck_set_oom(k);
            return;
        }
        ck_check_block(k, node->b);
        effect_ctx_t done = k->effects.items[--k->effects.len];

        /* Gather unjoined owned tasks' error types. */
        effect_exit_array_t owned_errs = {0};
        for (size_t si = 0; si < done.spawned.len; si++) {
            const spawned_handle_t *sh = &done.spawned.items[si];
            if (sh->joined || sh->err_ty == TYPE_NEVER || sh->err_ty == TYPE_NONE) {
                continue;
            }
            effect_add_exit_type(k, &done, id, NODE_NONE, sh->err_ty, true);
            bool oerr = false, ounk = false;
            add_exit_to_list(k, &owned_errs, &oerr, &ounk, id, NODE_NONE, sh->err_ty);
        }
        if (done.saw_spawn_unknown) {
            done.saw_unknown = true;
            ck_saw_unknown(k);
        }
        bool owned_pending = false;
        type_id_t owned_err_ty = ck_join_exit_types(k, &owned_errs, &owned_pending);
        if (owned_pending) {
            done.saw_unknown = true;
            ck_saw_unknown(k);
            ck_set_join_owned_err(k, id, TYPE_UNKNOWN);
        } else if (owned_err_ty == TYPE_NONE) {
            ck_set_join_owned_err(k, id, TYPE_NEVER);
        } else {
            ck_set_join_owned_err(k, id, owned_err_ty);
        }

        if (!is_bound) {
            if (done.saw_spawn_unknown) {
                record_effect_err(k, id, NODE_NONE, TYPE_UNKNOWN);
            } else if (owned_err_ty != TYPE_NONE && owned_err_ty != TYPE_NEVER &&
                       owned_err_ty != TYPE_ERROR) {
                record_effect_err(k, id, NODE_NONE, owned_err_ty);
            }
            return;
        }
        if ((k->c->names.flags[id] & RESOLVE_F_FALLS_OFF) != 0) {
            effect_add_exit_type(k, &done, id, NODE_NONE, TYPE_UNIT, false);
        }
        type_id_t bound_ty = TYPE_ERROR;
        bool wraps_result = false;
        if (done.saw_error) {
            bound_ty = TYPE_ERROR;
        } else if (done.saw_unknown) {
            bound_ty = TYPE_UNKNOWN;
            ck_saw_unknown(k);
        } else {
            bool saw_pending = false;
            type_id_t ok_ty = ck_join_exit_types(k, &done.ok_exits, &saw_pending);
            type_id_t err_ty = ck_join_exit_types(k, &done.err_exits, &saw_pending);
            if (ok_ty == TYPE_ERROR || err_ty == TYPE_ERROR) {
                bound_ty = TYPE_ERROR;
            } else if (saw_pending) {
                bound_ty = TYPE_UNKNOWN;
                ck_saw_unknown(k);
            } else if (err_ty == TYPE_NONE) {
                bound_ty = ok_ty == TYPE_NONE ? TYPE_UNIT : ok_ty;
            } else if (ok_ty == TYPE_NONE) {
                bound_ty = err_ty;
            } else {
                bound_ty = type_result(&k->c->types, ok_ty, err_ty);
                if (bound_ty == TYPE_NONE) {
                    ck_set_oom(k);
                    bound_ty = TYPE_ERROR;
                } else {
                    wraps_result = true;
                }
            }
            if (ck_type_has_pending(&k->c->types, bound_ty)) {
                ck_saw_unknown(k);
            }
        }
        if (bound_ty == TYPE_UNIT) {
            str_t name = ast_node_text(k->c->ast, node->a);
            REPORT(k, id, "cannot bind a value of type unit to '%.*s'", STR_ARG(name));
            bound_ty = TYPE_ERROR;
        }
        if (wraps_result && id >= k->inst->lo && id - k->inst->lo < k->inst->count) {
            k->inst->node_flags[id - k->inst->lo] |= CHECK_F_EFFECT_RESULT;
        }
        if (sym_id != SYMBOL_NONE) {
            const symbol_t *sym = &k->c->names.symbols.items[sym_id];
            if (sym->fn == k->inst->key.fn.node) {
                k->inst->slot_types[sym->slot.index] = bound_ty;
            }
        }
        ck_set_type(k, id, bound_ty);
        return;
    }

    /* Handle join: `- h` or `- r = h`. */
    type_id_t h_ty = ck_unwrap_pending(k, ck_check_expr(k, node->b));
    node_id_t h_expr = node->b;
    const ast_node_t *hn = ast_get(k->c->ast, h_expr);
    while (hn != nullptr && hn->kind == AST_GROUP) {
        h_expr = hn->a;
        hn = ast_get(k->c->ast, h_expr);
    }
    symbol_id_t h_sym = (hn != nullptr && hn->kind == AST_IDENT)
                            ? k->c->names.symbol_of[h_expr]
                            : SYMBOL_NONE;
    if (h_ty == TYPE_UNKNOWN) {
        ck_saw_unknown(k);
        if (sym_id != SYMBOL_NONE) {
            const symbol_t *sym = &k->c->names.symbols.items[sym_id];
            if (sym->fn == k->inst->key.fn.node) {
                k->inst->slot_types[sym->slot.index] = TYPE_UNKNOWN;
            }
        }
        ck_set_type(k, id, TYPE_UNKNOWN);
        return;
    }
    if (h_ty == TYPE_ERROR) {
        if (sym_id != SYMBOL_NONE) {
            const symbol_t *sym = &k->c->names.symbols.items[sym_id];
            if (sym->fn == k->inst->key.fn.node) {
                k->inst->slot_types[sym->slot.index] = TYPE_ERROR;
            }
        }
        ck_set_type(k, id, TYPE_ERROR);
        return;
    }
    if (!type_is_task(&k->c->types, h_ty)) {
        char buf[64];
        REPORT(k, node->b, "join expects a task handle, found %s",
               type_name(&k->c->types, h_ty, buf, sizeof buf));
        if (sym_id != SYMBOL_NONE) {
            const symbol_t *sym = &k->c->names.symbols.items[sym_id];
            if (sym->fn == k->inst->key.fn.node) {
                k->inst->slot_types[sym->slot.index] = TYPE_ERROR;
            }
        }
        ck_set_type(k, id, TYPE_ERROR);
        return;
    }
    if (h_sym != SYMBOL_NONE) {
        if (has_joined_sym(k, h_sym)) {
            const symbol_t *sym = &k->c->names.symbols.items[h_sym];
            REPORT(k, id, "task '%.*s' is joined more than once", STR_ARG(sym->name));
        } else if (!array_push(k->c->arena, &k->joined_syms, h_sym)) {
            ck_set_oom(k);
        }
        mark_spawned_joined(k, h_sym);
    }
    const task_sig_t *ts = type_task_sig(&k->c->types, h_ty);
    if (ts == nullptr) {
        return;
    }
    if (!is_bound) {
        if (ts->err != TYPE_NEVER) {
            record_effect_err(k, id, NODE_NONE, ts->err);
        }
        ck_set_type(k, id, TYPE_UNIT);
        return;
    }
    type_id_t bound_ty = TYPE_ERROR;
    bool wraps_result = false;
    bool unwraps_eff = false;
    if (in_effect_block(k) && ts->err != TYPE_NEVER) {
        /* Inside `&`, bound `- v = h` auto-unwraps fallible handles like a call. */
        record_effect_err(k, id, NODE_NONE, ts->err);
        bound_ty = ts->ok;
        unwraps_eff = true;
        if (bound_ty == TYPE_UNIT || bound_ty == TYPE_NEVER) {
            str_t name = ast_node_text(k->c->ast, node->a);
            REPORT(k, id, "cannot bind a value of type %s to '%.*s'",
                   bound_ty == TYPE_UNIT ? "unit" : "never", STR_ARG(name));
            bound_ty = TYPE_ERROR;
        }
    } else {
        if (ts->err == TYPE_NEVER) {
            bound_ty = ts->ok;
        } else if (ts->ok == TYPE_NEVER) {
            bound_ty = ts->err;
        } else {
            bound_ty = type_result(&k->c->types, ts->ok, ts->err);
            if (bound_ty == TYPE_NONE) {
                ck_set_oom(k);
                bound_ty = TYPE_ERROR;
            } else {
                wraps_result = true;
            }
        }
        if (bound_ty == TYPE_UNIT) {
            str_t name = ast_node_text(k->c->ast, node->a);
            REPORT(k, id, "cannot bind a value of type unit to '%.*s'", STR_ARG(name));
            bound_ty = TYPE_ERROR;
        }
    }
    if (ck_type_has_pending(&k->c->types, bound_ty)) {
        ck_saw_unknown(k);
    }
    if (id >= k->inst->lo && id - k->inst->lo < k->inst->count) {
        if (wraps_result) {
            k->inst->node_flags[id - k->inst->lo] |= CHECK_F_EFFECT_RESULT;
        }
        if (unwraps_eff) {
            k->inst->node_flags[id - k->inst->lo] |= CHECK_F_JOIN_UNWRAP;
        }
    }
    if (sym_id != SYMBOL_NONE) {
        const symbol_t *sym = &k->c->names.symbols.items[sym_id];
        if (sym->fn == k->inst->key.fn.node) {
            k->inst->slot_types[sym->slot.index] = bound_ty;
        }
    }
    ck_set_type(k, id, bound_ty);
}

static void check_loop(checker_t *k, node_id_t id, const ast_node_t *node) {
    ck_check_loop_invariants(k, id);
    size_t prev_loop_eff = k->loop_effect_depth;
    k->loop_effect_depth = k->effects.len;
    if (node->a != NODE_NONE) {
        /* For-in loop: `a..b` range (same integer type) or list `[T]`. */
        const ast_node_t *iter = ast_get(k->c->ast, node->b);
        type_id_t elem_ty = TYPE_ERROR;
        if (iter != nullptr && iter->kind == AST_BINARY && iter->op == TOK_DOT_DOT) {
            bool ll = ck_int_literal(k, iter->a) != NODE_NONE;
            bool lr = ck_int_literal(k, iter->b) != NODE_NONE;
            type_id_t lt = TYPE_ERROR;
            type_id_t rt = TYPE_ERROR;
            if (ll != lr) {
                node_id_t lit = ll ? iter->a : iter->b;
                type_id_t other = ck_check_expr(k, ll ? iter->b : iter->a);
                type_id_t own = type_is_int(other) ? ck_check_literal_as(k, lit, other)
                                : other == TYPE_UNKNOWN || other == TYPE_ERROR
                                    ? ck_literal_pending(k, lit)
                                    : ck_check_expr(k, lit);
                lt = ll ? own : other;
                rt = ll ? other : own;
            } else {
                lt = ck_check_expr(k, iter->a);
                rt = ck_check_expr(k, iter->b);
            }
            if (!type_is_sentinel(lt) && !type_is_int(lt)) {
                char a[32];
                REPORT(k, iter->a, "range bound must be an integer, found %s",
                       ck_tname(k, lt, a));
            } else if (!type_is_sentinel(rt) && !type_is_int(rt)) {
                char a[32];
                REPORT(k, iter->b, "range bound must be an integer, found %s",
                       ck_tname(k, rt, a));
            } else if (lt == TYPE_UNKNOWN || rt == TYPE_UNKNOWN) {
                ck_saw_unknown(k);
                elem_ty = TYPE_UNKNOWN;
            } else if (lt != TYPE_ERROR && rt != TYPE_ERROR) {
                if (lt != rt) {
                    char a[32];
                    char b[32];
                    REPORT(k, node->b,
                           "mismatched range bounds: %s and %s (no implicit conversion)",
                           ck_tname(k, lt, a), ck_tname(k, rt, b));
                } else {
                    elem_ty = lt;
                }
            }
            ck_set_type(k, node->b, elem_ty);
        } else {
            type_id_t ity = ck_check_expr(k, node->b);
            if (type_is_sentinel(ity)) {
                elem_ty = ity;
                if (ity == TYPE_UNKNOWN) {
                    ck_saw_unknown(k);
                }
            } else if (type_is_list(&k->c->types, ity)) {
                elem_ty = type_list_elem(&k->c->types, ity);
            } else if (ity == TYPE_STR || ity == TYPE_BYTES) {
                elem_ty = TYPE_UI8;
            } else {
                char a[32];
                REPORT(k, node->b, "cannot iterate over a value of type %s",
                       ck_tname(k, ity, a));
            }
        }
        const ast_node_t *pat_node = ast_get(k->c->ast, node->a);
        if (pat_node != nullptr && pat_node->kind == AST_TUPLE_PAT) {
            check_tuple_pat_types(k, node->a, elem_ty);
        } else {
            symbol_id_t vsym = k->c->names.symbol_of[node->a];
            if (vsym != SYMBOL_NONE) {
                const symbol_t *sym = &k->c->names.symbols.items[vsym];
                if (sym->fn == k->inst->key.fn.node) {
                    k->inst->slot_types[sym->slot.index] = elem_ty;
                }
            }
            ck_set_type(k, node->a, elem_ty);
        }
        check_block_branch(k, node->c);
        k->loop_effect_depth = prev_loop_eff;
        return;
    }
    if (node->b != NODE_NONE) {
        check_cond(k, node->b);
    }
    check_block_branch(k, node->c);
    k->loop_effect_depth = prev_loop_eff;
}

static void check_stmt(checker_t *k, node_id_t id) {
    const ast_node_t *node = ast_get(k->c->ast, id);
    if (node == nullptr || k->c->oom || resolve_unsupported(k->c->ast, id) != nullptr) {
        return;
    }
    if ((k->c->names.flags[id] & RESOLVE_F_TOO_DEEP) != 0 || !ck_enter(k, id)) {
        /*
         * Too deep, and reported once: what the statement returns is not
         * known, so the return type becomes TYPE_ERROR rather than what
         * the `^` checked so far give (unit with none).
         */
        k->inst->returned_error = true;
        return;
    }
    switch (node->kind) {
    case AST_PERCENT_SHAPE:
    case AST_AT_SHAPE:
        ck_check_shape_methods(k, id);
        break;
    case AST_EXPR_STMT:
        (void)ck_check_effect_rhs(k, node->a, TYPE_NONE);
        break;
    case AST_TILDE_BIND:
    case AST_DOLLAR_BIND:
    case AST_HASH_BIND: {
        node_list_t items = ast_kids(k->c->ast, id);
        for (uint32_t i = 0; i < items.len && !k->c->oom; i++) {
            check_bind_item(k, node->kind, items.items[i]);
        }
        break;
    }
    case AST_ASSIGN: {
        const ast_node_t *target_node = ast_get(k->c->ast, node->a);
        if (target_node != nullptr &&
            (target_node->kind == AST_FIELD || target_node->kind == AST_RECEIVER ||
             target_node->kind == AST_INDEX)) {
            ck_check_field_assign(k, node);
            break;
        }
        if ((k->c->names.flags[node->a] & RESOLVE_F_ASSIGN) == 0) {
            (void)ck_check_effect_rhs(k, node->b, TYPE_NONE);
            break;
        }
        symbol_id_t symbol = k->c->names.symbol_of[node->a];
        type_id_t target = ck_symbol_type(k, symbol);
        type_id_t value = ck_check_effect_assigned(k, node->b, target);
        ck_set_type(k, node->a, target);
        ck_check_assign_types(k, id, symbol, target, value);
        ck_clear_joined_sym(k, symbol);
        break;
    }
    case AST_IF:
        check_cond(k, node->a);
        check_block_branch(k, node->b);
        break;
    case AST_ELSE:
        if (node->a != NODE_NONE) {
            check_cond(k, node->a);
        }
        check_block_branch(k, node->b);
        break;
    case AST_RETURN:
        if (in_exit_block(k)) {
            effect_ctx_t *eff = &k->effects.items[k->effects.len - 1];
            type_id_t val_ty =
                node->a == NODE_NONE ? TYPE_UNIT : ck_check_effect_rhs(k, node->a, TYPE_NONE);
            if (eff->bound) {
                effect_add_exit_type(k, eff, id, node->a, val_ty, false);
            }
            mark_spawned_maybe_bypassed(k, k->effects.len);
            break;
        }
        if (ck_inst_info(k, k->inst)->is_task) {
            type_id_t val_ty =
                node->a == NODE_NONE ? TYPE_UNIT : ck_check_expr(k, node->a);
            ck_task_add_exit(k, id, node->a, val_ty, false);
            mark_spawned_maybe_bypassed(k, k->effect_base);
            break;
        }
        /*
         * `^ value` returns the value; a bare `^` returns unit (with a
         * `^ value` too it would be "none", and the return type is
         * TYPE_ERROR already: see fn_info_t.return_unsupported).
         */
        if (node->a != NODE_NONE && ck_int_literal(k, node->a) != NODE_NONE) {
            check_literal_return(k, id, node->a);
        } else if (node->a == NODE_NONE && k->inst->is_option && !ck_is_main(k->inst)) {
            /* Bare `^` in an option-shaped function is `none`, not `unit`. */
            break;
        } else {
            type_id_t cur_ret = ((k->inst->has_err_return || k->inst->is_option) && !ck_is_main(k->inst))
                                    ? k->inst->ok_type
                                    : k->inst->return_type;
            type_id_t rhint = (type_is_list(&k->c->types, cur_ret) ||
                               type_is_closure(&k->c->types, cur_ret))
                                  ? cur_ret
                                  : TYPE_NONE;
            check_return(k, id, node->a,
                         node->a == NODE_NONE ? TYPE_UNIT : ck_check_expr_hint(k, node->a, rhint));
        }
        mark_spawned_maybe_bypassed(k, k->effect_base);
        break;
    case AST_ERR_RETURN:
        if (in_exit_block(k)) {
            size_t bound_depth = 0;
            effect_ctx_t *bound = find_bound_effect(k, &bound_depth);
            if (bound != nullptr) {
                type_id_t ety = ck_check_expr(k, node->a);
                effect_add_exit_type(k, bound, id, node->a, ety, true);
                if (!bound->is_join) {
                    mark_spawned_maybe_bypassed(k, bound_depth);
                }
                break;
            }
            if (ck_inst_info(k, k->inst)->is_task) {
                type_id_t ety = ck_check_expr(k, node->a);
                ck_task_add_exit(k, id, node->a, ety, true);
                break;
            }
            if (!ck_is_main(k->inst) && !k->inst->has_err_return) {
                k->inst->has_err_return = true;
                k->inst->return_type = TYPE_UNKNOWN;
                ck_saw_unknown(k);
            }
        }
        if (ck_inst_info(k, k->inst)->is_task) {
            type_id_t ety = ck_check_expr(k, node->a);
            ck_task_add_exit(k, id, node->a, ety, true);
            break;
        }
        if (node->a != NODE_NONE && ck_int_literal(k, node->a) != NODE_NONE) {
            check_literal_err_return(k, id, node->a);
        } else {
            type_id_t ehint = (type_is_list(&k->c->types, k->inst->err_type) ||
                               type_is_closure(&k->c->types, k->inst->err_type))
                                  ? k->inst->err_type
                                  : TYPE_NONE;
            check_err_return(k, id, node->a, ck_check_expr_hint(k, node->a, ehint));
        }
        break;
    case AST_EFFECT:
        check_effect(k, id, node);
        break;
    case AST_SPAWN:
        check_spawn(k, id, node);
        break;
    case AST_JOIN:
        check_join(k, id, node);
        break;
    case AST_LOOP:
        check_loop(k, id, node);
        break;
    case AST_MATCH:
        check_match(k, id, node);
        break;
    case AST_BREAK:
    case AST_CONTINUE:
        mark_spawned_maybe_bypassed(k, k->loop_effect_depth);
        break;
    default:
        /*
         * AST_ERROR and unsupported nodes were reported by the resolve pass.
         */
        break;
    }
    ck_leave(k);
}

/*
 * Checks the statements of `block` that can run: the resolve pass flags
 * the first unreachable one (RESOLVE_F_UNREACHABLE), and it and the rest
 * of the block are not checked, so they add nothing to the return type.
 */
void ck_check_stmts(checker_t *k, node_id_t block) {
    if (block == 0 && k->inst == k->main && k->c->names.mods != nullptr) {
        const module_graph_t *mods = k->c->names.mods;
        for (uint32_t ti = 0; ti < mods->ntopo && !k->c->oom; ti++) {
            module_id_t mi = mods->topo_order[ti];
            const xo_module_t *mod = &mods->modules.items[mi];
            if (mod->is_entry || mod->is_virtual_runtime) {
                continue;
            }
            node_list_t mstmts = ast_kids(k->c->ast, mod->file_node);
            for (uint32_t si = 0; si < mstmts.len && !k->c->oom; si++) {
                node_id_t sid = mstmts.items[si];
                if (k->c->names.flags[sid] & RESOLVE_F_UNREACHABLE) {
                    break;
                }
                const ast_node_t *st = ast_get(k->c->ast, sid);
                if (st == nullptr || st->kind == AST_IMPORT || st->kind == AST_EXPORT) {
                    continue;
                }
                check_stmt(k, sid);
            }
        }
    }
    node_list_t stmts = ast_kids(k->c->ast, block);
    for (uint32_t i = 0; i < stmts.len && !k->c->oom; i++) {
        if (k->c->names.flags[stmts.items[i]] & RESOLVE_F_UNREACHABLE) {
            break;
        }
        check_stmt(k, stmts.items[i]);
    }
}


