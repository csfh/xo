/*
 * types/scope/stmt.c - Binding, block, statement, and reachability
 * resolution.
 */

#include "types/scope/internal.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "base/map.h"
#include "modules/loader.h"
#include "syntax/parser.h"
#include "types/types.h"

static void resolve_tuple_pat_decls(resolver_t *r, node_id_t pat_id, bind_kind_t kind) {
    const ast_node_t *pat = ast_get(r->ast, pat_id);
    if (pat == nullptr || pat->kind != AST_TUPLE_PAT) {
        return;
    }
    node_list_t elems = ast_kids(r->ast, pat_id);
    for (uint32_t i = 0; i < elems.len; i++) {
        const ast_node_t *el = ast_get(r->ast, elems.items[i]);
        if (el == nullptr) {
            continue;
        }
        if (el->kind == AST_TUPLE_PAT) {
            resolve_tuple_pat_decls(r, elems.items[i], kind);
        } else if (el->kind == AST_IDENT) {
            node_id_t eid = elems.items[i];
            if (kind == BIND_TILDE) {
                str_t ename = sc_ident_name(r->ast, eid);
                symbol_id_t target = SYMBOL_NONE;
                lookup_t found = sc_lookup(r, ename, &target);
                if (found == LOOKUP_FOUND || found == LOOKUP_OUTER) {
                    r->out->flags[eid] |= RESOLVE_F_ASSIGN;
                    sc_resolve_assign_to(r, eid, eid, target);
                    continue;
                }
                if (found == LOOKUP_CAPTURE) {
                    sc_report_capture(r, eid, ename, true);
                }
            }
            (void)sc_declare(r, eid, eid, kind, NODE_NONE);
        }
    }
}

/* Resolves one item of a `$`, `~`, or `#` statement of kind `stmt_kind`. */
static void resolve_bind_item(resolver_t *r, ast_kind_t stmt_kind, node_id_t id) {
    const ast_node_t *item = ast_get(r->ast, id);
    if (item == nullptr || item->kind != AST_BIND_ITEM) {
        return;
    }
    const ast_node_t *init = ast_get(r->ast, item->b);
    const ast_node_t *name_node = ast_get(r->ast, item->a);
    if (name_node != nullptr && name_node->kind == AST_TUPLE_PAT) {
        if (stmt_kind == AST_HASH_BIND) {
            REPORT(r, item->a, "tuple destructuring is not allowed in '#' constant bindings");
        }
        sc_resolve_expr(r, item->b);
        if (stmt_kind != AST_HASH_BIND) {
            resolve_tuple_pat_decls(r, item->a,
                                    stmt_kind == AST_TILDE_BIND ? BIND_TILDE : BIND_DOLLAR);
        }
        return;
    }
    if (name_node == nullptr || name_node->kind != AST_IDENT) {
        sc_resolve_expr(r, item->b);
        return;
    }
    str_t name = sc_ident_name(r->ast, item->a);

    if ((r->predeclared[id] & ~PREDECLARED_SHADOW) == PREDECLARED) {
        if ((r->predeclared[id] & PREDECLARED_SHADOW) != 0) {
            REPORT(r, item->a,
                   "'%.*s' is already declared outside this function (names cannot be shadowed)",
                   STR_ARG(name));
        }
        r->predeclared[id] = BOUND;
    }
    symbol_id_t target = SYMBOL_NONE;
    lookup_t found = stmt_kind == AST_TILDE_BIND ? sc_lookup(r, name, &target) : LOOKUP_MISSING;
    if (found == LOOKUP_FOUND || found == LOOKUP_OUTER) {
        /*
         * `~ name = value` on a name this namespace binds reassigns it; on
         * an outer function or constant, it is reported as assigning a `$`
         * or `#` binding.
         */
        if (init == nullptr) {
            REPORT(r, id, "binding requires an initializer");
            return;
        }
        sc_resolve_expr(r, item->b);
        /* Keep RESOLVE_F_ASSIGN even on rejection so check_bind_item() does
         * not fall through into new-binding checks and emit cascades. */
        r->out->flags[id] |= RESOLVE_F_ASSIGN;
        sc_resolve_assign_to(r, item->a, id, target);
        return;
    }
    if (found == LOOKUP_CAPTURE) {
        /*
         * `~` on a `$` or `~` bound outside the function would assign it,
         * which closed functions cannot do. The name is still declared as a
         * local below, so its later uses here do not report again.
         */
        sc_report_capture(r, item->a, name, true);
    }

    if (init == nullptr) {
        REPORT(r, id, "binding requires an initializer");
    } else if (init->kind == AST_FUNCTION) {
        sc_resolve_function(r, item->b, name);
    } else {
        sc_resolve_expr(r, item->b);
    }
    if (stmt_kind == AST_HASH_BIND && init != nullptr) {
        sc_check_constant(r, id);
    } else if (stmt_kind == AST_HASH_BIND && !sc_screaming_snake(name)) {
        REPORT(r, item->a, "'#' constant name '%.*s' must be SCREAMING_SNAKE_CASE",
               STR_ARG(name));
    }
    if (r->predeclared[id] != NOT_PREDECLARED) {
        return;
    }
    bind_kind_t kind = stmt_kind == AST_TILDE_BIND ? BIND_TILDE
                       : stmt_kind == AST_HASH_BIND ? BIND_HASH
                                                    : BIND_DOLLAR;
    node_id_t fn_value =
        (stmt_kind != AST_TILDE_BIND && init != nullptr && init->kind == AST_FUNCTION) ? item->b
                                                                                       : NODE_NONE;
    sc_declare(r, item->a, id, kind, fn_value);
}

