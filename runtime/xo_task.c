/*
 * runtime/xo_task.c - Pthread worker pool, task handles, join frames, and
 * shutdown lifecycle for `+` spawn and `-` join tasks.
 *
 * Architecture & invariants
 * -------------------------
 * 1. Two-object lifecycle:
 *    - `xo_task_handle_t` is the user-visible RC payload (1 pointer to
 *      `xo_task_t`). Dropping the last RC reference to a handle marks the task
 *      `detached = true`, records it in `g_failed_detached` if it already
 *      completed with an unjoined/unowned error, and releases the handle's
 *      reference on `xo_task_t`.
 *    - `xo_task_t` is an internal atomically refcounted record shared by:
 *        (a) the user handle (`xo_task_handle_t`),
 *        (b) the worker / inline runner executing the task,
 *        (c) at most one owning `xo_join_frame_t` (if spawned inside a join
 *            block or another task's body), and
 *        (d) `g_failed_detached` if the task is detached and fails unhandled.
 *
 * 2. Bounded FIFO queue & helping (deadlock avoidance):
 *    - Worker pool starts lazily on the first `xo_task_spawn` with
 *      `min(online CPUs, 16)` threads (at least 1).
 *    - Queue capacity is `XO_TASK_QUEUE_CAP` (1024), stored as an intrusive
 *      doubly-linked list under `g_pool_mu` for O(1) push, pop, and steal.
 *    - If the queue is full (or no worker could start), the spawner runs the
 *      new task inline.
 *    - Joining or frame-waiting on a queued task steals it in O(1) and runs it
 *      inline instead of blocking.
 *    - While waiting on a running task, a worker helps run queued tasks before
 *      sleeping on `t->cv`. Other threads only sleep.
 *
 * 3. Per-thread join frames (`tls_top_frame`):
 *    - Tracked dynamically in thread-local storage so helper functions called
 *      inside `- { ... }` attach their spawns to the active join block.
 *    - Every task execution saves, clears, and restores `tls_top_frame` so
 *      spawns inside a task (even when running inline/helping!) never leak into
 *      the caller's join frame.
 *
 * 4. Process exit (`xo_task_shutdown`):
 *    - Waits until `g_active_tasks == 0` (helping drain any queued tasks),
 *      stops and joins all worker threads, prints failed detached tasks in
 *      completion order (`complete_seq`) when `exit_code == 0`, and resets pool
 *      state so subsequent in-process JIT runs start cleanly.
 */

#define _GNU_SOURCE

#include "xo_internal.h"

#include <pthread.h>
#include <setjmp.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef CLOSE_RANGE_UNSHARE
#include <linux/close_range.h>
#endif

static constexpr uint32_t XO_TASK_MAX_WORKERS = 16;
static constexpr size_t XO_TASK_QUEUE_CAP = 1024;
static constexpr size_t XO_TASK_INLINE_VAL_CAP = 64;

enum : uint8_t {
    TASK_STATE_QUEUED = 0,
    TASK_STATE_RUNNING = 1,
    TASK_STATE_DONE = 2,
};

/* Matches LLVM ABI layout of `str`: `{ ptr data, i64 len, ptr owner }`. */
typedef struct xo_str_val_t {
    const char *ptr;
    int64_t len;
    void *owner;
} xo_str_val_t;

static_assert(sizeof(xo_str_val_t) == 3 * sizeof(void *),
              "xo_str_val_t ABI layout mismatch with llvmgen str type");

struct xo_task_t {
    _Atomic(size_t) refs;
    xo_task_runner_fn runner;
    void *env;

    /* Intrusive FIFO queue links (protected by `g_pool_mu`). */
    xo_task_t *q_prev;
    xo_task_t *q_next;
    bool in_queue;

    /* Lifecycle state (protected by `g_pool_mu`). */
    uint8_t state;
    uint8_t outcome;
    bool joined;
    bool detached;
    bool owned_by_frame;
    bool in_failed_detached;
    bool aborted;
    uint64_t complete_seq;
    pthread_cond_t cv;

