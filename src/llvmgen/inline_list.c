/*
 * llvmgen/inline_list.c - Inline fast-path LLVM IR emitter for `list.push`.
 */

#include "llvmgen/inline_list.h"

#include <string.h>

static LLVMValueRef make_tbaa_tag(LLVMContextRef ctx, LLVMMetadataRef root,
                                  const char *name, LLVMTypeRef i64_ty) {
    LLVMMetadataRef zero = LLVMValueAsMetadata(LLVMConstInt(i64_ty, 0, 0));
    LLVMMetadataRef s_name = LLVMMDStringInContext2(ctx, name, strlen(name));
    LLVMMetadataRef type_ops[3] = {s_name, root, zero};
    LLVMMetadataRef type_node = LLVMMDNodeInContext2(ctx, type_ops, 3);
    LLVMMetadataRef tag_ops[3] = {type_node, type_node, zero};
    LLVMMetadataRef tag_node = LLVMMDNodeInContext2(ctx, tag_ops, 3);
    return LLVMMetadataAsValue(ctx, tag_node);
}

void llvmgen_init_list_tbaa(LLVMContextRef ctx, xo_list_tbaa_t *out) {
    LLVMTypeRef i64_ty = LLVMInt64TypeInContext(ctx);
    const char *root_name = "xo.tbaa";
    LLVMMetadataRef root_ops[1] = {LLVMMDStringInContext2(ctx, root_name, strlen(root_name))};
    LLVMMetadataRef root = LLVMMDNodeInContext2(ctx, root_ops, 1);
    out->md_kind = LLVMGetMDKindIDInContext(ctx, "tbaa", 4);
    out->data = make_tbaa_tag(ctx, root, "xo.list.data", i64_ty);
    out->len = make_tbaa_tag(ctx, root, "xo.list.len", i64_ty);
    out->cap = make_tbaa_tag(ctx, root, "xo.list.cap", i64_ty);
    out->elem = make_tbaa_tag(ctx, root, "xo.list.elem", i64_ty);
}

void llvmgen_emit_list_push(LLVMContextRef ctx, LLVMBuilderRef builder,
                            LLVMTypeRef hdr_ty, LLVMValueRef lp, LLVMTypeRef elem_ty,
                            uint64_t elem_size, uint64_t elem_align, LLVMValueRef val,
                            LLVMValueRef reserve_fn, LLVMTypeRef reserve_ty,
                            const xo_list_tbaa_t *tbaa) {
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(ctx, 0);
    LLVMTypeRef i64_ty = LLVMInt64TypeInContext(ctx);
    LLVMBasicBlockRef cur_bb = LLVMGetInsertBlock(builder);
    LLVMValueRef cur_fn = LLVMGetBasicBlockParent(cur_bb);

    LLVMValueRef lenp = LLVMBuildStructGEP2(builder, hdr_ty, lp, 1, "lenp");
    LLVMValueRef capp = LLVMBuildStructGEP2(builder, hdr_ty, lp, 2, "capp");
    LLVMValueRef len = LLVMBuildLoad2(builder, i64_ty, lenp, "len");
    LLVMValueRef cap = LLVMBuildLoad2(builder, i64_ty, capp, "cap");
    if (tbaa != nullptr) {
        llvmgen_set_tbaa(len, tbaa->md_kind, tbaa->len);
        llvmgen_set_tbaa(cap, tbaa->md_kind, tbaa->cap);
    }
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
    LLVMValueRef st_el = LLVMBuildStore(builder, val, ep);
    LLVMValueRef st_len = LLVMBuildStore(builder, need, lenp);
    if (tbaa != nullptr) {
        llvmgen_set_tbaa(data, tbaa->md_kind, tbaa->data);
        llvmgen_set_tbaa(st_el, tbaa->md_kind, tbaa->elem);
        llvmgen_set_tbaa(st_len, tbaa->md_kind, tbaa->len);
    }
}
