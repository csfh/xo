/*
 * tests/unit/types/check/interp.c - Unit tests for src/types/check/interp.c.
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
    str_t src = STR("$ n = 42\n$ s = \"n={n}\"\n^ s\n");
    diag_array_t diags = {0};
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    REQUIRE(!ast.oom);
    check_t c = check_file(arena, &ast, &diags);
    CHECK(!c.oom && diags.len == 0);
    CHECK(c.instances.items[0]->return_type == TYPE_STR);

    arena_destroy(arena);
}

int main(void) {
    /* interpolated string hole checking */
    RUN(run_case);
    return test_failures != 0;
}
