/*
 * llvmgen/jit.c - ORC LLJIT execution, runtime symbol table, and benchmarking.
 */

#include "llvmgen/internal.h"

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <llvm-c/LLJIT.h>
#include <llvm-c/Object.h>
#include <llvm-c/Orc.h>
#include <llvm-c/Target.h>

static const char *const JIT_OPT_PIPELINE = "default<O2>";

bool llvmgen_optimize(arena_t *arena, llvmgen_result_t *res) {
    if (res == nullptr || !res->ok || res->mod == nullptr) {
        return false;
    }
    return lg_run_passes(arena, res, JIT_OPT_PIPELINE, nullptr);
}


/* Calls `<main>` without printing and infers its POSIX exit code (0..255). */
static int run_exit_code(type_id_t ty, LLVMOrcExecutorAddress addr) {
    switch (ty) {
    case TYPE_UNIT: {
        void (*fn)(void) = (void (*)(void))(uintptr_t)addr;
        fn();
        return 0;
    }
    case TYPE_I8: {
        int8_t (*fn)(void) = (int8_t (*)(void))(uintptr_t)addr;
        return (int)((uint64_t)(int64_t)fn() & 0xFFu);
    }
    case TYPE_I16: {
        int16_t (*fn)(void) = (int16_t (*)(void))(uintptr_t)addr;
        return (int)((uint64_t)(int64_t)fn() & 0xFFu);
    }
    case TYPE_I32: {
        int32_t (*fn)(void) = (int32_t (*)(void))(uintptr_t)addr;
        return (int)((uint64_t)(int64_t)fn() & 0xFFu);
    }
    case TYPE_I64: {
        int64_t (*fn)(void) = (int64_t (*)(void))(uintptr_t)addr;
        return (int)((uint64_t)fn() & 0xFFu);
    }
    case TYPE_UI8: {
        uint8_t (*fn)(void) = (uint8_t (*)(void))(uintptr_t)addr;
        return (int)(fn() & 0xFFu);
    }
    case TYPE_UI16: {
        uint16_t (*fn)(void) = (uint16_t (*)(void))(uintptr_t)addr;
        return (int)(fn() & 0xFFu);
    }
    case TYPE_UI32: {
        uint32_t (*fn)(void) = (uint32_t (*)(void))(uintptr_t)addr;
        return (int)(fn() & 0xFFu);
    }
    case TYPE_UI64: {
        uint64_t (*fn)(void) = (uint64_t (*)(void))(uintptr_t)addr;
        return (int)(fn() & 0xFFu);
    }
    case TYPE_BOOL: {
        uint8_t (*fn)(void) = (uint8_t (*)(void))(uintptr_t)addr;
        (void)fn();
        return 1;
    }
    case TYPE_F32: {
        float (*fn)(void) = (float (*)(void))(uintptr_t)addr;
        (void)fn();
        return 1;
    }
    case TYPE_F64: {
        double (*fn)(void) = (double (*)(void))(uintptr_t)addr;
        (void)fn();
        return 1;
    }
    default: {
        void *(*fn)(void) = (void *(*)(void))(uintptr_t)addr;
        (void)fn();
        return 1;
    }
    }
}


static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a;
    uint64_t y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

/* Redirects fd 1 to /dev/null and returns the saved stdout fd (or -1 on error). */
static int mute_stdout_begin(void) {
    fflush(stdout);
    int devnull = open("/dev/null", O_WRONLY);
    if (devnull < 0) {
        return -1;
    }
    int saved = dup(STDOUT_FILENO);
    if (saved < 0) {
        close(devnull);
        return -1;
    }
    if (dup2(devnull, STDOUT_FILENO) < 0) {
        close(saved);
        close(devnull);
        return -1;
    }
    close(devnull);
    return saved;
}

static void mute_stdout_end(int saved) {
    if (saved < 0) {
        return;
    }
    fflush(stdout);
    (void)dup2(saved, STDOUT_FILENO);
    close(saved);
}

