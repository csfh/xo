/*
 * llvmgen/print/compound.c - Generated LLVM helpers for printing and
 * formatting shapes and lists.
 */

#include "llvmgen/print/internal.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

LLVMValueRef lg_pf_shape_printer_raw(arena_t *arena, LLVMContextRef ctx, LLVMModuleRef mod,
                                           const type_table_t *types,
                                           const llvmgen_shape_t *shapes, uint32_t nshapes,
                                           shape_id_t sid, const char **err_out, bool *oom_out) {
    char pname[48];
    snprintf(pname, sizeof pname, "xo.print.%" PRIu32, sid);
    LLVMValueRef existing = LLVMGetNamedFunction(mod, pname);
    if (existing != nullptr) {
        return existing;
    }
    if (shapes == nullptr || sid >= nshapes) {
        if (err_out != nullptr) {
            *err_out = lg_fmt_error(arena, "missing shape print metadata for shape %" PRIu32, sid);
        }
        return nullptr;
    }
    const llvmgen_shape_t *shape = &shapes[sid];
    char sname[32];
    snprintf(sname, sizeof sname, "xo.shape.%" PRIu32, sid);
    LLVMTypeRef st_ty = LLVMGetTypeByName2(ctx, sname);
    if (st_ty == nullptr) {
        if (err_out != nullptr) {
            *err_out = lg_fmt_error(arena, "missing struct type %s", sname);
        }
        return nullptr;
    }

    LLVMTypeRef params[1] = {st_ty};
    LLVMTypeRef pfn_ty = LLVMFunctionType(LLVMVoidTypeInContext(ctx), params, 1, 0);
    LLVMValueRef pfn = LLVMAddFunction(mod, pname, pfn_ty);
    LLVMSetLinkage(pfn, LLVMInternalLinkage);

    LLVMBuilderRef builder = LLVMCreateBuilderInContext(ctx);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(ctx, pfn, "entry");
    LLVMPositionBuilderAtEnd(builder, entry);
    LLVMValueRef agg = LLVMGetParam(pfn, 0);

    char *open_str = arena_alloc(arena, shape->name.len + 4);
    if (open_str == nullptr) {
        LLVMDisposeBuilder(builder);
        if (oom_out != nullptr) *oom_out = true;
        return nullptr;
    }
    memcpy(open_str, shape->name.ptr, shape->name.len);
    if (shape->nfields == 0) {
        open_str[shape->name.len] = '{';
        open_str[shape->name.len + 1] = '}';
        open_str[shape->name.len + 2] = '\0';
        lg_pf_emit_write_str(mod, ctx, builder, open_str);
        LLVMBuildRetVoid(builder);
        LLVMDisposeBuilder(builder);
        return pfn;
    }
    open_str[shape->name.len] = '{';
    open_str[shape->name.len + 1] = ' ';
    open_str[shape->name.len + 2] = '\0';
    lg_pf_emit_write_str(mod, ctx, builder, open_str);

    for (uint32_t f = 0; f < shape->nfields; f++) {
        const llvmgen_shape_field_t *fld = &shape->fields[f];
        size_t label_len = (f > 0 ? 2 : 0) + fld->name.len + 2;
        char *label = arena_alloc(arena, label_len + 1);
        if (label == nullptr) {
            LLVMDisposeBuilder(builder);
            if (oom_out != nullptr) *oom_out = true;
            return nullptr;
        }
        size_t pos = 0;
        if (f > 0) {
            label[pos++] = ',';
            label[pos++] = ' ';
        }
        memcpy(label + pos, fld->name.ptr, fld->name.len);
        pos += fld->name.len;
        label[pos++] = ':';
        label[pos++] = ' ';
        label[pos] = '\0';
        lg_pf_emit_write_str(mod, ctx, builder, label);

        LLVMValueRef fval = LLVMBuildExtractValue(builder, agg, f, "pfld");
        type_id_t fty = fld->type;
        if (fld->child_shape != UINT32_MAX) {
            LLVMValueRef child_pfn = lg_pf_shape_printer_raw(arena, ctx, mod, types, shapes, nshapes,
                                                            fld->child_shape, err_out, oom_out);
            if (child_pfn == nullptr) {
                LLVMDisposeBuilder(builder);
                return nullptr;
            }
            LLVMValueRef cargs[1] = {fval};
            LLVMBuildCall2(builder, LLVMGlobalGetValueType(child_pfn), child_pfn, cargs, 1, "");
        } else if (type_is_sum(types, fty)) {
            LLVMValueRef spfn = lg_pf_sum_printer_raw(arena, ctx, mod, types, shapes, nshapes,
                                                      fty, err_out, oom_out);
            if (spfn == nullptr) {
                LLVMDisposeBuilder(builder);
                return nullptr;
            }
            LLVMBuildCall2(builder, LLVMGlobalGetValueType(spfn), spfn, &fval, 1, "");
        } else if (type_is_list(types, fty)) {
            LLVMValueRef lpfn = lg_pf_list_printer_raw(arena, ctx, mod, types, shapes, nshapes,
                                                      fty, err_out, oom_out);
            if (lpfn == nullptr) {
                LLVMDisposeBuilder(builder);
                return nullptr;
            }
            LLVMValueRef largs[1] = {fval};
            LLVMBuildCall2(builder, LLVMGlobalGetValueType(lpfn), lpfn, largs, 1, "");
        } else if (type_is_map(types, fty)) {
            LLVMValueRef mpfn = lg_pf_map_printer_raw(arena, ctx, mod, types, shapes, nshapes,
                                                      fty, err_out, oom_out);
            if (mpfn == nullptr) {
                LLVMDisposeBuilder(builder);
                return nullptr;
            }
            LLVMBuildCall2(builder, LLVMGlobalGetValueType(mpfn), mpfn, &fval, 1, "");
        } else if (type_is_tuple(types, fty)) {
            LLVMValueRef tpfn = lg_pf_tuple_printer_raw(arena, ctx, mod, types, shapes, nshapes,
                                                        fty, err_out, oom_out);
            if (tpfn == nullptr) {
                LLVMDisposeBuilder(builder);
                return nullptr;
            }
            LLVMBuildCall2(builder, LLVMGlobalGetValueType(tpfn), tpfn, &fval, 1, "");
        } else if (type_is_signed_int(fty)) {
            LLVMTypeRef i64_ty = LLVMInt64TypeInContext(ctx);
            if (lg_type_bits(fty) < 64) {
                fval = LLVMBuildSExt(builder, fval, i64_ty, "sext");
            }
            LLVMTypeRef wty = nullptr;
            LLVMValueRef wfn = lg_get_rt_helper(mod, ctx, "xo_write_i64", &i64_ty, 1, &wty);
            LLVMBuildCall2(builder, wty, wfn, &fval, 1, "");
        } else if (type_is_unsigned_int(fty)) {
            LLVMTypeRef i64_ty = LLVMInt64TypeInContext(ctx);
            if (lg_type_bits(fty) < 64) {
                fval = LLVMBuildZExt(builder, fval, i64_ty, "zext");
            }
            LLVMTypeRef wty = nullptr;
            LLVMValueRef wfn = lg_get_rt_helper(mod, ctx, "xo_write_ui64", &i64_ty, 1, &wty);
            LLVMBuildCall2(builder, wty, wfn, &fval, 1, "");
        } else if (fty == TYPE_BOOL) {
            LLVMTypeRef i8_ty = LLVMInt8TypeInContext(ctx);
            fval = LLVMBuildZExt(builder, fval, i8_ty, "zext");
            LLVMTypeRef wty = nullptr;
            LLVMValueRef wfn = lg_get_rt_helper(mod, ctx, "xo_write_bool", &i8_ty, 1, &wty);
            LLVMBuildCall2(builder, wty, wfn, &fval, 1, "");
        } else if (fty == TYPE_F32) {
            LLVMTypeRef f32_ty = LLVMFloatTypeInContext(ctx);
            LLVMTypeRef wty = nullptr;
            LLVMValueRef wfn = lg_get_rt_helper(mod, ctx, "xo_write_f32", &f32_ty, 1, &wty);
            LLVMBuildCall2(builder, wty, wfn, &fval, 1, "");
        } else if (fty == TYPE_F64) {
            LLVMTypeRef f64_ty = LLVMDoubleTypeInContext(ctx);
            LLVMTypeRef wty = nullptr;
            LLVMValueRef wfn = lg_get_rt_helper(mod, ctx, "xo_write_f64", &f64_ty, 1, &wty);
            LLVMBuildCall2(builder, wty, wfn, &fval, 1, "");
        } else if (type_is_str_like(fty)) {
            LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(ctx, 0);
            LLVMTypeRef i64_ty = LLVMInt64TypeInContext(ctx);
            LLVMTypeRef wparams[2] = {ptr_ty, i64_ty};
            LLVMTypeRef wty = nullptr;
            const char *wname = fty == TYPE_BYTES
                                    ? "xo_write_bytes_lit"
                                    : (fty == TYPE_LOCATOR ? "xo_write_locator_lit"
                                                           : "xo_write_str_quoted");
            LLVMValueRef wfn = lg_get_rt_helper(mod, ctx, wname, wparams, 2, &wty);
            LLVMValueRef wargs[2] = {
                LLVMBuildExtractValue(builder, fval, 0, "sptr"),
                LLVMBuildExtractValue(builder, fval, 1, "slen"),
            };
            LLVMBuildCall2(builder, wty, wfn, wargs, 2, "");
        } else if (fty == TYPE_DURATION) {
            LLVMTypeRef i64_ty = LLVMInt64TypeInContext(ctx);
            LLVMTypeRef wty = nullptr;
            LLVMValueRef wfn = lg_get_rt_helper(mod, ctx, "xo_write_duration", &i64_ty, 1, &wty);
            LLVMBuildCall2(builder, wty, wfn, &fval, 1, "");
        }
    }

    lg_pf_emit_write_str(mod, ctx, builder, " }");
    LLVMBuildRetVoid(builder);
    LLVMDisposeBuilder(builder);
    return pfn;
}

