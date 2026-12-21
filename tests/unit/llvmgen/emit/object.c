/*
 * tests/unit/llvmgen/emit/object.c - Unit tests for src/llvmgen/emit/object.c.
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
    str_t src = STR("$ f = (x) {\n  ^ x * 3\n}\n^ f(7)\n");
    diag_array_t diags = {0};
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    check_t chk = check_file(arena, &ast, &diags);
    REQUIRE(!chk.oom && diags.len == 0);
    ir_module_t ir = ir_lower(arena, &chk);
    REQUIRE(ir.ok);
    CHECK(ir_infer_regions(&ir));
    CHECK(ir_verify(&ir, &diags));
    ir_hash_salt_t salt = { .xo_version = "0.1", .llvm_version = "23", .target_triple = "x86_64", .cpu = "generic", .features = "", .opt_pipeline = "default<O2>", .ptr_bits = 64, .endianness = 0 };
    uint8_t hashes[2][XO_BLAKE3_OUT_LEN];
    REQUIRE(ir_hash_functions(arena, &ir, &salt, hashes));
    const uint8_t *obj = nullptr; size_t sz = 0; const char *err = nullptr;
    CHECK(llvmgen_emit_fn_object(arena, &ir, 1, hashes, &obj, &sz, &err, nullptr));
    CHECK(obj != nullptr && sz > 0);
    CHECK(llvmgen_validate_object(obj, sz));

    arena_destroy(arena);
}

int main(void) {
    /* per-function PIC object emission and validation */
    RUN(run_case);
    return test_failures != 0;
}
