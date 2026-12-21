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
                lg_emit_fmt_value(g->arena, g->ctx, g->mod, g->builder, sb, g->ir->types,
                               g->shape_descs, g->nshape_descs, p.type, g->vals[p.val],
                               false, &g->error, &g->oom);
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
    default:
        return false;
    }
    *out_val = out;
    return true;
}
