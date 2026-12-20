/*
 * llvmgen/print_fmt.c - Shared LLVM IR printers for stdout and xo_strbuf_t.
 */

#include "llvmgen/internal.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

/* ---- Formatting helpers for stdout (`print`/result) and `xo_strbuf_t` (interpolation) ---- */

static void emit_write_str(LLVMModuleRef mod, LLVMContextRef ctx, LLVMBuilderRef builder,
                           const char *s) {
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(ctx, 0);
    LLVMTypeRef fn_ty = nullptr;
    LLVMValueRef fn = lg_get_rt_helper(mod, ctx, "xo_write_str", &ptr_ty, 1, &fn_ty);
    LLVMValueRef str_val = LLVMBuildGlobalStringPtr(builder, s, "str");
    LLVMValueRef args[1] = {str_val};
    LLVMBuildCall2(builder, fn_ty, fn, args, 1, "");
}

static void emit_sb_str(LLVMModuleRef mod, LLVMContextRef ctx, LLVMBuilderRef builder,
                        LLVMValueRef sb, const char *s) {
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(ctx, 0);
    LLVMTypeRef params[2] = {ptr_ty, ptr_ty};
    LLVMTypeRef fn_ty = nullptr;
    LLVMValueRef fn = lg_get_rt_helper(mod, ctx, "xo_strbuf_str", params, 2, &fn_ty);
    LLVMValueRef str_val = LLVMBuildGlobalStringPtr(builder, s, "str");
    LLVMValueRef args[2] = {sb, str_val};
    LLVMBuildCall2(builder, fn_ty, fn, args, 2, "");
}

static LLVMValueRef emit_shape_printer_raw(arena_t *arena, LLVMContextRef ctx, LLVMModuleRef mod,
                                           const type_table_t *types,
                                           const llvmgen_shape_t *shapes, uint32_t nshapes,
                                           shape_id_t sid, const char **err_out, bool *oom_out);

static LLVMValueRef emit_list_printer_raw(arena_t *arena, LLVMContextRef ctx, LLVMModuleRef mod,
                                          const type_table_t *types,
                                          const llvmgen_shape_t *shapes, uint32_t nshapes,
                                          type_id_t list_ty, const char **err_out, bool *oom_out);

void lg_emit_fmt_value(arena_t *arena, LLVMContextRef ctx, LLVMModuleRef mod,
                           LLVMBuilderRef builder, LLVMValueRef sb,
                           const type_table_t *types, const llvmgen_shape_t *shapes,
                           uint32_t nshapes, type_id_t ty, LLVMValueRef val,
                           bool quote_str, const char **err_out, bool *oom_out);

static LLVMValueRef emit_shape_printer_raw(arena_t *arena, LLVMContextRef ctx, LLVMModuleRef mod,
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
        emit_write_str(mod, ctx, builder, open_str);
        LLVMBuildRetVoid(builder);
        LLVMDisposeBuilder(builder);
        return pfn;
    }
    open_str[shape->name.len] = '{';
    open_str[shape->name.len + 1] = ' ';
    open_str[shape->name.len + 2] = '\0';
    emit_write_str(mod, ctx, builder, open_str);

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
        emit_write_str(mod, ctx, builder, label);

        LLVMValueRef fval = LLVMBuildExtractValue(builder, agg, f, "pfld");
        type_id_t fty = fld->type;
        if (fld->child_shape != UINT32_MAX) {
            LLVMValueRef child_pfn = emit_shape_printer_raw(arena, ctx, mod, types, shapes, nshapes,
                                                            fld->child_shape, err_out, oom_out);
            if (child_pfn == nullptr) {
                LLVMDisposeBuilder(builder);
                return nullptr;
            }
            LLVMValueRef cargs[1] = {fval};
            LLVMBuildCall2(builder, LLVMGlobalGetValueType(child_pfn), child_pfn, cargs, 1, "");
        } else if (type_is_list(types, fty)) {
            LLVMValueRef lpfn = emit_list_printer_raw(arena, ctx, mod, types, shapes, nshapes,
                                                      fty, err_out, oom_out);
            if (lpfn == nullptr) {
                LLVMDisposeBuilder(builder);
                return nullptr;
            }
            LLVMValueRef largs[1] = {fval};
            LLVMBuildCall2(builder, LLVMGlobalGetValueType(lpfn), lpfn, largs, 1, "");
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
        } else if (fty == TYPE_STR) {
            LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(ctx, 0);
            LLVMTypeRef i64_ty = LLVMInt64TypeInContext(ctx);
            LLVMTypeRef wparams[2] = {ptr_ty, i64_ty};
            LLVMTypeRef wty = nullptr;
            LLVMValueRef wfn = lg_get_rt_helper(mod, ctx, "xo_write_str_quoted", wparams, 2, &wty);
            LLVMValueRef wargs[2] = {
                LLVMBuildExtractValue(builder, fval, 0, "sptr"),
                LLVMBuildExtractValue(builder, fval, 1, "slen"),
            };
            LLVMBuildCall2(builder, wty, wfn, wargs, 2, "");
        }
    }

    emit_write_str(mod, ctx, builder, " }");
    LLVMBuildRetVoid(builder);
    LLVMDisposeBuilder(builder);
    return pfn;
}

