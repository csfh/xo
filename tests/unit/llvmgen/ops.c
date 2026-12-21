/*
 * tests/unit/llvmgen/ops.c - Unit tests for src/llvmgen/ops.c.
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
    str_t src = STR("$ a = 1 + 2 * 3\n$ b = <f64> (a)\n^ b > 5.0\n");
    diag_array_t diags = {0};
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    check_t chk = check_file(arena, &ast, &diags);
    REQUIRE(!chk.oom && diags.len == 0);
    ir_module_t ir = ir_lower(arena, &chk);
    REQUIRE(ir.ok);
    CHECK(ir_infer_regions(&ir));
    CHECK(ir_verify(&ir, &diags));
    llvmgen_result_t res = llvmgen_emit(arena, &ir, "unit_ops");
    REQUIRE(res.ok);
    char buf[16384];
    FILE *fp = fmemopen(buf, sizeof buf, "w");
    REQUIRE(fp != nullptr);
    CHECK(llvmgen_print_ir(&res, fp));
    fclose(fp);
    CHECK(strstr(buf, "fcmp") != nullptr || strstr(buf, "ret i1") != nullptr);
    llvmgen_dispose(&res);

    arena_destroy(arena);
}

int main(void) {
    /* arithmetic/comparison/cast LLVM IR emission */
    RUN(run_case);
    return test_failures != 0;
}