    /* Stored outcome value (ok payload or leaf error payload). */
    void *val_ptr;
    size_t val_size;
    uint64_t err_hash;
    void (*val_drop_fn)(void *val_ptr);

    /* Formatted error text (for detached exit reporting and child `task failed: ...`). */
    char *err_fmt;
    size_t err_fmt_len;
    uint8_t err_is_str;

    alignas(max_align_t) uint8_t inline_val[XO_TASK_INLINE_VAL_CAP];
};

typedef struct xo_task_handle_t {
    xo_task_t *task;
} xo_task_handle_t;

typedef struct xo_failed_list_t {
    xo_task_t **items;
    size_t len;
    size_t cap;
} xo_failed_list_t;

/* Global pool state protected by `g_pool_mu`. */
static pthread_mutex_t g_pool_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_pool_cv = PTHREAD_COND_INITIALIZER;
static pthread_cond_t g_pool_done_cv = PTHREAD_COND_INITIALIZER;
static bool g_pool_started = false;
static bool g_pool_stopping = false;
static uint32_t g_nworkers = 0;
static uint32_t g_max_workers = XO_TASK_MAX_WORKERS;
static pthread_t g_workers[XO_TASK_MAX_WORKERS];
static xo_task_t *g_q_head = nullptr;
static xo_task_t *g_q_tail = nullptr;
static size_t g_q_len = 0;
static size_t g_active_tasks = 0;
static uint64_t g_complete_seq = 0;
static xo_failed_list_t g_failed_detached = {0};

/* Per-thread stack of active join-block frames. */
static _Thread_local xo_join_frame_t *tls_top_frame = nullptr;

/*
 * Per-worker unwind target for `xo run --watch` SIGINT/SIGTERM stop requests.
 * Stored as a stack-chained pointer so nested helping inside a worker stays
 * re-entrant. When `xo_rt_request_stop()` fires, a worker calling
 * `xo_sleep_ms()` jumps back to `execute_task()` instead of looping forever
 * so `xo_task_shutdown()` can join every worker cleanly.
 */
static _Thread_local bool tls_is_worker = false;
static _Thread_local sigjmp_buf *tls_worker_jmp = nullptr;

static void worker_stop_hook(void) {
    if (tls_worker_jmp != nullptr) {
        siglongjmp(*tls_worker_jmp, 1);
    }
}

static void task_ref(xo_task_t *t) {
    atomic_fetch_add_explicit(&t->refs, 1, memory_order_relaxed);
}

static void task_unref(xo_task_t *t) {
    if (t == nullptr) {
        return;
    }
    if (atomic_fetch_sub_explicit(&t->refs, 1, memory_order_acq_rel) == 1) {
        if (t->val_drop_fn != nullptr && t->val_ptr != nullptr) {
            t->val_drop_fn(t->val_ptr);
        }
        if (t->val_ptr != nullptr && t->val_ptr != t->inline_val) {
            free(t->val_ptr);
        }
        free(t->err_fmt);
        pthread_cond_destroy(&t->cv);
        free(t);
    }
}

static void xo_task_drop_str(void *p) {
    xo_str_val_t *sv = p;
    if (sv->owner != nullptr) {
        xo_rc_release(sv->owner);
    }
}

static void record_failed_detached_locked(xo_task_t *t) {
    if (t->in_failed_detached) {
        return;
    }
    if (g_failed_detached.len == g_failed_detached.cap) {
        size_t new_cap = g_failed_detached.cap > 0 ? g_failed_detached.cap * 2 : 16;
        xo_task_t **grown = realloc(g_failed_detached.items, new_cap * sizeof *grown);
        if (grown == nullptr) {
            xo_rt_fatal("out of memory recording detached task failure");
        }
        g_failed_detached.items = grown;
        g_failed_detached.cap = new_cap;
    }
    t->in_failed_detached = true;
    task_ref(t);
    g_failed_detached.items[g_failed_detached.len++] = t;
}

