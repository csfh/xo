/*
 * main.c - Command-line driver for the `xo` executable.
 *
 *   xo run <file>              compile and run a program via ORC LLJIT
 *   xo emit-ir <file>          compile a program and print its verified LLVM IR
 *   xo build <file> [-o <out>] compile a program to a native executable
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
#include "base/str.h"
#include "ir/ir.h"
#include "ir/lower.h"
#include "ir/region.h"
#include "llvmgen/llvmgen.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "types/check.h"

#ifndef XO_VERSION
#define XO_VERSION "0.1.0"
#endif

/* Prints the command summary to `out`. */
static void print_usage(FILE *out) {
    fputs("usage: xo <command> [args]\n"
          "\n"
          "commands:\n"
          "  run <file>              compile and run a program\n"
          "  emit-ir <file>          print verified LLVM IR for a program\n"
          "  build <file> [-o <out>] compile a program to a native executable\n"
          "  ir <file>               print verified typed xo IR for a program\n"
          "  lex <file>              print tokens for a source file\n"
          "  parse <file>            print the syntax tree of a source file\n"
          "  check <file>            infer types and print each function instance\n"
          "  version                 print the xo and LLVM versions\n"
          "  help                    show this help message\n",
          out);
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
static bool print_diags(arena_t *arena, const char *path, const diag_array_t *diags,
                        const check_note_array_t *notes) {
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
            print_diag(path, "error", &diags->items[i]);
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
        print_with_notes(path, sorted[i].diag, sorted[i].index, notes, first);
    }
    return true;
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

    diag_array_t diags = {};
    token_array_t tokens = lex_file(arena, src, &diags);
    if (tokens.len == 0) {
        fprintf(stderr, "xo check: out of memory\n");
        print_diags(arena, argv[0], &diags, nullptr);
        arena_destroy(arena);
        return 1;
    }

    ast_t ast = parse_tokens(arena, src, &tokens, &diags);
    if (ast.oom) {
        fprintf(stderr, "xo check: out of memory\n");
        print_diags(arena, argv[0], &diags, nullptr);
        arena_destroy(arena);
        return 1;
    }

    int status = 0;
    check_t check = check_file(arena, &ast, &diags);
    if (check.oom) {
        fprintf(stderr, "xo check: out of memory\n");
        print_diags(arena, argv[0], &diags, nullptr);
        arena_destroy(arena);
        return 1;
    }
    if (!print_diags(arena, argv[0], &diags, &check.notes)) {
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
                         ir_module_t *out_ir) {
    str_t src = {0};
    if (read_source(arena, command, path, &src) != 0) {
        return 1;
    }

    diag_array_t diags = {};
    token_array_t tokens = lex_file(arena, src, &diags);
    if (tokens.len == 0) {
        fprintf(stderr, "xo %s: out of memory\n", command);
        print_diags(arena, path, &diags, nullptr);
        return 1;
    }

    ast_t ast = parse_tokens(arena, src, &tokens, &diags);
    if (ast.oom) {
        fprintf(stderr, "xo %s: out of memory\n", command);
        print_diags(arena, path, &diags, nullptr);
        return 1;
    }

    check_t check = check_file(arena, &ast, &diags);
    if (check.oom) {
        fprintf(stderr, "xo %s: out of memory\n", command);
        print_diags(arena, path, &diags, nullptr);
        return 1;
    }
    if (!print_diags(arena, path, &diags, &check.notes)) {
        fprintf(stderr, "xo %s: out of memory\n", command);
        return 1;
    }
    if (diags.len > 0 || check.has_errors) {
        return 1;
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

    if (!ir_infer_regions(out_ir)) {
        if (out_ir->oom) {
            fprintf(stderr, "xo %s: out of memory\n", command);
        } else {
            fprintf(stderr, "xo %s: %s\n", command,
                    out_ir->error != nullptr ? out_ir->error : "region inference error");
        }
        return 1;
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
                           llvmgen_result_t *out_gen) {
    ir_module_t ir = {0};
    if (compile_to_ir(arena, command, path, &ir) != 0) {
        return 1;
    }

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
    if (compile_to_ir(arena, "ir", argv[0], &ir) != 0) {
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
 * Shared driver for `xo run <file>` and `xo emit-ir <file>`.
 *
 * Exit codes: 0 on success, 1 on read error, OOM, diagnostics, or LLVM error,
 * and 2 on wrong arguments.
 */
static int cmd_llvm(const char *command, bool run, int argc, char **argv) {
    if (argc != 1) {
        fprintf(stderr, "xo %s: expected exactly one <file>\n\n", command);
        print_usage(stderr);
        return 2;
    }

    arena_t *arena = arena_create(64 * 1024);
    if (arena == NULL) {
        fprintf(stderr, "xo %s: out of memory\n", command);
        return 1;
    }

    llvmgen_result_t gen = {0};
    if (compile_to_llvm(arena, command, argv[0], &gen) != 0) {
        arena_destroy(arena);
        return 1;
    }

    int status = 0;
    if (run) {
        const char *err = nullptr;
        if (!llvmgen_jit_run(arena, &gen, stdout, &err)) {
            fprintf(stderr, "xo %s: %s\n", command, err != nullptr ? err : "LLVM JIT error");
            status = 1;
        }
    } else {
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
 * Compiles one source file to a native executable linked against `xo_rt.o`.
 *
 *   xo build <file> [-o <out>]
 *
 * Default output path is the stem of `<file>` in the current directory.
 * Exit codes: 0 clean, 1 on read/OOM/check/LLVM/link error, 2 on bad args.
 */
static int cmd_build(int argc, char **argv) {
    const char *src_path = nullptr;
    const char *out_path = nullptr;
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

    llvmgen_result_t gen = {0};
    if (compile_to_llvm(arena, "build", src_path, &gen) != 0) {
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
        llvmgen_dispose(&gen);
        arena_destroy(arena);
        return 1;
    }
    snprintf(tmp_obj, tmpl_len, "%s/xo_XXXXXX.o", tmpdir);
    int fd = mkstemps(tmp_obj, 2);
    if (fd < 0) {
        fprintf(stderr, "xo build: cannot create temporary object file: %s\n", strerror(errno));
        llvmgen_dispose(&gen);
        arena_destroy(arena);
        return 1;
    }
    close(fd);

    int status = 0;
    if (!llvmgen_emit_object(arena, &gen, tmp_obj)) {
        if (gen.oom) {
            fprintf(stderr, "xo build: out of memory\n");
        } else {
            fprintf(stderr, "xo build: %s\n", gen.error != nullptr ? gen.error : "LLVM error");
        }
        status = 1;
    }
    llvmgen_dispose(&gen);

    if (status == 0) {
        status = link_executable(tmp_obj, rt_obj, out_path);
    }
    remove(tmp_obj);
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
