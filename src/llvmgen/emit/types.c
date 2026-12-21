/*
 * llvmgen/emit/types.c - LLVM type mapping, runtime helper lookup, string
 * constants, RC drop functions, and target layout helpers.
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
#include "llvmgen/inline_rc.h"
#include "xo_rt.h"

/* Region ABI size is defined in `llvmgen/internal.h` (XO_REGION_ABI_SIZE). */

static_assert(XO_REGION_ABI_SIZE >= sizeof(xo_region_t),
              "opaque LLVM region byte array must cover xo_region_t");

/* Per-module lowering state. */
#include "llvmgen/internal.h"

[[gnu::format(printf, 2, 3)]]
const char *lg_fmt_error(arena_t *arena, const char *fmt, ...) {
    if (arena == nullptr) {
        return fmt;
    }
    va_list args;
    va_start(args, fmt);
    va_list copy;
    va_copy(copy, args);
    int len = vsnprintf(nullptr, 0, fmt, copy);
    va_end(copy);
    if (len < 0) {
        va_end(args);
        return fmt;
    }
    char *buf = arena_alloc(arena, (size_t)len + 1);
    if (buf == nullptr) {
        va_end(args);
        return nullptr;
    }
    vsnprintf(buf, (size_t)len + 1, fmt, args);
    va_end(args);
    return buf;
}

[[gnu::format(printf, 2, 3)]]
void lg_fail(gen_t *g, const char *fmt, ...) {
    if (g->error != nullptr || g->oom) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    va_list copy;
    va_copy(copy, args);
    int len = vsnprintf(nullptr, 0, fmt, copy);
    va_end(copy);
    if (len < 0) {
        va_end(args);
        g->error = fmt;
        return;
    }
    char *buf = arena_alloc(g->arena, (size_t)len + 1);
    if (buf == nullptr) {
        va_end(args);
        g->oom = true;
        return;
    }
    vsnprintf(buf, (size_t)len + 1, fmt, args);
    va_end(args);
    g->error = buf;
}

const char *lg_take_llvm_error(arena_t *arena, LLVMErrorRef err, const char *prefix) {
    char *raw = LLVMGetErrorMessage(err);
    const char *msg = lg_fmt_error(arena, "%s: %s", prefix, raw != nullptr ? raw : "unknown error");
    if (raw != nullptr) {
        LLVMDisposeErrorMessage(raw);
    }
    return msg;
}

unsigned lg_type_bits(type_id_t id) {
    switch (id) {
    case TYPE_I8:
    case TYPE_UI8:
        return 8;
    case TYPE_I16:
    case TYPE_UI16:
        return 16;
    case TYPE_I32:
    case TYPE_UI32:
    case TYPE_F32:
        return 32;
    case TYPE_I64:
    case TYPE_UI64:
    case TYPE_F64:
        return 64;
    case TYPE_BOOL:
        return 1;
    default:
        return 0;
    }
}

/* `{ ptr, i64 len, ptr owner }` representing `str`. */
LLVMTypeRef lg_llvm_str_type(LLVMContextRef ctx) {
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(ctx, 0);
    LLVMTypeRef fields[3] = {ptr_ty, LLVMInt64TypeInContext(ctx), ptr_ty};
    return LLVMStructTypeInContext(ctx, fields, 3, /*Packed=*/0);
}

/* `{ ptr data, i64 len, i64 cap, ptr owner, ptr region }` matching `xo_list_t`. */
LLVMTypeRef lg_llvm_list_header_type(LLVMContextRef ctx) {
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(ctx, 0);
    LLVMTypeRef i64_ty = LLVMInt64TypeInContext(ctx);
    LLVMTypeRef fields[5] = {ptr_ty, i64_ty, i64_ty, ptr_ty, ptr_ty};
    return LLVMStructTypeInContext(ctx, fields, 5, /*Packed=*/0);
}

/* `{ ptr fn_ptr, ptr env }` representing closures and first-class functions. */
LLVMTypeRef lg_llvm_closure_type(LLVMContextRef ctx) {
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(ctx, 0);
    LLVMTypeRef fields[2] = {ptr_ty, ptr_ty};
    return LLVMStructTypeInContext(ctx, fields, 2, /*Packed=*/0);
}

/* `{ ptr data, i64 len, i64 cap }` matching `xo_strbuf_t`. */
LLVMTypeRef lg_llvm_strbuf_type(LLVMContextRef ctx) {
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(ctx, 0);
    LLVMTypeRef i64_ty = LLVMInt64TypeInContext(ctx);
    LLVMTypeRef fields[3] = {ptr_ty, i64_ty, i64_ty};
    return LLVMStructTypeInContext(ctx, fields, 3, /*Packed=*/0);
}