static void queue_push_tail_locked(xo_task_t *t) {
    t->q_prev = g_q_tail;
    t->q_next = nullptr;
    if (g_q_tail != nullptr) {
        g_q_tail->q_next = t;
    } else {
        g_q_head = t;
    }
    g_q_tail = t;
    t->in_queue = true;
    g_q_len++;
}

static void queue_remove_locked(xo_task_t *t) {
    if (!t->in_queue) {
        return;
    }
    if (t->q_prev != nullptr) {
        t->q_prev->q_next = t->q_next;
    } else {
        g_q_head = t->q_next;
    }
    if (t->q_next != nullptr) {
        t->q_next->q_prev = t->q_prev;
    } else {
        g_q_tail = t->q_prev;
    }
    t->q_prev = nullptr;
    t->q_next = nullptr;
    t->in_queue = false;
    g_q_len--;
}

static xo_task_t *queue_pop_head_locked(void) {
    xo_task_t *t = g_q_head;
    if (t != nullptr) {
        queue_remove_locked(t);
    }
    return t;
}

static void execute_task(xo_task_t *t) {
    /*
     * Isolate the task's join-block stack from the caller's thread (critical
     * when running inline because the queue was full or when helping).
     */
    xo_join_frame_t *volatile saved_frame = tls_top_frame;
    tls_top_frame = nullptr;
    xo_held_t *volatile saved_held = xo_out_switch(nullptr);
    bool volatile aborted = false;

    if (tls_is_worker) {
        sigjmp_buf *volatile saved_jmp = tls_worker_jmp;
        sigjmp_buf jmp;
        tls_worker_jmp = &jmp;
        xo_rt_set_stop_hook(worker_stop_hook);
        if (sigsetjmp(jmp, 0) == 0) {
            t->runner(t, t->env);
        } else {
            aborted = true;
        }
        tls_worker_jmp = saved_jmp;
        xo_rt_set_stop_hook(saved_jmp != nullptr ? worker_stop_hook : nullptr);
    } else {
        t->runner(t, t->env);
    }

    tls_top_frame = saved_frame;
    (void)xo_out_switch(saved_held);

    /* Release the captured environment before signaling waiters so memory is
     * deterministically reclaimed by the time a join returns. */
    if (t->env != nullptr) {
        void *env = t->env;
        t->env = nullptr;
        xo_rc_release(env);
    }

    pthread_mutex_lock(&g_pool_mu);
    t->aborted = aborted;
    t->state = TASK_STATE_DONE;
    t->complete_seq = ++g_complete_seq;
    if (!aborted && t->outcome == XO_TASK_ERR && t->detached && !t->joined && !t->owned_by_frame) {
        record_failed_detached_locked(t);
    }
    g_active_tasks--;
    if (g_active_tasks == 0) {
        pthread_cond_broadcast(&g_pool_done_cv);
    }
    pthread_cond_broadcast(&t->cv);
    pthread_mutex_unlock(&g_pool_mu);

    task_unref(t);
}

static void *worker_main(void *arg) {
    (void)arg;
    tls_is_worker = true;
    /* Threads that open many files wait for each other in the kernel when they
     * share a table of file descriptors. No runtime call gives one to another
     * thread, so a worker takes a table of its own, with only the standard
     * streams in it. Kernels without this call leave the shared one. */
    (void)close_range(3, ~0U, CLOSE_RANGE_UNSHARE);
    void *alt_stack = xo_rt_worker_stack_guard_init();

    pthread_mutex_lock(&g_pool_mu);
    for (;;) {
        while (g_q_head == nullptr && !g_pool_stopping) {
            pthread_cond_wait(&g_pool_cv, &g_pool_mu);
        }
        if (g_q_head == nullptr && g_pool_stopping) {
            break;
        }
        xo_task_t *t = queue_pop_head_locked();
        t->state = TASK_STATE_RUNNING;
        pthread_mutex_unlock(&g_pool_mu);

        execute_task(t);

        pthread_mutex_lock(&g_pool_mu);
    }
    pthread_mutex_unlock(&g_pool_mu);

    xo_rt_worker_stack_guard_destroy(alt_stack);
    xo_rt_mem_share(false);
    xo_heap_leave();
    return nullptr;
}

