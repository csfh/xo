/*
 * cli/build.c - `xo build` AOT compilation, caching, and PIE linking.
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

int xo_cli_cmd_build(int argc, char **argv) {
    const char *src_path = nullptr;
    const char *out_path = nullptr;
    bool profile = false;
    bool json = false;
    bool use_cache = true;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0) {
            if (out_path != nullptr) {
                fprintf(stderr, "xo build: duplicate '-o' option\n\n");
                xo_cli_print_usage(stderr);
                return 2;
            }
            if (i + 1 >= argc || argv[i + 1][0] == '\0') {
                fprintf(stderr, "xo build: '-o' requires an output path\n\n");
                xo_cli_print_usage(stderr);
                return 2;
            }
            out_path = argv[++i];
        } else if (strcmp(argv[i], "-p") == 0 || strcmp(argv[i], "--profile") == 0) {
            profile = true;
        } else if (strcmp(argv[i], "--json") == 0) {
            json = true;
        } else if (strcmp(argv[i], "--no-cache") == 0) {
            use_cache = false;
        } else if (argv[i][0] == '-' && argv[i][1] != '\0') {
            fprintf(stderr, "xo build: unknown option '%s'\n\n", argv[i]);
            xo_cli_print_usage(stderr);
            return 2;
        } else if (src_path == nullptr) {
            src_path = argv[i];
        } else {
            fprintf(stderr, "xo build: expected exactly one <file>\n\n");
            xo_cli_print_usage(stderr);
            return 2;
        }
    }
    if (src_path == nullptr) {
        fprintf(stderr, "xo build: expected exactly one <file>\n\n");
        xo_cli_print_usage(stderr);
        return 2;
    }
    if (json && !profile) {
        fprintf(stderr, "xo build: '--json' requires '-p' or '--profile'\n\n");
        xo_cli_print_usage(stderr);
        return 2;
    }

    arena_t *arena = arena_create(64 * 1024);
    if (arena == NULL) {
        fprintf(stderr, "xo build: out of memory\n");
        return 1;
    }

    if (out_path == nullptr) {
        out_path = xo_cli_default_output_name(arena, src_path);
        if (out_path == nullptr) {
            fprintf(stderr, "xo build: cannot derive output name from '%s'; pass -o <out>\n",
                    src_path);
            arena_destroy(arena);
            return 2;
        }
    }

    const char *rt_obj = getenv("XO_RUNTIME_OBJ");
    if (rt_obj == nullptr || rt_obj[0] == '\0') {
#ifdef XO_RUNTIME_OBJ
        rt_obj = XO_RUNTIME_OBJ;
#else
        rt_obj = "build/runtime/xo_rt.o";
#endif
    }

    xo_profile_t prof = {0};
    ir_module_t ir = {0};
    if (xo_cli_compile_to_ir(arena, "build", src_path, &ir, profile ? &prof : nullptr) != 0) {
        arena_destroy(arena);
        return 1;
    }

    fn_obj_bundle_t bundle = {0};
    if (xo_cli_compile_reachable_objects(arena, "build", &ir, use_cache, &bundle,
                                  profile ? &prof : nullptr) != 0) {
        arena_destroy(arena);
        return 1;
    }

    const uint8_t *glue_bytes = nullptr;
    size_t glue_size = 0;
    const char *glue_err = nullptr;
    if (!llvmgen_emit_glue_object(arena, &ir, bundle.all_hashes[0], false, false,
                                  &glue_bytes, &glue_size, nullptr, &glue_err,
                                  profile ? &prof : nullptr)) {
        fprintf(stderr, "xo build: %s\n", glue_err != nullptr ? glue_err : "LLVM glue error");
        arena_destroy(arena);
        return 1;
    }

    const char *tmpdir = getenv("TMPDIR");
    if (tmpdir == nullptr || tmpdir[0] == '\0') {
        tmpdir = "/tmp";
    }
    size_t dir_tmpl_len = strlen(tmpdir) + strlen("/xo_build_XXXXXX") + 1;
    char *work_dir = arena_alloc(arena, dir_tmpl_len);
    if (work_dir == nullptr) {
        fprintf(stderr, "xo build: out of memory\n");
        arena_destroy(arena);
        return 1;
    }
    snprintf(work_dir, dir_tmpl_len, "%s/xo_build_XXXXXX", tmpdir);
    if (mkdtemp(work_dir) == nullptr) {
        fprintf(stderr, "xo build: cannot create temporary build directory: %s\n", strerror(errno));
        arena_destroy(arena);
        return 1;
    }

    size_t total_objs = bundle.n_objs + 1;
    const char **obj_paths = arena_alloc_zeroed(arena, total_objs * sizeof(const char *));
    const char **temp_paths = arena_alloc_zeroed(arena, total_objs * sizeof(const char *));
    size_t n_temps = 0;
    int status = 0;
    if (obj_paths == nullptr || temp_paths == nullptr) {
        fprintf(stderr, "xo build: out of memory\n");
        status = 1;
    }

    for (size_t i = 0; i < total_objs && status == 0; i++) {
        bool is_glue = i == bundle.n_objs;
        if (!is_glue && bundle.objs[i].path != nullptr) {
            obj_paths[i] = bundle.objs[i].path;
            continue;
        }
        const uint8_t *bytes = is_glue ? glue_bytes : bundle.objs[i].bytes;
        size_t size = is_glue ? glue_size : bundle.objs[i].size;
        size_t pn = strlen(work_dir) + 32;
        char *tpath = arena_alloc(arena, pn);
        if (tpath == nullptr) {
            fprintf(stderr, "xo build: out of memory\n");
            status = 1;
            break;
        }
        if (is_glue) {
            snprintf(tpath, pn, "%s/glue.o", work_dir);
        } else {
            snprintf(tpath, pn, "%s/fn_%zu.o", work_dir, i);
        }
        FILE *fp = fopen(tpath, "wb");
        if (fp == nullptr || fwrite(bytes, 1, size, fp) != size || fclose(fp) != 0) {
            fprintf(stderr, "xo build: failed to write temporary object file\n");
            status = 1;
            break;
        }
        obj_paths[i] = tpath;
        temp_paths[n_temps++] = tpath;
    }

    if (status == 0) {
        uint64_t t_link0 = profile ? xo_now_ns() : 0;
        status = xo_cli_link_executable(arena, obj_paths, total_objs, rt_obj, out_path);
        /*
         * Belt-and-suspenders recovery: if `cc` rejects a cached `.o` that
         * still parsed as a valid binary, recompile all cache-hit objects,
         * rewrite them atomically, and retry linking once.
         */
        if (status != 0) {
            bool any_hit = false;
            for (size_t i = 0; i < bundle.n_objs; i++) {
                if (bundle.was_hit[i]) {
                    any_hit = true;
                    break;
                }
            }
            if (any_hit) {
                bool cache_enabled = use_cache && xo_cache_dir(arena) != nullptr;
                bool rebuilt = true;
                for (size_t i = 0; i < bundle.n_objs; i++) {
                    if (!bundle.was_hit[i]) {
                        continue;
                    }
                    uint32_t fi = bundle.fn_indices[i];
                    const uint8_t *fresh_bytes = nullptr;
                    size_t fresh_size = 0;
                    const char *err = nullptr;
                    if (!llvmgen_emit_fn_object(arena, &ir, fi, bundle.all_hashes,
                                                &fresh_bytes, &fresh_size, &err,
                                                profile ? &prof : nullptr)) {
                        fprintf(stderr, "xo build: %s\n",
                                err != nullptr ? err : "LLVM codegen error");
                        rebuilt = false;
                        break;
                    }
                    size_t pn = strlen(work_dir) + 32;
                    char *tpath = arena_alloc(arena, pn);
                    if (tpath == nullptr) {
                        fprintf(stderr, "xo build: out of memory\n");
                        rebuilt = false;
                        break;
                    }
                    snprintf(tpath, pn, "%s/fn_%zu.o", work_dir, i);
                    FILE *fp = fopen(tpath, "wb");
                    if (fp == nullptr || fwrite(fresh_bytes, 1, fresh_size, fp) != fresh_size ||
                        fclose(fp) != 0) {
                        fprintf(stderr, "xo build: failed to write temporary object file\n");
                        rebuilt = false;
                        break;
                    }
                    obj_paths[i] = tpath;
                    temp_paths[n_temps++] = tpath;
                    bundle.was_hit[i] = false;
                    if (profile && prof.cache_used && prof.cache_hits > 0) {
                        prof.cache_hits--;
                        prof.cache_misses++;
                        prof.cache_hit = false;
                    }
                    if (cache_enabled) {
                        (void)xo_cache_put_fn(arena, bundle.all_hashes[fi], fresh_bytes, fresh_size);
                    }
                }
                if (rebuilt) {
                    status = xo_cli_link_executable(arena, obj_paths, total_objs, rt_obj, out_path);
                }
            }
        }
        if (profile) {
            prof.link_ns = xo_now_ns() - t_link0;
        }
    }
    for (size_t i = 0; i < n_temps; i++) {
        (void)remove(temp_paths[i]);
    }
    (void)rmdir(work_dir);
    if (status == 0 && profile) {
        print_profile_report(stderr, src_path, &prof, nullptr, true, json);
    }
    arena_destroy(arena);
    return status;
}

