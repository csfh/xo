/*
 * tests/unit/syntax/parser/expr.c - Unit tests for
 * src/syntax/parser/expr.c.
 */

#include "base/arena.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "test.h"

static void test_parse_expr_precedence(void) {
    arena_t *arena = arena_create(16 * 1024);
    REQUIRE(arena != nullptr);
    diag_array_t diags = {0};
    str_t src = STR("$ v = 1 + 2 * 3\n");
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    CHECK(diags.len == 0);
    size_t bin = 0;
    for (size_t i = 0; i < ast.nodes.len; i++) {
        if (ast.nodes.items[i].kind == AST_BINARY) bin++;
    }
    CHECK(bin == 2);
    arena_destroy(arena);
}

int main(void) {
    RUN(test_parse_expr_precedence);
    return test_failures != 0;
}