LLVMTypeRef lg_pf_type_of_with_nshapes(LLVMContextRef ctx, const type_table_t *types,
                                             uint32_t nshapes, type_id_t id) {
    if (type_is_shape(types, id)) {
        shape_id_t sid = type_shape_id(types, id);
        if (sid < nshapes) {
            char sname[32];
            snprintf(sname, sizeof sname, "xo.shape.%" PRIu32, sid);
            return LLVMGetTypeByName2(ctx, sname);
        }
        return nullptr;
    }
    if (type_is_sum(types, id)) {
        return lg_llvm_sum_type_of_raw(ctx, types, nullptr, nshapes, id);
    }
    if (type_is_tuple(types, id)) {
        const tuple_sig_t *ts = type_tuple_sig(types, id);
        if (ts == nullptr || ts->nelems == 0 || ts->nelems > 64) {
            return nullptr;
        }
        LLVMTypeRef fields[64];
        for (uint32_t i = 0; i < ts->nelems; i++) {
            fields[i] = lg_pf_type_of_with_nshapes(ctx, types, nshapes, ts->elems[i]);
            if (fields[i] == nullptr) {
                return nullptr;
            }
        }
        return LLVMStructTypeInContext(ctx, fields, ts->nelems, 0);
    }
    return lg_llvm_type_of_raw(ctx, types, nullptr, id);
}

