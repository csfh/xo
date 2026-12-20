/*
 * llvmgen/aot.c - AOT C main wrapper, target setup, and object-file emission.
 */

#include "llvmgen/internal.h"

#include <string.h>

#include <llvm-c/Analysis.h>
#include <llvm-c/Target.h>
#include <llvm-c/TargetMachine.h>

static const char *const AOT_OPT_PIPELINE = "default<O2>";
static bool emit_c_main(arena_t *arena, llvmgen_result_t *res);

bool llvmgen_host_info(arena_t *arena, const char **triple_out,
                       const char **cpu_out, const char **features_out) {
    LLVMInitializeNativeTarget();
    char *triple = LLVMGetDefaultTargetTriple();
    char *cpu = LLVMGetHostCPUName();
    char *features = LLVMGetHostCPUFeatures();
    if (triple_out != nullptr) *triple_out = arena_strndup(arena, triple, strlen(triple));
    if (cpu_out != nullptr) *cpu_out = arena_strndup(arena, cpu, strlen(cpu));
    if (features_out != nullptr) *features_out = arena_strndup(arena, features, strlen(features));
    LLVMDisposeMessage(features);
    LLVMDisposeMessage(cpu);
    LLVMDisposeMessage(triple);
    return (triple_out == nullptr || *triple_out != nullptr) &&
           (cpu_out == nullptr || *cpu_out != nullptr) &&
           (features_out == nullptr || *features_out != nullptr);
}

static bool prepare_target_and_opt(arena_t *arena, llvmgen_result_t *res,
                                   bool for_jit, bool with_bench,
                                   bool *uses_wrapper_out,
                                   LLVMTargetMachineRef *tm_out,
                                   xo_profile_t *prof) {
    LLVMInitializeNativeTarget();
    LLVMInitializeNativeAsmPrinter();

    char *triple = LLVMGetDefaultTargetTriple();
    char *cpu = LLVMGetHostCPUName();
    char *features = LLVMGetHostCPUFeatures();
    LLVMTargetRef target = nullptr;
    char *msg = nullptr;

    if (LLVMGetTargetFromTriple(triple, &target, &msg) != 0) {
        res->error = lg_fmt_error(arena, "failed to get target for '%s': %s", triple,
                                  msg != nullptr ? msg : "unknown error");
        if (msg != nullptr) LLVMDisposeMessage(msg);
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
        res->error = lg_fmt_error(arena, "failed to create target machine for '%s'", triple);
        LLVMDisposeMessage(triple);
        res->ok = false;
        return false;
    }

    LLVMSetTarget(res->mod, triple);
    LLVMDisposeMessage(triple);

    LLVMTargetDataRef dl = LLVMCreateTargetDataLayout(tm);
    LLVMSetModuleDataLayout(res->mod, dl);
    LLVMDisposeTargetData(dl);

    bool uses_wrapper = res->main_shape_id != UINT32_MAX ||
                        res->main_return_type == TYPE_STR || res->main_is_list;
    if (uses_wrapper_out != nullptr) {
        *uses_wrapper_out = uses_wrapper;
    }
    if (for_jit) {
        if (uses_wrapper) {
            if (!lg_emit_main_value_printer(arena, res, "xo.main_print", false, true)) {
                LLVMDisposeTargetMachine(tm);
                return false;
            }
            if (with_bench &&
                !lg_emit_main_value_printer(arena, res, "xo.main_bench", false, false)) {
                LLVMDisposeTargetMachine(tm);
                return false;
            }
        }
    } else if (!emit_c_main(arena, res)) {
        LLVMDisposeTargetMachine(tm);
        return false;
    }

    if (LLVMVerifyModule(res->mod, LLVMReturnStatusAction, &msg) != 0) {
        res->error = lg_fmt_error(arena, "LLVM module verification failed: %s",
                                  msg != nullptr ? msg : "unknown error");
        if (msg != nullptr) LLVMDisposeMessage(msg);
        LLVMDisposeTargetMachine(tm);
        res->ok = false;
        return false;
    }
    if (msg != nullptr) {
        LLVMDisposeMessage(msg);
        msg = nullptr;
    }

    uint64_t t_opt0 = prof != nullptr ? xo_now_ns() : 0;
    if (!lg_run_passes(arena, res, AOT_OPT_PIPELINE, tm)) {
        LLVMDisposeTargetMachine(tm);
        return false;
    }
    if (prof != nullptr) {
        prof->llvm_opt_ns = xo_now_ns() - t_opt0;
    }

    *tm_out = tm;
    return true;
}

