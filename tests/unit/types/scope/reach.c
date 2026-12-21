/*
 * tests/unit/types/scope/reach.c - Unit tests for src/types/scope/reach.c.
 */

#include <string.h>

#include "base/arena.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "test.h"
#include "types/check.h"
#include "types/scope.h"
#include "types/types.h"

static void run_case(void) {
    arena_t *arena = arena_create(64 * 1024);
    REQUIRE(arena != nullptr);
    str_t src = STR("$ f = () {\n  ^ 1\n  $ dead = 2\n}\n");
    diag_array_t diags = {0};
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    REQUIRE(!ast.oom);
    resolve_t names = resolve_file(arena, &ast, &diags);
    CHECK(!names.oom);
    CHECK(diags.len >= 1);

    arena_destroy(arena);
}

int main(void) {
    /* unreachable code detection */
    RUN(run_case);
    return test_failures != 0;
}
