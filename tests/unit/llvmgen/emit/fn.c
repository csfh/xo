/*
 * tests/unit/llvmgen/emit/fn.c - Smoke test verifying live LLVM C API linkage and runtime.
 */

#include <llvm-c/Core.h>
#include <llvm-c/Target.h>
#include <llvm/Config/llvm-config.h>

#include "base/arena.h"
#include "base/str.h"
#include "ir/ir.h"
#include "ir/lower.h"
#include "llvmgen/llvmgen.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "types/check.h"
#include "test.h"

static void test_llvm_version_matches_headers(void) {
    unsigned major = 0;
    unsigned minor = 0;
    unsigned patch = 0;
    LLVMGetVersion(&major, &minor, &patch);
    CHECK(major == LLVM_VERSION_MAJOR);
    CHECK(minor == LLVM_VERSION_MINOR);
    CHECK(patch == LLVM_VERSION_PATCH);
}

static void test_llvm_native_target_and_context(void) {
    CHECK(LLVMInitializeNativeTarget() == 0);
    LLVMContextRef ctx = LLVMContextCreate();
    REQUIRE(ctx != NULL);
    LLVMContextDispose(ctx);
}

static void test_llvmgen_rejects_errors(void) {
    arena_t *arena = arena_create(16 * 1024);
    REQUIRE(arena != NULL);
    diag_array_t diags = {0};
    str_t src = str_from_cstr("$ x = 1 + 2.5\n");
    token_array_t tokens = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &tokens, &diags);
    check_t check = check_file(arena, &ast, &diags);
    CHECK(check.has_errors);

    ir_module_t ir = ir_lower(arena, &check);
    CHECK(!ir.ok);
    llvmgen_result_t gen = llvmgen_emit(arena, &ir, "bad.xo");
    CHECK(!gen.ok);
    CHECK(gen.mod == NULL);
    CHECK(gen.ctx == NULL);
    llvmgen_dispose(&gen);
    arena_destroy(arena);
}

int main(void) {
    RUN(test_llvm_version_matches_headers);
    RUN(test_llvm_native_target_and_context);
    RUN(test_llvmgen_rejects_errors);
    return test_failures == 0 ? 0 : 1;
}