bool llvmgen_emit_object_bytes(arena_t *arena, llvmgen_result_t *res,
                               bool for_jit, bool with_bench,
                               const uint8_t **out_bytes, size_t *out_size,
                               bool *out_uses_wrapper, xo_profile_t *prof) {
    if (res == nullptr || !res->ok || res->mod == nullptr || res->ctx == nullptr) {
        if (res != nullptr) {
            res->error = lg_fmt_error(arena, "no verified LLVM module to emit");
            res->ok = false;
        }
        return false;
    }
    LLVMTargetMachineRef tm = nullptr;
    if (!prepare_target_and_opt(arena, res, for_jit, with_bench, out_uses_wrapper, &tm, prof)) {
        return false;
    }
    char *msg = nullptr;
    LLVMMemoryBufferRef mb = nullptr;
    uint64_t t_cg0 = prof != nullptr ? xo_now_ns() : 0;
    if (LLVMTargetMachineEmitToMemoryBuffer(tm, res->mod, LLVMObjectFile, &msg, &mb) != 0) {
        res->error = lg_fmt_error(arena, "failed to emit object buffer: %s",
                                  msg != nullptr ? msg : "unknown error");
        if (msg != nullptr) LLVMDisposeMessage(msg);
        LLVMDisposeTargetMachine(tm);
        res->ok = false;
        return false;
    }
    if (prof != nullptr) {
        prof->llvm_codegen_ns = xo_now_ns() - t_cg0;
    }
    if (msg != nullptr) LLVMDisposeMessage(msg);
    LLVMDisposeTargetMachine(tm);

    size_t sz = LLVMGetBufferSize(mb);
    const char *ptr = LLVMGetBufferStart(mb);
    uint8_t *copy = arena_alloc(arena, sz);
    if (copy == nullptr) {
        LLVMDisposeMemoryBuffer(mb);
        res->oom = true;
        res->ok = false;
        return false;
    }
    memcpy(copy, ptr, sz);
    LLVMDisposeMemoryBuffer(mb);
    *out_bytes = copy;
    *out_size = sz;
    return true;
}

static bool emit_c_main(arena_t *arena, llvmgen_result_t *res) {
    if (res->main_shape_id != UINT32_MAX || res->main_return_type == TYPE_STR ||
        res->main_is_list) {
        return lg_emit_main_value_printer(arena, res, "main", true, true);
    }
    LLVMValueRef xo_main = LLVMGetNamedFunction(res->mod, "xo.0");
    if (xo_main == nullptr) {
        res->error = lg_fmt_error(arena, "missing entry function xo.0");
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
        if (lg_type_bits(ty) < 64) {
            val = LLVMBuildSExt(builder, val, printer_arg_ty, "sext");
        }
    } else if (type_is_unsigned_int(ty)) {
        printer_name = "xo_print_ui64";
        printer_arg_ty = LLVMInt64TypeInContext(ctx);
        if (lg_type_bits(ty) < 64) {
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
        LLVMValueRef printer = lg_get_rt_helper(res->mod, ctx, printer_name, params, 1, &fn_ty);
        LLVMBuildCall2(builder, fn_ty, printer, &val, 1, "");
    }

    LLVMBuildRet(builder, LLVMConstInt(i32_ty, 0, 0));
    LLVMDisposeBuilder(builder);
    return true;
}

bool llvmgen_emit_object(arena_t *arena, llvmgen_result_t *res, const char *obj_path) {
    return llvmgen_emit_object_ex(arena, res, obj_path, nullptr);
}

bool llvmgen_emit_object_ex(arena_t *arena, llvmgen_result_t *res, const char *obj_path,
                            xo_profile_t *prof) {
    if (res == nullptr || !res->ok || res->mod == nullptr || res->ctx == nullptr) {
        if (res != nullptr) {
            res->error = lg_fmt_error(arena, "no verified LLVM module to emit");
            res->ok = false;
        }
        return false;
    }
    if (obj_path == nullptr || obj_path[0] == '\0') {
        res->error = lg_fmt_error(arena, "empty object output path");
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
        res->error = lg_fmt_error(arena, "failed to get target for '%s': %s", triple,
                               msg != nullptr ? msg : "unknown error");
        if (msg != nullptr) LLVMDisposeMessage(msg);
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
        res->error = lg_fmt_error(arena, "failed to create target machine for '%s'", triple);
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
        res->error = lg_fmt_error(arena, "LLVM module verification failed: %s",
                               msg != nullptr ? msg : "unknown error");
        if (msg != nullptr) LLVMDisposeMessage(msg);
        LLVMDisposeTargetMachine(tm);
        res->ok = false;
        return false;
    }
    if (msg != nullptr) {
        LLVMDisposeMessage(msg);
        msg = nullptr;
    }

    uint64_t t_opt0 = prof != nullptr ? xo_now_ns() : 0;
    if (!lg_run_passes(arena, res, AOT_OPT_PIPELINE, tm)) {
        LLVMDisposeTargetMachine(tm);
        return false;
    }
    if (prof != nullptr) {
        prof->llvm_opt_ns = xo_now_ns() - t_opt0;
    }

    uint64_t t_cg0 = prof != nullptr ? xo_now_ns() : 0;
    if (LLVMTargetMachineEmitToFile(tm, res->mod, obj_path, LLVMObjectFile, &msg) != 0) {
        res->error = lg_fmt_error(arena, "failed to emit object '%s': %s", obj_path,
                               msg != nullptr ? msg : "unknown error");
        if (msg != nullptr) LLVMDisposeMessage(msg);
        LLVMDisposeTargetMachine(tm);
        res->ok = false;
        return false;
    }
    if (prof != nullptr) {
        prof->llvm_codegen_ns = xo_now_ns() - t_cg0;
    }
    if (msg != nullptr) LLVMDisposeMessage(msg);

    LLVMDisposeTargetMachine(tm);
    return true;
}

