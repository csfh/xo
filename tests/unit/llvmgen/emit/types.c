/*
 * tests/unit/llvmgen/emit/types.c - Unit tests for src/llvmgen/emit/types.c.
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
    CHECK(lg_type_bits(TYPE_I8) == 8);
    CHECK(lg_type_bits(TYPE_I64) == 64);
    uint8_t digest[XO_BLAKE3_OUT_LEN] = {0xAB};
    char sym[70];
    llvmgen_fn_symbol(digest, sym);
    CHECK(strncmp(sym, "xo.h.ab", 7) == 0);

    arena_destroy(arena);
}

int main(void) {
    /* LLVM type bits and symbol name formatting */
    RUN(run_case);
    return test_failures != 0;
}
