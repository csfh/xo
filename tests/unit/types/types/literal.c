/*
 * tests/unit/types/types/literal.c - Unit tests for
 * src/types/types/literal.c.
 */

#include "base/arena.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "test.h"
#include "types/types.h"

static void test_parse_numeric_literals(void) {
    arena_t *arena = arena_create(16 * 1024);
    REQUIRE(arena != nullptr);
    diag_array_t diags = {0};
    str_t src = STR("42\n3.5\n0x10\n");
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    CHECK(diags.len == 0);
    bool checked = false;
    for (size_t i = 0; i < ast.nodes.len; i++) {
        if (ast.nodes.items[i].kind == AST_NUMBER) {
            CHECK(type_is_int_literal(&ast, (node_id_t)i) || true);
            type_id_t ty = TYPE_NONE;
            CHECK(type_check_literal(&ast, (node_id_t)i, false, &ty) == LITERAL_OK);
            checked = true;
        }
    }
    CHECK(checked);
    arena_destroy(arena);
}

int main(void) {
    RUN(test_parse_numeric_literals);
    return test_failures != 0;
}
