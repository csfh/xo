/*
 * main.c - Command-line driver for the `xo` executable.
 *
 *   xo run [-p|--profile] [--json] <file>
 *   xo bench [-n <N>|--iters <N>] [--warmup <W>] [--json] <file>
 *   xo emit-ir <file>
 *   xo build [-o <out>] [-p|--profile] [--json] <file>
 *   xo ir <file>               lower, verify, and dump typed xo IR
 *   xo lex <file>              print the tokens of a source file
 *   xo parse <file>            print the syntax tree of a source file
 *   xo check <file>            resolve names and infer types, and print the instances
 *   xo version                 print the xo and LLVM versions
 */

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <llvm-c/Core.h>

#include "base/arena.h"
#include "base/blake3.h"
#include "base/str.h"
#include "base/time.h"
#include "cache/cache.h"
#include "ir/hash.h"
#include "ir/ir.h"
#include "ir/lower.h"
#include "ir/region.h"
#include "llvmgen/llvmgen.h"
#include "modules/loader.h"
#include "report.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "types/check.h"
#include "xo_rt.h"

#ifndef XO_VERSION
#define XO_VERSION "0.1.0"
#endif

/* Prints the command summary to `out`. */
static void print_usage(FILE *out) {
    fputs("usage: xo <command> [args]\n"
          "\n"
          "commands:\n"
          "  run [-p|--profile] [--json] [--no-cache] <file>                        compile and run a program\n"
          "  bench [-n <N>|--iters <N>] [--warmup <W>] [--json] [--no-cache] <file> benchmark a program\n"
          "  emit-ir <file>                                                         print verified LLVM IR for a program\n"
          "  build [-o <out>] [-p|--profile] [--json] [--no-cache] <file>           compile a program to a native executable\n"
          "  cache <stats|clear>                                                    inspect or clear the BLAKE3 compile cache\n"
          "  ir <file>                                                              print verified typed xo IR for a program\n"
          "  lex <file>                                                             print tokens for a source file\n"
          "  parse <file>                                                           print the syntax tree of a source file\n"
          "  check <file>                                                           infer types and print each function instance\n"
          "  version                                                                print the xo and LLVM versions\n"
          "  help                                                                   show this help message\n",
          out);
}

/* Parses a positive (or zero when `allow_zero`) decimal count argument. */
static bool parse_u64_arg(const char *s, bool allow_zero, uint64_t *out) {
    if (s == nullptr || s[0] == '\0' || s[0] == '-' || s[0] == '+') {
        return false;
    }
    char *end = nullptr;
    errno = 0;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno != 0 || end == nullptr || *end != '\0') {
        return false;
    }
    if (!allow_zero && v == 0) {
        return false;
    }
    if (v > 100000000ULL) {
        return false;
    }
    *out = (uint64_t)v;
    return true;
}


/*
 * Derives the default AOT output path in the current directory from the stem
 * of `src_path` (e.g. `examples/fib.xo` -> `fib`). Allocated from `arena`.
 */
static const char *default_output_name(arena_t *arena, const char *src_path) {
    const char *base = strrchr(src_path, '/');
    base = base != nullptr ? base + 1 : src_path;
    size_t len = strlen(base);
    if (len > 3 && strcmp(base + len - 3, ".xo") == 0) {
        len -= 3;
    }
    if (len == 0 || (len == 1 && base[0] == '.') ||
        (len == 2 && base[0] == '.' && base[1] == '.')) {
        return nullptr;
    }
    return arena_strndup(arena, base, len);
}

/*
 * Links `obj_path` and `rt_obj` into `out_path` using `CC` (or `cc`).
 * Uses fork()/execvp() rather than system() so paths with spaces or shell
 * metacharacters are passed verbatim.
 */
static int link_executable(const char *obj_path, const char *rt_obj, const char *out_path) {
    const char *cc = getenv("CC");
    if (cc == nullptr || cc[0] == '\0') {
        cc = "cc";
    }
    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "xo build: failed to spawn linker '%s': %s\n", cc, strerror(errno));
        return 1;
    }
    if (pid == 0) {
        char *args[] = {(char *)cc, "-o", (char *)out_path, (char *)obj_path, (char *)rt_obj,
                        nullptr};
        execvp(cc, args);
        fprintf(stderr, "xo build: failed to execute '%s': %s\n", cc, strerror(errno));
        _exit(127);
    }
    int wstatus = 0;
    while (waitpid(pid, &wstatus, 0) < 0) {
        if (errno != EINTR) {
            fprintf(stderr, "xo build: waitpid failed: %s\n", strerror(errno));
            return 1;
        }
    }
    if (!WIFEXITED(wstatus) || WEXITSTATUS(wstatus) != 0) {
        fprintf(stderr, "xo build: linking '%s' failed\n", out_path);
        return 1;
    }
    return 0;
}

