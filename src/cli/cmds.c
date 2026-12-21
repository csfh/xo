/*
 * cli/cmds.c - Inspection and cache subcommands: lex, parse, check, ir,
 * hash, and cache.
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

int xo_cli_cmd_lex(int argc, char **argv) {
    if (argc != 1) {
        fprintf(stderr, "xo lex: expected exactly one <file>\n\n");
        xo_cli_print_usage(stderr);
        return 2;
    }

    arena_t *arena = arena_create(64 * 1024);
    if (arena == NULL) {
        fprintf(stderr, "xo lex: out of memory\n");
        return 1;
    }

    str_t src = {0};
    if (xo_cli_read_source(arena, "lex", argv[0], &src) != 0) {
        arena_destroy(arena);
        return 1;
    }

    diag_array_t diags = {};
    token_array_t tokens = lex_file(arena, src, &diags);

    int status = 0;
    if (tokens.len == 0) {
        fprintf(stderr, "xo lex: out of memory\n");
        xo_cli_print_diags(arena, argv[0], &diags, nullptr);
        arena_destroy(arena);
        return 1;
    }
    if (!xo_cli_print_diags(arena, argv[0], &diags, nullptr)) {
        fprintf(stderr, "xo lex: out of memory\n");
        status = 1;
    }
    if (diags.len > 0) {
        status = 1;
    }
    for (size_t i = 0; i < tokens.len; i++) {
        xo_cli_print_token(src, &tokens.items[i]);
    }

    arena_destroy(arena);
    return status;
}

/*
 * Lexes and parses one source file and prints the syntax tree.
 *
 * Diagnostics from both passes go to stderr, in source order. The tree goes
 * to stdout even when there were errors. Exit codes match `xo lex`: 0 when
 * the file is clean, 1 on a read failure, out of memory, or any diagnostic,
 * and 2 when the arguments are wrong. A dump that ast_print() could not
 * finish is out of memory too, so a truncated tree never comes with exit 0.
 */
int xo_cli_cmd_parse(int argc, char **argv) {
    if (argc != 1) {
        fprintf(stderr, "xo parse: expected exactly one <file>\n\n");
        xo_cli_print_usage(stderr);
        return 2;
    }

    arena_t *arena = arena_create(64 * 1024);
    if (arena == NULL) {
        fprintf(stderr, "xo parse: out of memory\n");
        return 1;
    }

    str_t src = {0};
    if (xo_cli_read_source(arena, "parse", argv[0], &src) != 0) {
        arena_destroy(arena);
        return 1;
    }

    diag_array_t diags = {};
    token_array_t tokens = lex_file(arena, src, &diags);
    int status = 0;
    if (tokens.len == 0) {
        fprintf(stderr, "xo parse: out of memory\n");
        xo_cli_print_diags(arena, argv[0], &diags, nullptr);
        arena_destroy(arena);
        return 1;
    }

    ast_t ast = parse_tokens(arena, src, &tokens, &diags);
    if (ast.oom) {
        fprintf(stderr, "xo parse: out of memory\n");
        xo_cli_print_diags(arena, argv[0], &diags, nullptr);
        arena_destroy(arena);
        return 1;
    }
    if (!xo_cli_print_diags(arena, argv[0], &diags, nullptr)) {
        fprintf(stderr, "xo parse: out of memory\n");
        status = 1;
    }
    if (diags.len > 0) {
        status = 1;
    }
    if (!ast_print(&ast, stdout)) {
        fflush(stdout);
        fprintf(stderr, "xo parse: out of memory while printing the tree\n");
        status = 1;
    }

    arena_destroy(arena);
    return status;
}

/*
 * Lexes, parses, and checks one source file and prints the checked
 * instances (see the format at the top of types/check.c).
 *
 * Diagnostics from all three passes go to stderr, in source order. The
 * check runs even when lexing or parsing reported errors: error nodes get
 * TYPE_ERROR without another message. The dump goes to stdout even when
 * there were errors. Exit codes match `xo lex` and `xo parse`: 0 when the
 * file is clean, 1 on a read failure, out of memory, or any diagnostic, and
 * 2 when the arguments are wrong.
 */
int xo_cli_cmd_check(int argc, char **argv) {
    if (argc != 1) {
        fprintf(stderr, "xo check: expected exactly one <file>\n\n");
        xo_cli_print_usage(stderr);
        return 2;
    }

    arena_t *arena = arena_create(64 * 1024);
    if (arena == NULL) {
        fprintf(stderr, "xo check: out of memory\n");
        return 1;
    }

    str_t src = {0};
    if (xo_cli_read_source(arena, "check", argv[0], &src) != 0) {
        arena_destroy(arena);
        return 1;
    }

    module_graph_t mods = loader_load(arena, argv[0], src, "check");
    if (mods.oom) {
        fprintf(stderr, "xo check: out of memory\n");
        xo_cli_print_loader_diags(&mods, argv[0]);
        arena_destroy(arena);
        return 1;
    }

    int status = mods.diags.len > 0 || !mods.ok ? 1 : 0;
    if (mods.ast.nodes.len == 0) {
        xo_cli_print_loader_diags(&mods, argv[0]);
        arena_destroy(arena);
        return 1;
    }
    diag_array_t diags = {};
    if (mods.ntopo == 1) {
        /* Keep single-file parse/lex and check diagnostics sorted together. */
        for (size_t i = 0; i < mods.diags.len; i++) {
            if (!array_push(arena, &diags, mods.diags.items[i])) {
                fprintf(stderr, "xo check: out of memory\n");
                arena_destroy(arena);
                return 1;
            }
        }
    } else {
        xo_cli_print_loader_diags(&mods, argv[0]);
    }
    check_t check = check_modules(arena, &mods, &diags);
    if (check.oom) {
        fprintf(stderr, "xo check: out of memory\n");
        xo_cli_print_diags_mods(arena, argv[0], &mods, &diags, nullptr);
        arena_destroy(arena);
        return 1;
    }
    if (!xo_cli_print_diags_mods(arena, argv[0], &mods, &diags, &check.notes)) {
        fprintf(stderr, "xo check: out of memory\n");
        status = 1;
    }
    if (diags.len > 0) {
        status = 1;
    }
    if (!check_print(&check, stdout)) {
        fflush(stdout);
        fprintf(stderr, "xo check: failed to write output\n");
        status = 1;
    }

    arena_destroy(arena);
    return status;
}

