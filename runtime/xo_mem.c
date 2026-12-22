/*
 * runtime/xo_mem.c - Memory-limit parser, Linux cgroup/RAM detection,
 * AOT XO_MEM_LIMIT startup, and non-ASan sigaltstack stack-overflow guard.
 *
 * Zero LLVM dependency and zero link libraries beyond C23/libc.
 */

#define _GNU_SOURCE

#include "xo_internal.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>

#if defined(__SANITIZE_ADDRESS__)
#define XO_ASAN_ACTIVE 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define XO_ASAN_ACTIVE 1
#endif
#endif

static constexpr uint64_t XO_MIN_DEFAULT_MEM_LIMIT = 256ULL * 1024ULL * 1024ULL;
static constexpr uint64_t XO_FALLBACK_AVAIL_MEM = 512ULL * 1024ULL * 1024ULL;

static void set_err(char *buf, size_t cap, const char *msg) {
    if (buf != nullptr && cap > 0) {
        snprintf(buf, cap, "%s", msg);
    }
}

static bool ascii_ieq(const char *a, size_t n, const char *b) {
    if (strlen(b) != n) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) {
            return false;
        }
    }
    return true;
}

bool xo_rt_parse_mem_limit(const char *spec, uint64_t avail_bytes, size_t *out_bytes,
                           char *err_buf, size_t err_cap) {
    if (out_bytes == nullptr) {
        set_err(err_buf, err_cap, "missing output pointer");
        return false;
    }
    if (spec == nullptr) {
        set_err(err_buf, err_cap, "empty memory limit");
        return false;
    }
    while (*spec != '\0' && isspace((unsigned char)*spec)) {
        spec++;
    }
    size_t len = strlen(spec);
    while (len > 0 && isspace((unsigned char)spec[len - 1])) {
        len--;
    }
    if (len == 0) {
        set_err(err_buf, err_cap, "empty memory limit");
        return false;
    }

    if (ascii_ieq(spec, len, "0") || ascii_ieq(spec, len, "off") ||
        ascii_ieq(spec, len, "unlimited")) {
        *out_bytes = 0;
        return true;
    }

    if (!isdigit((unsigned char)spec[0])) {
        set_err(err_buf, err_cap, "expected size (e.g. 512M, 2G, 50%, 0, or unlimited)");
        return false;
    }

    uint64_t num = 0;
    size_t pos = 0;
    while (pos < len && isdigit((unsigned char)spec[pos])) {
        uint64_t d = (uint64_t)(spec[pos] - '0');
        if (num > (UINT64_MAX - d) / 10ULL) {
            set_err(err_buf, err_cap, "memory limit overflows integer range");
            return false;
        }
        num = num * 10ULL + d;
        pos++;
    }

    while (pos < len && isspace((unsigned char)spec[pos])) {
        pos++;
    }
    const char *unit = spec + pos;
    size_t unit_len = len - pos;

    if (unit_len == 1 && unit[0] == '%') {
        if (num < 1 || num > 100) {
            set_err(err_buf, err_cap, "percentage must be between 1% and 100%");
            return false;
        }
        uint64_t base = avail_bytes > 0 ? avail_bytes : XO_FALLBACK_AVAIL_MEM;
        uint64_t scaled = num == 100
                              ? base
                              : (base / 100ULL) * num + ((base % 100ULL) * num) / 100ULL;
        if (scaled == 0) {
            scaled = 1;
        }
        *out_bytes = scaled > (uint64_t)SIZE_MAX ? SIZE_MAX : (size_t)scaled;
        return true;
    }

    uint64_t mult = 1;
    if (unit_len == 0 || ascii_ieq(unit, unit_len, "b")) {
        mult = 1;
    } else if (ascii_ieq(unit, unit_len, "k") || ascii_ieq(unit, unit_len, "kb") ||
               ascii_ieq(unit, unit_len, "kib")) {
        mult = 1024ULL;
    } else if (ascii_ieq(unit, unit_len, "m") || ascii_ieq(unit, unit_len, "mb") ||
               ascii_ieq(unit, unit_len, "mib")) {
        mult = 1024ULL * 1024ULL;
    } else if (ascii_ieq(unit, unit_len, "g") || ascii_ieq(unit, unit_len, "gb") ||
               ascii_ieq(unit, unit_len, "gib")) {
        mult = 1024ULL * 1024ULL * 1024ULL;
    } else if (ascii_ieq(unit, unit_len, "t") || ascii_ieq(unit, unit_len, "tb") ||
               ascii_ieq(unit, unit_len, "tib")) {
        mult = 1024ULL * 1024ULL * 1024ULL * 1024ULL;
    } else {
        set_err(err_buf, err_cap, "unknown unit suffix (use K, M, G, T, or %)");
        return false;
    }

    if (num > (uint64_t)SIZE_MAX / mult) {
        set_err(err_buf, err_cap, "memory limit overflows addressable range");
        return false;
    }
    *out_bytes = (size_t)(num * mult);
    return true;
}

