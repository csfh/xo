/*
 * tests/unit/types/scope/shapes.c - Unit tests for src/types/scope/shapes.c.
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
    str_t src = STR("% point {\n  ~ x = 0\n  ~ y = 0\n}\n$ p = point { x: 1, y: 2 }\n");
    diag_array_t diags = {0};
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    REQUIRE(!ast.oom);
    resolve_t names = resolve_file(arena, &ast, &diags);
    CHECK(diags.len == 0);
    shape_id_t sid = resolve_find_shape(&names, STR("point"));
    CHECK(sid != SHAPE_NONE);
    CHECK(resolve_find_member(&names, sid, STR("x")) != nullptr);

    arena_destroy(arena);
}

int main(void) {
    /* shape declaration and member lookup */
    RUN(run_case);
    return test_failures != 0;
}