static void ensure_pool_started_locked(void) {
    if (g_pool_started || g_pool_stopping) {
        return;
    }
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    uint32_t want = 1;
    if (ncpu > 1) {
        want = ncpu > (long)g_max_workers ? g_max_workers : (uint32_t)ncpu;
    }
    g_pool_started = true;
    g_nworkers = 0;
    xo_rt_mem_share(true);
    for (uint32_t i = 0; i < want; i++) {
        if (pthread_create(&g_workers[g_nworkers], nullptr, worker_main, nullptr) == 0) {
            g_nworkers++;
        }
    }
}

/*
 * Waits until `t->state == TASK_STATE_DONE`. Must be entered with `g_pool_mu`
 * locked and returns with `g_pool_mu` locked. Caller must hold a ref on `t`.
 */
static void wait_for_task_locked(xo_task_t *t) {
    while (t->state != TASK_STATE_DONE) {
        if (t->state == TASK_STATE_QUEUED && t->in_queue) {
            /* Steal and run the target task directly instead of blocking. */
            queue_remove_locked(t);
            t->state = TASK_STATE_RUNNING;
            pthread_mutex_unlock(&g_pool_mu);
            execute_task(t);
            pthread_mutex_lock(&g_pool_mu);
            break;
        }
        if (g_q_head != nullptr && (tls_is_worker || g_nworkers == 0)) {
            /* A worker runs other tasks while it waits, or all of them could wait
             * for tasks that nobody runs. Other threads leave them to the workers
             * and go on as soon as theirs is done. */
            xo_task_t *help = queue_pop_head_locked();
            help->state = TASK_STATE_RUNNING;
            pthread_mutex_unlock(&g_pool_mu);
            execute_task(help);
            pthread_mutex_lock(&g_pool_mu);
            continue;
        }
        pthread_cond_wait(&t->cv, &g_pool_mu);
    }
}

static void xo_task_handle_drop(void *payload) {
    xo_task_handle_t *h = payload;
    xo_task_t *t = h->task;
    if (t == nullptr) {
        return;
    }
    h->task = nullptr;

    pthread_mutex_lock(&g_pool_mu);
    t->detached = true;
    if (t->state == TASK_STATE_DONE && t->outcome == XO_TASK_ERR &&
        !t->joined && !t->owned_by_frame) {
        record_failed_detached_locked(t);
    }
    pthread_mutex_unlock(&g_pool_mu);

    task_unref(t);
}

static void frame_push_task(xo_join_frame_t *frame, xo_task_t *t) {
    if (frame->len == frame->cap) {
        size_t new_cap = frame->cap > 0 ? frame->cap * 2 : 16;
        xo_task_t **next = nullptr;
        if (frame->tasks == frame->inline_tasks) {
            next = malloc(new_cap * sizeof *next);
            if (next != nullptr && frame->len > 0) {
                memcpy(next, frame->inline_tasks, frame->len * sizeof *next);
            }
        } else {
            next = realloc(frame->tasks, new_cap * sizeof *next);
        }
        if (next == nullptr) {
            xo_rt_fatal("out of memory growing join block frame");
        }
        frame->tasks = next;
        frame->cap = new_cap;
    }
    frame->tasks[frame->len++] = t;
}