/* Invokes the entry function once, discarding scalar return values cleanly. */
static void call_entry_discard(type_id_t ty, bool is_wrapper, LLVMOrcExecutorAddress addr) {
    if (is_wrapper || ty == TYPE_UNIT) {
        void (*fn)(void) = (void (*)(void))(uintptr_t)addr;
        fn();
        return;
    }
    switch (ty) {
    case TYPE_BOOL: {
        uint8_t (*fn)(void) = (uint8_t (*)(void))(uintptr_t)addr;
        volatile uint8_t sink = fn();
        (void)sink;
        break;
    }
    case TYPE_I8: {
        int8_t (*fn)(void) = (int8_t (*)(void))(uintptr_t)addr;
        volatile int8_t sink = fn();
        (void)sink;
        break;
    }
    case TYPE_I16: {
        int16_t (*fn)(void) = (int16_t (*)(void))(uintptr_t)addr;
        volatile int16_t sink = fn();
        (void)sink;
        break;
    }
    case TYPE_I32: {
        int32_t (*fn)(void) = (int32_t (*)(void))(uintptr_t)addr;
        volatile int32_t sink = fn();
        (void)sink;
        break;
    }
    case TYPE_I64: {
        int64_t (*fn)(void) = (int64_t (*)(void))(uintptr_t)addr;
        volatile int64_t sink = fn();
        (void)sink;
        break;
    }
    case TYPE_UI8: {
        uint8_t (*fn)(void) = (uint8_t (*)(void))(uintptr_t)addr;
        volatile uint8_t sink = fn();
        (void)sink;
        break;
    }
    case TYPE_UI16: {
        uint16_t (*fn)(void) = (uint16_t (*)(void))(uintptr_t)addr;
        volatile uint16_t sink = fn();
        (void)sink;
        break;
    }
    case TYPE_UI32: {
        uint32_t (*fn)(void) = (uint32_t (*)(void))(uintptr_t)addr;
        volatile uint32_t sink = fn();
        (void)sink;
        break;
    }
    case TYPE_UI64: {
        uint64_t (*fn)(void) = (uint64_t (*)(void))(uintptr_t)addr;
        volatile uint64_t sink = fn();
        (void)sink;
        break;
    }
    case TYPE_F32: {
        float (*fn)(void) = (float (*)(void))(uintptr_t)addr;
        volatile float sink = fn();
        (void)sink;
        break;
    }
    case TYPE_F64: {
        double (*fn)(void) = (double (*)(void))(uintptr_t)addr;
        volatile double sink = fn();
        (void)sink;
        break;
    }
    default: {
        void *(*fn)(void) = (void *(*)(void))(uintptr_t)addr;
        void *volatile sink = fn();
        (void)sink;
        break;
    }
    }
}

bool llvmgen_jit_run(arena_t *arena, llvmgen_result_t *res, FILE *out, const char **err_out) {
    return llvmgen_jit_run_ex(arena, res, out, nullptr, nullptr, err_out);
}

