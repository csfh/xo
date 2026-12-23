/*
 * runtime/xo_sys.c - Program arguments, environment, files, standard streams,
 * and byte search: the C side of `runtime.os_*`, `fs_*`, `io_*`, and
 * `str_find*` (see src/types/rtcall.h for the calling convention).
 *
 * Paths come from `str` values, which are not NUL-terminated and may hold any
 * bytes. Errors read "No such file or directory (os error 2)".
 */

#define _GNU_SOURCE

#include "xo_internal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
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

/* Reads up to `max` bytes. `hint` is the expected size, which may be wrong. */
static uint8_t read_fd(int fd, size_t hint, size_t max, xo_str_t *out) {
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
    uint8_t ok = read_fd(fd, hint, max < 0 ? (size_t)INT64_MAX : (size_t)max, out);
    (void)close(fd);
    return ok;
}

uint8_t xo_io_read(xo_str_t *out) {
    return read_fd(STDIN_FILENO, 65536, (size_t)INT64_MAX, out);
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

/* Writes `ptr[start..end)`, clamped to the string, to stdout (1) or stderr (2). */
void xo_io_write(int64_t fd, const char *ptr, int64_t len, int64_t start, int64_t end) {
    if (!clamp_range(len, &start, &end)) {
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

/* How many bytes of `ptr[start..end)`, clamped to the string, equal `byte`. */
int64_t xo_str_count_byte(const char *ptr, int64_t len, int64_t byte, int64_t start,
                          int64_t end) {
    int64_t n = 0;
    if (byte < 0 || byte > 255 || !clamp_range(len, &start, &end)) {
        return 0;
    }
    for (int64_t i = start; i < end; i++) {
        n += (unsigned char)ptr[i] == (unsigned char)byte;
    }
    return n;
}
