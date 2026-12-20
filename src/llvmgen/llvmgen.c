/*
 * llvmgen/llvmgen.c - Mechanical xo IR -> LLVM IR codegen, verification,
 * optimization, ORC LLJIT execution, and AOT native object emission.
 *
 * Structure
 * ---------
 * 1. Type and constant mapping helpers.
 * 2. Numeric/string operator helpers (div/rem traps, masked shifts, saturating
 *    float-to-int casts, IEEE-754 unordered float `!=`, `xo_str_eq`).
 * 3. Per-function CFG lowering: entry-block allocas for `ir_fn_t.slots`,
 *    one LLVM basic block per `ir_block_t`, a switch on `ir_op_t` and on
 *    `ir_term_kind_t`. Lexical scope markers (`IR_SCOPE_ENTER` /
 *    `IR_SCOPE_EXIT`) emit no LLVM IR.
 * 4. Shared runtime print helpers and generated `xo.print.<sid>` shape printers.
 * 5. Module verification, `default<O2>` pass pipelines, IR printing,
 *    in-process ORC LLJIT execution, and AOT native object emission.
 */

#include "llvmgen/llvmgen.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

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
static const char *const JIT_OPT_PIPELINE = "default<O2>";

/* Optimization pipeline run on AOT modules before object-file emission. */
static const char *const AOT_OPT_PIPELINE = "default<O2>";

/* Per-module lowering state. */
typedef struct gen_t {
    arena_t *arena;
    const ir_module_t *ir;
    LLVMContextRef ctx;
    LLVMModuleRef mod;
    LLVMBuilderRef builder;

    /* One LLVM function and its LLVMFunctionType per ir_fn_t. */
    LLVMValueRef *fn_vals;
    LLVMTypeRef *fn_types;

    /* One named LLVM struct type (`xo.shape.<id>`) per shape. */
    LLVMTypeRef *shape_types;

    /* Arena-owned shape print metadata (shared with `print(shape)` and result printers). */
    llvmgen_shape_t *shape_descs;
    uint32_t nshape_descs;

    /* One constant `{ ptr, i64 }` fat slice per deduplicated string pool entry. */
    LLVMValueRef *str_vals;
    uint32_t str_counter;

    /* Lazily declared @llvm.trap() intrinsic. */
    LLVMValueRef trap_fn;
    LLVMTypeRef trap_ty;

    /* Lazily created host data layout for IR_ALLOC size/align (never mutates mod). */
    LLVMTargetMachineRef alloc_tm;
    LLVMTargetDataRef alloc_dl;

    /* Current function being emitted. */
    const ir_fn_t *fn;
    LLVMValueRef cur_fn;
    LLVMValueRef *slots;         /* alloca per frame slot (or NULL if unused) */
    bool *slot_is_ptr;           /* true for slots holding IR_ALLOC pointers */
    LLVMValueRef *vals;          /* LLVMValueRef per ir_val_t in current function */
    LLVMBasicBlockRef *blocks;   /* one LLVM basic block per ir_block_t */
    array_t(uint32_t) region_ids;
    array_t(LLVMValueRef) region_allocas;
    LLVMValueRef main_result;    /* `<main>` result alloca when non-unit */
    LLVMBasicBlockRef main_exit;
    bool main_has_return;

    /* Failure state. */
    bool oom;
    const char *error;
} gen_t;

