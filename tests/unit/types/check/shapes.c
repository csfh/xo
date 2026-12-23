/*
 * tests/unit/types/check/shapes.c - Unit tests for src/types/check/shapes.c.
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
    str_t src = STR("% pair {\n  ~ a = 0\n  ~ b = 1.0\n}\n$ p = pair { a: 5 }\n^ p.a\n");
    diag_array_t diags = {0};
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    REQUIRE(!ast.oom);
    check_t c = check_file(arena, &ast, &diags);
    CHECK(!c.oom && diags.len == 0);
    CHECK(c.instances.items[0]->return_type == TYPE_I64);

    arena_destroy(arena);
}

static void test_anon_object_canonicalization(void) {
    arena_t *arena = arena_create(64 * 1024);
    REQUIRE(arena != nullptr);
    str_t src = STR("$ a = { y: 2, x: 1 }\n$ b = { x: 1, y: 2 }\n^ a == b\n");
    diag_array_t diags = {0};
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    REQUIRE(!ast.oom);
    check_t c = check_file(arena, &ast, &diags);
    CHECK(!c.oom && diags.len == 0);
    CHECK(c.instances.items[0]->return_type == TYPE_BOOL);
    /* Both literals must share one anonymous shape with fields sorted byte-wise: x, y. */
    uint32_t anon_count = 0;
    for (size_t s = 0; s < c.names.shapes.len; s++) {
        const shape_info_t *sh = &c.names.shapes.items[s];
        if (sh->is_anon) {
            anon_count++;
            REQUIRE(sh->nfields == 2);
            CHECK(str_eq_cstr(sh->members.items[0].name, "x"));
            CHECK(str_eq_cstr(sh->members.items[1].name, "y"));
        }
    }
    CHECK(anon_count == 1);
    arena_destroy(arena);
}

int main(void) {
    /* shape field types and struct literal checking */
    RUN(run_case);
    RUN(test_anon_object_canonicalization);
    return test_failures != 0;
}
