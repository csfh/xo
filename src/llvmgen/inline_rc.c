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

static LLVMValueRef get_rt_noreturn(LLVMModuleRef mod, LLVMContextRef ctx, const char *name,
                                    LLVMTypeRef *fn_ty_out) {
    LLVMValueRef fn = LLVMGetNamedFunction(mod, name);
    LLVMTypeRef ty = LLVMFunctionType(LLVMVoidTypeInContext(ctx), nullptr, 0, 0);
    if (fn == nullptr) {
        fn = LLVMAddFunction(mod, name, ty);
    }
    *fn_ty_out = ty;
    return fn;
}

static LLVMValueRef get_rt_ptr_void(LLVMModuleRef mod, LLVMContextRef ctx, const char *name,
                                    LLVMTypeRef *fn_ty_out) {
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(ctx, 0);
    LLVMValueRef fn = LLVMGetNamedFunction(mod, name);
    LLVMTypeRef ty = LLVMFunctionType(LLVMVoidTypeInContext(ctx), &ptr_ty, 1, 0);
    if (fn == nullptr) {
        fn = LLVMAddFunction(mod, name, ty);
    }
    *fn_ty_out = ty;
    return fn;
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

    /*
     * Atomic fast path on `xo_rc_header_t.count` immediately before `owner`:
     *   - retain:  atomicrmw add 1 monotonic (relaxed)
     *   - release: atomicrmw sub 1 acq_rel; free via `xo_rc_release_zero` when prev == 1.
     */
    LLVMPositionBuilderAtEnd(builder, fast_bb);
    LLVMValueRef neg_hdr = LLVMConstInt(i64_ty, (uint64_t)(-(int64_t)sizeof(xo_rc_header_t)), 1);
    LLVMValueRef cnt_ptr = LLVMBuildGEP2(builder, i8_ty, owner, &neg_hdr, 1, "rchdr");
    LLVMValueRef one = LLVMConstInt(cnt_ty, 1, 0);
    LLVMValueRef zero = LLVMConstInt(cnt_ty, 0, 0);

    if (is_retain) {
        LLVMValueRef prev = LLVMBuildAtomicRMW(builder, LLVMAtomicRMWBinOpAdd, cnt_ptr, one,
                                               LLVMAtomicOrderingMonotonic, /*SingleThread=*/0);
        LLVMSetAlignment(prev, (unsigned)sizeof(size_t));

        LLVMBasicBlockRef bad_zero_bb = LLVMAppendBasicBlockInContext(ctx, cur_fn, "rc.badz");
        LLVMBasicBlockRef chk_max_bb = LLVMAppendBasicBlockInContext(ctx, cur_fn, "rc.chkmax");
        LLVMBasicBlockRef bad_max_bb = LLVMAppendBasicBlockInContext(ctx, cur_fn, "rc.badmax");

        LLVMValueRef is_zero = LLVMBuildICmp(builder, LLVMIntEQ, prev, zero, "rcz");
        LLVMBuildCondBr(builder, is_zero, bad_zero_bb, chk_max_bb);

        LLVMPositionBuilderAtEnd(builder, bad_zero_bb);
        LLVMTypeRef bz_ty = nullptr;
        LLVMValueRef bz_fn = get_rt_noreturn(mod, ctx, "xo_rc_bad_retain", &bz_ty);
        LLVMBuildCall2(builder, bz_ty, bz_fn, nullptr, 0, "");
        LLVMBuildUnreachable(builder);

        LLVMPositionBuilderAtEnd(builder, chk_max_bb);
        LLVMValueRef is_max = LLVMBuildICmp(builder, LLVMIntEQ, prev,
                                            LLVMConstInt(cnt_ty, SIZE_MAX, 0), "rcmax");
        LLVMBuildCondBr(builder, is_max, bad_max_bb, done_bb);

        LLVMPositionBuilderAtEnd(builder, bad_max_bb);
        LLVMTypeRef bm_ty = nullptr;
        LLVMValueRef bm_fn = get_rt_noreturn(mod, ctx, "xo_rc_bad_overflow", &bm_ty);
        LLVMBuildCall2(builder, bm_ty, bm_fn, nullptr, 0, "");
        LLVMBuildUnreachable(builder);
    } else {
        LLVMValueRef prev = LLVMBuildAtomicRMW(builder, LLVMAtomicRMWBinOpSub, cnt_ptr, one,
                                               LLVMAtomicOrderingAcquireRelease, /*SingleThread=*/0);
        LLVMSetAlignment(prev, (unsigned)sizeof(size_t));

        LLVMBasicBlockRef free_bb = LLVMAppendBasicBlockInContext(ctx, cur_fn, "rc.free");
        LLVMBasicBlockRef chk_zero_bb = LLVMAppendBasicBlockInContext(ctx, cur_fn, "rc.chkz");
        LLVMBasicBlockRef bad_rel_bb = LLVMAppendBasicBlockInContext(ctx, cur_fn, "rc.badr");

        LLVMValueRef was_one = LLVMBuildICmp(builder, LLVMIntEQ, prev, one, "rc1");
        LLVMBuildCondBr(builder, was_one, free_bb, chk_zero_bb);

        LLVMPositionBuilderAtEnd(builder, free_bb);
        LLVMTypeRef rz_ty = nullptr;
        LLVMValueRef rz_fn = get_rt_ptr_void(mod, ctx, "xo_rc_release_zero", &rz_ty);
        LLVMBuildCall2(builder, rz_ty, rz_fn, &owner, 1, "");
        LLVMBuildBr(builder, done_bb);

        LLVMPositionBuilderAtEnd(builder, chk_zero_bb);
        LLVMValueRef was_zero = LLVMBuildICmp(builder, LLVMIntEQ, prev, zero, "rc0");
        LLVMBuildCondBr(builder, was_zero, bad_rel_bb, done_bb);

        LLVMPositionBuilderAtEnd(builder, bad_rel_bb);
        LLVMTypeRef br_ty = nullptr;
        LLVMValueRef br_fn = get_rt_noreturn(mod, ctx, "xo_rc_bad_release", &br_ty);
        LLVMBuildCall2(builder, br_ty, br_fn, nullptr, 0, "");
        LLVMBuildUnreachable(builder);
    }

    LLVMPositionBuilderAtEnd(builder, slow_bb);
    LLVMValueRef args[1] = {owner};
    LLVMBuildCall2(builder, slow_ty, slow_fn, args, 1, "");
    LLVMBuildBr(builder, done_bb);

    LLVMPositionBuilderAtEnd(builder, done_bb);
}
