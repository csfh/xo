/*
 * cheader/find.c - Finds the library that belongs to a C header.
 *
 * Headers do not say what library they are of, and it often has another name: `zlib.h` is of
 * `libz.so`. pkg-config knows, but by the name of a package. The parts of the import are tried
 * as such a name: `sqlite3`, for `SDL3/SDL` also `sdl3`, for `png` also `libpng`.
 */

#include "cheader/internal.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

#if defined(__x86_64__)
#define MULTIARCH "x86_64-linux-gnu"
#elif defined(__aarch64__)
#define MULTIARCH "aarch64-linux-gnu"
#else
#define MULTIARCH "."
#endif

static const char *const LIB_DIRS[] = {
    "/usr/local/lib", ("/usr/lib/" MULTIARCH), "/usr/lib64", "/usr/lib", "/usr/share",
};

char *c_fmt(c_table_t *table, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(nullptr, 0, fmt, ap);
    va_end(ap);
    char *buf = n < 0 ? nullptr : arena_alloc(table->arena, (size_t)n + 1);
    if (buf == nullptr) {
        table->oom = true;
        return "";
    }
    va_start(ap, fmt);
    vsnprintf(buf, (size_t)n + 1, fmt, ap);
    va_end(ap);
    return buf;
}

static bool is_file(const char *path) {
    struct stat sb;
    return stat(path, &sb) == 0 && S_ISREG(sb.st_mode);
}

/* What `pkg-config args..` prints, or NULL if it fails. */
static char *ask_pkg_config(c_table_t *table, const char *a, const char *b, const char *c) {
    int fds[2];
    if (pipe2(fds, O_CLOEXEC) != 0) {
        return nullptr;
    }
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, fds[1], STDOUT_FILENO);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    char *argv[] = {"pkg-config", (char *)a, (char *)b, (char *)c, nullptr};
    pid_t pid = 0;
    int err = posix_spawnp(&pid, "pkg-config", &actions, nullptr, argv, environ);
    posix_spawn_file_actions_destroy(&actions);
    close(fds[1]);
    if (err != 0) {
        close(fds[0]);
        table->no_pkg_config = true;
        return nullptr;
    }
    char buf[8192];
    size_t len = 0;
    for (;;) {
        ssize_t n = read(fds[0], buf + len, sizeof buf - 1 - len);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            break;
        }
        len += (size_t)n;
    }
    close(fds[0]);
    buf[len] = '\0';
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? c_fmt(table, "%s", buf) : nullptr;
}

/* Whether one of the directories in `dirs`, with `:` between them, has `name`.pc. */
static bool has_package(const char *dirs, const char *name) {
    char path[4096];
    while (dirs != nullptr && *dirs != '\0') {
        size_t len = strcspn(dirs, ":");
        if ((size_t)snprintf(path, sizeof path, "%.*s/%s.pc", (int)len, dirs, name) <
                sizeof path &&
            is_file(path)) {
            return true;
        }
        dirs += len + (dirs[len] == ':');
    }
    return false;
}

/* Whether pkg-config has the package `name`, without starting it when that is not needed. */
static bool is_package(c_table_t *table, const char *name) {
    if (has_package(getenv("PKG_CONFIG_PATH"), name)) {
        return true;
    }
    const char *only = getenv("PKG_CONFIG_LIBDIR");
    if (only != nullptr) {
        return has_package(only, name);
    }
    for (size_t i = 0; i < sizeof LIB_DIRS / sizeof LIB_DIRS[0]; i++) {
        if (has_package(c_fmt(table, "%s/pkgconfig", LIB_DIRS[i]), name)) {
            return true;
        }
    }
    return false;
}

/* Splits what pkg-config printed. A backslash keeps the space after it. */
static void add_options(c_table_t *table, const char *text, c_options_t *cflags,
                        c_options_t *libs) {
    while (*text != '\0') {
        if (isspace((unsigned char)*text)) {
            text++;
            continue;
        }
        char *word = arena_alloc(table->arena, strlen(text) + 1);
        if (word == nullptr) {
            table->oom = true;
            return;
        }
        size_t n = 0;
        while (*text != '\0' && !isspace((unsigned char)*text)) {
            text += *text == '\\' && text[1] != '\0';
            word[n++] = *text++;
        }
        word[n] = '\0';
        bool links = strncmp(word, "-L", 2) == 0 || strncmp(word, "-l", 2) == 0 ||
                     strncmp(word, "-Wl", 3) == 0 || word[0] != '-';
        if (!array_push(table->arena, links ? libs : cflags, word)) {
            table->oom = true;
        }
    }
}

static bool use_package(c_table_t *table, const char *name, c_place_t *out) {
    if (!is_package(table, name)) {
        return false;
    }
    const char *text = ask_pkg_config(table, "--cflags", "--libs", name);
    if (text != nullptr) {
        add_options(table, text, &out->cflags, &out->libs);
    }
    return text != nullptr;
}

static char *in_lower_case(c_table_t *table, const char *s) {
    char *lower = c_fmt(table, "%s", s);
    for (char *c = lower; *c != '\0'; c++) {
        *c = (char)tolower((unsigned char)*c);
    }
    return lower;
}

/* The package of which `part` of an import may be the name. */
static bool try_packages(c_table_t *table, const char *part, c_place_t *out) {
    const char *lower = in_lower_case(table, part);
    size_t len = strlen(part);
    const char *names[] = {
        part,
        lower,
        c_fmt(table, "lib%s", part),
        c_fmt(table, "lib%s", lower),
        /* `jpeglib` */
        len > 3 && strcmp(lower + len - 3, "lib") == 0
            ? c_fmt(table, "lib%.*s", (int)(len - 3), lower)
            : "",
    };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        if (names[i][0] != '\0' && use_package(table, names[i], out)) {
            return true;
        }
    }
    return false;
}

/* A library without a package that has the name `part`, or it without its last digits. */
static bool try_libraries(c_table_t *table, const char *part, c_place_t *out) {
    size_t len = strlen(part);
    while (len > 0 && isdigit((unsigned char)part[len - 1])) {
        len--;
    }
    const char *shorter = len == 0 ? part : c_fmt(table, "%.*s", (int)len, part);
    const char *names[] = {part, in_lower_case(table, part), shorter,
                           in_lower_case(table, shorter)};
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        for (size_t d = 0; d < sizeof LIB_DIRS / sizeof LIB_DIRS[0]; d++) {
            if (is_file(c_fmt(table, "%s/lib%s.so", LIB_DIRS[d], names[i]))) {
                if (!array_push(table->arena, &out->libs, c_fmt(table, "-l%s", names[i]))) {
                    table->oom = true;
                }
                return true;
            }
        }
    }
    return false;
}

bool c_find_place(c_table_t *table, const char *path, bool with_package, c_place_t *out) {
    *out = (c_place_t){.include = c_fmt(table, "%s.h", path)};
    const char *slash = strchr(path, '/');
    if (with_package) {
        if (slash == nullptr) {
            return false;
        }
        out->include = c_fmt(table, "%s.h", slash + 1);
        return use_package(table, c_fmt(table, "%.*s", (int)(slash - path), path), out);
    }
    for (int pass = 0; pass < 2; pass++) {
        size_t end = strlen(path);
        while (end > 0) {
            size_t start = end;
            while (start > 0 && path[start - 1] != '/') {
                start--;
            }
            const char *part = c_fmt(table, "%.*s", (int)(end - start), path + start);
            if (pass == 0 ? try_packages(table, part, out) : try_libraries(table, part, out)) {
                return true;
            }
            end = start > 0 ? start - 1 : 0;
        }
    }
    return true;
}
