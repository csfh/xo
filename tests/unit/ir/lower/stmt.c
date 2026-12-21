/*
 * tests/unit/ir/lower/stmt.c - Unit tests for src/ir/lower/stmt.c.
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
    str_t src = STR("~ xs = [1, 2, 3]\n~ xs[1] = 42\n^ xs[1]\n");
    diag_array_t diags = {0};
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    check_t chk = check_file(arena, &ast, &diags);
    REQUIRE(!chk.oom && diags.len == 0);
    ir_module_t ir = ir_lower(arena, &chk);
    REQUIRE(ir.ok);
    CHECK(ir_verify(&ir, &diags));
    bool saw = false;
    for (size_t i = 0; i < ir.fns.items[0].insts.len; i++) {
        if (ir.fns.items[0].insts.items[i].op == IR_LIST_SET) saw = true;
    }
    CHECK(saw);

    arena_destroy(arena);
}

int main(void) {
    /* statement and index assign lowering */
    RUN(run_case);
    return test_failures != 0;
}
