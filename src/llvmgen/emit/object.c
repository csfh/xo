/*
 * llvmgen/emit/object.c - Per-function PIC object compilation (direct and
 * hot-swap), glue object emission, optimization passes, and disposal.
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

    if (!g.oom && g.error == nullptr && lg_init_shapes(&g) &&
        lg_declare_fn(&g, &mod_ir->fns.items[fn_index])) {
        lg_emit_fn(&g, &mod_ir->fns.items[fn_index]);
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
    bool uses_wrapper = main_is_shape || type_is_str_like(main_ret) || main_is_list ||
                        type_is_closure(mod_ir->types, main_ret) ||
                        type_is_sum(mod_ir->types, main_ret) ||
                        type_is_task(mod_ir->types, main_ret);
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
    if (!lg_init_shapes(&g)) {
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
        .cap_fn_nodes = mod_ir->cap_fn_nodes,
        .n_cap_fn_nodes = mod_ir->n_cap_fn_nodes,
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
        LLVMValueRef c_main = LLVMAddFunction(mod, "main", lg_c_main_type(ctx));
        LLVMSetLinkage(c_main, LLVMExternalLinkage);
        LLVMBuilderRef b = LLVMCreateBuilderInContext(ctx);
        LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(ctx, c_main, "entry");
        LLVMPositionBuilderAtEnd(b, entry);
        lg_emit_aot_init(ctx, mod, b, c_main);
        bool is_unit = main_ret == TYPE_UNIT;
        LLVMValueRef val = LLVMBuildCall2(b, xo_main_ty, xo_main, nullptr, 0,
                                          is_unit ? "" : "res");
        LLVMTypeRef take_ty = nullptr;
        LLVMValueRef take_fn = lg_get_rt_fn(mod, ctx, "xo_take_err_exit", i32_ty,
                                            nullptr, 0, &take_ty);
        LLVMValueRef err_flag = LLVMBuildCall2(b, take_ty, take_fn, nullptr, 0, "errf");
        LLVMValueRef is_err = LLVMBuildICmp(b, LLVMIntNE, err_flag, LLVMConstInt(i32_ty, 0, 0),
                                            "iserr");
        LLVMValueRef base_code = nullptr;
        if (is_unit) {
            base_code = LLVMConstInt(i32_ty, 0, 0);
        } else if (type_is_signed_int(main_ret)) {
            unsigned bits = lg_type_bits(main_ret);
            base_code = bits < 32 ? LLVMBuildSExt(b, val, i32_ty, "sext")
                                  : (bits > 32 ? LLVMBuildTrunc(b, val, i32_ty, "trunc") : val);
        } else if (type_is_unsigned_int(main_ret)) {
            unsigned bits = lg_type_bits(main_ret);
            base_code = bits < 32 ? LLVMBuildZExt(b, val, i32_ty, "zext")
                                  : (bits > 32 ? LLVMBuildTrunc(b, val, i32_ty, "trunc") : val);
        } else {
            base_code = LLVMConstInt(i32_ty, 1, 0);
        }
        LLVMValueRef ret_code = LLVMBuildSelect(b, is_err, LLVMConstInt(i32_ty, 1, 0),
                                                base_code, "exitc");
        LLVMTypeRef shut_ty = nullptr;
        LLVMValueRef shut_fn = lg_get_rt_fn(mod, ctx, "xo_task_shutdown", i32_ty,
                                            &i32_ty, 1, &shut_ty);
        ret_code = LLVMBuildCall2(b, shut_ty, shut_fn, &ret_code, 1, "finexit");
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

LLVMTypeRef lg_c_main_type(LLVMContextRef ctx) {
    LLVMTypeRef params[2] = {LLVMInt32TypeInContext(ctx), LLVMPointerTypeInContext(ctx, 0)};
    return LLVMFunctionType(params[0], params, 2, 0);
}

void lg_emit_aot_init(LLVMContextRef ctx, LLVMModuleRef mod, LLVMBuilderRef builder,
                      LLVMValueRef main_fn) {
    LLVMTypeRef init_ty = nullptr;
    LLVMValueRef init_fn = lg_get_rt_helper(mod, ctx, "xo_rt_aot_init", nullptr, 0, &init_ty);
    LLVMBuildCall2(builder, init_ty, init_fn, nullptr, 0, "");
    LLVMTypeRef params[2] = {LLVMInt32TypeInContext(ctx), LLVMPointerTypeInContext(ctx, 0)};
    LLVMValueRef args[2] = {LLVMGetParam(main_fn, 0), LLVMGetParam(main_fn, 1)};
    LLVMTypeRef args_ty = nullptr;
    LLVMValueRef args_fn = lg_get_rt_helper(mod, ctx, "xo_rt_set_main_args", params, 2, &args_ty);
    LLVMBuildCall2(builder, args_ty, args_fn, args, 2, "");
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
    LLVMTypeRef wrap_ty = returns_i32 ? lg_c_main_type(res->ctx)
                                      : LLVMFunctionType(ret_ty, nullptr, 0, 0);
    LLVMValueRef wrap = LLVMAddFunction(res->mod, fn_name, wrap_ty);
    LLVMSetLinkage(wrap, LLVMExternalLinkage);

    LLVMBuilderRef builder = LLVMCreateBuilderInContext(res->ctx);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(res->ctx, wrap, "entry");
    LLVMPositionBuilderAtEnd(builder, entry);
    if (returns_i32) {
        lg_emit_aot_init(res->ctx, res->mod, builder, wrap);
    }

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
                              res->cap_fn_nodes, res->n_cap_fn_nodes,
                              res->main_return_type, 0)) {
        lg_emit_rc_op_raw(res->ctx, res->mod, builder, res->types, res->shapes_ir,
                          res->shape_field_types, res->cap_fn_nodes, res->n_cap_fn_nodes,
                          res->main_return_type, val, false);
    }
    if (returns_i32) {
        /* Non-unit, non-integer top-level return values yield exit code 1. */
        LLVMTypeRef i32_ty = ret_ty;
        int code = res->main_return_type == TYPE_UNIT ? 0 : 1;
        LLVMValueRef base = LLVMConstInt(i32_ty, (uint64_t)code, 0);
        LLVMTypeRef take_ty = nullptr;
        LLVMValueRef take_fn = lg_get_rt_fn(res->mod, res->ctx, "xo_take_err_exit", i32_ty,
                                            nullptr, 0, &take_ty);
        LLVMValueRef err_flag = LLVMBuildCall2(builder, take_ty, take_fn, nullptr, 0, "errf");
        LLVMValueRef is_err = LLVMBuildICmp(builder, LLVMIntNE, err_flag, LLVMConstInt(i32_ty, 0, 0),
                                            "iserr");
        LLVMValueRef ret_code = LLVMBuildSelect(builder, is_err, LLVMConstInt(i32_ty, 1, 0),
                                                base, "exitc");
        LLVMTypeRef shut_ty = nullptr;
        LLVMValueRef shut_fn = lg_get_rt_fn(res->mod, res->ctx, "xo_task_shutdown", i32_ty,
                                            &i32_ty, 1, &shut_ty);
        ret_code = LLVMBuildCall2(builder, shut_ty, shut_fn, &ret_code, 1, "finexit");
        LLVMBuildRet(builder, ret_code);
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
