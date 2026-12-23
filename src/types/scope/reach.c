/*
 * types/scope/reach.c - Reachability, exhaustive match, and option-shape checks.
 */

#include "types/scope/internal.h"

/*
 * Stores in `*lo` / `*hi` the smallest and largest node id in the subtree
 * of `root`, walking a, b, c, and kids with an explicit stack so a deep
 * chain cannot overflow the C stack.
 */
void sc_subtree_range(resolver_t *r, node_id_t root, node_id_t *lo, node_id_t *hi) {
    *lo = root;
    *hi = root;
    r->stack.len = 0;
    if (!array_push(r->arena, &r->stack, root)) {
        sc_set_oom(r);
        return;
    }
    while (r->stack.len > 0) {
        node_id_t id = array_pop(&r->stack);
        const ast_node_t *node = ast_get(r->ast, id);
        if (node == nullptr) {
            continue;
        }
        *lo = id < *lo ? id : *lo;
        *hi = id > *hi ? id : *hi;
        node_id_t slots[3] = {node->a, node->b, node->c};
        for (int i = 0; i < 3; i++) {
            if (slots[i] != NODE_NONE && !array_push(r->arena, &r->stack, slots[i])) {
                sc_set_oom(r);
                return;
            }
        }
        node_list_t kids = ast_kids(r->ast, id);
        for (uint32_t i = 0; i < kids.len; i++) {
            if (!array_push(r->arena, &r->stack, kids.items[i])) {
                sc_set_oom(r);
                return;
            }
        }
    }
}

/* The block of match arm `arm`, or NODE_NONE. */
node_id_t sc_arm_block(const ast_node_t *arm) {
    switch (arm->kind) {
    case AST_ARM_DOLLAR:
    case AST_ARM_BANG:
    case AST_ARM_PERCENT:
        return arm->b;
    default:
        return arm->a;
    }
}

/*
 * True when control can reach the end of `block`, a block or the file,
 * as sc_resolve_stmts() found. One the walk did not sc_enter(past the depth
 * limit, or not a block) counts as able to: nothing is reported
 * unreachable on a guess.
 */
bool sc_walked_completes(const resolver_t *r, node_id_t block) {
    if (block == NODE_NONE || block >= r->ast->nodes.len) {
        return true;
    }
    uint8_t reach = r->reach[block];
    return (reach & REACH_WALKED) == 0 || (reach & REACH_COMPLETES) != 0;
}

/* True when match `id` is exhaustive: `:`, both `|` and `_`, or both `$` and `!`. */
bool sc_match_exhaustive(const ast_t *ast, node_id_t id) {
    node_list_t arms = ast_kids(ast, id);
    bool has_true = false;
    bool has_false = false;
    bool has_dollar = false;
    bool has_bang = false;
    for (uint32_t i = 0; i < arms.len; i++) {
        const ast_node_t *arm = ast_get(ast, arms.items[i]);
        if (arm == nullptr) {
            continue;
        }
        if (arm->kind == AST_ARM_COLON) {
            return true;
        }
        has_true = has_true || arm->kind == AST_ARM_PIPE;
        has_false = has_false || arm->kind == AST_ARM_FALSE;
        has_dollar = has_dollar || arm->kind == AST_ARM_DOLLAR;
        has_bang = has_bang || arm->kind == AST_ARM_BANG;
    }
    return (has_true && has_false) || (has_dollar && has_bang);
}

/*
 * True when match `id`, already resolved, can complete: it is not
 * exhaustive, or one of its arms can reach its end. A typed arm, which the
 * walk rejects without entering, counts as one that can.
 */
bool sc_match_completes(const resolver_t *r, node_id_t id) {
    if (!sc_match_exhaustive(r->ast, id)) {
        return true;
    }
    node_list_t arms = ast_kids(r->ast, id);
    for (uint32_t i = 0; i < arms.len; i++) {
        const ast_node_t *arm = ast_get(r->ast, arms.items[i]);
        if (arm == nullptr) {
            return true;
        }
        if ((r->out->flags[arms.items[i]] & RESOLVE_F_UNREACHABLE) != 0) {
            continue;
        }
        if (sc_walked_completes(r, sc_arm_block(arm))) {
            return true;
        }
        if (arm->kind == AST_ARM_COLON) {
            break;
        }
    }
    return false;
}

/*
 * True when loop `id`, already resolved, can complete: it has a condition
 * (a `* cond` or a for-in loop may stop), or a `<` that can run leaves it.
 * A loop whose body the walk did not enter counts as one that can.
 */
