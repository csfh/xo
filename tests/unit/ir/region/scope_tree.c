/*
 * tests/unit/ir/region/scope_tree.c - Unit tests for src/ir/region/scope_tree.c.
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
    str_t src = STR("~ sum = 0\n* i: 0..3 {\n  $ tmp = [i, i + 1]\n  ~ sum = sum + tmp[0]\n}\n^ sum\n");
    diag_array_t diags = {0};
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    check_t chk = check_file(arena, &ast, &diags);
    REQUIRE(!chk.oom && diags.len == 0);
    ir_module_t ir = ir_lower(arena, &chk);
    REQUIRE(ir.ok);
    CHECK(ir_infer_regions(&ir));
    CHECK(ir_verify(&ir, &diags));

    arena_destroy(arena);
}

int main(void) {
    /* scope tree and local region placement */
    RUN(run_case);
    return test_failures != 0;
}