/* Computes ABI (size, align) of an LLVM type under standard C/LP64 rules. */
void lg_llvm_type_size_align(LLVMTypeRef t, uint64_t *size_out, uint64_t *align_out) {
    if (t == nullptr) {
        *size_out = 0;
        *align_out = 1;
        return;
    }
    switch (LLVMGetTypeKind(t)) {
    case LLVMVoidTypeKind:
        *size_out = 0;
        *align_out = 1;
        return;
    case LLVMIntegerTypeKind: {
        unsigned bits = LLVMGetIntTypeWidth(t);
        uint64_t bytes = (bits + 7u) / 8u;
        uint64_t align = 1;
        while (align < bytes && align < 8) {
            align <<= 1;
        }
        *size_out = bytes;
        *align_out = align;
        return;
    }
    case LLVMFloatTypeKind:
        *size_out = 4;
        *align_out = 4;
        return;
    case LLVMDoubleTypeKind:
    case LLVMPointerTypeKind:
        *size_out = 8;
        *align_out = 8;
        return;
    case LLVMArrayTypeKind: {
        uint64_t es = 0, ea = 1;
        lg_llvm_type_size_align(LLVMGetElementType(t), &es, &ea);
        uint64_t len = LLVMGetArrayLength2(t);
        *size_out = es * len;
        *align_out = ea;
        return;
    }
    case LLVMStructTypeKind: {
        unsigned n = LLVMCountStructElementTypes(t);
        uint64_t off = 0;
        uint64_t max_align = 1;
        for (unsigned i = 0; i < n; i++) {
            uint64_t es = 0, ea = 1;
            lg_llvm_type_size_align(LLVMStructGetTypeAtIndex(t, i), &es, &ea);
            if (ea > max_align) max_align = ea;
            off = (off + ea - 1) / ea * ea;
            off += es;
        }
        off = (off + max_align - 1) / max_align * max_align;
        *size_out = off;
        *align_out = max_align;
        return;
    }
    default:
        *size_out = 8;
        *align_out = 8;
        return;
    }
}

/* Resolves a type for sum-type layout using `shapes` when non-NULL, else `nshapes`. */
static LLVMTypeRef resolve_sum_variant_llvm_type(LLVMContextRef ctx, const type_table_t *types,
                                                 const shape_info_array_t *shapes,
                                                 uint32_t nshapes, type_id_t id) {
    if (type_is_shape(types, id)) {
        shape_id_t sid = type_shape_id(types, id);
        uint32_t limit = shapes != nullptr ? (uint32_t)shapes->len : nshapes;
        if (sid < limit) {
            char sname[32];
            snprintf(sname, sizeof sname, "xo.shape.%" PRIu32, sid);
            return LLVMGetTypeByName2(ctx, sname);
        }
        return nullptr;
    }
    if (type_is_sum(types, id)) {
        return lg_llvm_sum_type_of_raw(ctx, types, shapes, nshapes, id);
    }
    return lg_llvm_type_of_raw(ctx, types, shapes, id);
}

/* Unboxed `{ i8 tag, [N x align_int] payload }` representation for sum types. */
LLVMTypeRef lg_llvm_sum_type_of_raw(LLVMContextRef ctx, const type_table_t *types,
                                    const shape_info_array_t *shapes, uint32_t nshapes,
                                    type_id_t id) {
    uint32_t nv = type_sum_variant_count(types, id);
    if (nv == 0) {
        return nullptr;
    }
    uint64_t max_size = 0;
    uint64_t max_align = 1;
    for (uint32_t v = 0; v < nv; v++) {
        type_id_t vty = type_sum_variant_type(types, id, v);
        if (vty == TYPE_UNIT) {
            continue;
        }
        LLVMTypeRef vt = resolve_sum_variant_llvm_type(ctx, types, shapes, nshapes, vty);
        if (vt == nullptr) {
            return nullptr;
        }
        uint64_t vs = 0, va = 1;
        lg_llvm_type_size_align(vt, &vs, &va);
        if (vs > max_size) max_size = vs;
        if (va > max_align) max_align = va;
    }
    LLVMTypeRef elem_ty = max_align >= 8 ? LLVMInt64TypeInContext(ctx)
                        : max_align >= 4 ? LLVMInt32TypeInContext(ctx)
                        : max_align >= 2 ? LLVMInt16TypeInContext(ctx)
                                         : LLVMInt8TypeInContext(ctx);
    uint64_t count = (max_size + max_align - 1) / max_align;
    LLVMTypeRef fields[2] = {LLVMInt8TypeInContext(ctx), LLVMArrayType2(elem_ty, count)};
    return LLVMStructTypeInContext(ctx, fields, 2, /*Packed=*/0);
}

LLVMTypeRef lg_llvm_type_of_raw(LLVMContextRef ctx, const type_table_t *types,
                                   const shape_info_array_t *shapes, type_id_t id) {
    switch (id) {
    case TYPE_UNIT:
        return LLVMVoidTypeInContext(ctx);
    case TYPE_BOOL:
        return LLVMInt1TypeInContext(ctx);
    case TYPE_I8:
    case TYPE_UI8:
        return LLVMInt8TypeInContext(ctx);
    case TYPE_I16:
    case TYPE_UI16:
        return LLVMInt16TypeInContext(ctx);
    case TYPE_I32:
    case TYPE_UI32:
        return LLVMInt32TypeInContext(ctx);
    case TYPE_I64:
    case TYPE_UI64:
        return LLVMInt64TypeInContext(ctx);
    case TYPE_F32:
        return LLVMFloatTypeInContext(ctx);
    case TYPE_F64:
        return LLVMDoubleTypeInContext(ctx);
    case TYPE_STR:
        return lg_llvm_str_type(ctx);
    default: {
        const type_t *t = type_get(types, id);
        if (t != nullptr && (t->kind == TYPE_KIND_FN || t->kind == TYPE_KIND_LIST)) {
            /* Lists and non-capturing function placeholders use opaque ptr ABI. */
            return LLVMPointerTypeInContext(ctx, 0);
        }
        if (t != nullptr && t->kind == TYPE_KIND_CLOSURE) {
            /* Erased closures use `{ ptr fn_ptr, ptr env }`. */
            return lg_llvm_closure_type(ctx);
        }
        if (t != nullptr && (t->kind == TYPE_KIND_RESULT || t->kind == TYPE_KIND_UNION)) {
            return lg_llvm_sum_type_of_raw(ctx, types, shapes, 0, id);
        }
        if (t != nullptr && t->kind == TYPE_KIND_SHAPE && shapes != nullptr &&
            t->shape_id < shapes->len) {
            char sname[32];
            snprintf(sname, sizeof sname, "xo.shape.%" PRIu32, t->shape_id);
            return LLVMGetTypeByName2(ctx, sname);
        }
        return nullptr;
    }
    }
}

