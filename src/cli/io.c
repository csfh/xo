/*
 * cli/io.c - Argument parsing, source reading, token/diagnostic formatting,
 * and AOT executable linking for the `xo` CLI.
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
#include "axon_rt.h"

/* Prints the command summary to `out`. */
void axon_cli_print_usage(FILE *out) {
    fputs("usage: xo <command> [args]\n"
          "\n"
          "commands:\n"
          "  run [-p|--profile] [--json] [--no-cache] [--watch] [--mem-limit <limit>] <file> [-- <args>]\n"
          "                                                                         compile and run a program\n"
          "  bench [-n <N>|--iters <N>] [--warmup <W>] [--json] [--no-cache] [--mem-limit <limit>] <file>\n"
          "                                                                         benchmark a program\n"
          "  llvm <file>                                                            print verified LLVM IR for a program\n"
          "  build [-o <out>] [-p|--profile] [--json] [--no-cache] <file>           compile a program to a native executable\n"
          "  hash <file>                                                            print per-function BLAKE3 content hashes\n"
          "  cache <stats|clear>                                                    inspect or clear the BLAKE3 compile cache\n"
          "  verify [--emit-smt] [--no-cache] [--timeout <ms>] <file>\n"
          "                                                                         prove contracts and runtime safety\n"
          "  ir <file>                                                              print verified typed Axon IR for a program\n"
          "  lex <file>                                                             print tokens for a source file\n"
          "  parse <file>                                                           print the syntax tree of a source file\n"
          "  check <file>                                                           infer types and print each function instance\n"
          "  fmt [--check] [<file or folder>...]                                    format source files, or list those that are not\n"
          "  lsp                                                                    tell an editor about errors, types and places\n"
          "  syntax [-o <file>]                                                     emit a TextMate grammar (.tmLanguage.json)\n"
          "  version                                                                print the Axon and LLVM versions\n"
          "  help                                                                   show this help message\n",
          out);
}

bool axon_cli_parse_u64_arg(const char *s, bool allow_zero, uint64_t *out) {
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

bool axon_cli_resolve_mem_limit(const char *command, const char *flag_spec, size_t *out_bytes) {
    char err[128] = {0};
    if (flag_spec != nullptr) {
        if (!axon_rt_parse_mem_limit(flag_spec, axon_rt_detect_avail_mem(), out_bytes, err,
                                     sizeof err)) {
            fprintf(stderr, "xo %s: invalid '--mem-limit' value '%s': %s\n\n", command, flag_spec,
                    err);
            axon_cli_print_usage(stderr);
            return false;
        }
        return true;
    }
    const char *env = getenv("AXON_MEM_LIMIT");
    if (env != nullptr && env[0] != '\0') {
        if (!axon_rt_parse_mem_limit(env, axon_rt_detect_avail_mem(), out_bytes, err, sizeof err)) {
            fprintf(stderr, "xo %s: invalid AXON_MEM_LIMIT '%s': %s\n", command, env, err);
            return false;
        }
        return true;
    }
    *out_bytes = axon_rt_default_run_mem_limit();
    return true;
}


/*
 * Derives the default AOT output path in the current directory from the stem
 * of `src_path` (e.g. `examples/fib.xo` -> `fib`). Allocated from `arena`.
 */
const char *axon_cli_default_output_name(arena_t *arena, const char *src_path) {
    const char *base = strrchr(src_path, '/');
    base = base != nullptr ? base + 1 : src_path;
    size_t len = loader_stem_len(base);
    if (len == 0) {
        len = strlen(base);
    }
    if (len == 0 || (len == 1 && base[0] == '.') ||
        (len == 2 && base[0] == '.' && base[1] == '.')) {
        return nullptr;
    }
    return arena_strndup(arena, base, len);
}

/*
 * Links `obj_paths[0..n_objs-1]` and `rt_obj` into `out_path` using `CC` (or the compiler that built xo).
 * Uses fork()/execvp() rather than system() so paths with spaces or shell
 * metacharacters are passed verbatim.
 */
int axon_cli_link_executable(arena_t *arena, const char *const *obj_paths, size_t n_objs,
                             const char *rt_obj, const llvmgen_libs_t *libs,
                             const char *out_path) {
    const char *cc = getenv("CC");
    if (cc == nullptr || cc[0] == '\0') {
#ifdef AXON_CC
        cc = AXON_CC;
#else
        cc = "cc";
#endif
    }
    /* glibc >= 2.34 has libpthread and libdl in libc; others need to be told. */
#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 34))
    constexpr bool in_libc = true;
#else
    constexpr bool in_libc = false;
#endif
    /* cc -o out objs... rt_obj libs... [-pthread -ldl] -lm NULL */
    size_t nargs = 3 + n_objs + 2 * libs->len + (in_libc ? 3 : 5);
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
    for (size_t i = 0; i < libs->len; i++) {
        args[ai++] = (char *)libs->items[i];
        if (strncmp(libs->items[i], "-L", 2) == 0) {
            /* The program then finds the library where `xo run` does. */
            static const char start[] = "-Wl,-rpath,";
            size_t size = sizeof start + strlen(libs->items[i] + 2);
            char *option = arena_alloc(arena, size);
            if (option == nullptr) {
                fprintf(stderr, "xo build: out of memory\n");
                return 1;
            }
            snprintf(option, size, "%s%s", start, libs->items[i] + 2);
            args[ai++] = option;
        }
    }
    if (!in_libc) {
        args[ai++] = "-pthread";
        args[ai++] = "-ldl";
    }
    args[ai++] = "-lm";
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
void axon_cli_print_quoted(const char *text, size_t len) {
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
void axon_cli_print_token(str_t src, const token_t *tok) {
    str_t text = token_text(src, tok);
    printf("%s ", token_kind_name(tok->kind));
    axon_cli_print_quoted(text.ptr, text.len);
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
 * destroyed. `command` is the Axon subcommand name used in error text.
 *
 * Returns 0 on success. On failure prints a message to stderr and returns 1.
 */
int axon_cli_read_source(arena_t *arena, const char *command, const char *path, str_t *out) {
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
 * `first[index]` up to `first[index + 1]` in `notes` (see axon_cli_print_diags()).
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
void axon_cli_print_loader_diags(const module_graph_t *mods, const char *fallback) {
    for (size_t i = 0; i < mods->diags.len; i++) {
        const char *p = (mods->diag_paths != nullptr && mods->diag_paths[i] != nullptr)
                            ? mods->diag_paths[i]
                            : fallback;
        print_diag(p, "error", &mods->diags.items[i]);
    }
}

bool axon_cli_print_diags_mods(arena_t *arena, const char *path, const module_graph_t *mods,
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

bool axon_cli_print_diags(arena_t *arena, const char *path, const diag_array_t *diags,
                          const check_note_array_t *notes) {
    return axon_cli_print_diags_mods(arena, path, nullptr, diags, notes);
}

/*
 * Lexes one source file and prints every token, including TOK_EOF.
 *
 * Diagnostics are written to stderr and tokens to stdout. The process exits 0
 * when the file lexes cleanly, 1 when it cannot be read, the lexer runs out
 * of memory, or any diagnostic was produced, and 2 when the arguments are
 * wrong. Tokens are still printed when there were lexical errors.
 */