void *xo_task_spawn(xo_task_runner_fn runner, void *env) {
    if (runner == nullptr) {
        xo_rt_fatal("xo_task_spawn called with NULL runner");
    }
    xo_task_t *t = calloc(1, sizeof *t);
    if (t == nullptr) {
        xo_rt_fatal("out of memory allocating task");
    }
    /* Initial refs: 1 for the returned handle, 1 for the runner/worker. */
    atomic_init(&t->refs, 2);
    t->runner = runner;
    t->env = env;
    t->state = TASK_STATE_QUEUED;
    t->outcome = XO_TASK_OK;
    if (pthread_cond_init(&t->cv, nullptr) != 0) {
        free(t);
        xo_rt_fatal("failed to initialize task condition variable");
    }

    xo_task_handle_t *h = xo_rc_alloc(sizeof *h, alignof(xo_task_handle_t), xo_task_handle_drop);
    h->task = t;

    if (tls_top_frame != nullptr) {
        t->owned_by_frame = true;
        task_ref(t);
        frame_push_task(tls_top_frame, t);
    }

    pthread_mutex_lock(&g_pool_mu);
    ensure_pool_started_locked();
    g_active_tasks++;
    if (g_nworkers > 0 && g_q_len < XO_TASK_QUEUE_CAP && !g_pool_stopping) {
        queue_push_tail_locked(t);
        pthread_cond_signal(&g_pool_cv);
        pthread_mutex_unlock(&g_pool_mu);
    } else {
        /* Bounded queue is full (or no worker available): run inline immediately. */
        t->state = TASK_STATE_RUNNING;
        pthread_mutex_unlock(&g_pool_mu);
        execute_task(t);
    }

    return h;
}

static void store_task_value(xo_task_t *t, const void *val, size_t val_size,
                             void (*drop_fn)(void *val_ptr)) {
    t->val_size = val_size;
    t->val_drop_fn = drop_fn;
    if (val_size == 0 || val == nullptr) {
        t->val_ptr = nullptr;
        return;
    }
    if (val_size <= XO_TASK_INLINE_VAL_CAP) {
        t->val_ptr = t->inline_val;
    } else {
        t->val_ptr = malloc(val_size);
        if (t->val_ptr == nullptr) {
            xo_rt_fatal("out of memory storing task result");
        }
    }
    memcpy(t->val_ptr, val, val_size);
}

void xo_task_complete_ok(xo_task_t *task, const void *val, size_t val_size,
                         void (*drop_fn)(void *val_ptr)) {
    task->outcome = XO_TASK_OK;
    task->err_hash = 0;
    store_task_value(task, val, val_size, drop_fn);
}

void xo_task_complete_err(xo_task_t *task, const void *val, size_t val_size,
                          uint64_t err_hash, void (*drop_fn)(void *val_ptr),
                          xo_strbuf_t *fmt_sb, uint8_t is_str) {
    task->outcome = XO_TASK_ERR;
    task->err_hash = err_hash;
    task->err_is_str = is_str;
    store_task_value(task, val, val_size, drop_fn);
    if (fmt_sb != nullptr) {
        if (fmt_sb->data != nullptr && fmt_sb->len > 0) {
            task->err_fmt = malloc(fmt_sb->len + 1);
            if (task->err_fmt == nullptr) {
                xo_strbuf_destroy(fmt_sb);
                xo_rt_fatal("out of memory storing task error message");
            }
            memcpy(task->err_fmt, fmt_sb->data, fmt_sb->len);
            task->err_fmt[fmt_sb->len] = '\0';
            task->err_fmt_len = fmt_sb->len;
        }
        xo_strbuf_destroy(fmt_sb);
    }
}

uint8_t xo_task_join(void *handle_payload, void *out_buf, size_t out_cap,
                     uint64_t *out_err_hash) {
    if (handle_payload == nullptr) {
        xo_rt_fatal("join called on NULL task handle");
    }
    xo_task_handle_t *h = handle_payload;
    xo_task_t *t = h->task;
    if (t == nullptr) {
        xo_rt_fatal("join called on empty task handle");
    }

    /* Hold a temporary ref in case another handle reference drops concurrently. */
    task_ref(t);
    pthread_mutex_lock(&g_pool_mu);
    if (t->joined) {
        pthread_mutex_unlock(&g_pool_mu);
        xo_rt_fatal("task joined twice");
    }
    t->joined = true;
    wait_for_task_locked(t);

    /*
     * If `xo run --watch` interrupted the worker via `worker_stop_hook`, no
     * return payload was written. Unwind the joiner via its own stop hook
     * instead of returning and letting LLVM load an uninitialized join buffer.
     */
    if (t->aborted) {
        pthread_mutex_unlock(&g_pool_mu);
        task_unref(t);
        xo_rt_check_stop();
        _Exit(0);
    }

    uint8_t outcome = t->outcome;
    if (t->val_size > 0 && t->val_ptr != nullptr) {
        if (out_buf == nullptr || t->val_size > out_cap) {
            pthread_mutex_unlock(&g_pool_mu);
            xo_rt_fatal("task join output buffer too small");
        }
        memcpy(out_buf, t->val_ptr, t->val_size);
        /* Ownership of the value (including any RC references) transfers to the joiner. */
        t->val_drop_fn = nullptr;
    }
    if (out_err_hash != nullptr) {
        *out_err_hash = t->err_hash;
    }
    pthread_mutex_unlock(&g_pool_mu);

    task_unref(t);
    return outcome;
}

