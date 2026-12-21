/*
 * main.c - Command-line driver for the `xo` executable.
 *
 *   xo run [-p|--profile] [--json] [--no-cache] <file>
 *   xo bench [-n <N>|--iters <N>] [--warmup <W>] [--json] [--no-cache] <file>
 *   xo llvm <file>             print verified LLVM IR for a program
 *   xo build [-o <out>] [-p|--profile] [--json] [--no-cache] <file>
 *   xo hash <file>             print per-function BLAKE3 content hashes
 *   xo cache <stats|clear>     inspect or clear the BLAKE3 compile cache
 *   xo ir <file>               lower, verify, and dump typed xo IR
 *   xo lex <file>              print the tokens of a source file
 *   xo parse <file>            print the syntax tree of a source file
 *   xo check <file>            resolve names and infer types, and print the instances
 *   xo version                 print the xo and LLVM versions
 */

#include <errno.h>
#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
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
#include "llvmgen/hotswap.h"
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
          "  run [-p|--profile] [--json] [--no-cache] [--watch] <file>                compile and run a program\n"
          "  bench [-n <N>|--iters <N>] [--warmup <W>] [--json] [--no-cache] <file> benchmark a program\n"
          "  llvm <file>                                                            print verified LLVM IR for a program\n"
          "  build [-o <out>] [-p|--profile] [--json] [--no-cache] <file>           compile a program to a native executable\n"
          "  hash <file>                                                            print per-function BLAKE3 content hashes\n"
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
 * Links `obj_paths[0..n_objs-1]` and `rt_obj` into `out_path` using `CC` (or `cc`).
 * Uses fork()/execvp() rather than system() so paths with spaces or shell
 * metacharacters are passed verbatim.
 */