bool xo_rt_parse_meminfo_total(const char *text, uint64_t *out_bytes) {
    if (text == nullptr || out_bytes == nullptr) {
        return false;
    }
    const char *p = text;
    while (*p != '\0') {
        if (strncmp(p, "MemTotal:", 9) == 0) {
            p += 9;
            while (*p == ' ' || *p == '\t') {
                p++;
            }
            if (!isdigit((unsigned char)*p)) {
                return false;
            }
            uint64_t kib = 0;
            while (isdigit((unsigned char)*p)) {
                uint64_t d = (uint64_t)(*p - '0');
                if (kib > (UINT64_MAX - d) / 10ULL) {
                    return false;
                }
                kib = kib * 10ULL + d;
                p++;
            }
            if (kib == 0 || kib > UINT64_MAX / 1024ULL) {
                return false;
            }
            *out_bytes = kib * 1024ULL;
            return true;
        }
        const char *nl = strchr(p, '\n');
        if (nl == nullptr) {
            break;
        }
        p = nl + 1;
    }
    return false;
}

bool xo_rt_parse_cgroup_max(const char *text, bool *out_unlimited, uint64_t *out_bytes) {
    if (text == nullptr || out_unlimited == nullptr || out_bytes == nullptr) {
        return false;
    }
    while (*text != '\0' && isspace((unsigned char)*text)) {
        text++;
    }
    size_t len = 0;
    while (text[len] != '\0' && !isspace((unsigned char)text[len])) {
        len++;
    }
    if (len == 0) {
        return false;
    }
    if (len == 3 && strncmp(text, "max", 3) == 0) {
        *out_unlimited = true;
        *out_bytes = 0;
        return true;
    }
    uint64_t val = 0;
    for (size_t i = 0; i < len; i++) {
        if (!isdigit((unsigned char)text[i])) {
            return false;
        }
        uint64_t d = (uint64_t)(text[i] - '0');
        if (val > (UINT64_MAX - d) / 10ULL) {
            return false;
        }
        val = val * 10ULL + d;
    }
    if (val == 0) {
        return false;
    }
    *out_unlimited = false;
    *out_bytes = val;
    return true;
}

bool xo_rt_parse_cgroup_v2_path(const char *text, char *out_path, size_t out_cap) {
    if (text == nullptr || out_path == nullptr || out_cap == 0) {
        return false;
    }
    const char *p = text;
    while (*p != '\0') {
        if (strncmp(p, "0::", 3) == 0) {
            p += 3;
            const char *nl = strchr(p, '\n');
            size_t len = nl != nullptr ? (size_t)(nl - p) : strlen(p);
            while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' ')) {
                len--;
            }
            if (len == 0 || p[0] != '/' || len >= out_cap) {
                return false;
            }
            memcpy(out_path, p, len);
            out_path[len] = '\0';
            return true;
        }
        const char *nl = strchr(p, '\n');
        if (nl == nullptr) {
            break;
        }
        p = nl + 1;
    }
    return false;
}

static bool read_small_file(const char *path, char *buf, size_t cap) {
    if (cap == 0) {
        return false;
    }
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return false;
    }
    size_t total = 0;
    while (total + 1 < cap) {
        ssize_t n = read(fd, buf + total, cap - 1 - total);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            return false;
        }
        if (n == 0) {
            break;
        }
        total += (size_t)n;
    }
    close(fd);
    buf[total] = '\0';
    return total > 0;
}

static void check_cgroup_max_file(const char *path, uint64_t *min_io) {
    char buf[128];
    if (!read_small_file(path, buf, sizeof buf)) {
        return;
    }
    bool unlim = false;
    uint64_t val = 0;
    if (xo_rt_parse_cgroup_max(buf, &unlim, &val) && !unlim && val < *min_io) {
        *min_io = val;
    }
}