bool lg_create_jit_with_rt(arena_t *arena, LLVMOrcLLJITRef *jit_out,
                           LLVMOrcJITDylibRef *jd_out, const char **err_out) {
    LLVMInitializeNativeTarget();
    LLVMInitializeNativeAsmPrinter();

    LLVMOrcLLJITRef jit = nullptr;
    LLVMErrorRef err = LLVMOrcCreateLLJIT(&jit, nullptr);
    if (err != nullptr) {
        if (err_out != nullptr) {
            *err_out = lg_take_llvm_error(arena, err, "failed to create ORC LLJIT");
        } else {
            LLVMConsumeError(err);
        }
        return false;
    }

    LLVMOrcJITDylibRef jd = LLVMOrcLLJITGetMainJITDylib(jit);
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
        {"xo_list_new_region", (void (*)(void))(uintptr_t)&xo_list_new_region},
        {"xo_list_new_rc", (void (*)(void))(uintptr_t)&xo_list_new_rc},
        {"xo_list_reserve", (void (*)(void))(uintptr_t)&xo_list_reserve},
        {"xo_list_drop_plain", (void (*)(void))(uintptr_t)&xo_list_drop_plain},
        {"xo_list_free_data", (void (*)(void))(uintptr_t)&xo_list_free_data},
        {"xo_strbuf_init", (void (*)(void))(uintptr_t)&xo_strbuf_init},
        {"xo_strbuf_str", (void (*)(void))(uintptr_t)&xo_strbuf_str},
        {"xo_strbuf_bytes", (void (*)(void))(uintptr_t)&xo_strbuf_bytes},
        {"xo_strbuf_str_quoted", (void (*)(void))(uintptr_t)&xo_strbuf_str_quoted},
        {"xo_strbuf_i64", (void (*)(void))(uintptr_t)&xo_strbuf_i64},
        {"xo_strbuf_ui64", (void (*)(void))(uintptr_t)&xo_strbuf_ui64},
        {"xo_strbuf_f32", (void (*)(void))(uintptr_t)&xo_strbuf_f32},
        {"xo_strbuf_f64", (void (*)(void))(uintptr_t)&xo_strbuf_f64},
        {"xo_strbuf_bool", (void (*)(void))(uintptr_t)&xo_strbuf_bool},
        {"xo_strbuf_finish_region", (void (*)(void))(uintptr_t)&xo_strbuf_finish_region},
        {"xo_strbuf_finish_rc", (void (*)(void))(uintptr_t)&xo_strbuf_finish_rc},
        {"xo_strbuf_destroy", (void (*)(void))(uintptr_t)&xo_strbuf_destroy},
        {"xo_rt_stats_enabled", (void (*)(void))(uintptr_t)&xo_rt_stats_enabled},
        {"xo_sleep_ms", (void (*)(void))(uintptr_t)&xo_sleep_ms},
        {"xo_now_ms", (void (*)(void))(uintptr_t)&xo_now_ms},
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
            *err_out = lg_take_llvm_error(arena, err, "failed to define runtime symbols in JIT");
        } else {
            LLVMConsumeError(err);
        }
        LLVMErrorRef disp_err = LLVMOrcDisposeLLJIT(jit);
        if (disp_err != nullptr) LLVMConsumeError(disp_err);
        return false;
    }
    *jit_out = jit;
    *jd_out = jd;
    return true;
}

