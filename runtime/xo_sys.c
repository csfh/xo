/*
 * runtime/xo_sys.c - Arguments, environment, other programs, files, standard
 * streams, byte search, and text encodings: the C side of `runtime.os_*`,
 * `fs_*`, `io_*`, `str_find*`, `str_cut`, and `str_decode` (see
 * src/types/rtcall.h for the calling convention).
 *
 * Paths come from `str` values, which are not NUL-terminated and may hold any
 * bytes. Errors read "No such file or directory (os error 2)".
 */

#define _GNU_SOURCE

#include "xo_internal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <iconv.h>
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int sys_argc;
static char **sys_argv;

void xo_rt_set_args(int argc, char **argv) {
    sys_argc = argc;
    sys_argv = argv;
}

/* `argv` as C passes it: the program's own name is dropped. */
void xo_rt_set_main_args(int argc, char **argv) {
    xo_rt_set_args(argc > 0 ? argc - 1 : 0, argc > 0 ? argv + 1 : argv);
}

static xo_str_t rc_str(const char *ptr, size_t len) {
    if (len == 0) {
        return (xo_str_t){0};
    }
    char *copy = xo_rc_alloc(len, 1, nullptr);
    memcpy(copy, ptr, len);
    return (xo_str_t){.ptr = copy, .len = (int64_t)len, .owner = copy};
}

static uint8_t fail_errno(int err, xo_str_t *out) {
    char text[128];
    char msg[192];
    int n = snprintf(msg, sizeof msg, "%s (os error %d)", strerror_r(err, text, sizeof text), err);
    *out = rc_str(msg, n < (int)sizeof msg ? (size_t)n : sizeof msg - 1);
    return 0;
}

/* Copies `ptr[0..len)` to a C string, or returns NULL (with errno) when it has a NUL. */
static char *c_string(const char *ptr, int64_t len) {
    if (len > 0 && memchr(ptr, '\0', (size_t)len) != nullptr) {
        errno = EINVAL;
        return nullptr;
    }
    char *s = malloc((size_t)len + 1);
    if (s == nullptr) {
        xo_rt_fatal("out of memory");
    }
    if (len > 0) {
        memcpy(s, ptr, (size_t)len);
    }
    s[len] = '\0';
    return s;
}

xo_list_t *xo_os_args(void (*drop_fn)(void *payload)) {
    xo_list_t *list = xo_list_new_rc(sys_argc, sizeof(xo_str_t), alignof(xo_str_t), drop_fn);
    xo_str_t *items = list->data;
    for (int i = 0; i < sys_argc; i++) {
        /* argv outlives the program, so the strings need no owner. */
        items[i] = (xo_str_t){.ptr = sys_argv[i], .len = (int64_t)strlen(sys_argv[i])};
    }
    list->len = sys_argc;
    return list;
}

uint8_t xo_os_env(const char *name, int64_t name_len, xo_str_t *out) {
    char *key = c_string(name, name_len);
    const char *val = key != nullptr ? getenv(key) : nullptr;
    free(key);
    if (val == nullptr) {
        static const char msg[] = "not set";
        *out = (xo_str_t){.ptr = msg, .len = sizeof msg - 1};
        return 0;
    }
    *out = rc_str(val, strlen(val));
    return 1;
}

/* Reads up to `max` bytes. `hint` is the expected size, which may be wrong. Only
 * if it is the size of a file does reading stop there. */
static uint8_t read_fd(int fd, size_t hint, bool is_size, size_t max, xo_str_t *out) {
    size_t cap = hint < max ? hint : max;
    if (cap < 4096) {
        cap = max < 4096 ? max : 4096;
    }
    char *buf = nullptr;
    size_t len = 0;
    if (cap > 0) {
        buf = xo_rc_alloc(cap, 1, nullptr);
    }
    while (len < max) {
        if (len == cap) {
            /* The size was a guess: see whether anything is left before growing. */
            char extra[4096];
            size_t want = max - len < sizeof extra ? max - len : sizeof extra;
            ssize_t n = read(fd, extra, want);
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n < 0) {
                int err = errno;
                xo_rc_release(buf);
                return fail_errno(err, out);
            }
            if (n == 0) {
                break;
            }
            size_t next = cap > max / 2 ? max : cap * 2;
            if (next < len + (size_t)n) {
                next = len + (size_t)n;
            }
            char *grown = xo_rc_alloc(next, 1, nullptr);
            memcpy(grown, buf, len);
            memcpy(grown + len, extra, (size_t)n);
            xo_rc_release(buf);
            buf = grown;
            cap = next;
            len += (size_t)n;
            continue;
        }
        ssize_t n = read(fd, buf + len, cap - len);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0) {
            int err = errno;
            xo_rc_release(buf);
            return fail_errno(err, out);
        }
        if (n == 0) {
            break;
        }
        len += (size_t)n;
        if (is_size && len == hint) {
            break; /* most likely all of it, and else as if read before it grew */
        }
    }
    if (len == 0) {
        xo_rc_release(buf);
        *out = (xo_str_t){0};
        return 1;
    }
    *out = (xo_str_t){.ptr = buf, .len = (int64_t)len, .owner = buf};
    return 1;
}

