/*
 * tests/unit/ir/hash/scc.c - Unit tests for src/ir/hash/scc.c.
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
    str_t src = STR("$ a = (n) {\n  ? n == 0 {\n    ^ 0\n  }\n  ^ b(n - 1)\n}\n$ b = (n) {\n  ? n == 0 {\n    ^ 1\n  }\n  ^ a(n - 1)\n}\n^ a(2)\n");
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
    uint8_t h[3][XO_BLAKE3_OUT_LEN];
    CHECK(ir_hash_functions(arena, &ir, &salt, h));
    CHECK(memcmp(h[1], h[2], XO_BLAKE3_OUT_LEN) != 0);

    arena_destroy(arena);
}

int main(void) {
    /* Tarjan SCC hashing on mutual recursion */
    RUN(run_case);
    return test_failures != 0;
}
