/*
 * tests/unit/ir/verify/inst.c - Unit tests for src/ir/verify/inst.c.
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
    str_t src = STR("$ x = 1 + 2\n^ x\n");
    diag_array_t diags = {0};
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    check_t chk = check_file(arena, &ast, &diags);
    REQUIRE(!chk.oom && diags.len == 0);
    ir_module_t ir = ir_lower(arena, &chk);
    REQUIRE(ir.ok);
    CHECK(ir_verify(&ir, &diags));
    ir_module_t bad = ir;
    for (size_t i = 0; i < bad.fns.items[0].insts.len; i++) {
        if (bad.fns.items[0].insts.items[i].op == IR_CONST_INT) {
            bad.fns.items[0].insts.items[i].type = TYPE_BOOL;
            break;
        }
    }
    CHECK(!ir_verify(&bad, &diags));

    arena_destroy(arena);
}

int main(void) {
    /* verify detects invalid instruction type */
    RUN(run_case);
    return test_failures != 0;
}
