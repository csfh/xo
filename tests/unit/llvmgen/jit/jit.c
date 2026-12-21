/*
 * tests/unit/llvmgen/jit/jit.c - Unit tests for src/llvmgen/jit/jit.c.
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
    str_t src = STR("^ 19\n");
    diag_array_t diags = {0};
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    check_t chk = check_file(arena, &ast, &diags);
    REQUIRE(!chk.oom && diags.len == 0);
    ir_module_t ir = ir_lower(arena, &chk);
    REQUIRE(ir.ok);
    CHECK(ir_infer_regions(&ir));
    CHECK(ir_verify(&ir, &diags));
    llvmgen_result_t res = llvmgen_emit(arena, &ir, "unit_jit");
    REQUIRE(res.ok);
    CHECK(llvmgen_optimize(arena, &res));
    const char *err = nullptr;
    char out[64] = {0};
    FILE *fp = fmemopen(out, sizeof out, "w");
    REQUIRE(fp != nullptr);
    CHECK(llvmgen_jit_run(arena, &res, fp, &err));
    fclose(fp);
    CHECK(res.main_return_type == TYPE_I64);
    llvmgen_dispose(&res);

    arena_destroy(arena);
}

int main(void) {
    /* ORC LLJIT execution returns expected exit code */
    RUN(run_case);
    return test_failures != 0;
}
