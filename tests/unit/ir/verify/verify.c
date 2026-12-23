/*
 * tests/unit/ir/verify/verify.c - Unit tests for src/ir/verify/verify.c.
 */

#include <stdio.h>
#include <string.h>

#include "base/arena.h"
#include "ir/borrow.h"
#include "ir/bounds.h"
#include "ir/hash.h"
#include "ir/inline.h"
#include "ir/ir.h"
#include "ir/lower.h"
#include "ir/presize.h"
#include "ir/rc.h"
#include "ir/region.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "test.h"
#include "types/check.h"

static void run_case(void) {
    arena_t *arena = arena_create(128 * 1024);
    REQUIRE(arena != nullptr);
    str_t src = STR("$ x = 1\n^ x\n");
    diag_array_t diags = {0};
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    check_t chk = check_file(arena, &ast, &diags);
    REQUIRE(!chk.oom && diags.len == 0);
    ir_module_t ir = ir_lower(arena, &chk);
    REQUIRE(ir.ok);
    CHECK(ir_verify(&ir, &diags));
    CHECK(!ir_verify(nullptr, &diags));
    ir_module_t empty = {.arena = arena, .ok = true};
    CHECK(!ir_verify(&empty, &diags));

    arena_destroy(arena);
}

static void test_verify_shape_equality(void) {
    arena_t *arena = arena_create(128 * 1024);
    REQUIRE(arena != nullptr);
    str_t src = STR("% pt {\n  ~ x = 0\n  ~ y = 0\n}\n^ pt{ x: 1, y: 2 } == pt{ x: 1, y: 2 }\n");
    diag_array_t diags = {0};
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    check_t chk = check_file(arena, &ast, &diags);
    REQUIRE(!chk.oom && diags.len == 0);
    ir_module_t ir = ir_lower(arena, &chk);
    REQUIRE(ir.ok);
    CHECK(ir_verify(&ir, &diags));
    CHECK(diags.len == 0);
    arena_destroy(arena);
}

int main(void) {
    /* verify rejects null/empty module */
    RUN(run_case);
    RUN(test_verify_shape_equality);
    return test_failures != 0;
}