bool sc_loop_completes(const resolver_t *r, const ast_node_t *node, node_id_t id) {
    if (node->a != NODE_NONE || node->b != NODE_NONE) {
        return true;
    }
    if (node->c == NODE_NONE || node->c >= r->ast->nodes.len ||
        (r->reach[node->c] & REACH_WALKED) == 0) {
        return true;
    }
    return (r->reach[id] & REACH_BREAKS) != 0;
}

/* The 1-based line of node `id`'s first token, or 0. */
uint32_t sc_node_line(const ast_t *ast, node_id_t id) {
    const ast_node_t *node = ast_get(ast, id);
    const token_t *tok = node != nullptr ? ast_token(ast, node->first_token) : nullptr;
    return tok != nullptr ? tok->line : 0;
}

/*
 * Reports statement `at` as unreachable: `stop`, earlier in the block,
 * cannot complete.
 */
void sc_report_unreachable(resolver_t *r, node_id_t at, node_id_t stop) {
    const ast_node_t *node = ast_get(r->ast, stop);
    uint32_t line = sc_node_line(r->ast, stop);
    if (node == nullptr) {
        return;
    }
    switch (node->kind) {
    case AST_RETURN:
        REPORT(r, at, "unreachable code: nothing after the '^' on line %" PRIu32 " can run", line);
        break;
    case AST_ERR_RETURN:
        REPORT(r, at, "unreachable code: nothing after the '!' on line %" PRIu32 " can run", line);
        break;
    case AST_BREAK:
        REPORT(r, at, "unreachable code: nothing after the '<' on line %" PRIu32 " can run", line);
        break;
    case AST_CONTINUE:
        REPORT(r, at, "unreachable code: nothing after the '>' on line %" PRIu32 " can run", line);
        break;
    case AST_IF:
        REPORT(r, at,
               "unreachable code: nothing after the '?' on line %" PRIu32
               " can run, since none of its branches can reach its end",
               line);
        break;
    case AST_MATCH:
        REPORT(r, at,
               "unreachable code: nothing after the '|' on line %" PRIu32
               " can run, since none of its arms can reach its end",
               line);
        break;
    case AST_LOOP:
        REPORT(r, at,
               "unreachable code: nothing after the '*' on line %" PRIu32
               " can run, since the loop never ends",
               line);
        break;
    case AST_EFFECT:
        REPORT(r, at, "unreachable code: nothing after the '&' on line %" PRIu32 " can run", line);
        break;
    case AST_JOIN:
        REPORT(r, at, "unreachable code: nothing after the '-' on line %" PRIu32 " can run", line);
        break;
    default:
        break;
    }
}

/*
 * True when the function is option-shaped: it has a reachable `^ value` and
 * also a reachable bare `^` or an end that control can reach (`falls_off`),
 * each of which returns `none`. When combined with `!`, the function returns
 * `result(option(T), E)`.
 */
bool sc_is_option_shape(const fn_ctx_t *ctx, bool falls_off) {
    if (!ctx->value_return || ctx->cut) {
        return false;
    }
    bool bare = ctx->bare_return != NODE_NONE;
    bool off = falls_off && !ctx->has_percent_match;
    return bare || off;
}

/*
 * Top-level scripts (`<main>`) return an exit code directly rather than
 * wrapping in `option(T)`. Reports when a script mixes `^ value` with a
 * reachable bare `^` or fall-off end.
 */
bool sc_report_script_option_shape(resolver_t *r, const fn_ctx_t *ctx, bool falls_off) {
    if (!ctx->value_return) {
        return false;
    }
    bool bare = ctx->bare_return != NODE_NONE && !ctx->error_return;
    bool off = !bare && falls_off && !ctx->error_return && !ctx->has_percent_match && !ctx->cut;
    if (!bare && !off) {
        return false;
    }
    uint32_t here_dead = r->dead;
    r->dead = 0;
    const fn_info_t *info = &r->out->fns.items[0];
    if (bare) {
        REPORT(r, ctx->bare_return,
               "'^' without a value in a script that returns values");
    } else {
        REPORT(r, info->node,
               "the script returns values but can also reach its end without returning a value");
    }
    r->dead = here_dead;
    return true;
}

/* True when the function's return type cannot be determined or is unsupported. */
bool sc_fn_return_unsupported(const fn_ctx_t *ctx, bool falls_off) {
    return ctx->cut ||
           (!ctx->error_return && ctx->dead_value_return && !ctx->value_return &&
            ctx->bare_return == NODE_NONE && !falls_off);
}