LLVMTypeRef lg_llvm_type_of(gen_t *g, type_id_t id) {
    node_id_t fn_node = type_fn_node(g->ir->types, id);
    if (fn_node != NODE_NONE && g->ir->cap_fn_nodes != nullptr) {
        for (uint32_t i = 0; i < g->ir->n_cap_fn_nodes; i++) {
            if (g->ir->cap_fn_nodes[i] == fn_node) {
                return lg_llvm_closure_type(g->ctx);
            }
        }
    }
    LLVMTypeRef t = lg_llvm_type_of_raw(g->ctx, g->ir->types, g->ir->shapes, id);
    if (t == nullptr) {
        lg_fail(g, "cannot lower type id %" PRIu32, id);
    }
    return t;
}

LLVMValueRef lg_get_trap(gen_t *g) {
    if (g->trap_fn == nullptr) {
        g->trap_ty = LLVMFunctionType(LLVMVoidTypeInContext(g->ctx), nullptr, 0, 0);
        g->trap_fn = LLVMAddFunction(g->mod, "llvm.trap", g->trap_ty);
    }
    return g->trap_fn;
}

void lg_emit_trap_if(gen_t *g, LLVMValueRef cond, const char *reason) {
    LLVMBasicBlockRef trap_bb = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, reason);
    LLVMBasicBlockRef cont_bb = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, "ok");
    LLVMBuildCondBr(g->builder, cond, trap_bb, cont_bb);

    LLVMPositionBuilderAtEnd(g->builder, trap_bb);
    LLVMValueRef trap = lg_get_trap(g);
    LLVMBuildCall2(g->builder, g->trap_ty, trap, nullptr, 0, "");
    LLVMBuildUnreachable(g->builder);

    LLVMPositionBuilderAtEnd(g->builder, cont_bb);
}

LLVMValueRef lg_get_rt_helper(LLVMModuleRef mod, LLVMContextRef ctx, const char *name,
                                  LLVMTypeRef *params, unsigned nparams, LLVMTypeRef *ty_out) {
    LLVMValueRef fn = LLVMGetNamedFunction(mod, name);
    LLVMTypeRef fn_ty = LLVMFunctionType(LLVMVoidTypeInContext(ctx), params, nparams, 0);
    if (fn == nullptr) {
        fn = LLVMAddFunction(mod, name, fn_ty);
    }
    *ty_out = fn_ty;
    return fn;
}

LLVMValueRef lg_get_rt_fn(LLVMModuleRef mod, LLVMContextRef ctx, const char *name,
                              LLVMTypeRef ret_ty, LLVMTypeRef *params, unsigned nparams,
                              LLVMTypeRef *ty_out) {
    (void)ctx;
    LLVMValueRef fn = LLVMGetNamedFunction(mod, name);
    LLVMTypeRef fn_ty = LLVMFunctionType(ret_ty, params, nparams, 0);
    if (fn == nullptr) {
        fn = LLVMAddFunction(mod, name, fn_ty);
    }
    *ty_out = fn_ty;
    return fn;
}

/* Constant `{ ptr, i64, ptr null }` fat slice for string pool entry `str_id`. */
LLVMValueRef lg_get_str_const(gen_t *g, uint32_t str_id) {
    if (str_id >= g->ir->strings.len) {
        lg_fail(g, "string pool id %" PRIu32 " out of bounds", str_id);
        return nullptr;
    }
    if (g->str_vals[str_id] != nullptr) {
        return g->str_vals[str_id];
    }
    ir_str_t s = g->ir->strings.items[str_id];
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
    LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
    LLVMValueRef ptr_val = nullptr;
    if (s.len == 0) {
        ptr_val = LLVMConstNull(ptr_ty);
    } else {
        LLVMValueRef init =
            LLVMConstStringInContext(g->ctx, s.ptr, (unsigned)s.len, /*DontNullTerminate=*/1);
        LLVMTypeRef arr_ty = LLVMArrayType2(LLVMInt8TypeInContext(g->ctx), s.len);
        char name[32];
        snprintf(name, sizeof name, ".str.%" PRIu32, g->str_counter++);
        LLVMValueRef gv = LLVMAddGlobal(g->mod, arr_ty, name);
        LLVMSetInitializer(gv, init);
        LLVMSetGlobalConstant(gv, 1);
        LLVMSetLinkage(gv, LLVMPrivateLinkage);
        LLVMSetUnnamedAddress(gv, LLVMGlobalUnnamedAddr);
        ptr_val = gv;
    }
    LLVMValueRef parts[3] = {ptr_val, LLVMConstInt(i64_ty, s.len, 0), LLVMConstNull(ptr_ty)};
    g->str_vals[str_id] = LLVMConstStructInContext(g->ctx, parts, 3, /*Packed=*/0);
    return g->str_vals[str_id];
}