static void pf_write_value(arena_t *arena, LLVMContextRef ctx, LLVMModuleRef mod,
                           LLVMBuilderRef builder, const type_table_t *types,
                           const llvmgen_shape_t *shapes, uint32_t nshapes,
                           type_id_t ty, LLVMValueRef val,
                           const char **err_out, bool *oom_out) {
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(ctx, 0);
    LLVMTypeRef i64_ty = LLVMInt64TypeInContext(ctx);
    if (ty == TYPE_UNIT) {
        lg_pf_emit_write_str(mod, ctx, builder, "unit");
    } else if (type_is_shape(types, ty)) {
        LLVMValueRef pfn = lg_pf_shape_printer_raw(arena, ctx, mod, types, shapes, nshapes,
                                                   type_shape_id(types, ty), err_out, oom_out);
        if (pfn != nullptr) {
            LLVMBuildCall2(builder, LLVMGlobalGetValueType(pfn), pfn, &val, 1, "");
        }
    } else if (type_is_sum(types, ty)) {
        LLVMValueRef pfn = lg_pf_sum_printer_raw(arena, ctx, mod, types, shapes, nshapes,
                                                 ty, err_out, oom_out);
        if (pfn != nullptr) {
            LLVMBuildCall2(builder, LLVMGlobalGetValueType(pfn), pfn, &val, 1, "");
        }
    } else if (type_is_list(types, ty)) {
        LLVMValueRef pfn = lg_pf_list_printer_raw(arena, ctx, mod, types, shapes, nshapes,
                                                  ty, err_out, oom_out);
        if (pfn != nullptr) {
            LLVMBuildCall2(builder, LLVMGlobalGetValueType(pfn), pfn, &val, 1, "");
        }
    } else if (type_is_map(types, ty)) {
        LLVMValueRef pfn = lg_pf_map_printer_raw(arena, ctx, mod, types, shapes, nshapes,
                                                 ty, err_out, oom_out);
        if (pfn != nullptr) {
            LLVMBuildCall2(builder, LLVMGlobalGetValueType(pfn), pfn, &val, 1, "");
        }
    } else if (type_is_tuple(types, ty)) {
        LLVMValueRef pfn = lg_pf_tuple_printer_raw(arena, ctx, mod, types, shapes, nshapes,
                                                   ty, err_out, oom_out);
        if (pfn != nullptr) {
            LLVMBuildCall2(builder, LLVMGlobalGetValueType(pfn), pfn, &val, 1, "");
        }
    } else if (type_is_signed_int(ty)) {
        if (lg_type_bits(ty) < 64) val = LLVMBuildSExt(builder, val, i64_ty, "sext");
        LLVMTypeRef wty = nullptr;
        LLVMValueRef wfn = lg_get_rt_helper(mod, ctx, "xo_write_i64", &i64_ty, 1, &wty);
        LLVMBuildCall2(builder, wty, wfn, &val, 1, "");
    } else if (type_is_unsigned_int(ty)) {
        if (lg_type_bits(ty) < 64) val = LLVMBuildZExt(builder, val, i64_ty, "zext");
        LLVMTypeRef wty = nullptr;
        LLVMValueRef wfn = lg_get_rt_helper(mod, ctx, "xo_write_ui64", &i64_ty, 1, &wty);
        LLVMBuildCall2(builder, wty, wfn, &val, 1, "");
    } else if (ty == TYPE_BOOL) {
        LLVMTypeRef i8_ty = LLVMInt8TypeInContext(ctx);
        val = LLVMBuildZExt(builder, val, i8_ty, "zext");
        LLVMTypeRef wty = nullptr;
        LLVMValueRef wfn = lg_get_rt_helper(mod, ctx, "xo_write_bool", &i8_ty, 1, &wty);
        LLVMBuildCall2(builder, wty, wfn, &val, 1, "");
    } else if (ty == TYPE_F32) {
        LLVMTypeRef f32_ty = LLVMFloatTypeInContext(ctx);
        LLVMTypeRef wty = nullptr;
        LLVMValueRef wfn = lg_get_rt_helper(mod, ctx, "xo_write_f32", &f32_ty, 1, &wty);
        LLVMBuildCall2(builder, wty, wfn, &val, 1, "");
    } else if (ty == TYPE_F64) {
        LLVMTypeRef f64_ty = LLVMDoubleTypeInContext(ctx);
        LLVMTypeRef wty = nullptr;
        LLVMValueRef wfn = lg_get_rt_helper(mod, ctx, "xo_write_f64", &f64_ty, 1, &wty);
        LLVMBuildCall2(builder, wty, wfn, &val, 1, "");
    } else if (type_is_str_like(ty)) {
        LLVMTypeRef wparams[2] = {ptr_ty, i64_ty};
        LLVMTypeRef wty = nullptr;
        const char *wname = ty == TYPE_BYTES
                                ? "xo_write_bytes_lit"
                                : (ty == TYPE_LOCATOR ? "xo_write_locator_lit"
                                                      : "xo_write_str_quoted");
        LLVMValueRef wfn = lg_get_rt_helper(mod, ctx, wname, wparams, 2, &wty);
        LLVMValueRef wargs[2] = {
            LLVMBuildExtractValue(builder, val, 0, "sptr"),
            LLVMBuildExtractValue(builder, val, 1, "slen"),
        };
        LLVMBuildCall2(builder, wty, wfn, wargs, 2, "");
    } else if (ty == TYPE_DURATION) {
        LLVMTypeRef wty = nullptr;
        LLVMValueRef wfn = lg_get_rt_helper(mod, ctx, "xo_write_duration", &i64_ty, 1, &wty);
        LLVMBuildCall2(builder, wty, wfn, &val, 1, "");
    }
}