/* Runs tasks on at most `n` threads. Without effect once a task was started. */
void xo_os_limit_threads(int64_t n) {
    pthread_mutex_lock(&g_pool_mu);
    g_max_workers = n < 1 ? 1 : n > XO_TASK_MAX_WORKERS ? XO_TASK_MAX_WORKERS : (uint32_t)n;
    pthread_mutex_unlock(&g_pool_mu);
}

void xo_task_frame_enter(xo_join_frame_t *frame) {
    frame->prev = tls_top_frame;
    frame->tasks = frame->inline_tasks;
    frame->len = 0;
    frame->cap = sizeof(frame->inline_tasks) / sizeof(frame->inline_tasks[0]);
    tls_top_frame = frame;
}

static xo_task_t *frame_drain(xo_join_frame_t *frame, bool want_err) {
    tls_top_frame = frame->prev;
    xo_task_t *first_err = nullptr;

    /* Wait for owned tasks in spawn order; first failed unjoined task wins. */
    for (size_t i = 0; i < frame->len; i++) {
        xo_task_t *child = frame->tasks[i];
        pthread_mutex_lock(&g_pool_mu);
        if (child->joined) {
            pthread_mutex_unlock(&g_pool_mu);
            task_unref(child);
            continue;
        }
        wait_for_task_locked(child);
        if (want_err && first_err == nullptr &&
            child->outcome == XO_TASK_ERR && !child->joined) {
            child->joined = true;
            first_err = child;
            pthread_mutex_unlock(&g_pool_mu);
            continue;
        }
        pthread_mutex_unlock(&g_pool_mu);
        task_unref(child);
    }

    if (frame->tasks != frame->inline_tasks) {
        free(frame->tasks);
    }
    frame->tasks = nullptr;
    frame->len = 0;
    frame->cap = 0;
    return first_err;
}

uint8_t xo_task_frame_exit(xo_join_frame_t *frame, void *out_buf, size_t out_cap,
                           uint64_t *out_err_hash) {
    xo_task_t *first_err = frame_drain(frame, true);
    if (xo_rt_stop_requested()) {
        if (first_err != nullptr) {
            task_unref(first_err);
        }
        xo_rt_check_stop();
    }
    if (first_err == nullptr) {
        return 0;
    }
    if (first_err->val_size > 0 && first_err->val_ptr != nullptr) {
        if (out_buf == nullptr || first_err->val_size > out_cap) {
            xo_rt_fatal("join block output buffer too small");
        }
        memcpy(out_buf, first_err->val_ptr, first_err->val_size);
        first_err->val_drop_fn = nullptr;
    }
    if (out_err_hash != nullptr) {
        *out_err_hash = first_err->err_hash;
    }
    task_unref(first_err);
    return 1;
}

void xo_task_frame_exit_discard(xo_join_frame_t *frame) {
    (void)frame_drain(frame, false);
}