/* Resolves a block in a scope of its own. */
static void resolve_block(resolver_t *r, node_id_t id) {
    const ast_node_t *node = ast_get(r->ast, id);
    if (node == nullptr || node->kind != AST_BLOCK) {
        if (node != nullptr && node->kind == AST_ERROR) {
            r->out->has_errors = true;
        }
        if (r->dead == 0) {
            r->fn->cut = true;
        }
        return;
    }
    scope_t *scope = sc_push_scope(r, id, false);
    if (scope == nullptr) {
        return;
    }
    sc_resolve_stmts(r, id);
    sc_pop_scope(r, scope);
}


/* Resolves a spawned task body (`AST_BLOCK` or `AST_CLOSURE`) as its own function record. */
static void resolve_task_body(resolver_t *r, node_id_t spawn_id, node_id_t block_id) {
    fn_info_t info = {
        .node = spawn_id,
        .body = block_id,
        .is_task = true,
        .shape = SHAPE_NONE,
        .recv_sym = SYMBOL_NONE,
    };
    sc_subtree_range(r, block_id, &info.lo, &info.hi);
    uint32_t index = (uint32_t)r->out->fns.len;
    if (r->out->oom || !array_push(r->arena, &r->out->fns, info)) {
        sc_set_oom(r);
        return;
    }
    r->out->fn_index[spawn_id] = index;

    fn_ctx_t *outer_fn = r->fn;
    fn_ctx_t ctx = {
        .parent = outer_fn,
        .fn = spawn_id,
        .loop = NODE_NONE,
        .bare_return = NODE_NONE,
        .shape = SHAPE_NONE,
    };
    r->fn = &ctx;
    scope_t *scope = sc_push_scope(r, block_id, false);
    if (scope != nullptr) {
        ctx.body_scope = scope->id;
        const ast_node_t *body = ast_get(r->ast, block_id);
        if (body != nullptr && body->kind == AST_BLOCK) {
            sc_resolve_stmts(r, block_id);
        } else {
            ctx.cut = true;
        }
        sc_pop_scope(r, scope);
    }
    r->fn = outer_fn;

    bool falls_off = sc_walked_completes(r, block_id);
    fn_info_t *done = &r->out->fns.items[index];
    done->nslots = ctx.nslots;
    done->captures = ctx.captures;
    done->parent_fn = outer_fn != nullptr ? outer_fn->fn : NODE_NONE;
    done->body_scope = ctx.body_scope;
    done->falls_off = falls_off;
    done->has_err_return = ctx.error_return;
    done->has_unbound_effect = ctx.has_unbound_effect;
    done->has_val_return = ctx.value_return;
    /* Task bodies allow `^ val` together with bare `^` or falling off (unit). */
    done->return_unsupported = ctx.cut;
}

