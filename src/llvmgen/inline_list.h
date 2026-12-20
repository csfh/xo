/*
 * llvmgen/inline_list.h - Inline fast-path LLVM IR emitter for `list.push`.
 */

#ifndef XO_LLVMGEN_INLINE_LIST_H
#define XO_LLVMGEN_INLINE_LIST_H

#include <stdint.h>

#include <llvm-c/Core.h>

/*
 * Emits an inline `list.push` capacity check:
 *   if (len >= cap) xo_list_reserve(lp, len + 1, elem_size, elem_align);
 *   data[len] = val;
 *   len = len + 1;
 *
 * Avoids calling into `xo_rt.c` on the common path where spare capacity exists,
 * keeping `data`, `len`, and `cap` visible to LLVM optimization passes.
 */
void llvmgen_emit_list_push(LLVMContextRef ctx, LLVMBuilderRef builder,
                            LLVMTypeRef hdr_ty, LLVMValueRef lp, LLVMTypeRef elem_ty,
                            uint64_t elem_size, uint64_t elem_align, LLVMValueRef val,
                            LLVMValueRef reserve_fn, LLVMTypeRef reserve_ty);

#endif
