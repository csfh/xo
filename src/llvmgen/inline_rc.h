/*
 * llvmgen/inline_rc.h - Inline fast-path LLVM IR emitter for RC retain/release.
 */

#ifndef XO_LLVMGEN_INLINE_RC_H
#define XO_LLVMGEN_INLINE_RC_H

#include <llvm-c/Core.h>

/*
 * Emits an inline retain/release fast path for `owner` (an opaque pointer that
 * may be NULL).
 *
 * When `owner == NULL` (static literals and region values), branches directly
 * to the continuation block. When `xo_rt_stats_enabled` is non-zero, or on
 * overflow / zero / invalid refcount, calls `slow_fn(owner)` so `xo_rt_stats`
 * stays exact and drops/fatals reuse `xo_rt.c`.
 */
void llvmgen_emit_rc_update(LLVMContextRef ctx, LLVMModuleRef mod, LLVMBuilderRef builder,
                            LLVMValueRef owner, bool is_retain, LLVMValueRef slow_fn,
                            LLVMTypeRef slow_ty);

#endif