/* ---- Recursive RC retain/release helpers (raw, reusable in main wrapper & drop fns) ---- */

static bool is_capturing_fn_type_raw(const type_table_t *types,
                                     const node_id_t *cap_fn_nodes,
                                     uint32_t n_cap_fn_nodes, type_id_t tid) {
    node_id_t fn_node = type_fn_node(types, tid);
    if (fn_node == NODE_NONE || cap_fn_nodes == nullptr) {
        return false;
    }
    for (uint32_t i = 0; i < n_cap_fn_nodes; i++) {
        if (cap_fn_nodes[i] == fn_node) {
            return true;
        }
    }
    return false;
}

bool lg_type_is_rc_cap_raw(const type_table_t *types, const shape_info_array_t *shapes,
                           type_id_t *const *sft, const node_id_t *cap_fn_nodes,
                           uint32_t n_cap_fn_nodes, type_id_t tid, uint32_t depth) {
    if (depth > 64) {
        return false;
    }
    if (tid == TYPE_STR || type_is_list(types, tid) || type_is_closure(types, tid) ||
        is_capturing_fn_type_raw(types, cap_fn_nodes, n_cap_fn_nodes, tid)) {
        return true;
    }
    if (type_is_shape(types, tid) && shapes != nullptr && sft != nullptr) {
        shape_id_t sid = type_shape_id(types, tid);
        if (sid < shapes->len && sft[sid] != nullptr) {
            const shape_info_t *sh = &shapes->items[sid];
            for (uint32_t f = 0; f < sh->nfields; f++) {
                if (lg_type_is_rc_cap_raw(types, shapes, sft, cap_fn_nodes, n_cap_fn_nodes,
                                          sft[sid][f], depth + 1)) {
                    return true;
                }
            }
        }
    }
    if (type_is_sum(types, tid)) {
        uint32_t nv = type_sum_variant_count(types, tid);
        for (uint32_t v = 0; v < nv; v++) {
            if (lg_type_is_rc_cap_raw(types, shapes, sft, cap_fn_nodes, n_cap_fn_nodes,
                                      type_sum_variant_type(types, tid, v), depth + 1)) {
                return true;
            }
        }
    }
    return false;
}

/* Emits internal `xo.union.{retain,release}.<tid>` switching on active tag. */
static LLVMValueRef get_sum_rc_fn(LLVMContextRef ctx, LLVMModuleRef mod,
                                  const type_table_t *types, const shape_info_array_t *shapes,
                                  type_id_t *const *sft, const node_id_t *cap_fn_nodes,
                                  uint32_t n_cap_fn_nodes, type_id_t sum_ty, bool is_retain) {
    char fname[64];
    snprintf(fname, sizeof fname, "xo.union.%s.%" PRIu32,
             is_retain ? "retain" : "release", sum_ty);
    LLVMValueRef existing = LLVMGetNamedFunction(mod, fname);
    if (existing != nullptr) {
        return existing;
    }
    LLVMTypeRef sum_llvm = lg_llvm_type_of_raw(ctx, types, shapes, sum_ty);
    if (sum_llvm == nullptr) {
        return nullptr;
    }
    LLVMTypeRef fn_ty = LLVMFunctionType(LLVMVoidTypeInContext(ctx), &sum_llvm, 1, 0);
    LLVMValueRef fn = LLVMAddFunction(mod, fname, fn_ty);
    LLVMSetLinkage(fn, LLVMInternalLinkage);

    LLVMBuilderRef b = LLVMCreateBuilderInContext(ctx);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(ctx, fn, "entry");
    LLVMBasicBlockRef done = LLVMAppendBasicBlockInContext(ctx, fn, "done");
    LLVMPositionBuilderAtEnd(b, entry);
    LLVMValueRef val = LLVMGetParam(fn, 0);
    LLVMValueRef slot = LLVMBuildAlloca(b, sum_llvm, "sum");
    LLVMBuildStore(b, val, slot);
    LLVMValueRef tag = LLVMBuildExtractValue(b, val, 0, "tag");
    LLVMValueRef pay_ptr = LLVMBuildStructGEP2(b, sum_llvm, slot, 1, "payp");

    uint32_t nv = type_sum_variant_count(types, sum_ty);
    uint32_t nrc = 0;
    for (uint32_t v = 0; v < nv; v++) {
        type_id_t vty = type_sum_variant_type(types, sum_ty, v);
        if (lg_type_is_rc_cap_raw(types, shapes, sft, cap_fn_nodes, n_cap_fn_nodes, vty, 0)) {
            nrc++;
        }
    }
    LLVMValueRef sw = LLVMBuildSwitch(b, tag, done, nrc);
    LLVMTypeRef i8_ty = LLVMInt8TypeInContext(ctx);
    for (uint32_t v = 0; v < nv; v++) {
        type_id_t vty = type_sum_variant_type(types, sum_ty, v);
        if (!lg_type_is_rc_cap_raw(types, shapes, sft, cap_fn_nodes, n_cap_fn_nodes, vty, 0)) {
            continue;
        }
        LLVMBasicBlockRef vbb = LLVMAppendBasicBlockInContext(ctx, fn, "vrc");
        LLVMAddCase(sw, LLVMConstInt(i8_ty, v, 0), vbb);
        LLVMPositionBuilderAtEnd(b, vbb);
        LLVMTypeRef vllvm = lg_llvm_type_of_raw(ctx, types, shapes, vty);
        LLVMValueRef pval = LLVMBuildLoad2(b, vllvm, pay_ptr, "pval");
        lg_emit_rc_op_raw(ctx, mod, b, types, shapes, sft, cap_fn_nodes, n_cap_fn_nodes,
                          vty, pval, is_retain);
        LLVMBuildBr(b, done);
    }
    LLVMPositionBuilderAtEnd(b, done);
    LLVMBuildRetVoid(b);
    LLVMDisposeBuilder(b);
    return fn;
}

