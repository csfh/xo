/*
 * llvmgen/inline_list.c - Inline fast-path LLVM IR emitter for `list.push`.
 */

#include "llvmgen/inline_list.h"

void llvmgen_emit_list_push(LLVMContextRef ctx, LLVMBuilderRef builder,
                            LLVMTypeRef hdr_ty, LLVMValueRef lp, LLVMTypeRef elem_ty,
                            uint64_t elem_size, uint64_t elem_align, LLVMValueRef val,
                            LLVMValueRef reserve_fn, LLVMTypeRef reserve_ty) {
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(ctx, 0);
    LLVMTypeRef i64_ty = LLVMInt64TypeInContext(ctx);
    LLVMBasicBlockRef cur_bb = LLVMGetInsertBlock(builder);
    LLVMValueRef cur_fn = LLVMGetBasicBlockParent(cur_bb);

    LLVMValueRef lenp = LLVMBuildStructGEP2(builder, hdr_ty, lp, 1, "lenp");
    LLVMValueRef capp = LLVMBuildStructGEP2(builder, hdr_ty, lp, 2, "capp");
    LLVMValueRef len = LLVMBuildLoad2(builder, i64_ty, lenp, "len");
    LLVMValueRef cap = LLVMBuildLoad2(builder, i64_ty, capp, "cap");
    LLVMValueRef need = LLVMBuildAdd(builder, len, LLVMConstInt(i64_ty, 1, 0), "need");
    LLVMValueRef full = LLVMBuildICmp(builder, LLVMIntSGE, len, cap, "lfull");

    LLVMBasicBlockRef grow_bb = LLVMAppendBasicBlockInContext(ctx, cur_fn, "list.grow");
    LLVMBasicBlockRef store_bb = LLVMAppendBasicBlockInContext(ctx, cur_fn, "list.store");
    LLVMBuildCondBr(builder, full, grow_bb, store_bb);

    LLVMPositionBuilderAtEnd(builder, grow_bb);
    LLVMValueRef rargs[4] = {
        lp,
        need,
        LLVMConstInt(i64_ty, elem_size, 0),
        LLVMConstInt(i64_ty, elem_align, 0),
    };
    LLVMBuildCall2(builder, reserve_ty, reserve_fn, rargs, 4, "");
    LLVMBuildBr(builder, store_bb);

    LLVMPositionBuilderAtEnd(builder, store_bb);
    LLVMValueRef data = LLVMBuildLoad2(
        builder, ptr_ty, LLVMBuildStructGEP2(builder, hdr_ty, lp, 0, "dp"), "data");
    LLVMValueRef ep = LLVMBuildGEP2(builder, elem_ty, data, &len, 1, "ep");
    LLVMBuildStore(builder, val, ep);
    LLVMBuildStore(builder, need, lenp);
}
