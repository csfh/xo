/*
 * llvmgen/emit/inst_map.c - Map instruction lowering, structural kind-tagged
 * key hashing, and key equality helpers for LLVM IR emission.
 */

#include "llvmgen/internal.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

static LLVMValueRef entry_alloca(gen_t *g, LLVMTypeRef ty, const char *name) {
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

static LLVMValueRef emit_siphash_call(gen_t *g, LLVMBuilderRef b, LLVMValueRef k0,
                                      LLVMValueRef k1, uint8_t tag, LLVMValueRef data_ptr,
                                      LLVMValueRef data_len) {
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
    LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
    LLVMTypeRef i8_ty = LLVMInt8TypeInContext(g->ctx);
    LLVMTypeRef params[5] = {i64_ty, i64_ty, i8_ty, ptr_ty, i64_ty};
    LLVMTypeRef fn_ty = nullptr;
    LLVMValueRef rfn = lg_get_rt_fn(g->mod, g->ctx, "xo_map_siphash24", i64_ty, params, 5, &fn_ty);
    LLVMValueRef args[5] = {k0, k1, LLVMConstInt(i8_ty, tag, 0), data_ptr, data_len};
    return LLVMBuildCall2(b, fn_ty, rfn, args, 5, "siphash");
}

/*
 * Emits (once) `internal i64 @xo.map.hash.<key_ty>(i64 %k0, i64 %k1, Key %k)`
 * computing a structural, kind-tagged SipHash-2-4 digest without reading
 * struct/union padding or raw string pointers.
 */
LLVMValueRef lg_get_map_key_hash_fn(gen_t *g, type_id_t key_ty) {
    char hname[64];
    snprintf(hname, sizeof hname, "xo.map.hash.%" PRIu32, key_ty);
    LLVMValueRef existing = LLVMGetNamedFunction(g->mod, hname);
    if (existing != nullptr) {
        return existing;
    }

    LLVMTypeRef klt = lg_llvm_type_of(g, key_ty);
    if (klt == nullptr) {
        return nullptr;
    }
    LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
    LLVMTypeRef i8_ty = LLVMInt8TypeInContext(g->ctx);
    LLVMTypeRef params[3] = {i64_ty, i64_ty, klt};
    LLVMTypeRef fn_ty = LLVMFunctionType(i64_ty, params, 3, 0);
    LLVMValueRef fn = LLVMAddFunction(g->mod, hname, fn_ty);
    LLVMSetLinkage(fn, LLVMInternalLinkage);

    LLVMBuilderRef b = LLVMCreateBuilderInContext(g->ctx);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(g->ctx, fn, "entry");
    LLVMPositionBuilderAtEnd(b, entry);

    LLVMValueRef k0 = LLVMGetParam(fn, 0);
    LLVMValueRef k1 = LLVMGetParam(fn, 1);
    LLVMValueRef kval = LLVMGetParam(fn, 2);

    if (type_is_str_like(key_ty)) {
        LLVMValueRef sptr = LLVMBuildExtractValue(b, kval, 0, "sptr");
        LLVMValueRef slen = LLVMBuildExtractValue(b, kval, 1, "slen");
        uint8_t tag = key_ty == TYPE_STR ? 3 : (key_ty == TYPE_BYTES ? 4 : 5);
        LLVMValueRef h = emit_siphash_call(g, b, k0, k1, tag, sptr, slen);
        LLVMBuildRet(b, h);
        LLVMDisposeBuilder(b);
        return fn;
    }
    if (key_ty == TYPE_DURATION) {
        LLVMValueRef tmp = LLVMBuildAlloca(b, i64_ty, "ktmp");
        LLVMBuildStore(b, kval, tmp);
        LLVMValueRef h = emit_siphash_call(g, b, k0, k1, 6, tmp, LLVMConstInt(i64_ty, 8, 0));
        LLVMBuildRet(b, h);
        LLVMDisposeBuilder(b);
        return fn;
    }
    if (key_ty == TYPE_BOOL) {
        LLVMValueRef slot = LLVMBuildAlloca(b, i8_ty, "bslot");
        LLVMBuildStore(b, LLVMBuildZExt(b, kval, i8_ty, "bz"), slot);
        LLVMValueRef h = emit_siphash_call(g, b, k0, k1, 2, slot, LLVMConstInt(i64_ty, 1, 0));
        LLVMBuildRet(b, h);
        LLVMDisposeBuilder(b);
        return fn;
    }
    if (type_is_int(key_ty)) {
        uint64_t ksz = 0;
        uint64_t kal = 1;
        lg_llvm_type_size_align(klt, &ksz, &kal);
        LLVMValueRef slot = LLVMBuildAlloca(b, klt, "islot");
        LLVMBuildStore(b, kval, slot);
        uint8_t tag = (uint8_t)(10u + (uint32_t)key_ty);
        LLVMValueRef h = emit_siphash_call(g, b, k0, k1, tag, slot, LLVMConstInt(i64_ty, ksz, 0));
        LLVMBuildRet(b, h);
        LLVMDisposeBuilder(b);
        return fn;
    }
    if (type_is_tuple(g->ir->types, key_ty)) {
        const tuple_sig_t *ts = type_tuple_sig(g->ir->types, key_ty);
        uint32_t n = ts != nullptr ? ts->nelems : 0;
        LLVMTypeRef arr_ty = LLVMArrayType2(i64_ty, n > 0 ? n : 1);
        LLVMValueRef hbuf = LLVMBuildAlloca(b, arr_ty, "thbuf");
        for (uint32_t i = 0; i < n; i++) {
            LLVMValueRef eh_fn = lg_get_map_key_hash_fn(g, ts->elems[i]);
            if (eh_fn == nullptr) {
                LLVMDisposeBuilder(b);
                return nullptr;
            }
            LLVMValueRef ev = LLVMBuildExtractValue(b, kval, i, "tev");
            LLVMValueRef hargs[3] = {k0, k1, ev};
            LLVMValueRef eh =
                LLVMBuildCall2(b, LLVMGlobalGetValueType(eh_fn), eh_fn, hargs, 3, "teh");
            LLVMValueRef idxs[2] = {LLVMConstInt(i64_ty, 0, 0), LLVMConstInt(i64_ty, i, 0)};
            LLVMBuildStore(b, eh, LLVMBuildGEP2(b, arr_ty, hbuf, idxs, 2, "thp"));
        }
        LLVMValueRef h =
            emit_siphash_call(g, b, k0, k1, 4, hbuf, LLVMConstInt(i64_ty, (uint64_t)n * 8u, 0));
        LLVMBuildRet(b, h);
        LLVMDisposeBuilder(b);
        return fn;
    }
    if (type_is_union(g->ir->types, key_ty)) {
        const union_sig_t *us = type_union_sig(g->ir->types, key_ty);
        uint32_t nv = us != nullptr ? us->nvariants : 0;
        LLVMValueRef slot = LLVMBuildAlloca(b, klt, "ukslot");
        LLVMBuildStore(b, kval, slot);
        LLVMValueRef utag = LLVMBuildExtractValue(b, kval, 0, "utag");
        LLVMValueRef pay_ptr = LLVMBuildStructGEP2(b, klt, slot, 1, "upay");
        LLVMBasicBlockRef def_bb = LLVMAppendBasicBlockInContext(g->ctx, fn, "udef");
        LLVMValueRef sw = LLVMBuildSwitch(b, utag, def_bb, nv);
        for (uint32_t v = 0; v < nv; v++) {
            type_id_t vty = us->variants[v];
            LLVMBasicBlockRef vbb = LLVMAppendBasicBlockInContext(g->ctx, fn, "uv");
            LLVMAddCase(sw, LLVMConstInt(i8_ty, v, 0), vbb);
            LLVMPositionBuilderAtEnd(b, vbb);
            if (vty == TYPE_UNIT) {
                LLVMBuildRet(b, LLVMConstInt(i64_ty, 0, 0));
            } else {
                LLVMTypeRef vlt = lg_llvm_type_of(g, vty);
                LLVMValueRef vh_fn = lg_get_map_key_hash_fn(g, vty);
                if (vlt == nullptr || vh_fn == nullptr) {
                    LLVMDisposeBuilder(b);
                    return nullptr;
                }
                LLVMValueRef vv = LLVMBuildLoad2(b, vlt, pay_ptr, "uvv");
                LLVMValueRef hargs[3] = {k0, k1, vv};
                LLVMValueRef vh =
                    LLVMBuildCall2(b, LLVMGlobalGetValueType(vh_fn), vh_fn, hargs, 3, "uvh");
                LLVMBuildRet(b, vh);
            }
        }
        LLVMPositionBuilderAtEnd(b, def_bb);
        LLVMBuildRet(b, LLVMConstInt(i64_ty, 0, 0));
        LLVMDisposeBuilder(b);
        return fn;
    }

    lg_fail(g, "unsupported map key type id %" PRIu32, key_ty);
    LLVMBuildRet(b, LLVMConstInt(i64_ty, 0, 0));
    LLVMDisposeBuilder(b);
    return fn;
}

/*
 * Emits (once) `internal i1 @xo.map.eq.<key_ty>(ptr %a, ptr %b)` delegating
 * directly to structural `lg_emit_eq`.
 */
LLVMValueRef lg_get_map_key_eq_fn(gen_t *g, type_id_t key_ty) {
    char name[64];
    snprintf(name, sizeof name, "xo.map.eq.%" PRIu32, key_ty);
    LLVMValueRef existing = LLVMGetNamedFunction(g->mod, name);
    if (existing != nullptr) {
        return existing;
    }
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
    LLVMTypeRef i1_ty = LLVMInt1TypeInContext(g->ctx);
    LLVMTypeRef klt = lg_llvm_type_of(g, key_ty);
    if (klt == nullptr) {
        return nullptr;
    }
    LLVMTypeRef params[2] = {ptr_ty, ptr_ty};
    LLVMTypeRef fn_ty = LLVMFunctionType(i1_ty, params, 2, 0);
    LLVMValueRef fn = LLVMAddFunction(g->mod, name, fn_ty);
    LLVMSetLinkage(fn, LLVMInternalLinkage);

    LLVMBuilderRef saved = g->builder;
    LLVMBuilderRef b = LLVMCreateBuilderInContext(g->ctx);
    g->builder = b;

    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(g->ctx, fn, "entry");
    LLVMPositionBuilderAtEnd(b, entry);
    LLVMValueRef ap = LLVMGetParam(fn, 0);
    LLVMValueRef bp = LLVMGetParam(fn, 1);
    LLVMValueRef av = LLVMBuildLoad2(b, klt, ap, "kav");
    LLVMValueRef bv = LLVMBuildLoad2(b, klt, bp, "kbv");
    LLVMValueRef eq = lg_emit_eq(g, av, bv, key_ty, false);
    LLVMBuildRet(b, eq);

    g->builder = saved;
    LLVMDisposeBuilder(b);
    return fn;
}

static LLVMValueRef emit_map_hash(gen_t *g, LLVMValueRef mval, LLVMValueRef kval,
                                  type_id_t key_ty) {
    LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
    LLVMTypeRef hdr_ty = lg_llvm_map_header_type(g->ctx);
    LLVMValueRef k0 = LLVMBuildLoad2(
        g->builder, i64_ty, LLVMBuildStructGEP2(g->builder, hdr_ty, mval, 6, "k0p"), "k0");
    LLVMValueRef k1 = LLVMBuildLoad2(
        g->builder, i64_ty, LLVMBuildStructGEP2(g->builder, hdr_ty, mval, 7, "k1p"), "k1");
    LLVMValueRef hfn = lg_get_map_key_hash_fn(g, key_ty);
    if (hfn == nullptr) {
        return LLVMConstInt(i64_ty, 0, 0);
    }
    LLVMValueRef args[3] = {k0, k1, kval};
    return LLVMBuildCall2(g->builder, LLVMGlobalGetValueType(hfn), hfn, args, 3, "mhash");
}

bool lg_emit_map_inst(gen_t *g, const ir_inst_t *in, LLVMValueRef *out_val) {
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
    LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
    LLVMTypeRef i32_ty = LLVMInt32TypeInContext(g->ctx);
    LLVMTypeRef i8_ty = LLVMInt8TypeInContext(g->ctx);
    LLVMValueRef out = nullptr;

    switch (in->op) {
    case IR_MAP_NEW: {
        lg_map_layout_t ml =
            lg_compute_map_layout_raw(g->ctx, g->ir->types, g->ir->shapes, 0, in->type);
        LLVMValueRef sz_val = LLVMConstInt(i64_ty, ml.entry_sz, 0);
        LLVMValueRef al_val = LLVMConstInt(i64_ty, ml.entry_al, 0);
        if (in->map_new.kind == IR_ALLOC_REGION) {
            LLVMValueRef reg = lg_find_region_alloca(g, in->map_new.scope_id);
            if (reg == nullptr) {
                lg_fail(g, "IR_MAP_NEW references missing region %" PRIu32, in->map_new.scope_id);
                return true;
            }
            LLVMTypeRef params[3] = {ptr_ty, i64_ty, i64_ty};
            LLVMTypeRef fn_ty = nullptr;
            LLVMValueRef rfn =
                lg_get_rt_fn(g->mod, g->ctx, "xo_map_new_region", ptr_ty, params, 3, &fn_ty);
            LLVMValueRef args[3] = {reg, sz_val, al_val};
            out = LLVMBuildCall2(g->builder, fn_ty, rfn, args, 3, "map");
        } else {
            LLVMValueRef drop_fn = lg_get_map_drop_fn(g, in->type);
            if (drop_fn == nullptr) {
                return true;
            }
            LLVMTypeRef params[3] = {i64_ty, i64_ty, ptr_ty};
            LLVMTypeRef fn_ty = nullptr;
            LLVMValueRef rfn =
                lg_get_rt_fn(g->mod, g->ctx, "xo_map_new_rc", ptr_ty, params, 3, &fn_ty);
            LLVMValueRef args[3] = {sz_val, al_val, drop_fn};
            out = LLVMBuildCall2(g->builder, fn_ty, rfn, args, 3, "rcmap");
        }
        break;
    }
    case IR_MAP_LEN: {
        LLVMValueRef mval = g->vals[in->map_op.map];
        if (mval == nullptr) {
            return true;
        }
        LLVMTypeRef params[1] = {ptr_ty};
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef rfn = lg_get_rt_fn(g->mod, g->ctx, "xo_map_len", i64_ty, params, 1, &fn_ty);
        out = LLVMBuildCall2(g->builder, fn_ty, rfn, &mval, 1, "mlen");
        break;
    }
    case IR_MAP_SEED: {
        LLVMValueRef mval = g->vals[in->map_op.map];
        LLVMValueRef k0 = g->vals[in->map_op.key];
        LLVMValueRef k1 = g->vals[in->map_op.val];
        LLVMTypeRef res_ty = lg_llvm_type_of(g, in->type);
        if (res_ty == nullptr) {
            return true;
        }
        LLVMValueRef res_slot = entry_alloca(g, res_ty, "mseed.res");
        LLVMBuildStore(g->builder, LLVMConstNull(res_ty), res_slot);

        LLVMTypeRef params[3] = {ptr_ty, i64_ty, i64_ty};
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef rfn = lg_get_rt_fn(g->mod, g->ctx, "xo_map_seed", i8_ty, params, 3, &fn_ty);
        LLVMValueRef args[3] = {mval, k0, k1};
        LLVMValueRef ok_i8 = LLVMBuildCall2(g->builder, fn_ty, rfn, args, 3, "mseed.ok");
        LLVMValueRef is_ok =
            LLVMBuildICmp(g->builder, LLVMIntNE, ok_i8, LLVMConstInt(i8_ty, 0, 0), "mseed.cond");

        LLVMBasicBlockRef ok_bb = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, "mseed.hit");
        LLVMBasicBlockRef err_bb = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, "mseed.err");
        LLVMBasicBlockRef end_bb = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, "mseed.end");
        LLVMBuildCondBr(g->builder, is_ok, ok_bb, err_bb);

        LLVMPositionBuilderAtEnd(g->builder, ok_bb);
        lg_emit_rc_op_raw(g->ctx, g->mod, g->builder, g->ir->types, g->ir->shapes,
                          g->ir->shape_field_types, g->ir->cap_fn_nodes, g->ir->n_cap_fn_nodes,
                          in->aux_type, mval, true);
        LLVMBuildStore(g->builder, LLVMConstInt(i8_ty, 0, 0),
                       LLVMBuildStructGEP2(g->builder, res_ty, res_slot, 0, "mseed.okt"));
        LLVMBuildStore(g->builder, mval,
                       LLVMBuildStructGEP2(g->builder, res_ty, res_slot, 1, "mseed.okp"));
        LLVMBuildBr(g->builder, end_bb);

        LLVMPositionBuilderAtEnd(g->builder, err_bb);
        static const char err_msg[] = "cannot reseed non-empty map";
        constexpr size_t err_len = sizeof(err_msg) - 1;
        LLVMValueRef gv = LLVMGetNamedGlobal(g->mod, ".xo.map.seed.err");
        if (gv == nullptr) {
            LLVMValueRef init =
                LLVMConstStringInContext(g->ctx, err_msg, (unsigned)err_len, /*DontNullTerminate=*/1);
            gv = LLVMAddGlobal(g->mod, LLVMArrayType2(i8_ty, err_len), ".xo.map.seed.err");
            LLVMSetInitializer(gv, init);
            LLVMSetGlobalConstant(gv, 1);
            LLVMSetLinkage(gv, LLVMPrivateLinkage);
            LLVMSetUnnamedAddress(gv, LLVMGlobalUnnamedAddr);
        }
        LLVMValueRef sparts[3] = {gv, LLVMConstInt(i64_ty, err_len, 0), LLVMConstNull(ptr_ty)};
        LLVMValueRef err_str = LLVMConstStructInContext(g->ctx, sparts, 3, /*Packed=*/0);
        LLVMBuildStore(g->builder, LLVMConstInt(i8_ty, 1, 0),
                       LLVMBuildStructGEP2(g->builder, res_ty, res_slot, 0, "mseed.errt"));
        LLVMBuildStore(g->builder, err_str,
                       LLVMBuildStructGEP2(g->builder, res_ty, res_slot, 1, "mseed.errp"));
        LLVMBuildBr(g->builder, end_bb);

        LLVMPositionBuilderAtEnd(g->builder, end_bb);
        out = LLVMBuildLoad2(g->builder, res_ty, res_slot, "mseed");
        break;
    }
    case IR_MAP_HASH_KEY: {
        out = emit_map_hash(g, g->vals[in->map_op.map], g->vals[in->map_op.key],
                            in->map_op.key_type);
        break;
    }
    case IR_MAP_BUCKET_INDEX: {
        LLVMValueRef mval = g->vals[in->map_op.map];
        LLVMValueRef hval = emit_map_hash(g, mval, g->vals[in->map_op.key], in->map_op.key_type);
        LLVMTypeRef params[2] = {ptr_ty, i64_ty};
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef rfn =
            lg_get_rt_fn(g->mod, g->ctx, "xo_map_bucket_index", i64_ty, params, 2, &fn_ty);
        LLVMValueRef args[2] = {mval, hval};
        out = LLVMBuildCall2(g->builder, fn_ty, rfn, args, 2, "mbucket");
        break;
    }
    case IR_MAP_HAS: {
        lg_map_layout_t ml =
            lg_compute_map_layout_raw(g->ctx, g->ir->types, g->ir->shapes, 0, in->aux_type);
        LLVMValueRef mval = g->vals[in->map_op.map];
        LLVMValueRef kval = g->vals[in->map_op.key];
        LLVMTypeRef klt = lg_llvm_type_of(g, in->map_op.key_type);
        LLVMValueRef eq_fn = lg_get_map_key_eq_fn(g, in->map_op.key_type);
        if (klt == nullptr || eq_fn == nullptr) {
            return true;
        }
        LLVMValueRef kslot = entry_alloca(g, klt, "mhask");
        LLVMValueRef hval = emit_map_hash(g, mval, kval, in->map_op.key_type);
        LLVMBuildStore(g->builder, kval, kslot);
        LLVMTypeRef params[6] = {ptr_ty, i64_ty, i64_ty, i64_ty, ptr_ty, ptr_ty};
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef rfn = lg_get_rt_fn(g->mod, g->ctx, "xo_map_find", i32_ty, params, 6, &fn_ty);
        LLVMValueRef args[6] = {mval,
                                hval,
                                LLVMConstInt(i64_ty, ml.entry_sz, 0),
                                LLVMConstInt(i64_ty, ml.key_off, 0),
                                kslot,
                                eq_fn};
        LLVMValueRef idx = LLVMBuildCall2(g->builder, fn_ty, rfn, args, 6, "midx");
        out = LLVMBuildICmp(g->builder, LLVMIntSGE, idx, LLVMConstInt(i32_ty, 0, 0), "mhas");
        break;
    }
    case IR_MAP_PUT: {
        lg_map_layout_t ml =
            lg_compute_map_layout_raw(g->ctx, g->ir->types, g->ir->shapes, 0, in->aux_type);
        LLVMValueRef mval = g->vals[in->map_op.map];
        LLVMValueRef kval = g->vals[in->map_op.key];
        LLVMValueRef vval = g->vals[in->map_op.val];
        LLVMTypeRef klt = lg_llvm_type_of(g, in->map_op.key_type);
        LLVMTypeRef vlt = lg_llvm_type_of(g, in->map_op.val_type);
        LLVMValueRef eq_fn = lg_get_map_key_eq_fn(g, in->map_op.key_type);
        LLVMValueRef key_drop = lg_get_val_drop_fn(g, in->map_op.key_type);
        LLVMValueRef val_drop = lg_get_val_drop_fn(g, in->map_op.val_type);
        if (klt == nullptr || vlt == nullptr || eq_fn == nullptr || key_drop == nullptr ||
            val_drop == nullptr) {
            return true;
        }
        LLVMValueRef kslot = entry_alloca(g, klt, "mputk");
        LLVMValueRef vslot = entry_alloca(g, vlt, "mputv");
        LLVMValueRef hval = emit_map_hash(g, mval, kval, in->map_op.key_type);
        LLVMBuildStore(g->builder, kval, kslot);
        LLVMBuildStore(g->builder, vval, vslot);
        LLVMTypeRef params[13] = {ptr_ty, i64_ty, i64_ty, i64_ty, i64_ty, ptr_ty, i64_ty,
                                  i64_ty, ptr_ty, i64_ty, ptr_ty, ptr_ty, ptr_ty};
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef rfn =
            lg_get_rt_fn(g->mod, g->ctx, "xo_map_insert_entry", i32_ty, params, 13, &fn_ty);
        LLVMValueRef args[13] = {mval,
                                 hval,
                                 LLVMConstInt(i64_ty, ml.entry_sz, 0),
                                 LLVMConstInt(i64_ty, ml.entry_al, 0),
                                 LLVMConstInt(i64_ty, ml.key_off, 0),
                                 kslot,
                                 LLVMConstInt(i64_ty, ml.key_sz, 0),
                                 LLVMConstInt(i64_ty, ml.val_off, 0),
                                 vslot,
                                 LLVMConstInt(i64_ty, ml.val_sz, 0),
                                 eq_fn,
                                 key_drop,
                                 val_drop};
        (void)LLVMBuildCall2(g->builder, fn_ty, rfn, args, 13, "mputidx");
        /* Produce a +1 owned reference for the fluent return value. */
        lg_emit_rc_op_raw(g->ctx, g->mod, g->builder, g->ir->types, g->ir->shapes,
                          g->ir->shape_field_types, g->ir->cap_fn_nodes, g->ir->n_cap_fn_nodes,
                          in->type, mval, true);
        out = mval;
        break;
    }
    case IR_MAP_GET: {
        lg_map_layout_t ml =
            lg_compute_map_layout_raw(g->ctx, g->ir->types, g->ir->shapes, 0, in->aux_type);
        LLVMValueRef mval = g->vals[in->map_op.map];
        LLVMValueRef kval = g->vals[in->map_op.key];
        LLVMTypeRef klt = lg_llvm_type_of(g, in->map_op.key_type);
        LLVMTypeRef vlt = lg_llvm_type_of(g, in->map_op.val_type);
        LLVMTypeRef opt_ty = lg_llvm_type_of(g, in->type);
        LLVMValueRef eq_fn = lg_get_map_key_eq_fn(g, in->map_op.key_type);
        if (klt == nullptr || vlt == nullptr || opt_ty == nullptr || eq_fn == nullptr) {
            return true;
        }
        LLVMValueRef kslot = entry_alloca(g, klt, "mgetk");
        LLVMValueRef res_slot = entry_alloca(g, opt_ty, "mget.res");
        LLVMValueRef hval = emit_map_hash(g, mval, kval, in->map_op.key_type);
        LLVMBuildStore(g->builder, kval, kslot);

        LLVMBuildStore(g->builder, LLVMConstNull(opt_ty), res_slot);
        LLVMBuildStore(g->builder, LLVMConstInt(i8_ty, 1, 0),
                       LLVMBuildStructGEP2(g->builder, opt_ty, res_slot, 0, "mget.nonet"));

        LLVMTypeRef params[6] = {ptr_ty, i64_ty, i64_ty, i64_ty, ptr_ty, ptr_ty};
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef rfn = lg_get_rt_fn(g->mod, g->ctx, "xo_map_find", i32_ty, params, 6, &fn_ty);
        LLVMValueRef args[6] = {mval,
                                hval,
                                LLVMConstInt(i64_ty, ml.entry_sz, 0),
                                LLVMConstInt(i64_ty, ml.key_off, 0),
                                kslot,
                                eq_fn};
        LLVMValueRef idx = LLVMBuildCall2(g->builder, fn_ty, rfn, args, 6, "mgetidx");
        LLVMValueRef found =
            LLVMBuildICmp(g->builder, LLVMIntSGE, idx, LLVMConstInt(i32_ty, 0, 0), "mgetfound");

        LLVMBasicBlockRef hit_bb = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, "mget.hit");
        LLVMBasicBlockRef end_bb = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, "mget.end");
        LLVMBuildCondBr(g->builder, found, hit_bb, end_bb);

        LLVMPositionBuilderAtEnd(g->builder, hit_bb);
        LLVMTypeRef hdr_ty = lg_llvm_map_header_type(g->ctx);
        LLVMValueRef entries = LLVMBuildLoad2(
            g->builder, ptr_ty, LLVMBuildStructGEP2(g->builder, hdr_ty, mval, 0, "mep"),
            "mentries");
        LLVMValueRef idx64 = LLVMBuildSExt(g->builder, idx, i64_ty, "idx64");
        LLVMValueRef off = LLVMBuildAdd(
            g->builder,
            LLVMBuildMul(g->builder, idx64, LLVMConstInt(i64_ty, ml.entry_sz, 0), "eoff"),
            LLVMConstInt(i64_ty, ml.val_off, 0), "voff");
        LLVMValueRef vptr = LLVMBuildGEP2(g->builder, i8_ty, entries, &off, 1, "vptr");
        LLVMValueRef val = LLVMBuildLoad2(g->builder, vlt, vptr, "mval");
        LLVMBuildStore(g->builder, LLVMConstInt(i8_ty, 0, 0),
                       LLVMBuildStructGEP2(g->builder, opt_ty, res_slot, 0, "mget.somet"));
        LLVMBuildStore(g->builder, val,
                       LLVMBuildStructGEP2(g->builder, opt_ty, res_slot, 1, "mget.somev"));
        LLVMBuildBr(g->builder, end_bb);

        LLVMPositionBuilderAtEnd(g->builder, end_bb);
        out = LLVMBuildLoad2(g->builder, opt_ty, res_slot, "mget");
        break;
    }
    case IR_MAP_REMOVE: {
        lg_map_layout_t ml =
            lg_compute_map_layout_raw(g->ctx, g->ir->types, g->ir->shapes, 0, in->aux_type);
        LLVMValueRef mval = g->vals[in->map_op.map];
        LLVMValueRef kval = g->vals[in->map_op.key];
        LLVMTypeRef klt = lg_llvm_type_of(g, in->map_op.key_type);
        LLVMTypeRef vlt = lg_llvm_type_of(g, in->map_op.val_type);
        LLVMTypeRef opt_ty = lg_llvm_type_of(g, in->type);
        LLVMValueRef eq_fn = lg_get_map_key_eq_fn(g, in->map_op.key_type);
        LLVMValueRef key_drop = lg_get_val_drop_fn(g, in->map_op.key_type);
        if (klt == nullptr || vlt == nullptr || opt_ty == nullptr || eq_fn == nullptr ||
            key_drop == nullptr) {
            return true;
        }
        LLVMValueRef kslot = entry_alloca(g, klt, "mrmk");
        LLVMValueRef vslot = entry_alloca(g, vlt, "mrmv");
        LLVMValueRef res_slot = entry_alloca(g, opt_ty, "mrm.res");
        LLVMValueRef hval = emit_map_hash(g, mval, kval, in->map_op.key_type);
        LLVMBuildStore(g->builder, kval, kslot);

        LLVMBuildStore(g->builder, LLVMConstNull(opt_ty), res_slot);
        LLVMBuildStore(g->builder, LLVMConstInt(i8_ty, 1, 0),
                       LLVMBuildStructGEP2(g->builder, opt_ty, res_slot, 0, "mrm.nonet"));

        LLVMTypeRef params[10] = {ptr_ty, i64_ty, i64_ty, i64_ty, ptr_ty,
                                  i64_ty, ptr_ty, i64_ty, ptr_ty, ptr_ty};
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef rfn =
            lg_get_rt_fn(g->mod, g->ctx, "xo_map_remove_entry", i32_ty, params, 10, &fn_ty);
        LLVMValueRef args[10] = {mval,
                                 hval,
                                 LLVMConstInt(i64_ty, ml.entry_sz, 0),
                                 LLVMConstInt(i64_ty, ml.key_off, 0),
                                 kslot,
                                 LLVMConstInt(i64_ty, ml.val_off, 0),
                                 vslot,
                                 LLVMConstInt(i64_ty, ml.val_sz, 0),
                                 eq_fn,
                                 key_drop};
        LLVMValueRef idx = LLVMBuildCall2(g->builder, fn_ty, rfn, args, 10, "mrmidx");
        LLVMValueRef found =
            LLVMBuildICmp(g->builder, LLVMIntSGE, idx, LLVMConstInt(i32_ty, 0, 0), "mrmfound");

        LLVMBasicBlockRef hit_bb = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, "mrm.hit");
        LLVMBasicBlockRef end_bb = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, "mrm.end");
        LLVMBuildCondBr(g->builder, found, hit_bb, end_bb);

        LLVMPositionBuilderAtEnd(g->builder, hit_bb);
        LLVMValueRef val = LLVMBuildLoad2(g->builder, vlt, vslot, "mrmval");
        LLVMBuildStore(g->builder, LLVMConstInt(i8_ty, 0, 0),
                       LLVMBuildStructGEP2(g->builder, opt_ty, res_slot, 0, "mrm.somet"));
        LLVMBuildStore(g->builder, val,
                       LLVMBuildStructGEP2(g->builder, opt_ty, res_slot, 1, "mrm.somev"));
        LLVMBuildBr(g->builder, end_bb);

        LLVMPositionBuilderAtEnd(g->builder, end_bb);
        out = LLVMBuildLoad2(g->builder, opt_ty, res_slot, "mrm");
        break;
    }
    case IR_MAP_KEYS: {
        lg_map_layout_t ml =
            lg_compute_map_layout_raw(g->ctx, g->ir->types, g->ir->shapes, 0, in->aux_type);
        LLVMValueRef retain_fn = lg_get_val_retain_fn(g, in->map_op.key_type);
        LLVMValueRef drop_fn = lg_get_list_drop_fn(g, in->type);
        LLVMTypeRef params[7] = {ptr_ty, i64_ty, i64_ty, i64_ty, i64_ty, ptr_ty, ptr_ty};
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef rfn = lg_get_rt_fn(g->mod, g->ctx, "xo_map_keys", ptr_ty, params, 7, &fn_ty);
        LLVMValueRef args[7] = {g->vals[in->map_op.map],
                                LLVMConstInt(i64_ty, ml.entry_sz, 0),
                                LLVMConstInt(i64_ty, ml.key_off, 0),
                                LLVMConstInt(i64_ty, ml.key_sz, 0),
                                LLVMConstInt(i64_ty, ml.key_al, 0),
                                retain_fn,
                                drop_fn};
        out = LLVMBuildCall2(g->builder, fn_ty, rfn, args, 7, "mkeys");
        break;
    }
    case IR_MAP_VALUES: {
        lg_map_layout_t ml =
            lg_compute_map_layout_raw(g->ctx, g->ir->types, g->ir->shapes, 0, in->aux_type);
        LLVMValueRef retain_fn = lg_get_val_retain_fn(g, in->map_op.val_type);
        LLVMValueRef drop_fn = lg_get_list_drop_fn(g, in->type);
        LLVMTypeRef params[7] = {ptr_ty, i64_ty, i64_ty, i64_ty, i64_ty, ptr_ty, ptr_ty};
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef rfn = lg_get_rt_fn(g->mod, g->ctx, "xo_map_values", ptr_ty, params, 7, &fn_ty);
        LLVMValueRef args[7] = {g->vals[in->map_op.map],
                                LLVMConstInt(i64_ty, ml.entry_sz, 0),
                                LLVMConstInt(i64_ty, ml.val_off, 0),
                                LLVMConstInt(i64_ty, ml.val_sz, 0),
                                LLVMConstInt(i64_ty, ml.val_al, 0),
                                retain_fn,
                                drop_fn};
        out = LLVMBuildCall2(g->builder, fn_ty, rfn, args, 7, "mvals");
        break;
    }
    case IR_MAP_ENTRIES: {
        lg_map_layout_t ml =
            lg_compute_map_layout_raw(g->ctx, g->ir->types, g->ir->shapes, 0, in->aux_type);
        type_id_t pair_ty = type_list_elem(g->ir->types, in->type);
        LLVMTypeRef pair_lt = lg_llvm_type_of(g, pair_ty);
        uint64_t pair_sz = 0;
        uint64_t pair_al = 1;
        lg_llvm_type_size_align(pair_lt, &pair_sz, &pair_al);
        uint64_t pair_val_off = (ml.key_sz + ml.val_al - 1) & ~(ml.val_al - 1);
        LLVMValueRef key_retain = lg_get_val_retain_fn(g, in->map_op.key_type);
        LLVMValueRef val_retain = lg_get_val_retain_fn(g, in->map_op.val_type);
        LLVMValueRef drop_fn = lg_get_list_drop_fn(g, in->type);
        LLVMTypeRef params[12] = {ptr_ty, i64_ty, i64_ty, i64_ty, i64_ty, i64_ty,
                                  i64_ty, i64_ty, i64_ty, ptr_ty, ptr_ty, ptr_ty};
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef rfn =
            lg_get_rt_fn(g->mod, g->ctx, "xo_map_entries", ptr_ty, params, 12, &fn_ty);
        LLVMValueRef args[12] = {g->vals[in->map_op.map],
                                 LLVMConstInt(i64_ty, ml.entry_sz, 0),
                                 LLVMConstInt(i64_ty, ml.key_off, 0),
                                 LLVMConstInt(i64_ty, ml.key_sz, 0),
                                 LLVMConstInt(i64_ty, ml.val_off, 0),
                                 LLVMConstInt(i64_ty, ml.val_sz, 0),
                                 LLVMConstInt(i64_ty, pair_val_off, 0),
                                 LLVMConstInt(i64_ty, pair_sz, 0),
                                 LLVMConstInt(i64_ty, pair_al, 0),
                                 key_retain,
                                 val_retain,
                                 drop_fn};
        out = LLVMBuildCall2(g->builder, fn_ty, rfn, args, 12, "mentries");
        break;
    }
    default:
        return false;
    }

    *out_val = out;
    return true;
}
