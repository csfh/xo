/*
 * llvmgen/llvmgen.c - LLVM-C code generation, verification, optimization,
 * and ORC LLJIT execution for checked xo programs (v0).
 *
 * Structure
 * ---------
 * 1. Type and constant mapping helpers.
 * 2. Per-instance frame lowering (entry allocas for parameters, locals, and
 *    `<main>`'s result slot).
 * 3. Expression lowering (literals with unary `-` folding, binary ops with
 *    div/rem trap checks and masked shift counts, short-circuiting `&&`/`||`,
 *    unary ops, numeric casts, calls, local loads, and `#` constant eval).
 * 4. Statement lowering (bindings, assignments, `?`/`:` chains, `*` loops
 *    with `<`/`>`, `|` matches, `^` returns, expression statements).
 * 5. Module verification, optimization pass pipelines, IR printing,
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

/* Optimization pipeline run on the verified module before JIT execution. */
static const char *const JIT_OPT_PIPELINE = "mem2reg,instcombine,simplifycfg";

/* Optimization pipeline run on AOT modules before object-file emission. */
static const char *const AOT_OPT_PIPELINE = "default<O2>";

/* Active loop target blocks for `<` (break) and `>` (continue). */
typedef struct loop_ctx_t {
    LLVMBasicBlockRef continue_bb;
    LLVMBasicBlockRef break_bb;
    bool has_break;
} loop_ctx_t;

typedef array_t(loop_ctx_t) loop_stack_t;

/* Per-module lowering state. */
typedef struct gen_t {
    arena_t *arena;
    const check_t *check;
    LLVMContextRef ctx;
    LLVMModuleRef mod;
    LLVMBuilderRef builder;

    /* One LLVM function and its LLVMFunctionType per fn_instance_t. */
    LLVMValueRef *fn_vals;
    LLVMTypeRef *fn_types;

    /* Lazily declared @llvm.trap() intrinsic. */
    LLVMValueRef trap_fn;
    LLVMTypeRef trap_ty;

    /* Current instance being emitted. */
    const fn_instance_t *inst;
    LLVMValueRef cur_fn;
    LLVMValueRef *slots;      /* alloca per frame slot (or NULL if unused) */
    LLVMValueRef main_result; /* `<main>` result alloca when non-unit */
    LLVMBasicBlockRef main_exit;
    bool main_has_return;

    /* Stack of enclosing loops in the current instance. */
    loop_stack_t loops;

    /* Failure state. */
    bool oom;
    const char *error;
} gen_t;

/* Formats an error message into `arena` and returns it (or NULL on OOM). */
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
    default: {
        const type_t *t = type_get(&g->check->types, id);
        if (t != nullptr && t->kind == TYPE_KIND_FN) {
            /* Function values are not called indirectly in v0; opaque ptr placeholder. */
            return LLVMPointerTypeInContext(g->ctx, 0);
        }
        fail(g, "cannot lower type id %" PRIu32, id);
        return nullptr;
    }
    }
}

static bool is_fn_type(const gen_t *g, type_id_t id) {
    const type_t *t = type_get(&g->check->types, id);
    return t != nullptr && t->kind == TYPE_KIND_FN;
}

/* True when the builder's current basic block already ends in a terminator. */
static bool block_terminated(const gen_t *g) {
    LLVMBasicBlockRef bb = LLVMGetInsertBlock(g->builder);
    return bb == nullptr || LLVMGetBasicBlockTerminator(bb) != nullptr;
}

static LLVMBasicBlockRef append_block(gen_t *g, const char *name) {
    return LLVMAppendBasicBlockInContext(g->ctx, g->cur_fn, name);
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
    LLVMBasicBlockRef trap_bb = append_block(g, reason);
    LLVMBasicBlockRef cont_bb = append_block(g, "ok");
    LLVMBuildCondBr(g->builder, cond, trap_bb, cont_bb);

    LLVMPositionBuilderAtEnd(g->builder, trap_bb);
    LLVMValueRef trap = get_trap(g);
    LLVMBuildCall2(g->builder, g->trap_ty, trap, nullptr, 0, "");
    LLVMBuildUnreachable(g->builder);

    LLVMPositionBuilderAtEnd(g->builder, cont_bb);
}

/* True when `node` is an untagged integer literal, optionally wrapped in
 * parentheses or unary minus (mirrors int_literal() in types/check.c). */
static bool is_int_literal_expr(const ast_t *ast, node_id_t id) {
    for (const ast_node_t *node = ast_get(ast, id); node != nullptr;
         node = ast_get(ast, id)) {
        if (node->kind == AST_GROUP || (node->kind == AST_UNARY && node->op == TOK_MINUS)) {
            id = node->a;
            continue;
        }
        return type_is_int_literal(ast, id);
    }
    return false;
}

/* True when `expr` is a direct unary `-` applied to an AST_NUMBER literal. */
static bool is_negated_number(const ast_t *ast, node_id_t id, node_id_t *lit_out) {
    const ast_node_t *node = ast_get(ast, id);
    if (node == nullptr || node->kind != AST_UNARY || node->op != TOK_MINUS) {
        return false;
    }
    const ast_node_t *child = ast_get(ast, node->a);
    if (child == nullptr || child->kind != AST_NUMBER) {
        return false;
    }
    if (lit_out != nullptr) {
        *lit_out = node->a;
    }
    return true;
}

