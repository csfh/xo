/*
 * tests/unit/syntax/parser/nodes.c - Unit tests for
 * src/syntax/parser/nodes.c.
 */

#include "base/arena.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "test.h"

static void test_parse_error_recovery_records_diag(void) {
    arena_t *arena = arena_create(16 * 1024);
    REQUIRE(arena != nullptr);
    diag_array_t diags = {0};
    str_t src = STR("$ x = (1 + 2\n$ y = 3\n");
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    CHECK(!ast.oom);
    CHECK(diags.len >= 1);
    arena_destroy(arena);
}

int main(void) {
    RUN(test_parse_error_recovery_records_diag);
    return test_failures != 0;
}
