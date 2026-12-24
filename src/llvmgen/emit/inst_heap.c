/*
 * llvmgen/emit/inst_heap.c - Allocation, list, and string-build LLVM IR emission.
 */


#include "llvmgen/internal.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <llvm-c/Analysis.h>
#include <llvm-c/Target.h>
#include <llvm-c/TargetMachine.h>
#include <llvm-c/Transforms/PassBuilder.h>

#include "base/blake3.h"
#include "llvmgen/inline_list.h"

/* A stack slot of type `ty` in the current function's entry block. */
LLVMValueRef lg_entry_alloca(gen_t *g, LLVMTypeRef ty, const char *name) {
    LLVMBasicBlockRef entry = LLVMGetEntryBasicBlock(g->cur_fn);
    LLVMValueRef first = LLVMGetFirstInstruction(entry);
    LLVMBuilderRef eb = LLVMCreateBuilderInContext(g->ctx);
    if (first != nullptr) {
        LLVMPositionBuilderBefore(eb, first);
    } else {
        LLVMPositionBuilderAtEnd(eb, entry);
    }
    LLVMValueRef slot = LLVMBuildAlloca(eb, ty, name);
    LLVMDisposeBuilder(eb);
    return slot;
}

/* Emits a call in the convention of types/rtcall.h and returns its xo value. */
static LLVMValueRef emit_rtcall(gen_t *g, const ir_inst_t *in) {
    const rtcall_t *call = rtcall_get(in->rtcall.id);
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
    LLVMTypeRef i8_ty = LLVMInt8TypeInContext(g->ctx);
    LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
    LLVMTypeRef str_ty = lg_llvm_str_type(g->ctx);

    LLVMTypeRef params[3 * RTCALL_MAX_ARGS + 3];
    LLVMValueRef args[3 * RTCALL_MAX_ARGS + 3];
    unsigned n = 0;
    for (uint32_t i = 0; i < call->nargs; i++) {
        LLVMValueRef v = g->vals[in->rtcall.args[i]];
        if (call->args[i] == TYPE_STR) {
            params[n] = ptr_ty;
            args[n++] = LLVMBuildExtractValue(g->builder, v, 0, "rtp");
            params[n] = i64_ty;
            args[n++] = LLVMBuildExtractValue(g->builder, v, 1, "rtl");
            if (call->ret == RTCALL_UNIT) {
                params[n] = ptr_ty;
                args[n++] = LLVMBuildExtractValue(g->builder, v, 2, "rto");
            }
            continue;
        }
        params[n] = i64_ty;
        args[n++] = v;
    }

    LLVMTypeRef ret_ty = i8_ty;
    LLVMValueRef list_slot = nullptr;
    LLVMValueRef str_slot = nullptr;
    if (call->ret == RTCALL_UNIT) {
        ret_ty = LLVMVoidTypeInContext(g->ctx);
    } else if (call->ret == RTCALL_I64) {
        ret_ty = i64_ty;
    } else if (call->ret == RTCALL_LIST || call->ret == RTCALL_INTS) {
        ret_ty = ptr_ty;
        params[n] = ptr_ty;
        args[n++] = lg_get_list_drop_fn(g, in->type);
    } else {
        if (call->ret == RTCALL_RES_LIST) {
            list_slot = lg_entry_alloca(g, ptr_ty, "rtlist");
            params[n] = ptr_ty;
            args[n++] = lg_get_list_drop_fn(g, type_result_sig(g->ir->types, in->type)->ok);
            params[n] = ptr_ty;
            args[n++] = list_slot;
        }
        str_slot = lg_entry_alloca(g, str_ty, "rtstr");
        params[n] = ptr_ty;
        args[n++] = str_slot;
    }

    LLVMTypeRef fn_ty = nullptr;
    LLVMValueRef fn = lg_get_rt_fn(g->mod, g->ctx, call->symbol, ret_ty, params, n, &fn_ty);
    LLVMValueRef ret = LLVMBuildCall2(g->builder, fn_ty, fn, args, n,
                                      call->ret == RTCALL_UNIT ? "" : "rt");
    if (str_slot == nullptr) {
        return call->ret == RTCALL_UNIT ? nullptr : ret;
    }

    LLVMTypeRef res_ty = lg_llvm_type_of(g, in->type);
    if (res_ty == nullptr) {
        return nullptr;
    }
    LLVMValueRef res = lg_entry_alloca(g, res_ty, "rtres");
    LLVMBuildStore(g->builder, LLVMConstNull(res_ty), res);
    LLVMValueRef failed =
        LLVMBuildICmp(g->builder, LLVMIntEQ, ret, LLVMConstInt(i8_ty, 0, 0), "rterr");
    LLVMBuildStore(g->builder, LLVMBuildZExt(g->builder, failed, i8_ty, "rttag"),
                   LLVMBuildStructGEP2(g->builder, res_ty, res, 0, "rttagp"));
    LLVMValueRef payload = LLVMBuildStructGEP2(g->builder, res_ty, res, 1, "rtpay");

    LLVMBasicBlockRef ok_bb = nullptr;
    LLVMBasicBlockRef done_bb = nullptr;
    if (list_slot != nullptr) {
        LLVMBasicBlockRef err_bb = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, "rt.err");
        ok_bb = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, "rt.ok");
        done_bb = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, "rt.done");
        LLVMBuildCondBr(g->builder, failed, err_bb, ok_bb);
        LLVMPositionBuilderAtEnd(g->builder, err_bb);
    }
    LLVMBuildStore(g->builder, LLVMBuildLoad2(g->builder, str_ty, str_slot, "rtsv"), payload);
    if (list_slot != nullptr) {
        LLVMBuildBr(g->builder, done_bb);
        LLVMPositionBuilderAtEnd(g->builder, ok_bb);
        LLVMBuildStore(g->builder, LLVMBuildLoad2(g->builder, ptr_ty, list_slot, "rtlv"), payload);
        LLVMBuildBr(g->builder, done_bb);
        LLVMPositionBuilderAtEnd(g->builder, done_bb);
    }
    return LLVMBuildLoad2(g->builder, res_ty, res, "rtval");
}