void lg_emit_rc_op_raw(LLVMContextRef ctx, LLVMModuleRef mod, LLVMBuilderRef builder,
                       const type_table_t *types, const shape_info_array_t *shapes,
                       type_id_t *const *sft, const node_id_t *cap_fn_nodes,
                       uint32_t n_cap_fn_nodes, type_id_t ty, LLVMValueRef val,
                       bool is_retain) {
    const char *fn_name = is_retain ? "xo_rc_retain" : "xo_rc_release";
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(ctx, 0);
    if (ty == TYPE_STR) {
        LLVMValueRef owner = LLVMBuildExtractValue(builder, val, 2, "owner");
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef fn = lg_get_rt_helper(mod, ctx, fn_name, &ptr_ty, 1, &fn_ty);
        llvmgen_emit_rc_update(ctx, mod, builder, owner, is_retain, fn, fn_ty);
        return;
    }
    if (type_is_closure(types, ty) ||
        is_capturing_fn_type_raw(types, cap_fn_nodes, n_cap_fn_nodes, ty)) {
        LLVMValueRef env = LLVMBuildExtractValue(builder, val, 1, "cenv");
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef fn = lg_get_rt_helper(mod, ctx, fn_name, &ptr_ty, 1, &fn_ty);
        llvmgen_emit_rc_update(ctx, mod, builder, env, is_retain, fn, fn_ty);
        return;
    }
    if (type_is_list(types, ty)) {
        LLVMBasicBlockRef cur_bb = LLVMGetInsertBlock(builder);
        LLVMValueRef cur_fn = LLVMGetBasicBlockParent(cur_bb);
        LLVMValueRef is_null = LLVMBuildICmp(builder, LLVMIntEQ, val, LLVMConstNull(ptr_ty),
                                             "lisnull");
        LLVMBasicBlockRef act_bb = LLVMAppendBasicBlockInContext(ctx, cur_fn, "rc.act");
        LLVMBasicBlockRef end_bb = LLVMAppendBasicBlockInContext(ctx, cur_fn, "rc.end");
        LLVMBuildCondBr(builder, is_null, end_bb, act_bb);

        LLVMPositionBuilderAtEnd(builder, act_bb);
        LLVMTypeRef hdr_ty = lg_llvm_list_header_type(ctx);
        LLVMValueRef owner_ptr = LLVMBuildStructGEP2(builder, hdr_ty, val, 3, "lownerp");
        LLVMValueRef owner = LLVMBuildLoad2(builder, ptr_ty, owner_ptr, "lowner");
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef fn = lg_get_rt_helper(mod, ctx, fn_name, &ptr_ty, 1, &fn_ty);
        llvmgen_emit_rc_update(ctx, mod, builder, owner, is_retain, fn, fn_ty);
        LLVMBuildBr(builder, end_bb);

        LLVMPositionBuilderAtEnd(builder, end_bb);
        return;
    }
    if (type_is_sum(types, ty)) {
        LLVMValueRef rcfn = get_sum_rc_fn(ctx, mod, types, shapes, sft, cap_fn_nodes,
                                          n_cap_fn_nodes, ty, is_retain);
        if (rcfn != nullptr) {
            LLVMBuildCall2(builder, LLVMGlobalGetValueType(rcfn), rcfn, &val, 1, "");
        }
        return;
    }
    if (type_is_shape(types, ty) && shapes != nullptr && sft != nullptr) {
        shape_id_t sid = type_shape_id(types, ty);
        if (sid < shapes->len && sft[sid] != nullptr) {
            const shape_info_t *sh = &shapes->items[sid];
            for (uint32_t f = 0; f < sh->nfields; f++) {
                type_id_t fty = sft[sid][f];
                if (lg_type_is_rc_cap_raw(types, shapes, sft, cap_fn_nodes, n_cap_fn_nodes, fty, 0)) {
                    LLVMValueRef fv = LLVMBuildExtractValue(builder, val, f, "rcfld");
                    lg_emit_rc_op_raw(ctx, mod, builder, types, shapes, sft, cap_fn_nodes,
                                      n_cap_fn_nodes, fty, fv, is_retain);
                }
            }
        }
    }
}

