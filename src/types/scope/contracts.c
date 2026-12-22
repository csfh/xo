/*
 * types/scope/contracts.c - Name resolution of contract clauses.
 *
 * What a clause can see:
 *   - a function's `?`, `^` and `!` see its parameters, the functions it
 *     can call and `#` constants, never the body's locals. In `?` of a
 *     method `.` is the receiver; in `^` and `!` it is the returned value.
 *   - a shape's `?` invariant is resolved as a method of the shape with no
 *     parameters, so `.` and `.field` are the instance.
 *   - a loop's `?` invariant sees what the statements before the loop
 *     bound, but not the loop variable: it is checked between iterations.
 *
 * No clause may contain a function literal or call `runtime` directly.
 * Calls that are impure further down are reported by the checker, which
 * knows their targets.
 */

#include "types/scope/internal.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

void sc_resolve_clause(resolver_t *r, node_id_t id, contract_site_t site) {
    const ast_node_t *node = ast_get(r->ast, id);
    if (node == nullptr || node->kind != AST_CONTRACT || !sc_enter(r, id)) {
        return;
    }
    contract_site_t outer_site = r->contract;
    bool outer_result = r->result_receiver;
    r->contract = site;
    r->result_receiver = site == CONTRACT_FUNCTION && node->op != TOK_QUESTION;
    sc_resolve_expr(r, node->a);
    r->contract = outer_site;
    r->result_receiver = outer_result;
    sc_leave(r);
}

void sc_resolve_fn_contracts(resolver_t *r, node_id_t contracts) {
    node_list_t clauses = ast_kids(r->ast, contracts);
    for (uint32_t i = 0; i < clauses.len && !r->out->oom; i++) {
        sc_resolve_clause(r, clauses.items[i], CONTRACT_FUNCTION);
    }
}

/* Reports each `!` clause of a function that has no `!` return. */
void sc_report_err_clauses(resolver_t *r, node_id_t contracts) {
    node_list_t clauses = ast_kids(r->ast, contracts);
    for (uint32_t i = 0; i < clauses.len; i++) {
        const ast_node_t *clause = ast_get(r->ast, clauses.items[i]);
        if (clause != nullptr && clause->kind == AST_CONTRACT && clause->op == TOK_BANG) {
            REPORT(r, clauses.items[i],
                   "'!' postcondition on a function that never returns an error");
        }
    }
}

void sc_resolve_loop_invariants(resolver_t *r, node_id_t loop) {
    const ast_node_t *node = ast_get(r->ast, loop);
    node_list_t clauses = ast_kids(r->ast, loop);
    if (node == nullptr || clauses.len == 0) {
        return;
    }
    str_t outer_var = r->loop_var;
    r->loop_var = node->a != NODE_NONE ? sc_ident_name(r->ast, node->a) : (str_t){0};
    for (uint32_t i = 0; i < clauses.len && !r->out->oom; i++) {
        sc_resolve_clause(r, clauses.items[i], CONTRACT_LOOP);
    }
    r->loop_var = outer_var;
}

/* The name of invariant `number` (from 1) of `shape`: `Range.?1`, which no method can have. */
static str_t invariant_name(resolver_t *r, shape_id_t sid, uint32_t number) {
    str_t shape = r->out->shapes.items[sid].name;
    size_t cap = shape.len + 16;
    char *buf = arena_alloc(r->arena, cap);
    if (buf == nullptr) {
        sc_set_oom(r);
        return (str_t){0};
    }
    int len = snprintf(buf, cap, "%.*s.?%" PRIu32, STR_ARG(shape), number);
    return (str_t){.ptr = buf, .len = len > 0 ? (size_t)len : 0};
}

/*
 * Resolves clause `id` of shape `sid` as a function of its own: a method
 * with no parameters whose body is the clause.
 */
static void resolve_invariant(resolver_t *r, node_id_t id, shape_id_t sid, uint32_t number) {
    fn_info_t info = {
        .node = id,
        .body = id,
        .name = invariant_name(r, sid, number),
        .is_method = true,
        .shape = sid,
        .recv_sym = SYMBOL_NONE,
    };
    sc_subtree_range(r, id, &info.lo, &info.hi);
    uint32_t index = (uint32_t)r->out->fns.len;
    if (r->out->oom || !array_push(r->arena, &r->out->fns, info)) {
        sc_set_oom(r);
        return;
    }
    r->out->fn_index[id] = index;

    fn_ctx_t *outer_fn = r->fn;
    fn_ctx_t ctx = {
        .parent = outer_fn,
        .fn = id,
        .loop = NODE_NONE,
        .bare_return = NODE_NONE,
        .shape = sid,
    };
    r->fn = &ctx;
    symbol_id_t recv = SYMBOL_NONE;
    scope_t *scope = sc_push_scope(r, id, false);
    if (scope != nullptr) {
        ctx.body_scope = scope->id;
        recv = sc_declare_receiver(r, id, scope->id);
        sc_resolve_clause(r, id, CONTRACT_SHAPE);
        sc_pop_scope(r, scope);
    }
    r->fn = outer_fn;

    fn_info_t *done = &r->out->fns.items[index];
    done->nslots = ctx.nslots;
    done->captures = ctx.captures;
    done->parent_fn = outer_fn != nullptr ? outer_fn->fn : NODE_NONE;
    done->body_scope = ctx.body_scope;
    done->recv_sym = recv;
    done->has_val_return = true;
}

void sc_resolve_shape_invariants(resolver_t *r, node_id_t contracts, shape_id_t sid) {
    node_list_t clauses = ast_kids(r->ast, contracts);
    for (uint32_t i = 0; i < clauses.len && !r->out->oom; i++) {
        const ast_node_t *clause = ast_get(r->ast, clauses.items[i]);
        if (clause != nullptr && clause->kind == AST_CONTRACT) {
            resolve_invariant(r, clauses.items[i], sid, i + 1);
        }
    }
}

/* Declares the implicit receiver `.` as slot 0 of the current function. */
symbol_id_t sc_declare_receiver(resolver_t *r, node_id_t at, uint32_t scope) {
    if (r->out->symbols.len >= (size_t)SYMBOL_NONE) {
        sc_set_oom(r);
        return SYMBOL_NONE;
    }
    symbol_id_t id = (symbol_id_t)r->out->symbols.len;
    symbol_t symbol = {
        .name = str_from_cstr("."),
        .decl = at,
        .fn = at,
        .fn_value = NODE_NONE,
        .slot = {.scope = scope, .index = r->fn->nslots++},
        .kind = BIND_DOLLAR,
        .global = false,
    };
    if (!array_push(r->arena, &r->out->symbols, symbol)) {
        sc_set_oom(r);
        return SYMBOL_NONE;
    }
    return id;
}

node_list_t resolve_shape_invariants(const resolve_t *names, shape_id_t sid) {
    if (names == nullptr || (size_t)sid >= names->shapes.len) {
        return (node_list_t){0};
    }
    const ast_node_t *decl = ast_get(names->ast, names->shapes.items[sid].decl);
    if (decl == nullptr || decl->kind != AST_PERCENT_SHAPE || decl->c == NODE_NONE) {
        return (node_list_t){0};
    }
    return ast_kids(names->ast, decl->c);
}
