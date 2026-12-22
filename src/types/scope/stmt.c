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

/* Resolves one item of a `$`, `~`, or `#` statement of kind `stmt_kind`. */
static void resolve_bind_item(resolver_t *r, ast_kind_t stmt_kind, node_id_t id) {
    const ast_node_t *item = ast_get(r->ast, id);
    if (item == nullptr || item->kind != AST_BIND_ITEM) {
        return;
    }
    const ast_node_t *init = ast_get(r->ast, item->b);
    const ast_node_t *name_node = ast_get(r->ast, item->a);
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


/* Resolves statement `id`. */
static void resolve_stmt(resolver_t *r, node_id_t id) {
    const ast_node_t *node = ast_get(r->ast, id);
    if (node == nullptr || r->out->oom) {
        return;
    }
    /* Unreachable code adds nothing to the function's returns. */
    bool live = r->dead == 0;
    if (node->kind == AST_ERR_RETURN) {
        if (r->fn->bound_effect_depth == 0) {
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
        if (live && (node->kind == AST_LOOP || node->kind == AST_SPAWN ||
                     node->kind == AST_JOIN)) {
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
         * Inside an `&` effect block, `^` ends the block rather than the
         * enclosing function. Outside one, `^ value` returns and a bare `^`
         * returns unit (or "none" in a function that also returns values).
         */
        if (r->fn->effect_depth > 0) {
            if (live) {
                r->fn->effect_has_return = true;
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
        if (!is_bound && r->fn->bound_effect_depth == 0 && live) {
            r->fn->has_unbound_effect = true;
        }
        bool outer_eff_ret = r->fn->effect_has_return;
        r->fn->effect_depth++;
        if (is_bound) {
            r->fn->bound_effect_depth++;
        }
        r->fn->effect_has_return = false;
        resolve_block(r, node->b);
        bool eff_has_ret = r->fn->effect_has_return;
        bool body_completes = sc_walked_completes(r, node->b);
        if (body_completes) {
            r->out->flags[id] |= RESOLVE_F_FALLS_OFF;
        }
        r->reach[id] = REACH_WALKED | ((is_bound || body_completes || eff_has_ret) ? REACH_COMPLETES : 0);
        r->fn->effect_has_return = outer_eff_ret;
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
                if (var_node != nullptr && var_node->kind == AST_IDENT) {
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
            /* Inside a function or effect block, `!` ends the current block. */
            stop = (r->fn->fn != 0 || r->fn->effect_depth > 0) ? id : NODE_NONE;
            break;
        case AST_EFFECT:
            if (stmt->a == NODE_NONE && !sc_walked_completes(r, id)) {
                stop = id;
            }
            break;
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

