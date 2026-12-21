/*
 * tests/unit/types/check/methods.c - Unit tests for src/types/check/methods.c.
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
    str_t src = STR("% counter {\n  ~ n = 0\n  $ inc = () {\n    ~ .n = .n + 1\n    ^ .n\n  }\n}\n~ c = counter {}\n^ c.inc()\n");
    diag_array_t diags = {0};
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    REQUIRE(!ast.oom);
    check_t c = check_file(arena, &ast, &diags);
    CHECK(!c.oom && diags.len == 0);
    CHECK(c.instances.items[0]->return_type == TYPE_I64);

    arena_destroy(arena);
}

int main(void) {
    /* shape method call and field assign checking */
    RUN(run_case);
    return test_failures != 0;
}
