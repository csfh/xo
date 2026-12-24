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
static_assert(XO_JOIN_FRAME_ABI_SIZE >= sizeof(xo_join_frame_t),
              "opaque LLVM join frame byte array must cover xo_join_frame_t");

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
    case TYPE_DURATION:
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

/* `{ ptr entries, ptr buckets, i64 len, i64 used, i64 entry_cap, i64 bucket_cap, i64 k0, i64 k1, ptr owner, ptr region }` matching `xo_map_t`. */
LLVMTypeRef lg_llvm_map_header_type(LLVMContextRef ctx) {
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(ctx, 0);
    LLVMTypeRef i64_ty = LLVMInt64TypeInContext(ctx);
    LLVMTypeRef fields[10] = {ptr_ty, ptr_ty, i64_ty, i64_ty, i64_ty,
                              i64_ty, i64_ty, i64_ty, ptr_ty, ptr_ty};
    return LLVMStructTypeInContext(ctx, fields, 10, /*Packed=*/0);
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

/* Resolves a type for sum-type or map layout using `shapes` when non-NULL, else `nshapes`. */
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
    if (type_is_tuple(types, id)) {
        const tuple_sig_t *ts = type_tuple_sig(types, id);
        if (ts == nullptr || ts->nelems == 0 || ts->nelems > 64) {
            return nullptr;
        }
        LLVMTypeRef fields[64];
        for (uint32_t i = 0; i < ts->nelems; i++) {
            fields[i] = resolve_sum_variant_llvm_type(ctx, types, shapes, nshapes, ts->elems[i]);
            if (fields[i] == nullptr) {
                return nullptr;
            }
        }
        return LLVMStructTypeInContext(ctx, fields, ts->nelems, 0);
    }
    return lg_llvm_type_of_raw(ctx, types, shapes, id);
}