/*
 * Prints `text` inside double quotes, escaping quotes, backslashes, and
 * bytes that are not printable ASCII.
 *
 * Quotes and backslashes are escaped so the token line has one unambiguous
 * spelling. Newlines, returns, and tabs are named (`\n`, `\r`, `\t`) so a
 * newline token does not break the one-token-per-line listing. Every other
 * non-printable byte is `\xHH`. `text` may be NULL only when `len` is 0.
 */
static void print_quoted(const char *text, size_t len) {
    fputc('"', stdout);
    if (text == NULL) {
        fputc('"', stdout);
        return;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)text[i];
        if (c == '\\' || c == '"') {
            fputc('\\', stdout);
            fputc(c, stdout);
        } else if (c == '\n') {
            fputs("\\n", stdout);
        } else if (c == '\r') {
            fputs("\\r", stdout);
        } else if (c == '\t') {
            fputs("\\t", stdout);
        } else if (c < 0x20 || c > 0x7e) {
            fprintf(stdout, "\\x%02x", c);
        } else {
            fputc(c, stdout);
        }
    }
    fputc('"', stdout);
}

/* Prints one token as `<kind> "<text>" <line>:<col>`. */
static void print_token(str_t src, const token_t *tok) {
    str_t text = token_text(src, tok);
    printf("%s ", token_kind_name(tok->kind));
    print_quoted(text.ptr, text.len);
    printf(" %" PRIu32 ":%" PRIu32 "\n", tok->line, (uint32_t)tok->col);
}

/*
 * Reads `path` into `arena` and writes a slice of the file bytes to `out`.
 *
 * Reads into a malloc()/realloc() scratch buffer until EOF (never using
 * fseek()/ftell(), so pipes work and directories fail in fread() with
 * "cannot read"), stopping immediately if the input exceeds LEX_SOURCE_MAX
 * bytes, then copies the bytes once into `arena` at their exact size.
 * The slice aliases arena memory and is valid until the arena is reset or
 * destroyed. `command` is the xo subcommand name used in error text.
 *
 * Returns 0 on success. On failure prints a message to stderr and returns 1.
 */
static int read_source(arena_t *arena, const char *command, const char *path, str_t *out) {
    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        fprintf(stderr, "xo %s: cannot open '%s': %s\n", command, path, strerror(errno));
        return 1;
    }

    size_t cap = 4096;
    size_t len = 0;
    char *buf = malloc(cap);
    if (buf == NULL) {
        fprintf(stderr, "xo %s: out of memory\n", command);
        fclose(file);
        return 1;
    }
    for (;;) {
        if (len == cap) {
            if (len > LEX_SOURCE_MAX) {
                fprintf(stderr, "xo %s: '%s' is too large\n", command, path);
                free(buf);
                fclose(file);
                return 1;
            }
            size_t next_cap = cap > LEX_SOURCE_MAX / 2 + 1 ? LEX_SOURCE_MAX + 1 : cap * 2;
            char *grown = realloc(buf, next_cap);
            if (grown == NULL) {
                fprintf(stderr, "xo %s: out of memory\n", command);
                free(buf);
                fclose(file);
                return 1;
            }
            buf = grown;
            cap = next_cap;
        }
        errno = 0;
        size_t nread = fread(buf + len, 1, cap - len, file);
        len += nread;
        if (ferror(file)) {
            if (errno != 0) {
                fprintf(stderr, "xo %s: cannot read '%s': %s\n", command, path, strerror(errno));
            } else {
                fprintf(stderr, "xo %s: cannot read '%s'\n", command, path);
            }
            free(buf);
            fclose(file);
            return 1;
        }
        if (len > LEX_SOURCE_MAX) {
            fprintf(stderr, "xo %s: '%s' is too large\n", command, path);
            free(buf);
            fclose(file);
            return 1;
        }
        if (feof(file)) {
            break;
        }
    }
    fclose(file);
    if (len == 0) {
        free(buf);
        *out = (str_t){ .ptr = "", .len = 0 };
        return 0;
    }
    char *copy = arena_alloc(arena, len);
    if (copy == NULL) {
        fprintf(stderr, "xo %s: out of memory\n", command);
        free(buf);
        return 1;
    }
    memcpy(copy, buf, len);
    free(buf);
    *out = (str_t){ .ptr = copy, .len = len };
    return 0;
}

/* Prints `diag` as `path:line:col: <kind>: message`, kind "error" or "note". */
static void print_diag(const char *path, const char *kind, const diag_t *diag) {
    fprintf(stderr, "%s:%" PRIu32 ":%" PRIu32 ": %s: %s\n", path, diag->line, diag->col, kind,
            diag->message);
}

/*
 * Prints diagnostic `index` of the list, then the notes under it:
 * `first[index]` up to `first[index + 1]` in `notes` (see print_diags()).
 * Without `notes` or `first`, the diagnostic alone.
 */
static void print_with_notes(const char *path, const diag_t *diag, size_t index,
                             const check_note_array_t *notes, const size_t *first) {
    print_diag(path, "error", diag);
    if (notes == nullptr || first == nullptr) {
        return;
    }
    for (size_t i = first[index]; i < first[index + 1]; i++) {
        print_diag(path, "note", &notes->items[i].note);
    }
}