/* Formats an error message into `arena` and returns it (or NULL on OOM). */
[[gnu::format(printf, 2, 3)]]
static const char *fmt_error(arena_t *arena, const char *fmt, ...) {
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
static void fail(gen_t *g, const char *fmt, ...) {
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

/* Converts an LLVMErrorRef into an arena-allocated message and consumes it. */
static const char *take_llvm_error(arena_t *arena, LLVMErrorRef err, const char *prefix) {
    char *raw = LLVMGetErrorMessage(err);
    const char *msg = fmt_error(arena, "%s: %s", prefix, raw != nullptr ? raw : "unknown error");
    if (raw != nullptr) {
        LLVMDisposeErrorMessage(raw);
    }
    return msg;
}

/* Bit width of an integer or float type id; 0 otherwise. */
static unsigned type_bits(type_id_t id) {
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

/* Returns the LLVM literal struct type `{ ptr, i64 }` representing `str`. */
static LLVMTypeRef llvm_str_type(LLVMContextRef ctx) {
    LLVMTypeRef fields[2] = {LLVMPointerTypeInContext(ctx, 0), LLVMInt64TypeInContext(ctx)};
    return LLVMStructTypeInContext(ctx, fields, 2, /*Packed=*/0);
}

/* Maps a checked xo type_id_t to its LLVMTypeRef. */
static LLVMTypeRef llvm_type_of(gen_t *g, type_id_t id) {
    switch (id) {
    case TYPE_UNIT:
        return LLVMVoidTypeInContext(g->ctx);
    case TYPE_BOOL:
        return LLVMInt1TypeInContext(g->ctx);
    case TYPE_I8:
    case TYPE_UI8:
        return LLVMInt8TypeInContext(g->ctx);
    case TYPE_I16:
    case TYPE_UI16:
        return LLVMInt16TypeInContext(g->ctx);
    case TYPE_I32:
    case TYPE_UI32:
        return LLVMInt32TypeInContext(g->ctx);
    case TYPE_I64:
    case TYPE_UI64:
        return LLVMInt64TypeInContext(g->ctx);
    case TYPE_F32:
        return LLVMFloatTypeInContext(g->ctx);
    case TYPE_F64:
        return LLVMDoubleTypeInContext(g->ctx);
    case TYPE_STR:
        return llvm_str_type(g->ctx);
    default: {
        const type_t *t = type_get(g->ir->types, id);
        if (t != nullptr && t->kind == TYPE_KIND_FN) {
            /* Function values are not called indirectly in v0; opaque ptr placeholder. */
            return LLVMPointerTypeInContext(g->ctx, 0);
        }
        if (t != nullptr && t->kind == TYPE_KIND_SHAPE && g->shape_types != nullptr &&
            g->ir->shapes != nullptr && t->shape_id < g->ir->shapes->len) {
            return g->shape_types[t->shape_id];
        }
        fail(g, "cannot lower type id %" PRIu32, id);
        return nullptr;
    }
    }
}

/* Declares (once) and returns `@llvm.trap()`. */
static LLVMValueRef get_trap(gen_t *g) {
    if (g->trap_fn == nullptr) {
        g->trap_ty = LLVMFunctionType(LLVMVoidTypeInContext(g->ctx), nullptr, 0, 0);
        g->trap_fn = LLVMAddFunction(g->mod, "llvm.trap", g->trap_ty);
    }
    return g->trap_fn;
}

/*
 * Emits a conditional branch to a trap block calling @llvm.trap() when `cond`
 * is true, continuing in a fresh `cont_bb` otherwise.
 */
static void emit_trap_if(gen_t *g, LLVMValueRef cond, const char *reason) {
    LLVMBasicBlockRef trap_bb = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, reason);
    LLVMBasicBlockRef cont_bb = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, "ok");
    LLVMBuildCondBr(g->builder, cond, trap_bb, cont_bb);

    LLVMPositionBuilderAtEnd(g->builder, trap_bb);
    LLVMValueRef trap = get_trap(g);
    LLVMBuildCall2(g->builder, g->trap_ty, trap, nullptr, 0, "");
    LLVMBuildUnreachable(g->builder);

    LLVMPositionBuilderAtEnd(g->builder, cont_bb);
}

/* Returns the constant `{ ptr, i64 }` fat slice for string pool entry `str_id`. */
static LLVMValueRef get_str_const(gen_t *g, uint32_t str_id) {
    if (str_id >= g->ir->strings.len) {
        fail(g, "string pool id %" PRIu32 " out of bounds", str_id);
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
    LLVMValueRef parts[2] = {ptr_val, LLVMConstInt(i64_ty, s.len, 0)};
    g->str_vals[str_id] = LLVMConstStructInContext(g->ctx, parts, 2, /*Packed=*/0);
    return g->str_vals[str_id];
}

/* Emits a cast from `val` (type `src`) to `dst`. */
static LLVMValueRef emit_cast(gen_t *g, LLVMValueRef val, type_id_t src, type_id_t dst) {
    if (src == dst) {
        return val;
    }
    LLVMTypeRef dst_ty = llvm_type_of(g, dst);
    if (dst_ty == nullptr) {
        return nullptr;
    }
    bool src_int = type_is_int(src);
    bool dst_int = type_is_int(dst);
    bool src_flt = type_is_float(src);
    bool dst_flt = type_is_float(dst);
    unsigned src_bits = type_bits(src);
    unsigned dst_bits = type_bits(dst);

    if (src_int && dst_int) {
        if (dst_bits < src_bits) {
            return LLVMBuildTrunc(g->builder, val, dst_ty, "trunc");
        }
        if (dst_bits > src_bits) {
            return type_is_signed_int(src) ? LLVMBuildSExt(g->builder, val, dst_ty, "sext")
                                           : LLVMBuildZExt(g->builder, val, dst_ty, "zext");
        }
        /* Same bit width (e.g. i32 <-> ui32): identical two's-complement bits. */
        return val;
    }
    if (src_int && dst_flt) {
        return type_is_signed_int(src) ? LLVMBuildSIToFP(g->builder, val, dst_ty, "sitofp")
                                       : LLVMBuildUIToFP(g->builder, val, dst_ty, "uitofp");
    }
    if (src_flt && dst_int) {
        /* Saturating conversion: NaN -> 0, out-of-range/Inf -> integer min/max. */
        LLVMTypeRef src_ty = llvm_type_of(g, src);
        if (src_ty == nullptr) {
            return nullptr;
        }
        bool dst_sig = type_is_signed_int(dst);
        const char *name = dst_sig ? "llvm.fptosi.sat" : "llvm.fptoui.sat";
        unsigned intr_id = LLVMLookupIntrinsicID(name, strlen(name));
        if (intr_id == 0) {
            fail(g, "missing LLVM intrinsic %s", name);
            return nullptr;
        }
        LLVMTypeRef overload_tys[2] = {dst_ty, src_ty};
        LLVMValueRef intr_fn = LLVMGetIntrinsicDeclaration(g->mod, intr_id, overload_tys, 2);
        LLVMTypeRef intr_ty = LLVMIntrinsicGetType(g->ctx, intr_id, overload_tys, 2);
        LLVMValueRef args[1] = {val};
        return LLVMBuildCall2(g->builder, intr_ty, intr_fn, args, 1,
                              dst_sig ? "fptosi.sat" : "fptoui.sat");
    }
    if (src_flt && dst_flt) {
        if (dst_bits < src_bits) {
            return LLVMBuildFPTrunc(g->builder, val, dst_ty, "fptrunc");
        }
        if (dst_bits > src_bits) {
            return LLVMBuildFPExt(g->builder, val, dst_ty, "fpext");
        }
        return val;
    }
    fail(g, "unsupported cast from type %" PRIu32 " to %" PRIu32, src, dst);
    return nullptr;
}

/* Emits equality (`==`/`===`) or inequality (`!=`/`!==`) for primitive type `ty` or `str`. */
static LLVMValueRef emit_eq(gen_t *g, LLVMValueRef lhs, LLVMValueRef rhs, type_id_t ty,
                            bool negate) {
    if (ty == TYPE_STR) {
        LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
        LLVMTypeRef i64_ty = LLVMInt64TypeInContext(g->ctx);
        LLVMTypeRef i8_ty = LLVMInt8TypeInContext(g->ctx);
        LLVMTypeRef params[4] = {ptr_ty, i64_ty, ptr_ty, i64_ty};
        LLVMTypeRef fn_ty = LLVMFunctionType(i8_ty, params, 4, 0);
        LLVMValueRef fn = LLVMGetNamedFunction(g->mod, "xo_str_eq");
        if (fn == nullptr) {
            fn = LLVMAddFunction(g->mod, "xo_str_eq", fn_ty);
        }
        LLVMValueRef args[4] = {
            LLVMBuildExtractValue(g->builder, lhs, 0, "aptr"),
            LLVMBuildExtractValue(g->builder, lhs, 1, "alen"),
            LLVMBuildExtractValue(g->builder, rhs, 0, "bptr"),
            LLVMBuildExtractValue(g->builder, rhs, 1, "blen"),
        };
        LLVMValueRef raw = LLVMBuildCall2(g->builder, fn_ty, fn, args, 4, "streq");
        LLVMIntPredicate pred = negate ? LLVMIntEQ : LLVMIntNE;
        return LLVMBuildICmp(g->builder, pred, raw, LLVMConstInt(i8_ty, 0, 0),
                             negate ? "sne" : "seq");
    }
    if (type_is_float(ty)) {
        /* IEEE-754: NaN != NaN is true (unordered); ==/=== stays ordered. */
        LLVMRealPredicate pred = negate ? LLVMRealUNE : LLVMRealOEQ;
        return LLVMBuildFCmp(g->builder, pred, lhs, rhs, negate ? "fne" : "feq");
    }
    LLVMIntPredicate pred = negate ? LLVMIntNE : LLVMIntEQ;
    return LLVMBuildICmp(g->builder, pred, lhs, rhs, negate ? "ne" : "eq");
}

/*
 * Emits a checked integer division or remainder (`/` or `%`).
 * Traps on divisor == 0, and for signed types also on INT_MIN / -1 and
 * INT_MIN % -1 so LLVM never sees immediate UB.
 */
static LLVMValueRef emit_int_divrem(gen_t *g, LLVMValueRef lhs, LLVMValueRef rhs, type_id_t ty,
                                    bool is_rem) {
    LLVMTypeRef int_ty = llvm_type_of(g, ty);
    LLVMValueRef zero = LLVMConstInt(int_ty, 0, 0);
    LLVMValueRef is_zero = LLVMBuildICmp(g->builder, LLVMIntEQ, rhs, zero, "divzero");
    if (type_is_signed_int(ty)) {
        unsigned bits = type_bits(ty);
        uint64_t min_bits = UINT64_C(1) << (bits - 1);
        LLVMValueRef int_min = LLVMConstInt(int_ty, min_bits, 0);
        LLVMValueRef neg_one = LLVMConstAllOnes(int_ty);
        LLVMValueRef lhs_min = LLVMBuildICmp(g->builder, LLVMIntEQ, lhs, int_min, "is_min");
        LLVMValueRef rhs_m1 = LLVMBuildICmp(g->builder, LLVMIntEQ, rhs, neg_one, "is_neg1");
        LLVMValueRef overflow = LLVMBuildAnd(g->builder, lhs_min, rhs_m1, "divovf");
        LLVMValueRef bad = LLVMBuildOr(g->builder, is_zero, overflow, "divbad");
        emit_trap_if(g, bad, "divtrap");
        return is_rem ? LLVMBuildSRem(g->builder, lhs, rhs, "srem")
                      : LLVMBuildSDiv(g->builder, lhs, rhs, "sdiv");
    }
    emit_trap_if(g, is_zero, "divtrap");
    return is_rem ? LLVMBuildURem(g->builder, lhs, rhs, "urem")
                  : LLVMBuildUDiv(g->builder, lhs, rhs, "udiv");
}

/* Emits a shift (`<<` or `>>`) with the count masked to `bit_width - 1`. */
static LLVMValueRef emit_shift(gen_t *g, LLVMValueRef lhs, LLVMValueRef rhs, type_id_t ty,
                               bool is_right) {
    LLVMTypeRef int_ty = llvm_type_of(g, ty);
    unsigned bits = type_bits(ty);
    LLVMValueRef mask = LLVMConstInt(int_ty, (uint64_t)(bits - 1), 0);
    LLVMValueRef count = LLVMBuildAnd(g->builder, rhs, mask, "shamt");
    if (!is_right) {
        return LLVMBuildShl(g->builder, lhs, count, "shl");
    }
    return type_is_signed_int(ty) ? LLVMBuildAShr(g->builder, lhs, count, "ashr")
                                  : LLVMBuildLShr(g->builder, lhs, count, "lshr");
}

static LLVMValueRef emit_binary_op(gen_t *g, token_kind_t op, LLVMValueRef lhs, LLVMValueRef rhs,
                                   type_id_t op_ty) {
    bool is_flt = type_is_float(op_ty);
    bool is_sig = type_is_signed_int(op_ty);
    switch (op) {
    case TOK_PLUS:
        return is_flt ? LLVMBuildFAdd(g->builder, lhs, rhs, "fadd")
                      : LLVMBuildAdd(g->builder, lhs, rhs, "add");
    case TOK_MINUS:
        return is_flt ? LLVMBuildFSub(g->builder, lhs, rhs, "fsub")
                      : LLVMBuildSub(g->builder, lhs, rhs, "sub");
    case TOK_STAR:
        return is_flt ? LLVMBuildFMul(g->builder, lhs, rhs, "fmul")
                      : LLVMBuildMul(g->builder, lhs, rhs, "mul");
    case TOK_SLASH:
        return is_flt ? LLVMBuildFDiv(g->builder, lhs, rhs, "fdiv")
                      : emit_int_divrem(g, lhs, rhs, op_ty, false);
    case TOK_PERCENT:
        return emit_int_divrem(g, lhs, rhs, op_ty, true);
    case TOK_AMP:
        return LLVMBuildAnd(g->builder, lhs, rhs, "band");
    case TOK_PIPE:
        return LLVMBuildOr(g->builder, lhs, rhs, "bor");
    case TOK_CARET:
        return LLVMBuildXor(g->builder, lhs, rhs, "bxor");
    case TOK_LT_LT:
        return emit_shift(g, lhs, rhs, op_ty, false);
    case TOK_GT_GT:
        return emit_shift(g, lhs, rhs, op_ty, true);
    case TOK_LT:
        return is_flt ? LLVMBuildFCmp(g->builder, LLVMRealOLT, lhs, rhs, "flt")
                      : LLVMBuildICmp(g->builder, is_sig ? LLVMIntSLT : LLVMIntULT, lhs, rhs, "lt");
    case TOK_LT_EQ:
        return is_flt
                   ? LLVMBuildFCmp(g->builder, LLVMRealOLE, lhs, rhs, "fle")
                   : LLVMBuildICmp(g->builder, is_sig ? LLVMIntSLE : LLVMIntULE, lhs, rhs, "le");
    case TOK_GT:
        return is_flt ? LLVMBuildFCmp(g->builder, LLVMRealOGT, lhs, rhs, "fgt")
                      : LLVMBuildICmp(g->builder, is_sig ? LLVMIntSGT : LLVMIntUGT, lhs, rhs, "gt");
    case TOK_GT_EQ:
        return is_flt
                   ? LLVMBuildFCmp(g->builder, LLVMRealOGE, lhs, rhs, "fge")
                   : LLVMBuildICmp(g->builder, is_sig ? LLVMIntSGE : LLVMIntUGE, lhs, rhs, "ge");
    case TOK_EQ_EQ:
    case TOK_EQ_EQ_EQ:
        return emit_eq(g, lhs, rhs, op_ty, false);
    case TOK_BANG_EQ:
    case TOK_BANG_EQ_EQ:
        return emit_eq(g, lhs, rhs, op_ty, true);
    default:
        fail(g, "unsupported binary operator %s", token_kind_name(op));
        return nullptr;
    }
}

static LLVMValueRef emit_unary_op(gen_t *g, token_kind_t op, LLVMValueRef val, type_id_t ty) {
    if (op == TOK_MINUS) {
        return type_is_float(ty) ? LLVMBuildFNeg(g->builder, val, "fneg")
                                 : LLVMBuildNeg(g->builder, val, "neg");
    }
    if (op == TOK_BANG) {
        LLVMValueRef one = LLVMConstInt(LLVMInt1TypeInContext(g->ctx), 1, 0);
        return LLVMBuildXor(g->builder, val, one, "lnot");
    }
    if (op == TOK_TILDE) {
        return LLVMBuildXor(g->builder, val, LLVMConstAllOnes(llvm_type_of(g, ty)), "bnot");
    }
    fail(g, "unsupported unary operator %s", token_kind_name(op));
    return nullptr;
}

static LLVMValueRef get_rt_helper(LLVMModuleRef mod, LLVMContextRef ctx, const char *name,
                                  LLVMTypeRef *params, unsigned nparams, LLVMTypeRef *ty_out);

static LLVMValueRef emit_shape_printer_raw(arena_t *arena, LLVMContextRef ctx, LLVMModuleRef mod,
                                           const llvmgen_shape_t *shapes, uint32_t nshapes,
                                           shape_id_t sid, const char **err_out, bool *oom_out);

/* Emits a call to the runtime print helper matching `ty` (followed by a newline). */
static void emit_print_value(arena_t *arena, LLVMContextRef ctx, LLVMModuleRef mod,
                             LLVMBuilderRef builder, const llvmgen_shape_t *shapes,
                             uint32_t nshapes, type_id_t ty, LLVMValueRef val,
                             const char **err_out, bool *oom_out) {
    if (type_is_signed_int(ty)) {
        LLVMTypeRef i64_ty = LLVMInt64TypeInContext(ctx);
        if (type_bits(ty) < 64) {
            val = LLVMBuildSExt(builder, val, i64_ty, "sext");
        }
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef fn = get_rt_helper(mod, ctx, "xo_print_i64", &i64_ty, 1, &fn_ty);
        LLVMValueRef args[1] = {val};
        LLVMBuildCall2(builder, fn_ty, fn, args, 1, "");
    } else if (type_is_unsigned_int(ty)) {
        LLVMTypeRef i64_ty = LLVMInt64TypeInContext(ctx);
        if (type_bits(ty) < 64) {
            val = LLVMBuildZExt(builder, val, i64_ty, "zext");
        }
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef fn = get_rt_helper(mod, ctx, "xo_print_ui64", &i64_ty, 1, &fn_ty);
        LLVMValueRef args[1] = {val};
        LLVMBuildCall2(builder, fn_ty, fn, args, 1, "");
    } else if (ty == TYPE_BOOL) {
        LLVMTypeRef i8_ty = LLVMInt8TypeInContext(ctx);
        val = LLVMBuildZExt(builder, val, i8_ty, "zext");
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef fn = get_rt_helper(mod, ctx, "xo_print_bool", &i8_ty, 1, &fn_ty);
        LLVMValueRef args[1] = {val};
        LLVMBuildCall2(builder, fn_ty, fn, args, 1, "");
    } else if (ty == TYPE_F32) {
        LLVMTypeRef f32_ty = LLVMFloatTypeInContext(ctx);
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef fn = get_rt_helper(mod, ctx, "xo_print_f32", &f32_ty, 1, &fn_ty);
        LLVMValueRef args[1] = {val};
        LLVMBuildCall2(builder, fn_ty, fn, args, 1, "");
    } else if (ty == TYPE_F64) {
        LLVMTypeRef f64_ty = LLVMDoubleTypeInContext(ctx);
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef fn = get_rt_helper(mod, ctx, "xo_print_f64", &f64_ty, 1, &fn_ty);
        LLVMValueRef args[1] = {val};
        LLVMBuildCall2(builder, fn_ty, fn, args, 1, "");
    } else if (ty == TYPE_STR) {
        LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(ctx, 0);
        LLVMTypeRef i64_ty = LLVMInt64TypeInContext(ctx);
        LLVMTypeRef params[2] = {ptr_ty, i64_ty};
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef fn = get_rt_helper(mod, ctx, "xo_print_bytes", params, 2, &fn_ty);
        LLVMValueRef args[2] = {
            LLVMBuildExtractValue(builder, val, 0, "sptr"),
            LLVMBuildExtractValue(builder, val, 1, "slen"),
        };
        LLVMBuildCall2(builder, fn_ty, fn, args, 2, "");
    } else if (shapes != nullptr) {
        for (uint32_t sid = 0; sid < nshapes; sid++) {
            char sname[32];
            snprintf(sname, sizeof sname, "xo.shape.%" PRIu32, sid);
            if (LLVMTypeOf(val) == LLVMGetTypeByName2(ctx, sname)) {
                LLVMValueRef pfn =
                    emit_shape_printer_raw(arena, ctx, mod, shapes, nshapes, sid, err_out, oom_out);
                if (pfn == nullptr) {
                    return;
                }
                LLVMValueRef pargs[1] = {val};
                LLVMBuildCall2(builder, LLVMGlobalGetValueType(pfn), pfn, pargs, 1, "");
                LLVMTypeRef nl_ty = nullptr;
                LLVMValueRef nl_fn = get_rt_helper(mod, ctx, "xo_write_nl", nullptr, 0, &nl_ty);
                LLVMBuildCall2(builder, nl_ty, nl_fn, nullptr, 0, "");
                return;
            }
        }
    }
}

static constexpr size_t XO_REGION_ABI_SIZE =
    ((sizeof(xo_region_t) + alignof(max_align_t) - 1) / alignof(max_align_t)) *
    alignof(max_align_t);

static_assert(XO_REGION_ABI_SIZE >= sizeof(xo_region_t),
              "opaque LLVM region byte array must cover xo_region_t");

/* Looks up or declares a runtime helper with arbitrary return type. */
static LLVMValueRef get_rt_fn(LLVMModuleRef mod, LLVMContextRef ctx, const char *name,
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

/* Looks up the entry-block `xo_region_t` alloca for scope `scope_id`. */
static LLVMValueRef find_region_alloca(const gen_t *g, uint32_t scope_id) {
    for (size_t i = 0; i < g->region_ids.len; i++) {
        if (g->region_ids.items[i] == scope_id) {
            return g->region_allocas.items[i];
        }
    }
    return nullptr;
}

/* Lazily creates a host target data layout for computing IR_ALLOC sizes/alignments. */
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
        fail(g, "failed to get target for IR_ALLOC layout '%s': %s", triple,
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
        fail(g, "failed to create target machine for IR_ALLOC layout");
        return nullptr;
    }
    g->alloc_dl = LLVMCreateTargetDataLayout(g->alloc_tm);
    return g->alloc_dl;
}

/* Declares the LLVM function header for one ir_fn_t. */
static bool declare_fn(gen_t *g, const ir_fn_t *fn) {
    LLVMTypeRef ret_ty = llvm_type_of(g, fn->return_type);
    if (ret_ty == nullptr) {
        return false;
    }
    LLVMTypeRef *param_tys = nullptr;
    if (fn->nparams > 0) {
        param_tys = arena_alloc(g->arena, (size_t)fn->nparams * sizeof *param_tys);
        if (param_tys == nullptr) {
            g->oom = true;
            return false;
        }
        for (uint32_t i = 0; i < fn->nparams; i++) {
            type_id_t pt = fn->slots.items[fn->params[i]].type;
            param_tys[i] = llvm_type_of(g, pt);
            if (param_tys[i] == nullptr) {
                return false;
            }
        }
    }
    LLVMTypeRef fn_ty = LLVMFunctionType(ret_ty, param_tys, fn->nparams, /*IsVarArg=*/0);
    char name[32];
    snprintf(name, sizeof name, "xo.%" PRIu32, fn->id);
    LLVMValueRef llvm_fn = LLVMAddFunction(g->mod, name, fn_ty);
    LLVMSetLinkage(llvm_fn, LLVMExternalLinkage);
    g->fn_types[fn->id] = fn_ty;
    g->fn_vals[fn->id] = llvm_fn;
    return true;
}

/* Emits one IR instruction inside the current basic block. */
static void emit_ir_inst(gen_t *g, const ir_inst_t *in) {
    const ir_fn_t *fn = g->fn;
    LLVMValueRef out = nullptr;

    switch (in->op) {
    case IR_CONST_INT: {
        LLVMTypeRef ty = llvm_type_of(g, in->type);
        if (ty == nullptr) {
            return;
        }
        unsigned bits = type_bits(in->type);
        /* Mask to the type width: LLVM's LLVMConstInt(..., SignExtend=0) does not
         * clear high bits above `bits`, which breaks constant folding of sdiv/srem/ashr. */
        uint64_t masked = bits < 64 ? (in->ival & ((UINT64_C(1) << bits) - 1)) : in->ival;
        out = LLVMConstInt(ty, masked, /*SignExtend=*/0);
        break;
    }
    case IR_CONST_FLOAT: {
        LLVMTypeRef ty = llvm_type_of(g, in->type);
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
        LLVMTypeRef obj_ty = llvm_type_of(g, in->type);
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
                fail(g, "IR_ALLOC references missing region %" PRIu32, in->alloc.scope_id);
                return;
            }
            LLVMTypeRef params[3] = {ptr_ty, i64_ty, i64_ty};
            LLVMTypeRef fn_ty = nullptr;
            LLVMValueRef rfn = get_rt_fn(g->mod, g->ctx, "xo_region_alloc", ptr_ty, params, 3,
                                         &fn_ty);
            LLVMValueRef args[3] = {reg, sz_val, al_val};
            out = LLVMBuildCall2(g->builder, fn_ty, rfn, args, 3, "ralloc");
        } else {
            LLVMTypeRef params[3] = {i64_ty, i64_ty, ptr_ty};
            LLVMTypeRef fn_ty = nullptr;
            LLVMValueRef rfn = get_rt_fn(g->mod, g->ctx, "xo_rc_alloc", ptr_ty, params, 3,
                                         &fn_ty);
            LLVMValueRef args[3] = {sz_val, al_val, LLVMConstNull(ptr_ty)};
            out = LLVMBuildCall2(g->builder, fn_ty, rfn, args, 3, "rcalloc");
        }
        break;
    }
    case IR_PTR_LOAD: {
        LLVMTypeRef load_ty = llvm_type_of(g, in->type);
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
                                  : llvm_type_of(g, in->type);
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
        LLVMBuildStore(g->builder, g->vals[in->field_set.val], ptr);
        return;
    }
    case IR_BINOP:
        out = emit_binary_op(g, in->tok_op, g->vals[in->binop.lhs], g->vals[in->binop.rhs],
                             in->aux_type);
        break;
    case IR_UNOP:
        out = emit_unary_op(g, in->tok_op, g->vals[in->unop.operand], in->type);
        break;
    case IR_CAST:
        out = emit_cast(g, g->vals[in->unop.operand], in->aux_type, in->type);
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
        out = LLVMBuildCall2(g->builder, g->fn_types[in->call.target], g->fn_vals[in->call.target],
                             args, in->call.arg_count, name);
        break;
    }
    case IR_PRINT:
        emit_print_value(g->arena, g->ctx, g->mod, g->builder, g->shape_descs, g->nshape_descs,
                         in->aux_type, g->vals[in->unop.operand], &g->error, &g->oom);
        return;
    case IR_SCOPE_ENTER:
    case IR_SCOPE_EXIT:
        /* Scope markers are metadata for region inference; no LLVM IR. */
        return;
    case IR_REGION_ENTER: {
        LLVMValueRef reg = find_region_alloca(g, in->scope_id);
        if (reg == nullptr) {
            fail(g, "IR_REGION_ENTER missing entry alloca for scope %" PRIu32, in->scope_id);
            return;
        }
        LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef rfn = get_rt_helper(g->mod, g->ctx, "xo_region_init", &ptr_ty, 1, &fn_ty);
        LLVMValueRef args[1] = {reg};
        LLVMBuildCall2(g->builder, fn_ty, rfn, args, 1, "");
        return;
    }
    case IR_REGION_EXIT: {
        LLVMValueRef reg = find_region_alloca(g, in->scope_id);
        if (reg == nullptr) {
            fail(g, "IR_REGION_EXIT missing entry alloca for scope %" PRIu32, in->scope_id);
            return;
        }
        LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(g->ctx, 0);
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef rfn = get_rt_helper(g->mod, g->ctx, "xo_region_destroy", &ptr_ty, 1, &fn_ty);
        LLVMValueRef args[1] = {reg};
        LLVMBuildCall2(g->builder, fn_ty, rfn, args, 1, "");
        return;
    }
    }

    if (in->result != IR_VAL_NONE) {
        g->vals[in->result] = out;
    }
}

