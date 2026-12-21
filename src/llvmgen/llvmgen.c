/*
 * llvmgen/llvmgen.c - Mechanical xo IR -> LLVM IR codegen, verification,
 * optimization, ORC LLJIT execution, and AOT native object emission.
 *
 * Structure
 * ---------
 * 1. Type and constant mapping helpers (`str` = `{ ptr, i64, ptr owner }`,
 *    lists = `ptr` to `xo_list_t`, shapes = named structs `%xo.shape.<id>`).
 * 2. Numeric/string/list operator helpers (div/rem traps, masked shifts,
 *    saturating float-to-int casts, IEEE-754 unordered float `!=`, `xo_str_eq`,
 *    recursive `xo.eq.<list_tid>` deep list equality).
 * 3. RC helpers: recursive retain/release emitters and per-type
 *    `xo.list.drop.<list_tid>` drop functions.
 * 4. Shared print & strbuf formatting helpers (`xo.print.<tid>` for stdout,
 *    `xo.fmt.<tid>` for interpolated strings).
 * 5. Per-function CFG lowering, verification, `default<O2>` pass pipelines,
 *    ORC LLJIT execution, and AOT native object emission.
 */

#include "llvmgen/inline_list.h"
#include "llvmgen/inline_rc.h"
#include "llvmgen/llvmgen.h"

#include <fcntl.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <llvm-c/Analysis.h>
#include <llvm-c/Error.h>
#include <llvm-c/LLJIT.h>
#include <llvm-c/Orc.h>
#include <llvm-c/Target.h>
#include <llvm-c/TargetMachine.h>
#include <llvm-c/Transforms/PassBuilder.h>

#include "xo_rt.h"

/*
 * Optimization pipeline run on verified modules before JIT execution.
 * Matches AOT_OPT_PIPELINE: `mem2reg,instcombine,simplifycfg` aborts in LLVM 23
 * on loops that read and write shape fields (mem2reg leaves struct allocas
 * unpromoted, so instcombine fails its 1-iteration fixpoint check).
 */