/* Reads a whole file, or only its first `max` bytes when `max` is not negative. */
uint8_t xo_fs_read(const char *path, int64_t path_len, int64_t max, xo_str_t *out) {
    char *cpath = c_string(path, path_len);
    if (cpath == nullptr) {
        return fail_errno(errno, out);
    }
    int fd = open(cpath, O_RDONLY | O_CLOEXEC);
    int err = errno;
    free(cpath);
    if (fd < 0) {
        return fail_errno(err, out);
    }
    struct stat st;
    size_t hint = fstat(fd, &st) == 0 && st.st_size > 0 ? (size_t)st.st_size : 0;
    uint8_t ok = read_fd(fd, hint, true, max < 0 ? (size_t)INT64_MAX : (size_t)max, out);
    (void)close(fd);
    return ok;
}

typedef struct {
    void *at;
    size_t size;
} mapping_t;

static void drop_mapping(void *payload) {
    const mapping_t *map = payload;
    (void)munmap(map->at, map->size);
}

/*
 * The text of a file, mapped into memory rather than read. Changes to the file
 * show in it. What cannot be mapped is read.
 */
uint8_t xo_fs_map(const char *path, int64_t path_len, xo_str_t *out) {
    char *cpath = c_string(path, path_len);
    int fd = cpath != nullptr ? open(cpath, O_RDONLY | O_CLOEXEC) : -1;
    free(cpath);
    struct stat st;
    if (fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
        size_t size = (size_t)st.st_size;
        void *at = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (at != MAP_FAILED) {
            (void)close(fd);
            mapping_t *map = xo_rc_alloc(sizeof *map, alignof(mapping_t), drop_mapping);
            *map = (mapping_t){.at = at, .size = size};
            *out = (xo_str_t){.ptr = at, .len = (int64_t)size, .owner = map};
            return 1;
        }
    }
    if (fd >= 0) {
        (void)close(fd);
    }
    return xo_fs_read(path, path_len, -1, out);
}

uint8_t xo_io_read(xo_str_t *out) {
    return read_fd(STDIN_FILENO, 65536, false, (size_t)INT64_MAX, out);
}

/*
 * Reads whole lines from stdin: waits for the first, then takes those that are
 * there already. A last line without a newline counts too, and only the end
 * gives an empty string. What is written so far shows before a wait.
 */
uint8_t xo_io_read_lines(xo_str_t *out) {
    static char *buf = nullptr; /* starts with what the last call left */
    static size_t cap = 0;
    static size_t len = 0;
    const char *nl = nullptr;
    (void)fflush(stdout);
    while (nl == nullptr) {
        if (cap - len < 65536) {
            cap = cap * 2 + 131072;
            char *grown = realloc(buf, cap);
            if (grown == nullptr) {
                xo_rt_fatal("out of memory");
            }
            buf = grown;
        }
        ssize_t n = read(STDIN_FILENO, buf + len, cap - len);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0) {
            return fail_errno(errno, out);
        }
        if (n == 0) {
            break;
        }
        nl = memrchr(buf + len, '\n', (size_t)n);
        len += (size_t)n;
    }
    size_t size = nl != nullptr ? (size_t)(nl - buf) + 1 : len;
    *out = rc_str(buf, size);
    len -= size;
    memmove(buf, buf + size, len);
    return 1;
}

/*
 * Runs a program found through PATH and gives what it prints. `args` is its
 * name and arguments with a NUL between them; it reads the file `input`, or
 * nothing when that is empty. The error is what it wrote to stderr.
 */
