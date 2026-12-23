/*
 * llvmgen/print/fmt.c - Value stdout printing and `xo_strbuf_t`
 * interpolation formatting dispatch.
 */

#include "llvmgen/print/internal.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* ---- Formatting helpers for stdout (`print`/result) and `xo_strbuf_t` (interpolation) ---- */

void lg_pf_emit_write_str(LLVMModuleRef mod, LLVMContextRef ctx, LLVMBuilderRef builder,
                           const char *s) {
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(ctx, 0);
    LLVMTypeRef fn_ty = nullptr;
    LLVMValueRef fn = lg_get_rt_helper(mod, ctx, "xo_write_str", &ptr_ty, 1, &fn_ty);
    LLVMValueRef str_val = LLVMBuildGlobalStringPtr(builder, s, "str");
    LLVMValueRef args[1] = {str_val};
    LLVMBuildCall2(builder, fn_ty, fn, args, 1, "");
}

void lg_pf_emit_sb_str(LLVMModuleRef mod, LLVMContextRef ctx, LLVMBuilderRef builder,
                        LLVMValueRef sb, const char *s) {
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(ctx, 0);
    LLVMTypeRef params[2] = {ptr_ty, ptr_ty};
    LLVMTypeRef fn_ty = nullptr;
    LLVMValueRef fn = lg_get_rt_helper(mod, ctx, "xo_strbuf_str", params, 2, &fn_ty);
    LLVMValueRef str_val = LLVMBuildGlobalStringPtr(builder, s, "str");
    LLVMValueRef args[2] = {sb, str_val};
    LLVMBuildCall2(builder, fn_ty, fn, args, 2, "");
}


LLVMValueRef lg_pf_shape_fmt_raw(arena_t *arena, LLVMContextRef ctx, LLVMModuleRef mod,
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
        lg_pf_emit_sb_str(mod, ctx, builder, sb, open_str);
        LLVMBuildRetVoid(builder);
        LLVMDisposeBuilder(builder);
        return ffn;
    }
    open_str[shape->name.len] = '{';
    open_str[shape->name.len + 1] = ' ';
    open_str[shape->name.len + 2] = '\0';
    lg_pf_emit_sb_str(mod, ctx, builder, sb, open_str);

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
        lg_pf_emit_sb_str(mod, ctx, builder, sb, label);
        LLVMValueRef fval = LLVMBuildExtractValue(builder, agg, f, "ffld");
        lg_emit_fmt_value(arena, ctx, mod, builder, sb, types, shapes, nshapes, fld->type, fval,
                       true, err_out, oom_out);
    }
    lg_pf_emit_sb_str(mod, ctx, builder, sb, " }");
    LLVMBuildRetVoid(builder);
    LLVMDisposeBuilder(builder);
    return ffn;
}

