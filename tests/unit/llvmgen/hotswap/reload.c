/*
 * tests/unit/llvmgen/hotswap/reload.c - Unit tests for src/llvmgen/hotswap/reload.c.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "base/arena.h"
#include "ir/hash.h"
#include "ir/ir.h"
#include "ir/lower.h"
#include "ir/region.h"
#include "llvmgen/hotswap.h"
#include "llvmgen/internal.h"
#include "llvmgen/llvmgen.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "test.h"
#include "types/check.h"

static void run_case(void) {
    arena_t *arena = arena_create(128 * 1024);
    REQUIRE(arena != nullptr);
    str_t src = STR("^ 1\n");
    diag_array_t diags = {0};
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    check_t chk = check_file(arena, &ast, &diags);
    REQUIRE(!chk.oom && diags.len == 0);
    ir_module_t ir = ir_lower(arena, &chk);
    REQUIRE(ir.ok);
    CHECK(ir_infer_regions(&ir));
    CHECK(ir_verify(&ir, &diags));
    xo_hotswap_stats_t st = {0};
    char err[256] = {0};
    xo_hotswap_t *hs = xo_hotswap_create("mem.xo", STR("$ f = () {\n  ^ 1\n}\n^ f()\n"), false, &st, err, sizeof err);
    REQUIRE(hs != nullptr);
    CHECK(xo_hotswap_reload(hs, STR("$ f = () {\n  ^ 2\n}\n^ f()\n"), &st));
    CHECK(st.gen == 1 && st.swapped == 1);
    xo_hotswap_destroy(hs);
    xo_fn_table_reset();

    arena_destroy(arena);
}

int main(void) {
    /* hotswap generation reload swaps modified fn */
    RUN(run_case);
    return test_failures != 0;
}
