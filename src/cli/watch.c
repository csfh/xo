/*
 * cli/watch.c - `xo run --watch` live-reload thread (Linux inotify + stat
 * debounce) and signal handling.
 */

#include "cli/internal.h"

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
#include <time.h>
#include <unistd.h>

#include "llvmgen/hotswap.h"
#include "xo_rt.h"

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

int xo_cli_cmd_run_watch(const char *src_path, bool use_cache) {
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
    xo_rt_mem_reset();
    if (sigsetjmp(watch_stop_jmp, 0) == 0) {
        xo_rt_set_stop_hook(watch_stop_unwind);
        ok = xo_hotswap_run_main(hs, &exit_code, run_err, sizeof run_err);
        xo_rt_set_stop_hook(nullptr);
    } else {
        /* Clean shutdown triggered by SIGINT/SIGTERM during `time.sleep_ms()`. */
        fflush(stdout);
        exit_code = 0;
    }
    /* Wait for detached/running tasks before releasing JIT memory. */
    exit_code = xo_task_shutdown(exit_code);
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