uint64_t xo_rt_detect_avail_mem(void) {
    uint64_t mem_total = 0;
    char meminfo[1024];
    if (!read_small_file("/proc/meminfo", meminfo, sizeof meminfo) ||
        !xo_rt_parse_meminfo_total(meminfo, &mem_total)) {
        long pages = sysconf(_SC_PHYS_PAGES);
        long page_sz = sysconf(_SC_PAGESIZE);
        if (pages > 0 && page_sz > 0) {
            uint64_t p = (uint64_t)pages;
            uint64_t s = (uint64_t)page_sz;
            mem_total = p <= UINT64_MAX / s ? p * s : UINT64_MAX;
        }
    }
    if (mem_total == 0) {
        mem_total = XO_FALLBACK_AVAIL_MEM;
    }

    uint64_t cg_min = UINT64_MAX;
    char cg_text[1024];
    char rel[512];
    if (read_small_file("/proc/self/cgroup", cg_text, sizeof cg_text) &&
        xo_rt_parse_cgroup_v2_path(cg_text, rel, sizeof rel)) {
        /* Walk from the leaf cgroup up to /sys/fs/cgroup, taking the tightest cap. */
        for (;;) {
            char path[640];
            if (strcmp(rel, "/") == 0 || rel[0] == '\0') {
                snprintf(path, sizeof path, "/sys/fs/cgroup/memory.max");
                check_cgroup_max_file(path, &cg_min);
                break;
            }
            snprintf(path, sizeof path, "/sys/fs/cgroup%s/memory.max", rel);
            check_cgroup_max_file(path, &cg_min);
            char *slash = strrchr(rel, '/');
            if (slash == nullptr) {
                break;
            }
            if (slash == rel) {
                rel[1] = '\0';
            } else {
                *slash = '\0';
            }
        }
    } else {
        check_cgroup_max_file("/sys/fs/cgroup/memory.max", &cg_min);
    }

    return cg_min < mem_total ? cg_min : mem_total;
}

size_t xo_rt_clamp_default_mem_limit(uint64_t avail_bytes) {
    uint64_t half = avail_bytes / 2ULL;
    uint64_t target = half >= XO_MIN_DEFAULT_MEM_LIMIT
                          ? half
                          : (avail_bytes < XO_MIN_DEFAULT_MEM_LIMIT ? avail_bytes
                                                                    : XO_MIN_DEFAULT_MEM_LIMIT);
    return target > (uint64_t)SIZE_MAX ? SIZE_MAX : (size_t)target;
}

size_t xo_rt_default_run_mem_limit(void) {
    return xo_rt_clamp_default_mem_limit(xo_rt_detect_avail_mem());
}

#ifndef XO_ASAN_ACTIVE

static constexpr size_t XO_ALT_STACK_SIZE = 64 * 1024;
static constexpr uintptr_t XO_MIN_NONNULL_ADDR = 65536;
static constexpr uintptr_t XO_STACK_GUARD_SLACK = 1024 * 1024;

alignas(max_align_t) static uint8_t rt_alt_stack[XO_ALT_STACK_SIZE];
static _Atomic(int) rt_stack_guard_installed = 0;
static _Atomic(int) rt_sigaction_installed = 0;
static uintptr_t rt_stack_guard_lo = 0;
static uintptr_t rt_stack_hi = 0;
static _Thread_local uintptr_t tls_stack_guard_lo = 0;
static _Thread_local uintptr_t tls_stack_hi = 0;