/* One diagnostic and its index in the list, so a sort can keep ties stable. */
typedef struct indexed_diag_t {
    const diag_t *diag;
    size_t index;
} indexed_diag_t;

static int compare_by_position(const void *left, const void *right) {
    const indexed_diag_t *a = left;
    const indexed_diag_t *b = right;
    if (a->diag->offset != b->diag->offset) {
        return a->diag->offset < b->diag->offset ? -1 : 1;
    }
    return a->index < b->index ? -1 : (a->index > b->index ? 1 : 0);
}

/*
 * Prints every diagnostic as `path:line:col: error: message`, in source
 * order. The lexer's diagnostics are all in the list before the parser's,
 * so list order stops being source order once both passes report. A sort
 * by byte offset, with ties kept in list order, restores it. The offset,
 * not the column, decides, because columns saturate on very long lines.
 *
 * `notes` (NULL for none) are the check's notes, each naming the
 * diagnostic it follows by its index in the list. They are not sorted with
 * the diagnostics: each is printed as `path:line:col: note: message` right
 * under its own, in its own order, wherever the call it names is.
 *
 * Returns false when the sort buffers cannot be allocated from `arena`.
 * The diagnostics are then printed in list order, without the notes, and
 * the caller reports the allocation failure.
 */
static void print_loader_diags(const module_graph_t *mods, const char *fallback) {
    for (size_t i = 0; i < mods->diags.len; i++) {
        const char *p = (mods->diag_paths != nullptr && mods->diag_paths[i] != nullptr)
                            ? mods->diag_paths[i]
                            : fallback;
        print_diag(p, "error", &mods->diags.items[i]);
    }
}

static bool print_diags_mods(arena_t *arena, const char *path, const module_graph_t *mods,
                             const diag_array_t *diags, const check_note_array_t *notes) {
    indexed_diag_t *sorted = nullptr;
    if (diags->len > 0 && diags->len <= SIZE_MAX / sizeof *sorted) {
        sorted = arena_alloc(arena, diags->len * sizeof *sorted);
    }
    /* first[i] .. first[i + 1] are the notes under diagnostic i. */
    size_t *first = nullptr;
    bool with_notes = notes != nullptr && notes->len > 0;
    if (sorted != nullptr && with_notes && diags->len < SIZE_MAX / sizeof *first) {
        first = arena_alloc(arena, (diags->len + 1) * sizeof *first);
    }
    if (sorted == nullptr || (with_notes && first == nullptr)) {
        for (size_t i = 0; i < diags->len; i++) {
            const char *p = mods != nullptr ? module_path_for_diag(mods, &diags->items[i], path) : path;
            print_diag(p, "error", &diags->items[i]);
        }
        return diags->len == 0;
    }
    if (first != nullptr) {
        size_t note = 0;
        for (size_t i = 0; i <= diags->len; i++) {
            while (note < notes->len && notes->items[note].diag < i) {
                note++;
            }
            first[i] = note;
        }
    }
    for (size_t i = 0; i < diags->len; i++) {
        sorted[i] = (indexed_diag_t){.diag = &diags->items[i], .index = i};
    }
    qsort(sorted, diags->len, sizeof *sorted, compare_by_position);
    for (size_t i = 0; i < diags->len; i++) {
        const char *p = mods != nullptr ? module_path_for_diag(mods, sorted[i].diag, path) : path;
        if (mods == nullptr) {
            print_with_notes(p, sorted[i].diag, sorted[i].index, notes, first);
        } else {
            print_diag(p, "error", sorted[i].diag);
            if (first != nullptr) {
                for (size_t ni = first[sorted[i].index]; ni < first[sorted[i].index + 1]; ni++) {
                    const char *np = module_path_for_diag(mods, &notes->items[ni].note, path);
                    print_diag(np, "note", &notes->items[ni].note);
                }
            }
        }
    }
    return true;
}

static bool print_diags(arena_t *arena, const char *path, const diag_array_t *diags,
                        const check_note_array_t *notes) {
    return print_diags_mods(arena, path, nullptr, diags, notes);
}

/*
 * Lexes one source file and prints every token, including TOK_EOF.
 *
 * Diagnostics are written to stderr and tokens to stdout. The process exits 0
 * when the file lexes cleanly, 1 when it cannot be read, the lexer runs out
 * of memory, or any diagnostic was produced, and 2 when the arguments are
 * wrong. Tokens are still printed when there were lexical errors.
 */
