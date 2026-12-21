/*
 * llvmgen/internal.h - Private state and helpers shared by llvmgen modules.
 */

#ifndef XO_LLVMGEN_INTERNAL_H
#define XO_LLVMGEN_INTERNAL_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include <llvm-c/Core.h>
#include <llvm-c/Error.h>
#include <llvm-c/LLJIT.h>
#include <llvm-c/Orc.h>
#include <llvm-c/TargetMachine.h>

#include "base/arena.h"
#include "base/array.h"
#include "ir/ir.h"
#include "llvmgen/inline_list.h"
#include "llvmgen/llvmgen.h"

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

    /* One constant `{ ptr, i64, ptr }` fat slice per deduplicated string pool entry. */
    LLVMValueRef *str_vals;
    uint32_t str_counter;

    /* Lazily declared @llvm.trap() intrinsic. */
    LLVMValueRef trap_fn;
    LLVMTypeRef trap_ty;

    /* Lazily initialized TBAA metadata tags for list headers vs elements. */
    xo_list_tbaa_t list_tbaa;
    bool has_list_tbaa;

    /* Lazily created host data layout for IR_ALLOC/list/strbuf size/align (never mutates mod). */
    LLVMTargetMachineRef alloc_tm;
    LLVMTargetDataRef alloc_dl;

    /* Current function being emitted. */
    const ir_fn_t *fn;
    LLVMValueRef cur_fn;
    LLVMValueRef *slots;         /* alloca per frame slot (or NULL if unused) */
    bool *slot_is_ptr;           /* true ONLY for synthetic IR_ALLOC i64/shape ptr slots */
    LLVMValueRef *vals;          /* LLVMValueRef per ir_val_t in current function */
    LLVMBasicBlockRef *blocks;   /* one LLVM basic block per ir_block_t */
    array_t(uint32_t) region_ids;
    array_t(LLVMValueRef) region_allocas;
    LLVMValueRef strbuf_alloca;  /* entry-block xo_strbuf_t (when fn has IR_STR_BUILD) */
    LLVMValueRef strlen_alloca;  /* entry-block i64 out-len (when fn has IR_STR_BUILD) */
    LLVMValueRef main_result;    /* `<main>` result alloca when non-unit */
    LLVMBasicBlockRef main_exit;
    bool main_has_return;

    /* Per-function object emission mode (uses `xo.h.<hex>` symbols, omits `main.exit`). */
    bool per_fn_mode;
    bool hotswap_mode;
    const uint8_t (*fn_hashes)[XO_BLAKE3_OUT_LEN];
    const uint32_t *fn_slots;

    /* Failure state. */
    bool oom;
    const char *error;
} gen_t;


[[gnu::format(printf, 2, 3)]]
const char *lg_fmt_error(arena_t *arena, const char *fmt, ...);
[[gnu::format(printf, 2, 3)]]
void lg_fail(gen_t *g, const char *fmt, ...);
const char *lg_take_llvm_error(arena_t *arena, LLVMErrorRef err, const char *prefix);
unsigned lg_type_bits(type_id_t id);
LLVMTypeRef lg_llvm_list_header_type(LLVMContextRef ctx);
LLVMTypeRef lg_llvm_type_of_raw(LLVMContextRef ctx, const type_table_t *types,
                                const shape_info_array_t *shapes, type_id_t id);
LLVMTypeRef lg_llvm_type_of(gen_t *g, type_id_t id);
void lg_emit_trap_if(gen_t *g, LLVMValueRef cond, const char *reason);
LLVMValueRef lg_get_rt_fn(LLVMModuleRef mod, LLVMContextRef ctx, const char *name,
                          LLVMTypeRef ret_ty, LLVMTypeRef *params, unsigned nparams,
                          LLVMTypeRef *fn_ty_out);
LLVMValueRef lg_get_rt_helper(LLVMModuleRef mod, LLVMContextRef ctx, const char *name,
                              LLVMTypeRef *params, unsigned nparams, LLVMTypeRef *fn_ty_out);
bool lg_run_passes(arena_t *arena, llvmgen_result_t *res, const char *pipeline,
                   LLVMTargetMachineRef tm);
bool lg_emit_main_value_printer(arena_t *arena, llvmgen_result_t *res,
                                const char *target_fn_name, const char *fn_name,
                                bool returns_i32, bool print_it);
bool lg_type_is_rc_cap_raw(const type_table_t *types, const shape_info_array_t *shapes,
                          type_id_t *const *sft, type_id_t tid, uint32_t depth);
void lg_emit_rc_op_raw(LLVMContextRef ctx, LLVMModuleRef mod, LLVMBuilderRef builder,
                       const type_table_t *types, const shape_info_array_t *shapes,
                       type_id_t *const *sft, type_id_t ty, LLVMValueRef val,
                       bool is_retain);
bool lg_create_host_tm(arena_t *arena, LLVMTargetMachineRef *tm_out,
                       char **triple_out, const char **err_out);
bool lg_create_jit_with_rt(arena_t *arena, LLVMOrcLLJITRef *jit_out,
                           LLVMOrcJITDylibRef *jd_out, const char **err_out);
bool lg_emit_module_to_bytes(arena_t *arena, llvmgen_result_t *res,
                             const char *pipeline,
                             const uint8_t **out_bytes, size_t *out_size,
                             xo_profile_t *prof);

/* ops.c */
LLVMValueRef lg_emit_cast(gen_t *g, LLVMValueRef val, type_id_t src, type_id_t dst);
LLVMValueRef lg_emit_binary_op(gen_t *g, token_kind_t op, LLVMValueRef lhs, LLVMValueRef rhs,
                               type_id_t ty);
LLVMValueRef lg_emit_unary_op(gen_t *g, token_kind_t op, LLVMValueRef val, type_id_t ty);

/* print_fmt.c */
void lg_emit_fmt_value(arena_t *arena, LLVMContextRef ctx, LLVMModuleRef mod,
                       LLVMBuilderRef builder, LLVMValueRef sb,
                       const type_table_t *types, const llvmgen_shape_t *shapes,
                       uint32_t nshapes, type_id_t ty, LLVMValueRef val,
                       bool quote_str, const char **err_out, bool *oom_out);
void lg_emit_print_value(arena_t *arena, LLVMContextRef ctx, LLVMModuleRef mod,
                         LLVMBuilderRef builder, const type_table_t *types,
                         const llvmgen_shape_t *shapes, uint32_t nshapes,
                         type_id_t ty, LLVMValueRef val, const char **err_out,
                         bool *oom_out);

#endif