static LLVMTypeRef llvm_type_of_with_nshapes(LLVMContextRef ctx, const type_table_t *types,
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
    return lg_llvm_type_of_raw(ctx, types, nullptr, id);
}

static LLVMValueRef emit_list_printer_raw(arena_t *arena, LLVMContextRef ctx, LLVMModuleRef mod,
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
    LLVMTypeRef elem_llvm_ty = llvm_type_of_with_nshapes(ctx, types, nshapes, elem_ty);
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
    emit_write_str(mod, ctx, builder, "[");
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
    emit_write_str(mod, ctx, builder, ", ");
    LLVMBuildBr(builder, emit_bb);

    LLVMPositionBuilderAtEnd(builder, emit_bb);
    LLVMValueRef ep = LLVMBuildGEP2(builder, elem_llvm_ty, data, &ci, 1, "ep");
    LLVMValueRef ev = LLVMBuildLoad2(builder, elem_llvm_ty, ep, "ev");
    if (type_is_shape(types, elem_ty)) {
        LLVMValueRef cpfn = emit_shape_printer_raw(arena, ctx, mod, types, shapes, nshapes,
                                                   type_shape_id(types, elem_ty), err_out, oom_out);
        if (cpfn == nullptr) {
            LLVMDisposeBuilder(builder);
            return nullptr;
        }
        LLVMBuildCall2(builder, LLVMGlobalGetValueType(cpfn), cpfn, &ev, 1, "");
    } else if (type_is_list(types, elem_ty)) {
        LLVMValueRef clfn = emit_list_printer_raw(arena, ctx, mod, types, shapes, nshapes,
                                                  elem_ty, err_out, oom_out);
        if (clfn == nullptr) {
            LLVMDisposeBuilder(builder);
            return nullptr;
        }
        LLVMBuildCall2(builder, LLVMGlobalGetValueType(clfn), clfn, &ev, 1, "");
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
    } else if (elem_ty == TYPE_STR) {
        LLVMTypeRef wparams[2] = {ptr_ty, i64_ty};
        LLVMTypeRef wty = nullptr;
        LLVMValueRef wfn = lg_get_rt_helper(mod, ctx, "xo_write_str_quoted", wparams, 2, &wty);
        LLVMValueRef wargs[2] = {
            LLVMBuildExtractValue(builder, ev, 0, "sptr"),
            LLVMBuildExtractValue(builder, ev, 1, "slen"),
        };
        LLVMBuildCall2(builder, wty, wfn, wargs, 2, "");
    }
    LLVMBuildStore(builder, LLVMBuildAdd(builder, ci, LLVMConstInt(i64_ty, 1, 0), "ni"), idx_slot);
    LLVMBuildBr(builder, cond);

    LLVMPositionBuilderAtEnd(builder, done);
    emit_write_str(mod, ctx, builder, "]");
    LLVMBuildRetVoid(builder);
    LLVMDisposeBuilder(builder);
    return pfn;
}