static bool run_jit_loaded(arena_t *arena, LLVMOrcLLJITRef jit, const char *main_symbol,
                           type_id_t main_return_type, bool main_uses_wrapper,
                           uint64_t t_jit0, FILE *out,
                           const llvmgen_run_opts_t *opts, llvmgen_bench_t *bench_out,
                           const char **err_out) {
    bool do_profile = opts != nullptr && opts->profile;
    bool do_bench = opts != nullptr && opts->bench;
    xo_profile_t *prof = opts != nullptr ? opts->prof : nullptr;

    const char *entry_name = main_uses_wrapper ? "xo.main_print" : main_symbol;
    LLVMOrcExecutorAddress addr = 0;
    LLVMErrorRef err = LLVMOrcLLJITLookup(jit, &addr, entry_name);
    if (err != nullptr) {
        if (err_out != nullptr) {
            *err_out = lg_take_llvm_error(arena, err, "failed to look up entry symbol");
        } else {
            LLVMConsumeError(err);
        }
        LLVMErrorRef disp_err = LLVMOrcDisposeLLJIT(jit);
        if (disp_err != nullptr) LLVMConsumeError(disp_err);
        return false;
    }

    LLVMOrcExecutorAddress bench_addr = addr;
    if (do_bench && main_uses_wrapper) {
        err = LLVMOrcLLJITLookup(jit, &bench_addr, "xo.main_bench");
        if (err != nullptr) {
            if (err_out != nullptr) {
                *err_out = lg_take_llvm_error(arena, err, "failed to look up benchmark wrapper");
            } else {
                LLVMConsumeError(err);
            }
            LLVMErrorRef disp_err = LLVMOrcDisposeLLJIT(jit);
            if (disp_err != nullptr) LLVMConsumeError(disp_err);
            return false;
        }
    }
    if (prof != nullptr) {
        prof->llvm_jit_ns = xo_now_ns() - t_jit0;
    }

    FILE *target_out = out != nullptr ? out : stdout;
    if (!do_bench) {
        if (do_profile) {
            xo_rt_stats_reset(true);
        }
        uint64_t t_exec0 = prof != nullptr ? xo_now_ns() : 0;
        int exit_code = 0;
        if (main_uses_wrapper) {
            void (*fn)(void) = (void (*)(void))(uintptr_t)addr;
            fn();
            fflush(stdout);
            exit_code = main_return_type == TYPE_UNIT ? 0 : 1;
        } else {
            exit_code = run_exit_code(main_return_type, addr);
            fflush(target_out);
        }
        if (opts != nullptr && opts->exit_code_out != nullptr) {
            *opts->exit_code_out = exit_code;
        }
        if (prof != nullptr) {
            prof->exec_ns = xo_now_ns() - t_exec0;
        }
        if (do_profile) {
            if (opts->rt_out != nullptr) {
                *opts->rt_out = xo_rt_stats_get();
            }
            xo_rt_stats_reset(false);
        }
    } else {
        /* First run: show program output normally unless --json wants pure stdout. */
        int saved_first = opts->mute_program_out ? mute_stdout_begin() : -1;
        if (main_uses_wrapper) {
            void (*fn)(void) = (void (*)(void))(uintptr_t)addr;
            fn();
            fflush(stdout);
        } else {
            (void)run_exit_code(main_return_type, addr);
            fflush(target_out);
        }
        mute_stdout_end(saved_first);

        int saved = mute_stdout_begin();

        xo_rt_stats_reset(true);
        call_entry_discard(main_return_type, main_uses_wrapper, bench_addr);
        xo_rt_stats_t rt_stats = xo_rt_stats_get();
        xo_rt_stats_reset(false);

        uint64_t probe0 = xo_now_ns();
        call_entry_discard(main_return_type, main_uses_wrapper, bench_addr);
        uint64_t probe_ns = xo_now_ns() - probe0;

        uint64_t batch = 1;
        uint64_t samples = 0;
        if (opts->bench_iters > 0) {
            uint64_t req = opts->bench_iters;
            if (req <= 10000) {
                batch = 1;
                samples = req;
            } else {
                uint64_t max_samples = 10000;
                while (batch < 16384 && req / batch > max_samples) {
                    batch *= 2;
                }
                if (req % batch != 0) {
                    batch = 1;
                }
                samples = req / batch;
            }
        } else {
            uint64_t est = probe_ns > 0 ? probe_ns : 1;
            while (batch < 16384 && est * batch < 50000ULL) {
                batch *= 2;
            }
            uint64_t per_sample = est * batch;
            samples = 200000000ULL / (per_sample > 0 ? per_sample : 1);
            if (samples < 10) {
                samples = 10;
            } else if (samples > 2000) {
                samples = 2000;
            }
        }

        uint64_t warmup = opts->bench_warmup;
        if (warmup == 0) {
            warmup = (probe_ns > 5000000ULL) ? 1 : (probe_ns > 500000ULL ? 3 : 10);
        }
        for (uint64_t w = 0; w < warmup; w++) {
            call_entry_discard(main_return_type, main_uses_wrapper, bench_addr);
        }

        uint64_t *durs = arena_alloc(arena, (size_t)samples * sizeof *durs);
        if (durs == nullptr) {
            mute_stdout_end(saved);
            if (err_out != nullptr) *err_out = "out of memory allocating benchmark samples";
            LLVMErrorRef disp_err = LLVMOrcDisposeLLJIT(jit);
            if (disp_err != nullptr) LLVMConsumeError(disp_err);
            return false;
        }

        uint64_t total_ns = 0;
        for (uint64_t s = 0; s < samples; s++) {
            uint64_t s0 = xo_now_ns();
            for (uint64_t b = 0; b < batch; b++) {
                call_entry_discard(main_return_type, main_uses_wrapper, bench_addr);
            }
            uint64_t dt = xo_now_ns() - s0;
            total_ns += dt;
            durs[s] = dt / batch;
        }

        mute_stdout_end(saved);

        qsort(durs, (size_t)samples, sizeof *durs, cmp_u64);
        uint64_t iters = samples * batch;
        if (bench_out != nullptr) {
            *bench_out = (llvmgen_bench_t){
                .iters = iters,
                .batch = batch,
                .warmup = warmup,
                .min_ns = durs[0],
                .p50_ns = durs[samples / 2],
                .mean_ns = iters > 0 ? total_ns / iters : 0,
                .p95_ns = durs[(size_t)((double)(samples - 1) * 0.95)],
                .max_ns = durs[samples - 1],
                .total_ns = total_ns,
                .rt_stats = rt_stats,
            };
        }
    }

    err = LLVMOrcDisposeLLJIT(jit);
    if (err != nullptr) {
        if (err_out != nullptr) {
            *err_out = lg_take_llvm_error(arena, err, "failed to dispose ORC LLJIT");
        } else {
            LLVMConsumeError(err);
        }
        return false;
    }
    return true;
}