uint8_t xo_task_frame_exit_task(xo_join_frame_t *frame, xo_task_t *parent_task) {
    xo_task_t *first_err = frame_drain(frame, true);
    if (first_err == nullptr) {
        return 0;
    }

    /*
     * Build `str` `"task failed: <formatted child error>"`, formatting the
     * child's error the way values print inside shapes (quoting top-level str).
     */
    xo_strbuf_t sb;
    xo_strbuf_init(&sb);
    xo_strbuf_str(&sb, "task failed: ");
    if (first_err->err_is_str) {
        xo_strbuf_str_quoted(&sb, first_err->err_fmt != nullptr ? first_err->err_fmt : "",
                             (int64_t)first_err->err_fmt_len);
    } else if (first_err->err_fmt != nullptr && first_err->err_fmt_len > 0) {
        xo_strbuf_bytes(&sb, first_err->err_fmt, (int64_t)first_err->err_fmt_len);
    } else {
        xo_strbuf_str(&sb, "unit");
    }

    /* Copy formatted text for parent's own `err_fmt` before finishing into RC str. */
    xo_strbuf_t fmt_copy;
    xo_strbuf_init(&fmt_copy);
    if (sb.data != nullptr && sb.len > 0) {
        xo_strbuf_bytes(&fmt_copy, sb.data, (int64_t)sb.len);
    }

    int64_t rc_len = 0;
    char *rc_ptr = xo_strbuf_finish_rc(&sb, &rc_len);
    xo_str_val_t sv = {.ptr = rc_ptr, .len = rc_len, .owner = rc_ptr};
    xo_task_complete_err(parent_task, &sv, sizeof sv, XO_TYPE_HASH_STR,
                         xo_task_drop_str, &fmt_copy, 1);

    task_unref(first_err);
    return 1;
}

static int cmp_task_seq(const void *a, const void *b) {
    const xo_task_t *ta = *(const xo_task_t *const *)a;
    const xo_task_t *tb = *(const xo_task_t *const *)b;
    if (ta->complete_seq < tb->complete_seq) {
        return -1;
    }
    if (ta->complete_seq > tb->complete_seq) {
        return 1;
    }
    return 0;
}

int xo_task_shutdown(int exit_code) {
    pthread_t to_join[XO_TASK_MAX_WORKERS];
    uint32_t njoin = 0;

    pthread_mutex_lock(&g_pool_mu);
    if (!g_pool_started && g_active_tasks == 0 && g_failed_detached.len == 0) {
        pthread_mutex_unlock(&g_pool_mu);
        return exit_code;
    }
    while (g_active_tasks > 0) {
        if (g_q_head != nullptr) {
            xo_task_t *help = queue_pop_head_locked();
            help->state = TASK_STATE_RUNNING;
            pthread_mutex_unlock(&g_pool_mu);
            execute_task(help);
            pthread_mutex_lock(&g_pool_mu);
            continue;
        }
        pthread_cond_wait(&g_pool_done_cv, &g_pool_mu);
    }
    g_pool_stopping = true;
    pthread_cond_broadcast(&g_pool_cv);
    njoin = g_nworkers;
    for (uint32_t i = 0; i < njoin; i++) {
        to_join[i] = g_workers[i];
    }
    g_nworkers = 0;
    g_pool_started = false;
    pthread_mutex_unlock(&g_pool_mu);

    for (uint32_t i = 0; i < njoin; i++) {
        (void)pthread_join(to_join[i], nullptr);
    }
    xo_rt_mem_share(false);

    /* Take ownership of failed detached tasks and reset pool state for future runs. */
    pthread_mutex_lock(&g_pool_mu);
    xo_failed_list_t failed = g_failed_detached;
    g_failed_detached = (xo_failed_list_t){0};
    g_pool_stopping = false;
    pthread_mutex_unlock(&g_pool_mu);

    bool had_detached_err = failed.len > 0;
    if (had_detached_err) {
        if (exit_code == 0) {
            if (failed.len > 1) {
                qsort(failed.items, failed.len, sizeof *failed.items, cmp_task_seq);
            }
            xo_print_lock();
            fflush(stdout);
            for (size_t i = 0; i < failed.len; i++) {
                const xo_task_t *t = failed.items[i];
                fprintf(stderr, "xo runtime: unhandled error in detached task: %.*s\n",
                        (int)t->err_fmt_len, t->err_fmt != nullptr ? t->err_fmt : "");
            }
            fflush(stderr);
            xo_print_unlock();
            exit_code = 1;
        }
        for (size_t i = 0; i < failed.len; i++) {
            task_unref(failed.items[i]);
        }
        free(failed.items);
    }

    return exit_code;
}