static LLVMValueRef emit_shape_fmt_raw(arena_t *arena, LLVMContextRef ctx, LLVMModuleRef mod,
                                       const type_table_t *types,
                                       const llvmgen_shape_t *shapes, uint32_t nshapes,
                                       shape_id_t sid, const char **err_out, bool *oom_out) {
    char fname[48];
    snprintf(fname, sizeof fname, "xo.fmt.shape.%" PRIu32, sid);
    LLVMValueRef existing = LLVMGetNamedFunction(mod, fname);
    if (existing != nullptr) {
        return existing;
    }
    const llvmgen_shape_t *shape = &shapes[sid];
    char sname[32];
    snprintf(sname, sizeof sname, "xo.shape.%" PRIu32, sid);
    LLVMTypeRef st_ty = LLVMGetTypeByName2(ctx, sname);
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(ctx, 0);
    LLVMTypeRef params[2] = {ptr_ty, st_ty};
    LLVMTypeRef ffn_ty = LLVMFunctionType(LLVMVoidTypeInContext(ctx), params, 2, 0);
    LLVMValueRef ffn = LLVMAddFunction(mod, fname, ffn_ty);
    LLVMSetLinkage(ffn, LLVMInternalLinkage);

    LLVMBuilderRef builder = LLVMCreateBuilderInContext(ctx);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(ctx, ffn, "entry");
    LLVMPositionBuilderAtEnd(builder, entry);
    LLVMValueRef sb = LLVMGetParam(ffn, 0);
    LLVMValueRef agg = LLVMGetParam(ffn, 1);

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
        emit_sb_str(mod, ctx, builder, sb, open_str);
        LLVMBuildRetVoid(builder);
        LLVMDisposeBuilder(builder);
        return ffn;
    }
    open_str[shape->name.len] = '{';
    open_str[shape->name.len + 1] = ' ';
    open_str[shape->name.len + 2] = '\0';
    emit_sb_str(mod, ctx, builder, sb, open_str);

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
        emit_sb_str(mod, ctx, builder, sb, label);
        LLVMValueRef fval = LLVMBuildExtractValue(builder, agg, f, "ffld");
        lg_emit_fmt_value(arena, ctx, mod, builder, sb, types, shapes, nshapes, fld->type, fval,
                       true, err_out, oom_out);
    }
    emit_sb_str(mod, ctx, builder, sb, " }");
    LLVMBuildRetVoid(builder);
    LLVMDisposeBuilder(builder);
    return ffn;
}