lg_map_layout_t lg_compute_map_layout_raw(LLVMContextRef ctx, const type_table_t *types,
                                          const shape_info_array_t *shapes, uint32_t nshapes,
                                          type_id_t map_ty) {
    lg_map_layout_t l = {.key_sz = 8, .key_al = 8, .val_sz = 8, .val_al = 8};
    const map_sig_t *ms = type_map_sig(types, map_ty);
    if (ms != nullptr && ms->key != TYPE_NONE && !type_is_sentinel(ms->key) &&
        ms->key != TYPE_UNIT) {
        LLVMTypeRef kty = resolve_sum_variant_llvm_type(ctx, types, shapes, nshapes, ms->key);
        if (kty != nullptr) {
            lg_llvm_type_size_align(kty, &l.key_sz, &l.key_al);
        }
    }
    if (ms != nullptr && ms->val != TYPE_NONE && !type_is_sentinel(ms->val) &&
        ms->val != TYPE_UNIT) {
        LLVMTypeRef vty = resolve_sum_variant_llvm_type(ctx, types, shapes, nshapes, ms->val);
        if (vty != nullptr) {
            lg_llvm_type_size_align(vty, &l.val_sz, &l.val_al);
        }
    }
    if (l.key_al == 0) l.key_al = 1;
    if (l.val_al == 0) l.val_al = 1;
    l.entry_al = 8;
    if (l.key_al > l.entry_al) l.entry_al = l.key_al;
    if (l.val_al > l.entry_al) l.entry_al = l.val_al;
    l.key_off = (16 + l.key_al - 1) & ~(l.key_al - 1);
    l.val_off = (l.key_off + l.key_sz + l.val_al - 1) & ~(l.val_al - 1);
    l.entry_sz = (l.val_off + l.val_sz + l.entry_al - 1) & ~(l.entry_al - 1);
    return l;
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
    case TYPE_BYTES:
    case TYPE_LOCATOR:
        return lg_llvm_str_type(ctx);
    case TYPE_DURATION:
        return LLVMInt64TypeInContext(ctx);
    default: {
        const type_t *t = type_get(types, id);
        if (t != nullptr && (t->kind == TYPE_KIND_FN || t->kind == TYPE_KIND_LIST ||
                             t->kind == TYPE_KIND_MAP || t->kind == TYPE_KIND_TASK)) {
            /* Lists, maps, task handles, and non-capturing function placeholders use opaque ptr ABI. */
            return LLVMPointerTypeInContext(ctx, 0);
        }
        if (t != nullptr && t->kind == TYPE_KIND_NEVER) {
            return LLVMVoidTypeInContext(ctx);
        }
        if (t != nullptr && t->kind == TYPE_KIND_CLOSURE) {
            /* Erased closures use `{ ptr fn_ptr, ptr env }`. */
            return lg_llvm_closure_type(ctx);
        }
        if (t != nullptr && t->kind == TYPE_KIND_TUPLE) {
            const tuple_sig_t *ts = type_tuple_sig(types, id);
            if (ts == nullptr || ts->nelems == 0) {
                return nullptr;
            }
            LLVMTypeRef stack_elems[16];
            LLVMTypeRef *elems = ts->nelems <= 16
                                     ? stack_elems
                                     : malloc(ts->nelems * sizeof(LLVMTypeRef));
            if (elems == nullptr) {
                return nullptr;
            }
            for (uint32_t i = 0; i < ts->nelems; i++) {
                elems[i] = lg_llvm_type_of_raw(ctx, types, shapes, ts->elems[i]);
                if (elems[i] == nullptr) {
                    if (elems != stack_elems) free(elems);
                    return nullptr;
                }
            }
            LLVMTypeRef res = LLVMStructTypeInContext(ctx, elems, ts->nelems, 0);
            if (elems != stack_elems) free(elems);
            return res;
        }
        if (t != nullptr && (t->kind == TYPE_KIND_RESULT || t->kind == TYPE_KIND_OPTION ||
                             t->kind == TYPE_KIND_UNION)) {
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
    if (type_is_str_like(tid) || type_is_list(types, tid) || type_is_map(types, tid) ||
        type_is_closure(types, tid) || type_is_task(types, tid) ||
        is_capturing_fn_type_raw(types, cap_fn_nodes, n_cap_fn_nodes, tid)) {
        return true;
    }
    if (type_is_tuple(types, tid)) {
        const tuple_sig_t *ts = type_tuple_sig(types, tid);
        for (uint32_t i = 0; ts != nullptr && i < ts->nelems; i++) {
            if (lg_type_is_rc_cap_raw(types, shapes, sft, cap_fn_nodes, n_cap_fn_nodes,
                                      ts->elems[i], depth + 1)) {
                return true;
            }
        }
        return false;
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
    if (type_is_str_like(ty)) {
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
    if (type_is_task(types, ty)) {
        /* A task handle pointer is itself the RC payload pointer. */
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef fn = lg_get_rt_helper(mod, ctx, fn_name, &ptr_ty, 1, &fn_ty);
        llvmgen_emit_rc_update(ctx, mod, builder, val, is_retain, fn, fn_ty);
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
    if (type_is_map(types, ty)) {
        LLVMBasicBlockRef cur_bb = LLVMGetInsertBlock(builder);
        LLVMValueRef cur_fn = LLVMGetBasicBlockParent(cur_bb);
        LLVMValueRef is_null = LLVMBuildICmp(builder, LLVMIntEQ, val, LLVMConstNull(ptr_ty),
                                             "misnull");
        LLVMBasicBlockRef act_bb = LLVMAppendBasicBlockInContext(ctx, cur_fn, "mrc.act");
        LLVMBasicBlockRef end_bb = LLVMAppendBasicBlockInContext(ctx, cur_fn, "mrc.end");
        LLVMBuildCondBr(builder, is_null, end_bb, act_bb);

        LLVMPositionBuilderAtEnd(builder, act_bb);
        LLVMTypeRef mhdr_ty = lg_llvm_map_header_type(ctx);
        LLVMValueRef owner_ptr = LLVMBuildStructGEP2(builder, mhdr_ty, val, 8, "mownerp");
        LLVMValueRef owner = LLVMBuildLoad2(builder, ptr_ty, owner_ptr, "mowner");
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef fn = lg_get_rt_helper(mod, ctx, fn_name, &ptr_ty, 1, &fn_ty);
        llvmgen_emit_rc_update(ctx, mod, builder, owner, is_retain, fn, fn_ty);
        LLVMBuildBr(builder, end_bb);

        LLVMPositionBuilderAtEnd(builder, end_bb);
        return;
    }
    if (type_is_tuple(types, ty)) {
        const tuple_sig_t *ts = type_tuple_sig(types, ty);
        for (uint32_t i = 0; ts != nullptr && i < ts->nelems; i++) {
            type_id_t ety = ts->elems[i];
            if (lg_type_is_rc_cap_raw(types, shapes, sft, cap_fn_nodes, n_cap_fn_nodes, ety, 0)) {
                LLVMValueRef ev = LLVMBuildExtractValue(builder, val, i, "rctup");
                lg_emit_rc_op_raw(ctx, mod, builder, types, shapes, sft, cap_fn_nodes,
                                  n_cap_fn_nodes, ety, ev, is_retain);
            }
        }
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
        if (lg_passes_address(g, pty)) {
            LLVMValueRef at = LLVMBuildAlloca(b, lg_llvm_type_of(g, pty), "arg");
            LLVMBuildStore(b, av, at);
            av = at;
        }
        cargs[base + p] = av;
    }

    LLVMTypeRef callee_ty = lg_build_fn_type(g, target);
    if (callee_ty == nullptr) {
        LLVMDisposeBuilder(b);
        return nullptr;
    }
    LLVMValueRef call_val = nullptr;
    const char *cname =
        (target->return_type == TYPE_UNIT || target->return_type == TYPE_NEVER) ? "" : "tres";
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

/* ---- Task helpers: type hashing, value drop fns, runners, leaf decoding ---- */

static void hash_type_struct_rec(xo_blake3_t *h, const ir_module_t *mod, type_id_t tid,
                                 uint32_t depth) {
    if (depth > 64) {
        xo_blake3_u8(h, 0xFE);
        return;
    }
    if (type_is_list(mod->types, tid)) {
        xo_blake3_u8(h, 'L');
        hash_type_struct_rec(h, mod, type_list_elem(mod->types, tid), depth + 1);
        return;
    }
    if (type_is_shape(mod->types, tid)) {
        shape_id_t sid = type_shape_id(mod->types, tid);
        xo_blake3_u8(h, 'S');
        if (mod->shapes != nullptr && sid < mod->shapes->len) {
            const shape_info_t *sh = &mod->shapes->items[sid];
            xo_blake3_bytes(h, sh->name.ptr, sh->name.len);
            xo_blake3_u32(h, sh->nfields);
            for (uint32_t f = 0; f < sh->nfields; f++) {
                const shape_member_t *mem = &sh->members.items[f];
                xo_blake3_bytes(h, mem->name.ptr, mem->name.len);
                hash_type_struct_rec(h, mod, ir_field_type(mod, sid, f), depth + 1);
            }
        } else {
            xo_blake3_u32(h, sid);
        }
        return;
    }
    const type_t *t = type_get(mod->types, tid);
    if (t != nullptr && t->kind == TYPE_KIND_OPTION) {
        xo_blake3_u8(h, 'O');
        hash_type_struct_rec(h, mod, t->elem_type, depth + 1);
        return;
    }
    if (t != nullptr && t->kind == TYPE_KIND_TUPLE) {
        const tuple_sig_t *ts = type_tuple_sig(mod->types, tid);
        xo_blake3_u8(h, 'X');
        if (ts != nullptr) {
            xo_blake3_u32(h, ts->nelems);
            for (uint32_t i = 0; i < ts->nelems; i++) {
                hash_type_struct_rec(h, mod, ts->elems[i], depth + 1);
            }
        }
        return;
    }
    if (t != nullptr && t->kind == TYPE_KIND_MAP) {
        const map_sig_t *ms = type_map_sig(mod->types, tid);
        xo_blake3_u8(h, 'M');
        if (ms != nullptr) {
            hash_type_struct_rec(h, mod, ms->key, depth + 1);
            hash_type_struct_rec(h, mod, ms->val, depth + 1);
        }
        return;
    }
    if (t != nullptr && t->kind == TYPE_KIND_RESULT) {
        const result_sig_t *rs = type_result_sig(mod->types, tid);
        xo_blake3_u8(h, 'R');
        if (rs != nullptr) {
            hash_type_struct_rec(h, mod, rs->ok, depth + 1);
            hash_type_struct_rec(h, mod, rs->err, depth + 1);
        }
        return;
    }
    if (t != nullptr && t->kind == TYPE_KIND_UNION) {
        const union_sig_t *us = type_union_sig(mod->types, tid);
        xo_blake3_u8(h, 'U');
        if (us != nullptr) {
            xo_blake3_u32(h, us->nvariants);
            for (uint32_t v = 0; v < us->nvariants; v++) {
                hash_type_struct_rec(h, mod, us->variants[v], depth + 1);
            }
        }
        return;
    }
    if (t != nullptr && t->kind == TYPE_KIND_TASK) {
        const task_sig_t *ts = type_task_sig(mod->types, tid);
        xo_blake3_u8(h, 'T');
        if (ts != nullptr) {
            hash_type_struct_rec(h, mod, ts->ok, depth + 1);
            hash_type_struct_rec(h, mod, ts->err, depth + 1);
        }
        return;
    }
    if (t != nullptr && t->kind == TYPE_KIND_CLOSURE) {
        const closure_sig_t *cs = type_closure_sig(mod->types, tid);
        xo_blake3_u8(h, 'C');
        if (cs != nullptr) {
            xo_blake3_u32(h, cs->nparams);
            for (uint32_t p = 0; p < cs->nparams; p++) {
                hash_type_struct_rec(h, mod, cs->params[p], depth + 1);
            }
            hash_type_struct_rec(h, mod, cs->ret, depth + 1);
        }
        return;
    }
    if (t != nullptr && t->kind == TYPE_KIND_FN) {
        xo_blake3_u8(h, 'F');
        return;
    }
    if (t != nullptr && t->kind == TYPE_KIND_NEVER) {
        xo_blake3_u8(h, 'V');
        return;
    }
    xo_blake3_u8(h, 'P');
    xo_blake3_u32(h, tid);
}

/*
 * Computes a deterministic 64-bit structural hash of `tid` for runtime error
 * variant matching across cached `.o` files and hot-swap generations.
 * `TYPE_STR` always returns `XO_TYPE_HASH_STR` so synthesized
 * `"task failed: ..."` errors from `xo_task_frame_exit_task()` match directly.
 */
uint64_t lg_type_hash(const gen_t *g, type_id_t tid) {
    if (tid == TYPE_STR) {
        return XO_TYPE_HASH_STR;
    }
    xo_blake3_t h;
    xo_blake3_init(&h);
    xo_blake3_bytes(&h, "XO_TH_V1", 8);
    hash_type_struct_rec(&h, g->ir, tid, 0);
    uint8_t out[XO_BLAKE3_OUT_LEN];
    xo_blake3_final(&h, out);
    uint64_t val = 0;
    for (int i = 0; i < 8; i++) {
        val |= ((uint64_t)out[i]) << (i * 8);
    }
    if (val == 0 || val == XO_TYPE_HASH_STR) {
        val ^= UINT64_C(0x9e3779b97f4a7c15);
    }
    return val;
}

/* Computes maximum ABI byte size needed to hold a value (or leaf union variant) of `ty`. */
uint64_t lg_type_max_leaf_size(gen_t *g, type_id_t ty) {
    if (ty == TYPE_NONE || ty == TYPE_UNIT || ty == TYPE_NEVER || type_is_sentinel(ty)) {
        return 0;
    }
    LLVMTargetDataRef dl = lg_get_alloc_datalayout(g);
    if (dl == nullptr) {
        return 0;
    }
    if (type_is_union(g->ir->types, ty)) {
        const union_sig_t *us = type_union_sig(g->ir->types, ty);
        uint64_t best = 0;
        for (uint32_t v = 0; us != nullptr && v < us->nvariants; v++) {
            type_id_t vty = us->variants[v];
            if (vty == TYPE_UNIT || vty == TYPE_NEVER) {
                continue;
            }
            LLVMTypeRef vt = lg_llvm_type_of(g, vty);
            if (vt == nullptr) {
                return 0;
            }
            uint64_t sz = LLVMABISizeOfType(dl, vt);
            if (sz > best) {
                best = sz;
            }
        }
        return best;
    }
    LLVMTypeRef lt = lg_llvm_type_of(g, ty);
    return lt != nullptr ? LLVMABISizeOfType(dl, lt) : 0;
}

/*
 * Returns `internal void @xo.val.drop.<ty>(ptr %p)` releasing an RC-capable
 * value stored in memory (e.g. inside `xo_task_t`), or `ptr null` for POD types.
 */
LLVMValueRef lg_get_val_drop_fn(gen_t *g, type_id_t ty) {
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
    if (ty == TYPE_NONE || ty == TYPE_UNIT || ty == TYPE_NEVER ||
        !lg_type_is_rc_cap_raw(g->ir->types, g->ir->shapes, g->ir->shape_field_types,
                               g->ir->cap_fn_nodes, g->ir->n_cap_fn_nodes, ty, 0)) {
        return LLVMConstNull(ptr_ty);
    }
    char dname[48];
    snprintf(dname, sizeof dname, "xo.val.drop.%" PRIu32, ty);
    LLVMValueRef existing = LLVMGetNamedFunction(g->mod, dname);
    if (existing != nullptr) {
        return existing;
    }
    LLVMTypeRef val_ty = lg_llvm_type_of(g, ty);
    if (val_ty == nullptr) {
        return nullptr;
    }
    LLVMTypeRef dfn_ty = LLVMFunctionType(LLVMVoidTypeInContext(g->ctx), &ptr_ty, 1, 0);
    LLVMValueRef dfn = LLVMAddFunction(g->mod, dname, dfn_ty);
    LLVMSetLinkage(dfn, LLVMInternalLinkage);

    LLVMBuilderRef b = LLVMCreateBuilderInContext(g->ctx);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(g->ctx, dfn, "entry");
    LLVMPositionBuilderAtEnd(b, entry);
    LLVMValueRef ptr = LLVMGetParam(dfn, 0);
    LLVMValueRef v = LLVMBuildLoad2(b, val_ty, ptr, "dv");
    lg_emit_rc_op_raw(g->ctx, g->mod, b, g->ir->types, g->ir->shapes, g->ir->shape_field_types,
                      g->ir->cap_fn_nodes, g->ir->n_cap_fn_nodes, ty, v, false);
    LLVMBuildRetVoid(b);
    LLVMDisposeBuilder(b);
    return dfn;
}

/*
 * Returns `internal void @xo.val.retain.<ty>(ptr %p)` retaining an RC-capable
 * value stored in memory (e.g. when snapshotting map keys/values/entries),
 * or `ptr null` for POD types.
 */
LLVMValueRef lg_get_val_retain_fn(gen_t *g, type_id_t ty) {
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
    if (ty == TYPE_NONE || ty == TYPE_UNIT || ty == TYPE_NEVER ||
        !lg_type_is_rc_cap_raw(g->ir->types, g->ir->shapes, g->ir->shape_field_types,
                               g->ir->cap_fn_nodes, g->ir->n_cap_fn_nodes, ty, 0)) {
        return LLVMConstNull(ptr_ty);
    }
    char rname[48];
    snprintf(rname, sizeof rname, "xo.val.retain.%" PRIu32, ty);
    LLVMValueRef existing = LLVMGetNamedFunction(g->mod, rname);
    if (existing != nullptr) {
        return existing;
    }
    LLVMTypeRef val_ty = lg_llvm_type_of(g, ty);
    if (val_ty == nullptr) {
        return nullptr;
    }
    LLVMTypeRef rfn_ty = LLVMFunctionType(LLVMVoidTypeInContext(g->ctx), &ptr_ty, 1, 0);
    LLVMValueRef rfn = LLVMAddFunction(g->mod, rname, rfn_ty);
    LLVMSetLinkage(rfn, LLVMInternalLinkage);

    LLVMBuilderRef b = LLVMCreateBuilderInContext(g->ctx);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(g->ctx, rfn, "entry");
    LLVMPositionBuilderAtEnd(b, entry);
    LLVMValueRef ptr = LLVMGetParam(rfn, 0);
    LLVMValueRef v = LLVMBuildLoad2(b, val_ty, ptr, "rv");
    lg_emit_rc_op_raw(g->ctx, g->mod, b, g->ir->types, g->ir->shapes, g->ir->shape_field_types,
                      g->ir->cap_fn_nodes, g->ir->n_cap_fn_nodes, ty, v, true);
    LLVMBuildRetVoid(b);
    LLVMDisposeBuilder(b);
    return rfn;
}

/* Emits (once) `internal void @xo.map.drop.<map_ty>(ptr %payload)` for RC maps. */
LLVMValueRef lg_get_map_drop_fn(gen_t *g, type_id_t map_ty) {
    const map_sig_t *ms = type_map_sig(g->ir->types, map_ty);
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
    bool key_rc = ms != nullptr &&
                  lg_type_is_rc_cap_raw(g->ir->types, g->ir->shapes, g->ir->shape_field_types,
                                        g->ir->cap_fn_nodes, g->ir->n_cap_fn_nodes, ms->key, 0);
    bool val_rc = ms != nullptr &&
                  lg_type_is_rc_cap_raw(g->ir->types, g->ir->shapes, g->ir->shape_field_types,
                                        g->ir->cap_fn_nodes, g->ir->n_cap_fn_nodes, ms->val, 0);
    if (!key_rc && !val_rc) {
        LLVMTypeRef fn_ty = nullptr;
        return lg_get_rt_helper(g->mod, g->ctx, "xo_map_drop_plain", &ptr_ty, 1, &fn_ty);
    }

    char dname[48];
    snprintf(dname, sizeof dname, "xo.map.drop.%" PRIu32, map_ty);
    LLVMValueRef existing = LLVMGetNamedFunction(g->mod, dname);
    if (existing != nullptr) {
        return existing;
    }

    lg_map_layout_t ml = lg_compute_map_layout_raw(g->ctx, g->ir->types, g->ir->shapes, 0, map_ty);
    LLVMTypeRef i8_ty = LLVMInt8TypeInContext(g->ctx);
    LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
    LLVMTypeRef mhdr_ty = lg_llvm_map_header_type(g->ctx);
    LLVMTypeRef dfn_ty = LLVMFunctionType(LLVMVoidTypeInContext(g->ctx), &ptr_ty, 1, 0);
    LLVMValueRef dfn = LLVMAddFunction(g->mod, dname, dfn_ty);
    LLVMSetLinkage(dfn, LLVMInternalLinkage);

    LLVMBuilderRef b = LLVMCreateBuilderInContext(g->ctx);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(g->ctx, dfn, "entry");
    LLVMBasicBlockRef cond = LLVMAppendBasicBlockInContext(g->ctx, dfn, "cond");
    LLVMBasicBlockRef body = LLVMAppendBasicBlockInContext(g->ctx, dfn, "body");
    LLVMBasicBlockRef live = LLVMAppendBasicBlockInContext(g->ctx, dfn, "live");
    LLVMBasicBlockRef step = LLVMAppendBasicBlockInContext(g->ctx, dfn, "step");
    LLVMBasicBlockRef done = LLVMAppendBasicBlockInContext(g->ctx, dfn, "done");

    LLVMPositionBuilderAtEnd(b, entry);
    LLVMValueRef map_ptr = LLVMGetParam(dfn, 0);
    LLVMValueRef entries = LLVMBuildLoad2(
        b, ptr_ty, LLVMBuildStructGEP2(b, mhdr_ty, map_ptr, 0, "ep"), "entries");
    LLVMValueRef used = LLVMBuildLoad2(
        b, i64_ty, LLVMBuildStructGEP2(b, mhdr_ty, map_ptr, 3, "up"), "used");
    LLVMValueRef idx_slot = LLVMBuildAlloca(b, i64_ty, "i");
    LLVMBuildStore(b, LLVMConstInt(i64_ty, 0, 0), idx_slot);
    LLVMValueRef has_entries = LLVMBuildICmp(b, LLVMIntNE, entries, LLVMConstNull(ptr_ty), "hasent");
    LLVMBuildCondBr(b, has_entries, cond, done);

    LLVMPositionBuilderAtEnd(b, cond);
    LLVMValueRef cur_i = LLVMBuildLoad2(b, i64_ty, idx_slot, "ci");
    LLVMValueRef lt = LLVMBuildICmp(b, LLVMIntSLT, cur_i, used, "lt");
    LLVMBuildCondBr(b, lt, body, done);

    LLVMPositionBuilderAtEnd(b, body);
    LLVMValueRef base_off = LLVMBuildMul(b, cur_i, LLVMConstInt(i64_ty, ml.entry_sz, 0), "boff");
    LLVMValueRef alive_off = LLVMBuildAdd(b, base_off, LLVMConstInt(i64_ty, 8, 0), "aoff");
    LLVMValueRef alive_ptr = LLVMBuildGEP2(b, i8_ty, entries, &alive_off, 1, "aptr");
    LLVMValueRef alive = LLVMBuildLoad2(b, i8_ty, alive_ptr, "alive");
    LLVMValueRef is_live = LLVMBuildICmp(b, LLVMIntNE, alive, LLVMConstInt(i8_ty, 0, 0), "islive");
    LLVMBuildCondBr(b, is_live, live, step);

    LLVMPositionBuilderAtEnd(b, live);
    if (key_rc) {
        LLVMTypeRef klt = lg_llvm_type_of(g, ms->key);
        LLVMValueRef koff = LLVMBuildAdd(b, base_off, LLVMConstInt(i64_ty, ml.key_off, 0), "koff");
        LLVMValueRef kptr = LLVMBuildGEP2(b, i8_ty, entries, &koff, 1, "kptr");
        LLVMValueRef kv = LLVMBuildLoad2(b, klt, kptr, "kv");
        lg_emit_rc_op_raw(g->ctx, g->mod, b, g->ir->types, g->ir->shapes, g->ir->shape_field_types,
                          g->ir->cap_fn_nodes, g->ir->n_cap_fn_nodes, ms->key, kv, false);
    }
    if (val_rc) {
        LLVMTypeRef vlt = lg_llvm_type_of(g, ms->val);
        LLVMValueRef voff = LLVMBuildAdd(b, base_off, LLVMConstInt(i64_ty, ml.val_off, 0), "voff");
        LLVMValueRef vptr = LLVMBuildGEP2(b, i8_ty, entries, &voff, 1, "vptr");
        LLVMValueRef vv = LLVMBuildLoad2(b, vlt, vptr, "vv");
        lg_emit_rc_op_raw(g->ctx, g->mod, b, g->ir->types, g->ir->shapes, g->ir->shape_field_types,
                          g->ir->cap_fn_nodes, g->ir->n_cap_fn_nodes, ms->val, vv, false);
    }
    LLVMBuildBr(b, step);

    LLVMPositionBuilderAtEnd(b, step);
    LLVMBuildStore(b, LLVMBuildAdd(b, cur_i, LLVMConstInt(i64_ty, 1, 0), "ni"), idx_slot);
    LLVMBuildBr(b, cond);

    LLVMPositionBuilderAtEnd(b, done);
    LLVMTypeRef free_ty = nullptr;
    LLVMValueRef free_fn =
        lg_get_rt_helper(g->mod, g->ctx, "xo_map_free_buffers", &ptr_ty, 1, &free_ty);
    LLVMBuildCall2(b, free_ty, free_fn, &map_ptr, 1, "");
    LLVMBuildRetVoid(b);
    LLVMDisposeBuilder(b);
    return dfn;
}

static bool lg_is_printable_type(const ir_module_t *mod, type_id_t ty, uint32_t depth) {
    if (depth > 64 || ty == TYPE_UNIT || ty == TYPE_NONE || ty == TYPE_NEVER ||
        type_is_sentinel(ty)) {
        return false;
    }
    const type_t *t = type_get(mod->types, ty);
    if (t == nullptr || t->kind == TYPE_KIND_FN || t->kind == TYPE_KIND_CLOSURE ||
        t->kind == TYPE_KIND_FN_PENDING || t->kind == TYPE_KIND_TASK ||
        t->kind == TYPE_KIND_NEVER) {
        return false;
    }
    if (t->kind == TYPE_KIND_LIST) {
        return lg_is_printable_type(mod, t->elem_type, depth + 1);
    }
    if (t->kind == TYPE_KIND_OPTION) {
        return t->elem_type == TYPE_UNIT || lg_is_printable_type(mod, t->elem_type, depth + 1);
    }
    if (t->kind == TYPE_KIND_TUPLE) {
        const tuple_sig_t *ts = type_tuple_sig(mod->types, ty);
        if (ts == nullptr) {
            return false;
        }
        for (uint32_t i = 0; i < ts->nelems; i++) {
            if (!lg_is_printable_type(mod, ts->elems[i], depth + 1)) {
                return false;
            }
        }
        return true;
    }
    if (t->kind == TYPE_KIND_MAP) {
        const map_sig_t *ms = type_map_sig(mod->types, ty);
        return ms != nullptr && lg_is_printable_type(mod, ms->key, depth + 1) &&
               lg_is_printable_type(mod, ms->val, depth + 1);
    }
    if (t->kind == TYPE_KIND_SHAPE && mod->shapes != nullptr) {
        shape_id_t sid = t->shape_id;
        if (sid >= mod->shapes->len) {
            return false;
        }
        const shape_info_t *sh = &mod->shapes->items[sid];
        for (uint32_t f = 0; f < sh->nfields; f++) {
            if (!lg_is_printable_type(mod, ir_field_type(mod, sid, f), depth + 1)) {
                return false;
            }
        }
        return true;
    }
    if (t->kind == TYPE_KIND_RESULT) {
        const result_sig_t *rs = type_result_sig(mod->types, ty);
        return rs != nullptr &&
               (rs->ok == TYPE_UNIT || lg_is_printable_type(mod, rs->ok, depth + 1)) &&
               (rs->err == TYPE_UNIT || lg_is_printable_type(mod, rs->err, depth + 1));
    }
    if (t->kind == TYPE_KIND_UNION) {
        const union_sig_t *us = type_union_sig(mod->types, ty);
        if (us == nullptr) {
            return false;
        }
        for (uint32_t v = 0; v < us->nvariants; v++) {
            if (us->variants[v] != TYPE_UNIT &&
                !lg_is_printable_type(mod, us->variants[v], depth + 1)) {
                return false;
            }
        }
        return true;
    }
    return true;
}

static void emit_runner_complete_err_leaf(gen_t *g, LLVMBuilderRef b, LLVMValueRef task_ptr,
                                          LLVMValueRef sb_ptr, type_id_t leaf_ty,
                                          LLVMValueRef leaf_val_ptr, LLVMValueRef leaf_val) {
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
    LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
    LLVMTypeRef i8_ty = LLVMInt8TypeInContext(g->ctx);

    LLVMTypeRef init_ty = nullptr;
    LLVMValueRef init_fn = lg_get_rt_helper(g->mod, g->ctx, "xo_strbuf_init", &ptr_ty, 1, &init_ty);
    LLVMBuildCall2(b, init_ty, init_fn, &sb_ptr, 1, "");

    if (leaf_ty == TYPE_UNIT) {
        LLVMTypeRef sp[2] = {ptr_ty, ptr_ty};
        LLVMTypeRef sf_ty = nullptr;
        LLVMValueRef sf = lg_get_rt_helper(g->mod, g->ctx, "xo_strbuf_str", sp, 2, &sf_ty);
        LLVMValueRef sargs[2] = {sb_ptr, LLVMBuildGlobalStringPtr(b, "unit", "uerr")};
        LLVMBuildCall2(b, sf_ty, sf, sargs, 2, "");
    } else if (lg_is_printable_type(g->ir, leaf_ty, 0)) {
        lg_emit_fmt_value(g->arena, g->ctx, g->mod, b, sb_ptr, g->ir->types, g->shape_descs,
                          g->nshape_descs, leaf_ty, leaf_val, /*quote_str=*/false,
                          &g->error, &g->oom);
    } else {
        const char *fb = type_is_task(g->ir->types, leaf_ty) ? "<task>" : "<fn>";
        LLVMTypeRef sp[2] = {ptr_ty, ptr_ty};
        LLVMTypeRef sf_ty = nullptr;
        LLVMValueRef sf = lg_get_rt_helper(g->mod, g->ctx, "xo_strbuf_str", sp, 2, &sf_ty);
        LLVMValueRef sargs[2] = {sb_ptr, LLVMBuildGlobalStringPtr(b, fb, "fberr")};
        LLVMBuildCall2(b, sf_ty, sf, sargs, 2, "");
    }

    LLVMTargetDataRef dl = lg_get_alloc_datalayout(g);
    uint64_t val_size = 0;
    if (leaf_ty != TYPE_UNIT && dl != nullptr) {
        LLVMTypeRef llt = lg_llvm_type_of(g, leaf_ty);
        if (llt != nullptr) {
            val_size = LLVMABISizeOfType(dl, llt);
        }
    }
    LLVMValueRef drop_fn = lg_get_val_drop_fn(g, leaf_ty);
    LLVMTypeRef cparams[7] = {ptr_ty, ptr_ty, i64_ty, i64_ty, ptr_ty, ptr_ty, i8_ty};
    LLVMTypeRef cfn_ty = nullptr;
    LLVMValueRef cfn = lg_get_rt_helper(g->mod, g->ctx, "xo_task_complete_err",
                                        cparams, 7, &cfn_ty);
    LLVMValueRef cargs[7] = {
        task_ptr,
        leaf_ty == TYPE_UNIT ? LLVMConstNull(ptr_ty) : leaf_val_ptr,
        LLVMConstInt(i64_ty, val_size, 0),
        LLVMConstInt(i64_ty, lg_type_hash(g, leaf_ty), 0),
        drop_fn != nullptr ? drop_fn : LLVMConstNull(ptr_ty),
        sb_ptr,
        LLVMConstInt(i8_ty, leaf_ty == TYPE_STR ? 1 : 0, 0),
    };
    LLVMBuildCall2(b, cfn_ty, cfn, cargs, 7, "");
}

static void emit_runner_complete_err(gen_t *g, LLVMValueRef runner, LLVMBuilderRef b,
                                     LLVMValueRef task_ptr, LLVMValueRef sb_ptr,
                                     type_id_t err_ty, LLVMValueRef err_val) {
    if (err_ty == TYPE_UNIT) {
        emit_runner_complete_err_leaf(g, b, task_ptr, sb_ptr, TYPE_UNIT, nullptr, nullptr);
        return;
    }
    LLVMTypeRef elt = lg_llvm_type_of(g, err_ty);
    if (elt == nullptr) {
        return;
    }
    LLVMBasicBlockRef entry = LLVMGetEntryBasicBlock(runner);
    LLVMValueRef first = LLVMGetFirstInstruction(entry);
    LLVMBuilderRef eb = LLVMCreateBuilderInContext(g->ctx);
    if (first != nullptr) {
        LLVMPositionBuilderBefore(eb, first);
    } else {
        LLVMPositionBuilderAtEnd(eb, entry);
    }
    LLVMValueRef eslot = LLVMBuildAlloca(eb, elt, "terr");
    LLVMDisposeBuilder(eb);
    LLVMBuildStore(b, err_val, eslot);

    if (!type_is_union(g->ir->types, err_ty)) {
        emit_runner_complete_err_leaf(g, b, task_ptr, sb_ptr, err_ty, eslot, err_val);
        return;
    }

    /* Decompose union errors into their active concrete leaf variant. */
    LLVMValueRef tag = LLVMBuildExtractValue(b, err_val, 0, "uetag");
    LLVMValueRef pay_ptr = LLVMBuildStructGEP2(b, elt, eslot, 1, "uepayp");
    uint32_t nv = type_sum_variant_count(g->ir->types, err_ty);
    LLVMBasicBlockRef done_bb = LLVMAppendBasicBlockInContext(g->ctx, runner, "uerr.done");
    LLVMValueRef sw = LLVMBuildSwitch(b, tag, done_bb, nv);
    LLVMTypeRef i8_ty = LLVMInt8TypeInContext(g->ctx);
    for (uint32_t v = 0; v < nv; v++) {
        type_id_t vty = type_sum_variant_type(g->ir->types, err_ty, v);
        LLVMBasicBlockRef vbb = LLVMAppendBasicBlockInContext(g->ctx, runner, "uerr.v");
        LLVMAddCase(sw, LLVMConstInt(i8_ty, v, 0), vbb);
        LLVMPositionBuilderAtEnd(b, vbb);
        LLVMValueRef lval = nullptr;
        if (vty != TYPE_UNIT) {
            LLVMTypeRef vlt = lg_llvm_type_of(g, vty);
            if (vlt != nullptr) {
                lval = LLVMBuildLoad2(b, vlt, pay_ptr, "uelv");
            }
        }
        emit_runner_complete_err_leaf(g, b, task_ptr, sb_ptr, vty, pay_ptr, lval);
        LLVMBuildBr(b, done_bb);
    }
    LLVMPositionBuilderAtEnd(b, done_bb);
}

static void emit_runner_complete_ok(gen_t *g, LLVMValueRef runner, LLVMBuilderRef b,
                                    LLVMValueRef task_ptr, type_id_t ok_ty, LLVMValueRef ok_val) {
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
    LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
    LLVMTypeRef cparams[4] = {ptr_ty, ptr_ty, i64_ty, ptr_ty};
    LLVMTypeRef cfn_ty = nullptr;
    LLVMValueRef cfn = lg_get_rt_helper(g->mod, g->ctx, "xo_task_complete_ok",
                                        cparams, 4, &cfn_ty);
    if (ok_ty == TYPE_UNIT || ok_ty == TYPE_NEVER) {
        LLVMValueRef args[4] = {task_ptr, LLVMConstNull(ptr_ty),
                                LLVMConstInt(i64_ty, 0, 0), LLVMConstNull(ptr_ty)};
        LLVMBuildCall2(b, cfn_ty, cfn, args, 4, "");
        return;
    }
    LLVMTypeRef olt = lg_llvm_type_of(g, ok_ty);
    LLVMTargetDataRef dl = lg_get_alloc_datalayout(g);
    if (olt == nullptr || dl == nullptr) {
        return;
    }
    LLVMBasicBlockRef entry = LLVMGetEntryBasicBlock(runner);
    LLVMValueRef first = LLVMGetFirstInstruction(entry);
    LLVMBuilderRef eb = LLVMCreateBuilderInContext(g->ctx);
    if (first != nullptr) {
        LLVMPositionBuilderBefore(eb, first);
    } else {
        LLVMPositionBuilderAtEnd(eb, entry);
    }
    LLVMValueRef oslot = LLVMBuildAlloca(eb, olt, "tok");
    LLVMDisposeBuilder(eb);
    LLVMBuildStore(b, ok_val, oslot);

    uint64_t sz = LLVMABISizeOfType(dl, olt);
    LLVMValueRef drop_fn = lg_get_val_drop_fn(g, ok_ty);
    LLVMValueRef args[4] = {
        task_ptr,
        oslot,
        LLVMConstInt(i64_ty, sz, 0),
        drop_fn != nullptr ? drop_fn : LLVMConstNull(ptr_ty),
    };
    LLVMBuildCall2(b, cfn_ty, cfn, args, 4, "");
}

/*
 * Emits (once) `internal void @xo.task.run.<sym>(ptr %task, ptr %env)` which:
 *   1. enters the task's own child-ownership join frame,
 *   2. invokes `target_id` (directly or via `@xo.slot.<id>` in hot-swap mode),
 *   3. waits for unjoined child tasks (converting child failure into
 *      `"task failed: ..."` when the body itself succeeded), and
 *   4. stores the completed ok or err outcome on `%task`.
 */
LLVMValueRef lg_get_task_runner(gen_t *g, uint32_t target_id) {
    const ir_fn_t *target = &g->ir->fns.items[target_id];
    char rname[96];
    if (g->per_fn_mode) {
        char sym[70];
        llvmgen_fn_symbol(g->fn_hashes[target_id], sym);
        snprintf(rname, sizeof rname, "xo.task.run.%s", sym);
    } else {
        snprintf(rname, sizeof rname, "xo.task.run.%" PRIu32, target_id);
    }
    LLVMValueRef existing = LLVMGetNamedFunction(g->mod, rname);
    if (existing != nullptr) {
        return existing;
    }

    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
    LLVMTypeRef i8_ty = LLVMInt8TypeInContext(g->ctx);
    LLVMTypeRef rparams[2] = {ptr_ty, ptr_ty};
    LLVMTypeRef runner_ty = LLVMFunctionType(LLVMVoidTypeInContext(g->ctx), rparams, 2, 0);
    LLVMValueRef runner = LLVMAddFunction(g->mod, rname, runner_ty);
    LLVMSetLinkage(runner, LLVMInternalLinkage);

    LLVMBuilderRef b = LLVMCreateBuilderInContext(g->ctx);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(g->ctx, runner, "entry");
    LLVMPositionBuilderAtEnd(b, entry);

    LLVMValueRef task_ptr = LLVMGetParam(runner, 0);
    LLVMValueRef env_ptr = LLVMGetParam(runner, 1);

    LLVMTypeRef frame_ty = LLVMArrayType2(i8_ty, XO_JOIN_FRAME_ABI_SIZE);
    LLVMValueRef frame_alloca = LLVMBuildAlloca(b, frame_ty, "tframe");
    LLVMSetAlignment(frame_alloca, (unsigned)alignof(max_align_t));
    LLVMValueRef sb_alloca = LLVMBuildAlloca(b, lg_llvm_strbuf_type(g->ctx), "tsb");

    LLVMTypeRef fenter_ty = nullptr;
    LLVMValueRef fenter_fn = lg_get_rt_helper(g->mod, g->ctx, "xo_task_frame_enter",
                                              &ptr_ty, 1, &fenter_ty);
    LLVMBuildCall2(b, fenter_ty, fenter_fn, &frame_alloca, 1, "");

    /* Invoke the task body (via dispatch slot in hot-swap mode, else directly). */
    LLVMTypeRef callee_ty = lg_build_fn_type(g, target);
    if (callee_ty == nullptr) {
        LLVMDisposeBuilder(b);
        return nullptr;
    }
    unsigned callee_nargs = target->ncaptures > 0 ? 1u : 0u;
    LLVMValueRef cargs[1] = {env_ptr};
    const char *cname =
        (target->return_type == TYPE_UNIT || target->return_type == TYPE_NEVER) ? "" : "tres";
    LLVMValueRef call_val = nullptr;
    if (g->hotswap_mode) {
        uint32_t slot_id = g->fn_slots[target_id];
        char slot_name[32];
        snprintf(slot_name, sizeof slot_name, "xo.slot.%" PRIu32, slot_id);
        LLVMValueRef slot_gv = LLVMGetNamedGlobal(g->mod, slot_name);
        if (slot_gv == nullptr) {
            slot_gv = LLVMAddGlobal(g->mod, ptr_ty, slot_name);
            LLVMSetLinkage(slot_gv, LLVMExternalLinkage);
        }
        LLVMValueRef fp = LLVMBuildLoad2(b, ptr_ty, slot_gv, "trslotfn");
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

    type_id_t ok_ty = target->task_ok_type;
    type_id_t err_ty = target->task_err_type;

    LLVMTypeRef fdisc_ty = nullptr;
    LLVMValueRef fdisc_fn = lg_get_rt_helper(g->mod, g->ctx, "xo_task_frame_exit_discard",
                                             &ptr_ty, 1, &fdisc_ty);
    LLVMTypeRef ftask_params[2] = {ptr_ty, ptr_ty};
    LLVMTypeRef ftask_ty = nullptr;
    LLVMValueRef ftask_fn = lg_get_rt_fn(g->mod, g->ctx, "xo_task_frame_exit_task", i8_ty,
                                         ftask_params, 2, &ftask_ty);

    if (err_ty == TYPE_NEVER) {
        LLVMBuildCall2(b, fdisc_ty, fdisc_fn, &frame_alloca, 1, "");
        emit_runner_complete_ok(g, runner, b, task_ptr, ok_ty, call_val);
        LLVMBuildRetVoid(b);
    } else if (ok_ty == TYPE_NEVER) {
        LLVMBuildCall2(b, fdisc_ty, fdisc_fn, &frame_alloca, 1, "");
        emit_runner_complete_err(g, runner, b, task_ptr, sb_alloca, err_ty, call_val);
        LLVMBuildRetVoid(b);
    } else {
        /* Task returns `result(ok_ty, err_ty)`: tag 0 = ok, tag 1 = err. */
        LLVMTypeRef res_ty = lg_llvm_type_of(g, target->return_type);
        if (res_ty == nullptr) {
            LLVMDisposeBuilder(b);
            return nullptr;
        }
        LLVMBasicBlockRef eb_blk = LLVMGetEntryBasicBlock(runner);
        LLVMValueRef first = LLVMGetFirstInstruction(eb_blk);
        LLVMBuilderRef eb = LLVMCreateBuilderInContext(g->ctx);
        if (first != nullptr) {
            LLVMPositionBuilderBefore(eb, first);
        } else {
            LLVMPositionBuilderAtEnd(eb, eb_blk);
        }
        LLVMValueRef rslot = LLVMBuildAlloca(eb, res_ty, "tres.slot");
        LLVMDisposeBuilder(eb);
        LLVMBuildStore(b, call_val, rslot);

        LLVMValueRef tag = LLVMBuildExtractValue(b, call_val, 0, "ttag");
        LLVMValueRef is_ok = LLVMBuildICmp(b, LLVMIntEQ, tag, LLVMConstInt(i8_ty, 0, 0), "tisok");
        LLVMBasicBlockRef ok_bb = LLVMAppendBasicBlockInContext(g->ctx, runner, "task.ok");
        LLVMBasicBlockRef err_bb = LLVMAppendBasicBlockInContext(g->ctx, runner, "task.err");
        LLVMBuildCondBr(b, is_ok, ok_bb, err_bb);

        LLVMPositionBuilderAtEnd(b, ok_bb);
        LLVMValueRef ok_val = nullptr;
        if (ok_ty != TYPE_UNIT) {
            LLVMTypeRef olt = lg_llvm_type_of(g, ok_ty);
            LLVMValueRef payp = LLVMBuildStructGEP2(b, res_ty, rslot, 1, "tokp");
            ok_val = LLVMBuildLoad2(b, olt, payp, "tokv");
        }
        LLVMValueRef ftargs[2] = {frame_alloca, task_ptr};
        LLVMValueRef cfail = LLVMBuildCall2(b, ftask_ty, ftask_fn, ftargs, 2, "cfail");
        LLVMValueRef any_cfail = LLVMBuildICmp(b, LLVMIntNE, cfail, LLVMConstInt(i8_ty, 0, 0),
                                               "anycf");
        LLVMBasicBlockRef cfail_bb = LLVMAppendBasicBlockInContext(g->ctx, runner, "task.cfail");
        LLVMBasicBlockRef all_ok_bb = LLVMAppendBasicBlockInContext(g->ctx, runner, "task.allok");
        LLVMBuildCondBr(b, any_cfail, cfail_bb, all_ok_bb);

        LLVMPositionBuilderAtEnd(b, cfail_bb);
        if (ok_ty != TYPE_UNIT && ok_val != nullptr &&
            lg_type_is_rc_cap_raw(g->ir->types, g->ir->shapes, g->ir->shape_field_types,
                                  g->ir->cap_fn_nodes, g->ir->n_cap_fn_nodes, ok_ty, 0)) {
            lg_emit_rc_op_raw(g->ctx, g->mod, b, g->ir->types, g->ir->shapes,
                              g->ir->shape_field_types, g->ir->cap_fn_nodes,
                              g->ir->n_cap_fn_nodes, ok_ty, ok_val, false);
        }
        LLVMBuildRetVoid(b);

        LLVMPositionBuilderAtEnd(b, all_ok_bb);
        emit_runner_complete_ok(g, runner, b, task_ptr, ok_ty, ok_val);
        LLVMBuildRetVoid(b);

        LLVMPositionBuilderAtEnd(b, err_bb);
        LLVMBuildCall2(b, fdisc_ty, fdisc_fn, &frame_alloca, 1, "");
        LLVMValueRef err_val = nullptr;
        if (err_ty != TYPE_UNIT) {
            LLVMTypeRef elt = lg_llvm_type_of(g, err_ty);
            LLVMValueRef payp = LLVMBuildStructGEP2(b, res_ty, rslot, 1, "terrp");
            err_val = LLVMBuildLoad2(b, elt, payp, "terrv");
        }
        emit_runner_complete_err(g, runner, b, task_ptr, sb_alloca, err_ty, err_val);
        LLVMBuildRetVoid(b);
    }

    LLVMDisposeBuilder(b);
    return runner;
}

/*
 * Decodes a concrete leaf value stored in `buf_ptr` (tagged by `hash_val`) into
 * `dst_ty` (either directly for a single type, or wrapped into `dst_ty` when
 * `dst_ty` is a `TYPE_KIND_UNION`).
 */
LLVMValueRef lg_decode_leaf_into_type(gen_t *g, type_id_t dst_ty,
                                      LLVMValueRef buf_ptr, LLVMValueRef hash_val) {
    if (dst_ty == TYPE_UNIT) {
        return LLVMGetUndef(LLVMInt1TypeInContext(g->ctx));
    }
    LLVMTypeRef dlt = lg_llvm_type_of(g, dst_ty);
    if (dlt == nullptr) {
        return nullptr;
    }
    if (!type_is_union(g->ir->types, dst_ty)) {
        return LLVMBuildLoad2(g->builder, dlt, buf_ptr, "jleaf");
    }

    LLVMBasicBlockRef entry = LLVMGetEntryBasicBlock(g->cur_fn);
    LLVMValueRef first = LLVMGetFirstInstruction(entry);
    LLVMBuilderRef eb = LLVMCreateBuilderInContext(g->ctx);
    if (first != nullptr) {
        LLVMPositionBuilderBefore(eb, first);
    } else {
        LLVMPositionBuilderAtEnd(eb, entry);
    }
    LLVMValueRef sum_slot = LLVMBuildAlloca(eb, dlt, "jdec");
    LLVMDisposeBuilder(eb);
    LLVMBuildStore(g->builder, LLVMConstNull(dlt), sum_slot);

    LLVMTypeRef i8_ty = LLVMInt8TypeInContext(g->ctx);
    LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
    uint32_t nv = type_sum_variant_count(g->ir->types, dst_ty);
    LLVMBasicBlockRef trap_bb = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, "jdec.trap");
    LLVMBasicBlockRef done_bb = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, "jdec.done");
    LLVMValueRef sw = LLVMBuildSwitch(g->builder, hash_val, trap_bb, nv);

    for (uint32_t v = 0; v < nv; v++) {
        type_id_t vty = type_sum_variant_type(g->ir->types, dst_ty, v);
        LLVMBasicBlockRef vbb = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, "jdec.v");
        LLVMAddCase(sw, LLVMConstInt(i64_ty, lg_type_hash(g, vty), 0), vbb);
        LLVMPositionBuilderAtEnd(g->builder, vbb);
        LLVMValueRef tagp = LLVMBuildStructGEP2(g->builder, dlt, sum_slot, 0, "jdtp");
        LLVMBuildStore(g->builder, LLVMConstInt(i8_ty, v, 0), tagp);
        if (vty != TYPE_UNIT) {
            LLVMTypeRef vlt = lg_llvm_type_of(g, vty);
            if (vlt != nullptr) {
                LLVMValueRef vv = LLVMBuildLoad2(g->builder, vlt, buf_ptr, "jdv");
                LLVMValueRef payp = LLVMBuildStructGEP2(g->builder, dlt, sum_slot, 1, "jdpp");
                LLVMBuildStore(g->builder, vv, payp);
            }
        }
        LLVMBuildBr(g->builder, done_bb);
    }

    LLVMPositionBuilderAtEnd(g->builder, trap_bb);
    LLVMValueRef trap = lg_get_trap(g);
    LLVMBuildCall2(g->builder, g->trap_ty, trap, nullptr, 0, "");
    LLVMBuildUnreachable(g->builder);

    LLVMPositionBuilderAtEnd(g->builder, done_bb);
    return LLVMBuildLoad2(g->builder, dlt, sum_slot, "jdecv");
}

/* ---- Target data layout & region / join-frame helpers ---- */

LLVMValueRef lg_find_region_alloca(const gen_t *g, uint32_t scope_id) {
    for (size_t i = 0; i < g->region_ids.len; i++) {
        if (g->region_ids.items[i] == scope_id) {
            return g->region_allocas.items[i];
        }
    }
    return nullptr;
}

LLVMValueRef lg_find_join_frame_alloca(const gen_t *g, uint32_t frame_id) {
    for (size_t i = 0; i < g->join_frame_ids.len; i++) {
        if (g->join_frame_ids.items[i] == frame_id) {
            return g->join_frame_allocas.items[i];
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