static int link_executable(arena_t *arena, const char *const *obj_paths, size_t n_objs,
                           const char *rt_obj, const char *out_path) {
    const char *cc = getenv("CC");
    if (cc == nullptr || cc[0] == '\0') {
        cc = "cc";
    }
    size_t nargs = 3 + n_objs + 2; /* cc -o out objs... rt_obj NULL */
    char **args = arena_alloc(arena, nargs * sizeof(char *));
    if (args == nullptr) {
        fprintf(stderr, "xo build: out of memory\n");
        return 1;
    }
    size_t ai = 0;
    args[ai++] = (char *)cc;
    args[ai++] = "-o";
    args[ai++] = (char *)out_path;
    for (size_t i = 0; i < n_objs; i++) {
        args[ai++] = (char *)obj_paths[i];
    }
    args[ai++] = (char *)rt_obj;
    args[ai] = nullptr;

    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "xo build: failed to spawn linker '%s': %s\n", cc, strerror(errno));
        return 1;
    }
    if (pid == 0) {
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

static bool build_hash_salt(arena_t *arena, ir_hash_salt_t *out) {
    unsigned major = 0, minor = 0, patch = 0;
    LLVMGetVersion(&major, &minor, &patch);
    char llvm_ver[48];
    snprintf(llvm_ver, sizeof llvm_ver, "%u.%u.%u", major, minor, patch);
    const char *triple = nullptr, *cpu = nullptr, *features = nullptr;
    if (!llvmgen_host_info(arena, &triple, &cpu, &features)) {
        return false;
    }
    const char *llvm_copy = arena_strndup(arena, llvm_ver, strlen(llvm_ver));
    if (llvm_copy == nullptr) {
        return false;
    }
    uint16_t endian_probe = 1;
    uint8_t is_big = (*(const uint8_t *)&endian_probe == 0) ? 1u : 0u;
    *out = (ir_hash_salt_t){
        .xo_version = XO_VERSION,
        .llvm_version = llvm_copy,
        .target_triple = triple,
        .cpu = cpu,
        .features = features,
        .opt_pipeline = "default<O2>",
        .ptr_bits = (uint32_t)(sizeof(void *) * 8u),
        .endianness = is_big,
    };
    return true;
}

static bool compute_fn_hashes(arena_t *arena, const ir_module_t *ir,
                              uint8_t (**out_hashes)[XO_BLAKE3_OUT_LEN]) {
    ir_hash_salt_t salt = {0};
    if (!build_hash_salt(arena, &salt)) {
        return false;
    }
    size_t nfns = ir->fns.len;
    uint8_t (*hashes)[XO_BLAKE3_OUT_LEN] = arena_alloc(arena, nfns * XO_BLAKE3_OUT_LEN);
    if (hashes == nullptr) {
        return false;
    }
    if (!ir_hash_functions(arena, ir, &salt, hashes)) {
        return false;
    }
    *out_hashes = hashes;
    return true;
}

/*
 * Discovers all function indices reachable from `<main>` (fn 0) via `IR_CALL`.
 */
static bool collect_reachable_fns(arena_t *arena, const ir_module_t *ir,
                                  uint32_t **out_ids, size_t *out_n) {
    size_t nfns = ir->fns.len;
    bool *seen = arena_alloc_zeroed(arena, nfns * sizeof(bool));
    uint32_t *order = arena_alloc(arena, nfns * sizeof(uint32_t));
    if (seen == nullptr || order == nullptr) {
        return false;
    }
    size_t qlen = 0;
    seen[0] = true;
    order[qlen++] = 0;
    for (size_t qi = 0; qi < qlen; qi++) {
        const ir_fn_t *fn = &ir->fns.items[order[qi]];
        for (size_t i = 0; i < fn->insts.len; i++) {
            const ir_inst_t *in = &fn->insts.items[i];
            if (in->op == IR_CALL && in->call.target < nfns && !seen[in->call.target]) {
                seen[in->call.target] = true;
                order[qlen++] = in->call.target;
            }
        }
    }
    *out_ids = order;
    *out_n = qlen;
    return true;
}

typedef struct fn_obj_bundle_t {
    uint8_t (*all_hashes)[XO_BLAKE3_OUT_LEN];
    llvmgen_obj_t *objs;
    uint32_t *fn_indices;
    bool *was_hit;
    size_t n_objs;
} fn_obj_bundle_t;

/*
 * Hashes all functions in `ir`, deduplicates reachable functions by hash,
 * fetches valid `.o` entries from the cache when enabled, and compiles any
 * misses into PIC `.o` buffers (atomically storing them when cache is enabled).
 */
static int compile_reachable_objects(arena_t *arena, const char *command,
                                     const ir_module_t *ir, bool use_cache,
                                     fn_obj_bundle_t *out, xo_profile_t *prof) {
    memset(out, 0, sizeof *out);
    bool cache_enabled = use_cache && xo_cache_dir(arena) != nullptr;

    uint64_t t_h0 = prof != nullptr ? xo_now_ns() : 0;
    if (!compute_fn_hashes(arena, ir, &out->all_hashes)) {
        fprintf(stderr, "xo %s: failed to compute per-function hashes\n", command);
        return 1;
    }
    if (prof != nullptr) {
        xo_blake3_hex(out->all_hashes[0], prof->main_hash);
    }

    uint32_t *reach = nullptr;
    size_t n_reach = 0;
    if (!collect_reachable_fns(arena, ir, &reach, &n_reach)) {
        fprintf(stderr, "xo %s: out of memory\n", command);
        return 1;
    }

    /* Deduplicate reachable functions by their 32-byte BLAKE3 hash. */
    uint32_t *uniq = arena_alloc(arena, n_reach * sizeof(uint32_t));
    out->objs = arena_alloc_zeroed(arena, (n_reach + 1) * sizeof(llvmgen_obj_t));
    out->fn_indices = arena_alloc_zeroed(arena, (n_reach + 1) * sizeof(uint32_t));
    out->was_hit = arena_alloc_zeroed(arena, (n_reach + 1) * sizeof(bool));
    if (uniq == nullptr || out->objs == nullptr || out->fn_indices == nullptr ||
        out->was_hit == nullptr) {
        fprintf(stderr, "xo %s: out of memory\n", command);
        return 1;
    }
    size_t n_uniq = 0;
    for (size_t i = 0; i < n_reach; i++) {
        uint32_t fi = reach[i];
        bool dup = false;
        for (size_t j = 0; j < n_uniq; j++) {
            if (memcmp(out->all_hashes[fi], out->all_hashes[uniq[j]], XO_BLAKE3_OUT_LEN) == 0) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            uniq[n_uniq++] = fi;
        }
    }

    uint64_t hits = 0;
    uint64_t misses = 0;
    for (size_t i = 0; i < n_uniq; i++) {
        uint32_t fi = uniq[i];
        const uint8_t *hash = out->all_hashes[fi];
        out->fn_indices[i] = fi;
        if (cache_enabled) {
            const char *cpath = nullptr;
            const uint8_t *cbytes = nullptr;
            size_t csize = 0;
            if (xo_cache_get_fn(arena, hash, &cpath, &cbytes, &csize) &&
                llvmgen_validate_object(cbytes, csize)) {
                out->objs[i] = (llvmgen_obj_t){
                    .bytes = cbytes,
                    .size = csize,
                    .path = cpath,
                    .name = cpath,
                };
                out->was_hit[i] = true;
                hits++;
                continue;
            }
        }
        misses++;
    }
    if (prof != nullptr) {
        prof->hash_ns = xo_now_ns() - t_h0;
        prof->cache_used = cache_enabled;
        prof->cache_hits = hits;
        prof->cache_misses = misses;
        prof->cache_hit = cache_enabled && misses == 0;
    }

    for (size_t i = 0; i < n_uniq; i++) {
        if (out->was_hit[i]) {
            continue;
        }
        uint32_t fi = uniq[i];
        const uint8_t *obj_bytes = nullptr;
        size_t obj_size = 0;
        const char *err = nullptr;
        if (!llvmgen_emit_fn_object(arena, ir, fi, out->all_hashes,
                                    &obj_bytes, &obj_size, &err, prof)) {
            fprintf(stderr, "xo %s: %s\n", command, err != nullptr ? err : "LLVM codegen error");
            return 1;
        }
        char *label = arena_alloc(arena, 70);
        if (label != nullptr) {
            llvmgen_fn_symbol(out->all_hashes[fi], label);
        }
        out->objs[i] = (llvmgen_obj_t){
            .bytes = obj_bytes,
            .size = obj_size,
            .path = nullptr,
            .name = label,
        };
        if (cache_enabled) {
            (void)xo_cache_put_fn(arena, out->all_hashes[fi], obj_bytes, obj_size);
        }
    }
    out->n_objs = n_uniq;
    return 0;
}

/*
 * Prints one line per specialized function in `ir_fn_t` order:
 *   fn <id> <name> <64-hex>
 * using `<main>` for fn 0.
 */
static int cmd_hash(int argc, char **argv) {
    if (argc != 1) {
        fprintf(stderr, "xo hash: expected exactly one <file>\n\n");
        print_usage(stderr);
        return 2;
    }
    arena_t *arena = arena_create(64 * 1024);
    if (arena == nullptr) {
        fprintf(stderr, "xo hash: out of memory\n");
        return 1;
    }
    ir_module_t ir = {0};
    if (compile_to_ir(arena, "hash", argv[0], &ir, nullptr) != 0) {
        arena_destroy(arena);
        return 1;
    }
    uint8_t (*hashes)[XO_BLAKE3_OUT_LEN] = nullptr;
    if (!compute_fn_hashes(arena, &ir, &hashes)) {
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
    print_usage(stderr);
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
static bool run_jit_with_fallback(arena_t *arena, const ir_module_t *ir,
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

/* ---- `xo run --watch` live-reload watcher thread (Linux inotify + stat debounce) ---- */

static sigjmp_buf watch_stop_jmp;
static _Atomic(int) watch_stop_sig = 0;
static _Atomic(int) watch_main_done = 0;

static void watch_stop_unwind(void) {
    xo_rt_set_stop_hook(nullptr);
    siglongjmp(watch_stop_jmp, 1);
}

static void watch_sig_handler(int sig) {
    /* On a second signal, restore default disposition and re-raise immediately. */
    if (atomic_load_explicit(&watch_stop_sig, memory_order_acquire) != 0) {
        (void)signal(sig, SIG_DFL);
        (void)raise(sig);
        return;
    }
    atomic_store_explicit(&watch_stop_sig, sig, memory_order_release);
    xo_rt_request_stop();
}

typedef struct watched_file_t {
    char *path;
    dev_t dev;
    ino_t ino;
    off_t size;
    struct timespec mtim;
} watched_file_t;

typedef struct watch_ctx_t {
    xo_hotswap_t *hs;
} watch_ctx_t;

static char *dirname_dup(const char *path) {
    const char *slash = strrchr(path, '/');
    if (slash == nullptr) {
        char *dot = malloc(2);
        if (dot != nullptr) {
            dot[0] = '.';
            dot[1] = '\0';
        }
        return dot;
    }
    if (slash == path) {
        char *root = malloc(2);
        if (root != nullptr) {
            root[0] = '/';
            root[1] = '\0';
        }
        return root;
    }
    size_t len = (size_t)(slash - path);
    char *dir = malloc(len + 1);
    if (dir == nullptr) {
        return nullptr;
    }
    memcpy(dir, path, len);
    dir[len] = '\0';
    return dir;
}

static void free_watched_files(watched_file_t *files, size_t n) {
    for (size_t i = 0; i < n; i++) {
        free(files[i].path);
    }
    free(files);
}

static void sync_watches(const xo_hotswap_t *hs, int ifd,
                         watched_file_t **files_io, size_t *nfiles_io,
                         int **wds_io, size_t *nwds_io) {
    size_t count = 0;
    const char *const *paths = xo_hotswap_watch_paths(hs, &count);

    /* Remove previous watches before re-adding the current directory set. */
    if (ifd >= 0) {
        for (size_t i = 0; i < *nwds_io; i++) {
            (void)inotify_rm_watch(ifd, (*wds_io)[i]);
        }
    }
    free(*wds_io);
    *wds_io = nullptr;
    *nwds_io = 0;
    free_watched_files(*files_io, *nfiles_io);
    *files_io = nullptr;
    *nfiles_io = 0;

    if (count == 0) {
        return;
    }
    watched_file_t *files = calloc(count, sizeof *files);
    if (files == nullptr) {
        return;
    }
    for (size_t i = 0; i < count; i++) {
        size_t len = strlen(paths[i]);
        files[i].path = malloc(len + 1);
        if (files[i].path != nullptr) {
            memcpy(files[i].path, paths[i], len + 1);
        }
        struct stat sb;
        if (stat(paths[i], &sb) == 0) {
            files[i].dev = sb.st_dev;
            files[i].ino = sb.st_ino;
            files[i].size = sb.st_size;
            files[i].mtim = sb.st_mtim;
        }
    }
    *files_io = files;
    *nfiles_io = count;

    if (ifd < 0) {
        return;
    }
    int *wds = calloc(count, sizeof *wds);
    char **dirs = calloc(count, sizeof *dirs);
    size_t ndirs = 0;
    size_t nwds = 0;
    if (wds != nullptr && dirs != nullptr) {
        for (size_t i = 0; i < count; i++) {
            char *d = dirname_dup(paths[i]);
            if (d == nullptr) continue;
            bool dup = false;
            for (size_t j = 0; j < ndirs; j++) {
                if (strcmp(dirs[j], d) == 0) {
                    dup = true;
                    break;
                }
            }
            if (dup) {
                free(d);
                continue;
            }
            dirs[ndirs++] = d;
            int wd = inotify_add_watch(
                ifd, d,
                IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE | IN_ATTRIB | IN_MODIFY);
            if (wd >= 0) {
                wds[nwds++] = wd;
            }
        }
    }
    for (size_t j = 0; j < ndirs; j++) {
        free(dirs[j]);
    }
    free(dirs);
    *wds_io = wds;
    *nwds_io = nwds;
}

static bool files_changed(watched_file_t *files, size_t nfiles) {
    bool changed = false;
    for (size_t i = 0; i < nfiles; i++) {
        if (files[i].path == nullptr) continue;
        struct stat sb;
        if (stat(files[i].path, &sb) != 0) {
            continue;
        }
        if (sb.st_dev != files[i].dev || sb.st_ino != files[i].ino ||
            sb.st_size != files[i].size ||
            sb.st_mtim.tv_sec != files[i].mtim.tv_sec ||
            sb.st_mtim.tv_nsec != files[i].mtim.tv_nsec) {
            files[i].dev = sb.st_dev;
            files[i].ino = sb.st_ino;
            files[i].size = sb.st_size;
            files[i].mtim = sb.st_mtim;
            changed = true;
        }
    }
    return changed;
}

static void *watch_thread_main(void *arg) {
    watch_ctx_t *ctx = arg;
    xo_hotswap_t *hs = ctx->hs;
    int ifd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    watched_file_t *files = nullptr;
    size_t nfiles = 0;
    int *wds = nullptr;
    size_t nwds = 0;

    sync_watches(hs, ifd, &files, &nfiles, &wds, &nwds);

    alignas(struct inotify_event) char evbuf[4096];
    while (!xo_rt_stop_requested()) {
        bool triggered = false;
        if (ifd >= 0) {
            struct pollfd pfd = {.fd = ifd, .events = POLLIN};
            int pr = poll(&pfd, 1, 50);
            if (pr > 0 && (pfd.revents & POLLIN) != 0) {
                while (read(ifd, evbuf, sizeof evbuf) > 0) {
                }
                triggered = true;
            }
        } else {
            xo_sleep_ms(50);
        }
        if (xo_rt_stop_requested()) {
            break;
        }
        if (!triggered && !files_changed(files, nfiles)) {
            continue;
        }
        /* Debounce atomic editor saves (~50 ms) before reloading. */
        xo_sleep_ms(50);
        if (xo_rt_stop_requested()) {
            break;
        }
        /* Drain any burst events and reload only if a watched file actually changed. */
        if (ifd >= 0) {
            while (read(ifd, evbuf, sizeof evbuf) > 0) {
            }
        }
        if (triggered && !files_changed(files, nfiles)) {
            continue;
        }

        xo_hotswap_stats_t st = {0};
        if (xo_hotswap_reload(hs, (str_t){0}, &st)) {
            if (st.swapped > 0 || st.added > 0) {
                if (st.swapped > 0 && st.swapped_names != nullptr && st.swapped_names[0] != '\0') {
                    fprintf(stderr,
                            "[watch] gen %" PRIu32 ": swapped %" PRIu32 " (%s), "
                            "added %" PRIu32 ", unchanged %" PRIu32
                            ", cache %" PRIu32 " hit / %" PRIu32 " miss (%.1f ms)\n",
                            st.gen, st.swapped, st.swapped_names, st.added, st.unchanged,
                            st.cache_hits, st.cache_misses, st.elapsed_ms);
                } else {
                    fprintf(stderr,
                            "[watch] gen %" PRIu32 ": swapped %" PRIu32 ", "
                            "added %" PRIu32 ", unchanged %" PRIu32
                            ", cache %" PRIu32 " hit / %" PRIu32 " miss (%.1f ms)\n",
                            st.gen, st.swapped, st.added, st.unchanged,
                            st.cache_hits, st.cache_misses, st.elapsed_ms);
                }
                fflush(stderr);
                sync_watches(hs, ifd, &files, &nfiles, &wds, &nwds);
            }
        } else {
            fprintf(stderr, "[watch] reload failed (keeping gen %" PRIu32 "): %s\n",
                    st.gen, st.error != nullptr ? st.error : "unknown error");
            fflush(stderr);
        }
    }

    if (ifd >= 0) {
        for (size_t i = 0; i < nwds; i++) {
            (void)inotify_rm_watch(ifd, wds[i]);
        }
        close(ifd);
    }
    free(wds);
    free_watched_files(files, nfiles);

    /*
     * If shutdown came from SIGINT/SIGTERM and <main> never hits `xo_sleep_ms()`
     * (e.g. a tight compute loop), give the clean unwind path a 200 ms grace
     * window before terminating so signals are never ignored until SIGKILL.
     */
    int sig = atomic_load_explicit(&watch_stop_sig, memory_order_acquire);
    if (sig != 0) {
        for (int i = 0; i < 20; i++) {
            if (atomic_load_explicit(&watch_main_done, memory_order_acquire) != 0) {
                return nullptr;
            }
            struct timespec ts = {.tv_sec = 0, .tv_nsec = 10000000L};
            (void)nanosleep(&ts, nullptr);
        }
        if (atomic_load_explicit(&watch_main_done, memory_order_acquire) == 0) {
            _exit(128 + sig);
        }
    }
    return nullptr;
}

static int cmd_run_watch(const char *src_path, bool use_cache) {
    /* Flush every printed line promptly even when stdout is piped or redirected. */
    (void)setvbuf(stdout, nullptr, _IOLBF, 0);
    xo_rt_clear_stop();
    atomic_store_explicit(&watch_stop_sig, 0, memory_order_release);
    atomic_store_explicit(&watch_main_done, 0, memory_order_release);
    struct sigaction sa = {0};
    sa.sa_handler = watch_sig_handler;
    sigemptyset(&sa.sa_mask);
    struct sigaction old_int = {0}, old_term = {0};
    (void)sigaction(SIGINT, &sa, &old_int);
    (void)sigaction(SIGTERM, &sa, &old_term);

    xo_hotswap_stats_t st = {0};
    char err_buf[512] = {0};
    xo_hotswap_t *hs = xo_hotswap_create(src_path, (str_t){0}, use_cache,
                                         &st, err_buf, sizeof err_buf);
    if (hs == nullptr) {
        fprintf(stderr, "xo run --watch: %s\n", err_buf[0] != '\0' ? err_buf : "failed to start");
        (void)sigaction(SIGINT, &old_int, nullptr);
        (void)sigaction(SIGTERM, &old_term, nullptr);
        xo_fn_table_reset();
        return 1;
    }
    size_t nwatch = 0;
    (void)xo_hotswap_watch_paths(hs, &nwatch);
    fprintf(stderr, "[watch] gen 0: watching %zu file(s), %u function(s) (cache %u hit / %u miss, %.1f ms)\n",
            nwatch, st.added, st.cache_hits, st.cache_misses, st.elapsed_ms);
    fflush(stderr);

    watch_ctx_t wctx = {.hs = hs};
    pthread_t watcher;
    bool have_thread = pthread_create(&watcher, nullptr, watch_thread_main, &wctx) == 0;

    int exit_code = 0;
    char run_err[512] = {0};
    bool ok = true;
    if (sigsetjmp(watch_stop_jmp, 0) == 0) {
        xo_rt_set_stop_hook(watch_stop_unwind);
        ok = xo_hotswap_run_main(hs, &exit_code, run_err, sizeof run_err);
        xo_rt_set_stop_hook(nullptr);
    } else {
        /* Clean shutdown triggered by SIGINT/SIGTERM during `time.sleep_ms()`. */
        fflush(stdout);
        exit_code = 0;
    }
    atomic_store_explicit(&watch_main_done, 1, memory_order_release);
    xo_rt_request_stop();
    if (have_thread) {
        (void)pthread_join(watcher, nullptr);
    }

    (void)sigaction(SIGINT, &old_int, nullptr);
    (void)sigaction(SIGTERM, &old_term, nullptr);
    xo_hotswap_destroy(hs);
    xo_fn_table_reset();

    if (!ok) {
        fprintf(stderr, "xo run --watch: %s\n", run_err[0] != '\0' ? run_err : "runtime error");
        return 1;
    }
    return exit_code;
}

static int cmd_llvm(const char *command, bool run, int argc, char **argv) {
    const char *src_path = nullptr;
    bool profile = false;
    bool json = false;
    bool use_cache = true;
    bool watch = false;
    if (run) {
        for (int i = 0; i < argc; i++) {
            if (strcmp(argv[i], "-p") == 0 || strcmp(argv[i], "--profile") == 0) {
                profile = true;
            } else if (strcmp(argv[i], "--json") == 0) {
                json = true;
            } else if (strcmp(argv[i], "--no-cache") == 0) {
                use_cache = false;
            } else if (strcmp(argv[i], "--watch") == 0) {
                watch = true;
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
        if (watch && (profile || json)) {
            fprintf(stderr, "xo run: '--watch' cannot be combined with '-p' or '--json'\n\n");
            print_usage(stderr);
            return 2;
        }
        if (watch) {
            return cmd_run_watch(src_path, use_cache);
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
        fn_obj_bundle_t bundle = {0};
        if (compile_reachable_objects(arena, command, &ir, use_cache, &bundle,
                                      profile ? &prof : nullptr) != 0) {
            arena_destroy(arena);
            return 1;
        }
        if (!run_jit_with_fallback(arena, &ir, &bundle, false, use_cache, &opts, nullptr,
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
    fn_obj_bundle_t bundle = {0};
    if (compile_reachable_objects(arena, "bench", &ir, use_cache, &bundle, &prof) != 0) {
        arena_destroy(arena);
        return 1;
    }
    if (!run_jit_with_fallback(arena, &ir, &bundle, true, use_cache, &opts, &bench, &prof, &err)) {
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

    fn_obj_bundle_t bundle = {0};
    if (compile_reachable_objects(arena, "build", &ir, use_cache, &bundle,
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
        status = link_executable(arena, obj_paths, total_objs, rt_obj, out_path);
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
                    status = link_executable(arena, obj_paths, total_objs, rt_obj, out_path);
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
    if (strcmp(command, "hash") == 0) {
        return cmd_hash(rest_argc, rest_argv);
    }
    if (strcmp(command, "cache") == 0) {
        return cmd_cache(rest_argc, rest_argv);
    }
    if (strcmp(command, "llvm") == 0) {
        return cmd_llvm("llvm", false, rest_argc, rest_argv);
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