static int cmd_lex(int argc, char **argv) {
    if (argc != 1) {
        fprintf(stderr, "xo lex: expected exactly one <file>\n\n");
        print_usage(stderr);
        return 2;
    }

    arena_t *arena = arena_create(64 * 1024);
    if (arena == NULL) {
        fprintf(stderr, "xo lex: out of memory\n");
        return 1;
    }

    str_t src = {0};
    if (read_source(arena, "lex", argv[0], &src) != 0) {
        arena_destroy(arena);
        return 1;
    }

    diag_array_t diags = {};
    token_array_t tokens = lex_file(arena, src, &diags);

    int status = 0;
    if (tokens.len == 0) {
        fprintf(stderr, "xo lex: out of memory\n");
        print_diags(arena, argv[0], &diags, nullptr);
        arena_destroy(arena);
        return 1;
    }
    if (!print_diags(arena, argv[0], &diags, nullptr)) {
        fprintf(stderr, "xo lex: out of memory\n");
        status = 1;
    }
    if (diags.len > 0) {
        status = 1;
    }
    for (size_t i = 0; i < tokens.len; i++) {
        print_token(src, &tokens.items[i]);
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
static int cmd_parse(int argc, char **argv) {
    if (argc != 1) {
        fprintf(stderr, "xo parse: expected exactly one <file>\n\n");
        print_usage(stderr);
        return 2;
    }

    arena_t *arena = arena_create(64 * 1024);
    if (arena == NULL) {
        fprintf(stderr, "xo parse: out of memory\n");
        return 1;
    }

    str_t src = {0};
    if (read_source(arena, "parse", argv[0], &src) != 0) {
        arena_destroy(arena);
        return 1;
    }

    diag_array_t diags = {};
    token_array_t tokens = lex_file(arena, src, &diags);
    int status = 0;
    if (tokens.len == 0) {
        fprintf(stderr, "xo parse: out of memory\n");
        print_diags(arena, argv[0], &diags, nullptr);
        arena_destroy(arena);
        return 1;
    }

    ast_t ast = parse_tokens(arena, src, &tokens, &diags);
    if (ast.oom) {
        fprintf(stderr, "xo parse: out of memory\n");
        print_diags(arena, argv[0], &diags, nullptr);
        arena_destroy(arena);
        return 1;
    }
    if (!print_diags(arena, argv[0], &diags, nullptr)) {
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
static int cmd_check(int argc, char **argv) {
    if (argc != 1) {
        fprintf(stderr, "xo check: expected exactly one <file>\n\n");
        print_usage(stderr);
        return 2;
    }

    arena_t *arena = arena_create(64 * 1024);
    if (arena == NULL) {
        fprintf(stderr, "xo check: out of memory\n");
        return 1;
    }

    str_t src = {0};
    if (read_source(arena, "check", argv[0], &src) != 0) {
        arena_destroy(arena);
        return 1;
    }

    module_graph_t mods = loader_load(arena, argv[0], src, "check");
    if (mods.oom) {
        fprintf(stderr, "xo check: out of memory\n");
        print_loader_diags(&mods, argv[0]);
        arena_destroy(arena);
        return 1;
    }

    int status = mods.diags.len > 0 || !mods.ok ? 1 : 0;
    if (mods.ast.nodes.len == 0) {
        print_loader_diags(&mods, argv[0]);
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
        print_loader_diags(&mods, argv[0]);
    }
    check_t check = check_modules(arena, &mods, &diags);
    if (check.oom) {
        fprintf(stderr, "xo check: out of memory\n");
        print_diags_mods(arena, argv[0], &mods, &diags, nullptr);
        arena_destroy(arena);
        return 1;
    }
    if (!print_diags_mods(arena, argv[0], &mods, &diags, &check.notes)) {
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
static int compile_to_ir(arena_t *arena, const char *command, const char *path,
                         ir_module_t *out_ir, xo_profile_t *prof) {
    uint64_t t0 = prof != nullptr ? xo_now_ns() : 0;
    str_t src = {0};
    if (read_source(arena, command, path, &src) != 0) {
        return 1;
    }
    if (prof != nullptr) {
        prof->read_ns = xo_now_ns() - t0;
        t0 = xo_now_ns();
    }

    module_graph_t mods = loader_load(arena, path, src, command);
    if (mods.oom) {
        fprintf(stderr, "xo %s: out of memory\n", command);
        print_loader_diags(&mods, path);
        return 1;
    }
    if (mods.diags.len > 0 || !mods.ok) {
        print_loader_diags(&mods, path);
        return 1;
    }
    if (prof != nullptr) {
        uint64_t now = xo_now_ns();
        prof->parse_ns = now - t0;
        t0 = now;
    }

    diag_array_t diags = {};
    check_t check = check_modules(arena, &mods, &diags);
    if (check.oom) {
        fprintf(stderr, "xo %s: out of memory\n", command);
        print_diags_mods(arena, path, &mods, &diags, nullptr);
        return 1;
    }
    if (!print_diags_mods(arena, path, &mods, &diags, &check.notes)) {
        fprintf(stderr, "xo %s: out of memory\n", command);
        return 1;
    }
    if (diags.len > 0 || check.has_errors) {
        return 1;
    }
    if (prof != nullptr) {
        prof->check_ns = xo_now_ns() - t0;
        t0 = xo_now_ns();
    }

    *out_ir = ir_lower(arena, &check);
    if (!out_ir->ok) {
        if (out_ir->oom) {
            fprintf(stderr, "xo %s: out of memory\n", command);
        } else {
            fprintf(stderr, "xo %s: %s\n", command,
                    out_ir->error != nullptr ? out_ir->error : "IR lowering error");
        }
        return 1;
    }
    if (prof != nullptr) {
        prof->ir_lower_ns = xo_now_ns() - t0;
        t0 = xo_now_ns();
    }

    if (!ir_infer_regions(out_ir)) {
        if (out_ir->oom) {
            fprintf(stderr, "xo %s: out of memory\n", command);
        } else {
            fprintf(stderr, "xo %s: %s\n", command,
                    out_ir->error != nullptr ? out_ir->error : "region inference error");
        }
        return 1;
    }
    if (prof != nullptr) {
        prof->ir_region_ns = xo_now_ns() - t0;
        t0 = xo_now_ns();
    }

    diag_array_t ir_diags = {};
    if (!ir_verify(out_ir, &ir_diags)) {
        for (size_t i = 0; i < ir_diags.len; i++) {
            fprintf(stderr, "%s: %s\n", path, ir_diags.items[i].message);
        }
        if (ir_diags.len == 0) {
            fprintf(stderr, "xo %s: IR verification failed\n", command);
        }
        return 1;
    }
    if (prof != nullptr) {
        prof->ir_verify_ns = xo_now_ns() - t0;
    }
    return 0;
}

/*
 * Shared compile pipeline through `ir_verify()` and `llvmgen_emit()`.
 *
 * Returns 0 on success with `*out_gen` populated. On read failure, OOM,
 * diagnostics, IR verification failure, or LLVM error prints to stderr and
 * returns 1.
 */
static int compile_to_llvm(arena_t *arena, const char *command, const char *path,
                           llvmgen_result_t *out_gen, xo_profile_t *prof) {
    ir_module_t ir = {0};
    if (compile_to_ir(arena, command, path, &ir, prof) != 0) {
        return 1;
    }

    uint64_t t0 = prof != nullptr ? xo_now_ns() : 0;
    *out_gen = llvmgen_emit(arena, &ir, path);
    if (!out_gen->ok) {
        if (out_gen->oom) {
            fprintf(stderr, "xo %s: out of memory\n", command);
        } else {
            fprintf(stderr, "xo %s: %s\n", command,
                    out_gen->error != nullptr ? out_gen->error : "LLVM error");
        }
        return 1;
    }
    if (prof != nullptr) {
        prof->llvm_emit_ns = xo_now_ns() - t0;
    }
    return 0;
}

/*
 * Lowers, verifies, and dumps typed xo IR for one source file.
 *
 * Exit codes: 0 clean, 1 on read/OOM/check/verify error, 2 on bad args.
 */
static int cmd_ir(int argc, char **argv) {
    if (argc != 1) {
        fprintf(stderr, "xo ir: expected exactly one <file>\n\n");
        print_usage(stderr);
        return 2;
    }

    arena_t *arena = arena_create(64 * 1024);
    if (arena == NULL) {
        fprintf(stderr, "xo ir: out of memory\n");
        return 1;
    }

    ir_module_t ir = {0};
    if (compile_to_ir(arena, "ir", argv[0], &ir, nullptr) != 0) {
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

/*
 * Looks up (or compiles and caches) a native PIC object file for `ir`.
 * `mode` is 'J' (JIT run), 'B' (JIT bench), or 'A' (AOT executable).
 */
static int compile_or_load_object(arena_t *arena, const char *command, const char *path,
                                  const ir_module_t *ir, char mode, bool use_cache,
                                  xo_cache_entry_t *out_entry, xo_profile_t *prof) {
    uint8_t key[XO_BLAKE3_OUT_LEN];
    if (use_cache) {
        uint64_t t_h0 = prof != nullptr ? xo_now_ns() : 0;
        unsigned major = 0, minor = 0, patch = 0;
        LLVMGetVersion(&major, &minor, &patch);
        char comp_id[64];
        snprintf(comp_id, sizeof comp_id, "xo %s LLVM %u.%u.%u", XO_VERSION, major, minor, patch);
        const char *triple = nullptr, *cpu = nullptr, *features = nullptr;
        bool hashed = llvmgen_host_info(arena, &triple, &cpu, &features) &&
                      ir_hash_module_key(arena, ir, mode, comp_id, triple, cpu, features,
                                         "default<O2>", key);
        if (hashed && xo_cache_get(arena, key, out_entry)) {
            if (prof != nullptr) {
                prof->hash_ns = xo_now_ns() - t_h0;
                prof->cache_used = true;
                prof->cache_hit = true;
            }
            return 0;
        }
        if (prof != nullptr) {
            prof->hash_ns = xo_now_ns() - t_h0;
            prof->cache_used = hashed;
            prof->cache_hit = false;
        }
        use_cache = hashed;
    }

    uint64_t t_emit0 = prof != nullptr ? xo_now_ns() : 0;
    llvmgen_result_t gen = llvmgen_emit(arena, ir, path);
    if (!gen.ok) {
        if (gen.oom) {
            fprintf(stderr, "xo %s: out of memory\n", command);
        } else {
            fprintf(stderr, "xo %s: %s\n", command, gen.error != nullptr ? gen.error : "LLVM error");
        }
        return 1;
    }
    if (prof != nullptr) {
        prof->llvm_emit_ns = xo_now_ns() - t_emit0;
    }

    bool for_jit = mode != 'A';
    bool with_bench = mode == 'B';
    const uint8_t *obj_bytes = nullptr;
    size_t obj_size = 0;
    bool uses_wrapper = false;
    bool ok = llvmgen_emit_object_bytes(arena, &gen, for_jit, with_bench, &obj_bytes, &obj_size,
                                        &uses_wrapper, prof);
    if (!ok) {
        if (gen.oom) {
            fprintf(stderr, "xo %s: out of memory\n", command);
        } else {
            fprintf(stderr, "xo %s: %s\n", command, gen.error != nullptr ? gen.error : "LLVM error");
        }
        llvmgen_dispose(&gen);
        return 1;
    }

    out_entry->main_return_type = gen.main_return_type;
    out_entry->main_uses_wrapper = uses_wrapper;
    out_entry->obj_bytes = obj_bytes;
    out_entry->obj_size = obj_size;
    llvmgen_dispose(&gen);

    if (use_cache) {
        (void)xo_cache_put(arena, key, out_entry);
    }
    return 0;
}

static int cmd_cache(int argc, char **argv) {
    if (argc != 1) {
        fprintf(stderr, "xo cache: expected 'stats' or 'clear'\n\n");
        print_usage(stderr);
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
    print_usage(stderr);
    return 2;
}

/*
 * Shared driver for `xo run [-p|--profile] [--json] [--no-cache] <file>` and
 * `xo emit-ir <file>`.
 *
 * Exit codes: 0 on success, 1 on read error, OOM, diagnostics, or LLVM error,
 * and 2 on wrong arguments.
 */
static int cmd_llvm(const char *command, bool run, int argc, char **argv) {
    const char *src_path = nullptr;
    bool profile = false;
    bool json = false;
    bool use_cache = true;
    if (run) {
        for (int i = 0; i < argc; i++) {
            if (strcmp(argv[i], "-p") == 0 || strcmp(argv[i], "--profile") == 0) {
                profile = true;
            } else if (strcmp(argv[i], "--json") == 0) {
                json = true;
            } else if (strcmp(argv[i], "--no-cache") == 0) {
                use_cache = false;
            } else if (argv[i][0] == '-' && argv[i][1] != '\0') {
                fprintf(stderr, "xo run: unknown option '%s'\n\n", argv[i]);
                print_usage(stderr);
                return 2;
            } else if (src_path == nullptr) {
                src_path = argv[i];
            } else {
                fprintf(stderr, "xo run: expected exactly one <file>\n\n");
                print_usage(stderr);
                return 2;
            }
        }
        if (src_path == nullptr) {
            fprintf(stderr, "xo run: expected exactly one <file>\n\n");
            print_usage(stderr);
            return 2;
        }
        if (json && !profile) {
            fprintf(stderr, "xo run: '--json' requires '-p' or '--profile'\n\n");
            print_usage(stderr);
            return 2;
        }
    } else {
        if (argc != 1) {
            fprintf(stderr, "xo %s: expected exactly one <file>\n\n", command);
            print_usage(stderr);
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
        if (compile_to_ir(arena, command, src_path, &ir, profile ? &prof : nullptr) != 0) {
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
        if (use_cache && xo_cache_dir(arena) != nullptr) {
            xo_cache_entry_t entry = {0};
            if (compile_or_load_object(arena, command, src_path, &ir, 'J', true, &entry,
                                       profile ? &prof : nullptr) != 0) {
                arena_destroy(arena);
                return 1;
            }
            if (!llvmgen_jit_run_object(arena, entry.obj_bytes, entry.obj_size,
                                        entry.main_return_type, entry.main_uses_wrapper,
                                        stdout, &opts, nullptr, &err)) {
                fprintf(stderr, "xo %s: %s\n", command, err != nullptr ? err : "LLVM JIT error");
                status = 1;
            } else {
                if (profile) {
                    print_profile_report(stderr, src_path, &prof, &rt_stats, false, json);
                }
                status = exit_code;
            }
        } else {
            uint64_t t_emit0 = profile ? xo_now_ns() : 0;
            llvmgen_result_t gen = llvmgen_emit(arena, &ir, src_path);
            if (!gen.ok) {
                fprintf(stderr, "xo %s: %s\n", command,
                        gen.oom ? "out of memory" : (gen.error != nullptr ? gen.error : "LLVM error"));
                arena_destroy(arena);
                return 1;
            }
            if (profile) prof.llvm_emit_ns = xo_now_ns() - t_emit0;
            if (!llvmgen_jit_run_ex(arena, &gen, stdout, &opts, nullptr, &err)) {
                fprintf(stderr, "xo %s: %s\n", command, err != nullptr ? err : "LLVM JIT error");
                status = 1;
            } else {
                if (profile) {
                    print_profile_report(stderr, src_path, &prof, &rt_stats, false, json);
                }
                status = exit_code;
            }
        }
    } else {
        llvmgen_result_t gen = {0};
        if (compile_to_llvm(arena, command, src_path, &gen, nullptr) != 0) {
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
static int cmd_bench(int argc, char **argv) {
    const char *src_path = nullptr;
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
        } else if (strcmp(arg, "-n") == 0 || strcmp(arg, "--iters") == 0) {
            if (i + 1 >= argc || !parse_u64_arg(argv[++i], false, &iters)) {
                fprintf(stderr, "xo bench: '%s' requires a positive integer count\n\n", arg);
                print_usage(stderr);
                return 2;
            }
        } else if (strncmp(arg, "--iters=", 8) == 0) {
            if (!parse_u64_arg(arg + 8, false, &iters)) {
                fprintf(stderr, "xo bench: invalid iteration count '%s'\n\n", arg + 8);
                print_usage(stderr);
                return 2;
            }
        } else if (arg[0] == '-' && arg[1] == 'n' && arg[2] != '\0') {
            if (!parse_u64_arg(arg + 2, false, &iters)) {
                fprintf(stderr, "xo bench: invalid iteration count '%s'\n\n", arg + 2);
                print_usage(stderr);
                return 2;
            }
        } else if (strcmp(arg, "--warmup") == 0) {
            if (i + 1 >= argc || !parse_u64_arg(argv[++i], true, &warmup)) {
                fprintf(stderr, "xo bench: '--warmup' requires a non-negative integer count\n\n");
                print_usage(stderr);
                return 2;
            }
        } else if (strncmp(arg, "--warmup=", 9) == 0) {
            if (!parse_u64_arg(arg + 9, true, &warmup)) {
                fprintf(stderr, "xo bench: invalid warmup count '%s'\n\n", arg + 9);
                print_usage(stderr);
                return 2;
            }
        } else if (arg[0] == '-' && arg[1] != '\0') {
            fprintf(stderr, "xo bench: unknown option '%s'\n\n", arg);
            print_usage(stderr);
            return 2;
        } else if (src_path == nullptr) {
            src_path = arg;
        } else {
            fprintf(stderr, "xo bench: expected exactly one <file>\n\n");
            print_usage(stderr);
            return 2;
        }
    }
    if (src_path == nullptr) {
        fprintf(stderr, "xo bench: expected exactly one <file>\n\n");
        print_usage(stderr);
        return 2;
    }

    arena_t *arena = arena_create(64 * 1024);
    if (arena == NULL) {
        fprintf(stderr, "xo bench: out of memory\n");
        return 1;
    }

    xo_profile_t prof = {0};
    ir_module_t ir = {0};
    if (compile_to_ir(arena, "bench", src_path, &ir, &prof) != 0) {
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
    if (use_cache && xo_cache_dir(arena) != nullptr) {
        xo_cache_entry_t entry = {0};
        if (compile_or_load_object(arena, "bench", src_path, &ir, 'B', true, &entry, &prof) != 0) {
            arena_destroy(arena);
            return 1;
        }
        if (!llvmgen_jit_run_object(arena, entry.obj_bytes, entry.obj_size,
                                    entry.main_return_type, entry.main_uses_wrapper,
                                    stdout, &opts, &bench, &err)) {
            fprintf(stderr, "xo bench: %s\n", err != nullptr ? err : "LLVM JIT error");
            status = 1;
        } else {
            print_bench_report(json ? stdout : stderr, src_path, &bench, &prof, json);
        }
    } else {
        uint64_t t_emit0 = xo_now_ns();
        llvmgen_result_t gen = llvmgen_emit(arena, &ir, src_path);
        if (!gen.ok) {
            fprintf(stderr, "xo bench: %s\n",
                    gen.oom ? "out of memory" : (gen.error != nullptr ? gen.error : "LLVM error"));
            arena_destroy(arena);
            return 1;
        }
        prof.llvm_emit_ns = xo_now_ns() - t_emit0;
        if (!llvmgen_jit_run_ex(arena, &gen, stdout, &opts, &bench, &err)) {
            fprintf(stderr, "xo bench: %s\n", err != nullptr ? err : "LLVM JIT error");
            status = 1;
        } else {
            print_bench_report(json ? stdout : stderr, src_path, &bench, &prof, json);
        }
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
static int cmd_build(int argc, char **argv) {
    const char *src_path = nullptr;
    const char *out_path = nullptr;
    bool profile = false;
    bool json = false;
    bool use_cache = true;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0) {
            if (out_path != nullptr) {
                fprintf(stderr, "xo build: duplicate '-o' option\n\n");
                print_usage(stderr);
                return 2;
            }
            if (i + 1 >= argc || argv[i + 1][0] == '\0') {
                fprintf(stderr, "xo build: '-o' requires an output path\n\n");
                print_usage(stderr);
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
            print_usage(stderr);
            return 2;
        } else if (src_path == nullptr) {
            src_path = argv[i];
        } else {
            fprintf(stderr, "xo build: expected exactly one <file>\n\n");
            print_usage(stderr);
            return 2;
        }
    }
    if (src_path == nullptr) {
        fprintf(stderr, "xo build: expected exactly one <file>\n\n");
        print_usage(stderr);
        return 2;
    }
    if (json && !profile) {
        fprintf(stderr, "xo build: '--json' requires '-p' or '--profile'\n\n");
        print_usage(stderr);
        return 2;
    }

    arena_t *arena = arena_create(64 * 1024);
    if (arena == NULL) {
        fprintf(stderr, "xo build: out of memory\n");
        return 1;
    }

    if (out_path == nullptr) {
        out_path = default_output_name(arena, src_path);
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
    if (compile_to_ir(arena, "build", src_path, &ir, profile ? &prof : nullptr) != 0) {
        arena_destroy(arena);
        return 1;
    }

    xo_cache_entry_t entry = {0};
    if (compile_or_load_object(arena, "build", src_path, &ir, 'A',
                               use_cache && xo_cache_dir(arena) != nullptr,
                               &entry, profile ? &prof : nullptr) != 0) {
        arena_destroy(arena);
        return 1;
    }

    const char *tmpdir = getenv("TMPDIR");
    if (tmpdir == nullptr || tmpdir[0] == '\0') {
        tmpdir = "/tmp";
    }
    size_t tmpl_len = strlen(tmpdir) + strlen("/xo_XXXXXX.o") + 1;
    char *tmp_obj = arena_alloc(arena, tmpl_len);
    if (tmp_obj == nullptr) {
        fprintf(stderr, "xo build: out of memory\n");
        arena_destroy(arena);
        return 1;
    }
    snprintf(tmp_obj, tmpl_len, "%s/xo_XXXXXX.o", tmpdir);
    int fd = mkstemps(tmp_obj, 2);
    if (fd < 0) {
        fprintf(stderr, "xo build: cannot create temporary object file: %s\n", strerror(errno));
        arena_destroy(arena);
        return 1;
    }
    FILE *fp = fdopen(fd, "wb");
    int status = 0;
    if (fp == nullptr ||
        fwrite(entry.obj_bytes, 1, entry.obj_size, fp) != entry.obj_size ||
        fclose(fp) != 0) {
        if (fp == nullptr) close(fd);
        fprintf(stderr, "xo build: failed to write temporary object file\n");
        status = 1;
    }

    if (status == 0) {
        uint64_t t_link0 = profile ? xo_now_ns() : 0;
        status = link_executable(tmp_obj, rt_obj, out_path);
        if (profile) {
            prof.link_ns = xo_now_ns() - t_link0;
        }
    }
    remove(tmp_obj);
    if (status == 0 && profile) {
        print_profile_report(stderr, src_path, &prof, nullptr, true, json);
    }
    arena_destroy(arena);
    return status;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        print_usage(stderr);
        return 2;
    }

    const char *command = argv[1];
    int rest_argc = argc - 2;
    char **rest_argv = argv + 2;

    if (strcmp(command, "run") == 0) {
        return cmd_llvm("run", true, rest_argc, rest_argv);
    }
    if (strcmp(command, "bench") == 0) {
        return cmd_bench(rest_argc, rest_argv);
    }
    if (strcmp(command, "cache") == 0) {
        return cmd_cache(rest_argc, rest_argv);
    }
    if (strcmp(command, "emit-ir") == 0) {
        return cmd_llvm("emit-ir", false, rest_argc, rest_argv);
    }
    if (strcmp(command, "build") == 0) {
        return cmd_build(rest_argc, rest_argv);
    }
    if (strcmp(command, "ir") == 0) {
        return cmd_ir(rest_argc, rest_argv);
    }
    if (strcmp(command, "lex") == 0) {
        return cmd_lex(rest_argc, rest_argv);
    }
    if (strcmp(command, "parse") == 0) {
        return cmd_parse(rest_argc, rest_argv);
    }
    if (strcmp(command, "check") == 0) {
        return cmd_check(rest_argc, rest_argv);
    }
    if (strcmp(command, "version") == 0) {
        unsigned major = 0;
        unsigned minor = 0;
        unsigned patch = 0;
        LLVMGetVersion(&major, &minor, &patch);
        printf("xo %s (LLVM %u.%u.%u)\n", XO_VERSION, major, minor, patch);
        return 0;
    }
    if (strcmp(command, "help") == 0 || strcmp(command, "-h") == 0 ||
        strcmp(command, "--help") == 0) {
        print_usage(stdout);
        return 0;
    }

    fprintf(stderr, "xo: unknown command '%s'\n\n", command);
    print_usage(stderr);
    return 2;
}