static void detect_main_stack_bounds(uintptr_t sp_hint) {
    uintptr_t mapped_lo = sp_hint;
    uintptr_t mapped_hi = sp_hint <= UINTPTR_MAX - 65536 ? sp_hint + 65536 : UINTPTR_MAX;

    FILE *fp = fopen("/proc/self/maps", "r");
    if (fp != nullptr) {
        char line[512];
        while (fgets(line, sizeof line, fp) != nullptr) {
            unsigned long long lo = 0;
            unsigned long long hi = 0;
            if (sscanf(line, "%llx-%llx", &lo, &hi) != 2) {
                continue;
            }
            bool contains_sp = (uintptr_t)lo <= sp_hint && sp_hint < (uintptr_t)hi;
            bool has_tag = strstr(line, "[stack]") != nullptr;
            if (contains_sp || has_tag) {
                mapped_lo = (uintptr_t)lo;
                mapped_hi = (uintptr_t)hi;
                if (contains_sp) {
                    break;
                }
            }
        }
        fclose(fp);
    }

    uintptr_t span = 8ULL * 1024ULL * 1024ULL;
    struct rlimit rl;
    if (getrlimit(RLIMIT_STACK, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY && rl.rlim_cur > 0) {
        if ((uint64_t)rl.rlim_cur < (uint64_t)mapped_hi) {
            span = (uintptr_t)rl.rlim_cur;
        }
    }

    uintptr_t floor_addr = mapped_hi > span ? mapped_hi - span : 0;
    if (mapped_lo < floor_addr) {
        floor_addr = mapped_lo;
    }
    uintptr_t guard_lo = floor_addr > XO_STACK_GUARD_SLACK + XO_MIN_NONNULL_ADDR
                             ? floor_addr - XO_STACK_GUARD_SLACK
                             : XO_MIN_NONNULL_ADDR;
    rt_stack_guard_lo = guard_lo;
    rt_stack_hi = mapped_hi;
}

static void stack_segv_handler(int sig, siginfo_t *info, void *ucontext) {
    (void)ucontext;
    uintptr_t addr = info != nullptr ? (uintptr_t)info->si_addr : 0;
    uintptr_t lo = tls_stack_hi != 0 ? tls_stack_guard_lo : rt_stack_guard_lo;
    uintptr_t hi = tls_stack_hi != 0 ? tls_stack_hi : rt_stack_hi;
    if (hi != 0 && addr >= lo && addr <= hi) {
        static const char msg[] = "xo runtime: stack overflow\n";
        ssize_t n = write(STDERR_FILENO, msg, sizeof msg - 1);
        (void)n;
        _exit(1);
    }
    struct sigaction dfl = {0};
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    (void)sigaction(sig, &dfl, nullptr);
    (void)raise(sig);
}

static void install_segv_sigaction(void) {
    int expected = 0;
    if (!atomic_compare_exchange_strong_explicit(&rt_sigaction_installed, &expected, 1,
                                                 memory_order_acq_rel, memory_order_acquire)) {
        return;
    }
    struct sigaction sa = {0};
    sa.sa_sigaction = stack_segv_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_ONSTACK | SA_SIGINFO;
    (void)sigaction(SIGSEGV, &sa, nullptr);
}

#endif

void xo_rt_install_stack_guard(void) {
#ifdef XO_ASAN_ACTIVE
    return;
#else
    int expected = 0;
    if (!atomic_compare_exchange_strong_explicit(&rt_stack_guard_installed, &expected, 1,
                                                 memory_order_acq_rel, memory_order_acquire)) {
        return;
    }
    volatile uintptr_t marker = 0;
    detect_main_stack_bounds((uintptr_t)&marker);
    tls_stack_guard_lo = rt_stack_guard_lo;
    tls_stack_hi = rt_stack_hi;

    stack_t ss = {
        .ss_sp = rt_alt_stack,
        .ss_flags = 0,
        .ss_size = sizeof rt_alt_stack,
    };
    if (sigaltstack(&ss, nullptr) != 0) {
        return;
    }
    install_segv_sigaction();
#endif
}

void *xo_rt_worker_stack_guard_init(void) {
#ifdef XO_ASAN_ACTIVE
    return nullptr;
#else
    void *alt = malloc(XO_ALT_STACK_SIZE);
    if (alt == nullptr) {
        return nullptr;
    }
    stack_t ss = {
        .ss_sp = alt,
        .ss_flags = 0,
        .ss_size = XO_ALT_STACK_SIZE,
    };
    if (sigaltstack(&ss, nullptr) != 0) {
        free(alt);
        return nullptr;
    }
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) == 0) {
        void *stack_addr = nullptr;
        size_t stack_size = 0;
        size_t guard_size = 0;
        if (pthread_attr_getstack(&attr, &stack_addr, &stack_size) == 0 &&
            stack_addr != nullptr && stack_size > 0) {
            (void)pthread_attr_getguardsize(&attr, &guard_size);
            uintptr_t floor_addr = (uintptr_t)stack_addr;
            uintptr_t hi = floor_addr + stack_size;
            uintptr_t slack = guard_size > XO_STACK_GUARD_SLACK ? guard_size : XO_STACK_GUARD_SLACK;
            uintptr_t lo = floor_addr > slack + XO_MIN_NONNULL_ADDR
                               ? floor_addr - slack
                               : XO_MIN_NONNULL_ADDR;
            tls_stack_guard_lo = lo;
            tls_stack_hi = hi;
        }
        pthread_attr_destroy(&attr);
    }
    install_segv_sigaction();
    return alt;
#endif
}

void xo_rt_worker_stack_guard_destroy(void *alt_mem) {
#ifdef XO_ASAN_ACTIVE
    (void)alt_mem;
    return;
#else
    stack_t ss = {.ss_flags = SS_DISABLE};
    (void)sigaltstack(&ss, nullptr);
    tls_stack_guard_lo = 0;
    tls_stack_hi = 0;
    free(alt_mem);
#endif
}

void xo_rt_aot_init(void) {
    xo_rt_install_stack_guard();
    const char *env = getenv("XO_MEM_LIMIT");
    if (env == nullptr || env[0] == '\0') {
        return;
    }
    size_t limit = 0;
    char err[128] = {0};
    if (!xo_rt_parse_mem_limit(env, xo_rt_detect_avail_mem(), &limit, err, sizeof err)) {
        fflush(stdout);
        fprintf(stderr, "xo runtime: invalid XO_MEM_LIMIT '%s': %s\n", env, err);
        fflush(stderr);
        _Exit(2);
    }
    xo_rt_mem_set_limit(limit);
}