LLVMValueRef lg_pf_list_fmt_raw(arena_t *arena, LLVMContextRef ctx, LLVMModuleRef mod,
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
    LLVMTypeRef elem_llvm_ty = lg_pf_type_of_with_nshapes(ctx, types, nshapes, elem_ty);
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
    lg_pf_emit_sb_str(mod, ctx, builder, sb, "[");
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
    lg_pf_emit_sb_str(mod, ctx, builder, sb, ", ");
    LLVMBuildBr(builder, emit_bb);

    LLVMPositionBuilderAtEnd(builder, emit_bb);
    LLVMValueRef ev = LLVMBuildLoad2(builder, elem_llvm_ty,
                                     LLVMBuildGEP2(builder, elem_llvm_ty, data, &ci, 1, "ep"), "ev");
    lg_emit_fmt_value(arena, ctx, mod, builder, sb, types, shapes, nshapes, elem_ty, ev,
                   true, err_out, oom_out);
    LLVMBuildStore(builder, LLVMBuildAdd(builder, ci, LLVMConstInt(i64_ty, 1, 0), "ni"), idx_slot);
    LLVMBuildBr(builder, cond);

    LLVMPositionBuilderAtEnd(builder, done);
    lg_pf_emit_sb_str(mod, ctx, builder, sb, "]");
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
    } else if (type_is_str_like(ty)) {
        LLVMTypeRef params[3] = {ptr_ty, ptr_ty, i64_ty};
        LLVMTypeRef fn_ty = nullptr;
        const char *hname = ty == TYPE_BYTES
                                ? "xo_strbuf_bytes_lit"
                                : (ty == TYPE_LOCATOR
                                       ? "xo_strbuf_locator_lit"
                                       : (quote_str ? "xo_strbuf_str_quoted" : "xo_strbuf_bytes"));
        LLVMValueRef fn = lg_get_rt_helper(mod, ctx, hname, params, 3, &fn_ty);
        LLVMValueRef args[3] = {
            sb,
            LLVMBuildExtractValue(builder, val, 0, "sptr"),
            LLVMBuildExtractValue(builder, val, 1, "slen"),
        };
        LLVMBuildCall2(builder, fn_ty, fn, args, 3, "");
    } else if (ty == TYPE_DURATION) {
        LLVMTypeRef params[2] = {ptr_ty, i64_ty};
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef fn = lg_get_rt_helper(mod, ctx, "xo_strbuf_duration", params, 2, &fn_ty);
        LLVMValueRef args[2] = {sb, val};
        LLVMBuildCall2(builder, fn_ty, fn, args, 2, "");
    } else if (type_is_shape(types, ty)) {
        LLVMValueRef ffn = lg_pf_shape_fmt_raw(arena, ctx, mod, types, shapes, nshapes,
                                              type_shape_id(types, ty), err_out, oom_out);
        if (ffn != nullptr) {
            LLVMValueRef args[2] = {sb, val};
            LLVMBuildCall2(builder, LLVMGlobalGetValueType(ffn), ffn, args, 2, "");
        }
    } else if (type_is_sum(types, ty)) {
        LLVMValueRef ffn = lg_pf_sum_fmt_raw(arena, ctx, mod, types, shapes, nshapes,
                                             ty, err_out, oom_out);
        if (ffn != nullptr) {
            LLVMValueRef args[2] = {sb, val};
            LLVMBuildCall2(builder, LLVMGlobalGetValueType(ffn), ffn, args, 2, "");
        }
    } else if (type_is_list(types, ty)) {
        LLVMValueRef ffn = lg_pf_list_fmt_raw(arena, ctx, mod, types, shapes, nshapes,
                                             ty, err_out, oom_out);
        if (ffn != nullptr) {
            LLVMValueRef args[2] = {sb, val};
            LLVMBuildCall2(builder, LLVMGlobalGetValueType(ffn), ffn, args, 2, "");
        }
    } else if (type_is_map(types, ty)) {
        LLVMValueRef ffn = lg_pf_map_fmt_raw(arena, ctx, mod, types, shapes, nshapes,
                                             ty, err_out, oom_out);
        if (ffn != nullptr) {
            LLVMValueRef args[2] = {sb, val};
            LLVMBuildCall2(builder, LLVMGlobalGetValueType(ffn), ffn, args, 2, "");
        }
    } else if (type_is_tuple(types, ty)) {
        LLVMValueRef ffn = lg_pf_tuple_fmt_raw(arena, ctx, mod, types, shapes, nshapes,
                                               ty, err_out, oom_out);
        if (ffn != nullptr) {
            LLVMValueRef args[2] = {sb, val};
            LLVMBuildCall2(builder, LLVMGlobalGetValueType(ffn), ffn, args, 2, "");
        }
    }
}

LLVMValueRef lg_pf_tuple_fmt_raw(arena_t *arena, LLVMContextRef ctx, LLVMModuleRef mod,
                                 const type_table_t *types, const llvmgen_shape_t *shapes,
                                 uint32_t nshapes, type_id_t tuple_ty,
                                 const char **err_out, bool *oom_out) {
    char fname[48];
    snprintf(fname, sizeof fname, "xo.fmt.tuple.%" PRIu32, tuple_ty);
    LLVMValueRef existing = LLVMGetNamedFunction(mod, fname);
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
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(ctx, 0);
    LLVMTypeRef params[2] = {ptr_ty, tup_llvm};
    LLVMTypeRef ffn_ty = LLVMFunctionType(LLVMVoidTypeInContext(ctx), params, 2, 0);
    LLVMValueRef ffn = LLVMAddFunction(mod, fname, ffn_ty);
    LLVMSetLinkage(ffn, LLVMInternalLinkage);

    LLVMBuilderRef b = LLVMCreateBuilderInContext(ctx);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(ctx, ffn, "entry");
    LLVMPositionBuilderAtEnd(b, entry);
    LLVMValueRef sb = LLVMGetParam(ffn, 0);
    LLVMValueRef agg = LLVMGetParam(ffn, 1);
    lg_pf_emit_sb_str(mod, ctx, b, sb, "(");
    for (uint32_t i = 0; i < ts->nelems; i++) {
        if (i > 0) {
            lg_pf_emit_sb_str(mod, ctx, b, sb, ", ");
        }
        LLVMValueRef ev = LLVMBuildExtractValue(b, agg, i, "te");
        lg_emit_fmt_value(arena, ctx, mod, b, sb, types, shapes, nshapes, ts->elems[i], ev,
                          true, err_out, oom_out);
    }
    lg_pf_emit_sb_str(mod, ctx, b, sb, ")");
    LLVMBuildRetVoid(b);
    LLVMDisposeBuilder(b);
    return ffn;
}