uint8_t xo_os_run(const char *args, int64_t args_len, const char *input, int64_t input_len,
                  xo_str_t *out) {
    char *path = input_len > 0 ? c_string(input, input_len) : strdup("/dev/null");
    char *words = malloc((size_t)args_len + 1);
    char **argv = calloc((size_t)args_len + 2, sizeof *argv);
    if (words == nullptr || argv == nullptr) {
        xo_rt_fatal("out of memory");
    }
    memcpy(words, args, (size_t)args_len);
    words[args_len] = '\0';
    size_t argc = 0;
    for (char *w = words; w <= words + args_len; w += strlen(w) + 1) {
        argv[argc++] = w;
    }
    int fds[2] = {-1, -1};
    int in = path != nullptr ? open(path, O_RDONLY | O_CLOEXEC) : -1;
    int errs = memfd_create("stderr", MFD_CLOEXEC);
    pid_t pid = 0;
    int err = 0;
    if (in < 0 || errs < 0 || pipe2(fds, O_CLOEXEC) != 0) {
        err = errno;
    } else {
        extern char **environ;
        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_adddup2(&actions, in, STDIN_FILENO);
        posix_spawn_file_actions_adddup2(&actions, fds[1], STDOUT_FILENO);
        posix_spawn_file_actions_adddup2(&actions, errs, STDERR_FILENO);
        err = posix_spawnp(&pid, argv[0], &actions, nullptr, argv, environ);
        posix_spawn_file_actions_destroy(&actions);
        (void)close(fds[1]);
    }
    uint8_t ok = err == 0 ? read_fd(fds[0], 65536, false, (size_t)INT64_MAX, out) : fail_errno(err, out);
    if (err == 0) {
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
        if (ok && status != 0) {
            xo_rc_release(out->owner);
            (void)lseek(errs, 0, SEEK_SET);
            (void)read_fd(errs, 0, false, (size_t)INT64_MAX, out);
            ok = 0;
        }
    }
    const int open_fds[] = {in, errs, fds[0]};
    for (size_t i = 0; i < sizeof open_fds / sizeof *open_fds; i++) {
        if (open_fds[i] >= 0) {
            (void)close(open_fds[i]);
        }
    }
    free(path);
    free(words);
    free(argv);
    return ok;
}

/* 0 nothing there, 1 file, 2 directory, 3 symlink, 4 pipe or socket, 5 anything else. */
static int64_t mode_kind(mode_t mode) {
    return S_ISREG(mode)                         ? 1
           : S_ISDIR(mode)                       ? 2
           : S_ISLNK(mode)                       ? 3
           : S_ISFIFO(mode) || S_ISSOCK(mode) ? 4
                                                 : 5;
}

/* What `path` is, following symlinks; 0 also covers a dangling one. */
int64_t xo_fs_kind(const char *path, int64_t path_len) {
    char *cpath = c_string(path, path_len);
    if (cpath == nullptr) {
        return 0;
    }
    struct stat st;
    int rc = stat(cpath, &st);
    free(cpath);
    return rc == 0 ? mode_kind(st.st_mode) : 0;
}

static int64_t nanoseconds(struct statx_timestamp t) {
    return t.tv_sec * 1'000'000'000 + t.tv_nsec;
}

/* Kind, size, device, and when a file was modified, accessed, and created (0
 * when not known), in nanoseconds since 1970. Empty when nothing is there. */
xo_list_t *xo_fs_stat(const char *path, int64_t path_len, void (*drop_fn)(void *payload)) {
    char *cpath = c_string(path, path_len);
    struct statx st;
    int rc = cpath != nullptr
                 ? statx(AT_FDCWD, cpath, 0, STATX_BASIC_STATS | STATX_BTIME, &st)
                 : -1;
    free(cpath);
    xo_list_t *list = xo_list_new_rc(6, sizeof(int64_t), alignof(int64_t), drop_fn);
    if (rc == 0) {
        const int64_t values[6] = {mode_kind(st.stx_mode),
                                   (int64_t)st.stx_size,
                                   (int64_t)st.stx_dev_major << 32 | st.stx_dev_minor,
                                   nanoseconds(st.stx_mtime),
                                   nanoseconds(st.stx_atime),
                                   nanoseconds(st.stx_btime)};
        memcpy(list->data, values, sizeof values);
        list->len = 6;
    }
    return list;
}