/* Evaluates a numeric literal node (with optional negation and adopted type). */
static LLVMValueRef emit_literal(gen_t *g, node_id_t lit_id, bool negated, type_id_t ty) {
    LLVMTypeRef llvm_ty = llvm_type_of(g, ty);
    if (llvm_ty == nullptr) {
        return nullptr;
    }
    literal_val_t val = {0};
    literal_status_t st = type_eval_literal(g->check->ast, lit_id, negated,
                                            type_is_int(ty) ? ty : TYPE_NONE, &val);
    if (st != LITERAL_OK) {
        fail(g, "failed to evaluate literal at node #%" PRIu32 " (status %d)", lit_id, (int)st);
        return nullptr;
    }
    if (type_is_float(ty)) {
        return LLVMConstReal(llvm_ty, val.f);
    }
    unsigned bits = type_bits(ty);
    /* Mask to the type width: LLVM's LLVMConstInt(..., SignExtend=0) does not
     * clear high bits above `bits`, which breaks constant folding of sdiv/srem/ashr. */
    uint64_t masked = bits < 64 ? (val.u & ((UINT64_C(1) << bits) - 1)) : val.u;
    return LLVMConstInt(llvm_ty, masked, /*SignExtend=*/0);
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

/* Emits equality (`==`/`===`) or inequality (`!=`/`!==`) for primitive type `ty`. */
static LLVMValueRef emit_eq(gen_t *g, LLVMValueRef lhs, LLVMValueRef rhs, type_id_t ty,
                            bool negate) {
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

/* Emits a non-short-circuiting binary operator given already-emitted operands. */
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

/* Emits a short-circuiting `&&` or `||` expression. */
static LLVMValueRef emit_logical_binary(gen_t *g, node_id_t left_id, node_id_t right_id,
                                        bool is_and);

/* Emits a unary operator (`-`, `!`, `~`) given its already-emitted operand. */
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

/*
 * Computes the type of a `#` constant expression directly from the AST
 * (mirrors types/check.c). Needed because a constant declared outside the
 * current function instance (or inside an unreachable block) may not have
 * entries in `check->instances[inst].types`.
 */
static type_id_t const_expr_type(gen_t *g, node_id_t id, type_id_t int_hint);

/* Emits a `#` constant expression using `const_expr_type()` for typing. */
static LLVMValueRef emit_const_expr(gen_t *g, node_id_t id, type_id_t int_hint, type_id_t *ty_out);

static type_id_t const_expr_type(gen_t *g, node_id_t id, type_id_t int_hint) {
    const ast_t *ast = g->check->ast;
    const ast_node_t *node = ast_get(ast, id);
    if (node == nullptr) {
        return TYPE_NONE;
    }
    switch (node->kind) {
    case AST_TRUE:
    case AST_FALSE:
        return TYPE_BOOL;
    case AST_NUMBER:
    case AST_TAGGED: {
        if (node->kind == AST_NUMBER && type_is_int_literal(ast, id) && type_is_int(int_hint)) {
            return int_hint;
        }
        type_id_t ty = TYPE_ERROR;
        if (type_check_literal(ast, id, false, &ty) == LITERAL_OK) {
            return ty;
        }
        return TYPE_NONE;
    }
    case AST_GROUP:
        return const_expr_type(g, node->a, int_hint);
    case AST_UNARY: {
        node_id_t lit = NODE_NONE;
        if (is_negated_number(ast, id, &lit)) {
            if (type_is_int_literal(ast, lit) && type_is_int(int_hint)) {
                return int_hint;
            }
            type_id_t ty = TYPE_ERROR;
            if (type_check_literal(ast, lit, true, &ty) == LITERAL_OK) {
                return ty;
            }
            return TYPE_NONE;
        }
        if (node->op == TOK_BANG) {
            return TYPE_BOOL;
        }
        return const_expr_type(g, node->a, int_hint);
    }
    case AST_CAST:
        return type_from_width_name(ast_node_text(ast, node->a));
    case AST_BINARY: {
        token_kind_t op = (token_kind_t)node->op;
        if (op == TOK_AMP_AMP || op == TOK_PIPE_PIPE || op == TOK_LT || op == TOK_LT_EQ ||
            op == TOK_GT || op == TOK_GT_EQ || op == TOK_EQ_EQ || op == TOK_BANG_EQ ||
            op == TOK_EQ_EQ_EQ || op == TOK_BANG_EQ_EQ) {
            return TYPE_BOOL;
        }
        bool lit_l = is_int_literal_expr(ast, node->a);
        bool lit_r = is_int_literal_expr(ast, node->b);
        if (lit_l != lit_r) {
            type_id_t other = const_expr_type(g, lit_l ? node->b : node->a, TYPE_NONE);
            return type_is_int(other) ? other : const_expr_type(g, lit_l ? node->a : node->b, TYPE_NONE);
        }
        return const_expr_type(g, node->a, int_hint);
    }
    case AST_IDENT: {
        symbol_id_t sym_id = g->check->names.symbol_of[id];
        if (sym_id == SYMBOL_NONE) {
            return TYPE_NONE;
        }
        const symbol_t *sym = &g->check->names.symbols.items[sym_id];
        if (sym->fn_value != NODE_NONE) {
            return TYPE_NONE;
        }
        const ast_node_t *decl = ast_get(ast, sym->decl);
        if (decl == nullptr || decl->kind != AST_BIND_ITEM) {
            return TYPE_NONE;
        }
        return const_expr_type(g, decl->b, TYPE_NONE);
    }
    case AST_FUNCTION:
        /* Never reached during value evaluation; handled by emit_const_expr. */
        return TYPE_NONE;
    default:
        return TYPE_NONE;
    }
}

/* Emits a short-circuiting `&&` or `||` over `#` constant operands. */
static LLVMValueRef emit_const_logical(gen_t *g, node_id_t left_id, node_id_t right_id,
                                       bool is_and) {
    type_id_t dummy = TYPE_NONE;
    LLVMValueRef lhs = emit_const_expr(g, left_id, TYPE_NONE, &dummy);
    if (lhs == nullptr) {
        return nullptr;
    }
    LLVMBasicBlockRef lhs_bb = LLVMGetInsertBlock(g->builder);
    LLVMBasicBlockRef rhs_bb = append_block(g, is_and ? "and.rhs" : "or.rhs");
    LLVMBasicBlockRef end_bb = append_block(g, is_and ? "and.end" : "or.end");
    if (is_and) {
        LLVMBuildCondBr(g->builder, lhs, rhs_bb, end_bb);
    } else {
        LLVMBuildCondBr(g->builder, lhs, end_bb, rhs_bb);
    }

    LLVMPositionBuilderAtEnd(g->builder, rhs_bb);
    LLVMValueRef rhs = emit_const_expr(g, right_id, TYPE_NONE, &dummy);
    if (rhs == nullptr) {
        return nullptr;
    }
    LLVMBasicBlockRef rhs_end_bb = LLVMGetInsertBlock(g->builder);
    LLVMBuildBr(g->builder, end_bb);

    LLVMPositionBuilderAtEnd(g->builder, end_bb);
    LLVMTypeRef i1 = LLVMInt1TypeInContext(g->ctx);
    LLVMValueRef phi = LLVMBuildPhi(g->builder, i1, is_and ? "and" : "or");
    LLVMValueRef short_val = LLVMConstInt(i1, is_and ? 0 : 1, 0);
    LLVMValueRef vals[2] = {short_val, rhs};
    LLVMBasicBlockRef blocks[2] = {lhs_bb, rhs_end_bb};
    LLVMAddIncoming(phi, vals, blocks, 2);
    return phi;
}

static LLVMValueRef emit_const_expr(gen_t *g, node_id_t id, type_id_t int_hint, type_id_t *ty_out) {
    const ast_t *ast = g->check->ast;
    const ast_node_t *node = ast_get(ast, id);
    if (node == nullptr) {
        fail(g, "invalid constant node #%" PRIu32, id);
        return nullptr;
    }
    switch (node->kind) {
    case AST_TRUE:
        if (ty_out != nullptr) {
            *ty_out = TYPE_BOOL;
        }
        return LLVMConstInt(LLVMInt1TypeInContext(g->ctx), 1, 0);
    case AST_FALSE:
        if (ty_out != nullptr) {
            *ty_out = TYPE_BOOL;
        }
        return LLVMConstInt(LLVMInt1TypeInContext(g->ctx), 0, 0);
    case AST_NUMBER:
    case AST_TAGGED: {
        type_id_t ty = const_expr_type(g, id, int_hint);
        if (ty_out != nullptr) {
            *ty_out = ty;
        }
        return emit_literal(g, id, false, ty);
    }
    case AST_GROUP:
        return emit_const_expr(g, node->a, int_hint, ty_out);
    case AST_UNARY: {
        node_id_t lit = NODE_NONE;
        if (is_negated_number(ast, id, &lit)) {
            type_id_t ty = const_expr_type(g, id, int_hint);
            if (ty_out != nullptr) {
                *ty_out = ty;
            }
            return emit_literal(g, lit, true, ty);
        }
        type_id_t op_ty = TYPE_NONE;
        LLVMValueRef operand = emit_const_expr(g, node->a, int_hint, &op_ty);
        if (operand == nullptr) {
            return nullptr;
        }
        if (ty_out != nullptr) {
            *ty_out = node->op == TOK_BANG ? TYPE_BOOL : op_ty;
        }
        return emit_unary_op(g, (token_kind_t)node->op, operand, op_ty);
    }
    case AST_CAST: {
        type_id_t dst = type_from_width_name(ast_node_text(ast, node->a));
        type_id_t src = TYPE_NONE;
        LLVMValueRef operand = emit_const_expr(g, node->b, TYPE_NONE, &src);
        if (operand == nullptr) {
            return nullptr;
        }
        if (ty_out != nullptr) {
            *ty_out = dst;
        }
        return emit_cast(g, operand, src, dst);
    }
    case AST_BINARY: {
        token_kind_t op = (token_kind_t)node->op;
        if (op == TOK_AMP_AMP || op == TOK_PIPE_PIPE) {
            if (ty_out != nullptr) {
                *ty_out = TYPE_BOOL;
            }
            return emit_const_logical(g, node->a, node->b, op == TOK_AMP_AMP);
        }
        bool lit_l = is_int_literal_expr(ast, node->a);
        bool lit_r = is_int_literal_expr(ast, node->b);
        type_id_t op_ty = TYPE_NONE;
        LLVMValueRef lhs = nullptr;
        LLVMValueRef rhs = nullptr;
        if (lit_l != lit_r) {
            if (lit_l) {
                rhs = emit_const_expr(g, node->b, TYPE_NONE, &op_ty);
                type_id_t lty = TYPE_NONE;
                lhs = emit_const_expr(g, node->a, type_is_int(op_ty) ? op_ty : TYPE_NONE, &lty);
                if (op_ty == TYPE_NONE) {
                    op_ty = lty;
                }
            } else {
                lhs = emit_const_expr(g, node->a, TYPE_NONE, &op_ty);
                type_id_t rty = TYPE_NONE;
                rhs = emit_const_expr(g, node->b, type_is_int(op_ty) ? op_ty : TYPE_NONE, &rty);
                if (op_ty == TYPE_NONE) {
                    op_ty = rty;
                }
            }
        } else {
            lhs = emit_const_expr(g, node->a, TYPE_NONE, &op_ty);
            type_id_t rty = TYPE_NONE;
            rhs = emit_const_expr(g, node->b, TYPE_NONE, &rty);
        }
        if (lhs == nullptr || rhs == nullptr) {
            return nullptr;
        }
        if (ty_out != nullptr) {
            *ty_out = const_expr_type(g, id, int_hint);
        }
        return emit_binary_op(g, op, lhs, rhs, op_ty);
    }
    case AST_IDENT: {
        symbol_id_t sym_id = g->check->names.symbol_of[id];
        if (sym_id == SYMBOL_NONE) {
            fail(g, "unresolved constant identifier at node #%" PRIu32, id);
            return nullptr;
        }
        const symbol_t *sym = &g->check->names.symbols.items[sym_id];
        if (sym->fn_value != NODE_NONE) {
            return LLVMConstNull(LLVMPointerTypeInContext(g->ctx, 0));
        }
        const ast_node_t *decl = ast_get(ast, sym->decl);
        if (decl == nullptr || decl->kind != AST_BIND_ITEM) {
            fail(g, "invalid constant declaration at node #%" PRIu32, sym->decl);
            return nullptr;
        }
        return emit_const_expr(g, decl->b, int_hint, ty_out);
    }
    case AST_FUNCTION:
        return LLVMConstNull(LLVMPointerTypeInContext(g->ctx, 0));
    default:
        fail(g, "unsupported constant node %s (#%" PRIu32 ")", ast_kind_name(node->kind), id);
        return nullptr;
    }
}

/* Emits an expression in the current instance using check_type_of(). */
static LLVMValueRef emit_expr(gen_t *g, node_id_t id);

static LLVMValueRef emit_logical_binary(gen_t *g, node_id_t left_id, node_id_t right_id,
                                        bool is_and) {
    LLVMValueRef lhs = emit_expr(g, left_id);
    if (lhs == nullptr) {
        return nullptr;
    }
    LLVMBasicBlockRef lhs_bb = LLVMGetInsertBlock(g->builder);
    LLVMBasicBlockRef rhs_bb = append_block(g, is_and ? "and.rhs" : "or.rhs");
    LLVMBasicBlockRef end_bb = append_block(g, is_and ? "and.end" : "or.end");
    if (is_and) {
        LLVMBuildCondBr(g->builder, lhs, rhs_bb, end_bb);
    } else {
        LLVMBuildCondBr(g->builder, lhs, end_bb, rhs_bb);
    }

    LLVMPositionBuilderAtEnd(g->builder, rhs_bb);
    LLVMValueRef rhs = emit_expr(g, right_id);
    if (rhs == nullptr) {
        return nullptr;
    }
    LLVMBasicBlockRef rhs_end_bb = LLVMGetInsertBlock(g->builder);
    LLVMBuildBr(g->builder, end_bb);

    LLVMPositionBuilderAtEnd(g->builder, end_bb);
    LLVMTypeRef i1 = LLVMInt1TypeInContext(g->ctx);
    LLVMValueRef phi = LLVMBuildPhi(g->builder, i1, is_and ? "and" : "or");
    LLVMValueRef short_val = LLVMConstInt(i1, is_and ? 0 : 1, 0);
    LLVMValueRef vals[2] = {short_val, rhs};
    LLVMBasicBlockRef blocks[2] = {lhs_bb, rhs_end_bb};
    LLVMAddIncoming(phi, vals, blocks, 2);
    return phi;
}

static LLVMValueRef emit_expr(gen_t *g, node_id_t id) {
    const ast_t *ast = g->check->ast;
    const ast_node_t *node = ast_get(ast, id);
    if (node == nullptr) {
        fail(g, "missing AST node #%" PRIu32, id);
        return nullptr;
    }
    type_id_t ty = check_type_of(g->check, g->inst->id, id);
    if (ty == TYPE_NONE || type_is_sentinel(ty)) {
        fail(g, "missing checked type for %s (#%" PRIu32 ") in instance %" PRIu32,
             ast_kind_name(node->kind), id, g->inst->id);
        return nullptr;
    }

    switch (node->kind) {
    case AST_NUMBER:
    case AST_TAGGED:
        return emit_literal(g, id, false, ty);
    case AST_TRUE:
        return LLVMConstInt(LLVMInt1TypeInContext(g->ctx), 1, 0);
    case AST_FALSE:
        return LLVMConstInt(LLVMInt1TypeInContext(g->ctx), 0, 0);
    case AST_GROUP:
        return emit_expr(g, node->a);
    case AST_FUNCTION:
        /* Placeholder for function values passed as arguments in v0. */
        return LLVMConstNull(LLVMPointerTypeInContext(g->ctx, 0));
    case AST_IDENT: {
        symbol_id_t sym_id = check_symbol_of(g->check, g->inst->id, id);
        if (sym_id == SYMBOL_NONE) {
            fail(g, "missing symbol for ident #%" PRIu32, id);
            return nullptr;
        }
        const symbol_t *sym = &g->check->names.symbols.items[sym_id];
        if (sym->fn_value != NODE_NONE || is_fn_type(g, ty)) {
            return LLVMConstNull(LLVMPointerTypeInContext(g->ctx, 0));
        }
        if (sym->kind == BIND_HASH && (g->check->names.flags[sym->decl] & RESOLVE_F_CONSTANT) != 0) {
            const ast_node_t *decl = ast_get(ast, sym->decl);
            if (decl == nullptr || decl->kind != AST_BIND_ITEM) {
                fail(g, "invalid '#' constant declaration #%" PRIu32, sym->decl);
                return nullptr;
            }
            type_id_t dummy = TYPE_NONE;
            return emit_const_expr(g, decl->b, TYPE_NONE, &dummy);
        }
        if (sym->fn != g->inst->key.fn.node || sym->slot.index >= g->inst->nslots ||
            g->slots[sym->slot.index] == nullptr) {
            fail(g, "missing slot %" PRIu32 " for symbol %" PRIu32 " in instance %" PRIu32,
                 sym->slot.index, sym_id, g->inst->id);
            return nullptr;
        }
        LLVMTypeRef load_ty = llvm_type_of(g, ty);
        if (load_ty == nullptr) {
            return nullptr;
        }
        return LLVMBuildLoad2(g->builder, load_ty, g->slots[sym->slot.index], "load");
    }
    case AST_UNARY: {
        node_id_t lit = NODE_NONE;
        if (is_negated_number(ast, id, &lit)) {
            return emit_literal(g, lit, true, ty);
        }
        LLVMValueRef operand = emit_expr(g, node->a);
        if (operand == nullptr) {
            return nullptr;
        }
        type_id_t op_ty = check_type_of(g->check, g->inst->id, node->a);
        return emit_unary_op(g, (token_kind_t)node->op, operand, op_ty);
    }
    case AST_BINARY: {
        token_kind_t op = (token_kind_t)node->op;
        if (op == TOK_AMP_AMP || op == TOK_PIPE_PIPE) {
            return emit_logical_binary(g, node->a, node->b, op == TOK_AMP_AMP);
        }
        LLVMValueRef lhs = emit_expr(g, node->a);
        if (lhs == nullptr) {
            return nullptr;
        }
        LLVMValueRef rhs = emit_expr(g, node->b);
        if (rhs == nullptr) {
            return nullptr;
        }
        type_id_t op_ty = check_type_of(g->check, g->inst->id, node->a);
        return emit_binary_op(g, op, lhs, rhs, op_ty);
    }
    case AST_CAST: {
        LLVMValueRef operand = emit_expr(g, node->b);
        if (operand == nullptr) {
            return nullptr;
        }
        type_id_t src = check_type_of(g->check, g->inst->id, node->b);
        return emit_cast(g, operand, src, ty);
    }
    case AST_CALL: {
        instance_id_t target = check_call_target(g->check, g->inst->id, id);
        if (target == INSTANCE_NONE || target >= g->check->instances.len) {
            fail(g, "missing call target for call #%" PRIu32 " in instance %" PRIu32, id,
                 g->inst->id);
            return nullptr;
        }
        node_list_t arg_nodes = ast_kids(ast, id);
        LLVMValueRef *args = nullptr;
        if (arg_nodes.len > 0) {
            args = arena_alloc(g->arena, (size_t)arg_nodes.len * sizeof *args);
            if (args == nullptr) {
                g->oom = true;
                return nullptr;
            }
            for (uint32_t i = 0; i < arg_nodes.len; i++) {
                args[i] = emit_expr(g, arg_nodes.items[i]);
                if (args[i] == nullptr) {
                    return nullptr;
                }
            }
        }
        const char *name = ty == TYPE_UNIT ? "" : "call";
        return LLVMBuildCall2(g->builder, g->fn_types[target], g->fn_vals[target], args,
                              arg_nodes.len, name);
    }
    default:
        fail(g, "unsupported expression %s (#%" PRIu32 ")", ast_kind_name(node->kind), id);
        return nullptr;
    }
}

/* Stores `val` into `sym`'s frame slot in the current instance. */
static void store_symbol(gen_t *g, symbol_id_t sym_id, LLVMValueRef val) {
    if (sym_id == SYMBOL_NONE || sym_id >= g->check->names.symbols.len) {
        fail(g, "invalid symbol %" PRIu32 " for store", sym_id);
        return;
    }
    const symbol_t *sym = &g->check->names.symbols.items[sym_id];
    if (sym->fn != g->inst->key.fn.node || sym->slot.index >= g->inst->nslots) {
        fail(g, "slot out of range for symbol %" PRIu32, sym_id);
        return;
    }
    if (g->slots[sym->slot.index] == nullptr) {
        return;
    }
    LLVMBuildStore(g->builder, val, g->slots[sym->slot.index]);
}

static void emit_block(gen_t *g, node_id_t block_id);

/* Emits a contiguous `?` / `: cond` / `:` chain starting at `stmts[start]`. */
static uint32_t emit_if_chain(gen_t *g, node_list_t stmts, uint32_t start) {
    const ast_t *ast = g->check->ast;
    uint32_t end = start + 1;
    while (end < stmts.len) {
        if ((g->check->names.flags[stmts.items[end]] & RESOLVE_F_UNREACHABLE) != 0) {
            break;
        }
        const ast_node_t *next = ast_get(ast, stmts.items[end]);
        if (next == nullptr || next->kind != AST_ELSE) {
            break;
        }
        end++;
    }

    LLVMBasicBlockRef merge_bb = append_block(g, "if.end");
    bool merge_reachable = false;
    bool fell_through = true;

    for (uint32_t i = start; i < end && !g->oom && g->error == nullptr; i++) {
        const ast_node_t *branch = ast_get(ast, stmts.items[i]);
        if (branch->a != NODE_NONE) {
            LLVMValueRef cond = emit_expr(g, branch->a);
            if (cond == nullptr) {
                return end;
            }
            LLVMBasicBlockRef then_bb = append_block(g, "if.then");
            LLVMBasicBlockRef next_bb = append_block(g, "if.next");
            LLVMBuildCondBr(g->builder, cond, then_bb, next_bb);

            LLVMPositionBuilderAtEnd(g->builder, then_bb);
            emit_block(g, branch->b);
            if (!block_terminated(g)) {
                LLVMBuildBr(g->builder, merge_bb);
                merge_reachable = true;
            }
            LLVMPositionBuilderAtEnd(g->builder, next_bb);
        } else {
            emit_block(g, branch->b);
            if (!block_terminated(g)) {
                LLVMBuildBr(g->builder, merge_bb);
                merge_reachable = true;
            }
            fell_through = false;
            break;
        }
    }

    if (fell_through && !block_terminated(g)) {
        LLVMBuildBr(g->builder, merge_bb);
        merge_reachable = true;
    }

    if (merge_reachable) {
        LLVMPositionBuilderAtEnd(g->builder, merge_bb);
    } else {
        LLVMDeleteBasicBlock(merge_bb);
    }
    return end;
}

/* Emits a `*` loop (infinite or conditional while). */
static void emit_loop(gen_t *g, const ast_node_t *node) {
    bool has_cond = node->b != NODE_NONE;
    LLVMBasicBlockRef cond_bb = has_cond ? append_block(g, "loop.cond") : nullptr;
    LLVMBasicBlockRef body_bb = append_block(g, "loop.body");
    LLVMBasicBlockRef exit_bb = append_block(g, "loop.end");

    if (has_cond) {
        LLVMBuildBr(g->builder, cond_bb);
        LLVMPositionBuilderAtEnd(g->builder, cond_bb);
        LLVMValueRef cond = emit_expr(g, node->b);
        if (cond == nullptr) {
            return;
        }
        LLVMBuildCondBr(g->builder, cond, body_bb, exit_bb);
    } else {
        LLVMBuildBr(g->builder, body_bb);
    }

    loop_ctx_t ctx = {
        .continue_bb = has_cond ? cond_bb : body_bb,
        .break_bb = exit_bb,
        .has_break = !has_cond ? false : true,
    };
    if (!array_push(g->arena, &g->loops, ctx)) {
        g->oom = true;
        return;
    }

    LLVMPositionBuilderAtEnd(g->builder, body_bb);
    emit_block(g, node->c);
    if (!block_terminated(g)) {
        LLVMBuildBr(g->builder, ctx.continue_bb);
    }

    bool exit_reachable = g->loops.items[g->loops.len - 1].has_break;
    g->loops.len--;

    if (exit_reachable) {
        LLVMPositionBuilderAtEnd(g->builder, exit_bb);
    } else {
        LLVMDeleteBasicBlock(exit_bb);
    }
}

/* Emits a `|` match statement. First matching arm wins; `:` is default. */
static void emit_match(gen_t *g, node_id_t id, const ast_node_t *node) {
    const ast_t *ast = g->check->ast;
    type_id_t subj_ty = check_type_of(g->check, g->inst->id, node->a);
    LLVMValueRef subj = emit_expr(g, node->a);
    if (subj == nullptr) {
        return;
    }

    node_list_t arms = ast_kids(ast, id);
    LLVMBasicBlockRef merge_bb = append_block(g, "match.end");
    bool merge_reachable = false;
    bool saw_default = false;
    bool saw_true = false;
    bool saw_false = false;

    for (uint32_t i = 0; i < arms.len && !g->oom && g->error == nullptr; i++) {
        node_id_t arm_id = arms.items[i];
        if ((g->check->names.flags[arm_id] & RESOLVE_F_UNREACHABLE) != 0) {
            break;
        }
        const ast_node_t *arm = ast_get(ast, arm_id);
        if (arm == nullptr) {
            continue;
        }

        if (arm->kind == AST_ARM_COLON ||
            (arm->kind == AST_ARM_PIPE && saw_false) ||
            (arm->kind == AST_ARM_FALSE && saw_true)) {
            emit_block(g, arm->a);
            if (!block_terminated(g)) {
                LLVMBuildBr(g->builder, merge_bb);
                merge_reachable = true;
            }
            saw_default = true;
            break;
        }

        LLVMBasicBlockRef arm_bb = append_block(g, "match.arm");
        LLVMBasicBlockRef next_bb = append_block(g, "match.next");

        if (arm->kind == AST_ARM_PIPE || arm->kind == AST_ARM_FALSE) {
            bool want_true = arm->kind == AST_ARM_PIPE;
            if (want_true) {
                saw_true = true;
            } else {
                saw_false = true;
            }
            LLVMValueRef cond = want_true ? subj
                                          : LLVMBuildXor(g->builder, subj,
                                                         LLVMConstInt(LLVMInt1TypeInContext(g->ctx),
                                                                      1, 0),
                                                         "match.not");
            LLVMBuildCondBr(g->builder, cond, arm_bb, next_bb);
        } else if (arm->kind == AST_ARM_COND) {
            node_list_t conds = ast_kids(ast, arm_id);
            for (uint32_t j = 0; j < conds.len; j++) {
                LLVMValueRef cv = emit_expr(g, conds.items[j]);
                if (cv == nullptr) {
                    return;
                }
                LLVMValueRef eq = emit_eq(g, subj, cv, subj_ty, false);
                if (j + 1 < conds.len) {
                    LLVMBasicBlockRef try_next = append_block(g, "match.or");
                    LLVMBuildCondBr(g->builder, eq, arm_bb, try_next);
                    LLVMPositionBuilderAtEnd(g->builder, try_next);
                } else {
                    LLVMBuildCondBr(g->builder, eq, arm_bb, next_bb);
                }
            }
        } else {
            fail(g, "unsupported match arm %s (#%" PRIu32 ")", ast_kind_name(arm->kind), arm_id);
            return;
        }

        LLVMPositionBuilderAtEnd(g->builder, arm_bb);
        emit_block(g, arm->a);
        if (!block_terminated(g)) {
            LLVMBuildBr(g->builder, merge_bb);
            merge_reachable = true;
        }
        LLVMPositionBuilderAtEnd(g->builder, next_bb);
    }

    if (!saw_default && !block_terminated(g)) {
        LLVMBuildBr(g->builder, merge_bb);
        merge_reachable = true;
    }

    if (merge_reachable) {
        LLVMPositionBuilderAtEnd(g->builder, merge_bb);
    } else {
        LLVMDeleteBasicBlock(merge_bb);
    }
}

/* Emits one `AST_BIND_ITEM` of a `$`, `~`, or `#` statement. */
static void emit_bind_item(gen_t *g, node_id_t item_id) {
    const ast_node_t *item = ast_get(g->check->ast, item_id);
    if (item == nullptr || item->kind != AST_BIND_ITEM) {
        return;
    }
    const ast_node_t *init = ast_get(g->check->ast, item->b);
    if (init == nullptr) {
        fail(g, "bind item #%" PRIu32 " has no initializer", item_id);
        return;
    }
    /* A function literal binds no runtime value. */
    if (init->kind == AST_FUNCTION) {
        return;
    }
    LLVMValueRef val = emit_expr(g, item->b);
    if (val == nullptr) {
        return;
    }
    symbol_id_t sym_id = check_symbol_of(g->check, g->inst->id, item_id);
    store_symbol(g, sym_id, val);
}

/* Emits a `^` return statement. */
static void emit_return(gen_t *g, const ast_node_t *node) {
    bool is_main = g->inst->id == 0;
    if (node->a == NODE_NONE || g->inst->return_type == TYPE_UNIT) {
        if (node->a != NODE_NONE) {
            /* Evaluate `^ expr` even when returning unit (e.g. a call). */
            (void)emit_expr(g, node->a);
        }
        if (is_main && g->main_result != nullptr) {
            fail(g, "unexpected bare return in non-unit <main>");
            return;
        }
        LLVMBuildRetVoid(g->builder);
        return;
    }
    LLVMValueRef val = emit_expr(g, node->a);
    if (val == nullptr) {
        return;
    }
    if (is_main && g->main_result != nullptr) {
        LLVMBuildStore(g->builder, val, g->main_result);
        LLVMBuildBr(g->builder, g->main_exit);
        g->main_has_return = true;
        return;
    }
    LLVMBuildRet(g->builder, val);
}

/* Emits a list of statements (stopping at RESOLVE_F_UNREACHABLE). */
static void emit_stmts(gen_t *g, node_id_t container_id) {
    const ast_t *ast = g->check->ast;
    node_list_t stmts = ast_kids(ast, container_id);
    uint32_t i = 0;
    while (i < stmts.len && !g->oom && g->error == nullptr) {
        node_id_t id = stmts.items[i];
        if ((g->check->names.flags[id] & RESOLVE_F_UNREACHABLE) != 0) {
            break;
        }
        if (block_terminated(g)) {
            break;
        }
        const ast_node_t *node = ast_get(ast, id);
        if (node == nullptr) {
            i++;
            continue;
        }
        switch (node->kind) {
        case AST_DOLLAR_BIND:
        case AST_TILDE_BIND:
        case AST_HASH_BIND: {
            node_list_t items = ast_kids(ast, id);
            for (uint32_t j = 0; j < items.len && !g->oom && g->error == nullptr; j++) {
                emit_bind_item(g, items.items[j]);
            }
            i++;
            break;
        }
        case AST_ASSIGN: {
            LLVMValueRef val = emit_expr(g, node->b);
            if (val == nullptr) {
                return;
            }
            symbol_id_t sym_id = check_symbol_of(g->check, g->inst->id, node->a);
            store_symbol(g, sym_id, val);
            i++;
            break;
        }
        case AST_IF:
            i = emit_if_chain(g, stmts, i);
            break;
        case AST_LOOP:
            emit_loop(g, node);
            i++;
            break;
        case AST_MATCH:
            emit_match(g, id, node);
            i++;
            break;
        case AST_RETURN:
            emit_return(g, node);
            i++;
            break;
        case AST_BREAK:
            if (g->loops.len == 0) {
                fail(g, "break outside loop at node #%" PRIu32, id);
                return;
            }
            g->loops.items[g->loops.len - 1].has_break = true;
            LLVMBuildBr(g->builder, g->loops.items[g->loops.len - 1].break_bb);
            i++;
            break;
        case AST_CONTINUE:
            if (g->loops.len == 0) {
                fail(g, "continue outside loop at node #%" PRIu32, id);
                return;
            }
            LLVMBuildBr(g->builder, g->loops.items[g->loops.len - 1].continue_bb);
            i++;
            break;
        case AST_EXPR_STMT:
            (void)emit_expr(g, node->a);
            i++;
            break;
        default:
            fail(g, "unsupported statement %s (#%" PRIu32 ")", ast_kind_name(node->kind), id);
            return;
        }
    }
}

static void emit_block(gen_t *g, node_id_t block_id) {
    const ast_node_t *block = ast_get(g->check->ast, block_id);
    if (block == nullptr || block->kind != AST_BLOCK) {
        return;
    }
    emit_stmts(g, block_id);
}

/* Declares the LLVM function header for one fn_instance_t. */
static bool declare_instance(gen_t *g, const fn_instance_t *inst) {
    LLVMTypeRef ret_ty = llvm_type_of(g, inst->return_type);
    if (ret_ty == nullptr) {
        return false;
    }
    LLVMTypeRef *param_tys = nullptr;
    if (inst->key.nargs > 0) {
        param_tys = arena_alloc(g->arena, (size_t)inst->key.nargs * sizeof *param_tys);
        if (param_tys == nullptr) {
            g->oom = true;
            return false;
        }
        for (uint32_t i = 0; i < inst->key.nargs; i++) {
            param_tys[i] = llvm_type_of(g, inst->key.args[i]);
            if (param_tys[i] == nullptr) {
                return false;
            }
        }
    }
    LLVMTypeRef fn_ty = LLVMFunctionType(ret_ty, param_tys, inst->key.nargs, /*IsVarArg=*/0);
    char name[32];
    snprintf(name, sizeof name, "xo.%" PRIu32, inst->id);
    LLVMValueRef fn = LLVMAddFunction(g->mod, name, fn_ty);
    LLVMSetLinkage(fn, LLVMExternalLinkage);
    g->fn_types[inst->id] = fn_ty;
    g->fn_vals[inst->id] = fn;
    return true;
}

/* Emits the body of one fn_instance_t. */
static void emit_instance(gen_t *g, const fn_instance_t *inst) {
    const fn_info_t *info = &g->check->names.fns.items[inst->fn_info];
    g->inst = inst;
    g->cur_fn = g->fn_vals[inst->id];
    g->main_result = nullptr;
    g->main_exit = nullptr;
    g->main_has_return = false;
    g->loops.len = 0;

    g->slots = nullptr;
    if (inst->nslots > 0) {
        g->slots = arena_alloc_zeroed(g->arena, (size_t)inst->nslots * sizeof *g->slots);
        if (g->slots == nullptr) {
            g->oom = true;
            return;
        }
    }

    LLVMBasicBlockRef entry = append_block(g, "entry");
    LLVMPositionBuilderAtEnd(g->builder, entry);

    /* Allocate one entry-block alloca per used frame slot. */
    for (uint32_t s = 0; s < inst->nslots; s++) {
        type_id_t st = inst->slot_types[s];
        if (st == TYPE_NONE || st == TYPE_UNIT || type_is_sentinel(st)) {
            continue;
        }
        LLVMTypeRef alloca_ty = llvm_type_of(g, st);
        if (alloca_ty == nullptr) {
            return;
        }
        char slot_name[32];
        snprintf(slot_name, sizeof slot_name, "slot.%" PRIu32, s);
        g->slots[s] = LLVMBuildAlloca(g->builder, alloca_ty, slot_name);
    }

    bool is_main = inst->id == 0;
    if (is_main && inst->return_type != TYPE_UNIT) {
        LLVMTypeRef res_ty = llvm_type_of(g, inst->return_type);
        if (res_ty == nullptr) {
            return;
        }
        g->main_result = LLVMBuildAlloca(g->builder, res_ty, "main.result");
        g->main_exit = append_block(g, "main.exit");
    }

    /* Store incoming parameters into their frame slots. */
    if (!is_main) {
        node_list_t params = ast_kids(g->check->ast, info->node);
        for (uint32_t i = 0; i < params.len && i < inst->key.nargs; i++) {
            symbol_id_t sym_id = g->check->names.symbol_of[params.items[i]];
            if (sym_id == SYMBOL_NONE) {
                continue;
            }
            const symbol_t *sym = &g->check->names.symbols.items[sym_id];
            LLVMValueRef param_val = LLVMGetParam(g->cur_fn, i);
            if (sym->slot.index < inst->nslots && g->slots[sym->slot.index] != nullptr) {
                LLVMBuildStore(g->builder, param_val, g->slots[sym->slot.index]);
            }
        }
    }

    /* Emit body statements (file node 0 for `<main>`, block node otherwise). */
    if (is_main) {
        emit_stmts(g, 0);
    } else {
        emit_block(g, info->body);
    }
    if (g->oom || g->error != nullptr) {
        return;
    }

    if (!block_terminated(g)) {
        if (inst->return_type == TYPE_UNIT) {
            LLVMBuildRetVoid(g->builder);
        } else {
            /* Exhaustive control flow (e.g. `|` + `_` match) can leave a dead fallthrough. */
            LLVMBuildUnreachable(g->builder);
        }
    }

    if (g->main_exit != nullptr) {
        if (g->main_has_return) {
            LLVMPositionBuilderAtEnd(g->builder, g->main_exit);
            LLVMTypeRef res_ty = llvm_type_of(g, inst->return_type);
            if (res_ty != nullptr) {
                LLVMValueRef val = LLVMBuildLoad2(g->builder, res_ty, g->main_result, "result");
                LLVMBuildRet(g->builder, val);
            }
        } else {
            LLVMDeleteBasicBlock(g->main_exit);
        }
    }
}

llvmgen_result_t llvmgen_emit(arena_t *arena, const check_t *check, const char *module_name) {
    llvmgen_result_t res = {0};
    if (arena == nullptr || check == nullptr || check->oom || check->has_errors ||
        check->instances.len == 0) {
        res.error = fmt_error(arena, "cannot generate IR from an unchecked or erroneous program");
        if (res.error == nullptr) {
            res.oom = true;
        }
        return res;
    }

    size_t ninst = check->instances.len;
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

    gen_t g = {
        .arena = arena,
        .check = check,
        .ctx = ctx,
        .mod = mod,
        .builder = builder,
        .fn_vals = arena_alloc_zeroed(arena, ninst * sizeof *g.fn_vals),
        .fn_types = arena_alloc_zeroed(arena, ninst * sizeof *g.fn_types),
    };
    if (g.fn_vals == nullptr || g.fn_types == nullptr) {
        g.oom = true;
    }

    for (size_t i = 0; i < ninst && !g.oom && g.error == nullptr; i++) {
        (void)declare_instance(&g, check->instances.items[i]);
    }
    for (size_t i = 0; i < ninst && !g.oom && g.error == nullptr; i++) {
        emit_instance(&g, check->instances.items[i]);
    }

    LLVMDisposeBuilder(builder);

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
    res.main_return_type = check->instances.items[0]->return_type;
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

bool llvmgen_jit_run(arena_t *arena, llvmgen_result_t *res, FILE *out, const char **err_out) {
    if (res == nullptr || !res->ok || res->mod == nullptr || res->ctx == nullptr) {
        if (err_out != nullptr) {
            *err_out = "no verified LLVM module to run";
        }
        llvmgen_dispose(res);
        return false;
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

    /* Transfer ownership of ctx and mod into the ORC ThreadSafeModule. */
    LLVMOrcThreadSafeContextRef ts_ctx = LLVMOrcCreateNewThreadSafeContextFromLLVMContext(res->ctx);
    res->ctx = nullptr;
    LLVMOrcThreadSafeModuleRef ts_mod = LLVMOrcCreateNewThreadSafeModule(res->mod, ts_ctx);
    res->mod = nullptr;
    LLVMOrcDisposeThreadSafeContext(ts_ctx);

    LLVMOrcJITDylibRef jd = LLVMOrcLLJITGetMainJITDylib(jit);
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

    LLVMOrcExecutorAddress addr = 0;
    err = LLVMOrcLLJITLookup(jit, &addr, "xo.0");
    if (err != nullptr) {
        if (err_out != nullptr) {
            *err_out = take_llvm_error(arena, err, "failed to look up xo.0");
        } else {
            LLVMConsumeError(err);
        }
        LLVMErrorRef disp_err = LLVMOrcDisposeLLJIT(jit);
        if (disp_err != nullptr) {
            LLVMConsumeError(disp_err);
        }
        return false;
    }

    print_result(res->main_return_type, addr, out != nullptr ? out : stdout);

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
 * passes its return value to the matching `xo_print_*` runtime helper (when
 * non-unit and not a function value), and returns 0.
 */
static bool emit_c_main(arena_t *arena, llvmgen_result_t *res) {
    LLVMValueRef xo_main = LLVMGetNamedFunction(res->mod, "xo.0");
    if (xo_main == nullptr) {
        res->error = fmt_error(arena, "missing entry function xo.0");
        res->ok = false;
        return false;
    }
    LLVMTypeRef xo_main_ty = LLVMGlobalGetValueType(xo_main);
    LLVMContextRef ctx = res->ctx;
    LLVMTypeRef i32_ty = LLVMInt32TypeInContext(ctx);
    LLVMTypeRef void_ty = LLVMVoidTypeInContext(ctx);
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
        LLVMTypeRef fn_ty = LLVMFunctionType(void_ty, params, 1, 0);
        LLVMValueRef printer = LLVMAddFunction(res->mod, printer_name, fn_ty);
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