/* Resolves statement `id`. */
static void resolve_stmt(resolver_t *r, node_id_t id) {
    const ast_node_t *node = ast_get(r->ast, id);
    if (node == nullptr || r->out->oom) {
        return;
    }
    /* Unreachable code adds nothing to the function's returns. */
    bool live = r->dead == 0;
    if (node->kind == AST_ERR_RETURN) {
        if (r->fn->bound_effect_depth == 0 && r->fn->bound_join_depth == 0) {
            r->fn->error_return = r->fn->error_return || live;
        }
        if (sc_enter(r, id)) {
            sc_resolve_expr(r, node->a);
            sc_leave(r);
        }
        return;
    }
    const char *unsupported = resolve_unsupported(r->ast, id);
    if (unsupported != nullptr) {
        REPORT(r, id, "%s", unsupported);
        if (live && node->kind == AST_LOOP) {
            r->fn->cut = true;
        }
        return;
    }
    if (!sc_enter(r, id)) {
        return;
    }
    switch (node->kind) {
    case AST_IMPORT:
        if (!r->scope->file) {
            REPORT(r, id, "imports are only allowed at file scope");
        } else if (r->mods == nullptr) {
            REPORT(r, id, "imports require the module loader");
        }
        break;
    case AST_EXPORT:
        if (!r->scope->file) {
            REPORT(r, id, "exports are only allowed at file scope");
        } else if (r->mods == nullptr) {
            REPORT(r, id, "export requires the module loader");
        }
        break;
    case AST_PERCENT_SHAPE:
    case AST_AT_SHAPE:
        sc_resolve_shape_block(r, id, node);
        break;
    case AST_RETURN:
        /*
         * Inside an `&` effect block or `- { ... }` join block, `^` ends the
         * innermost block rather than the enclosing function. Outside one,
         * `^ value` returns and a bare `^` returns unit (or "none" in a
         * function that also returns values).
         */
        if (r->fn->effect_depth > 0 || r->fn->join_depth > 0) {
            if (live) {
                if (r->fn->innermost_is_join) {
                    r->fn->join_has_return = true;
                } else {
                    r->fn->effect_has_return = true;
                }
            }
        } else if (!live) {
            /* Unreachable: not one of the function's returns. */
            r->fn->dead_value_return = r->fn->dead_value_return || node->a != NODE_NONE;
        } else if (node->a == NODE_NONE) {
            r->fn->bare_return = r->fn->bare_return == NODE_NONE ? id : r->fn->bare_return;
        } else {
            r->fn->value_return = true;
        }
        sc_resolve_expr(r, node->a);
        break;
    case AST_EFFECT: {
        bool is_bound = node->a != NODE_NONE;
        if (!is_bound && r->fn->bound_effect_depth == 0 && r->fn->bound_join_depth == 0 && live) {
            r->fn->has_unbound_effect = true;
        }
        bool outer_eff_ret = r->fn->effect_has_return;
        bool outer_is_join = r->fn->innermost_is_join;
        r->fn->effect_depth++;
        if (is_bound) {
            r->fn->bound_effect_depth++;
        }
        r->fn->effect_has_return = false;
        r->fn->innermost_is_join = false;
        resolve_block(r, node->b);
        bool eff_has_ret = r->fn->effect_has_return;
        bool body_completes = sc_walked_completes(r, node->b);
        if (body_completes) {
            r->out->flags[id] |= RESOLVE_F_FALLS_OFF;
        }
        r->reach[id] = REACH_WALKED | ((is_bound || body_completes || eff_has_ret) ? REACH_COMPLETES : 0);
        r->fn->effect_has_return = outer_eff_ret;
        r->fn->innermost_is_join = outer_is_join;
        if (is_bound) {
            r->fn->bound_effect_depth--;
        }
        r->fn->effect_depth--;
        if (is_bound) {
            const ast_node_t *name_node = ast_get(r->ast, node->a);
            if (name_node != nullptr && name_node->kind == AST_IDENT) {
                (void)sc_declare(r, node->a, id, BIND_DOLLAR, NODE_NONE);
            }
        }
        break;
    }
    case AST_SPAWN: {
        if (r->contract != CONTRACT_NONE) {
            REPORT(r, id, "a contract cannot spawn a task (contracts must be pure)");
            r->out->flags[id] |= RESOLVE_F_REJECTED;
            break;
        }
        const ast_node_t *body = ast_get(r->ast, node->b);
        if (body != nullptr && (body->kind == AST_BLOCK || body->kind == AST_CLOSURE)) {
            node_id_t block_id = node->b;
            if (body->kind == AST_CLOSURE) {
                /* Validate optional `[caps]` names in the spawner's scope. */
                node_list_t caps = ast_kids(r->ast, node->b);
                for (uint32_t i = 0; i < caps.len; i++) {
                    str_t cname = sc_ident_name(r->ast, caps.items[i]);
                    symbol_id_t csym = SYMBOL_NONE;
                    if (cname.len > 0 && sc_lookup(r, cname, &csym) == LOOKUP_MISSING) {
                        REPORT(r, caps.items[i], "unknown capture '%.*s' in spawn",
                               STR_ARG(cname));
                    }
                }
                block_id = body->a;
            }
            resolve_task_body(r, id, block_id);
        } else if (body != nullptr && body->kind == AST_CALL) {
            sc_resolve_expr(r, node->b);
        } else if (body != nullptr && body->kind == AST_ERROR) {
            r->out->has_errors = true;
            r->out->flags[id] |= RESOLVE_F_REJECTED;
        } else {
            REPORT(r, node->b != NODE_NONE ? node->b : id, "spawn expects a block or a call");
            r->out->flags[id] |= RESOLVE_F_REJECTED;
        }
        if (node->a != NODE_NONE) {
            const ast_node_t *name_node = ast_get(r->ast, node->a);
            if (name_node != nullptr && name_node->kind == AST_IDENT) {
                (void)sc_declare(r, node->a, id, BIND_DOLLAR, NODE_NONE);
            }
        }
        break;
    }
    case AST_JOIN: {
        if (r->contract != CONTRACT_NONE) {
            REPORT(r, id, "a contract cannot join a task (contracts must be pure)");
            r->out->flags[id] |= RESOLVE_F_REJECTED;
            break;
        }
        bool is_bound = node->a != NODE_NONE;
        const ast_node_t *body = ast_get(r->ast, node->b);
        if (body != nullptr && body->kind == AST_BLOCK) {
            if (!is_bound && r->fn->bound_effect_depth == 0 && r->fn->bound_join_depth == 0 &&
                live) {
                r->fn->has_unbound_effect = true;
            }
            bool outer_join_ret = r->fn->join_has_return;
            bool outer_is_join = r->fn->innermost_is_join;
            r->fn->join_depth++;
            if (is_bound) {
                r->fn->bound_join_depth++;
            }
            r->fn->join_has_return = false;
            r->fn->innermost_is_join = true;
            resolve_block(r, node->b);
            bool join_has_ret = r->fn->join_has_return;
            bool body_completes = sc_walked_completes(r, node->b);
            if (body_completes) {
                r->out->flags[id] |= RESOLVE_F_FALLS_OFF;
            }
            r->reach[id] = REACH_WALKED |
                           ((is_bound || body_completes || join_has_ret) ? REACH_COMPLETES : 0);
            r->fn->join_has_return = outer_join_ret;
            r->fn->innermost_is_join = outer_is_join;
            if (is_bound) {
                r->fn->bound_join_depth--;
            }
            r->fn->join_depth--;
        } else {
            sc_resolve_expr(r, node->b);
            if ((!is_bound || r->fn->effect_depth > 0) &&
                r->fn->bound_effect_depth == 0 && r->fn->bound_join_depth == 0 && live) {
                r->fn->has_unbound_effect = true;
            }
        }
        if (is_bound) {
            const ast_node_t *name_node = ast_get(r->ast, node->a);
            if (name_node != nullptr && name_node->kind == AST_IDENT) {
                (void)sc_declare(r, node->a, id, BIND_DOLLAR, NODE_NONE);
            }
        }
        break;
    }
    case AST_EXPR_STMT:
        sc_resolve_expr(r, node->a);
        break;
    case AST_TILDE_BIND:
    case AST_DOLLAR_BIND:
    case AST_HASH_BIND: {
        node_list_t items = ast_kids(r->ast, id);
        for (uint32_t i = 0; i < items.len; i++) {
            resolve_bind_item(r, node->kind, items.items[i]);
        }
        break;
    }
    case AST_ASSIGN: {
        const ast_node_t *target = ast_get(r->ast, node->a);
        if (target != nullptr && target->kind == AST_TUPLE_INDEX) {
            sc_resolve_expr(r, node->b);
            sc_resolve_expr(r, node->a);
            REPORT(r, node->a, "cannot assign to tuple element: tuples are immutable");
            break;
        }
        if (target != nullptr && (target->kind == AST_FIELD || target->kind == AST_RECEIVER ||
                                  target->kind == AST_INDEX)) {
            sc_resolve_field_assign(r, node);
            break;
        }
        sc_resolve_expr(r, node->b);
        if (target != nullptr && target->kind == AST_IDENT) {
            str_t name = sc_ident_name(r->ast, node->a);
            symbol_id_t symbol = SYMBOL_NONE;
            switch (sc_lookup(r, name, &symbol)) {
            case LOOKUP_FOUND:
                sc_resolve_assign_to(r, node->a, node->a, symbol);
                break;
            case LOOKUP_OUTER:
                /* An outer function or constant: `$` or `#`, so this reports. */
                sc_resolve_assign_to(r, node->a, node->a, symbol);
                break;
            case LOOKUP_CAPTURE:
                sc_report_capture(r, node->a, name, true);
                break;
            case LOOKUP_MISSING:
                sc_report_missing(r, node->a, name, true);
                break;
            }
        }
        break;
    }
    case AST_IF:
    case AST_ELSE:
        sc_resolve_expr(r, node->a);
        resolve_block(r, node->b);
        break;
    case AST_BREAK:
        if (r->fn->loops == 0) {
            REPORT(r, id, "'<' (break) outside a loop");
        } else if (live) {
            r->reach[r->fn->loop] |= REACH_BREAKS;
        }
        break;
    case AST_CONTINUE:
        if (r->fn->loops == 0) {
            REPORT(r, id, "'>' (continue) outside a loop");
        }
        break;
    case AST_LOOP: {
        if (node->a != NODE_NONE) {
            /* For-in loop: allow `a..b` directly in `node->b` (nowhere else). */
            const ast_node_t *iter = ast_get(r->ast, node->b);
            if (iter != nullptr && iter->kind == AST_BINARY && iter->op == TOK_DOT_DOT) {
                sc_resolve_expr(r, iter->a);
                sc_resolve_expr(r, iter->b);
            } else {
                sc_resolve_expr(r, node->b);
            }
            sc_resolve_loop_invariants(r, id);
            node_id_t outer_loop = r->fn->loop;
            r->fn->loops++;
            r->fn->loop = id;
            scope_t *body_scope = sc_push_scope(r, node->c, false);
            if (body_scope != nullptr) {
                const ast_node_t *var_node = ast_get(r->ast, node->a);
                if (var_node != nullptr && var_node->kind == AST_TUPLE_PAT) {
                    resolve_tuple_pat_decls(r, node->a, BIND_DOLLAR);
                } else if (var_node != nullptr && var_node->kind == AST_IDENT) {
                    (void)sc_declare(r, node->a, node->a, BIND_DOLLAR, NODE_NONE);
                }
                sc_resolve_stmts(r, node->c);
                sc_pop_scope(r, body_scope);
            }
            r->fn->loop = outer_loop;
            r->fn->loops--;
            break;
        }
        sc_resolve_expr(r, node->b);
        sc_resolve_loop_invariants(r, id);
        node_id_t outer_loop = r->fn->loop;
        r->fn->loops++;
        r->fn->loop = id;
        resolve_block(r, node->c);
        r->fn->loop = outer_loop;
        r->fn->loops--;
        break;
    }
    case AST_MATCH: {
        sc_resolve_expr(r, node->a);
        node_list_t arms = ast_kids(r->ast, id);
        if (arms.len == 0) {
            REPORT(r, id, "a match needs at least one arm");
        }
        node_id_t default_arm = NODE_NONE;
        bool saw_true = false;
        bool saw_false = false;
        bool saw_dollar = false;
        bool saw_bang = false;
        bool saw_percent = false;
        bool any_arm_completes = false;
        array_t(shape_id_t) seen_shapes = {0};
        for (uint32_t i = 0; i < arms.len; i++) {
            node_id_t arm_id = arms.items[i];
            const ast_node_t *arm = ast_get(r->ast, arm_id);
            if (arm == nullptr) {
                continue;
            }
            if (default_arm != NODE_NONE) {
                if (i == default_arm + 1) {
                    REPORT(r, arm_id,
                           "unreachable code: nothing after the ':' arm on line %" PRIu32
                           " can run",
                           sc_node_line(r->ast, arms.items[default_arm]));
                }
                r->out->flags[arm_id] |= RESOLVE_F_UNREACHABLE;
                r->dead++;
                const char *arm_unsupported = resolve_unsupported(r->ast, arm_id);
                if (arm_unsupported == nullptr) {
                    if (arm->kind == AST_ARM_COND) {
                        node_list_t conds = ast_kids(r->ast, arm_id);
                        for (uint32_t j = 0; j < conds.len; j++) {
                            sc_resolve_expr(r, conds.items[j]);
                        }
                    }
                    resolve_block(r, sc_arm_block(arm));
                }
                r->dead--;
                continue;
            }
            if (arm->kind == AST_ERROR) {
                r->out->has_errors = true;
                if (live) {
                    r->fn->cut = true;
                }
                continue;
            }
            const char *arm_unsupported = resolve_unsupported(r->ast, arm_id);
            if (arm_unsupported != nullptr) {
                REPORT(r, arm_id, "%s", arm_unsupported);
                if (live) {
                    r->fn->cut = true;
                }
                continue;
            }
            bool dup_bool = (arm->kind == AST_ARM_PIPE && saw_true) ||
                            (arm->kind == AST_ARM_FALSE && saw_false);
            if (dup_bool) {
                REPORT(r, arm_id, "unreachable code: duplicate '%s' arm",
                       arm->kind == AST_ARM_PIPE ? "|" : "_");
                r->out->flags[arm_id] |= RESOLVE_F_UNREACHABLE;
                r->dead++;
                resolve_block(r, sc_arm_block(arm));
                r->dead--;
                continue;
            }
            if (arm->kind == AST_ARM_DOLLAR || arm->kind == AST_ARM_BANG) {
                bool is_ok = arm->kind == AST_ARM_DOLLAR;
                if ((is_ok && saw_dollar) || (!is_ok && saw_bang)) {
                    REPORT(r, arm_id, "duplicate '%s' match arm", is_ok ? "$" : "!");
                    r->out->flags[arm_id] |= RESOLVE_F_UNREACHABLE;
                    r->dead++;
                    scope_t *bscope = sc_push_scope(r, arm->b, false);
                    if (bscope != nullptr) {
                        const ast_node_t *bind_n = ast_get(r->ast, arm->a);
                        if (bind_n != nullptr && bind_n->kind == AST_IDENT) {
                            (void)sc_declare(r, arm->a, arm->a, BIND_DOLLAR, NODE_NONE);
                        }
                        sc_resolve_stmts(r, arm->b);
                        sc_pop_scope(r, bscope);
                    }
                    r->dead--;
                    continue;
                }
                if (is_ok) {
                    saw_dollar = true;
                } else {
                    saw_bang = true;
                }
                scope_t *bscope = sc_push_scope(r, arm->b, false);
                if (bscope != nullptr) {
                    const ast_node_t *bind_n = ast_get(r->ast, arm->a);
                    if (bind_n != nullptr && bind_n->kind == AST_IDENT) {
                        (void)sc_declare(r, arm->a, arm->a, BIND_DOLLAR, NODE_NONE);
                    }
                    sc_resolve_stmts(r, arm->b);
                    sc_pop_scope(r, bscope);
                }
                any_arm_completes = any_arm_completes || sc_walked_completes(r, arm->b);
                continue;
            }
            if (arm->kind == AST_ARM_PERCENT) {
                saw_percent = true;
                str_t sname = sc_ident_name(r->ast, arm->a);
                shape_id_t sid = sc_find_shape_in_mod(r, sname);
                if (sid == SHAPE_NONE) {
                    REPORT(r, arm->a, "unknown shape '%.*s'", STR_ARG(sname));
                    resolve_block(r, arm->b);
                    any_arm_completes = any_arm_completes || sc_walked_completes(r, arm->b);
                    continue;
                }
                bool dup_shape = false;
                for (size_t s = 0; s < seen_shapes.len; s++) {
                    if (seen_shapes.items[s] == sid) {
                        dup_shape = true;
                        break;
                    }
                }
                if (dup_shape) {
                    REPORT(r, arm_id, "duplicate '%% %.*s' match arm", STR_ARG(sname));
                    r->out->flags[arm_id] |= RESOLVE_F_UNREACHABLE;
                    r->dead++;
                    shape_id_t outer_sh = r->fn->shape;
                    r->fn->shape = sid;
                    resolve_block(r, arm->b);
                    r->fn->shape = outer_sh;
                    r->dead--;
                    continue;
                }
                if (!array_push(r->arena, &seen_shapes, sid)) {
                    sc_set_oom(r);
                }
                r->out->shape_of[arm_id] = sid;
                r->out->shape_of[arm->a] = sid;
                shape_id_t outer_sh = r->fn->shape;
                r->fn->shape = sid;
                resolve_block(r, arm->b);
                r->fn->shape = outer_sh;
                any_arm_completes = any_arm_completes || sc_walked_completes(r, arm->b);
                continue;
            }
            if (arm->kind == AST_ARM_PIPE) {
                saw_true = true;
            } else if (arm->kind == AST_ARM_FALSE) {
                saw_false = true;
            } else if (arm->kind == AST_ARM_COLON) {
                default_arm = i;
            }
            if (arm->kind == AST_ARM_COND) {
                node_list_t conds = ast_kids(r->ast, arm_id);
                for (uint32_t j = 0; j < conds.len; j++) {
                    sc_resolve_expr(r, conds.items[j]);
                }
            }
            resolve_block(r, arm->a);
            any_arm_completes = any_arm_completes || sc_walked_completes(r, arm->a);
        }
        if (live && saw_percent && default_arm == NODE_NONE && !any_arm_completes) {
            r->fn->has_percent_match = true;
        }
        break;
    }
    default:
        if (node->kind == AST_ERROR) {
            r->out->has_errors = true;
            if (live) {
                r->fn->cut = true;
            }
        }
        break;
    }
    sc_leave(r);
}

