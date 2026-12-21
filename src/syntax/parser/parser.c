/*
 * syntax/parser/parser.c - Recursive-descent parser for NORTHSTAR.md section 1.
 *
 * Statements and match arms are read by their leader when their first
 * token starts its line (ps_parse_statement(), parse_arm()). Binary operators
 * are one precedence-climbing loop over a table (parse_binary()): each
 * level folds left, comparison and range report a second operator, and a
 * newline after an operator is skipped. Newlines are skipped nowhere else
 * the grammar has no `nl`, so a postfix "(", "[", ".", or a "{" must sit on
 * the line of the token before it. A newline is its own token and no other
 * token spans one, so that is a check of the previous token (here()).
 *
 * Expression mode: with `allow` set (allowStruct) "(" may start a function
 * and an ident may ps_take a "{" as a named struct. Conditions, loop headers,
 * and match scrutinees clear it (noStruct), so their "{" is left for the
 * block. Anything inside delimiters is allowStruct again.
 *
 * Errors
 * ------
 * A syntax error appends one diagnostic and an error node, then
 * synchronizes: it consumes through the next newline and stops before "}",
 * TOK_EOF, or a closer or comma that an open (), [], or object still needs
 * (at_preserve()). The open delimiters are counted per body: a block or
 * match body starts with none open (ps_parse_braced()). A rule whose closer
 * recovery stopped on takes it (expect_closer()). TOK_ERROR is never
 * diagnosed again, and a "$", "#", "@", "?", or "\" that does not start
 * its line reads as TOK_ERROR and is reported once, when it is consumed.
 *
 * After an error the cursor is remembered (`quiet_at`). Until a token is
 * consumed, another error there is the same mistake seen from an enclosing
 * rule: it is not reported and skips nothing. Each statement and arm starts
 * with that cleared. "nesting too deep" and "internal parser limit" are
 * always reported. Every loop spends `fuel`, so a bad file ends at TOK_EOF.
 *
 * Memory
 * ------
 * Nodes collect in a malloc() buffer and child ids on a malloc() stack of
 * (owner, child) pairs. A node's pairs are moved into the child-list pool
 * once a node with a smaller id adds a child: a node created after another
 * is part of it or was created after its own operands, so its list is done.
 * At the end the nodes and the pool are copied into the arena once, at
 * their exact size. After an allocation failure the tree is discarded, so
 * writes to a node that could not be created go to a scratch node (`sink`)
 * instead of being checked at every call site.
 */

#include "syntax/parser/internal.h"

#include <stdlib.h>
#include <string.h>


ast_t parse_tokens(arena_t *arena, str_t src, const token_array_t *tokens, diag_array_t *diags) {
    ast_t ast = {.arena = arena, .src = src};
    if (arena == nullptr || (src.ptr == nullptr && src.len > 0) || tokens == nullptr ||
        tokens->items == nullptr || tokens->len == 0 || tokens->len >= UINT32_MAX ||
        tokens->items[tokens->len - 1].kind != TOK_EOF) {
        ast.oom = true;
        return ast;
    }
    ast.tokens = tokens->items;
    ast.ntokens = (uint32_t)tokens->len;
    parser_t p = {
        .arena = arena,
        .ast = &ast,
        .t = tokens->items,
        .diags = diags,
        .count = ast.ntokens,
        .quiet_at = UINT32_MAX,
        .fuel = tokens->len <= (SIZE_MAX - 4096u) / 256u ? tokens->len * 256u + 4096u : SIZE_MAX,
    };
    ps_skip_nl(&p);
    if (ps_reserve(&p, &p.pool, 0, &p.pool_cap, 1, sizeof *p.pool)) {
        p.pool[p.npool++] = 0; /* kids offset 0: the empty list */
    }
    ps_parse_body(&p, ps_add_node(&p, AST_FILE, p.pos), ps_parse_statement);
    while (!p.oom && p.nstack > 0) {
        ps_finish_kids(&p);
    }
    ast_node_t *nodes = p.oom ? nullptr : arena_alloc(arena, p.nnodes * sizeof *nodes);
    node_id_t *kids = nodes == nullptr ? nullptr : arena_alloc(arena, p.npool * sizeof *kids);
    /* parser.h promises an empty tree after a failure, not a partial one. */
    ast.oom = kids == nullptr;
    if (!ast.oom) {
        memcpy(nodes, p.nodes, p.nnodes * sizeof *nodes);
        memcpy(kids, p.pool, p.npool * sizeof *kids);
        ast.nodes = (ast_node_array_t){.items = nodes, .len = p.nnodes, .cap = p.nnodes};
        ast.kids = kids;
        ast.nkids = p.npool;
    }
    free(p.nodes);
    free(p.stack);
    free(p.pool);
    return ast;
}
