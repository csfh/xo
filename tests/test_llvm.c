/*
 * tests/test_llvm.c - Smoke test verifying live LLVM C API linkage and runtime.
 */

#include <llvm-c/Core.h>
#include <llvm-c/Target.h>
#include <llvm/Config/llvm-config.h>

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

int main(void) {
    RUN(test_llvm_version_matches_headers);
    RUN(test_llvm_native_target_and_context);
    return test_failures == 0 ? 0 : 1;
}
