/*
 * tests/unit/ir/print.c - Unit tests for src/ir/print.c.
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
    str_t src = STR("$ a = 40 + 2\n^ a\n");
    diag_array_t diags = {0};
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    check_t chk = check_file(arena, &ast, &diags);
    REQUIRE(!chk.oom && diags.len == 0);
    ir_module_t ir = ir_lower(arena, &chk);
    REQUIRE(ir.ok);
    CHECK(ir_verify(&ir, &diags));
    char buf[2048];
    FILE *fp = fmemopen(buf, sizeof buf, "w");
    REQUIRE(fp != nullptr);
    CHECK(ir_print(&ir, fp));
    fclose(fp);
    CHECK(strstr(buf, "fn 0 <main>") != nullptr);
    CHECK(strstr(buf, "binop +") != nullptr);

    arena_destroy(arena);
}

int main(void) {
    /* ir_print output format */
    RUN(run_case);
    return test_failures != 0;
}
