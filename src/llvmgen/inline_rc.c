/*
 * llvmgen/inline_rc.c - Inline fast-path LLVM IR emitter for RC retain/release.
 */

#include "llvmgen/inline_rc.h"

#include <stddef.h>
#include <stdint.h>

#include "xo_rt.h"

static LLVMValueRef get_stats_flag(LLVMModuleRef mod, LLVMContextRef ctx) {
    LLVMValueRef g = LLVMGetNamedGlobal(mod, "xo_rt_stats_enabled");
    if (g != nullptr) {
        return g;
    }
    LLVMTypeRef i8_ty = LLVMInt8TypeInContext(ctx);
    g = LLVMAddGlobal(mod, i8_ty, "xo_rt_stats_enabled");
    LLVMSetLinkage(g, LLVMExternalLinkage);
    return g;
}

void llvmgen_emit_rc_update(LLVMContextRef ctx, LLVMModuleRef mod, LLVMBuilderRef builder,
                            LLVMValueRef owner, bool is_retain, LLVMValueRef slow_fn,
                            LLVMTypeRef slow_ty) {
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(ctx, 0);
    LLVMTypeRef i8_ty = LLVMInt8TypeInContext(ctx);
    LLVMTypeRef i64_ty = LLVMInt64TypeInContext(ctx);
    LLVMTypeRef cnt_ty = LLVMIntTypeInContext(ctx, (unsigned)(sizeof(size_t) * 8));

    LLVMBasicBlockRef cur_bb = LLVMGetInsertBlock(builder);
    LLVMValueRef cur_fn = LLVMGetBasicBlockParent(cur_bb);

    LLVMBasicBlockRef check_stats_bb = LLVMAppendBasicBlockInContext(ctx, cur_fn, "rc.chk");
    LLVMBasicBlockRef fast_bb = LLVMAppendBasicBlockInContext(ctx, cur_fn, "rc.fast");
    LLVMBasicBlockRef slow_bb = LLVMAppendBasicBlockInContext(ctx, cur_fn, "rc.slow");
    LLVMBasicBlockRef done_bb = LLVMAppendBasicBlockInContext(ctx, cur_fn, "rc.done");

    LLVMValueRef is_null = LLVMBuildICmp(builder, LLVMIntEQ, owner, LLVMConstNull(ptr_ty),
                                         "rcnull");
    LLVMBuildCondBr(builder, is_null, done_bb, check_stats_bb);

    /* Fall back to runtime helper when stats collection is active so counts stay exact. */
    LLVMPositionBuilderAtEnd(builder, check_stats_bb);
    LLVMValueRef flag_gv = get_stats_flag(mod, ctx);
    LLVMValueRef flag = LLVMBuildLoad2(builder, i8_ty, flag_gv, "rcstat");
    LLVMValueRef stats_on = LLVMBuildICmp(builder, LLVMIntNE, flag, LLVMConstInt(i8_ty, 0, 0),
                                          "rcstaton");
    LLVMBuildCondBr(builder, stats_on, slow_bb, fast_bb);

    /* Fast path: inline xo_rc_header_t.count update immediately before payload. */
    LLVMPositionBuilderAtEnd(builder, fast_bb);
    LLVMValueRef neg_hdr = LLVMConstInt(i64_ty, (uint64_t)(-(int64_t)sizeof(xo_rc_header_t)), 1);
    LLVMValueRef cnt_ptr = LLVMBuildGEP2(builder, i8_ty, owner, &neg_hdr, 1, "rchdr");
    LLVMValueRef cnt = LLVMBuildLoad2(builder, cnt_ty, cnt_ptr, "rccnt");

    LLVMBasicBlockRef store_bb = LLVMAppendBasicBlockInContext(ctx, cur_fn, "rc.store");
    LLVMValueRef need_slow = nullptr;
    LLVMValueRef next_cnt = nullptr;
    if (is_retain) {
        LLVMValueRef is_zero = LLVMBuildICmp(builder, LLVMIntEQ, cnt, LLVMConstInt(cnt_ty, 0, 0),
                                             "rcz");
        LLVMValueRef is_max = LLVMBuildICmp(builder, LLVMIntEQ, cnt,
                                            LLVMConstInt(cnt_ty, SIZE_MAX, 0), "rcmax");
        need_slow = LLVMBuildOr(builder, is_zero, is_max, "rcbad");
        next_cnt = LLVMBuildAdd(builder, cnt, LLVMConstInt(cnt_ty, 1, 0), "rcinc");
    } else {
        /* Count <= 1 goes through slow path (drop+free on 1, fatal on 0). */
        need_slow = LLVMBuildICmp(builder, LLVMIntULE, cnt, LLVMConstInt(cnt_ty, 1, 0), "rclow");
        next_cnt = LLVMBuildSub(builder, cnt, LLVMConstInt(cnt_ty, 1, 0), "rcdec");
    }
    LLVMBuildCondBr(builder, need_slow, slow_bb, store_bb);

    LLVMPositionBuilderAtEnd(builder, store_bb);
    LLVMBuildStore(builder, next_cnt, cnt_ptr);
    LLVMBuildBr(builder, done_bb);

    LLVMPositionBuilderAtEnd(builder, slow_bb);
    LLVMValueRef args[1] = {owner};
    LLVMBuildCall2(builder, slow_ty, slow_fn, args, 1, "");
    LLVMBuildBr(builder, done_bb);

    LLVMPositionBuilderAtEnd(builder, done_bb);
}