/* The absolute path without symlinks, `.`, or `..`. */
uint8_t xo_fs_real(const char *path, int64_t path_len, xo_str_t *out) {
    char *cpath = c_string(path, path_len);
    if (cpath == nullptr) {
        return fail_errno(errno, out);
    }
    char *real = realpath(cpath, nullptr);
    int err = errno;
    free(cpath);
    if (real == nullptr) {
        return fail_errno(err, out);
    }
    *out = rc_str(real, strlen(real));
    free(real);
    return 1;
}

static int cmp_name(const void *a, const void *b) {
    const xo_str_t *x = a;
    const xo_str_t *y = b;
    /* The last byte is the kind, not part of the name. */
    return xo_str_cmp(x->ptr, x->len - 1, y->ptr, y->len - 1);
}

/*
 * Lists a directory without `.` and `..`, sorted by name. Each entry is the
 * name followed by one byte, the digit of its kind (as mode_kind(), with
 * symlinks not followed).
 */
uint8_t xo_fs_list(const char *path, int64_t path_len, void (*drop_fn)(void *payload),
                   xo_list_t **out, xo_str_t *err_out) {
    char *cpath = c_string(path, path_len);
    if (cpath == nullptr) {
        return fail_errno(errno, err_out);
    }
    DIR *dir = opendir(cpath);
    int err = errno;
    free(cpath);
    if (dir == nullptr) {
        return fail_errno(err, err_out);
    }
    xo_list_t *list = xo_list_new_rc(0, sizeof(xo_str_t), alignof(xo_str_t), drop_fn);
    for (;;) {
        errno = 0;
        const struct dirent *de = readdir(dir);
        if (de == nullptr) {
            err = errno;
            break;
        }
        const char *name = de->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
            continue;
        }
        int64_t kind = 5;
        if (de->d_type == DT_REG) {
            kind = 1;
        } else if (de->d_type == DT_DIR) {
            kind = 2;
        } else if (de->d_type == DT_LNK) {
            kind = 3;
        } else if (de->d_type == DT_FIFO || de->d_type == DT_SOCK) {
            kind = 4;
        } else if (de->d_type == DT_UNKNOWN) {
            struct stat st;
            if (fstatat(dirfd(dir), name, &st, AT_SYMLINK_NOFOLLOW) == 0) {
                kind = mode_kind(st.st_mode);
            }
        }
        size_t len = strlen(name);
        char *entry = xo_rc_alloc(len + 1, 1, nullptr);
        memcpy(entry, name, len);
        entry[len] = (char)('0' + kind);
        xo_list_reserve(list, list->len + 1, sizeof(xo_str_t), alignof(xo_str_t));
        ((xo_str_t *)list->data)[list->len++] =
            (xo_str_t){.ptr = entry, .len = (int64_t)len + 1, .owner = entry};
    }
    (void)closedir(dir);
    if (err != 0) {
        xo_rc_release(list);
        return fail_errno(err, err_out);
    }
    if (list->len > 1) {
        qsort(list->data, (size_t)list->len, sizeof(xo_str_t), cmp_name);
    }
    *out = list;
    return 1;
}

static bool clamp_range(int64_t len, int64_t *start, int64_t *end) {
    *start = *start < 0 ? 0 : *start;
    *end = *end > len ? len : *end;
    return *start < *end;
}

/* What a task writes to stdout goes to the last of these it opened, if any. */
struct xo_held_t {
    xo_str_t *texts; /* one after the other; the last may have room for more */
    size_t count;
    size_t texts_cap;
    size_t cap;      /* of the last text, or 0 if it is not for adding to */
    FILE *file;      /* adds to them; made when first needed */
    struct xo_held_t *outer;
};

static _Thread_local xo_held_t *tls_held = nullptr;

/* Texts grow up to this and a string of this size is kept rather than copied. */
static constexpr size_t LARGE_TEXT = 65536;

static xo_str_t *add_text(xo_held_t *h, xo_str_t text, size_t cap) {
    if (h->count == h->texts_cap) {
        h->texts_cap = h->texts_cap * 2 + 8;
        h->texts = realloc(h->texts, h->texts_cap * sizeof *h->texts);
        if (h->texts == nullptr) {
            xo_rt_fatal("out of memory");
        }
    }
    h->texts[h->count] = text;
    h->cap = cap;
    return &h->texts[h->count++];
}

