/*
 * tests/unit/ir/bounds/counter.c - Unit tests for src/ir/bounds/counter.c.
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
    str_t src = STR("$ xs = [1, 2, 3, 4]\n~ i = 0\n~ s = 0\n* i < xs.len {\n  ~ s = s + xs[i]\n  ~ i = i + 1\n}\n^ s\n");
    diag_array_t diags = {0};
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    check_t chk = check_file(arena, &ast, &diags);
    REQUIRE(!chk.oom && diags.len == 0);
    ir_module_t ir = ir_lower(arena, &chk);
    REQUIRE(ir.ok);
    CHECK(ir_elim_bounds_checks(&ir));
    CHECK(ir_verify(&ir, &diags));

    arena_destroy(arena);
}

int main(void) {
    /* single-block counter loop versioning */
    RUN(run_case);
    return test_failures != 0;
}
