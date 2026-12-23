/*
 * cli/run.c - `xo run`, `xo llvm`, and `xo bench` subcommands with cache
 * fallback recovery.
 */

#include "cli/internal.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <llvm-c/Core.h>

#include "base/time.h"
#include "cache/cache.h"
#include "ir/hash.h"
#include "ir/ir.h"
#include "ir/lower.h"
#include "ir/region.h"
#include "llvmgen/hotswap.h"
#include "llvmgen/llvmgen.h"
#include "modules/loader.h"
#include "report.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "types/check.h"
#include "xo_rt.h"

bool xo_cli_run_jit_with_fallback(arena_t *arena, const ir_module_t *ir,
                                  fn_obj_bundle_t *bundle, bool with_bench,
                                  bool use_cache, llvmgen_run_opts_t *opts,
                                  llvmgen_bench_t *bench_out, xo_profile_t *prof,
                                  const char **err_out) {
    const uint8_t *glue_bytes = nullptr;
    size_t glue_size = 0;
    bool uses_wrapper = false;
    if (!llvmgen_emit_glue_object(arena, ir, bundle->all_hashes[0], true, with_bench,
                                  &glue_bytes, &glue_size, &uses_wrapper, err_out, prof)) {
        return false;
    }
    size_t total_objs = bundle->n_objs;
    if (glue_bytes != nullptr && glue_size > 0) {
        bundle->objs[total_objs] = (llvmgen_obj_t){
            .bytes = glue_bytes,
            .size = glue_size,
            .path = nullptr,
            .name = "xo.glue",
        };
        bundle->was_hit[total_objs] = false;
        total_objs++;
    }

    size_t max_retries = bundle->n_objs + 1;
    bool cache_enabled = use_cache && xo_cache_dir(arena) != nullptr;
    for (size_t attempt = 0; attempt < max_retries; attempt++) {
        size_t failed_idx = SIZE_MAX;
        if (llvmgen_jit_run_objects(arena, bundle->objs, total_objs, bundle->all_hashes[0],
                                    ir->fns.items[0].return_type, uses_wrapper,
                                    stdout, opts, bench_out, &failed_idx, err_out)) {
            return true;
        }
        if (failed_idx == SIZE_MAX || failed_idx >= bundle->n_objs ||
            !bundle->was_hit[failed_idx]) {
            return false;
        }
        uint32_t fi = bundle->fn_indices[failed_idx];
        const uint8_t *fresh_bytes = nullptr;
        size_t fresh_size = 0;
        if (!llvmgen_emit_fn_object(arena, ir, fi, bundle->all_hashes,
                                    &fresh_bytes, &fresh_size, err_out, prof)) {
            return false;
        }
        bundle->objs[failed_idx] = (llvmgen_obj_t){
            .bytes = fresh_bytes,
            .size = fresh_size,
            .path = nullptr,
            .name = "xo.recompiled",
        };
        bundle->was_hit[failed_idx] = false;
        if (prof != nullptr && prof->cache_used && prof->cache_hits > 0) {
            prof->cache_hits--;
            prof->cache_misses++;
            prof->cache_hit = false;
        }
        if (cache_enabled) {
            (void)xo_cache_put_fn(arena, bundle->all_hashes[fi], fresh_bytes, fresh_size);
        }
    }
    return false;
}