/* Emits one `ir_fn_t` into its pre-declared LLVM function. */
static void emit_fn(gen_t *g, const ir_fn_t *fn) {
    g->fn = fn;
    g->cur_fn = g->fn_vals[fn->id];
    g->main_result = nullptr;
    g->main_exit = nullptr;
    g->main_has_return = false;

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

    /* Identify slots that directly hold IR_ALLOC pointers (vs stack structs). */
    bool has_alloc = false;
    for (size_t i = 0; i < fn->insts.len; i++) {
        if (fn->insts.items[i].op == IR_ALLOC) {
            has_alloc = true;
            break;
        }
    }
    if (has_alloc && fn->slots.len > 0 && fn->nvalues > 0) {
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
                if (in->op == IR_ALLOC && in->result < fn->nvalues && !val_is_ptr[in->result]) {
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

    /* Create one LLVM basic block per IR block up front. */
    for (size_t b = 0; b < fn->blocks.len; b++) {
        const char *label = fn->blocks.items[b].label;
        g->blocks[b] = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn,
                                                     label != nullptr ? label : "bb");
    }

    LLVMPositionBuilderAtEnd(g->builder, g->blocks[0]);

    /* Allocate one entry-block alloca per used frame slot. */
    for (size_t s = 0; s < fn->slots.len; s++) {
        type_id_t st = fn->slots.items[s].type;
        if (st == TYPE_NONE || st == TYPE_UNIT || type_is_sentinel(st)) {
            continue;
        }
        LLVMTypeRef alloca_ty = g->slot_is_ptr[s] ? LLVMPointerTypeInContext(g->ctx, 0)
                                                  : llvm_type_of(g, st);
        if (alloca_ty == nullptr) {
            return;
        }
        char slot_name[32];
        snprintf(slot_name, sizeof slot_name, "slot.%zu", s);
        g->slots[s] = LLVMBuildAlloca(g->builder, alloca_ty, slot_name);
    }

    /* Allocate one entry-block xo_region_t header per region scope in this function. */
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

    bool is_main = fn->id == 0;
    if (is_main && fn->return_type != TYPE_UNIT) {
        LLVMTypeRef res_ty = llvm_type_of(g, fn->return_type);
        if (res_ty == nullptr) {
            return;
        }
        g->main_result = LLVMBuildAlloca(g->builder, res_ty, "main.result");
        g->main_exit = LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, "main.exit");
    }

    /* Store incoming parameters (receiver first for methods) into their slots. */
    for (uint32_t p = 0; p < fn->nparams; p++) {
        ir_slot_id_t sl = fn->params[p];
        if (g->slots[sl] != nullptr) {
            LLVMBuildStore(g->builder, LLVMGetParam(g->cur_fn, p), g->slots[sl]);
        }
    }

    /* Emit every block's instructions and terminator in order. */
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
            fail(g, "block %zu in fn %" PRIu32 " has no terminator", b, fn->id);
            return;
        }
    }

    if (g->main_exit != nullptr) {
        if (g->main_has_return) {
            LLVMPositionBuilderAtEnd(g->builder, g->main_exit);
            LLVMTypeRef res_ty = llvm_type_of(g, fn->return_type);
            if (res_ty != nullptr) {
                LLVMValueRef val = LLVMBuildLoad2(g->builder, res_ty, g->main_result, "result");
                LLVMBuildRet(g->builder, val);
            }
        } else {
            LLVMDeleteBasicBlock(g->main_exit);
        }
    }
}