LLVMValueRef lg_pf_map_fmt_raw(arena_t *arena, LLVMContextRef ctx, LLVMModuleRef mod,
                               const type_table_t *types, const llvmgen_shape_t *shapes,
                               uint32_t nshapes, type_id_t map_ty,
                               const char **err_out, bool *oom_out) {
    char fname[48];
    snprintf(fname, sizeof fname, "xo.fmt.map.%" PRIu32, map_ty);
    LLVMValueRef existing = LLVMGetNamedFunction(mod, fname);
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
    LLVMTypeRef params[2] = {ptr_ty, ptr_ty};
    LLVMTypeRef ffn_ty = LLVMFunctionType(LLVMVoidTypeInContext(ctx), params, 2, 0);
    LLVMValueRef ffn = LLVMAddFunction(mod, fname, ffn_ty);
    LLVMSetLinkage(ffn, LLVMInternalLinkage);

    LLVMBuilderRef b = LLVMCreateBuilderInContext(ctx);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(ctx, ffn, "entry");
    LLVMBasicBlockRef empty_bb = LLVMAppendBasicBlockInContext(ctx, ffn, "empty");
    LLVMBasicBlockRef nonempty_bb = LLVMAppendBasicBlockInContext(ctx, ffn, "nonempty");
    LLVMBasicBlockRef cond = LLVMAppendBasicBlockInContext(ctx, ffn, "cond");
    LLVMBasicBlockRef body = LLVMAppendBasicBlockInContext(ctx, ffn, "body");
    LLVMBasicBlockRef live = LLVMAppendBasicBlockInContext(ctx, ffn, "live");
    LLVMBasicBlockRef sep_bb = LLVMAppendBasicBlockInContext(ctx, ffn, "sep");
    LLVMBasicBlockRef emit_bb = LLVMAppendBasicBlockInContext(ctx, ffn, "emit");
    LLVMBasicBlockRef step = LLVMAppendBasicBlockInContext(ctx, ffn, "step");
    LLVMBasicBlockRef done = LLVMAppendBasicBlockInContext(ctx, ffn, "done");

    LLVMPositionBuilderAtEnd(b, entry);
    LLVMValueRef sb = LLVMGetParam(ffn, 0);
    LLVMValueRef mp = LLVMGetParam(ffn, 1);
    LLVMValueRef idx_slot = LLVMBuildAlloca(b, i64_ty, "i");
    LLVMValueRef em_slot = LLVMBuildAlloca(b, i64_ty, "em");
    LLVMValueRef len =
        LLVMBuildLoad2(b, i64_ty, LLVMBuildStructGEP2(b, mhdr_ty, mp, 2, "lp"), "len");
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, len, LLVMConstInt(i64_ty, 0, 0), "isz"),
                    empty_bb, nonempty_bb);

    LLVMPositionBuilderAtEnd(b, empty_bb);
    lg_pf_emit_sb_str(mod, ctx, b, sb, "map{}");
    LLVMBuildRetVoid(b);

    LLVMPositionBuilderAtEnd(b, nonempty_bb);
    LLVMValueRef entries =
        LLVMBuildLoad2(b, ptr_ty, LLVMBuildStructGEP2(b, mhdr_ty, mp, 0, "ep"), "entries");
    LLVMValueRef used =
        LLVMBuildLoad2(b, i64_ty, LLVMBuildStructGEP2(b, mhdr_ty, mp, 3, "up"), "used");
    lg_pf_emit_sb_str(mod, ctx, b, sb, "map{ ");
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
    lg_pf_emit_sb_str(mod, ctx, b, sb, ", ");
    LLVMBuildBr(b, emit_bb);

    LLVMPositionBuilderAtEnd(b, emit_bb);
    LLVMValueRef koff = LLVMBuildAdd(b, base_off, LLVMConstInt(i64_ty, ml.key_off, 0), "koff");
    LLVMValueRef kv =
        LLVMBuildLoad2(b, klt, LLVMBuildGEP2(b, i8_ty, entries, &koff, 1, "kptr"), "kv");
    lg_emit_fmt_value(arena, ctx, mod, b, sb, types, shapes, nshapes, ms->key, kv, true, err_out,
                      oom_out);
    lg_pf_emit_sb_str(mod, ctx, b, sb, ": ");
    LLVMValueRef voff = LLVMBuildAdd(b, base_off, LLVMConstInt(i64_ty, ml.val_off, 0), "voff");
    LLVMValueRef vv =
        LLVMBuildLoad2(b, vlt, LLVMBuildGEP2(b, i8_ty, entries, &voff, 1, "vptr"), "vv");
    lg_emit_fmt_value(arena, ctx, mod, b, sb, types, shapes, nshapes, ms->val, vv, true, err_out,
                      oom_out);
    LLVMBuildStore(b, LLVMBuildAdd(b, em, LLVMConstInt(i64_ty, 1, 0), "nem"), em_slot);
    LLVMBuildBr(b, step);

    LLVMPositionBuilderAtEnd(b, step);
    LLVMBuildStore(b, LLVMBuildAdd(b, ci, LLVMConstInt(i64_ty, 1, 0), "ni"), idx_slot);
    LLVMBuildBr(b, cond);

    LLVMPositionBuilderAtEnd(b, done);
    lg_pf_emit_sb_str(mod, ctx, b, sb, " }");
    LLVMBuildRetVoid(b);
    LLVMDisposeBuilder(b);
    return ffn;
}