/* Emits (once) `internal void @xo.list.drop.<list_ty>(ptr %payload)` for RC lists. */
LLVMValueRef lg_get_list_drop_fn(gen_t *g, type_id_t list_ty) {
    type_id_t elem_ty = type_list_elem(g->ir->types, list_ty);
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
    if (!lg_type_is_rc_cap_raw(g->ir->types, g->ir->shapes, g->ir->shape_field_types,
                               g->ir->cap_fn_nodes, g->ir->n_cap_fn_nodes, elem_ty, 0)) {
        LLVMTypeRef fn_ty = nullptr;
        return lg_get_rt_helper(g->mod, g->ctx, "xo_list_drop_plain", &ptr_ty, 1, &fn_ty);
    }

    char dname[48];
    snprintf(dname, sizeof dname, "xo.list.drop.%" PRIu32, list_ty);
    LLVMValueRef existing = LLVMGetNamedFunction(g->mod, dname);
    if (existing != nullptr) {
        return existing;
    }

    LLVMTypeRef elem_llvm_ty = lg_llvm_type_of(g, elem_ty);
    LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
    LLVMTypeRef hdr_ty = lg_llvm_list_header_type(g->ctx);
    LLVMTypeRef dfn_ty = LLVMFunctionType(LLVMVoidTypeInContext(g->ctx), &ptr_ty, 1, 0);
    LLVMValueRef dfn = LLVMAddFunction(g->mod, dname, dfn_ty);
    LLVMSetLinkage(dfn, LLVMInternalLinkage);

    LLVMBuilderRef b = LLVMCreateBuilderInContext(g->ctx);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(g->ctx, dfn, "entry");
    LLVMBasicBlockRef cond = LLVMAppendBasicBlockInContext(g->ctx, dfn, "cond");
    LLVMBasicBlockRef body = LLVMAppendBasicBlockInContext(g->ctx, dfn, "body");
    LLVMBasicBlockRef done = LLVMAppendBasicBlockInContext(g->ctx, dfn, "done");

    LLVMPositionBuilderAtEnd(b, entry);
    LLVMValueRef list_ptr = LLVMGetParam(dfn, 0);
    LLVMValueRef data = LLVMBuildLoad2(b, ptr_ty, LLVMBuildStructGEP2(b, hdr_ty, list_ptr, 0, "dp"),
                                       "data");
    LLVMValueRef len = LLVMBuildLoad2(b, i64_ty, LLVMBuildStructGEP2(b, hdr_ty, list_ptr, 1, "lp"),
                                      "len");
    LLVMValueRef idx_slot = LLVMBuildAlloca(b, i64_ty, "i");
    LLVMBuildStore(b, LLVMConstInt(i64_ty, 0, 0), idx_slot);
    LLVMBuildBr(b, cond);

    LLVMPositionBuilderAtEnd(b, cond);
    LLVMValueRef cur_i = LLVMBuildLoad2(b, i64_ty, idx_slot, "ci");
    LLVMValueRef lt = LLVMBuildICmp(b, LLVMIntSLT, cur_i, len, "lt");
    LLVMBuildCondBr(b, lt, body, done);

    LLVMPositionBuilderAtEnd(b, body);
    LLVMValueRef ep = LLVMBuildGEP2(b, elem_llvm_ty, data, &cur_i, 1, "ep");
    LLVMValueRef ev = LLVMBuildLoad2(b, elem_llvm_ty, ep, "ev");
    lg_emit_rc_op_raw(g->ctx, g->mod, b, g->ir->types, g->ir->shapes, g->ir->shape_field_types,
                      g->ir->cap_fn_nodes, g->ir->n_cap_fn_nodes, elem_ty, ev, false);
    LLVMValueRef next_i = LLVMBuildAdd(b, cur_i, LLVMConstInt(i64_ty, 1, 0), "ni");
    LLVMBuildStore(b, next_i, idx_slot);
    LLVMBuildBr(b, cond);

    LLVMPositionBuilderAtEnd(b, done);
    LLVMTypeRef free_ty = nullptr;
    LLVMValueRef free_fn = lg_get_rt_helper(g->mod, g->ctx, "xo_list_free_data", &ptr_ty, 1, &free_ty);
    LLVMValueRef fargs[1] = {data};
    LLVMBuildCall2(b, free_ty, free_fn, fargs, 1, "");
    LLVMBuildRetVoid(b);
    LLVMDisposeBuilder(b);
    return dfn;
}

/* Builds the LLVM struct type holding a capturing closure's environment payload. */
LLVMTypeRef lg_build_env_type(gen_t *g, const ir_fn_t *target) {
    if (target->ncaptures == 0) {
        return LLVMStructTypeInContext(g->ctx, nullptr, 0, /*Packed=*/0);
    }
    LLVMTypeRef *ftys = arena_alloc(g->arena, target->ncaptures * sizeof *ftys);
    if (ftys == nullptr) {
        g->oom = true;
        return nullptr;
    }
    for (uint32_t c = 0; c < target->ncaptures; c++) {
        type_id_t cty = target->slots.items[target->captures[c]].type;
        ftys[c] = lg_llvm_type_of(g, cty);
        if (ftys[c] == nullptr) {
            return nullptr;
        }
    }
    return LLVMStructTypeInContext(g->ctx, ftys, target->ncaptures, /*Packed=*/0);
}