LLVMValueRef lg_pf_sum_printer_raw(arena_t *arena, LLVMContextRef ctx, LLVMModuleRef mod,
                                   const type_table_t *types, const llvmgen_shape_t *shapes,
                                   uint32_t nshapes, type_id_t sum_ty,
                                   const char **err_out, bool *oom_out) {
    char pname[48];
    snprintf(pname, sizeof pname, "xo.print.sum.%" PRIu32, sum_ty);
    LLVMValueRef existing = LLVMGetNamedFunction(mod, pname);
    if (existing != nullptr) {
        return existing;
    }
    LLVMTypeRef sum_llvm = lg_pf_type_of_with_nshapes(ctx, types, nshapes, sum_ty);
    if (sum_llvm == nullptr) {
        if (err_out != nullptr) {
            *err_out = lg_fmt_error(arena, "missing LLVM type for sum %" PRIu32, sum_ty);
        }
        return nullptr;
    }
    LLVMTypeRef pfn_ty = LLVMFunctionType(LLVMVoidTypeInContext(ctx), &sum_llvm, 1, 0);
    LLVMValueRef pfn = LLVMAddFunction(mod, pname, pfn_ty);
    LLVMSetLinkage(pfn, LLVMInternalLinkage);

    LLVMBuilderRef b = LLVMCreateBuilderInContext(ctx);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(ctx, pfn, "entry");
    LLVMBasicBlockRef done = LLVMAppendBasicBlockInContext(ctx, pfn, "done");
    LLVMPositionBuilderAtEnd(b, entry);
    LLVMValueRef val = LLVMGetParam(pfn, 0);
    LLVMValueRef slot = LLVMBuildAlloca(b, sum_llvm, "sum");
    LLVMBuildStore(b, val, slot);
    LLVMValueRef tag = LLVMBuildExtractValue(b, val, 0, "tag");
    LLVMValueRef pay_ptr = LLVMBuildStructGEP2(b, sum_llvm, slot, 1, "payp");

    bool is_res = type_is_result(types, sum_ty);
    bool is_opt = type_is_option(types, sum_ty);
    uint32_t nv = type_sum_variant_count(types, sum_ty);
    LLVMValueRef sw = LLVMBuildSwitch(b, tag, done, nv);
    LLVMTypeRef i8_ty = LLVMInt8TypeInContext(ctx);
    for (uint32_t v = 0; v < nv; v++) {
        type_id_t vty = type_sum_variant_type(types, sum_ty, v);
        LLVMBasicBlockRef vbb = LLVMAppendBasicBlockInContext(ctx, pfn, "vp");
        LLVMAddCase(sw, LLVMConstInt(i8_ty, v, 0), vbb);
        LLVMPositionBuilderAtEnd(b, vbb);
        if (is_opt) {
            if (v == 1) {
                lg_pf_emit_write_str(mod, ctx, b, "none");
            } else {
                lg_pf_emit_write_str(mod, ctx, b, "some(");
                LLVMTypeRef vllvm = lg_pf_type_of_with_nshapes(ctx, types, nshapes, vty);
                LLVMValueRef pv = LLVMBuildLoad2(b, vllvm, pay_ptr, "pv");
                pf_write_value(arena, ctx, mod, b, types, shapes, nshapes, vty, pv, err_out,
                               oom_out);
                lg_pf_emit_write_str(mod, ctx, b, ")");
            }
            LLVMBuildBr(b, done);
            continue;
        }
        if (is_res) {
            lg_pf_emit_write_str(mod, ctx, b, v == 0 ? "ok(" : "err(");
        }
        if (vty == TYPE_UNIT) {
            lg_pf_emit_write_str(mod, ctx, b, "unit");
        } else {
            LLVMTypeRef vllvm = lg_pf_type_of_with_nshapes(ctx, types, nshapes, vty);
            LLVMValueRef pv = LLVMBuildLoad2(b, vllvm, pay_ptr, "pv");
            pf_write_value(arena, ctx, mod, b, types, shapes, nshapes, vty, pv, err_out, oom_out);
        }
        if (is_res) {
            lg_pf_emit_write_str(mod, ctx, b, ")");
        }
        LLVMBuildBr(b, done);
    }
    LLVMPositionBuilderAtEnd(b, done);
    LLVMBuildRetVoid(b);
    LLVMDisposeBuilder(b);
    return pfn;
}