static LLVMValueRef emit_list_fmt_raw(arena_t *arena, LLVMContextRef ctx, LLVMModuleRef mod,
                                      const type_table_t *types,
                                      const llvmgen_shape_t *shapes, uint32_t nshapes,
                                      type_id_t list_ty, const char **err_out, bool *oom_out) {
    char fname[48];
    snprintf(fname, sizeof fname, "xo.fmt.list.%" PRIu32, list_ty);
    LLVMValueRef existing = LLVMGetNamedFunction(mod, fname);
    if (existing != nullptr) {
        return existing;
    }
    type_id_t elem_ty = type_list_elem(types, list_ty);
    LLVMTypeRef elem_llvm_ty = llvm_type_of_with_nshapes(ctx, types, nshapes, elem_ty);
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(ctx, 0);
    LLVMTypeRef i64_ty = LLVMInt64TypeInContext(ctx);
    LLVMTypeRef hdr_ty = lg_llvm_list_header_type(ctx);
    LLVMTypeRef params[2] = {ptr_ty, ptr_ty};
    LLVMTypeRef ffn_ty = LLVMFunctionType(LLVMVoidTypeInContext(ctx), params, 2, 0);
    LLVMValueRef ffn = LLVMAddFunction(mod, fname, ffn_ty);
    LLVMSetLinkage(ffn, LLVMInternalLinkage);

    LLVMBuilderRef builder = LLVMCreateBuilderInContext(ctx);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(ctx, ffn, "entry");
    LLVMBasicBlockRef cond = LLVMAppendBasicBlockInContext(ctx, ffn, "cond");
    LLVMBasicBlockRef body = LLVMAppendBasicBlockInContext(ctx, ffn, "body");
    LLVMBasicBlockRef sep_bb = LLVMAppendBasicBlockInContext(ctx, ffn, "sep");
    LLVMBasicBlockRef emit_bb = LLVMAppendBasicBlockInContext(ctx, ffn, "emit");
    LLVMBasicBlockRef done = LLVMAppendBasicBlockInContext(ctx, ffn, "done");

    LLVMPositionBuilderAtEnd(builder, entry);
    LLVMValueRef sb = LLVMGetParam(ffn, 0);
    LLVMValueRef lp = LLVMGetParam(ffn, 1);
    LLVMValueRef data = LLVMBuildLoad2(builder, ptr_ty,
                                       LLVMBuildStructGEP2(builder, hdr_ty, lp, 0, "dp"), "data");
    LLVMValueRef len = LLVMBuildLoad2(builder, i64_ty,
                                      LLVMBuildStructGEP2(builder, hdr_ty, lp, 1, "lp"), "len");
    emit_sb_str(mod, ctx, builder, sb, "[");
    LLVMValueRef idx_slot = LLVMBuildAlloca(builder, i64_ty, "i");
    LLVMBuildStore(builder, LLVMConstInt(i64_ty, 0, 0), idx_slot);
    LLVMBuildBr(builder, cond);

    LLVMPositionBuilderAtEnd(builder, cond);
    LLVMValueRef ci = LLVMBuildLoad2(builder, i64_ty, idx_slot, "ci");
    LLVMBuildCondBr(builder, LLVMBuildICmp(builder, LLVMIntSLT, ci, len, "lt"), body, done);

    LLVMPositionBuilderAtEnd(builder, body);
    LLVMBuildCondBr(builder, LLVMBuildICmp(builder, LLVMIntSGT, ci, LLVMConstInt(i64_ty, 0, 0), "gt0"),
                    sep_bb, emit_bb);

    LLVMPositionBuilderAtEnd(builder, sep_bb);
    emit_sb_str(mod, ctx, builder, sb, ", ");
    LLVMBuildBr(builder, emit_bb);

    LLVMPositionBuilderAtEnd(builder, emit_bb);
    LLVMValueRef ev = LLVMBuildLoad2(builder, elem_llvm_ty,
                                     LLVMBuildGEP2(builder, elem_llvm_ty, data, &ci, 1, "ep"), "ev");
    lg_emit_fmt_value(arena, ctx, mod, builder, sb, types, shapes, nshapes, elem_ty, ev,
                   true, err_out, oom_out);
    LLVMBuildStore(builder, LLVMBuildAdd(builder, ci, LLVMConstInt(i64_ty, 1, 0), "ni"), idx_slot);
    LLVMBuildBr(builder, cond);

    LLVMPositionBuilderAtEnd(builder, done);
    emit_sb_str(mod, ctx, builder, sb, "]");
    LLVMBuildRetVoid(builder);
    LLVMDisposeBuilder(builder);
    return ffn;
}