/*
 * Returns `internal void @xo.env.drop.<target_id>(ptr %env)` when any captured
 * slot of `target` is RC-capable, or `ptr null` otherwise.
 */
LLVMValueRef lg_get_env_drop_fn(gen_t *g, uint32_t target_id) {
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
    const ir_fn_t *target = &g->ir->fns.items[target_id];
    bool any_rc = false;
    for (uint32_t c = 0; c < target->ncaptures; c++) {
        type_id_t cty = target->slots.items[target->captures[c]].type;
        if (lg_type_is_rc_cap_raw(g->ir->types, g->ir->shapes, g->ir->shape_field_types,
                                  g->ir->cap_fn_nodes, g->ir->n_cap_fn_nodes, cty, 0)) {
            any_rc = true;
            break;
        }
    }
    if (!any_rc) {
        return LLVMConstNull(ptr_ty);
    }

    char dname[48];
    snprintf(dname, sizeof dname, "xo.env.drop.%" PRIu32, target_id);
    LLVMValueRef existing = LLVMGetNamedFunction(g->mod, dname);
    if (existing != nullptr) {
        return existing;
    }

    LLVMTypeRef env_ty = lg_build_env_type(g, target);
    if (env_ty == nullptr) {
        return nullptr;
    }
    LLVMTypeRef dfn_ty = LLVMFunctionType(LLVMVoidTypeInContext(g->ctx), &ptr_ty, 1, 0);
    LLVMValueRef dfn = LLVMAddFunction(g->mod, dname, dfn_ty);
    LLVMSetLinkage(dfn, LLVMInternalLinkage);

    LLVMBuilderRef b = LLVMCreateBuilderInContext(g->ctx);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(g->ctx, dfn, "entry");
    LLVMPositionBuilderAtEnd(b, entry);
    LLVMValueRef env_ptr = LLVMGetParam(dfn, 0);
    for (uint32_t c = 0; c < target->ncaptures; c++) {
        type_id_t cty = target->slots.items[target->captures[c]].type;
        if (!lg_type_is_rc_cap_raw(g->ir->types, g->ir->shapes, g->ir->shape_field_types,
                                   g->ir->cap_fn_nodes, g->ir->n_cap_fn_nodes, cty, 0)) {
            continue;
        }
        LLVMTypeRef fty = lg_llvm_type_of(g, cty);
        LLVMValueRef fp = LLVMBuildStructGEP2(b, env_ty, env_ptr, c, "ecp");
        LLVMValueRef fv = LLVMBuildLoad2(b, fty, fp, "ecv");
        lg_emit_rc_op_raw(g->ctx, g->mod, b, g->ir->types, g->ir->shapes, g->ir->shape_field_types,
                          g->ir->cap_fn_nodes, g->ir->n_cap_fn_nodes, cty, fv, false);
    }
    LLVMBuildRetVoid(b);
    LLVMDisposeBuilder(b);
    return dfn;
}

/*
 * Emits (once) an internal erased-callable thunk
 * `R (ptr %env, P1..Pn)` forwarding to `target_id`.
 *
 * - Direct mode calls `xo.h.<target_hex>` (or `xo.<id>` in whole-module mode).
 * - Hot-swap mode atomically loads `@xo.slot.<target_slot>` with `acquire`
 *   ordering so closures created before a live reload dispatch to swapped code.
 * - For RC-capable parameters where `!target->param_borrowed[p]`, the thunk
 *   retains the caller's borrowed argument once so the callee owns it.
 */