LLVMValueRef lg_pf_list_printer_raw(arena_t *arena, LLVMContextRef ctx, LLVMModuleRef mod,
                                          const type_table_t *types,
                                          const llvmgen_shape_t *shapes, uint32_t nshapes,
                                          type_id_t list_ty, const char **err_out, bool *oom_out) {
    char pname[48];
    snprintf(pname, sizeof pname, "xo.print.list.%" PRIu32, list_ty);
    LLVMValueRef existing = LLVMGetNamedFunction(mod, pname);
    if (existing != nullptr) {
        return existing;
    }
    type_id_t elem_ty = type_list_elem(types, list_ty);
    LLVMTypeRef elem_llvm_ty = lg_pf_type_of_with_nshapes(ctx, types, nshapes, elem_ty);
    if (elem_llvm_ty == nullptr) {
        if (err_out != nullptr) {
            *err_out = lg_fmt_error(arena, "missing LLVM element type for list %" PRIu32, list_ty);
        }
        return nullptr;
    }
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(ctx, 0);
    LLVMTypeRef i64_ty = LLVMInt64TypeInContext(ctx);
    LLVMTypeRef hdr_ty = lg_llvm_list_header_type(ctx);
    LLVMTypeRef pfn_ty = LLVMFunctionType(LLVMVoidTypeInContext(ctx), &ptr_ty, 1, 0);
    LLVMValueRef pfn = LLVMAddFunction(mod, pname, pfn_ty);
    LLVMSetLinkage(pfn, LLVMInternalLinkage);

    LLVMBuilderRef builder = LLVMCreateBuilderInContext(ctx);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(ctx, pfn, "entry");
    LLVMBasicBlockRef cond = LLVMAppendBasicBlockInContext(ctx, pfn, "cond");
    LLVMBasicBlockRef body = LLVMAppendBasicBlockInContext(ctx, pfn, "body");
    LLVMBasicBlockRef sep_bb = LLVMAppendBasicBlockInContext(ctx, pfn, "sep");
    LLVMBasicBlockRef emit_bb = LLVMAppendBasicBlockInContext(ctx, pfn, "emit");
    LLVMBasicBlockRef done = LLVMAppendBasicBlockInContext(ctx, pfn, "done");

    LLVMPositionBuilderAtEnd(builder, entry);
    LLVMValueRef lp = LLVMGetParam(pfn, 0);
    LLVMValueRef data = LLVMBuildLoad2(builder, ptr_ty,
                                       LLVMBuildStructGEP2(builder, hdr_ty, lp, 0, "dp"), "data");
    LLVMValueRef len = LLVMBuildLoad2(builder, i64_ty,
                                      LLVMBuildStructGEP2(builder, hdr_ty, lp, 1, "lp"), "len");
    lg_pf_emit_write_str(mod, ctx, builder, "[");
    LLVMValueRef idx_slot = LLVMBuildAlloca(builder, i64_ty, "i");
    LLVMBuildStore(builder, LLVMConstInt(i64_ty, 0, 0), idx_slot);
    LLVMBuildBr(builder, cond);

    LLVMPositionBuilderAtEnd(builder, cond);
    LLVMValueRef ci = LLVMBuildLoad2(builder, i64_ty, idx_slot, "ci");
    LLVMBuildCondBr(builder, LLVMBuildICmp(builder, LLVMIntSLT, ci, len, "lt"), body, done);

    LLVMPositionBuilderAtEnd(builder, body);
    LLVMValueRef gt0 = LLVMBuildICmp(builder, LLVMIntSGT, ci, LLVMConstInt(i64_ty, 0, 0), "gt0");
    LLVMBuildCondBr(builder, gt0, sep_bb, emit_bb);

    LLVMPositionBuilderAtEnd(builder, sep_bb);
    lg_pf_emit_write_str(mod, ctx, builder, ", ");
    LLVMBuildBr(builder, emit_bb);

    LLVMPositionBuilderAtEnd(builder, emit_bb);
    LLVMValueRef ep = LLVMBuildGEP2(builder, elem_llvm_ty, data, &ci, 1, "ep");
    LLVMValueRef ev = LLVMBuildLoad2(builder, elem_llvm_ty, ep, "ev");
    if (type_is_shape(types, elem_ty)) {
        LLVMValueRef cpfn = lg_pf_shape_printer_raw(arena, ctx, mod, types, shapes, nshapes,
                                                   type_shape_id(types, elem_ty), err_out, oom_out);
        if (cpfn == nullptr) {
            LLVMDisposeBuilder(builder);
            return nullptr;
        }
        LLVMBuildCall2(builder, LLVMGlobalGetValueType(cpfn), cpfn, &ev, 1, "");
    } else if (type_is_sum(types, elem_ty)) {
        LLVMValueRef spfn = lg_pf_sum_printer_raw(arena, ctx, mod, types, shapes, nshapes,
                                                  elem_ty, err_out, oom_out);
        if (spfn == nullptr) {
            LLVMDisposeBuilder(builder);
            return nullptr;
        }
        LLVMBuildCall2(builder, LLVMGlobalGetValueType(spfn), spfn, &ev, 1, "");
    } else if (type_is_list(types, elem_ty)) {
        LLVMValueRef clfn = lg_pf_list_printer_raw(arena, ctx, mod, types, shapes, nshapes,
                                                  elem_ty, err_out, oom_out);
        if (clfn == nullptr) {
            LLVMDisposeBuilder(builder);
            return nullptr;
        }
        LLVMBuildCall2(builder, LLVMGlobalGetValueType(clfn), clfn, &ev, 1, "");
    } else if (type_is_map(types, elem_ty)) {
        LLVMValueRef mpfn = lg_pf_map_printer_raw(arena, ctx, mod, types, shapes, nshapes,
                                                  elem_ty, err_out, oom_out);
        if (mpfn == nullptr) {
            LLVMDisposeBuilder(builder);
            return nullptr;
        }
        LLVMBuildCall2(builder, LLVMGlobalGetValueType(mpfn), mpfn, &ev, 1, "");
    } else if (type_is_tuple(types, elem_ty)) {
        LLVMValueRef tpfn = lg_pf_tuple_printer_raw(arena, ctx, mod, types, shapes, nshapes,
                                                    elem_ty, err_out, oom_out);
        if (tpfn == nullptr) {
            LLVMDisposeBuilder(builder);
            return nullptr;
        }
        LLVMBuildCall2(builder, LLVMGlobalGetValueType(tpfn), tpfn, &ev, 1, "");
    } else if (type_is_signed_int(elem_ty)) {
        if (lg_type_bits(elem_ty) < 64) {
            ev = LLVMBuildSExt(builder, ev, i64_ty, "sext");
        }
        LLVMTypeRef wty = nullptr;
        LLVMValueRef wfn = lg_get_rt_helper(mod, ctx, "xo_write_i64", &i64_ty, 1, &wty);
        LLVMBuildCall2(builder, wty, wfn, &ev, 1, "");
    } else if (type_is_unsigned_int(elem_ty)) {
        if (lg_type_bits(elem_ty) < 64) {
            ev = LLVMBuildZExt(builder, ev, i64_ty, "zext");
        }
        LLVMTypeRef wty = nullptr;
        LLVMValueRef wfn = lg_get_rt_helper(mod, ctx, "xo_write_ui64", &i64_ty, 1, &wty);
        LLVMBuildCall2(builder, wty, wfn, &ev, 1, "");
    } else if (elem_ty == TYPE_BOOL) {
        LLVMTypeRef i8_ty = LLVMInt8TypeInContext(ctx);
        ev = LLVMBuildZExt(builder, ev, i8_ty, "zext");
        LLVMTypeRef wty = nullptr;
        LLVMValueRef wfn = lg_get_rt_helper(mod, ctx, "xo_write_bool", &i8_ty, 1, &wty);
        LLVMBuildCall2(builder, wty, wfn, &ev, 1, "");
    } else if (elem_ty == TYPE_F32) {
        LLVMTypeRef f32_ty = LLVMFloatTypeInContext(ctx);
        LLVMTypeRef wty = nullptr;
        LLVMValueRef wfn = lg_get_rt_helper(mod, ctx, "xo_write_f32", &f32_ty, 1, &wty);
        LLVMBuildCall2(builder, wty, wfn, &ev, 1, "");
    } else if (elem_ty == TYPE_F64) {
        LLVMTypeRef f64_ty = LLVMDoubleTypeInContext(ctx);
        LLVMTypeRef wty = nullptr;
        LLVMValueRef wfn = lg_get_rt_helper(mod, ctx, "xo_write_f64", &f64_ty, 1, &wty);
        LLVMBuildCall2(builder, wty, wfn, &ev, 1, "");
    } else if (type_is_str_like(elem_ty)) {
        LLVMTypeRef wparams[2] = {ptr_ty, i64_ty};
        LLVMTypeRef wty = nullptr;
        const char *wname = elem_ty == TYPE_BYTES
                                ? "xo_write_bytes_lit"
                                : (elem_ty == TYPE_LOCATOR ? "xo_write_locator_lit"
                                                           : "xo_write_str_quoted");
        LLVMValueRef wfn = lg_get_rt_helper(mod, ctx, wname, wparams, 2, &wty);
        LLVMValueRef wargs[2] = {
            LLVMBuildExtractValue(builder, ev, 0, "sptr"),
            LLVMBuildExtractValue(builder, ev, 1, "slen"),
        };
        LLVMBuildCall2(builder, wty, wfn, wargs, 2, "");
    } else if (elem_ty == TYPE_DURATION) {
        LLVMTypeRef wty = nullptr;
        LLVMValueRef wfn = lg_get_rt_helper(mod, ctx, "xo_write_duration", &i64_ty, 1, &wty);
        LLVMBuildCall2(builder, wty, wfn, &ev, 1, "");
    }
    LLVMBuildStore(builder, LLVMBuildAdd(builder, ci, LLVMConstInt(i64_ty, 1, 0), "ni"), idx_slot);
    LLVMBuildBr(builder, cond);

    LLVMPositionBuilderAtEnd(builder, done);
    lg_pf_emit_write_str(mod, ctx, builder, "]");
    LLVMBuildRetVoid(builder);
    LLVMDisposeBuilder(builder);
    return pfn;
}

