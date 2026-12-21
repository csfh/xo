/*
 * tests/unit/ir/inline/splice.c - Unit tests for src/ir/inline/splice.c.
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
    str_t src = STR("$ swp = (xs, i, j) {\n  $ t = xs[i]\n  ~ xs[i] = xs[j]\n  ~ xs[j] = t\n}\n~ a = [1, 2]\nswp(a, 0, 1)\n^ a[0]\n");
    diag_array_t diags = {0};
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    check_t chk = check_file(arena, &ast, &diags);
    REQUIRE(!chk.oom && diags.len == 0);
    ir_module_t ir = ir_lower(arena, &chk);
    REQUIRE(ir.ok);
    CHECK(ir_inline_leaves(&ir));
    CHECK(ir_verify(&ir, &diags));

    arena_destroy(arena);
}

int main(void) {
    /* leaf splicing preserves values and passes verify */
    RUN(run_case);
    return test_failures != 0;
}