/*
 * Shared compile pipeline through `check_file()`, `ir_lower()`, and
 * `ir_verify()`.
 *
 * Returns 0 on success with `*out_ir` populated. On read failure, OOM,
 * diagnostics, or IR verification failure prints to stderr and returns 1.
 */

int xo_cli_cmd_ir(int argc, char **argv) {
    if (argc != 1) {
        fprintf(stderr, "xo ir: expected exactly one <file>\n\n");
        xo_cli_print_usage(stderr);
        return 2;
    }

    arena_t *arena = arena_create(64 * 1024);
    if (arena == NULL) {
        fprintf(stderr, "xo ir: out of memory\n");
        return 1;
    }

    ir_module_t ir = {0};
    if (xo_cli_compile_to_ir(arena, "ir", argv[0], &ir, nullptr) != 0) {
        arena_destroy(arena);
        return 1;
    }

    int status = 0;
    if (!ir_print(&ir, stdout)) {
        fflush(stdout);
        fprintf(stderr, "xo ir: failed to write output\n");
        status = 1;
    }
    arena_destroy(arena);
    return status;
}


int xo_cli_cmd_hash(int argc, char **argv) {
    if (argc != 1) {
        fprintf(stderr, "xo hash: expected exactly one <file>\n\n");
        xo_cli_print_usage(stderr);
        return 2;
    }
    arena_t *arena = arena_create(64 * 1024);
    if (arena == nullptr) {
        fprintf(stderr, "xo hash: out of memory\n");
        return 1;
    }
    ir_module_t ir = {0};
    if (xo_cli_compile_to_ir(arena, "hash", argv[0], &ir, nullptr) != 0) {
        arena_destroy(arena);
        return 1;
    }
    uint8_t (*hashes)[XO_BLAKE3_OUT_LEN] = nullptr;
    if (!xo_cli_compute_fn_hashes(arena, &ir, &hashes)) {
        fprintf(stderr, "xo hash: failed to compute per-function hashes\n");
        arena_destroy(arena);
        return 1;
    }
    for (size_t i = 0; i < ir.fns.len; i++) {
        const ir_fn_t *fn = &ir.fns.items[i];
        char hex[65];
        xo_blake3_hex(hashes[i], hex);
        if (fn->id == 0) {
            printf("fn %" PRIu32 " <main> %s\n", fn->id, hex);
        } else if (fn->name.len > 0 && fn->name.ptr != nullptr) {
            printf("fn %" PRIu32 " %.*s %s\n", fn->id, (int)fn->name.len, fn->name.ptr, hex);
        } else {
            printf("fn %" PRIu32 " <fn> %s\n", fn->id, hex);
        }
    }
    arena_destroy(arena);
    return 0;
}

int xo_cli_cmd_cache(int argc, char **argv) {
    if (argc != 1) {
        fprintf(stderr, "xo cache: expected 'stats' or 'clear'\n\n");
        xo_cli_print_usage(stderr);
        return 2;
    }
    arena_t *arena = arena_create(16 * 1024);
    if (arena == nullptr) {
        fprintf(stderr, "xo cache: out of memory\n");
        return 1;
    }
    if (strcmp(argv[0], "stats") == 0) {
        xo_cache_stats_t st = xo_cache_stats(arena);
        if (!st.available) {
            printf("cache: disabled\n");
        } else {
            printf("cache: %s\n  entries  %" PRIu64 "\n  bytes    %" PRIu64 "\n",
                   st.dir, st.entries, st.bytes);
            if (st.legacy_entries > 0) {
                printf("  legacy   %" PRIu64 " (%" PRIu64 " bytes)\n",
                       st.legacy_entries, st.legacy_bytes);
            }
        }
        arena_destroy(arena);
        return 0;
    }
    if (strcmp(argv[0], "clear") == 0) {
        uint64_t removed = xo_cache_clear(arena);
        printf("removed %" PRIu64 " cached %s\n", removed, removed == 1 ? "entry" : "entries");
        arena_destroy(arena);
        return 0;
    }
    arena_destroy(arena);
    fprintf(stderr, "xo cache: unknown subcommand '%s'\n\n", argv[0]);
    xo_cli_print_usage(stderr);
    return 2;
}

/*
 * Shared driver for `xo run [-p|--profile] [--json] [--no-cache] <file>` and
 * `xo llvm <file>`.
 *
 * Exit codes: 0 on success, 1 on read error, OOM, diagnostics, or LLVM error,
 * and 2 on wrong arguments.
 */
/*
 * Runs compiled per-function objects (+ optional glue) through ORC LLJIT.
 * If loading a cached object fails, recompiles that function, rewrites its
 * cache entry atomically, updates cache hit/miss stats, and retries.
 */