static xo_str_t *last_text(xo_held_t *h) {
    return &h->texts[h->count - 1];
}

static ssize_t keep(void *held, const char *ptr, size_t len) {
    xo_held_t *h = held;
    size_t left = len;
    while (left > 0) {
        xo_str_t *last = h->cap > 0 ? last_text(h) : nullptr;
        if (last == nullptr || (size_t)last->len == h->cap) {
            size_t cap = h->cap == 0 ? 1024 : h->cap * 4;
            cap = cap < left ? left : cap;
            cap = cap < LARGE_TEXT ? cap : LARGE_TEXT;
            char *text = xo_rc_alloc(cap, 1, nullptr);
            last = add_text(h, (xo_str_t){.ptr = text, .owner = text}, cap);
        }
        size_t room = h->cap - (size_t)last->len;
        size_t n = left < room ? left : room;
        memcpy((char *)last->owner + last->len, ptr, n);
        last->len += (int64_t)n;
        ptr += n;
        left -= n;
    }
    return (ssize_t)len;
}

FILE *xo_out(void) {
    xo_held_t *h = tls_held;
    if (h == nullptr) {
        return stdout;
    }
    if (h->file == nullptr) {
        h->file = fopencookie(h, "w", (cookie_io_functions_t){.write = keep});
        if (h->file == nullptr) {
            xo_rt_fatal("out of memory");
        }
        (void)setvbuf(h->file, nullptr, _IONBF, 0);
    }
    return h->file;
}

xo_held_t *xo_out_switch(xo_held_t *held) {
    xo_held_t *old = tls_held;
    tls_held = held;
    return old;
}

/* Keeps what this task writes from now on, for xo_io_held() to give. */
void xo_io_hold(void) {
    xo_held_t *h = calloc(1, sizeof *h);
    if (h == nullptr) {
        xo_rt_fatal("out of memory");
    }
    h->outer = tls_held;
    tls_held = h;
}

/* The texts kept since the last xo_io_hold(), which this ends. */
xo_list_t *xo_io_held(void (*drop_fn)(void *payload)) {
    xo_held_t *h = tls_held;
    if (h == nullptr) {
        xo_rt_fatal("held() without hold()");
    }
    if (h->file != nullptr) {
        (void)fclose(h->file);
    }
    xo_list_t *list =
        xo_list_new_rc((int64_t)h->count, sizeof(xo_str_t), alignof(xo_str_t), drop_fn);
    if (h->count > 0) {
        memcpy(list->data, h->texts, h->count * sizeof *h->texts);
        list->len = (int64_t)h->count;
    }
    tls_held = h->outer;
    free(h->texts);
    free(h);
    return list;
}

/* Writes `ptr[start..end)`, clamped to the string, to stdout (1) or stderr (2). */
void xo_io_write(int64_t fd, const char *ptr, int64_t len, void *owner, int64_t start,
                 int64_t end) {
    if (!clamp_range(len, &start, &end)) {
        return;
    }
    if (fd != STDERR_FILENO && tls_held != nullptr) {
        size_t size = (size_t)(end - start);
        if (owner != nullptr && size >= LARGE_TEXT / 4) {
            xo_rc_retain(owner);
            (void)add_text(tls_held, (xo_str_t){.ptr = ptr + start, .len = end - start, .owner = owner}, 0);
        } else if (tls_held->cap > 0 && size <= tls_held->cap - (size_t)last_text(tls_held)->len) {
            xo_str_t *last = last_text(tls_held);
            memcpy((char *)last->owner + last->len, ptr + start, size);
            last->len += (int64_t)size;
        } else {
            (void)keep(tls_held, ptr + start, size);
        }
        return;
    }
    xo_print_lock();
    fwrite(ptr + start, 1, (size_t)(end - start), fd == STDERR_FILENO ? stderr : stdout);
    xo_print_unlock();
}

int64_t xo_io_is_tty(int64_t fd) {
    return fd >= 0 && fd <= 2 && isatty((int)fd) ? 1 : 0;
}

/* Offset of the first `needle` at or after `from`, or -1. */
int64_t xo_str_find(const char *ptr, int64_t len, const char *needle, int64_t needle_len,
                    int64_t from) {
    from = from < 0 ? 0 : from;
    if (from > len || needle_len > len - from) {
        return -1;
    }
    if (needle_len == 0) {
        return from;
    }
    const char *hit = memmem(ptr + from, (size_t)(len - from), needle, (size_t)needle_len);
    return hit != nullptr ? hit - ptr : -1;
}