LLVMValueRef lg_pf_tuple_printer_raw(arena_t *arena, LLVMContextRef ctx, LLVMModuleRef mod,
                                     const type_table_t *types, const llvmgen_shape_t *shapes,
                                     uint32_t nshapes, type_id_t tuple_ty,
                                     const char **err_out, bool *oom_out) {
    char pname[48];
    snprintf(pname, sizeof pname, "xo.print.tuple.%" PRIu32, tuple_ty);
    LLVMValueRef existing = LLVMGetNamedFunction(mod, pname);
    if (existing != nullptr) {
        return existing;
    }
    const tuple_sig_t *ts = type_tuple_sig(types, tuple_ty);
    LLVMTypeRef tup_llvm = lg_pf_type_of_with_nshapes(ctx, types, nshapes, tuple_ty);
    if (ts == nullptr || tup_llvm == nullptr) {
        if (err_out != nullptr) {
            *err_out = lg_fmt_error(arena, "missing LLVM type for tuple %" PRIu32, tuple_ty);
        }
        return nullptr;
    }
    LLVMTypeRef pfn_ty = LLVMFunctionType(LLVMVoidTypeInContext(ctx), &tup_llvm, 1, 0);
    LLVMValueRef pfn = LLVMAddFunction(mod, pname, pfn_ty);
    LLVMSetLinkage(pfn, LLVMInternalLinkage);

    LLVMBuilderRef b = LLVMCreateBuilderInContext(ctx);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(ctx, pfn, "entry");
    LLVMPositionBuilderAtEnd(b, entry);
    LLVMValueRef agg = LLVMGetParam(pfn, 0);
    lg_pf_emit_write_str(mod, ctx, b, "(");
    for (uint32_t i = 0; i < ts->nelems; i++) {
        if (i > 0) {
            lg_pf_emit_write_str(mod, ctx, b, ", ");
        }
        LLVMValueRef ev = LLVMBuildExtractValue(b, agg, i, "te");
        pf_write_value(arena, ctx, mod, b, types, shapes, nshapes, ts->elems[i], ev,
                       err_out, oom_out);
    }
    lg_pf_emit_write_str(mod, ctx, b, ")");
    LLVMBuildRetVoid(b);
    LLVMDisposeBuilder(b);
    return pfn;
}