void lg_emit_fmt_value(arena_t *arena, LLVMContextRef ctx, LLVMModuleRef mod,
                           LLVMBuilderRef builder, LLVMValueRef sb,
                           const type_table_t *types, const llvmgen_shape_t *shapes,
                           uint32_t nshapes, type_id_t ty, LLVMValueRef val,
                           bool quote_str, const char **err_out, bool *oom_out) {
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(ctx, 0);
    LLVMTypeRef i64_ty = LLVMInt64TypeInContext(ctx);
    if (type_is_signed_int(ty)) {
        if (lg_type_bits(ty) < 64) {
            val = LLVMBuildSExt(builder, val, i64_ty, "sext");
        }
        LLVMTypeRef params[2] = {ptr_ty, i64_ty};
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef fn = lg_get_rt_helper(mod, ctx, "xo_strbuf_i64", params, 2, &fn_ty);
        LLVMValueRef args[2] = {sb, val};
        LLVMBuildCall2(builder, fn_ty, fn, args, 2, "");
    } else if (type_is_unsigned_int(ty)) {
        if (lg_type_bits(ty) < 64) {
            val = LLVMBuildZExt(builder, val, i64_ty, "zext");
        }
        LLVMTypeRef params[2] = {ptr_ty, i64_ty};
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef fn = lg_get_rt_helper(mod, ctx, "xo_strbuf_ui64", params, 2, &fn_ty);
        LLVMValueRef args[2] = {sb, val};
        LLVMBuildCall2(builder, fn_ty, fn, args, 2, "");
    } else if (ty == TYPE_BOOL) {
        LLVMTypeRef i8_ty = LLVMInt8TypeInContext(ctx);
        val = LLVMBuildZExt(builder, val, i8_ty, "zext");
        LLVMTypeRef params[2] = {ptr_ty, i8_ty};
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef fn = lg_get_rt_helper(mod, ctx, "xo_strbuf_bool", params, 2, &fn_ty);
        LLVMValueRef args[2] = {sb, val};
        LLVMBuildCall2(builder, fn_ty, fn, args, 2, "");
    } else if (ty == TYPE_F32) {
        LLVMTypeRef f32_ty = LLVMFloatTypeInContext(ctx);
        LLVMTypeRef params[2] = {ptr_ty, f32_ty};
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef fn = lg_get_rt_helper(mod, ctx, "xo_strbuf_f32", params, 2, &fn_ty);
        LLVMValueRef args[2] = {sb, val};
        LLVMBuildCall2(builder, fn_ty, fn, args, 2, "");
    } else if (ty == TYPE_F64) {
        LLVMTypeRef f64_ty = LLVMDoubleTypeInContext(ctx);
        LLVMTypeRef params[2] = {ptr_ty, f64_ty};
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef fn = lg_get_rt_helper(mod, ctx, "xo_strbuf_f64", params, 2, &fn_ty);
        LLVMValueRef args[2] = {sb, val};
        LLVMBuildCall2(builder, fn_ty, fn, args, 2, "");
    } else if (ty == TYPE_STR) {
        LLVMTypeRef params[3] = {ptr_ty, ptr_ty, i64_ty};
        LLVMTypeRef fn_ty = nullptr;
        const char *hname = quote_str ? "xo_strbuf_str_quoted" : "xo_strbuf_bytes";
        LLVMValueRef fn = lg_get_rt_helper(mod, ctx, hname, params, 3, &fn_ty);
        LLVMValueRef args[3] = {
            sb,
            LLVMBuildExtractValue(builder, val, 0, "sptr"),
            LLVMBuildExtractValue(builder, val, 1, "slen"),
        };
        LLVMBuildCall2(builder, fn_ty, fn, args, 3, "");
    } else if (type_is_shape(types, ty)) {
        LLVMValueRef ffn = emit_shape_fmt_raw(arena, ctx, mod, types, shapes, nshapes,
                                              type_shape_id(types, ty), err_out, oom_out);
        if (ffn != nullptr) {
            LLVMValueRef args[2] = {sb, val};
            LLVMBuildCall2(builder, LLVMGlobalGetValueType(ffn), ffn, args, 2, "");
        }
    } else if (type_is_list(types, ty)) {
        LLVMValueRef ffn = emit_list_fmt_raw(arena, ctx, mod, types, shapes, nshapes,
                                             ty, err_out, oom_out);
        if (ffn != nullptr) {
            LLVMValueRef args[2] = {sb, val};
            LLVMBuildCall2(builder, LLVMGlobalGetValueType(ffn), ffn, args, 2, "");
        }
    }
}