LLVMValueRef lg_pf_sum_fmt_raw(arena_t *arena, LLVMContextRef ctx, LLVMModuleRef mod,
                               const type_table_t *types, const llvmgen_shape_t *shapes,
                               uint32_t nshapes, type_id_t sum_ty,
                               const char **err_out, bool *oom_out) {
    char fname[48];
    snprintf(fname, sizeof fname, "xo.fmt.sum.%" PRIu32, sum_ty);
    LLVMValueRef existing = LLVMGetNamedFunction(mod, fname);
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
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(ctx, 0);
    LLVMTypeRef params[2] = {ptr_ty, sum_llvm};
    LLVMTypeRef ffn_ty = LLVMFunctionType(LLVMVoidTypeInContext(ctx), params, 2, 0);
    LLVMValueRef ffn = LLVMAddFunction(mod, fname, ffn_ty);
    LLVMSetLinkage(ffn, LLVMInternalLinkage);

    LLVMBuilderRef b = LLVMCreateBuilderInContext(ctx);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(ctx, ffn, "entry");
    LLVMBasicBlockRef done = LLVMAppendBasicBlockInContext(ctx, ffn, "done");
    LLVMPositionBuilderAtEnd(b, entry);
    LLVMValueRef sb = LLVMGetParam(ffn, 0);
    LLVMValueRef val = LLVMGetParam(ffn, 1);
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
        LLVMBasicBlockRef vbb = LLVMAppendBasicBlockInContext(ctx, ffn, "vf");
        LLVMAddCase(sw, LLVMConstInt(i8_ty, v, 0), vbb);
        LLVMPositionBuilderAtEnd(b, vbb);
        if (is_opt) {
            if (v == 1) {
                lg_pf_emit_sb_str(mod, ctx, b, sb, "none");
            } else {
                lg_pf_emit_sb_str(mod, ctx, b, sb, "some(");
                LLVMTypeRef vllvm = lg_pf_type_of_with_nshapes(ctx, types, nshapes, vty);
                LLVMValueRef pv = LLVMBuildLoad2(b, vllvm, pay_ptr, "pv");
                lg_emit_fmt_value(arena, ctx, mod, b, sb, types, shapes, nshapes, vty, pv,
                                  true, err_out, oom_out);
                lg_pf_emit_sb_str(mod, ctx, b, sb, ")");
            }
            LLVMBuildBr(b, done);
            continue;
        }
        if (is_res) {
            lg_pf_emit_sb_str(mod, ctx, b, sb, v == 0 ? "ok(" : "err(");
        }
        if (vty == TYPE_UNIT) {
            lg_pf_emit_sb_str(mod, ctx, b, sb, "unit");
        } else {
            LLVMTypeRef vllvm = lg_pf_type_of_with_nshapes(ctx, types, nshapes, vty);
            LLVMValueRef pv = LLVMBuildLoad2(b, vllvm, pay_ptr, "pv");
            lg_emit_fmt_value(arena, ctx, mod, b, sb, types, shapes, nshapes, vty, pv,
                              true, err_out, oom_out);
        }
        if (is_res) {
            lg_pf_emit_sb_str(mod, ctx, b, sb, ")");
        }
        LLVMBuildBr(b, done);
    }
    LLVMPositionBuilderAtEnd(b, done);
    LLVMBuildRetVoid(b);
    LLVMDisposeBuilder(b);
    return ffn;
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
    } else if (type_is_str_like(ty)) {
        LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(ctx, 0);
        LLVMTypeRef i64_ty = LLVMInt64TypeInContext(ctx);
        LLVMTypeRef params[2] = {ptr_ty, i64_ty};
        LLVMTypeRef fn_ty = nullptr;
        const char *pname = ty == TYPE_BYTES
                                ? "xo_print_bytes_lit"
                                : (ty == TYPE_LOCATOR ? "xo_print_locator_lit" : "xo_print_bytes");
        LLVMValueRef fn = lg_get_rt_helper(mod, ctx, pname, params, 2, &fn_ty);
        LLVMValueRef args[2] = {
            LLVMBuildExtractValue(builder, val, 0, "sptr"),
            LLVMBuildExtractValue(builder, val, 1, "slen"),
        };
        LLVMBuildCall2(builder, fn_ty, fn, args, 2, "");
    } else if (ty == TYPE_DURATION) {
        LLVMTypeRef i64_ty = LLVMInt64TypeInContext(ctx);
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef fn = lg_get_rt_helper(mod, ctx, "xo_print_duration", &i64_ty, 1, &fn_ty);
        LLVMBuildCall2(builder, fn_ty, fn, &val, 1, "");
    } else if (type_is_sum(types, ty)) {
        LLVMValueRef spfn = lg_pf_sum_printer_raw(arena, ctx, mod, types, shapes, nshapes,
                                                  ty, err_out, oom_out);
        if (spfn == nullptr) {
            return;
        }
        LLVMTypeRef lock_ty = nullptr;
        LLVMValueRef lock_fn = lg_get_rt_helper(mod, ctx, "xo_print_lock", nullptr, 0, &lock_ty);
        LLVMTypeRef unlock_ty = nullptr;
        LLVMValueRef unlock_fn = lg_get_rt_helper(mod, ctx, "xo_print_unlock", nullptr, 0, &unlock_ty);
        LLVMBuildCall2(builder, lock_ty, lock_fn, nullptr, 0, "");
        LLVMBuildCall2(builder, LLVMGlobalGetValueType(spfn), spfn, &val, 1, "");
        LLVMTypeRef nl_ty = nullptr;
        LLVMValueRef nl_fn = lg_get_rt_helper(mod, ctx, "xo_write_nl", nullptr, 0, &nl_ty);
        LLVMBuildCall2(builder, nl_ty, nl_fn, nullptr, 0, "");
        LLVMBuildCall2(builder, unlock_ty, unlock_fn, nullptr, 0, "");
    } else if (type_is_list(types, ty)) {
        LLVMValueRef lpfn = lg_pf_list_printer_raw(arena, ctx, mod, types, shapes, nshapes,
                                                  ty, err_out, oom_out);
        if (lpfn == nullptr) {
            return;
        }
        LLVMTypeRef lock_ty = nullptr;
        LLVMValueRef lock_fn = lg_get_rt_helper(mod, ctx, "xo_print_lock", nullptr, 0, &lock_ty);
        LLVMTypeRef unlock_ty = nullptr;
        LLVMValueRef unlock_fn = lg_get_rt_helper(mod, ctx, "xo_print_unlock", nullptr, 0, &unlock_ty);
        LLVMBuildCall2(builder, lock_ty, lock_fn, nullptr, 0, "");
        LLVMBuildCall2(builder, LLVMGlobalGetValueType(lpfn), lpfn, &val, 1, "");
        LLVMTypeRef nl_ty = nullptr;
        LLVMValueRef nl_fn = lg_get_rt_helper(mod, ctx, "xo_write_nl", nullptr, 0, &nl_ty);
        LLVMBuildCall2(builder, nl_ty, nl_fn, nullptr, 0, "");
        LLVMBuildCall2(builder, unlock_ty, unlock_fn, nullptr, 0, "");
    } else if (type_is_map(types, ty)) {
        LLVMValueRef mpfn = lg_pf_map_printer_raw(arena, ctx, mod, types, shapes, nshapes,
                                                  ty, err_out, oom_out);
        if (mpfn == nullptr) {
            return;
        }
        LLVMTypeRef lock_ty = nullptr;
        LLVMValueRef lock_fn = lg_get_rt_helper(mod, ctx, "xo_print_lock", nullptr, 0, &lock_ty);
        LLVMTypeRef unlock_ty = nullptr;
        LLVMValueRef unlock_fn = lg_get_rt_helper(mod, ctx, "xo_print_unlock", nullptr, 0, &unlock_ty);
        LLVMBuildCall2(builder, lock_ty, lock_fn, nullptr, 0, "");
        LLVMBuildCall2(builder, LLVMGlobalGetValueType(mpfn), mpfn, &val, 1, "");
        LLVMTypeRef nl_ty = nullptr;
        LLVMValueRef nl_fn = lg_get_rt_helper(mod, ctx, "xo_write_nl", nullptr, 0, &nl_ty);
        LLVMBuildCall2(builder, nl_ty, nl_fn, nullptr, 0, "");
        LLVMBuildCall2(builder, unlock_ty, unlock_fn, nullptr, 0, "");
    } else if (type_is_tuple(types, ty)) {
        LLVMValueRef tpfn = lg_pf_tuple_printer_raw(arena, ctx, mod, types, shapes, nshapes,
                                                    ty, err_out, oom_out);
        if (tpfn == nullptr) {
            return;
        }
        LLVMTypeRef lock_ty = nullptr;
        LLVMValueRef lock_fn = lg_get_rt_helper(mod, ctx, "xo_print_lock", nullptr, 0, &lock_ty);
        LLVMTypeRef unlock_ty = nullptr;
        LLVMValueRef unlock_fn = lg_get_rt_helper(mod, ctx, "xo_print_unlock", nullptr, 0, &unlock_ty);
        LLVMBuildCall2(builder, lock_ty, lock_fn, nullptr, 0, "");
        LLVMBuildCall2(builder, LLVMGlobalGetValueType(tpfn), tpfn, &val, 1, "");
        LLVMTypeRef nl_ty = nullptr;
        LLVMValueRef nl_fn = lg_get_rt_helper(mod, ctx, "xo_write_nl", nullptr, 0, &nl_ty);
        LLVMBuildCall2(builder, nl_ty, nl_fn, nullptr, 0, "");
        LLVMBuildCall2(builder, unlock_ty, unlock_fn, nullptr, 0, "");
    } else if (shapes != nullptr) {
        for (uint32_t sid = 0; sid < nshapes; sid++) {
            char sname[32];
            snprintf(sname, sizeof sname, "xo.shape.%" PRIu32, sid);
            if (LLVMTypeOf(val) == LLVMGetTypeByName2(ctx, sname)) {
                LLVMValueRef pfn = lg_pf_shape_printer_raw(arena, ctx, mod, types, shapes, nshapes,
                                                          sid, err_out, oom_out);
                if (pfn == nullptr) {
                    return;
                }
                LLVMTypeRef lock_ty = nullptr;
                LLVMValueRef lock_fn = lg_get_rt_helper(mod, ctx, "xo_print_lock", nullptr, 0, &lock_ty);
                LLVMTypeRef unlock_ty = nullptr;
                LLVMValueRef unlock_fn = lg_get_rt_helper(mod, ctx, "xo_print_unlock", nullptr, 0, &unlock_ty);
                LLVMBuildCall2(builder, lock_ty, lock_fn, nullptr, 0, "");
                LLVMBuildCall2(builder, LLVMGlobalGetValueType(pfn), pfn, &val, 1, "");
                LLVMTypeRef nl_ty = nullptr;
                LLVMValueRef nl_fn = lg_get_rt_helper(mod, ctx, "xo_write_nl", nullptr, 0, &nl_ty);
                LLVMBuildCall2(builder, nl_ty, nl_fn, nullptr, 0, "");
                LLVMBuildCall2(builder, unlock_ty, unlock_fn, nullptr, 0, "");
                return;
            }
        }
    }
}

