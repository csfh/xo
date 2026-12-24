/*
 * llvmgen/jit/jit.c - ORC LLJIT setup, runtime symbol registration,
 * object validation, and execution entry points.
 */

#include "llvmgen/jit/internal.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include <llvm-c/Object.h>

#include "base/time.h"
#include "xo_rt.h"

static const char *const JIT_OPT_PIPELINE = "default<O2>";

bool llvmgen_optimize(arena_t *arena, llvmgen_result_t *res) {
    if (res == nullptr || !res->ok || res->mod == nullptr) {
        return false;
    }
    return lg_run_passes(arena, res, JIT_OPT_PIPELINE, nullptr);
}


/* Calls `<main>` without printing and infers its POSIX exit code (0..255). */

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
        {"xo_write_bytes_lit", (void (*)(void))(uintptr_t)&xo_write_bytes_lit},
        {"xo_write_locator_lit", (void (*)(void))(uintptr_t)&xo_write_locator_lit},
        {"xo_write_duration", (void (*)(void))(uintptr_t)&xo_write_duration},
        {"xo_write_i64", (void (*)(void))(uintptr_t)&xo_write_i64},
        {"xo_write_ui64", (void (*)(void))(uintptr_t)&xo_write_ui64},
        {"xo_write_f32", (void (*)(void))(uintptr_t)&xo_write_f32},
        {"xo_write_f64", (void (*)(void))(uintptr_t)&xo_write_f64},
        {"xo_write_bool", (void (*)(void))(uintptr_t)&xo_write_bool},
        {"xo_write_nl", (void (*)(void))(uintptr_t)&xo_write_nl},
        {"xo_print_lock", (void (*)(void))(uintptr_t)&xo_print_lock},
        {"xo_print_unlock", (void (*)(void))(uintptr_t)&xo_print_unlock},
        {"xo_print_i64", (void (*)(void))(uintptr_t)&xo_print_i64},
        {"xo_print_ui64", (void (*)(void))(uintptr_t)&xo_print_ui64},
        {"xo_print_f32", (void (*)(void))(uintptr_t)&xo_print_f32},
        {"xo_print_f64", (void (*)(void))(uintptr_t)&xo_print_f64},
        {"xo_print_bool", (void (*)(void))(uintptr_t)&xo_print_bool},
        {"xo_print_bytes", (void (*)(void))(uintptr_t)&xo_print_bytes},
        {"xo_print_bytes_lit", (void (*)(void))(uintptr_t)&xo_print_bytes_lit},
        {"xo_print_locator_lit", (void (*)(void))(uintptr_t)&xo_print_locator_lit},
        {"xo_print_duration", (void (*)(void))(uintptr_t)&xo_print_duration},
        {"xo_str_eq", (void (*)(void))(uintptr_t)&xo_str_eq},
        {"xo_str_cmp", (void (*)(void))(uintptr_t)&xo_str_cmp},
        {"xo_str_cat_region", (void (*)(void))(uintptr_t)&xo_str_cat_region},
        {"xo_str_cat_rc", (void (*)(void))(uintptr_t)&xo_str_cat_rc},
        {"xo_str_slice_check", (void (*)(void))(uintptr_t)&xo_str_slice_check},
        {"xo_str_case_region", (void (*)(void))(uintptr_t)&xo_str_case_region},
        {"xo_str_case_rc", (void (*)(void))(uintptr_t)&xo_str_case_rc},
        {"xo_str_repeat_region", (void (*)(void))(uintptr_t)&xo_str_repeat_region},
        {"xo_str_repeat_rc", (void (*)(void))(uintptr_t)&xo_str_repeat_rc},
        {"xo_str_join_region", (void (*)(void))(uintptr_t)&xo_str_join_region},
        {"xo_str_join_rc", (void (*)(void))(uintptr_t)&xo_str_join_rc},
        {"xo_str_parse_int", (void (*)(void))(uintptr_t)&xo_str_parse_int},
        {"xo_str_parse_float", (void (*)(void))(uintptr_t)&xo_str_parse_float},
        {"xo_region_init", (void (*)(void))(uintptr_t)&xo_region_init},
        {"xo_region_alloc", (void (*)(void))(uintptr_t)&xo_region_alloc},
        {"xo_region_destroy", (void (*)(void))(uintptr_t)&xo_region_destroy},
        {"xo_rc_alloc", (void (*)(void))(uintptr_t)&xo_rc_alloc},
        {"xo_rc_retain", (void (*)(void))(uintptr_t)&xo_rc_retain},
        {"xo_rc_release", (void (*)(void))(uintptr_t)&xo_rc_release},
        {"xo_rc_release_zero", (void (*)(void))(uintptr_t)&xo_rc_release_zero},
        {"xo_rc_bad_retain", (void (*)(void))(uintptr_t)&xo_rc_bad_retain},
        {"xo_rc_bad_overflow", (void (*)(void))(uintptr_t)&xo_rc_bad_overflow},
        {"xo_rc_bad_release", (void (*)(void))(uintptr_t)&xo_rc_bad_release},
        {"xo_list_new_region", (void (*)(void))(uintptr_t)&xo_list_new_region},
        {"xo_list_new_rc", (void (*)(void))(uintptr_t)&xo_list_new_rc},
        {"xo_list_reserve", (void (*)(void))(uintptr_t)&xo_list_reserve},
        {"xo_list_drop_plain", (void (*)(void))(uintptr_t)&xo_list_drop_plain},
        {"xo_list_free_data", (void (*)(void))(uintptr_t)&xo_list_free_data},
        {"xo_map_siphash24", (void (*)(void))(uintptr_t)&xo_map_siphash24},
        {"xo_map_new_region", (void (*)(void))(uintptr_t)&xo_map_new_region},
        {"xo_map_new_rc", (void (*)(void))(uintptr_t)&xo_map_new_rc},
        {"xo_map_rehash", (void (*)(void))(uintptr_t)&xo_map_rehash},
        {"xo_map_grow_entries", (void (*)(void))(uintptr_t)&xo_map_grow_entries},
        {"xo_map_free_buffers", (void (*)(void))(uintptr_t)&xo_map_free_buffers},
        {"xo_map_drop_plain", (void (*)(void))(uintptr_t)&xo_map_drop_plain},
        {"xo_map_len", (void (*)(void))(uintptr_t)&xo_map_len},
        {"xo_map_bucket_index", (void (*)(void))(uintptr_t)&xo_map_bucket_index},
        {"xo_map_seed", (void (*)(void))(uintptr_t)&xo_map_seed},
        {"xo_map_find", (void (*)(void))(uintptr_t)&xo_map_find},
        {"xo_map_insert_entry", (void (*)(void))(uintptr_t)&xo_map_insert_entry},
        {"xo_map_remove_entry", (void (*)(void))(uintptr_t)&xo_map_remove_entry},
        {"xo_map_keys", (void (*)(void))(uintptr_t)&xo_map_keys},
        {"xo_map_values", (void (*)(void))(uintptr_t)&xo_map_values},
        {"xo_map_entries", (void (*)(void))(uintptr_t)&xo_map_entries},
        {"xo_strbuf_init", (void (*)(void))(uintptr_t)&xo_strbuf_init},
        {"xo_strbuf_str", (void (*)(void))(uintptr_t)&xo_strbuf_str},
        {"xo_strbuf_bytes", (void (*)(void))(uintptr_t)&xo_strbuf_bytes},
        {"xo_strbuf_str_quoted", (void (*)(void))(uintptr_t)&xo_strbuf_str_quoted},
        {"xo_strbuf_bytes_lit", (void (*)(void))(uintptr_t)&xo_strbuf_bytes_lit},
        {"xo_strbuf_locator_lit", (void (*)(void))(uintptr_t)&xo_strbuf_locator_lit},
        {"xo_strbuf_duration", (void (*)(void))(uintptr_t)&xo_strbuf_duration},
        {"xo_strbuf_i64", (void (*)(void))(uintptr_t)&xo_strbuf_i64},
        {"xo_strbuf_ui64", (void (*)(void))(uintptr_t)&xo_strbuf_ui64},
        {"xo_strbuf_f32", (void (*)(void))(uintptr_t)&xo_strbuf_f32},
        {"xo_strbuf_f64", (void (*)(void))(uintptr_t)&xo_strbuf_f64},
        {"xo_strbuf_bool", (void (*)(void))(uintptr_t)&xo_strbuf_bool},
        {"xo_strbuf_finish_region", (void (*)(void))(uintptr_t)&xo_strbuf_finish_region},
        {"xo_strbuf_finish_rc", (void (*)(void))(uintptr_t)&xo_strbuf_finish_rc},
        {"xo_strbuf_eprint_destroy", (void (*)(void))(uintptr_t)&xo_strbuf_eprint_destroy},
        {"xo_strbuf_destroy", (void (*)(void))(uintptr_t)&xo_strbuf_destroy},
        {"xo_rt_stats_enabled", (void (*)(void))(uintptr_t)&xo_rt_stats_enabled},
        {"xo_sleep_ms", (void (*)(void))(uintptr_t)&xo_sleep_ms},
        {"xo_now_ms", (void (*)(void))(uintptr_t)&xo_now_ms},
        {"xo_rt_set_main_args", (void (*)(void))(uintptr_t)&xo_rt_set_main_args},
        {"xo_os_args", (void (*)(void))(uintptr_t)&xo_os_args},
        {"xo_os_env", (void (*)(void))(uintptr_t)&xo_os_env},
        {"xo_fs_read", (void (*)(void))(uintptr_t)&xo_fs_read},
        {"xo_fs_map", (void (*)(void))(uintptr_t)&xo_fs_map},
        {"xo_fs_list", (void (*)(void))(uintptr_t)&xo_fs_list},
        {"xo_fs_kind", (void (*)(void))(uintptr_t)&xo_fs_kind},
        {"xo_fs_real", (void (*)(void))(uintptr_t)&xo_fs_real},
        {"xo_regex_compile", (void (*)(void))(uintptr_t)&xo_regex_compile},
        {"xo_regex_names", (void (*)(void))(uintptr_t)&xo_regex_names},
        {"xo_regex_has", (void (*)(void))(uintptr_t)&xo_regex_has},
        {"xo_regex_matches", (void (*)(void))(uintptr_t)&xo_regex_matches},
        {"xo_regex_lines", (void (*)(void))(uintptr_t)&xo_regex_lines},
        {"xo_os_run", (void (*)(void))(uintptr_t)&xo_os_run},
        {"xo_os_limit_threads", (void (*)(void))(uintptr_t)&xo_os_limit_threads},
        {"xo_fs_stat", (void (*)(void))(uintptr_t)&xo_fs_stat},
        {"xo_str_cut", (void (*)(void))(uintptr_t)&xo_str_cut},
        {"xo_str_of_byte", (void (*)(void))(uintptr_t)&xo_str_of_byte},
        {"xo_str_decode", (void (*)(void))(uintptr_t)&xo_str_decode},
        {"xo_time_ns", (void (*)(void))(uintptr_t)&xo_time_ns},
        {"xo_io_read", (void (*)(void))(uintptr_t)&xo_io_read},
        {"xo_io_read_lines", (void (*)(void))(uintptr_t)&xo_io_read_lines},
        {"xo_io_hold", (void (*)(void))(uintptr_t)&xo_io_hold},
        {"xo_io_held", (void (*)(void))(uintptr_t)&xo_io_held},
        {"xo_io_write", (void (*)(void))(uintptr_t)&xo_io_write},
        {"xo_io_is_tty", (void (*)(void))(uintptr_t)&xo_io_is_tty},
        {"xo_str_find", (void (*)(void))(uintptr_t)&xo_str_find},
        {"xo_str_find_byte", (void (*)(void))(uintptr_t)&xo_str_find_byte},
        {"xo_str_find_last_byte", (void (*)(void))(uintptr_t)&xo_str_find_last_byte},
        {"xo_str_count_byte", (void (*)(void))(uintptr_t)&xo_str_count_byte},
        {"xo_rt_contract_fail", (void (*)(void))(uintptr_t)&xo_rt_contract_fail},
        {"xo_rt_aot_init", (void (*)(void))(uintptr_t)&xo_rt_aot_init},
        {"xo_set_err_exit", (void (*)(void))(uintptr_t)&xo_set_err_exit},
        {"xo_take_err_exit", (void (*)(void))(uintptr_t)&xo_take_err_exit},
        {"xo_task_spawn", (void (*)(void))(uintptr_t)&xo_task_spawn},
        {"xo_task_complete_ok", (void (*)(void))(uintptr_t)&xo_task_complete_ok},
        {"xo_task_complete_err", (void (*)(void))(uintptr_t)&xo_task_complete_err},
        {"xo_task_join", (void (*)(void))(uintptr_t)&xo_task_join},
        {"xo_task_frame_enter", (void (*)(void))(uintptr_t)&xo_task_frame_enter},
        {"xo_task_frame_exit", (void (*)(void))(uintptr_t)&xo_task_frame_exit},
        {"xo_task_frame_exit_discard", (void (*)(void))(uintptr_t)&xo_task_frame_exit_discard},
        {"xo_task_frame_exit_task", (void (*)(void))(uintptr_t)&xo_task_frame_exit_task},
        {"xo_task_shutdown", (void (*)(void))(uintptr_t)&xo_task_shutdown},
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
        } else {
            xo_rt_mem_reset();
        }
        uint64_t t_exec0 = prof != nullptr ? xo_now_ns() : 0;
        int exit_code = 0;
        if (main_uses_wrapper) {
            void (*fn)(void) = (void (*)(void))(uintptr_t)addr;
            fn();
            fflush(stdout);
            exit_code = main_return_type == TYPE_UNIT ? 0 : 1;
        } else {
            exit_code = lg_jit_run_exit_code(main_return_type, addr);
            fflush(target_out);
        }
        if (xo_take_err_exit()) {
            exit_code = 1;
        }
        /* Wait for all tasks (including detached ones) before disposing JIT code. */
        exit_code = xo_task_shutdown(exit_code);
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
        xo_rt_mem_reset();
        int saved_first = opts->mute_program_out ? lg_jit_mute_stdout_begin() : -1;
        if (main_uses_wrapper) {
            void (*fn)(void) = (void (*)(void))(uintptr_t)addr;
            fn();
            fflush(stdout);
        } else {
            (void)lg_jit_run_exit_code(main_return_type, addr);
            fflush(target_out);
        }
        lg_jit_mute_stdout_end(saved_first);

        int saved = lg_jit_mute_stdout_begin();

        xo_rt_stats_reset(true);
        lg_jit_call_entry_discard(main_return_type, main_uses_wrapper, bench_addr);
        xo_rt_stats_t rt_stats = xo_rt_stats_get();
        xo_rt_stats_reset(false);

        uint64_t probe0 = xo_now_ns();
        lg_jit_call_entry_discard(main_return_type, main_uses_wrapper, bench_addr);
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
            lg_jit_call_entry_discard(main_return_type, main_uses_wrapper, bench_addr);
        }

        uint64_t *durs = arena_alloc(arena, (size_t)samples * sizeof *durs);
        if (durs == nullptr) {
            lg_jit_mute_stdout_end(saved);
            if (err_out != nullptr) *err_out = "out of memory allocating benchmark samples";
            LLVMErrorRef disp_err = LLVMOrcDisposeLLJIT(jit);
            if (disp_err != nullptr) LLVMConsumeError(disp_err);
            return false;
        }

        uint64_t total_ns = 0;
        for (uint64_t s = 0; s < samples; s++) {
            uint64_t s0 = xo_now_ns();
            for (uint64_t b = 0; b < batch; b++) {
                lg_jit_call_entry_discard(main_return_type, main_uses_wrapper, bench_addr);
            }
            uint64_t dt = xo_now_ns() - s0;
            total_ns += dt;
            durs[s] = dt / batch;
        }

        lg_jit_mute_stdout_end(saved);
        (void)xo_task_shutdown(0);

        qsort(durs, (size_t)samples, sizeof *durs, lg_jit_cmp_u64);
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
                             type_is_str_like(res->main_return_type) || res->main_is_list ||
                             type_is_closure(res->types, res->main_return_type) ||
                             type_is_sum(res->types, res->main_return_type) ||
                             type_is_task(res->types, res->main_return_type);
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