int xo_cli_cmd_llvm(const char *command, bool run, int argc, char **argv) {
    const char *src_path = nullptr;
    const char *mem_limit_spec = nullptr;
    bool profile = false;
    bool json = false;
    bool use_cache = true;
    bool watch = false;
    if (run) {
        for (int i = 0; i < argc; i++) {
            if (strcmp(argv[i], "--") == 0) {
                xo_rt_set_args(argc - i - 1, argv + i + 1);
                break;
            }
            if (strcmp(argv[i], "-p") == 0 || strcmp(argv[i], "--profile") == 0) {
                profile = true;
            } else if (strcmp(argv[i], "--json") == 0) {
                json = true;
            } else if (strcmp(argv[i], "--no-cache") == 0) {
                use_cache = false;
            } else if (strcmp(argv[i], "--watch") == 0) {
                watch = true;
            } else if (strcmp(argv[i], "--mem-limit") == 0) {
                if (i + 1 >= argc) {
                    fprintf(stderr, "xo run: '--mem-limit' requires a memory limit value\n\n");
                    xo_cli_print_usage(stderr);
                    return 2;
                }
                mem_limit_spec = argv[++i];
            } else if (strncmp(argv[i], "--mem-limit=", 12) == 0) {
                mem_limit_spec = argv[i] + 12;
            } else if (argv[i][0] == '-' && argv[i][1] != '\0') {
                fprintf(stderr, "xo run: unknown option '%s'\n\n", argv[i]);
                xo_cli_print_usage(stderr);
                return 2;
            } else if (src_path == nullptr) {
                src_path = argv[i];
            } else {
                fprintf(stderr, "xo run: expected exactly one <file>\n\n");
                xo_cli_print_usage(stderr);
                return 2;
            }
        }
        if (src_path == nullptr) {
            fprintf(stderr, "xo run: expected exactly one <file>\n\n");
            xo_cli_print_usage(stderr);
            return 2;
        }
        if (json && !profile) {
            fprintf(stderr, "xo run: '--json' requires '-p' or '--profile'\n\n");
            xo_cli_print_usage(stderr);
            return 2;
        }
        if (watch && (profile || json)) {
            fprintf(stderr, "xo run: '--watch' cannot be combined with '-p' or '--json'\n\n");
            xo_cli_print_usage(stderr);
            return 2;
        }
        size_t mem_limit = 0;
        if (!xo_cli_resolve_mem_limit("run", mem_limit_spec, &mem_limit)) {
            return 2;
        }
        xo_rt_install_stack_guard();
        xo_rt_mem_reset();
        xo_rt_mem_set_limit(mem_limit);
        if (watch) {
            return xo_cli_cmd_run_watch(src_path, use_cache);
        }
    } else {
        if (argc != 1) {
            fprintf(stderr, "xo %s: expected exactly one <file>\n\n", command);
            xo_cli_print_usage(stderr);
            return 2;
        }
        src_path = argv[0];
    }

    arena_t *arena = arena_create(64 * 1024);
    if (arena == NULL) {
        fprintf(stderr, "xo %s: out of memory\n", command);
        return 1;
    }

    xo_profile_t prof = {0};
    int status = 0;
    if (run) {
        ir_module_t ir = {0};
        if (xo_cli_compile_to_ir(arena, command, src_path, &ir, profile ? &prof : nullptr) != 0) {
            arena_destroy(arena);
            return 1;
        }
        xo_rt_stats_t rt_stats = {0};
        int exit_code = 0;
        llvmgen_run_opts_t opts = {
            .profile = profile,
            .prof = profile ? &prof : nullptr,
            .rt_out = profile ? &rt_stats : nullptr,
            .exit_code_out = &exit_code,
        };
        const char *err = nullptr;
        fn_obj_bundle_t bundle = {0};
        if (xo_cli_compile_reachable_objects(arena, command, &ir, use_cache, &bundle,
                                      profile ? &prof : nullptr) != 0) {
            arena_destroy(arena);
            return 1;
        }
        if (!xo_cli_run_jit_with_fallback(arena, &ir, &bundle, false, use_cache, &opts, nullptr,
                                   profile ? &prof : nullptr, &err)) {
            fprintf(stderr, "xo %s: %s\n", command, err != nullptr ? err : "LLVM JIT error");
            status = 1;
        } else {
            if (profile) {
                print_profile_report(stderr, src_path, &prof, &rt_stats, false, json);
            }
            status = exit_code;
        }
    } else {
        llvmgen_result_t gen = {0};
        if (xo_cli_compile_to_llvm(arena, command, src_path, &gen, nullptr) != 0) {
            arena_destroy(arena);
            return 1;
        }
        if (!llvmgen_print_ir(&gen, stdout)) {
            fprintf(stderr, "xo %s: failed to write output\n", command);
            status = 1;
        }
        llvmgen_dispose(&gen);
    }

    arena_destroy(arena);
    return status;
}

/*
 * Benchmarks one source file via ORC LLJIT:
 *
 *   xo bench [-n <N>|--iters <N>] [--warmup <W>] [--json] [--no-cache] <file>
 *
 * Exit codes: 0 clean, 1 on read/OOM/check/LLVM error, 2 on bad args.
 */
