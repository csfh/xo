/*
 * cli/internal.h - Shared helpers and subcommand entry points for the `xo` CLI.
 */

#ifndef XO_CLI_INTERNAL_H
#define XO_CLI_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "base/arena.h"
#include "base/blake3.h"
#include "base/str.h"
#include "ir/hash.h"
#include "ir/ir.h"
#include "llvmgen/llvmgen.h"
#include "modules/loader.h"
#include "syntax/lexer.h"
#include "types/check.h"

#ifndef XO_VERSION
#define XO_VERSION "0.1.0"
#endif

typedef struct fn_obj_bundle_t {
    uint8_t (*all_hashes)[XO_BLAKE3_OUT_LEN];
    llvmgen_obj_t *objs;
    uint32_t *fn_indices;
    bool *was_hit;
    size_t n_objs;
} fn_obj_bundle_t;

void xo_cli_print_usage(FILE *out);
bool xo_cli_parse_u64_arg(const char *s, bool allow_zero, uint64_t *out);
bool xo_cli_resolve_mem_limit(const char *command, const char *flag_spec, size_t *out_bytes);
const char *xo_cli_default_output_name(arena_t *arena, const char *src_path);
int xo_cli_link_executable(arena_t *arena, const char *const *obj_paths, size_t n_objs,
                           const char *rt_obj, const char *out_path);
void xo_cli_print_quoted(const char *text, size_t len);
void xo_cli_print_token(str_t src, const token_t *tok);
int xo_cli_read_source(arena_t *arena, const char *command, const char *path, str_t *out);
void xo_cli_print_loader_diags(const module_graph_t *mods, const char *fallback);
bool xo_cli_print_diags_mods(arena_t *arena, const char *path, const module_graph_t *mods,
                             const diag_array_t *diags, const check_note_array_t *notes);
bool xo_cli_print_diags(arena_t *arena, const char *path, const diag_array_t *diags,
                        const check_note_array_t *notes);
int xo_cli_compile_to_ir(arena_t *arena, const char *command, const char *path,
                         ir_module_t *out_ir, xo_profile_t *prof);
/* As xo_cli_compile_to_ir(), without region inference, and keeping the check. */
int xo_cli_compile_to_checked_ir(arena_t *arena, const char *command, const char *path,
                                 check_t **out_check, ir_module_t *out_ir);
int xo_cli_compile_to_llvm(arena_t *arena, const char *command, const char *path,
                           llvmgen_result_t *out_gen, xo_profile_t *prof);
bool xo_cli_build_hash_salt(arena_t *arena, ir_hash_salt_t *out);
bool xo_cli_compute_fn_hashes(arena_t *arena, const ir_module_t *ir,
                              uint8_t (**out_hashes)[XO_BLAKE3_OUT_LEN]);
bool xo_cli_collect_reachable_fns(arena_t *arena, const ir_module_t *ir,
                                  uint32_t **out_ids, size_t *out_n);
int xo_cli_compile_reachable_objects(arena_t *arena, const char *command,
                                     const ir_module_t *ir, bool use_cache,
                                     fn_obj_bundle_t *out, xo_profile_t *prof);
bool xo_cli_run_jit_with_fallback(arena_t *arena, const ir_module_t *ir,
                                  fn_obj_bundle_t *bundle, bool with_bench,
                                  bool use_cache, llvmgen_run_opts_t *opts,
                                  llvmgen_bench_t *bench_out, xo_profile_t *prof,
                                  const char **err_out);
int xo_cli_cmd_lex(int argc, char **argv);
int xo_cli_cmd_parse(int argc, char **argv);
int xo_cli_cmd_check(int argc, char **argv);
int xo_cli_cmd_ir(int argc, char **argv);
int xo_cli_cmd_hash(int argc, char **argv);
int xo_cli_cmd_verify(int argc, char **argv);
int xo_cli_cmd_cache(int argc, char **argv);
int xo_cli_cmd_run_watch(const char *src_path, bool use_cache);
int xo_cli_cmd_llvm(const char *command, bool run, int argc, char **argv);
int xo_cli_cmd_bench(int argc, char **argv);
int xo_cli_cmd_build(int argc, char **argv);

#endif