void lg_emit_print_value(arena_t *arena, LLVMContextRef ctx, LLVMModuleRef mod,
                             LLVMBuilderRef builder, const type_table_t *types,
                             const llvmgen_shape_t *shapes, uint32_t nshapes,
                             type_id_t ty, LLVMValueRef val,
                             const char **err_out, bool *oom_out) {
    if (type_is_signed_int(ty)) {
        LLVMTypeRef i64_ty = LLVMInt64TypeInContext(ctx);
        if (lg_type_bits(ty) < 64) {
            val = LLVMBuildSExt(builder, val, i64_ty, "sext");
        }
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef fn = lg_get_rt_helper(mod, ctx, "xo_print_i64", &i64_ty, 1, &fn_ty);
        LLVMBuildCall2(builder, fn_ty, fn, &val, 1, "");
    } else if (type_is_unsigned_int(ty)) {
        LLVMTypeRef i64_ty = LLVMInt64TypeInContext(ctx);
        if (lg_type_bits(ty) < 64) {
            val = LLVMBuildZExt(builder, val, i64_ty, "zext");
        }
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef fn = lg_get_rt_helper(mod, ctx, "xo_print_ui64", &i64_ty, 1, &fn_ty);
        LLVMBuildCall2(builder, fn_ty, fn, &val, 1, "");
    } else if (ty == TYPE_BOOL) {
        LLVMTypeRef i8_ty = LLVMInt8TypeInContext(ctx);
        val = LLVMBuildZExt(builder, val, i8_ty, "zext");
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef fn = lg_get_rt_helper(mod, ctx, "xo_print_bool", &i8_ty, 1, &fn_ty);
        LLVMBuildCall2(builder, fn_ty, fn, &val, 1, "");
    } else if (ty == TYPE_F32) {
        LLVMTypeRef f32_ty = LLVMFloatTypeInContext(ctx);
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef fn = lg_get_rt_helper(mod, ctx, "xo_print_f32", &f32_ty, 1, &fn_ty);
        LLVMBuildCall2(builder, fn_ty, fn, &val, 1, "");
    } else if (ty == TYPE_F64) {
        LLVMTypeRef f64_ty = LLVMDoubleTypeInContext(ctx);
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef fn = lg_get_rt_helper(mod, ctx, "xo_print_f64", &f64_ty, 1, &fn_ty);
        LLVMBuildCall2(builder, fn_ty, fn, &val, 1, "");
    } else if (ty == TYPE_STR) {
        LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(ctx, 0);
        LLVMTypeRef i64_ty = LLVMInt64TypeInContext(ctx);
        LLVMTypeRef params[2] = {ptr_ty, i64_ty};
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef fn = lg_get_rt_helper(mod, ctx, "xo_print_bytes", params, 2, &fn_ty);
        LLVMValueRef args[2] = {
            LLVMBuildExtractValue(builder, val, 0, "sptr"),
            LLVMBuildExtractValue(builder, val, 1, "slen"),
        };
        LLVMBuildCall2(builder, fn_ty, fn, args, 2, "");
    } else if (type_is_list(types, ty)) {
        LLVMValueRef lpfn = emit_list_printer_raw(arena, ctx, mod, types, shapes, nshapes,
                                                  ty, err_out, oom_out);
        if (lpfn == nullptr) {
            return;
        }
        LLVMBuildCall2(builder, LLVMGlobalGetValueType(lpfn), lpfn, &val, 1, "");
        LLVMTypeRef nl_ty = nullptr;
        LLVMValueRef nl_fn = lg_get_rt_helper(mod, ctx, "xo_write_nl", nullptr, 0, &nl_ty);
        LLVMBuildCall2(builder, nl_ty, nl_fn, nullptr, 0, "");
    } else if (shapes != nullptr) {
        for (uint32_t sid = 0; sid < nshapes; sid++) {
            char sname[32];
            snprintf(sname, sizeof sname, "xo.shape.%" PRIu32, sid);
            if (LLVMTypeOf(val) == LLVMGetTypeByName2(ctx, sname)) {
                LLVMValueRef pfn = emit_shape_printer_raw(arena, ctx, mod, types, shapes, nshapes,
                                                          sid, err_out, oom_out);
                if (pfn == nullptr) {
                    return;
                }
                LLVMBuildCall2(builder, LLVMGlobalGetValueType(pfn), pfn, &val, 1, "");
                LLVMTypeRef nl_ty = nullptr;
                LLVMValueRef nl_fn = lg_get_rt_helper(mod, ctx, "xo_write_nl", nullptr, 0, &nl_ty);
                LLVMBuildCall2(builder, nl_ty, nl_fn, nullptr, 0, "");
                return;
            }
        }
    }
}