LLVMValueRef lg_get_closure_thunk(gen_t *g, uint32_t target_id, type_id_t closure_ty) {
    (void)closure_ty;
    const ir_fn_t *target = &g->ir->fns.items[target_id];
    char tname[96];
    if (g->per_fn_mode) {
        char sym[70];
        llvmgen_fn_symbol(g->fn_hashes[target_id], sym);
        snprintf(tname, sizeof tname, "xo.thunk.%s", sym);
    } else {
        snprintf(tname, sizeof tname, "xo.thunk.%" PRIu32, target_id);
    }
    LLVMValueRef existing = LLVMGetNamedFunction(g->mod, tname);
    if (existing != nullptr) {
        return existing;
    }

    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
    LLVMTypeRef ret_ty = lg_llvm_type_of(g, target->return_type);
    if (ret_ty == nullptr) {
        return nullptr;
    }
    unsigned total_params = 1u + target->nparams;
    LLVMTypeRef *ptys = arena_alloc(g->arena, total_params * sizeof *ptys);
    if (ptys == nullptr) {
        g->oom = true;
        return nullptr;
    }
    ptys[0] = ptr_ty;
    for (uint32_t p = 0; p < target->nparams; p++) {
        ptys[1 + p] = lg_llvm_type_of(g, target->slots.items[target->params[p]].type);
        if (ptys[1 + p] == nullptr) {
            return nullptr;
        }
    }
    LLVMTypeRef thunk_ty = LLVMFunctionType(ret_ty, ptys, total_params, 0);
    LLVMValueRef thunk = LLVMAddFunction(g->mod, tname, thunk_ty);
    LLVMSetLinkage(thunk, LLVMInternalLinkage);

    LLVMBuilderRef b = LLVMCreateBuilderInContext(g->ctx);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(g->ctx, thunk, "entry");
    LLVMPositionBuilderAtEnd(b, entry);

    unsigned callee_nargs = target->nparams + (target->ncaptures > 0 ? 1u : 0u);
    LLVMValueRef *cargs = callee_nargs > 0
                              ? arena_alloc(g->arena, callee_nargs * sizeof *cargs)
                              : nullptr;
    if (callee_nargs > 0 && cargs == nullptr) {
        LLVMDisposeBuilder(b);
        g->oom = true;
        return nullptr;
    }
    unsigned base = 0;
    if (target->ncaptures > 0) {
        cargs[0] = LLVMGetParam(thunk, 0);
        base = 1;
    }
    for (uint32_t p = 0; p < target->nparams; p++) {
        LLVMValueRef av = LLVMGetParam(thunk, 1 + p);
        type_id_t pty = target->slots.items[target->params[p]].type;
        bool borrowed = target->param_borrowed != nullptr && target->param_borrowed[p];
        if (!borrowed && lg_type_is_rc_cap_raw(g->ir->types, g->ir->shapes,
                                               g->ir->shape_field_types, g->ir->cap_fn_nodes,
                                               g->ir->n_cap_fn_nodes, pty, 0)) {
            lg_emit_rc_op_raw(g->ctx, g->mod, b, g->ir->types, g->ir->shapes,
                              g->ir->shape_field_types, g->ir->cap_fn_nodes,
                              g->ir->n_cap_fn_nodes, pty, av, true);
        }
        cargs[base + p] = av;
    }

    LLVMTypeRef callee_ty = lg_build_fn_type(g, target);
    if (callee_ty == nullptr) {
        LLVMDisposeBuilder(b);
        return nullptr;
    }
    LLVMValueRef call_val = nullptr;
    const char *cname = target->return_type == TYPE_UNIT ? "" : "tres";
    if (g->hotswap_mode) {
        uint32_t slot_id = g->fn_slots[target_id];
        char slot_name[32];
        snprintf(slot_name, sizeof slot_name, "xo.slot.%" PRIu32, slot_id);
        LLVMValueRef slot_gv = LLVMGetNamedGlobal(g->mod, slot_name);
        if (slot_gv == nullptr) {
            slot_gv = LLVMAddGlobal(g->mod, ptr_ty, slot_name);
            LLVMSetLinkage(slot_gv, LLVMExternalLinkage);
        }
        LLVMValueRef fp = LLVMBuildLoad2(b, ptr_ty, slot_gv, "tslotfn");
        LLVMSetOrdering(fp, LLVMAtomicOrderingAcquire);
        LLVMSetAlignment(fp, (unsigned)sizeof(void *));
        call_val = LLVMBuildCall2(b, callee_ty, fp, cargs, callee_nargs, cname);
    } else {
        if (!lg_declare_fn(g, target)) {
            LLVMDisposeBuilder(b);
            return nullptr;
        }
        call_val = LLVMBuildCall2(b, callee_ty, g->fn_vals[target_id], cargs, callee_nargs, cname);
    }
    if (target->return_type == TYPE_UNIT) {
        LLVMBuildRetVoid(b);
    } else {
        LLVMBuildRet(b, call_val);
    }
    LLVMDisposeBuilder(b);
    return thunk;
}

/* ---- Target data layout & region helpers ---- */

LLVMValueRef lg_find_region_alloca(const gen_t *g, uint32_t scope_id) {
    for (size_t i = 0; i < g->region_ids.len; i++) {
        if (g->region_ids.items[i] == scope_id) {
            return g->region_allocas.items[i];
        }
    }
    return nullptr;
}

LLVMTargetDataRef lg_get_alloc_datalayout(gen_t *g) {
    if (g->alloc_dl != nullptr) {
        return g->alloc_dl;
    }
    LLVMInitializeNativeTarget();
    char *triple = LLVMGetDefaultTargetTriple();
    char *cpu = LLVMGetHostCPUName();
    char *features = LLVMGetHostCPUFeatures();
    LLVMTargetRef target = nullptr;
    char *msg = nullptr;
    if (LLVMGetTargetFromTriple(triple, &target, &msg) != 0) {
        lg_fail(g, "failed to get target for layout '%s': %s", triple,
             msg != nullptr ? msg : "unknown error");
        if (msg != nullptr) {
            LLVMDisposeMessage(msg);
        }
        LLVMDisposeMessage(features);
        LLVMDisposeMessage(cpu);
        LLVMDisposeMessage(triple);
        return nullptr;
    }
    if (msg != nullptr) {
        LLVMDisposeMessage(msg);
    }
    g->alloc_tm = LLVMCreateTargetMachine(target, triple, cpu, features,
                                          LLVMCodeGenLevelDefault, LLVMRelocPIC,
                                          LLVMCodeModelDefault);
    LLVMDisposeMessage(features);
    LLVMDisposeMessage(cpu);
    LLVMDisposeMessage(triple);
    if (g->alloc_tm == nullptr) {
        lg_fail(g, "failed to create target machine for layout");
        return nullptr;
    }
    g->alloc_dl = LLVMCreateTargetDataLayout(g->alloc_tm);
    return g->alloc_dl;
}