bool lg_emit_heap_inst(gen_t *g, const ir_fn_t *fn, const ir_inst_t *in, LLVMValueRef *out_val) {
    LLVMValueRef out = nullptr;
    switch (in->op) {
    case IR_ALLOC: {
        LLVMTypeRef obj_ty = lg_llvm_type_of(g, in->type);
        LLVMTargetDataRef dl = lg_get_alloc_datalayout(g);
        if (obj_ty == nullptr || dl == nullptr) {
            return true;
        }
        uint64_t size = LLVMABISizeOfType(dl, obj_ty);
        uint64_t align = LLVMABIAlignmentOfType(dl, obj_ty);
        if (align == 0) {
            align = 1;
        }
        LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
        LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
        LLVMValueRef sz_val = LLVMConstInt(i64_ty, size, 0);
        LLVMValueRef al_val = LLVMConstInt(i64_ty, align, 0);
        if (in->alloc.kind == IR_ALLOC_REGION) {
            LLVMValueRef reg = lg_find_region_alloca(g, in->alloc.scope_id);
            if (reg == nullptr) {
                lg_fail(g, "IR_ALLOC references missing region %" PRIu32, in->alloc.scope_id);
                return true;
            }
            LLVMTypeRef params[3] = {ptr_ty, i64_ty, i64_ty};
            LLVMTypeRef fn_ty = nullptr;
            LLVMValueRef rfn = lg_get_rt_fn(g->mod, g->ctx, "xo_region_alloc", ptr_ty, params, 3,
                                         &fn_ty);
            LLVMValueRef args[3] = {reg, sz_val, al_val};
            out = LLVMBuildCall2(g->builder, fn_ty, rfn, args, 3, "ralloc");
        } else {
            LLVMTypeRef params[3] = {i64_ty, i64_ty, ptr_ty};
            LLVMTypeRef fn_ty = nullptr;
            LLVMValueRef rfn = lg_get_rt_fn(g->mod, g->ctx, "xo_rc_alloc", ptr_ty, params, 3,
                                         &fn_ty);
            LLVMValueRef args[3] = {sz_val, al_val, LLVMConstNull(ptr_ty)};
            out = LLVMBuildCall2(g->builder, fn_ty, rfn, args, 3, "rcalloc");
        }
        break;
    }
    case IR_LIST_NEW: {
        if (!g->has_list_tbaa) {
            llvmgen_init_list_tbaa(g->ctx, &g->list_tbaa);
            g->has_list_tbaa = true;
        }
        type_id_t elem_ty = type_list_elem(g->ir->types, in->type);
        LLVMTypeRef elem_llvm_ty = lg_llvm_type_of(g, elem_ty);
        LLVMTargetDataRef dl = lg_get_alloc_datalayout(g);
        if (elem_llvm_ty == nullptr || dl == nullptr) {
            return true;
        }
        uint64_t elem_size = LLVMABISizeOfType(dl, elem_llvm_ty);
        uint64_t elem_align = LLVMABIAlignmentOfType(dl, elem_llvm_ty);
        if (elem_align == 0) {
            elem_align = 1;
        }
        LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
        LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
        LLVMValueRef cap_val = LLVMConstInt(i64_ty, in->list_new.arg_count, 0);
        LLVMValueRef sz_val = LLVMConstInt(i64_ty, elem_size, 0);
        LLVMValueRef al_val = LLVMConstInt(i64_ty, elem_align, 0);
        LLVMValueRef list_ptr = nullptr;
        if (in->list_new.kind == IR_ALLOC_REGION) {
            LLVMValueRef reg = lg_find_region_alloca(g, in->list_new.scope_id);
            if (reg == nullptr) {
                lg_fail(g, "IR_LIST_NEW references missing region %" PRIu32, in->list_new.scope_id);
                return true;
            }
            LLVMTypeRef params[4] = {ptr_ty, i64_ty, i64_ty, i64_ty};
            LLVMTypeRef fn_ty = nullptr;
            LLVMValueRef rfn = lg_get_rt_fn(g->mod, g->ctx, "xo_list_new_region", ptr_ty, params, 4,
                                         &fn_ty);
            LLVMValueRef args[4] = {reg, cap_val, sz_val, al_val};
            list_ptr = LLVMBuildCall2(g->builder, fn_ty, rfn, args, 4, "list");
        } else {
            LLVMValueRef drop_fn = lg_get_list_drop_fn(g, in->type);
            LLVMTypeRef params[4] = {i64_ty, i64_ty, i64_ty, ptr_ty};
            LLVMTypeRef fn_ty = nullptr;
            LLVMValueRef rfn = lg_get_rt_fn(g->mod, g->ctx, "xo_list_new_rc", ptr_ty, params, 4,
                                         &fn_ty);
            LLVMValueRef args[4] = {cap_val, sz_val, al_val, drop_fn};
            list_ptr = LLVMBuildCall2(g->builder, fn_ty, rfn, args, 4, "rclist");
        }
        if (in->list_new.arg_count > 0) {
            LLVMTypeRef hdr_ty = lg_llvm_list_header_type(g->ctx);
            LLVMValueRef data = LLVMBuildLoad2(
                g->builder, ptr_ty, LLVMBuildStructGEP2(g->builder, hdr_ty, list_ptr, 0, "dp"),
                "data");
            llvmgen_set_tbaa(data, g->list_tbaa.md_kind, g->list_tbaa.data);
            for (uint32_t k = 0; k < in->list_new.arg_count; k++) {
                LLVMValueRef idx = LLVMConstInt(i64_ty, k, 0);
                LLVMValueRef ep = LLVMBuildGEP2(g->builder, elem_llvm_ty, data, &idx, 1, "ep");
                LLVMValueRef ev = g->vals[fn->args.items[in->list_new.arg_start + k]];
                LLVMValueRef st = LLVMBuildStore(g->builder, ev, ep);
                llvmgen_set_tbaa(st, g->list_tbaa.md_kind, g->list_tbaa.elem);
            }
            LLVMValueRef st_len = LLVMBuildStore(
                g->builder, cap_val, LLVMBuildStructGEP2(g->builder, hdr_ty, list_ptr, 1, "lp"));
            llvmgen_set_tbaa(st_len, g->list_tbaa.md_kind, g->list_tbaa.len);
        }
        out = list_ptr;
        break;
    }
    case IR_LIST_LEN: {
        if (!g->has_list_tbaa) {
            llvmgen_init_list_tbaa(g->ctx, &g->list_tbaa);
            g->has_list_tbaa = true;
        }
        LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
        LLVMTypeRef hdr_ty = lg_llvm_list_header_type(g->ctx);
        LLVMValueRef lp = g->vals[in->unop.operand];
        out = LLVMBuildLoad2(g->builder, i64_ty,
                             LLVMBuildStructGEP2(g->builder, hdr_ty, lp, 1, "lenp"), "len");
        llvmgen_set_tbaa(out, g->list_tbaa.md_kind, g->list_tbaa.len);
        break;
    }
    case IR_LIST_GET: {
        if (!g->has_list_tbaa) {
            llvmgen_init_list_tbaa(g->ctx, &g->list_tbaa);
            g->has_list_tbaa = true;
        }
        LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
        LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
        LLVMTypeRef hdr_ty = lg_llvm_list_header_type(g->ctx);
        LLVMTypeRef elem_ty = lg_llvm_type_of(g, in->type);
        LLVMValueRef lp = g->vals[in->binop.lhs];
        LLVMValueRef idx64 = lg_idx_to_i64(g, g->vals[in->binop.rhs], in->aux_type);
        if ((in->flags & IR_F_UNCHECKED) == 0) {
            LLVMValueRef len = LLVMBuildLoad2(
                g->builder, i64_ty, LLVMBuildStructGEP2(g->builder, hdr_ty, lp, 1, "lenp"), "len");
            llvmgen_set_tbaa(len, g->list_tbaa.md_kind, g->list_tbaa.len);
            LLVMValueRef oob = LLVMBuildICmp(g->builder, LLVMIntUGE, idx64, len, "oob");
            lg_emit_trap_if(g, oob, "oobtrap");
        }
        LLVMValueRef data = LLVMBuildLoad2(
            g->builder, ptr_ty, LLVMBuildStructGEP2(g->builder, hdr_ty, lp, 0, "dp"), "data");
        llvmgen_set_tbaa(data, g->list_tbaa.md_kind, g->list_tbaa.data);
        LLVMValueRef ep = LLVMBuildGEP2(g->builder, elem_ty, data, &idx64, 1, "ep");
        out = LLVMBuildLoad2(g->builder, elem_ty, ep, "lelm");
        llvmgen_set_tbaa(out, g->list_tbaa.md_kind, g->list_tbaa.elem);
        break;
    }
    case IR_LIST_SET: {
        if (!g->has_list_tbaa) {
            llvmgen_init_list_tbaa(g->ctx, &g->list_tbaa);
            g->has_list_tbaa = true;
        }
        LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
        LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
        LLVMTypeRef hdr_ty = lg_llvm_list_header_type(g->ctx);
        LLVMTypeRef elem_ty = lg_llvm_type_of(g, in->aux_type);
        LLVMValueRef lp = g->vals[in->list_set.list];
        LLVMValueRef idx64 = lg_idx_to_i64(g, g->vals[in->list_set.index], in->list_set.index_type);
        if ((in->flags & IR_F_UNCHECKED) == 0) {
            LLVMValueRef len = LLVMBuildLoad2(
                g->builder, i64_ty, LLVMBuildStructGEP2(g->builder, hdr_ty, lp, 1, "lenp"), "len");
            llvmgen_set_tbaa(len, g->list_tbaa.md_kind, g->list_tbaa.len);
            LLVMValueRef oob = LLVMBuildICmp(g->builder, LLVMIntUGE, idx64, len, "oob");
            lg_emit_trap_if(g, oob, "oobtrap");
        }
        LLVMValueRef data = LLVMBuildLoad2(
            g->builder, ptr_ty, LLVMBuildStructGEP2(g->builder, hdr_ty, lp, 0, "dp"), "data");
        llvmgen_set_tbaa(data, g->list_tbaa.md_kind, g->list_tbaa.data);
        LLVMValueRef ep = LLVMBuildGEP2(g->builder, elem_ty, data, &idx64, 1, "ep");
        if (ir_type_is_rc_capable(g->ir, in->aux_type)) {
            LLVMValueRef old = LLVMBuildLoad2(g->builder, elem_ty, ep, "oldel");
            llvmgen_set_tbaa(old, g->list_tbaa.md_kind, g->list_tbaa.elem);
            lg_emit_rc_op_raw(g->ctx, g->mod, g->builder, g->ir->types, g->ir->shapes,
                              g->ir->shape_field_types, g->ir->cap_fn_nodes, g->ir->n_cap_fn_nodes,
                              in->aux_type, old, false);
        }
        LLVMValueRef st = LLVMBuildStore(g->builder, g->vals[in->list_set.val], ep);
        llvmgen_set_tbaa(st, g->list_tbaa.md_kind, g->list_tbaa.elem);
        return true;
    }
    case IR_LIST_RESERVE: {
        LLVMTypeRef elem_llvm_ty = lg_llvm_type_of(g, in->aux_type);
        LLVMTargetDataRef dl = lg_get_alloc_datalayout(g);
        if (elem_llvm_ty == nullptr || dl == nullptr) {
            return true;
        }
        uint64_t elem_size = LLVMABISizeOfType(dl, elem_llvm_ty);
        uint64_t elem_align = LLVMABIAlignmentOfType(dl, elem_llvm_ty);
        if (elem_align == 0) {
            elem_align = 1;
        }
        LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
        LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
        LLVMTypeRef rparams[4] = {ptr_ty, i64_ty, i64_ty, i64_ty};
        LLVMTypeRef rty = nullptr;
        LLVMValueRef rfn = lg_get_rt_helper(g->mod, g->ctx, "xo_list_reserve", rparams, 4, &rty);
        LLVMValueRef rargs[4] = {
            g->vals[in->binop.lhs],
            g->vals[in->binop.rhs],
            LLVMConstInt(i64_ty, elem_size, 0),
            LLVMConstInt(i64_ty, elem_align, 0),
        };
        LLVMBuildCall2(g->builder, rty, rfn, rargs, 4, "");
        return true;
    }
    case IR_LIST_PUSH: {
        LLVMTypeRef elem_llvm_ty = lg_llvm_type_of(g, in->aux_type);
        LLVMTargetDataRef dl = lg_get_alloc_datalayout(g);
        if (elem_llvm_ty == nullptr || dl == nullptr) {
            return true;
        }
        uint64_t elem_size = LLVMABISizeOfType(dl, elem_llvm_ty);
        uint64_t elem_align = LLVMABIAlignmentOfType(dl, elem_llvm_ty);
        if (elem_align == 0) {
            elem_align = 1;
        }
        LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
        LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
        LLVMTypeRef hdr_ty = lg_llvm_list_header_type(g->ctx);
        LLVMTypeRef rparams[4] = {ptr_ty, i64_ty, i64_ty, i64_ty};
        LLVMTypeRef rty = nullptr;
        LLVMValueRef rfn = lg_get_rt_helper(g->mod, g->ctx, "xo_list_reserve", rparams, 4, &rty);
        if (!g->has_list_tbaa) {
            llvmgen_init_list_tbaa(g->ctx, &g->list_tbaa);
            g->has_list_tbaa = true;
        }
        llvmgen_emit_list_push(g->ctx, g->builder, hdr_ty, g->vals[in->binop.lhs],
                               elem_llvm_ty, elem_size, elem_align, g->vals[in->binop.rhs],
                               rfn, rty, &g->list_tbaa);
        return true;
    }
    case IR_STR_BUILD: {
        LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
        LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
        /* Fast path for `a + b` on two `str` values: single exact-size allocation. */
        if (in->str_build.part_count == 2) {
            ir_str_part_t p0 = fn->str_parts.items[in->str_build.part_start];
            ir_str_part_t p1 = fn->str_parts.items[in->str_build.part_start + 1];
            if (p0.is_hole && p1.is_hole && type_is_str_like(p0.type) && p0.type == p1.type &&
                p0.type == in->type) {
                LLVMValueRef sa = g->vals[p0.val];
                LLVMValueRef sbv = g->vals[p1.val];
                LLVMValueRef aptr = LLVMBuildExtractValue(g->builder, sa, 0, "aptr");
                LLVMValueRef alen = LLVMBuildExtractValue(g->builder, sa, 1, "alen");
                LLVMValueRef bptr = LLVMBuildExtractValue(g->builder, sbv, 0, "bptr");
                LLVMValueRef blen = LLVMBuildExtractValue(g->builder, sbv, 1, "blen");
                LLVMValueRef len_ptr = g->strlen_alloca;
                LLVMValueRef buf_ptr = nullptr;
                LLVMValueRef owner = nullptr;
                if (in->str_build.kind == IR_ALLOC_REGION) {
                    LLVMValueRef reg = lg_find_region_alloca(g, in->str_build.scope_id);
                    if (reg == nullptr) {
                        lg_fail(g, "IR_STR_BUILD references missing region %" PRIu32,
                                in->str_build.scope_id);
                        return true;
                    }
                    LLVMTypeRef cparams[6] = {ptr_ty, ptr_ty, i64_ty, ptr_ty, i64_ty, ptr_ty};
                    LLVMTypeRef cty = nullptr;
                    LLVMValueRef cfn = lg_get_rt_fn(g->mod, g->ctx, "xo_str_cat_region", ptr_ty,
                                                    cparams, 6, &cty);
                    LLVMValueRef cargs[6] = {reg, aptr, alen, bptr, blen, len_ptr};
                    buf_ptr = LLVMBuildCall2(g->builder, cty, cfn, cargs, 6, "catbuf");
                    owner = LLVMConstNull(ptr_ty);
                } else {
                    LLVMTypeRef cparams[5] = {ptr_ty, i64_ty, ptr_ty, i64_ty, ptr_ty};
                    LLVMTypeRef cty = nullptr;
                    LLVMValueRef cfn =
                        lg_get_rt_fn(g->mod, g->ctx, "xo_str_cat_rc", ptr_ty, cparams, 5, &cty);
                    LLVMValueRef cargs[5] = {aptr, alen, bptr, blen, len_ptr};
                    buf_ptr = LLVMBuildCall2(g->builder, cty, cfn, cargs, 5, "catbuf");
                    owner = buf_ptr;
                }
                LLVMValueRef len = LLVMBuildLoad2(g->builder, i64_ty, len_ptr, "catlen");
                LLVMValueRef res = LLVMGetUndef(lg_llvm_str_type(g->ctx));
                res = LLVMBuildInsertValue(g->builder, res, buf_ptr, 0, "c0");
                res = LLVMBuildInsertValue(g->builder, res, len, 1, "c1");
                res = LLVMBuildInsertValue(g->builder, res, owner, 2, "c2");
                out = res;
                break;
            }
        }
        LLVMValueRef sb = g->strbuf_alloca;
        LLVMTypeRef init_ty = nullptr;
        LLVMValueRef init_fn = lg_get_rt_helper(g->mod, g->ctx, "xo_strbuf_init", &ptr_ty, 1,
                                             &init_ty);
        LLVMBuildCall2(g->builder, init_ty, init_fn, &sb, 1, "");

        for (uint32_t k = 0; k < in->str_build.part_count; k++) {
            ir_str_part_t p = fn->str_parts.items[in->str_build.part_start + k];
            if (!p.is_hole) {
                ir_str_t lit = g->ir->strings.items[p.str_id];
                if (lit.len == 0) {
                    continue;
                }
                LLVMValueRef sconst = lg_get_str_const(g, p.str_id);
                LLVMTypeRef params[3] = {ptr_ty, ptr_ty, i64_ty};
                LLVMTypeRef fn_ty = nullptr;
                LLVMValueRef bfn = lg_get_rt_helper(g->mod, g->ctx, "xo_strbuf_bytes", params, 3,
                                                 &fn_ty);
                LLVMValueRef args[3] = {
                    sb,
                    LLVMBuildExtractValue(g->builder, sconst, 0, "lptr"),
                    LLVMBuildExtractValue(g->builder, sconst, 1, "llen"),
                };
                LLVMBuildCall2(g->builder, fn_ty, bfn, args, 3, "");
            } else {
                /*
                 * In `b"..."` interpolation, `str`, `bytes`, and `locator`
                 * holes copy their raw payload bytes directly; in `p"..."`
                 * interpolation, `str` and `locator` copy raw payload bytes.
                 */
                bool raw_bytes = (in->type == TYPE_BYTES && type_is_str_like(p.type)) ||
                                 (in->type == TYPE_LOCATOR &&
                                  (p.type == TYPE_STR || p.type == TYPE_LOCATOR));
                if (raw_bytes) {
                    LLVMTypeRef params[3] = {ptr_ty, ptr_ty, i64_ty};
                    LLVMTypeRef fn_ty = nullptr;
                    LLVMValueRef bfn = lg_get_rt_helper(g->mod, g->ctx, "xo_strbuf_bytes", params,
                                                        3, &fn_ty);
                    LLVMValueRef args[3] = {
                        sb,
                        LLVMBuildExtractValue(g->builder, g->vals[p.val], 0, "hptr"),
                        LLVMBuildExtractValue(g->builder, g->vals[p.val], 1, "hlen"),
                    };
                    LLVMBuildCall2(g->builder, fn_ty, bfn, args, 3, "");
                } else {
                    lg_emit_fmt_value(g->arena, g->ctx, g->mod, g->builder, sb, g->ir->types,
                                      g->shape_descs, g->nshape_descs, p.type, g->vals[p.val],
                                      false, &g->error, &g->oom);
                }
            }
        }

        LLVMValueRef len_ptr = g->strlen_alloca;
        LLVMValueRef buf_ptr = nullptr;
        LLVMValueRef owner = nullptr;
        if (in->str_build.kind == IR_ALLOC_REGION) {
            LLVMValueRef reg = lg_find_region_alloca(g, in->str_build.scope_id);
            if (reg == nullptr) {
                lg_fail(g, "IR_STR_BUILD references missing region %" PRIu32, in->str_build.scope_id);
                return true;
            }
            LLVMTypeRef fparams[3] = {ptr_ty, ptr_ty, ptr_ty};
            LLVMTypeRef fty = nullptr;
            LLVMValueRef ffn = lg_get_rt_fn(g->mod, g->ctx, "xo_strbuf_finish_region", ptr_ty,
                                         fparams, 3, &fty);
            LLVMValueRef fargs[3] = {sb, reg, len_ptr};
            buf_ptr = LLVMBuildCall2(g->builder, fty, ffn, fargs, 3, "sbuf");
            owner = LLVMConstNull(ptr_ty);
        } else {
            LLVMTypeRef fparams[2] = {ptr_ty, ptr_ty};
            LLVMTypeRef fty = nullptr;
            LLVMValueRef ffn = lg_get_rt_fn(g->mod, g->ctx, "xo_strbuf_finish_rc", ptr_ty,
                                         fparams, 2, &fty);
            LLVMValueRef fargs[2] = {sb, len_ptr};
            buf_ptr = LLVMBuildCall2(g->builder, fty, ffn, fargs, 2, "sbuf");
            owner = buf_ptr;
        }
        LLVMValueRef len = LLVMBuildLoad2(g->builder, i64_ty, len_ptr, "slen");
        LLVMValueRef res = LLVMGetUndef(lg_llvm_str_type(g->ctx));
        res = LLVMBuildInsertValue(g->builder, res, buf_ptr, 0, "s0");
        res = LLVMBuildInsertValue(g->builder, res, len, 1, "s1");
        res = LLVMBuildInsertValue(g->builder, res, owner, 2, "s2");
        out = res;
        break;
    }
    case IR_STR_LEN: {
        out = LLVMBuildExtractValue(g->builder, g->vals[in->unop.operand], 1, "slen");
        break;
    }
    case IR_STR_GET: {
        LLVMTypeRef i8_ty = LLVMInt8TypeInContext(g->ctx);
        LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
        LLVMValueRef sv = g->vals[in->binop.lhs];
        LLVMValueRef sptr = LLVMBuildExtractValue(g->builder, sv, 0, "sptr");
        LLVMValueRef slen = LLVMBuildExtractValue(g->builder, sv, 1, "slen");
        LLVMValueRef idx = g->vals[in->binop.rhs];
        type_id_t ity = in->aux_type;
        unsigned bits = lg_type_bits(ity);
        bool is_sig = type_is_signed_int(ity);
        LLVMValueRef idx64 =
            bits == 64 ? idx : (is_sig ? LLVMBuildSExt(g->builder, idx, i64_ty, "isext")
                                       : LLVMBuildZExt(g->builder, idx, i64_ty, "izext"));
        if ((in->flags & IR_F_UNCHECKED) == 0) {
            LLVMValueRef bad;
            if (is_sig) {
                LLVMValueRef neg =
                    LLVMBuildICmp(g->builder, LLVMIntSLT, idx64, LLVMConstInt(i64_ty, 0, 0), "sneg");
                LLVMValueRef hi = LLVMBuildICmp(g->builder, LLVMIntSGE, idx64, slen, "shi");
                bad = LLVMBuildOr(g->builder, neg, hi, "soob");
            } else {
                bad = LLVMBuildICmp(g->builder, LLVMIntUGE, idx64, slen, "suoob");
            }
            lg_emit_trap_if(g, bad, "str.oob");
        }
        LLVMValueRef bp = LLVMBuildGEP2(g->builder, i8_ty, sptr, &idx64, 1, "sbp");
        out = LLVMBuildLoad2(g->builder, i8_ty, bp, "sbyte");
        break;
    }
    case IR_STR_SLICE: {
        LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
        LLVMTypeRef i8_ty = LLVMInt8TypeInContext(g->ctx);
        LLVMTypeRef i32_ty = LLVMInt32TypeInContext(g->ctx);
        LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
        LLVMTypeRef str_ty = lg_llvm_str_type(g->ctx);
        LLVMTypeRef res_ty = lg_llvm_type_of(g, in->type);
        if (res_ty == nullptr) {
            return true;
        }
        LLVMValueRef sv = g->vals[in->str_slice.str];
        LLVMValueRef start_v = g->vals[in->str_slice.start];
        LLVMValueRef end_v = g->vals[in->str_slice.end];
        LLVMValueRef sptr = LLVMBuildExtractValue(g->builder, sv, 0, "slptr");
        LLVMValueRef slen = LLVMBuildExtractValue(g->builder, sv, 1, "sllen");
        LLVMValueRef sowner = LLVMBuildExtractValue(g->builder, sv, 2, "slown");

        LLVMTypeRef cparams[4] = {ptr_ty, i64_ty, i64_ty, i64_ty};
        LLVMTypeRef cty = nullptr;
        LLVMValueRef cfn =
            lg_get_rt_fn(g->mod, g->ctx, "xo_str_slice_check", i32_ty, cparams, 4, &cty);
        LLVMValueRef cargs[4] = {sptr, slen, start_v, end_v};
        LLVMValueRef status = LLVMBuildCall2(g->builder, cty, cfn, cargs, 4, "slchk");

        LLVMBasicBlockRef entry = LLVMGetEntryBasicBlock(g->cur_fn);
        LLVMValueRef first = LLVMGetFirstInstruction(entry);
        LLVMBuilderRef eb = LLVMCreateBuilderInContext(g->ctx);
        if (first != nullptr) {
            LLVMPositionBuilderBefore(eb, first);
        } else {
            LLVMPositionBuilderAtEnd(eb, entry);
        }
        LLVMValueRef rslot = LLVMBuildAlloca(eb, res_ty, "slres");
        LLVMDisposeBuilder(eb);

        LLVMBasicBlockRef ok_bb = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, "sl.ok");
        LLVMBasicBlockRef nonempty_bb =
            LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, "sl.nonempty");
        LLVMBasicBlockRef empty_bb = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, "sl.empty");
        LLVMBasicBlockRef oob_bb = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, "sl.oob");
        LLVMBasicBlockRef utf8_bb = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, "sl.utf8");
        LLVMBasicBlockRef done_bb = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, "sl.done");

        LLVMValueRef sw = LLVMBuildSwitch(g->builder, status, oob_bb, 2);
        LLVMAddCase(sw, LLVMConstInt(i32_ty, 0, 0), ok_bb);
        LLVMAddCase(sw, LLVMConstInt(i32_ty, 2, 0), utf8_bb);

        LLVMPositionBuilderAtEnd(g->builder, ok_bb);
        LLVMValueRef nlen = LLVMBuildSub(g->builder, end_v, start_v, "slnlen");
        LLVMValueRef is_nonempty =
            LLVMBuildICmp(g->builder, LLVMIntSGT, nlen, LLVMConstInt(i64_ty, 0, 0), "slne");
        LLVMBuildCondBr(g->builder, is_nonempty, nonempty_bb, empty_bb);

        LLVMPositionBuilderAtEnd(g->builder, nonempty_bb);
        LLVMValueRef nptr = LLVMBuildGEP2(g->builder, i8_ty, sptr, &start_v, 1, "slnptr");
        LLVMValueRef slice_val = LLVMGetUndef(str_ty);
        slice_val = LLVMBuildInsertValue(g->builder, slice_val, nptr, 0, "sl0");
        slice_val = LLVMBuildInsertValue(g->builder, slice_val, nlen, 1, "sl1");
        slice_val = LLVMBuildInsertValue(g->builder, slice_val, sowner, 2, "sl2");
        lg_emit_rc_op_raw(g->ctx, g->mod, g->builder, g->ir->types, g->ir->shapes,
                          g->ir->shape_field_types, g->ir->cap_fn_nodes, g->ir->n_cap_fn_nodes,
                          TYPE_STR, slice_val, true);
        LLVMBuildStore(g->builder, LLVMConstNull(res_ty), rslot);
        LLVMBuildStore(g->builder, LLVMConstInt(i8_ty, 0, 0),
                       LLVMBuildStructGEP2(g->builder, res_ty, rslot, 0, "slokt"));
        LLVMBuildStore(g->builder, slice_val,
                       LLVMBuildStructGEP2(g->builder, res_ty, rslot, 1, "slokp"));
        LLVMBuildBr(g->builder, done_bb);

        LLVMPositionBuilderAtEnd(g->builder, empty_bb);
        LLVMBuildStore(g->builder, LLVMConstNull(res_ty), rslot);
        LLVMBuildStore(g->builder, LLVMConstInt(i8_ty, 0, 0),
                       LLVMBuildStructGEP2(g->builder, res_ty, rslot, 0, "slemt"));
        LLVMBuildBr(g->builder, done_bb);

        LLVMPositionBuilderAtEnd(g->builder, oob_bb);
        {
            LLVMValueRef emsg = LLVMBuildGlobalStringPtr(g->builder, "out of bounds", "sloobmsg");
            LLVMValueRef estr = LLVMGetUndef(str_ty);
            estr = LLVMBuildInsertValue(g->builder, estr, emsg, 0, "oe0");
            estr = LLVMBuildInsertValue(g->builder, estr, LLVMConstInt(i64_ty, 13, 0), 1, "oe1");
            estr = LLVMBuildInsertValue(g->builder, estr, LLVMConstNull(ptr_ty), 2, "oe2");
            LLVMBuildStore(g->builder, LLVMConstNull(res_ty), rslot);
            LLVMBuildStore(g->builder, LLVMConstInt(i8_ty, 1, 0),
                           LLVMBuildStructGEP2(g->builder, res_ty, rslot, 0, "sloobt"));
            LLVMBuildStore(g->builder, estr,
                           LLVMBuildStructGEP2(g->builder, res_ty, rslot, 1, "sloobp"));
            LLVMBuildBr(g->builder, done_bb);
        }

        LLVMPositionBuilderAtEnd(g->builder, utf8_bb);
        {
            LLVMValueRef emsg =
                LLVMBuildGlobalStringPtr(g->builder, "not a utf-8 boundary", "slutf8msg");
            LLVMValueRef estr = LLVMGetUndef(str_ty);
            estr = LLVMBuildInsertValue(g->builder, estr, emsg, 0, "ue0");
            estr = LLVMBuildInsertValue(g->builder, estr, LLVMConstInt(i64_ty, 20, 0), 1, "ue1");
            estr = LLVMBuildInsertValue(g->builder, estr, LLVMConstNull(ptr_ty), 2, "ue2");
            LLVMBuildStore(g->builder, LLVMConstNull(res_ty), rslot);
            LLVMBuildStore(g->builder, LLVMConstInt(i8_ty, 1, 0),
                           LLVMBuildStructGEP2(g->builder, res_ty, rslot, 0, "slutf8t"));
            LLVMBuildStore(g->builder, estr,
                           LLVMBuildStructGEP2(g->builder, res_ty, rslot, 1, "slutf8p"));
            LLVMBuildBr(g->builder, done_bb);
        }

        LLVMPositionBuilderAtEnd(g->builder, done_bb);
        out = LLVMBuildLoad2(g->builder, res_ty, rslot, "slval");
        break;
    }
    case IR_STR_CASE: {
        LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
        LLVMTypeRef i8_ty = LLVMInt8TypeInContext(g->ctx);
        LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
        LLVMValueRef sv = g->vals[in->str_alloc.a];
        LLVMValueRef sptr = LLVMBuildExtractValue(g->builder, sv, 0, "cptr");
        LLVMValueRef slen = LLVMBuildExtractValue(g->builder, sv, 1, "clen");
        LLVMValueRef up = LLVMConstInt(i8_ty, in->str_alloc.subop, 0);
        LLVMValueRef buf_ptr = nullptr;
        LLVMValueRef owner = nullptr;
        if (in->str_alloc.kind == IR_ALLOC_REGION) {
            LLVMValueRef reg = lg_find_region_alloca(g, in->str_alloc.scope_id);
            if (reg == nullptr) {
                lg_fail(g, "IR_STR_CASE references missing region %" PRIu32,
                        in->str_alloc.scope_id);
                return true;
            }
            LLVMTypeRef cparams[4] = {ptr_ty, ptr_ty, i64_ty, i8_ty};
            LLVMTypeRef cty = nullptr;
            LLVMValueRef cfn =
                lg_get_rt_fn(g->mod, g->ctx, "xo_str_case_region", ptr_ty, cparams, 4, &cty);
            LLVMValueRef cargs[4] = {reg, sptr, slen, up};
            buf_ptr = LLVMBuildCall2(g->builder, cty, cfn, cargs, 4, "casebuf");
            owner = LLVMConstNull(ptr_ty);
        } else {
            LLVMTypeRef cparams[3] = {ptr_ty, i64_ty, i8_ty};
            LLVMTypeRef cty = nullptr;
            LLVMValueRef cfn =
                lg_get_rt_fn(g->mod, g->ctx, "xo_str_case_rc", ptr_ty, cparams, 3, &cty);
            LLVMValueRef cargs[3] = {sptr, slen, up};
            buf_ptr = LLVMBuildCall2(g->builder, cty, cfn, cargs, 3, "casebuf");
            owner = buf_ptr;
        }
        LLVMValueRef res = LLVMGetUndef(lg_llvm_str_type(g->ctx));
        res = LLVMBuildInsertValue(g->builder, res, buf_ptr, 0, "cs0");
        res = LLVMBuildInsertValue(g->builder, res, slen, 1, "cs1");
        res = LLVMBuildInsertValue(g->builder, res, owner, 2, "cs2");
        out = res;
        break;
    }
    case IR_STR_REPEAT: {
        LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
        LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
        LLVMValueRef sv = g->vals[in->str_alloc.a];
        LLVMValueRef nv = g->vals[in->str_alloc.b];
        LLVMValueRef sptr = LLVMBuildExtractValue(g->builder, sv, 0, "rptr");
        LLVMValueRef slen = LLVMBuildExtractValue(g->builder, sv, 1, "rlen");
        LLVMValueRef len_ptr = g->strlen_alloca;
        LLVMValueRef buf_ptr = nullptr;
        LLVMValueRef owner = nullptr;
        if (in->str_alloc.kind == IR_ALLOC_REGION) {
            LLVMValueRef reg = lg_find_region_alloca(g, in->str_alloc.scope_id);
            if (reg == nullptr) {
                lg_fail(g, "IR_STR_REPEAT references missing region %" PRIu32,
                        in->str_alloc.scope_id);
                return true;
            }
            LLVMTypeRef rparams[5] = {ptr_ty, ptr_ty, i64_ty, i64_ty, ptr_ty};
            LLVMTypeRef rty = nullptr;
            LLVMValueRef rfn =
                lg_get_rt_fn(g->mod, g->ctx, "xo_str_repeat_region", ptr_ty, rparams, 5, &rty);
            LLVMValueRef rargs[5] = {reg, sptr, slen, nv, len_ptr};
            buf_ptr = LLVMBuildCall2(g->builder, rty, rfn, rargs, 5, "repbuf");
            owner = LLVMConstNull(ptr_ty);
        } else {
            LLVMTypeRef rparams[4] = {ptr_ty, i64_ty, i64_ty, ptr_ty};
            LLVMTypeRef rty = nullptr;
            LLVMValueRef rfn =
                lg_get_rt_fn(g->mod, g->ctx, "xo_str_repeat_rc", ptr_ty, rparams, 4, &rty);
            LLVMValueRef rargs[4] = {sptr, slen, nv, len_ptr};
            buf_ptr = LLVMBuildCall2(g->builder, rty, rfn, rargs, 4, "repbuf");
            owner = buf_ptr;
        }
        LLVMValueRef out_len = LLVMBuildLoad2(g->builder, i64_ty, len_ptr, "replen");
        LLVMValueRef res = LLVMGetUndef(lg_llvm_str_type(g->ctx));
        res = LLVMBuildInsertValue(g->builder, res, buf_ptr, 0, "rp0");
        res = LLVMBuildInsertValue(g->builder, res, out_len, 1, "rp1");
        res = LLVMBuildInsertValue(g->builder, res, owner, 2, "rp2");
        out = res;
        break;
    }
    case IR_STR_JOIN: {
        LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
        LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
        LLVMValueRef parts = g->vals[in->str_alloc.a];
        LLVMValueRef sep = g->vals[in->str_alloc.b];
        LLVMValueRef sep_ptr = LLVMBuildExtractValue(g->builder, sep, 0, "jsep");
        LLVMValueRef sep_len = LLVMBuildExtractValue(g->builder, sep, 1, "jsepl");
        LLVMValueRef len_ptr = g->strlen_alloca;
        LLVMValueRef buf_ptr = nullptr;
        LLVMValueRef owner = nullptr;
        if (in->str_alloc.kind == IR_ALLOC_REGION) {
            LLVMValueRef reg = lg_find_region_alloca(g, in->str_alloc.scope_id);
            if (reg == nullptr) {
                lg_fail(g, "IR_STR_JOIN references missing region %" PRIu32,
                        in->str_alloc.scope_id);
                return true;
            }
            LLVMTypeRef jparams[5] = {ptr_ty, ptr_ty, ptr_ty, i64_ty, ptr_ty};
            LLVMTypeRef jty = nullptr;
            LLVMValueRef jfn =
                lg_get_rt_fn(g->mod, g->ctx, "xo_str_join_region", ptr_ty, jparams, 5, &jty);
            LLVMValueRef jargs[5] = {reg, parts, sep_ptr, sep_len, len_ptr};
            buf_ptr = LLVMBuildCall2(g->builder, jty, jfn, jargs, 5, "jbuf");
            owner = LLVMConstNull(ptr_ty);
        } else {
            LLVMTypeRef jparams[4] = {ptr_ty, ptr_ty, i64_ty, ptr_ty};
            LLVMTypeRef jty = nullptr;
            LLVMValueRef jfn =
                lg_get_rt_fn(g->mod, g->ctx, "xo_str_join_rc", ptr_ty, jparams, 4, &jty);
            LLVMValueRef jargs[4] = {parts, sep_ptr, sep_len, len_ptr};
            buf_ptr = LLVMBuildCall2(g->builder, jty, jfn, jargs, 4, "jbuf");
            owner = buf_ptr;
        }
        LLVMValueRef out_len = LLVMBuildLoad2(g->builder, i64_ty, len_ptr, "jlen");
        LLVMValueRef res = LLVMGetUndef(lg_llvm_str_type(g->ctx));
        res = LLVMBuildInsertValue(g->builder, res, buf_ptr, 0, "jn0");
        res = LLVMBuildInsertValue(g->builder, res, out_len, 1, "jn1");
        res = LLVMBuildInsertValue(g->builder, res, owner, 2, "jn2");
        out = res;
        break;
    }
    case IR_STR_PARSE_INT:
    case IR_STR_PARSE_FLOAT: {
        bool is_int = in->op == IR_STR_PARSE_INT;
        LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
        LLVMTypeRef i8_ty = LLVMInt8TypeInContext(g->ctx);
        LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
        LLVMTypeRef val_ty = is_int ? i64_ty : LLVMDoubleTypeInContext(g->ctx);
        LLVMTypeRef str_ty = lg_llvm_str_type(g->ctx);
        LLVMTypeRef res_ty = lg_llvm_type_of(g, in->type);
        if (res_ty == nullptr) {
            return true;
        }
        LLVMBasicBlockRef entry = LLVMGetEntryBasicBlock(g->cur_fn);
        LLVMValueRef first = LLVMGetFirstInstruction(entry);
        LLVMBuilderRef eb = LLVMCreateBuilderInContext(g->ctx);
        if (first != nullptr) {
            LLVMPositionBuilderBefore(eb, first);
        } else {
            LLVMPositionBuilderAtEnd(eb, entry);
        }
        LLVMValueRef vslot = LLVMBuildAlloca(eb, val_ty, "pval");
        LLVMValueRef rslot = LLVMBuildAlloca(eb, res_ty, "pres");
        LLVMDisposeBuilder(eb);

        LLVMValueRef sv = g->vals[in->unop.operand];
        LLVMValueRef sptr = LLVMBuildExtractValue(g->builder, sv, 0, "pptr");
        LLVMValueRef slen = LLVMBuildExtractValue(g->builder, sv, 1, "plen");
        LLVMTypeRef pparams[3] = {ptr_ty, i64_ty, ptr_ty};
        LLVMTypeRef pty = nullptr;
        LLVMValueRef pfn = lg_get_rt_fn(g->mod, g->ctx,
                                        is_int ? "xo_str_parse_int" : "xo_str_parse_float",
                                        i8_ty, pparams, 3, &pty);
        LLVMValueRef pargs[3] = {sptr, slen, vslot};
        LLVMValueRef ok_raw = LLVMBuildCall2(g->builder, pty, pfn, pargs, 3, "pok");
        LLVMValueRef ok_b =
            LLVMBuildICmp(g->builder, LLVMIntNE, ok_raw, LLVMConstInt(i8_ty, 0, 0), "pokb");

        LLVMBasicBlockRef ok_bb = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, "p.ok");
        LLVMBasicBlockRef err_bb = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, "p.err");
        LLVMBasicBlockRef done_bb = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, "p.done");
        LLVMBuildCondBr(g->builder, ok_b, ok_bb, err_bb);

        LLVMPositionBuilderAtEnd(g->builder, ok_bb);
        LLVMValueRef parsed = LLVMBuildLoad2(g->builder, val_ty, vslot, "pv");
        LLVMBuildStore(g->builder, LLVMConstNull(res_ty), rslot);
        LLVMBuildStore(g->builder, LLVMConstInt(i8_ty, 0, 0),
                       LLVMBuildStructGEP2(g->builder, res_ty, rslot, 0, "pokt"));
        LLVMBuildStore(g->builder, parsed,
                       LLVMBuildStructGEP2(g->builder, res_ty, rslot, 1, "pokp"));
        LLVMBuildBr(g->builder, done_bb);

        LLVMPositionBuilderAtEnd(g->builder, err_bb);
        LLVMValueRef emsg = LLVMBuildGlobalStringPtr(g->builder, "parse failed", "pfmsg");
        LLVMValueRef estr = LLVMGetUndef(str_ty);
        estr = LLVMBuildInsertValue(g->builder, estr, emsg, 0, "pe0");
        estr = LLVMBuildInsertValue(g->builder, estr, LLVMConstInt(i64_ty, 12, 0), 1, "pe1");
        estr = LLVMBuildInsertValue(g->builder, estr, LLVMConstNull(ptr_ty), 2, "pe2");
        LLVMBuildStore(g->builder, LLVMConstNull(res_ty), rslot);
        LLVMBuildStore(g->builder, LLVMConstInt(i8_ty, 1, 0),
                       LLVMBuildStructGEP2(g->builder, res_ty, rslot, 0, "perrt"));
        LLVMBuildStore(g->builder, estr,
                       LLVMBuildStructGEP2(g->builder, res_ty, rslot, 1, "perrp"));
        LLVMBuildBr(g->builder, done_bb);

        LLVMPositionBuilderAtEnd(g->builder, done_bb);
        out = LLVMBuildLoad2(g->builder, res_ty, rslot, "pvalres");
        break;
    }
    case IR_RTCALL:
        out = emit_rtcall(g, in);
        break;
    default:
        return false;
    }
    *out_val = out;
    return true;
}