bool llvmgen_validate_object(const uint8_t *obj_bytes, size_t obj_size) {
    if (obj_bytes == nullptr || obj_size == 0) {
        return false;
    }
    LLVMMemoryBufferRef mb = LLVMCreateMemoryBufferWithMemoryRange(
        (const char *)obj_bytes, obj_size, "xo.check", /*RequiresNullTerminator=*/0);
    if (mb == nullptr) {
        return false;
    }
    char *msg = nullptr;
    LLVMBinaryRef bin = LLVMCreateBinary(mb, nullptr, &msg);
    bool ok = bin != nullptr;
    if (bin != nullptr) {
        LLVMDisposeBinary(bin);
    }
    if (msg != nullptr) {
        LLVMDisposeMessage(msg);
    }
    LLVMDisposeMemoryBuffer(mb);
    return ok;
}

bool llvmgen_jit_run_objects(arena_t *arena,
                             const llvmgen_obj_t *objs, size_t n_objs,
                             const uint8_t main_hash[XO_BLAKE3_OUT_LEN],
                             type_id_t main_return_type,
                             bool main_uses_wrapper, FILE *out,
                             const llvmgen_run_opts_t *opts,
                             llvmgen_bench_t *bench_out,
                             size_t *failed_obj_index,
                             const char **err_out) {
    if (failed_obj_index != nullptr) {
        *failed_obj_index = SIZE_MAX;
    }
    if (objs == nullptr || n_objs == 0 || main_hash == nullptr) {
        if (err_out != nullptr) *err_out = "no object buffers to load into ORC LLJIT";
        return false;
    }
    xo_profile_t *prof = opts != nullptr ? opts->prof : nullptr;
    uint64_t t_jit0 = prof != nullptr ? xo_now_ns() : 0;

    LLVMOrcLLJITRef jit = nullptr;
    LLVMOrcJITDylibRef jd = nullptr;
    if (!lg_create_jit_with_rt(arena, &jit, &jd, err_out)) {
        return false;
    }

    for (size_t i = 0; i < n_objs; i++) {
        LLVMMemoryBufferRef mb = nullptr;
        char *buf_err = nullptr;
        if (objs[i].path != nullptr) {
            if (LLVMCreateMemoryBufferWithContentsOfFile(objs[i].path, &mb, &buf_err) != 0) {
                if (failed_obj_index != nullptr) *failed_obj_index = i;
                if (err_out != nullptr) {
                    *err_out = lg_fmt_error(arena, "failed to read object '%s': %s",
                                            objs[i].path,
                                            buf_err != nullptr ? buf_err : "unknown error");
                }
                if (buf_err != nullptr) LLVMDisposeMessage(buf_err);
                LLVMErrorRef disp_err = LLVMOrcDisposeLLJIT(jit);
                if (disp_err != nullptr) LLVMConsumeError(disp_err);
                return false;
            }
        } else {
            if (objs[i].bytes == nullptr || objs[i].size == 0) {
                if (failed_obj_index != nullptr) *failed_obj_index = i;
                if (err_out != nullptr) *err_out = "empty object buffer";
                LLVMErrorRef disp_err = LLVMOrcDisposeLLJIT(jit);
                if (disp_err != nullptr) LLVMConsumeError(disp_err);
                return false;
            }
            const char *name = objs[i].name != nullptr ? objs[i].name : "xo.obj";
            mb = LLVMCreateMemoryBufferWithMemoryRangeCopy((const char *)objs[i].bytes,
                                                           objs[i].size, name);
        }
        LLVMErrorRef err = LLVMOrcLLJITAddObjectFile(jit, jd, mb);
        if (err != nullptr) {
            if (failed_obj_index != nullptr) *failed_obj_index = i;
            if (err_out != nullptr) {
                *err_out = lg_take_llvm_error(arena, err, "failed to load object into ORC LLJIT");
            } else {
                LLVMConsumeError(err);
            }
            LLVMErrorRef disp_err = LLVMOrcDisposeLLJIT(jit);
            if (disp_err != nullptr) LLVMConsumeError(disp_err);
            return false;
        }
    }

    char main_sym[70];
    llvmgen_fn_symbol(main_hash, main_sym);
    return run_jit_loaded(arena, jit, main_sym, main_return_type, main_uses_wrapper, t_jit0, out,
                          opts, bench_out, err_out);
}

