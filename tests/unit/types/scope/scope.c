/*
 * tests/unit/types/scope/scope.c - Unit tests for src/types/scope/scope.c.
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
    str_t src = STR("$ a = (n) {\n  ? n == 0 {\n    ^ 0\n  }\n  ^ b(n - 1)\n}\n$ b = (n) {\n  ? n == 0 {\n    ^ 1\n  }\n  ^ a(n - 1)\n}\n");
    diag_array_t diags = {0};
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    REQUIRE(!ast.oom);
    resolve_t names = resolve_file(arena, &ast, &diags);
    CHECK(diags.len == 0);
    CHECK(names.fns.len == 3);

    arena_destroy(arena);
}

int main(void) {
    /* resolve_file predeclaration for mutual recursion */
    RUN(run_case);
    return test_failures != 0;
}