int xo_cli_cmd_bench(int argc, char **argv) {
    const char *src_path = nullptr;
    const char *mem_limit_spec = nullptr;
    uint64_t iters = 0;
    uint64_t warmup = 0;
    bool json = false;
    bool use_cache = true;

    for (int i = 0; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "--json") == 0) {
            json = true;
        } else if (strcmp(arg, "--no-cache") == 0) {
            use_cache = false;
        } else if (strcmp(arg, "--mem-limit") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "xo bench: '--mem-limit' requires a memory limit value\n\n");
                xo_cli_print_usage(stderr);
                return 2;
            }
            mem_limit_spec = argv[++i];
        } else if (strncmp(arg, "--mem-limit=", 12) == 0) {
            mem_limit_spec = arg + 12;
        } else if (strcmp(arg, "-n") == 0 || strcmp(arg, "--iters") == 0) {
            if (i + 1 >= argc || !xo_cli_parse_u64_arg(argv[++i], false, &iters)) {
                fprintf(stderr, "xo bench: '%s' requires a positive integer count\n\n", arg);
                xo_cli_print_usage(stderr);
                return 2;
            }
        } else if (strncmp(arg, "--iters=", 8) == 0) {
            if (!xo_cli_parse_u64_arg(arg + 8, false, &iters)) {
                fprintf(stderr, "xo bench: invalid iteration count '%s'\n\n", arg + 8);
                xo_cli_print_usage(stderr);
                return 2;
            }
        } else if (arg[0] == '-' && arg[1] == 'n' && arg[2] != '\0') {
            if (!xo_cli_parse_u64_arg(arg + 2, false, &iters)) {
                fprintf(stderr, "xo bench: invalid iteration count '%s'\n\n", arg + 2);
                xo_cli_print_usage(stderr);
                return 2;
            }
        } else if (strcmp(arg, "--warmup") == 0) {
            if (i + 1 >= argc || !xo_cli_parse_u64_arg(argv[++i], true, &warmup)) {
                fprintf(stderr, "xo bench: '--warmup' requires a non-negative integer count\n\n");
                xo_cli_print_usage(stderr);
                return 2;
            }
        } else if (strncmp(arg, "--warmup=", 9) == 0) {
            if (!xo_cli_parse_u64_arg(arg + 9, true, &warmup)) {
                fprintf(stderr, "xo bench: invalid warmup count '%s'\n\n", arg + 9);
                xo_cli_print_usage(stderr);
                return 2;
            }
        } else if (arg[0] == '-' && arg[1] != '\0') {
            fprintf(stderr, "xo bench: unknown option '%s'\n\n", arg);
            xo_cli_print_usage(stderr);
            return 2;
        } else if (src_path == nullptr) {
            src_path = arg;
        } else {
            fprintf(stderr, "xo bench: expected exactly one <file>\n\n");
            xo_cli_print_usage(stderr);
            return 2;
        }
    }
    if (src_path == nullptr) {
        fprintf(stderr, "xo bench: expected exactly one <file>\n\n");
        xo_cli_print_usage(stderr);
        return 2;
    }

    size_t mem_limit = 0;
    if (!xo_cli_resolve_mem_limit("bench", mem_limit_spec, &mem_limit)) {
        return 2;
    }
    xo_rt_install_stack_guard();
    xo_rt_mem_reset();
    xo_rt_mem_set_limit(mem_limit);

    arena_t *arena = arena_create(64 * 1024);
    if (arena == NULL) {
        fprintf(stderr, "xo bench: out of memory\n");
        return 1;
    }

    xo_profile_t prof = {0};
    ir_module_t ir = {0};
    if (xo_cli_compile_to_ir(arena, "bench", src_path, &ir, &prof) != 0) {
        arena_destroy(arena);
        return 1;
    }

    llvmgen_run_opts_t opts = {
        .bench = true,
        .mute_program_out = json,
        .bench_iters = iters,
        .bench_warmup = warmup,
        .prof = &prof,
    };
    llvmgen_bench_t bench = {0};
    const char *err = nullptr;
    int status = 0;
    fn_obj_bundle_t bundle = {0};
    if (xo_cli_compile_reachable_objects(arena, "bench", &ir, use_cache, &bundle, &prof) != 0) {
        arena_destroy(arena);
        return 1;
    }
    if (!xo_cli_run_jit_with_fallback(arena, &ir, &bundle, true, use_cache, &opts, &bench, &prof, &err)) {
        fprintf(stderr, "xo bench: %s\n", err != nullptr ? err : "LLVM JIT error");
        status = 1;
    } else {
        print_bench_report(json ? stdout : stderr, src_path, &bench, &prof, json);
    }

    arena_destroy(arena);
    return status;
}

/*
 * Compiles one source file to a native executable linked against `xo_rt.o`.
 *
 *   xo build [-o <out>] [-p|--profile] [--json] [--no-cache] <file>
 *
 * Default output path is the stem of `<file>` in the current directory.
 * Exit codes: 0 clean, 1 on read/OOM/check/LLVM/link error, 2 on bad args.
 */
