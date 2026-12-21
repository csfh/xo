/*
 * tests/unit/types/scope/expr.c - Unit tests for src/types/scope/expr.c.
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
    str_t src = STR("$ f = (n) {\n  ^ n + 1\n}\n$ v = f(4)\n");
    diag_array_t diags = {0};
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    REQUIRE(!ast.oom);
    resolve_t names = resolve_file(arena, &ast, &diags);
    CHECK(diags.len == 0);
    CHECK(names.fns.len == 2);

    arena_destroy(arena);
}

int main(void) {
    /* scope expression resolution */
    RUN(run_case);
    return test_failures != 0;
}