/* True when `stmt` may follow `prev` as an else: `prev` is `?` or `: cond`. */
static bool else_may_follow(const ast_node_t *prev) {
    return prev != nullptr &&
           (prev->kind == AST_IF || (prev->kind == AST_ELSE && prev->a != NODE_NONE));
}

/*
 * Resolves the statements of `block` in the current scope, and finds
 * where they stop being reachable (see "Reachability" in types/scope.h):
 * after the first statement that cannot complete, the rest of the block is
 * unreachable code, reported at its first statement and resolved silently.
 * Records in `reach` whether control can reach the end of the block.
 *
 * An if / else chain is a `?` statement and the `:` statements after it;
 * whether it can complete is known at its last link, from the blocks of
 * all its links. Each block's own walk recorded that already, so nothing
 * is walked twice.
 */
void sc_resolve_stmts(resolver_t *r, node_id_t block) {
    sc_predeclare_functions(r, block);
    node_list_t stmts = ast_kids(r->ast, block);
    /* The statement after which nothing runs, once found. */
    node_id_t stop = NODE_NONE;
    /* The `?` of the if / else chain being walked, and whether a block of it completes. */
    node_id_t chain = NODE_NONE;
    bool chain_completes = false;
    /* True from the first unreachable statement on. */
    bool quiet = false;
    for (uint32_t i = 0; i < stmts.len && !r->out->oom; i++) {
        r->scope->cur = i;
        node_id_t id = stmts.items[i];
        const ast_node_t *stmt = ast_get(r->ast, id);
        if (stop != NODE_NONE && !quiet) {
            /* The first unreachable statement: report it, then go quiet. */
            sc_report_unreachable(r, id, stop);
            r->out->flags[id] |= RESOLVE_F_UNREACHABLE;
            quiet = true;
            r->dead++;
        }
        const ast_node_t *prev = i > 0 ? ast_get(r->ast, stmts.items[i - 1]) : nullptr;
        bool links = stmt != nullptr && stmt->kind == AST_ELSE && else_may_follow(prev);
        if (stmt != nullptr && stmt->kind == AST_ELSE && !links) {
            REPORT(r, id, "':' else must follow a '?' or a conditional ':'");
        }
        resolve_stmt(r, id);
        if (stop != NODE_NONE || stmt == nullptr) {
            continue;
        }
        switch (stmt->kind) {
        case AST_RETURN:
            stop = id;
            break;
        case AST_ERR_RETURN:
            /* Inside a function, task, effect block, or join block, `!` ends the current block. */
            stop = (r->fn->fn != 0 || r->fn->effect_depth > 0 || r->fn->join_depth > 0)
                       ? id
                       : NODE_NONE;
            break;
        case AST_EFFECT:
            if (stmt->a == NODE_NONE && !sc_walked_completes(r, id)) {
                stop = id;
            }
            break;
        case AST_JOIN: {
            const ast_node_t *jbody = ast_get(r->ast, stmt->b);
            if (stmt->a == NODE_NONE && jbody != nullptr && jbody->kind == AST_BLOCK &&
                !sc_walked_completes(r, id)) {
                stop = id;
            }
            break;
        }
        case AST_BREAK:
        case AST_CONTINUE:
            /* Outside a loop it was reported and leaves nothing. */
            stop = r->fn->loops > 0 ? id : NODE_NONE;
            break;
        case AST_IF:
        case AST_ELSE: {
            if (stmt->kind == AST_IF || !links) {
                chain = stmt->kind == AST_IF ? id : NODE_NONE;
                chain_completes = false;
            }
            chain_completes = chain_completes || sc_walked_completes(r, stmt->b);
            const ast_node_t *next = i + 1 < stmts.len ? ast_get(r->ast, stmts.items[i + 1]) : nullptr;
            bool continues = next != nullptr && next->kind == AST_ELSE && else_may_follow(stmt);
            if (!continues && chain != NODE_NONE && stmt->kind == AST_ELSE &&
                stmt->a == NODE_NONE && !chain_completes) {
                stop = chain;
            }
            break;
        }
        case AST_MATCH:
            if (!sc_match_completes(r, id)) {
                stop = id;
            }
            break;
        case AST_LOOP:
            if (!sc_loop_completes(r, stmt, id)) {
                stop = id;
            }
            break;
        default:
            break;
        }
    }
    if (quiet) {
        r->dead--;
    }
    r->reach[block] = REACH_WALKED | (stop == NODE_NONE ? REACH_COMPLETES : 0);
}

