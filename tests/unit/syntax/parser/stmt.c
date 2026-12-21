/*
 * tests/unit/syntax/parser/stmt.c - Unit tests for
 * src/syntax/parser/stmt.c.
 */

#include "base/arena.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "test.h"

static void test_parse_control_flow_stmts(void) {
    arena_t *arena = arena_create(16 * 1024);
    REQUIRE(arena != nullptr);
    diag_array_t diags = {0};
    str_t src = STR("~ i = 0\n* i < 3 {\n  ? i == 1 {\n    >\n  }\n  ~ i = i + 1\n}\n");
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    CHECK(diags.len == 0);
    bool saw_loop = false, saw_if = false;
    for (size_t i = 0; i < ast.nodes.len; i++) {
        if (ast.nodes.items[i].kind == AST_LOOP) saw_loop = true;
        if (ast.nodes.items[i].kind == AST_IF) saw_if = true;
    }
    CHECK(saw_loop);
    CHECK(saw_if);
    arena_destroy(arena);
}

int main(void) {
    RUN(test_parse_control_flow_stmts);
    return test_failures != 0;
}
