/*
 * tests/unit/types/check/diag.c - Unit tests for src/types/check/diag.c.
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
    str_t src = STR("$ f = (x) {\n  ^ x + 2.5\n}\n$ a = f(1)\n");
    diag_array_t diags = {0};
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    REQUIRE(!ast.oom);
    check_t c = check_file(arena, &ast, &diags);
    CHECK(!c.oom);
    CHECK(diags.len >= 1);
    CHECK(c.notes.len >= 1);

    arena_destroy(arena);
}

int main(void) {
    /* diagnostic notes for nested call errors */
    RUN(run_case);
    return test_failures != 0;
}