/* Offset of the first byte equal to `byte` at or after `from`, or -1. */
int64_t xo_str_find_byte(const char *ptr, int64_t len, int64_t byte, int64_t from) {
    from = from < 0 ? 0 : from;
    if (from >= len || byte < 0 || byte > 255) {
        return -1;
    }
    const char *hit = memchr(ptr + from, (int)byte, (size_t)(len - from));
    return hit != nullptr ? hit - ptr : -1;
}

/* Offset of the last byte equal to `byte` before `end`, or -1. */
int64_t xo_str_find_last_byte(const char *ptr, int64_t len, int64_t byte, int64_t end) {
    end = end > len ? len : end;
    if (end <= 0 || byte < 0 || byte > 255) {
        return -1;
    }
    const char *hit = memrchr(ptr, (int)byte, (size_t)end);
    return hit != nullptr ? hit - ptr : -1;
}

/* How many bytes of `ptr[start..end)`, clamped to the string, equal `byte`. */
#if defined(__x86_64__)
__attribute__((target_clones("arch=x86-64-v4", "arch=x86-64-v3", "default")))
#endif
int64_t xo_str_count_byte(const char *ptr, int64_t len, int64_t byte, int64_t start,
                          int64_t end) {
    int64_t n = 0;
    if (byte < 0 || byte > 255 || !clamp_range(len, &start, &end)) {
        return 0;
    }
    /* A count in one byte, of a fixed number, is what the compiler can make fast. */
    for (; end - start >= 128; start += 128) {
        uint8_t some = 0;
        for (int64_t i = start; i < start + 128; i++) {
            some += (unsigned char)ptr[i] == (unsigned char)byte;
        }
        n += some;
    }
    for (; start < end; start++) {
        n += (unsigned char)ptr[start] == (unsigned char)byte;
    }
    return n;
}

/* `ptr[start..end)`, clamped to the string, wherever that cuts characters. */
uint8_t xo_str_cut(const char *ptr, int64_t len, int64_t start, int64_t end, xo_str_t *out) {
    *out = clamp_range(len, &start, &end) ? rc_str(ptr + start, (size_t)(end - start))
                                          : (xo_str_t){0};
    return 1;
}

/* The string of a single byte. */
uint8_t xo_str_of_byte(int64_t byte, xo_str_t *out) {
    char b = (char)byte;
    *out = rc_str(&b, 1);
    return 1;
}

/* Converts text to UTF-8 from an encoding that iconv knows; U+FFFD stands for
 * what is not valid in it. */
uint8_t xo_str_decode(const char *ptr, int64_t len, const char *from, int64_t from_len,
                      xo_str_t *out) {
    char *name = c_string(from, from_len);
    iconv_t conv = name != nullptr ? iconv_open("UTF-8", name) : (iconv_t)-1;
    free(name);
    if (conv == (iconv_t)-1) {
        static const char msg[] = "unknown encoding";
        *out = (xo_str_t){.ptr = msg, .len = sizeof msg - 1};
        return 0;
    }
    char *text = nullptr;
    size_t size = 0;
    FILE *f = open_memstream(&text, &size);
    if (f == nullptr) {
        xo_rt_fatal("out of memory");
    }
    /* What to skip after an error: a byte, or one unit of UTF-16. */
    size_t unit = from_len >= 6 && strncasecmp(from, "UTF-16", 6) == 0 ? 2 : 1;
    char *in = (char *)(uintptr_t)ptr;
    size_t left = (size_t)len;
    while (left > 0) {
        char buf[16384];
        char *to = buf;
        size_t room = sizeof buf;
        size_t rc = iconv(conv, &in, &left, &to, &room);
        fwrite(buf, 1, sizeof buf - room, f);
        if (rc == (size_t)-1 && errno != E2BIG) {
            fputs("\xEF\xBF\xBD", f);
            size_t skip = left < unit ? left : unit;
            in += skip;
            left -= skip;
        }
    }
    (void)iconv_close(conv);
    (void)fclose(f);
    *out = rc_str(text, size);
    free(text);
    return 1;
}

/* Time from a clock that only goes forward, in nanoseconds. */
int64_t xo_time_ns(void) {
    struct timespec t;
    (void)clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1'000'000'000 + t.tv_nsec;
}