bool llvmgen_jit_run_ex(arena_t *arena, llvmgen_result_t *res, FILE *out,
                        const llvmgen_run_opts_t *opts, llvmgen_bench_t *bench_out,
                        const char **err_out) {
    if (res == nullptr || !res->ok || res->mod == nullptr || res->ctx == nullptr) {
        if (err_out != nullptr) *err_out = "no verified LLVM module to run";
        llvmgen_dispose(res);
        return false;
    }
    bool do_bench = opts != nullptr && opts->bench;
    xo_profile_t *prof = opts != nullptr ? opts->prof : nullptr;

    bool main_uses_wrapper = res->main_shape_id != UINT32_MAX ||
                             res->main_return_type == TYPE_STR || res->main_is_list;
    if (main_uses_wrapper) {
        if (!lg_emit_main_value_printer(arena, res, "xo.0", "xo.main_print", false, false)) {
            if (err_out != nullptr) *err_out = res->error;
            llvmgen_dispose(res);
            return false;
        }
        if (do_bench && !lg_emit_main_value_printer(arena, res, "xo.0", "xo.main_bench", false, false)) {
            if (err_out != nullptr) *err_out = res->error;
            llvmgen_dispose(res);
            return false;
        }
    }

    uint64_t t0 = prof != nullptr ? xo_now_ns() : 0;
    if (!llvmgen_optimize(arena, res)) {
        if (err_out != nullptr) *err_out = res->error;
        llvmgen_dispose(res);
        return false;
    }
    if (prof != nullptr) {
        prof->llvm_opt_ns = xo_now_ns() - t0;
    }

    uint64_t t_jit0 = prof != nullptr ? xo_now_ns() : 0;
    LLVMOrcLLJITRef jit = nullptr;
    LLVMOrcJITDylibRef jd = nullptr;
    if (!lg_create_jit_with_rt(arena, &jit, &jd, err_out)) {
        llvmgen_dispose(res);
        return false;
    }

    LLVMOrcThreadSafeContextRef ts_ctx = LLVMOrcCreateNewThreadSafeContextFromLLVMContext(res->ctx);
    res->ctx = nullptr;
    LLVMOrcThreadSafeModuleRef ts_mod = LLVMOrcCreateNewThreadSafeModule(res->mod, ts_ctx);
    res->mod = nullptr;
    LLVMOrcDisposeThreadSafeContext(ts_ctx);

    LLVMErrorRef err = LLVMOrcLLJITAddLLVMIRModule(jit, jd, ts_mod);
    if (err != nullptr) {
        if (err_out != nullptr) {
            *err_out = lg_take_llvm_error(arena, err, "failed to add module to ORC LLJIT");
        } else {
            LLVMConsumeError(err);
        }
        LLVMErrorRef disp_err = LLVMOrcDisposeLLJIT(jit);
        if (disp_err != nullptr) LLVMConsumeError(disp_err);
        return false;
    }
    return run_jit_loaded(arena, jit, "xo.0", res->main_return_type, main_uses_wrapper, t_jit0, out,
                          opts, bench_out, err_out);
}