static constexpr size_t XO_REGION_ABI_SIZE =
    ((sizeof(xo_region_t) + alignof(max_align_t) - 1) / alignof(max_align_t)) *
    alignof(max_align_t);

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
static LLVMTypeRef llvm_str_type(LLVMContextRef ctx) {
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

/* `{ ptr data, i64 len, i64 cap }` matching `xo_strbuf_t`. */
static LLVMTypeRef llvm_strbuf_type(LLVMContextRef ctx) {
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(ctx, 0);
    LLVMTypeRef i64_ty = LLVMInt64TypeInContext(ctx);
    LLVMTypeRef fields[3] = {ptr_ty, i64_ty, i64_ty};
    return LLVMStructTypeInContext(ctx, fields, 3, /*Packed=*/0);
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
        return llvm_str_type(ctx);
    default: {
        const type_t *t = type_get(types, id);
        if (t != nullptr && (t->kind == TYPE_KIND_FN || t->kind == TYPE_KIND_LIST)) {
            /* Lists and function placeholders both use opaque ptr ABI everywhere. */
            return LLVMPointerTypeInContext(ctx, 0);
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
    LLVMTypeRef t = lg_llvm_type_of_raw(g->ctx, g->ir->types, g->ir->shapes, id);
    if (t == nullptr) {
        lg_fail(g, "cannot lower type id %" PRIu32, id);
    }
    return t;
}

static LLVMValueRef get_trap(gen_t *g) {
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
    LLVMValueRef trap = get_trap(g);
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
static LLVMValueRef get_str_const(gen_t *g, uint32_t str_id) {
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

bool lg_type_is_rc_cap_raw(const type_table_t *types, const shape_info_array_t *shapes,
                           type_id_t *const *sft, type_id_t tid, uint32_t depth) {
    if (depth > 64) {
        return false;
    }
    if (tid == TYPE_STR || type_is_list(types, tid)) {
        return true;
    }
    if (type_is_shape(types, tid) && shapes != nullptr && sft != nullptr) {
        shape_id_t sid = type_shape_id(types, tid);
        if (sid < shapes->len && sft[sid] != nullptr) {
            const shape_info_t *sh = &shapes->items[sid];
            for (uint32_t f = 0; f < sh->nfields; f++) {
                if (lg_type_is_rc_cap_raw(types, shapes, sft, sft[sid][f], depth + 1)) {
                    return true;
                }
            }
        }
    }
    return false;
}

void lg_emit_rc_op_raw(LLVMContextRef ctx, LLVMModuleRef mod, LLVMBuilderRef builder,
                       const type_table_t *types, const shape_info_array_t *shapes,
                       type_id_t *const *sft, type_id_t ty, LLVMValueRef val,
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
    if (type_is_shape(types, ty) && shapes != nullptr && sft != nullptr) {
        shape_id_t sid = type_shape_id(types, ty);
        if (sid < shapes->len && sft[sid] != nullptr) {
            const shape_info_t *sh = &shapes->items[sid];
            for (uint32_t f = 0; f < sh->nfields; f++) {
                type_id_t fty = sft[sid][f];
                if (lg_type_is_rc_cap_raw(types, shapes, sft, fty, 0)) {
                    LLVMValueRef fv = LLVMBuildExtractValue(builder, val, f, "rcfld");
                    lg_emit_rc_op_raw(ctx, mod, builder, types, shapes, sft, fty, fv, is_retain);
                }
            }
        }
    }
}

/* Emits (once) `internal void @xo.list.drop.<list_ty>(ptr %payload)` for RC lists. */
static LLVMValueRef get_list_drop_fn(gen_t *g, type_id_t list_ty) {
    type_id_t elem_ty = type_list_elem(g->ir->types, list_ty);
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
    if (!lg_type_is_rc_cap_raw(g->ir->types, g->ir->shapes, g->ir->shape_field_types, elem_ty, 0)) {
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
                      elem_ty, ev, false);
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

/* ---- Target data layout & region helpers ---- */

static LLVMValueRef find_region_alloca(const gen_t *g, uint32_t scope_id) {
    for (size_t i = 0; i < g->region_ids.len; i++) {
        if (g->region_ids.items[i] == scope_id) {
            return g->region_allocas.items[i];
        }
    }
    return nullptr;
}

static LLVMTargetDataRef get_alloc_datalayout(gen_t *g) {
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

/* ---- Function declaration & IR instruction emission ---- */

void llvmgen_fn_symbol(const uint8_t hash[XO_BLAKE3_OUT_LEN], char buf[70]) {
    memcpy(buf, "xo.h.", 5);
    xo_blake3_hex(hash, buf + 5);
}

static LLVMTypeRef build_fn_type(gen_t *g, const ir_fn_t *fn) {
    LLVMTypeRef ret_ty = lg_llvm_type_of(g, fn->return_type);
    if (ret_ty == nullptr) {
        return nullptr;
    }
    LLVMTypeRef *param_tys = nullptr;
    if (fn->nparams > 0) {
        param_tys = arena_alloc(g->arena, (size_t)fn->nparams * sizeof *param_tys);
        if (param_tys == nullptr) {
            g->oom = true;
            return nullptr;
        }
        for (uint32_t i = 0; i < fn->nparams; i++) {
            type_id_t pt = fn->slots.items[fn->params[i]].type;
            param_tys[i] = lg_llvm_type_of(g, pt);
            if (param_tys[i] == nullptr) {
                return nullptr;
            }
        }
    }
    return LLVMFunctionType(ret_ty, param_tys, fn->nparams, /*IsVarArg=*/0);
}

static bool declare_fn(gen_t *g, const ir_fn_t *fn) {
    if (g->fn_vals[fn->id] != nullptr) {
        return true;
    }
    LLVMTypeRef fn_ty = build_fn_type(g, fn);
    if (fn_ty == nullptr) {
        return false;
    }
    char name[70];
    if (g->per_fn_mode) {
        llvmgen_fn_symbol(g->fn_hashes[fn->id], name);
    } else {
        snprintf(name, sizeof name, "xo.%" PRIu32, fn->id);
    }
    /* Reuse existing declaration if two fn_ids share the exact same content hash. */
    LLVMValueRef llvm_fn = LLVMGetNamedFunction(g->mod, name);
    if (llvm_fn == nullptr) {
        llvm_fn = LLVMAddFunction(g->mod, name, fn_ty);
        LLVMSetLinkage(llvm_fn, LLVMExternalLinkage);
    }
    g->fn_types[fn->id] = fn_ty;
    g->fn_vals[fn->id] = llvm_fn;
    return true;
}

/* Zero/sign-extends an integer index to `i64` for unsigned bounds comparison. */
static LLVMValueRef idx_to_i64(gen_t *g, LLVMValueRef idx, type_id_t idx_ty) {
    unsigned bits = lg_type_bits(idx_ty);
    if (bits == 64) {
        return idx;
    }
    LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
    return type_is_signed_int(idx_ty) ? LLVMBuildSExt(g->builder, idx, i64_ty, "isext")
                                      : LLVMBuildZExt(g->builder, idx, i64_ty, "izext");
}

static void emit_ir_inst(gen_t *g, const ir_inst_t *in) {
    const ir_fn_t *fn = g->fn;
    LLVMValueRef out = nullptr;

    switch (in->op) {
    case IR_CONST_INT: {
        LLVMTypeRef ty = lg_llvm_type_of(g, in->type);
        if (ty == nullptr) {
            return;
        }
        unsigned bits = lg_type_bits(in->type);
        uint64_t masked = bits < 64 ? (in->ival & ((UINT64_C(1) << bits) - 1)) : in->ival;
        out = LLVMConstInt(ty, masked, /*SignExtend=*/0);
        break;
    }
    case IR_CONST_FLOAT: {
        LLVMTypeRef ty = lg_llvm_type_of(g, in->type);
        if (ty == nullptr) {
            return;
        }
        out = LLVMConstReal(ty, in->fval);
        break;
    }
    case IR_CONST_BOOL:
        out = LLVMConstInt(LLVMInt1TypeInContext(g->ctx), in->bval ? 1 : 0, 0);
        break;
    case IR_CONST_STR:
        out = get_str_const(g, in->str_id);
        break;
    case IR_CONST_UNIT:
        out = LLVMGetUndef(LLVMInt1TypeInContext(g->ctx));
        break;
    case IR_CONST_FN:
        out = LLVMConstNull(LLVMPointerTypeInContext(g->ctx, 0));
        break;
    case IR_ALLOC: {
        LLVMTypeRef obj_ty = lg_llvm_type_of(g, in->type);
        LLVMTargetDataRef dl = get_alloc_datalayout(g);
        if (obj_ty == nullptr || dl == nullptr) {
            return;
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
            LLVMValueRef reg = find_region_alloca(g, in->alloc.scope_id);
            if (reg == nullptr) {
                lg_fail(g, "IR_ALLOC references missing region %" PRIu32, in->alloc.scope_id);
                return;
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
        LLVMTargetDataRef dl = get_alloc_datalayout(g);
        if (elem_llvm_ty == nullptr || dl == nullptr) {
            return;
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
            LLVMValueRef reg = find_region_alloca(g, in->list_new.scope_id);
            if (reg == nullptr) {
                lg_fail(g, "IR_LIST_NEW references missing region %" PRIu32, in->list_new.scope_id);
                return;
            }
            LLVMTypeRef params[4] = {ptr_ty, i64_ty, i64_ty, i64_ty};
            LLVMTypeRef fn_ty = nullptr;
            LLVMValueRef rfn = lg_get_rt_fn(g->mod, g->ctx, "xo_list_new_region", ptr_ty, params, 4,
                                         &fn_ty);
            LLVMValueRef args[4] = {reg, cap_val, sz_val, al_val};
            list_ptr = LLVMBuildCall2(g->builder, fn_ty, rfn, args, 4, "list");
        } else {
            LLVMValueRef drop_fn = get_list_drop_fn(g, in->type);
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
        LLVMValueRef idx64 = idx_to_i64(g, g->vals[in->binop.rhs], in->aux_type);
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
        LLVMValueRef idx64 = idx_to_i64(g, g->vals[in->list_set.index], in->list_set.index_type);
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
                              g->ir->shape_field_types, in->aux_type, old, false);
        }
        LLVMValueRef st = LLVMBuildStore(g->builder, g->vals[in->list_set.val], ep);
        llvmgen_set_tbaa(st, g->list_tbaa.md_kind, g->list_tbaa.elem);
        return;
    }
    case IR_LIST_RESERVE: {
        LLVMTypeRef elem_llvm_ty = lg_llvm_type_of(g, in->aux_type);
        LLVMTargetDataRef dl = get_alloc_datalayout(g);
        if (elem_llvm_ty == nullptr || dl == nullptr) {
            return;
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
        return;
    }
    case IR_LIST_PUSH: {
        LLVMTypeRef elem_llvm_ty = lg_llvm_type_of(g, in->aux_type);
        LLVMTargetDataRef dl = get_alloc_datalayout(g);
        if (elem_llvm_ty == nullptr || dl == nullptr) {
            return;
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
        return;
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
                LLVMValueRef sconst = get_str_const(g, p.str_id);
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
            LLVMValueRef reg = find_region_alloca(g, in->str_build.scope_id);
            if (reg == nullptr) {
                lg_fail(g, "IR_STR_BUILD references missing region %" PRIu32, in->str_build.scope_id);
                return;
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
        LLVMValueRef res = LLVMGetUndef(llvm_str_type(g->ctx));
        res = LLVMBuildInsertValue(g->builder, res, buf_ptr, 0, "s0");
        res = LLVMBuildInsertValue(g->builder, res, len, 1, "s1");
        res = LLVMBuildInsertValue(g->builder, res, owner, 2, "s2");
        out = res;
        break;
    }
    case IR_RETAIN:
        lg_emit_rc_op_raw(g->ctx, g->mod, g->builder, g->ir->types, g->ir->shapes,
                          g->ir->shape_field_types, in->aux_type, g->vals[in->unop.operand], true);
        return;
    case IR_RELEASE:
        lg_emit_rc_op_raw(g->ctx, g->mod, g->builder, g->ir->types, g->ir->shapes,
                          g->ir->shape_field_types, in->aux_type, g->vals[in->unop.operand], false);
        return;
    case IR_RELEASE_SLOT: {
        LLVMValueRef slot_ptr = g->slots[in->slot_op.slot];
        if (slot_ptr != nullptr) {
            LLVMTypeRef sty = lg_llvm_type_of(g, in->aux_type);
            LLVMValueRef old = LLVMBuildLoad2(g->builder, sty, slot_ptr, "old");
            lg_emit_rc_op_raw(g->ctx, g->mod, g->builder, g->ir->types, g->ir->shapes,
                              g->ir->shape_field_types, in->aux_type, old, false);
            LLVMBuildStore(g->builder, LLVMConstNull(sty), slot_ptr);
        }
        return;
    }
    case IR_PTR_LOAD: {
        LLVMTypeRef load_ty = lg_llvm_type_of(g, in->type);
        if (load_ty == nullptr) {
            return;
        }
        out = LLVMBuildLoad2(g->builder, load_ty, g->vals[in->unop.operand], "hload");
        break;
    }
    case IR_PTR_STORE:
        LLVMBuildStore(g->builder, g->vals[in->binop.rhs], g->vals[in->binop.lhs]);
        return;
    case IR_LOAD_SLOT: {
        LLVMTypeRef load_ty = (g->slot_is_ptr != nullptr && g->slot_is_ptr[in->slot_op.slot])
                                  ? LLVMPointerTypeInContext(g->ctx, 0)
                                  : lg_llvm_type_of(g, in->type);
        if (load_ty == nullptr) {
            return;
        }
        bool is_recv = fn->slots.items[in->slot_op.slot].is_receiver;
        out = LLVMBuildLoad2(g->builder, load_ty, g->slots[in->slot_op.slot],
                             is_recv ? "self" : "load");
        break;
    }
    case IR_STORE_SLOT: {
        LLVMValueRef ptr = g->slots[in->slot_op.slot];
        if (ptr != nullptr) {
            LLVMBuildStore(g->builder, g->vals[in->slot_op.val], ptr);
        }
        return;
    }
    case IR_STRUCT_INIT: {
        LLVMTypeRef st_ty = g->shape_types[in->struct_init.shape];
        LLVMValueRef agg = LLVMGetUndef(st_ty);
        for (uint32_t f = 0; f < in->struct_init.arg_count; f++) {
            ir_val_t fv = fn->args.items[in->struct_init.arg_start + f];
            agg = LLVMBuildInsertValue(g->builder, agg, g->vals[fv], f, "ins");
        }
        out = agg;
        break;
    }
    case IR_FIELD_GET: {
        bool is_recv = fn->is_method && in->field_get.shape == fn->shape;
        out = LLVMBuildExtractValue(g->builder, g->vals[in->field_get.base],
                                    in->field_get.field_index, is_recv ? "rfld" : "fld");
        break;
    }
    case IR_FIELD_SET: {
        LLVMValueRef ptr = g->slots[in->field_set.slot];
        type_id_t cur_ty = fn->slots.items[in->field_set.slot].type;
        for (uint32_t p = 0; p < in->field_set.path_len; p++) {
            shape_id_t sid = type_shape_id(g->ir->types, cur_ty);
            uint32_t fi = fn->field_paths.items[in->field_set.path_start + p];
            ptr = LLVMBuildStructGEP2(g->builder, g->shape_types[sid], ptr, fi, "fgep");
            cur_ty = ir_field_type(g->ir, sid, fi);
        }
        if (ir_type_is_rc_capable(g->ir, cur_ty)) {
            LLVMTypeRef fty = lg_llvm_type_of(g, cur_ty);
            LLVMValueRef old = LLVMBuildLoad2(g->builder, fty, ptr, "oldf");
            lg_emit_rc_op_raw(g->ctx, g->mod, g->builder, g->ir->types, g->ir->shapes,
                              g->ir->shape_field_types, cur_ty, old, false);
        }
        LLVMBuildStore(g->builder, g->vals[in->field_set.val], ptr);
        return;
    }
    case IR_BINOP:
        out = lg_emit_binary_op(g, in->tok_op, g->vals[in->binop.lhs], g->vals[in->binop.rhs],
                             in->aux_type);
        break;
    case IR_UNOP:
        out = lg_emit_unary_op(g, in->tok_op, g->vals[in->unop.operand], in->type);
        break;
    case IR_CAST:
        out = lg_emit_cast(g, g->vals[in->unop.operand], in->aux_type, in->type);
        break;
    case IR_CALL: {
        LLVMValueRef *args = nullptr;
        if (in->call.arg_count > 0) {
            args = arena_alloc(g->arena, (size_t)in->call.arg_count * sizeof *args);
            if (args == nullptr) {
                g->oom = true;
                return;
            }
            for (uint32_t i = 0; i < in->call.arg_count; i++) {
                args[i] = g->vals[fn->args.items[in->call.arg_start + i]];
            }
        }
        const char *name = in->type == TYPE_UNIT ? "" : "call";
        if (g->hotswap_mode) {
            if (in->call.target >= g->ir->fns.len || g->fn_slots == nullptr) {
                lg_fail(g, "invalid hot-swap call target %" PRIu32, in->call.target);
                return;
            }
            LLVMTypeRef callee_ty = g->fn_types[in->call.target];
            if (callee_ty == nullptr) {
                callee_ty = build_fn_type(g, &g->ir->fns.items[in->call.target]);
                if (callee_ty == nullptr) {
                    return;
                }
                g->fn_types[in->call.target] = callee_ty;
            }
            uint32_t slot_id = g->fn_slots[in->call.target];
            char slot_name[32];
            snprintf(slot_name, sizeof slot_name, "xo.slot.%" PRIu32, slot_id);
            LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
            LLVMValueRef slot_gv = LLVMGetNamedGlobal(g->mod, slot_name);
            if (slot_gv == nullptr) {
                slot_gv = LLVMAddGlobal(g->mod, ptr_ty, slot_name);
                LLVMSetLinkage(slot_gv, LLVMExternalLinkage);
            }
            LLVMValueRef fp = LLVMBuildLoad2(g->builder, ptr_ty, slot_gv, "slotfn");
            LLVMSetOrdering(fp, LLVMAtomicOrderingAcquire);
            LLVMSetAlignment(fp, (unsigned)sizeof(void *));
            out = LLVMBuildCall2(g->builder, callee_ty, fp, args, in->call.arg_count, name);
            break;
        }
        if (g->per_fn_mode && in->call.target < g->ir->fns.len) {
            if (!declare_fn(g, &g->ir->fns.items[in->call.target])) {
                return;
            }
        }
        out = LLVMBuildCall2(g->builder, g->fn_types[in->call.target], g->fn_vals[in->call.target],
                             args, in->call.arg_count, name);
        break;
    }
    case IR_PRINT:
        lg_emit_print_value(g->arena, g->ctx, g->mod, g->builder, g->ir->types, g->shape_descs,
                         g->nshape_descs, in->aux_type, g->vals[in->unop.operand],
                         &g->error, &g->oom);
        return;
    case IR_SLEEP_MS: {
        LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef sfn = lg_get_rt_helper(g->mod, g->ctx, "xo_sleep_ms", &i64_ty, 1, &fn_ty);
        LLVMValueRef arg = g->vals[in->unop.operand];
        LLVMBuildCall2(g->builder, fn_ty, sfn, &arg, 1, "");
        return;
    }
    case IR_NOW_MS: {
        LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef nfn = lg_get_rt_fn(g->mod, g->ctx, "xo_now_ms", i64_ty, nullptr, 0, &fn_ty);
        out = LLVMBuildCall2(g->builder, fn_ty, nfn, nullptr, 0, "nowms");
        break;
    }
    case IR_SCOPE_ENTER:
    case IR_SCOPE_EXIT:
        return;
    case IR_REGION_ENTER: {
        LLVMValueRef reg = find_region_alloca(g, in->scope_id);
        if (reg == nullptr) {
            lg_fail(g, "IR_REGION_ENTER missing entry alloca for scope %" PRIu32, in->scope_id);
            return;
        }
        LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef rfn = lg_get_rt_helper(g->mod, g->ctx, "xo_region_init", &ptr_ty, 1, &fn_ty);
        LLVMBuildCall2(g->builder, fn_ty, rfn, &reg, 1, "");
        return;
    }
    case IR_REGION_EXIT: {
        LLVMValueRef reg = find_region_alloca(g, in->scope_id);
        if (reg == nullptr) {
            lg_fail(g, "IR_REGION_EXIT missing entry alloca for scope %" PRIu32, in->scope_id);
            return;
        }
        LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef rfn = lg_get_rt_helper(g->mod, g->ctx, "xo_region_destroy", &ptr_ty, 1, &fn_ty);
        LLVMBuildCall2(g->builder, fn_ty, rfn, &reg, 1, "");
        return;
    }
    }

    if (in->result != IR_VAL_NONE) {
        g->vals[in->result] = out;
    }
}

static void emit_fn(gen_t *g, const ir_fn_t *fn) {
    g->fn = fn;
    g->cur_fn = g->fn_vals[fn->id];
    g->main_result = nullptr;
    g->main_exit = nullptr;
    g->main_has_return = false;
    g->strbuf_alloca = nullptr;
    g->strlen_alloca = nullptr;

    g->slots = fn->slots.len > 0
                   ? arena_alloc_zeroed(g->arena, fn->slots.len * sizeof *g->slots)
                   : nullptr;
    g->slot_is_ptr = fn->slots.len > 0
                         ? arena_alloc_zeroed(g->arena, fn->slots.len * sizeof *g->slot_is_ptr)
                         : nullptr;
    g->vals = fn->nvalues > 0
                  ? arena_alloc_zeroed(g->arena, (size_t)fn->nvalues * sizeof *g->vals)
                  : nullptr;
    g->blocks = arena_alloc_zeroed(g->arena, fn->blocks.len * sizeof *g->blocks);
    g->region_ids.len = 0;
    g->region_allocas.len = 0;
    if ((fn->slots.len > 0 && (g->slots == nullptr || g->slot_is_ptr == nullptr)) ||
        (fn->nvalues > 0 && g->vals == nullptr) || g->blocks == nullptr) {
        g->oom = true;
        return;
    }

    /* Check whether fn uses synthetic IR_ALLOC (non-list) pointers or IR_STR_BUILD. */
    bool has_raw_alloc = false;
    bool has_str_build = false;
    for (size_t i = 0; i < fn->insts.len; i++) {
        if (fn->insts.items[i].op == IR_ALLOC && !type_is_list(g->ir->types, fn->insts.items[i].type)) {
            has_raw_alloc = true;
        } else if (fn->insts.items[i].op == IR_STR_BUILD) {
            has_str_build = true;
        }
    }
    if (has_raw_alloc && fn->slots.len > 0 && fn->nvalues > 0) {
        bool *val_is_ptr = arena_alloc_zeroed(g->arena, (size_t)fn->nvalues * sizeof *val_is_ptr);
        if (val_is_ptr == nullptr) {
            g->oom = true;
            return;
        }
        bool changed = true;
        while (changed) {
            changed = false;
            for (size_t i = 0; i < fn->insts.len; i++) {
                const ir_inst_t *in = &fn->insts.items[i];
                if (in->op == IR_ALLOC && !type_is_list(g->ir->types, in->type) &&
                    in->result < fn->nvalues && !val_is_ptr[in->result]) {
                    val_is_ptr[in->result] = true;
                    changed = true;
                } else if (in->op == IR_STORE_SLOT && in->slot_op.val < fn->nvalues &&
                           in->slot_op.slot < fn->slots.len && val_is_ptr[in->slot_op.val] &&
                           !g->slot_is_ptr[in->slot_op.slot]) {
                    g->slot_is_ptr[in->slot_op.slot] = true;
                    changed = true;
                } else if (in->op == IR_LOAD_SLOT && in->result < fn->nvalues &&
                           in->slot_op.slot < fn->slots.len && g->slot_is_ptr[in->slot_op.slot] &&
                           !val_is_ptr[in->result]) {
                    val_is_ptr[in->result] = true;
                    changed = true;
                }
            }
        }
    }

    for (size_t b = 0; b < fn->blocks.len; b++) {
        const char *label = fn->blocks.items[b].label;
        g->blocks[b] = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn,
                                                     label != nullptr ? label : "bb");
    }
    LLVMPositionBuilderAtEnd(g->builder, g->blocks[0]);

    for (size_t s = 0; s < fn->slots.len; s++) {
        type_id_t st = fn->slots.items[s].type;
        if (st == TYPE_NONE || st == TYPE_UNIT || type_is_sentinel(st)) {
            continue;
        }
        LLVMTypeRef alloca_ty = g->slot_is_ptr[s] ? LLVMPointerTypeInContext(g->ctx, 0)
                                                  : lg_llvm_type_of(g, st);
        if (alloca_ty == nullptr) {
            return;
        }
        char slot_name[32];
        snprintf(slot_name, sizeof slot_name, "slot.%zu", s);
        g->slots[s] = LLVMBuildAlloca(g->builder, alloca_ty, slot_name);
    }

    /* Zero-initialize each slot targeted by IR_RELEASE_SLOT once so first store is safe. */
    bool *zeroed = nullptr;
    if (fn->slots.len > 0) {
        zeroed = arena_alloc_zeroed(g->arena, fn->slots.len * sizeof *zeroed);
        if (zeroed == nullptr) {
            g->oom = true;
            return;
        }
    }
    for (size_t i = 0; i < fn->insts.len; i++) {
        if (fn->insts.items[i].op == IR_RELEASE_SLOT) {
            ir_slot_id_t s = fn->insts.items[i].slot_op.slot;
            if (s < fn->slots.len && g->slots[s] != nullptr && !zeroed[s]) {
                zeroed[s] = true;
                LLVMTypeRef sty = lg_llvm_type_of(g, fn->slots.items[s].type);
                if (sty != nullptr) {
                    LLVMBuildStore(g->builder, LLVMConstNull(sty), g->slots[s]);
                }
            }
        }
    }

    for (size_t i = 0; i < fn->insts.len; i++) {
        const ir_inst_t *in = &fn->insts.items[i];
        if (in->op != IR_REGION_ENTER || find_region_alloca(g, in->scope_id) != nullptr) {
            continue;
        }
        LLVMTypeRef reg_ty = LLVMArrayType2(LLVMInt8TypeInContext(g->ctx), XO_REGION_ABI_SIZE);
        char rname[32];
        snprintf(rname, sizeof rname, "region.%" PRIu32, in->scope_id);
        LLVMValueRef ra = LLVMBuildAlloca(g->builder, reg_ty, rname);
        LLVMSetAlignment(ra, (unsigned)alignof(max_align_t));
        if (!array_push(g->arena, &g->region_ids, in->scope_id) ||
            !array_push(g->arena, &g->region_allocas, ra)) {
            g->oom = true;
            return;
        }
    }

    if (has_str_build) {
        g->strbuf_alloca = LLVMBuildAlloca(g->builder, llvm_strbuf_type(g->ctx), "strbuf");
        g->strlen_alloca = LLVMBuildAlloca(g->builder, LLVMInt64TypeInContext(g->ctx), "strlen");
    }

    bool is_main = !g->per_fn_mode && fn->id == 0;
    if (is_main && fn->return_type != TYPE_UNIT) {
        LLVMTypeRef res_ty = lg_llvm_type_of(g, fn->return_type);
        if (res_ty == nullptr) {
            return;
        }
        g->main_result = LLVMBuildAlloca(g->builder, res_ty, "main.result");
        g->main_exit = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, "main.exit");
    }

    for (uint32_t p = 0; p < fn->nparams; p++) {
        ir_slot_id_t sl = fn->params[p];
        if (g->slots[sl] != nullptr) {
            LLVMBuildStore(g->builder, LLVMGetParam(g->cur_fn, p), g->slots[sl]);
        }
    }

    for (size_t b = 0; b < fn->blocks.len && !g->oom && g->error == nullptr; b++) {
        const ir_block_t *blk = &fn->blocks.items[b];
        if (b > 0) {
            LLVMPositionBuilderAtEnd(g->builder, g->blocks[b]);
        }
        for (uint32_t i = 0; i < blk->inst_count && !g->oom && g->error == nullptr; i++) {
            emit_ir_inst(g, &fn->insts.items[blk->first_inst + i]);
        }
        if (g->oom || g->error != nullptr) {
            return;
        }
        switch (blk->term.kind) {
        case IR_TERM_BR:
            LLVMBuildBr(g->builder, g->blocks[blk->term.target]);
            break;
        case IR_TERM_COND_BR:
            LLVMBuildCondBr(g->builder, g->vals[blk->term.cond],
                            g->blocks[blk->term.target], g->blocks[blk->term.else_bb]);
            break;
        case IR_TERM_RET:
            if (fn->return_type == TYPE_UNIT || blk->term.ret_val == IR_VAL_NONE) {
                LLVMBuildRetVoid(g->builder);
            } else if (is_main && g->main_result != nullptr) {
                LLVMBuildStore(g->builder, g->vals[blk->term.ret_val], g->main_result);
                LLVMBuildBr(g->builder, g->main_exit);
                g->main_has_return = true;
            } else {
                LLVMBuildRet(g->builder, g->vals[blk->term.ret_val]);
            }
            break;
        case IR_TERM_UNREACHABLE:
            LLVMBuildUnreachable(g->builder);
            break;
        default:
            lg_fail(g, "block %zu in fn %" PRIu32 " has no terminator", b, fn->id);
            return;
        }
    }

    if (g->main_exit != nullptr) {
        if (g->main_has_return) {
            LLVMPositionBuilderAtEnd(g->builder, g->main_exit);
            LLVMTypeRef res_ty = lg_llvm_type_of(g, fn->return_type);
            if (res_ty != nullptr) {
                LLVMValueRef val = LLVMBuildLoad2(g->builder, res_ty, g->main_result, "result");
                LLVMBuildRet(g->builder, val);
            }
        } else {
            LLVMDeleteBasicBlock(g->main_exit);
        }
    }
}

static bool init_shapes(gen_t *g) {
    size_t nshapes = g->ir->shapes != nullptr ? g->ir->shapes->len : 0;
    for (size_t s = 0; s < nshapes && !g->oom && g->error == nullptr; s++) {
        char sname[32];
        snprintf(sname, sizeof sname, "xo.shape.%zu", s);
        g->shape_types[s] = LLVMStructCreateNamed(g->ctx, sname);
    }
    for (size_t s = 0; s < nshapes && !g->oom && g->error == nullptr; s++) {
        const shape_info_t *shape = &g->ir->shapes->items[s];
        LLVMTypeRef *ftys = nullptr;
        if (shape->nfields > 0) {
            ftys = arena_alloc(g->arena, (size_t)shape->nfields * sizeof *ftys);
            if (ftys == nullptr) {
                g->oom = true;
                return false;
            }
            for (uint32_t f = 0; f < shape->nfields; f++) {
                ftys[f] = lg_llvm_type_of(g, ir_field_type(g->ir, (shape_id_t)s, f));
                if (ftys[f] == nullptr) {
                    return false;
                }
            }
        }
        LLVMStructSetBody(g->shape_types[s], ftys, shape->nfields, /*Packed=*/0);
    }
    if (nshapes > 0 && !g->oom && g->error == nullptr) {
        g->nshape_descs = (uint32_t)nshapes;
        g->shape_descs = arena_alloc_zeroed(g->arena, nshapes * sizeof *g->shape_descs);
        if (g->shape_descs == nullptr) {
            g->oom = true;
            return false;
        }
        for (size_t s = 0; s < nshapes && !g->oom && g->error == nullptr; s++) {
            const shape_info_t *shape = &g->ir->shapes->items[s];
            g->shape_descs[s].name = shape->name;
            g->shape_descs[s].nfields = shape->nfields;
            if (shape->nfields > 0) {
                g->shape_descs[s].fields =
                    arena_alloc_zeroed(g->arena, shape->nfields * sizeof *g->shape_descs[s].fields);
                if (g->shape_descs[s].fields == nullptr) {
                    g->oom = true;
                    return false;
                }
                for (size_t m = 0; m < shape->members.len; m++) {
                    const shape_member_t *mem = &shape->members.items[m];
                    if (mem->kind != MEMBER_FIELD) {
                        continue;
                    }
                    type_id_t ft = ir_field_type(g->ir, (shape_id_t)s, mem->field_index);
                    g->shape_descs[s].fields[mem->field_index] = (llvmgen_shape_field_t){
                        .name = mem->name,
                        .type = ft,
                        .child_shape = type_shape_id(g->ir->types, ft),
                    };
                }
            }
        }
    }
    return !g->oom && g->error == nullptr;
}

llvmgen_result_t llvmgen_emit(arena_t *arena, const ir_module_t *ir, const char *module_name) {
    llvmgen_result_t res = {0};
    if (arena == nullptr || ir == nullptr || ir->oom || !ir->ok || ir->fns.len == 0) {
        res.error = lg_fmt_error(arena, "cannot generate LLVM IR from an unverified or invalid IR module");
        if (res.error == nullptr) {
            res.oom = true;
        }
        return res;
    }

    size_t ninst = ir->fns.len;
    LLVMContextRef ctx = LLVMContextCreate();
    if (ctx == nullptr) {
        res.oom = true;
        return res;
    }
    LLVMModuleRef mod = LLVMModuleCreateWithNameInContext(module_name != nullptr ? module_name : "xo",
                                                          ctx);
    LLVMBuilderRef builder = LLVMCreateBuilderInContext(ctx);
    if (mod == nullptr || builder == nullptr) {
        if (builder != nullptr) LLVMDisposeBuilder(builder);
        if (mod != nullptr) LLVMDisposeModule(mod);
        LLVMContextDispose(ctx);
        res.oom = true;
        return res;
    }

    size_t nshapes = ir->shapes != nullptr ? ir->shapes->len : 0;
    size_t nstrs = ir->strings.len;
    gen_t g = {
        .arena = arena,
        .ir = ir,
        .ctx = ctx,
        .mod = mod,
        .builder = builder,
        .fn_vals = arena_alloc_zeroed(arena, ninst * sizeof *g.fn_vals),
        .fn_types = arena_alloc_zeroed(arena, ninst * sizeof *g.fn_types),
        .shape_types = nshapes > 0 ? arena_alloc_zeroed(arena, nshapes * sizeof *g.shape_types)
                                   : nullptr,
        .str_vals = nstrs > 0 ? arena_alloc_zeroed(arena, nstrs * sizeof *g.str_vals) : nullptr,
    };
    if (g.fn_vals == nullptr || g.fn_types == nullptr ||
        (nshapes > 0 && g.shape_types == nullptr) || (nstrs > 0 && g.str_vals == nullptr)) {
        g.oom = true;
    }

    if (!g.oom && g.error == nullptr) {
        (void)init_shapes(&g);
    }

    for (size_t i = 0; i < ninst && !g.oom && g.error == nullptr; i++) {
        (void)declare_fn(&g, &ir->fns.items[i]);
    }
    for (size_t i = 0; i < ninst && !g.oom && g.error == nullptr; i++) {
        emit_fn(&g, &ir->fns.items[i]);
    }

    LLVMDisposeBuilder(builder);
    if (g.alloc_dl != nullptr) LLVMDisposeTargetData(g.alloc_dl);
    if (g.alloc_tm != nullptr) LLVMDisposeTargetMachine(g.alloc_tm);

    if (g.oom || g.error != nullptr) {
        LLVMDisposeModule(mod);
        LLVMContextDispose(ctx);
        res.oom = g.oom;
        res.error = g.error;
        return res;
    }

    char *verify_msg = nullptr;
    if (LLVMVerifyModule(mod, LLVMReturnStatusAction, &verify_msg) != 0) {
        res.error = lg_fmt_error(arena, "LLVM module verification failed: %s",
                              verify_msg != nullptr ? verify_msg : "unknown error");
        if (verify_msg != nullptr) LLVMDisposeMessage(verify_msg);
        LLVMDisposeModule(mod);
        LLVMContextDispose(ctx);
        if (res.error == nullptr) res.oom = true;
        return res;
    }
    if (verify_msg != nullptr) LLVMDisposeMessage(verify_msg);

    res.ctx = ctx;
    res.mod = mod;
    res.main_return_type = ir->fns.items[0].return_type;
    res.main_shape_id = type_is_shape(ir->types, res.main_return_type)
                            ? type_shape_id(ir->types, res.main_return_type)
                            : UINT32_MAX;
    res.main_is_list = type_is_list(ir->types, res.main_return_type);
    res.types = ir->types;
    res.shapes_ir = ir->shapes;
    res.shape_field_types = ir->shape_field_types;
    res.shapes = g.shape_descs;
    res.nshapes = g.nshape_descs;
    res.ok = true;
    return res;
}

static bool emit_fn_object_impl(arena_t *arena, const ir_module_t *mod_ir,
                                uint32_t fn_index,
                                const uint8_t (*fn_hashes)[XO_BLAKE3_OUT_LEN],
                                bool hotswap_mode, const uint32_t *fn_slots,
                                const uint8_t **out_obj, size_t *out_size,
                                const char **err_out, xo_profile_t *prof) {
    if (arena == nullptr || mod_ir == nullptr || !mod_ir->ok || mod_ir->oom ||
        fn_hashes == nullptr || fn_index >= mod_ir->fns.len ||
        (hotswap_mode && fn_slots == nullptr) ||
        out_obj == nullptr || out_size == nullptr) {
        if (err_out != nullptr) *err_out = "invalid arguments to llvmgen_emit_fn_object";
        return false;
    }

    uint64_t t_emit0 = prof != nullptr ? xo_now_ns() : 0;
    size_t ninst = mod_ir->fns.len;
    size_t nshapes = mod_ir->shapes != nullptr ? mod_ir->shapes->len : 0;
    size_t nstrs = mod_ir->strings.len;
    char self_sym[70];
    llvmgen_fn_symbol(fn_hashes[fn_index], self_sym);

    LLVMContextRef ctx = LLVMContextCreate();
    if (ctx == nullptr) {
        if (err_out != nullptr) *err_out = "out of memory creating LLVM context";
        return false;
    }
    LLVMModuleRef mod = LLVMModuleCreateWithNameInContext(self_sym, ctx);
    LLVMBuilderRef builder = LLVMCreateBuilderInContext(ctx);
    if (mod == nullptr || builder == nullptr) {
        if (builder != nullptr) LLVMDisposeBuilder(builder);
        if (mod != nullptr) LLVMDisposeModule(mod);
        LLVMContextDispose(ctx);
        if (err_out != nullptr) *err_out = "out of memory creating LLVM module";
        return false;
    }

    gen_t g = {
        .arena = arena,
        .ir = mod_ir,
        .ctx = ctx,
        .mod = mod,
        .builder = builder,
        .fn_vals = arena_alloc_zeroed(arena, ninst * sizeof *g.fn_vals),
        .fn_types = arena_alloc_zeroed(arena, ninst * sizeof *g.fn_types),
        .shape_types = nshapes > 0 ? arena_alloc_zeroed(arena, nshapes * sizeof *g.shape_types)
                                   : nullptr,
        .str_vals = nstrs > 0 ? arena_alloc_zeroed(arena, nstrs * sizeof *g.str_vals) : nullptr,
        .per_fn_mode = true,
        .hotswap_mode = hotswap_mode,
        .fn_hashes = fn_hashes,
        .fn_slots = fn_slots,
    };
    if (g.fn_vals == nullptr || g.fn_types == nullptr ||
        (nshapes > 0 && g.shape_types == nullptr) || (nstrs > 0 && g.str_vals == nullptr)) {
        g.oom = true;
    }

    if (!g.oom && g.error == nullptr && init_shapes(&g) &&
        declare_fn(&g, &mod_ir->fns.items[fn_index])) {
        emit_fn(&g, &mod_ir->fns.items[fn_index]);
    }

    LLVMDisposeBuilder(builder);
    if (g.alloc_dl != nullptr) LLVMDisposeTargetData(g.alloc_dl);
    if (g.alloc_tm != nullptr) LLVMDisposeTargetMachine(g.alloc_tm);

    if (g.oom || g.error != nullptr) {
        LLVMDisposeModule(mod);
        LLVMContextDispose(ctx);
        if (err_out != nullptr) {
            *err_out = g.oom ? "out of memory" : g.error;
        }
        return false;
    }

    char *verify_msg = nullptr;
    if (LLVMVerifyModule(mod, LLVMReturnStatusAction, &verify_msg) != 0) {
        if (err_out != nullptr) {
            *err_out = lg_fmt_error(arena, "LLVM module verification failed for %s: %s",
                                    self_sym, verify_msg != nullptr ? verify_msg : "unknown error");
        }
        if (verify_msg != nullptr) LLVMDisposeMessage(verify_msg);
        LLVMDisposeModule(mod);
        LLVMContextDispose(ctx);
        return false;
    }
    if (verify_msg != nullptr) LLVMDisposeMessage(verify_msg);
    if (prof != nullptr) {
        prof->llvm_emit_ns += xo_now_ns() - t_emit0;
    }

    llvmgen_result_t tmp = {
        .ctx = ctx,
        .mod = mod,
        .ok = true,
    };
    bool ok = lg_emit_module_to_bytes(arena, &tmp, "default<O2>", out_obj, out_size, prof);
    if (!ok && err_out != nullptr) {
        *err_out = tmp.oom ? "out of memory" : tmp.error;
    }
    llvmgen_dispose(&tmp);
    return ok;
}

bool llvmgen_emit_fn_object(arena_t *arena, const ir_module_t *mod_ir,
                            uint32_t fn_index,
                            const uint8_t (*fn_hashes)[XO_BLAKE3_OUT_LEN],
                            const uint8_t **out_obj, size_t *out_size,
                            const char **err_out, xo_profile_t *prof) {
    return emit_fn_object_impl(arena, mod_ir, fn_index, fn_hashes, false, nullptr,
                               out_obj, out_size, err_out, prof);
}

bool llvmgen_emit_fn_object_hotswap(arena_t *arena, const ir_module_t *mod_ir,
                                    uint32_t fn_index,
                                    const uint8_t (*fn_hashes)[XO_BLAKE3_OUT_LEN],
                                    const uint32_t *fn_slots,
                                    const uint8_t **out_obj, size_t *out_size,
                                    const char **err_out, xo_profile_t *prof) {
    return emit_fn_object_impl(arena, mod_ir, fn_index, fn_hashes, true, fn_slots,
                               out_obj, out_size, err_out, prof);
}

bool llvmgen_emit_glue_object(arena_t *arena, const ir_module_t *mod_ir,
                              const uint8_t main_hash[XO_BLAKE3_OUT_LEN],
                              bool for_jit, bool with_bench,
                              const uint8_t **out_obj, size_t *out_size,
                              bool *out_uses_wrapper,
                              const char **err_out, xo_profile_t *prof) {
    if (arena == nullptr || mod_ir == nullptr || !mod_ir->ok || mod_ir->oom ||
        mod_ir->fns.len == 0 || main_hash == nullptr ||
        out_obj == nullptr || out_size == nullptr) {
        if (err_out != nullptr) *err_out = "invalid arguments to llvmgen_emit_glue_object";
        return false;
    }

    const ir_fn_t *main_fn = &mod_ir->fns.items[0];
    type_id_t main_ret = main_fn->return_type;
    bool main_is_shape = type_is_shape(mod_ir->types, main_ret);
    bool main_is_list = type_is_list(mod_ir->types, main_ret);
    bool uses_wrapper = main_is_shape || main_ret == TYPE_STR || main_is_list;
    if (out_uses_wrapper != nullptr) {
        *out_uses_wrapper = uses_wrapper;
    }
    if (for_jit && !uses_wrapper) {
        *out_obj = nullptr;
        *out_size = 0;
        return true;
    }

    uint64_t t_emit0 = prof != nullptr ? xo_now_ns() : 0;
    char main_sym[70];
    llvmgen_fn_symbol(main_hash, main_sym);

    LLVMContextRef ctx = LLVMContextCreate();
    if (ctx == nullptr) {
        if (err_out != nullptr) *err_out = "out of memory creating LLVM context";
        return false;
    }
    LLVMModuleRef mod = LLVMModuleCreateWithNameInContext("xo.glue", ctx);
    if (mod == nullptr) {
        LLVMContextDispose(ctx);
        if (err_out != nullptr) *err_out = "out of memory creating LLVM module";
        return false;
    }

    size_t nshapes = mod_ir->shapes != nullptr ? mod_ir->shapes->len : 0;
    gen_t g = {
        .arena = arena,
        .ir = mod_ir,
        .ctx = ctx,
        .mod = mod,
        .shape_types = nshapes > 0 ? arena_alloc_zeroed(arena, nshapes * sizeof *g.shape_types)
                                   : nullptr,
    };
    if (nshapes > 0 && g.shape_types == nullptr) {
        LLVMDisposeModule(mod);
        LLVMContextDispose(ctx);
        if (err_out != nullptr) *err_out = "out of memory";
        return false;
    }
    if (!init_shapes(&g)) {
        LLVMDisposeModule(mod);
        LLVMContextDispose(ctx);
        if (err_out != nullptr) *err_out = g.oom ? "out of memory" : g.error;
        return false;
    }

    LLVMTypeRef main_ret_ty = lg_llvm_type_of(&g, main_ret);
    if (main_ret_ty == nullptr) {
        LLVMDisposeModule(mod);
        LLVMContextDispose(ctx);
        if (err_out != nullptr) *err_out = g.error != nullptr ? g.error : "invalid main return type";
        return false;
    }
    LLVMTypeRef xo_main_ty = LLVMFunctionType(main_ret_ty, nullptr, 0, 0);
    LLVMValueRef xo_main = LLVMAddFunction(mod, main_sym, xo_main_ty);
    LLVMSetLinkage(xo_main, LLVMExternalLinkage);

    llvmgen_result_t tmp = {
        .ctx = ctx,
        .mod = mod,
        .main_return_type = main_ret,
        .main_shape_id = main_is_shape ? type_shape_id(mod_ir->types, main_ret) : UINT32_MAX,
        .main_is_list = main_is_list,
        .types = mod_ir->types,
        .shapes_ir = mod_ir->shapes,
        .shape_field_types = mod_ir->shape_field_types,
        .shapes = g.shape_descs,
        .nshapes = g.nshape_descs,
        .ok = true,
    };

    bool ok = true;
    if (for_jit) {
        ok = lg_emit_main_value_printer(arena, &tmp, main_sym, "xo.main_print", false, false);
        if (ok && with_bench) {
            ok = lg_emit_main_value_printer(arena, &tmp, main_sym, "xo.main_bench", false, false);
        }
    } else if (uses_wrapper) {
        ok = lg_emit_main_value_printer(arena, &tmp, main_sym, "main", true, false);
    } else {
        LLVMTypeRef i32_ty = LLVMInt32TypeInContext(ctx);
        LLVMTypeRef c_main_ty = LLVMFunctionType(i32_ty, nullptr, 0, 0);
        LLVMValueRef c_main = LLVMAddFunction(mod, "main", c_main_ty);
        LLVMSetLinkage(c_main, LLVMExternalLinkage);
        LLVMBuilderRef b = LLVMCreateBuilderInContext(ctx);
        LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(ctx, c_main, "entry");
        LLVMPositionBuilderAtEnd(b, entry);
        bool is_unit = main_ret == TYPE_UNIT;
        LLVMValueRef val = LLVMBuildCall2(b, xo_main_ty, xo_main, nullptr, 0,
                                          is_unit ? "" : "res");
        LLVMValueRef ret_code = nullptr;
        if (is_unit) {
            ret_code = LLVMConstInt(i32_ty, 0, 0);
        } else if (type_is_signed_int(main_ret)) {
            unsigned bits = lg_type_bits(main_ret);
            ret_code = bits < 32 ? LLVMBuildSExt(b, val, i32_ty, "sext")
                                 : (bits > 32 ? LLVMBuildTrunc(b, val, i32_ty, "trunc") : val);
        } else if (type_is_unsigned_int(main_ret)) {
            unsigned bits = lg_type_bits(main_ret);
            ret_code = bits < 32 ? LLVMBuildZExt(b, val, i32_ty, "zext")
                                 : (bits > 32 ? LLVMBuildTrunc(b, val, i32_ty, "trunc") : val);
        } else {
            ret_code = LLVMConstInt(i32_ty, 1, 0);
        }
        LLVMBuildRet(b, ret_code);
        LLVMDisposeBuilder(b);
    }

    if (!ok) {
        if (err_out != nullptr) *err_out = tmp.oom ? "out of memory" : tmp.error;
        llvmgen_dispose(&tmp);
        return false;
    }

    char *verify_msg = nullptr;
    if (LLVMVerifyModule(mod, LLVMReturnStatusAction, &verify_msg) != 0) {
        if (err_out != nullptr) {
            *err_out = lg_fmt_error(arena, "LLVM glue verification failed: %s",
                                    verify_msg != nullptr ? verify_msg : "unknown error");
        }
        if (verify_msg != nullptr) LLVMDisposeMessage(verify_msg);
        llvmgen_dispose(&tmp);
        return false;
    }
    if (verify_msg != nullptr) LLVMDisposeMessage(verify_msg);
    if (prof != nullptr) {
        prof->llvm_emit_ns += xo_now_ns() - t_emit0;
    }

    ok = lg_emit_module_to_bytes(arena, &tmp, "default<O2>", out_obj, out_size, prof);
    if (!ok && err_out != nullptr) {
        *err_out = tmp.oom ? "out of memory" : tmp.error;
    }
    llvmgen_dispose(&tmp);
    return ok;
}

bool lg_run_passes(arena_t *arena, llvmgen_result_t *res, const char *pipeline,
                       LLVMTargetMachineRef tm) {
    LLVMPassBuilderOptionsRef opts = LLVMCreatePassBuilderOptions();
    LLVMErrorRef err = LLVMRunPasses(res->mod, pipeline, tm, opts);
    LLVMDisposePassBuilderOptions(opts);
    if (err != nullptr) {
        res->error = lg_take_llvm_error(arena, err, "LLVM optimization failed");
        res->ok = false;
        if (res->error == nullptr) res->oom = true;
        return false;
    }
    return true;
}

bool llvmgen_print_ir(const llvmgen_result_t *res, FILE *out) {
    if (res == nullptr || !res->ok || res->mod == nullptr || out == nullptr) {
        return false;
    }
    char *ir = LLVMPrintModuleToString(res->mod);
    if (ir == nullptr) {
        return false;
    }
    size_t len = strlen(ir);
    bool ok = fwrite(ir, 1, len, out) == len && fflush(out) == 0;
    LLVMDisposeMessage(ir);
    return ok;
}

bool lg_emit_main_value_printer(arena_t *arena, llvmgen_result_t *res,
                                const char *target_fn_name, const char *fn_name,
                                bool returns_i32, bool print_it) {
    LLVMValueRef xo_main = LLVMGetNamedFunction(res->mod, target_fn_name);
    if (xo_main == nullptr) {
        res->error = lg_fmt_error(arena, "missing entry function %s", target_fn_name);
        res->ok = false;
        return false;
    }
    LLVMTypeRef ret_ty = returns_i32 ? LLVMInt32TypeInContext(res->ctx)
                                     : LLVMVoidTypeInContext(res->ctx);
    LLVMTypeRef wrap_ty = LLVMFunctionType(ret_ty, nullptr, 0, 0);
    LLVMValueRef wrap = LLVMAddFunction(res->mod, fn_name, wrap_ty);
    LLVMSetLinkage(wrap, LLVMExternalLinkage);

    LLVMBuilderRef builder = LLVMCreateBuilderInContext(res->ctx);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(res->ctx, wrap, "entry");
    LLVMPositionBuilderAtEnd(builder, entry);

    LLVMValueRef val = LLVMBuildCall2(builder, LLVMGlobalGetValueType(xo_main), xo_main, nullptr,
                                      0, "res");
    if (print_it) {
        lg_emit_print_value(arena, res->ctx, res->mod, builder, res->types, res->shapes, res->nshapes,
                         res->main_return_type, val, &res->error, &res->oom);
        if (res->error != nullptr || res->oom) {
            res->ok = false;
            LLVMDisposeBuilder(builder);
            return false;
        }
    }
    /* Release any RC-owned memory returned from `<main>` so runs are leak-free. */
    if (lg_type_is_rc_cap_raw(res->types, res->shapes_ir, res->shape_field_types,
                              res->main_return_type, 0)) {
        lg_emit_rc_op_raw(res->ctx, res->mod, builder, res->types, res->shapes_ir,
                          res->shape_field_types, res->main_return_type, val, false);
    }
    if (returns_i32) {
        /* Non-unit, non-integer top-level return values yield exit code 1. */
        int code = res->main_return_type == TYPE_UNIT ? 0 : 1;
        LLVMBuildRet(builder, LLVMConstInt(ret_ty, (uint64_t)code, 0));
    } else {
        LLVMBuildRetVoid(builder);
    }
    LLVMDisposeBuilder(builder);
    return true;
}

void llvmgen_dispose(llvmgen_result_t *res) {
    if (res == nullptr) {
        return;
    }
    if (res->mod != nullptr) {
        LLVMDisposeModule(res->mod);
        res->mod = nullptr;
    }
    if (res->ctx != nullptr) {
        LLVMContextDispose(res->ctx);
        res->ctx = nullptr;
    }
}