llvmgen_result_t llvmgen_emit(arena_t *arena, const ir_module_t *ir, const char *module_name) {
    llvmgen_result_t res = {0};
    if (arena == nullptr || ir == nullptr || ir->oom || !ir->ok || ir->fns.len == 0) {
        res.error = fmt_error(arena, "cannot generate LLVM IR from an unverified or invalid IR module");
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
        if (builder != nullptr) {
            LLVMDisposeBuilder(builder);
        }
        if (mod != nullptr) {
            LLVMDisposeModule(mod);
        }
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

    /* Declare named struct types first so nested shapes work in any order. */
    for (size_t s = 0; s < nshapes && !g.oom && g.error == nullptr; s++) {
        char sname[32];
        snprintf(sname, sizeof sname, "xo.shape.%zu", s);
        g.shape_types[s] = LLVMStructCreateNamed(ctx, sname);
    }
    for (size_t s = 0; s < nshapes && !g.oom && g.error == nullptr; s++) {
        const shape_info_t *shape = &ir->shapes->items[s];
        LLVMTypeRef *ftys = nullptr;
        if (shape->nfields > 0) {
            ftys = arena_alloc(arena, (size_t)shape->nfields * sizeof *ftys);
            if (ftys == nullptr) {
                g.oom = true;
                break;
            }
            for (uint32_t f = 0; f < shape->nfields; f++) {
                ftys[f] = llvm_type_of(&g, ir_field_type(ir, (shape_id_t)s, f));
                if (ftys[f] == nullptr) {
                    break;
                }
            }
        }
        if (!g.oom && g.error == nullptr) {
            LLVMStructSetBody(g.shape_types[s], ftys, shape->nfields, /*Packed=*/0);
        }
    }

    /* Build arena-owned shape print metadata before emitting bodies (needed by IR_PRINT). */
    if (nshapes > 0 && !g.oom && g.error == nullptr) {
        g.nshape_descs = (uint32_t)nshapes;
        g.shape_descs = arena_alloc_zeroed(arena, nshapes * sizeof *g.shape_descs);
        if (g.shape_descs == nullptr) {
            g.oom = true;
        }
        for (size_t s = 0; s < nshapes && !g.oom && g.error == nullptr; s++) {
            const shape_info_t *shape = &ir->shapes->items[s];
            g.shape_descs[s].name = shape->name;
            g.shape_descs[s].nfields = shape->nfields;
            if (shape->nfields > 0) {
                g.shape_descs[s].fields =
                    arena_alloc_zeroed(arena, shape->nfields * sizeof *g.shape_descs[s].fields);
                if (g.shape_descs[s].fields == nullptr) {
                    g.oom = true;
                    break;
                }
                for (size_t m = 0; m < shape->members.len; m++) {
                    const shape_member_t *mem = &shape->members.items[m];
                    if (mem->kind != MEMBER_FIELD) {
                        continue;
                    }
                    type_id_t ft = ir_field_type(ir, (shape_id_t)s, mem->field_index);
                    g.shape_descs[s].fields[mem->field_index] = (llvmgen_shape_field_t){
                        .name = mem->name,
                        .type = ft,
                        .child_shape = type_shape_id(ir->types, ft),
                    };
                }
            }
        }
    }

    for (size_t i = 0; i < ninst && !g.oom && g.error == nullptr; i++) {
        (void)declare_fn(&g, &ir->fns.items[i]);
    }
    for (size_t i = 0; i < ninst && !g.oom && g.error == nullptr; i++) {
        emit_fn(&g, &ir->fns.items[i]);
    }

    LLVMDisposeBuilder(builder);
    if (g.alloc_dl != nullptr) {
        LLVMDisposeTargetData(g.alloc_dl);
    }
    if (g.alloc_tm != nullptr) {
        LLVMDisposeTargetMachine(g.alloc_tm);
    }

    if (g.oom || g.error != nullptr) {
        LLVMDisposeModule(mod);
        LLVMContextDispose(ctx);
        res.oom = g.oom;
        res.error = g.error;
        return res;
    }

    char *verify_msg = nullptr;
    if (LLVMVerifyModule(mod, LLVMReturnStatusAction, &verify_msg) != 0) {
        res.error = fmt_error(arena, "LLVM module verification failed: %s",
                              verify_msg != nullptr ? verify_msg : "unknown error");
        if (verify_msg != nullptr) {
            LLVMDisposeMessage(verify_msg);
        }
        LLVMDisposeModule(mod);
        LLVMContextDispose(ctx);
        if (res.error == nullptr) {
            res.oom = true;
        }
        return res;
    }
    if (verify_msg != nullptr) {
        LLVMDisposeMessage(verify_msg);
    }

    res.ctx = ctx;
    res.mod = mod;
    res.main_return_type = ir->fns.items[0].return_type;
    res.main_shape_id = type_is_shape(ir->types, res.main_return_type)
                            ? type_shape_id(ir->types, res.main_return_type)
                            : UINT32_MAX;
    res.shapes = g.shape_descs;
    res.nshapes = g.nshape_descs;
    res.ok = true;
    return res;
}

static bool run_passes(arena_t *arena, llvmgen_result_t *res, const char *pipeline,
                       LLVMTargetMachineRef tm) {
    LLVMPassBuilderOptionsRef opts = LLVMCreatePassBuilderOptions();
    LLVMErrorRef err = LLVMRunPasses(res->mod, pipeline, tm, opts);
    LLVMDisposePassBuilderOptions(opts);
    if (err != nullptr) {
        res->error = take_llvm_error(arena, err, "LLVM optimization failed");
        res->ok = false;
        if (res->error == nullptr) {
            res->oom = true;
        }
        return false;
    }
    return true;
}

bool llvmgen_optimize(arena_t *arena, llvmgen_result_t *res) {
    if (res == nullptr || !res->ok || res->mod == nullptr) {
        return false;
    }
    return run_passes(arena, res, JIT_OPT_PIPELINE, nullptr);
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

static void print_result(type_id_t ty, LLVMOrcExecutorAddress addr, FILE *out) {
    switch (ty) {
    case TYPE_UNIT: {
        void (*fn)(void) = (void (*)(void))(uintptr_t)addr;
        fn();
        break;
    }
    case TYPE_BOOL: {
        uint8_t (*fn)(void) = (uint8_t (*)(void))(uintptr_t)addr;
        xo_fprint_bool(out, fn());
        break;
    }
    case TYPE_I8: {
        int8_t (*fn)(void) = (int8_t (*)(void))(uintptr_t)addr;
        xo_fprint_i64(out, fn());
        break;
    }
    case TYPE_I16: {
        int16_t (*fn)(void) = (int16_t (*)(void))(uintptr_t)addr;
        xo_fprint_i64(out, fn());
        break;
    }
    case TYPE_I32: {
        int32_t (*fn)(void) = (int32_t (*)(void))(uintptr_t)addr;
        xo_fprint_i64(out, fn());
        break;
    }
    case TYPE_I64: {
        int64_t (*fn)(void) = (int64_t (*)(void))(uintptr_t)addr;
        xo_fprint_i64(out, fn());
        break;
    }
    case TYPE_UI8: {
        uint8_t (*fn)(void) = (uint8_t (*)(void))(uintptr_t)addr;
        xo_fprint_ui64(out, fn());
        break;
    }
    case TYPE_UI16: {
        uint16_t (*fn)(void) = (uint16_t (*)(void))(uintptr_t)addr;
        xo_fprint_ui64(out, fn());
        break;
    }
    case TYPE_UI32: {
        uint32_t (*fn)(void) = (uint32_t (*)(void))(uintptr_t)addr;
        xo_fprint_ui64(out, fn());
        break;
    }
    case TYPE_UI64: {
        uint64_t (*fn)(void) = (uint64_t (*)(void))(uintptr_t)addr;
        xo_fprint_ui64(out, fn());
        break;
    }
    case TYPE_F32: {
        float (*fn)(void) = (float (*)(void))(uintptr_t)addr;
        xo_fprint_f32(out, fn());
        break;
    }
    case TYPE_F64: {
        double (*fn)(void) = (double (*)(void))(uintptr_t)addr;
        xo_fprint_f64(out, fn());
        break;
    }
    default: {
        /* Function-value script result: execute for side effects, print nothing. */
        void *(*fn)(void) = (void *(*)(void))(uintptr_t)addr;
        (void)fn();
        break;
    }
    }
}

/* Gets or declares an external `xo_write_*` / `xo_print_*` helper function in `mod`. */
static LLVMValueRef get_rt_helper(LLVMModuleRef mod, LLVMContextRef ctx, const char *name,
                                  LLVMTypeRef *params, unsigned nparams, LLVMTypeRef *ty_out) {
    LLVMValueRef fn = LLVMGetNamedFunction(mod, name);
    LLVMTypeRef fn_ty = LLVMFunctionType(LLVMVoidTypeInContext(ctx), params, nparams, 0);
    if (fn == nullptr) {
        fn = LLVMAddFunction(mod, name, fn_ty);
    }
    *ty_out = fn_ty;
    return fn;
}

/* Emits a call to `xo_write_str(s)` with an internal NUL-terminated global. */
static void emit_write_str(LLVMModuleRef mod, LLVMContextRef ctx, LLVMBuilderRef builder,
                           const char *s) {
    LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(ctx, 0);
    LLVMTypeRef fn_ty = nullptr;
    LLVMValueRef fn = get_rt_helper(mod, ctx, "xo_write_str", &ptr_ty, 1, &fn_ty);
    LLVMValueRef str_val = LLVMBuildGlobalStringPtr(builder, s, "str");
    LLVMValueRef args[1] = {str_val};
    LLVMBuildCall2(builder, fn_ty, fn, args, 1, "");
}

/*
 * Emits (once) `xo.print.<sid>(%xo.shape.<sid> %v) -> void`, printing
 * `name{ f1: v1, f2: v2 }` (or `name{}` for an empty shape) using the shared
 * `xo_write_*` runtime helpers. Works identically in `xo run` and `xo build`.
 */
static LLVMValueRef emit_shape_printer_raw(arena_t *arena, LLVMContextRef ctx, LLVMModuleRef mod,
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
            *err_out = fmt_error(arena, "missing shape print metadata for shape %" PRIu32, sid);
        }
        return nullptr;
    }
    const llvmgen_shape_t *shape = &shapes[sid];
    char sname[32];
    snprintf(sname, sizeof sname, "xo.shape.%" PRIu32, sid);
    LLVMTypeRef st_ty = LLVMGetTypeByName2(ctx, sname);
    if (st_ty == nullptr) {
        if (err_out != nullptr) {
            *err_out = fmt_error(arena, "missing struct type %s", sname);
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
        if (oom_out != nullptr) {
            *oom_out = true;
        }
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
            if (oom_out != nullptr) {
                *oom_out = true;
            }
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
            LLVMValueRef child_pfn = emit_shape_printer_raw(arena, ctx, mod, shapes, nshapes,
                                                            fld->child_shape, err_out, oom_out);
            if (child_pfn == nullptr) {
                LLVMDisposeBuilder(builder);
                return nullptr;
            }
            LLVMTypeRef child_fn_ty = LLVMGlobalGetValueType(child_pfn);
            LLVMValueRef cargs[1] = {fval};
            LLVMBuildCall2(builder, child_fn_ty, child_pfn, cargs, 1, "");
        } else if (type_is_signed_int(fty)) {
            LLVMTypeRef i64_ty = LLVMInt64TypeInContext(ctx);
            if (type_bits(fty) < 64) {
                fval = LLVMBuildSExt(builder, fval, i64_ty, "sext");
            }
            LLVMTypeRef wty = nullptr;
            LLVMValueRef wfn = get_rt_helper(mod, ctx, "xo_write_i64", &i64_ty, 1, &wty);
            LLVMValueRef wargs[1] = {fval};
            LLVMBuildCall2(builder, wty, wfn, wargs, 1, "");
        } else if (type_is_unsigned_int(fty)) {
            LLVMTypeRef i64_ty = LLVMInt64TypeInContext(ctx);
            if (type_bits(fty) < 64) {
                fval = LLVMBuildZExt(builder, fval, i64_ty, "zext");
            }
            LLVMTypeRef wty = nullptr;
            LLVMValueRef wfn = get_rt_helper(mod, ctx, "xo_write_ui64", &i64_ty, 1, &wty);
            LLVMValueRef wargs[1] = {fval};
            LLVMBuildCall2(builder, wty, wfn, wargs, 1, "");
        } else if (fty == TYPE_BOOL) {
            LLVMTypeRef i8_ty = LLVMInt8TypeInContext(ctx);
            fval = LLVMBuildZExt(builder, fval, i8_ty, "zext");
            LLVMTypeRef wty = nullptr;
            LLVMValueRef wfn = get_rt_helper(mod, ctx, "xo_write_bool", &i8_ty, 1, &wty);
            LLVMValueRef wargs[1] = {fval};
            LLVMBuildCall2(builder, wty, wfn, wargs, 1, "");
        } else if (fty == TYPE_F32) {
            LLVMTypeRef f32_ty = LLVMFloatTypeInContext(ctx);
            LLVMTypeRef wty = nullptr;
            LLVMValueRef wfn = get_rt_helper(mod, ctx, "xo_write_f32", &f32_ty, 1, &wty);
            LLVMValueRef wargs[1] = {fval};
            LLVMBuildCall2(builder, wty, wfn, wargs, 1, "");
        } else if (fty == TYPE_F64) {
            LLVMTypeRef f64_ty = LLVMDoubleTypeInContext(ctx);
            LLVMTypeRef wty = nullptr;
            LLVMValueRef wfn = get_rt_helper(mod, ctx, "xo_write_f64", &f64_ty, 1, &wty);
            LLVMValueRef wargs[1] = {fval};
            LLVMBuildCall2(builder, wty, wfn, wargs, 1, "");
        } else if (fty == TYPE_STR) {
            LLVMTypeRef ptr_ty = LLVMPointerTypeInContext(ctx, 0);
            LLVMTypeRef i64_ty = LLVMInt64TypeInContext(ctx);
            LLVMTypeRef wparams[2] = {ptr_ty, i64_ty};
            LLVMTypeRef wty = nullptr;
            LLVMValueRef wfn = get_rt_helper(mod, ctx, "xo_write_str_quoted", wparams, 2, &wty);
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

/* Emits a wrapper calling `xo.0`, printing its shape or str result, and emitting a newline. */
static bool emit_main_value_printer(arena_t *arena, llvmgen_result_t *res, const char *fn_name,
                                    bool returns_i32) {
    LLVMValueRef xo_main = LLVMGetNamedFunction(res->mod, "xo.0");
    if (xo_main == nullptr) {
        res->error = fmt_error(arena, "missing entry function xo.0");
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
    emit_print_value(arena, res->ctx, res->mod, builder, res->shapes, res->nshapes,
                     res->main_return_type, val, &res->error, &res->oom);
    if (res->error != nullptr || res->oom) {
        res->ok = false;
        LLVMDisposeBuilder(builder);
        return false;
    }
    if (returns_i32) {
        LLVMBuildRet(builder, LLVMConstInt(ret_ty, 0, 0));
    } else {
        LLVMBuildRetVoid(builder);
    }
    LLVMDisposeBuilder(builder);
    return true;
}

bool llvmgen_jit_run(arena_t *arena, llvmgen_result_t *res, FILE *out, const char **err_out) {
    if (res == nullptr || !res->ok || res->mod == nullptr || res->ctx == nullptr) {
        if (err_out != nullptr) {
            *err_out = "no verified LLVM module to run";
        }
        llvmgen_dispose(res);
        return false;
    }

    bool main_uses_wrapper = res->main_shape_id != UINT32_MAX || res->main_return_type == TYPE_STR;
    if (main_uses_wrapper) {
        if (!emit_main_value_printer(arena, res, "xo.main_print", false)) {
            if (err_out != nullptr) {
                *err_out = res->error;
            }
            llvmgen_dispose(res);
            return false;
        }
    }

    if (!llvmgen_optimize(arena, res)) {
        if (err_out != nullptr) {
            *err_out = res->error;
        }
        llvmgen_dispose(res);
        return false;
    }

    LLVMInitializeNativeTarget();
    LLVMInitializeNativeAsmPrinter();

    LLVMOrcLLJITRef jit = nullptr;
    LLVMErrorRef err = LLVMOrcCreateLLJIT(&jit, nullptr);
    if (err != nullptr) {
        if (err_out != nullptr) {
            *err_out = take_llvm_error(arena, err, "failed to create ORC LLJIT");
        } else {
            LLVMConsumeError(err);
        }
        llvmgen_dispose(res);
        return false;
    }

    LLVMOrcJITDylibRef jd = LLVMOrcLLJITGetMainJITDylib(jit);
    {
        static const struct {
            const char *name;
            void (*addr)(void);
        } rt_syms[] = {
            {"xo_write_str", (void (*)(void))(uintptr_t)&xo_write_str},
            {"xo_write_bytes", (void (*)(void))(uintptr_t)&xo_write_bytes},
            {"xo_write_str_quoted", (void (*)(void))(uintptr_t)&xo_write_str_quoted},
            {"xo_write_i64", (void (*)(void))(uintptr_t)&xo_write_i64},
            {"xo_write_ui64", (void (*)(void))(uintptr_t)&xo_write_ui64},
            {"xo_write_f32", (void (*)(void))(uintptr_t)&xo_write_f32},
            {"xo_write_f64", (void (*)(void))(uintptr_t)&xo_write_f64},
            {"xo_write_bool", (void (*)(void))(uintptr_t)&xo_write_bool},
            {"xo_write_nl", (void (*)(void))(uintptr_t)&xo_write_nl},
            {"xo_print_i64", (void (*)(void))(uintptr_t)&xo_print_i64},
            {"xo_print_ui64", (void (*)(void))(uintptr_t)&xo_print_ui64},
            {"xo_print_f32", (void (*)(void))(uintptr_t)&xo_print_f32},
            {"xo_print_f64", (void (*)(void))(uintptr_t)&xo_print_f64},
            {"xo_print_bool", (void (*)(void))(uintptr_t)&xo_print_bool},
            {"xo_print_bytes", (void (*)(void))(uintptr_t)&xo_print_bytes},
            {"xo_str_eq", (void (*)(void))(uintptr_t)&xo_str_eq},
            {"xo_region_init", (void (*)(void))(uintptr_t)&xo_region_init},
            {"xo_region_alloc", (void (*)(void))(uintptr_t)&xo_region_alloc},
            {"xo_region_destroy", (void (*)(void))(uintptr_t)&xo_region_destroy},
            {"xo_rc_alloc", (void (*)(void))(uintptr_t)&xo_rc_alloc},
            {"xo_rc_retain", (void (*)(void))(uintptr_t)&xo_rc_retain},
            {"xo_rc_release", (void (*)(void))(uintptr_t)&xo_rc_release},
        };
        constexpr size_t nrt = sizeof rt_syms / sizeof rt_syms[0];
        LLVMOrcCSymbolMapPair pairs[nrt];
        for (size_t i = 0; i < nrt; i++) {
            pairs[i].Name = LLVMOrcLLJITMangleAndIntern(jit, rt_syms[i].name);
            pairs[i].Sym.Address = (LLVMOrcExecutorAddress)(uintptr_t)rt_syms[i].addr;
            pairs[i].Sym.Flags.GenericFlags = LLVMJITSymbolGenericFlagsExported;
            pairs[i].Sym.Flags.TargetFlags = 0;
        }
        LLVMOrcMaterializationUnitRef mu = LLVMOrcAbsoluteSymbols(pairs, nrt);
        err = LLVMOrcJITDylibDefine(jd, mu);
        if (err != nullptr) {
            if (err_out != nullptr) {
                *err_out = take_llvm_error(arena, err, "failed to define runtime symbols in JIT");
            } else {
                LLVMConsumeError(err);
            }
            LLVMErrorRef disp_err = LLVMOrcDisposeLLJIT(jit);
            if (disp_err != nullptr) {
                LLVMConsumeError(disp_err);
            }
            llvmgen_dispose(res);
            return false;
        }
    }

    /* Transfer ownership of ctx and mod into the ORC ThreadSafeModule. */
    LLVMOrcThreadSafeContextRef ts_ctx = LLVMOrcCreateNewThreadSafeContextFromLLVMContext(res->ctx);
    res->ctx = nullptr;
    LLVMOrcThreadSafeModuleRef ts_mod = LLVMOrcCreateNewThreadSafeModule(res->mod, ts_ctx);
    res->mod = nullptr;
    LLVMOrcDisposeThreadSafeContext(ts_ctx);

    err = LLVMOrcLLJITAddLLVMIRModule(jit, jd, ts_mod);
    if (err != nullptr) {
        if (err_out != nullptr) {
            *err_out = take_llvm_error(arena, err, "failed to add module to ORC LLJIT");
        } else {
            LLVMConsumeError(err);
        }
        LLVMErrorRef disp_err = LLVMOrcDisposeLLJIT(jit);
        if (disp_err != nullptr) {
            LLVMConsumeError(disp_err);
        }
        return false;
    }

    const char *entry_name = main_uses_wrapper ? "xo.main_print" : "xo.0";
    LLVMOrcExecutorAddress addr = 0;
    err = LLVMOrcLLJITLookup(jit, &addr, entry_name);
    if (err != nullptr) {
        if (err_out != nullptr) {
            *err_out = take_llvm_error(arena, err, "failed to look up entry symbol");
        } else {
            LLVMConsumeError(err);
        }
        LLVMErrorRef disp_err = LLVMOrcDisposeLLJIT(jit);
        if (disp_err != nullptr) {
            LLVMConsumeError(disp_err);
        }
        return false;
    }

    if (main_uses_wrapper) {
        void (*fn)(void) = (void (*)(void))(uintptr_t)addr;
        fn();
        fflush(stdout);
    } else {
        print_result(res->main_return_type, addr, out != nullptr ? out : stdout);
        fflush(out != nullptr ? out : stdout);
    }

    err = LLVMOrcDisposeLLJIT(jit);
    if (err != nullptr) {
        if (err_out != nullptr) {
            *err_out = take_llvm_error(arena, err, "failed to dispose ORC LLJIT");
        } else {
            LLVMConsumeError(err);
        }
        return false;
    }
    return true;
}

/*
 * Appends a C `main(void) -> i32` function to `res->mod` that calls `xo.0`,
 * passes its return value to the matching `xo_print_*` runtime helper (or the
 * emitted `xo.print.<sid>` printer for shapes; nothing for unit/fn values),
 * and returns 0.
 */
static bool emit_c_main(arena_t *arena, llvmgen_result_t *res) {
    if (res->main_shape_id != UINT32_MAX || res->main_return_type == TYPE_STR) {
        return emit_main_value_printer(arena, res, "main", true);
    }
    LLVMValueRef xo_main = LLVMGetNamedFunction(res->mod, "xo.0");
    if (xo_main == nullptr) {
        res->error = fmt_error(arena, "missing entry function xo.0");
        res->ok = false;
        return false;
    }
    LLVMTypeRef xo_main_ty = LLVMGlobalGetValueType(xo_main);
    LLVMContextRef ctx = res->ctx;
    LLVMTypeRef i32_ty = LLVMInt32TypeInContext(ctx);
    LLVMTypeRef main_ty = LLVMFunctionType(i32_ty, nullptr, 0, 0);
    LLVMValueRef main_fn = LLVMAddFunction(res->mod, "main", main_ty);
    LLVMSetLinkage(main_fn, LLVMExternalLinkage);

    LLVMBuilderRef builder = LLVMCreateBuilderInContext(ctx);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(ctx, main_fn, "entry");
    LLVMPositionBuilderAtEnd(builder, entry);

    type_id_t ty = res->main_return_type;
    bool is_unit = ty == TYPE_UNIT;
    LLVMValueRef val = LLVMBuildCall2(builder, xo_main_ty, xo_main, nullptr, 0,
                                      is_unit ? "" : "res");

    const char *printer_name = nullptr;
    LLVMTypeRef printer_arg_ty = nullptr;
    if (type_is_signed_int(ty)) {
        printer_name = "xo_print_i64";
        printer_arg_ty = LLVMInt64TypeInContext(ctx);
        if (type_bits(ty) < 64) {
            val = LLVMBuildSExt(builder, val, printer_arg_ty, "sext");
        }
    } else if (type_is_unsigned_int(ty)) {
        printer_name = "xo_print_ui64";
        printer_arg_ty = LLVMInt64TypeInContext(ctx);
        if (type_bits(ty) < 64) {
            val = LLVMBuildZExt(builder, val, printer_arg_ty, "zext");
        }
    } else if (ty == TYPE_BOOL) {
        printer_name = "xo_print_bool";
        printer_arg_ty = LLVMInt8TypeInContext(ctx);
        val = LLVMBuildZExt(builder, val, printer_arg_ty, "zext");
    } else if (ty == TYPE_F32) {
        printer_name = "xo_print_f32";
        printer_arg_ty = LLVMFloatTypeInContext(ctx);
    } else if (ty == TYPE_F64) {
        printer_name = "xo_print_f64";
        printer_arg_ty = LLVMDoubleTypeInContext(ctx);
    }

    if (printer_name != nullptr) {
        LLVMTypeRef params[1] = {printer_arg_ty};
        LLVMTypeRef fn_ty = nullptr;
        LLVMValueRef printer = get_rt_helper(res->mod, ctx, printer_name, params, 1, &fn_ty);
        LLVMValueRef args[1] = {val};
        LLVMBuildCall2(builder, fn_ty, printer, args, 1, "");
    }

    LLVMBuildRet(builder, LLVMConstInt(i32_ty, 0, 0));
    LLVMDisposeBuilder(builder);
    return true;
}

bool llvmgen_emit_object(arena_t *arena, llvmgen_result_t *res, const char *obj_path) {
    if (res == nullptr || !res->ok || res->mod == nullptr || res->ctx == nullptr) {
        if (res != nullptr) {
            res->error = fmt_error(arena, "no verified LLVM module to emit");
            res->ok = false;
        }
        return false;
    }
    if (obj_path == nullptr || obj_path[0] == '\0') {
        res->error = fmt_error(arena, "empty object output path");
        res->ok = false;
        return false;
    }

    LLVMInitializeNativeTarget();
    LLVMInitializeNativeAsmPrinter();

    char *triple = LLVMGetDefaultTargetTriple();
    char *cpu = LLVMGetHostCPUName();
    char *features = LLVMGetHostCPUFeatures();
    LLVMTargetRef target = nullptr;
    char *msg = nullptr;

    if (LLVMGetTargetFromTriple(triple, &target, &msg) != 0) {
        res->error = fmt_error(arena, "failed to get target for '%s': %s", triple,
                               msg != nullptr ? msg : "unknown error");
        if (msg != nullptr) {
            LLVMDisposeMessage(msg);
        }
        LLVMDisposeMessage(features);
        LLVMDisposeMessage(cpu);
        LLVMDisposeMessage(triple);
        res->ok = false;
        return false;
    }
    if (msg != nullptr) {
        LLVMDisposeMessage(msg);
        msg = nullptr;
    }

    LLVMTargetMachineRef tm = LLVMCreateTargetMachine(
        target, triple, cpu, features, LLVMCodeGenLevelDefault, LLVMRelocPIC,
        LLVMCodeModelDefault);
    LLVMDisposeMessage(features);
    LLVMDisposeMessage(cpu);

    if (tm == nullptr) {
        res->error = fmt_error(arena, "failed to create target machine for '%s'", triple);
        LLVMDisposeMessage(triple);
        res->ok = false;
        return false;
    }

    LLVMSetTarget(res->mod, triple);
    LLVMDisposeMessage(triple);

    LLVMTargetDataRef dl = LLVMCreateTargetDataLayout(tm);
    LLVMSetModuleDataLayout(res->mod, dl);
    LLVMDisposeTargetData(dl);

    if (!emit_c_main(arena, res)) {
        LLVMDisposeTargetMachine(tm);
        return false;
    }

    if (LLVMVerifyModule(res->mod, LLVMReturnStatusAction, &msg) != 0) {
        res->error = fmt_error(arena, "LLVM module verification failed: %s",
                               msg != nullptr ? msg : "unknown error");
        if (msg != nullptr) {
            LLVMDisposeMessage(msg);
        }
        LLVMDisposeTargetMachine(tm);
        res->ok = false;
        return false;
    }
    if (msg != nullptr) {
        LLVMDisposeMessage(msg);
        msg = nullptr;
    }

    if (!run_passes(arena, res, AOT_OPT_PIPELINE, tm)) {
        LLVMDisposeTargetMachine(tm);
        return false;
    }

    if (LLVMTargetMachineEmitToFile(tm, res->mod, obj_path, LLVMObjectFile, &msg) != 0) {
        res->error = fmt_error(arena, "failed to emit object '%s': %s", obj_path,
                               msg != nullptr ? msg : "unknown error");
        if (msg != nullptr) {
            LLVMDisposeMessage(msg);
        }
        LLVMDisposeTargetMachine(tm);
        res->ok = false;
        return false;
    }
    if (msg != nullptr) {
        LLVMDisposeMessage(msg);
    }

    LLVMDisposeTargetMachine(tm);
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