LLVMValueRef lg_pf_map_printer_raw(arena_t *arena, LLVMContextRef ctx, LLVMModuleRef mod,
                                   const type_table_t *types, const llvmgen_shape_t *shapes,
                                   uint32_t nshapes, type_id_t map_ty,
                                   const char **err_out, bool *oom_out) {
    char pname[48];
    snprintf(pname, sizeof pname, "xo.print.map.%" PRIu32, map_ty);
    LLVMValueRef existing = LLVMGetNamedFunction(mod, pname);
    if (existing != nullptr) {
        return existing;
    }
    const map_sig_t *ms = type_map_sig(types, map_ty);
    LLVMTypeRef klt = ms != nullptr ? lg_pf_type_of_with_nshapes(ctx, types, nshapes, ms->key) : nullptr;
    LLVMTypeRef vlt = ms != nullptr ? lg_pf_type_of_with_nshapes(ctx, types, nshapes, ms->val) : nullptr;
    if (ms == nullptr || klt == nullptr || vlt == nullptr) {
        if (err_out != nullptr) {
            *err_out = lg_fmt_error(arena, "missing LLVM key/value type for map %" PRIu32, map_ty);
        }
        return nullptr;
    }
    lg_map_layout_t ml = lg_compute_map_layout_raw(ctx, types, nullptr, nshapes, map_ty);
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(ctx, 0);
    LLVMTypeRef i8_ty = LLVMInt8TypeInContext(ctx);
    LLVMTypeRef i64_ty = LLVMInt64TypeInContext(ctx);
    LLVMTypeRef mhdr_ty = lg_llvm_map_header_type(ctx);
    LLVMTypeRef pfn_ty = LLVMFunctionType(LLVMVoidTypeInContext(ctx), &ptr_ty, 1, 0);
    LLVMValueRef pfn = LLVMAddFunction(mod, pname, pfn_ty);
    LLVMSetLinkage(pfn, LLVMInternalLinkage);

    LLVMBuilderRef b = LLVMCreateBuilderInContext(ctx);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(ctx, pfn, "entry");
    LLVMBasicBlockRef empty_bb = LLVMAppendBasicBlockInContext(ctx, pfn, "empty");
    LLVMBasicBlockRef nonempty_bb = LLVMAppendBasicBlockInContext(ctx, pfn, "nonempty");
    LLVMBasicBlockRef cond = LLVMAppendBasicBlockInContext(ctx, pfn, "cond");
    LLVMBasicBlockRef body = LLVMAppendBasicBlockInContext(ctx, pfn, "body");
    LLVMBasicBlockRef live = LLVMAppendBasicBlockInContext(ctx, pfn, "live");
    LLVMBasicBlockRef sep_bb = LLVMAppendBasicBlockInContext(ctx, pfn, "sep");
    LLVMBasicBlockRef emit_bb = LLVMAppendBasicBlockInContext(ctx, pfn, "emit");
    LLVMBasicBlockRef step = LLVMAppendBasicBlockInContext(ctx, pfn, "step");
    LLVMBasicBlockRef done = LLVMAppendBasicBlockInContext(ctx, pfn, "done");

    LLVMPositionBuilderAtEnd(b, entry);
    LLVMValueRef mp = LLVMGetParam(pfn, 0);
    LLVMValueRef idx_slot = LLVMBuildAlloca(b, i64_ty, "i");
    LLVMValueRef em_slot = LLVMBuildAlloca(b, i64_ty, "em");
    LLVMValueRef len =
        LLVMBuildLoad2(b, i64_ty, LLVMBuildStructGEP2(b, mhdr_ty, mp, 2, "lp"), "len");
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, len, LLVMConstInt(i64_ty, 0, 0), "isz"),
                    empty_bb, nonempty_bb);

    LLVMPositionBuilderAtEnd(b, empty_bb);
    lg_pf_emit_write_str(mod, ctx, b, "map{}");
    LLVMBuildRetVoid(b);

    LLVMPositionBuilderAtEnd(b, nonempty_bb);
    LLVMValueRef entries =
        LLVMBuildLoad2(b, ptr_ty, LLVMBuildStructGEP2(b, mhdr_ty, mp, 0, "ep"), "entries");
    LLVMValueRef used =
        LLVMBuildLoad2(b, i64_ty, LLVMBuildStructGEP2(b, mhdr_ty, mp, 3, "up"), "used");
    lg_pf_emit_write_str(mod, ctx, b, "map{ ");
    LLVMBuildStore(b, LLVMConstInt(i64_ty, 0, 0), idx_slot);
    LLVMBuildStore(b, LLVMConstInt(i64_ty, 0, 0), em_slot);
    LLVMBuildBr(b, cond);

    LLVMPositionBuilderAtEnd(b, cond);
    LLVMValueRef ci = LLVMBuildLoad2(b, i64_ty, idx_slot, "ci");
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntSLT, ci, used, "lt"), body, done);

    LLVMPositionBuilderAtEnd(b, body);
    LLVMValueRef base_off = LLVMBuildMul(b, ci, LLVMConstInt(i64_ty, ml.entry_sz, 0), "boff");
    LLVMValueRef aoff = LLVMBuildAdd(b, base_off, LLVMConstInt(i64_ty, 8, 0), "aoff");
    LLVMValueRef alive =
        LLVMBuildLoad2(b, i8_ty, LLVMBuildGEP2(b, i8_ty, entries, &aoff, 1, "aptr"), "alive");
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntNE, alive, LLVMConstInt(i8_ty, 0, 0), "islive"),
                    live, step);

    LLVMPositionBuilderAtEnd(b, live);
    LLVMValueRef em = LLVMBuildLoad2(b, i64_ty, em_slot, "emv");
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntSGT, em, LLVMConstInt(i64_ty, 0, 0), "gt0"),
                    sep_bb, emit_bb);

    LLVMPositionBuilderAtEnd(b, sep_bb);
    lg_pf_emit_write_str(mod, ctx, b, ", ");
    LLVMBuildBr(b, emit_bb);

    LLVMPositionBuilderAtEnd(b, emit_bb);
    LLVMValueRef koff = LLVMBuildAdd(b, base_off, LLVMConstInt(i64_ty, ml.key_off, 0), "koff");
    LLVMValueRef kv =
        LLVMBuildLoad2(b, klt, LLVMBuildGEP2(b, i8_ty, entries, &koff, 1, "kptr"), "kv");
    pf_write_value(arena, ctx, mod, b, types, shapes, nshapes, ms->key, kv, err_out, oom_out);
    lg_pf_emit_write_str(mod, ctx, b, ": ");
    LLVMValueRef voff = LLVMBuildAdd(b, base_off, LLVMConstInt(i64_ty, ml.val_off, 0), "voff");
    LLVMValueRef vv =
        LLVMBuildLoad2(b, vlt, LLVMBuildGEP2(b, i8_ty, entries, &voff, 1, "vptr"), "vv");
    pf_write_value(arena, ctx, mod, b, types, shapes, nshapes, ms->val, vv, err_out, oom_out);
    LLVMBuildStore(b, LLVMBuildAdd(b, em, LLVMConstInt(i64_ty, 1, 0), "nem"), em_slot);
    LLVMBuildBr(b, step);

    LLVMPositionBuilderAtEnd(b, step);
    LLVMBuildStore(b, LLVMBuildAdd(b, ci, LLVMConstInt(i64_ty, 1, 0), "ni"), idx_slot);
    LLVMBuildBr(b, cond);

    LLVMPositionBuilderAtEnd(b, done);
    lg_pf_emit_write_str(mod, ctx, b, " }");
    LLVMBuildRetVoid(b);
    LLVMDisposeBuilder(b);
    return pfn;
}

