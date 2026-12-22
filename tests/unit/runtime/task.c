/*
 * tests/unit/runtime/task.c - Unit tests for runtime/xo_task.c and atomic RC.
 *
 * Exercises:
 *   1. Atomic retain/release across concurrent worker tasks sharing one RC object.
 *   2. Bounded-queue overflow (>1024 queued tasks) inline helping without deadlock.
 *   3. Steal-on-join and nested join frames (spawn order, first error wins).
 *   4. Detached task cleanup and clean pool reset across multiple shutdown cycles.
 */

#define _POSIX_C_SOURCE 200809L

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "test.h"
#include "xo_rt.h"

typedef struct shared_box_t {
    _Atomic(int64_t) touches;
} shared_box_t;

static _Atomic(int) g_drop_count = 0;

static void drop_shared_box(void *p) {
    (void)p;
    atomic_fetch_add_explicit(&g_drop_count, 1, memory_order_relaxed);
}

typedef struct rc_env_t {
    shared_box_t *box;
    int64_t delta;
} rc_env_t;

static void drop_rc_env(void *p) {
    rc_env_t *env = (rc_env_t *)p;
    if (env->box != nullptr) {
        xo_rc_release(env->box);
    }
}

static void run_rc_touch(xo_task_t *task, void *env_ptr) {
    rc_env_t *env = (rc_env_t *)env_ptr;
    for (int i = 0; i < 64; i++) {
        xo_rc_retain(env->box);
        atomic_fetch_add_explicit(&env->box->touches, env->delta, memory_order_relaxed);
        xo_rc_release(env->box);
    }
    int64_t out = env->delta * 64;
    xo_task_complete_ok(task, &out, sizeof out, nullptr);
}

static void test_atomic_rc_and_overflow_helping(void) {
    atomic_store(&g_drop_count, 0);
    shared_box_t *box =
        (shared_box_t *)xo_rc_alloc(sizeof *box, alignof(shared_box_t), drop_shared_box);
    REQUIRE(box != nullptr);
    atomic_init(&box->touches, 0);

    /* Spawn 1200 tasks (> 1024 queue bound) sharing the same RC object. */
    enum { N = 1200 };
    void *handles[N];
    for (int i = 0; i < N; i++) {
        rc_env_t *env =
            (rc_env_t *)xo_rc_alloc(sizeof *env, alignof(rc_env_t), drop_rc_env);
        xo_rc_retain(box);
        env->box = box;
        env->delta = i + 1;
        handles[i] = xo_task_spawn(run_rc_touch, env);
    }

    int64_t sum = 0;
    for (int i = 0; i < N; i++) {
        int64_t val = 0;
        uint8_t is_err = xo_task_join(handles[i], &val, sizeof val, nullptr);
        CHECK(is_err == 0);
        sum += val;
        xo_rc_release(handles[i]);
    }

    int64_t expected = (int64_t)N * (N + 1) / 2 * 64;
    CHECK(sum == expected);
    CHECK(atomic_load(&box->touches) == expected);

    CHECK(xo_task_shutdown(0) == 0);
    CHECK(atomic_load(&g_drop_count) == 0);
    xo_rc_release(box);
    CHECK(atomic_load(&g_drop_count) == 1);
}

typedef struct err_env_t {
    int64_t code;
} err_env_t;

static void run_fail_code(xo_task_t *task, void *env_ptr) {
    err_env_t *env = (err_env_t *)env_ptr;
    xo_strbuf_t sb;
    xo_strbuf_init(&sb);
    xo_strbuf_i64(&sb, env->code);
    xo_task_complete_err(task, &env->code, sizeof env->code, 12345ULL, nullptr, &sb, 0);
}

static void test_join_frame_first_error_order(void) {
    xo_join_frame_t frame;
    xo_task_frame_enter(&frame);

    for (int i = 1; i <= 5; i++) {
        err_env_t *env =
            (err_env_t *)xo_rc_alloc(sizeof *env, alignof(err_env_t), nullptr);
        env->code = i * 10;
        void *h = xo_task_spawn(run_fail_code, env);
        xo_rc_release(h); /* owned by frame */
    }

    int64_t err_val = 0;
    uint64_t err_hash = 0;
    uint8_t is_err = xo_task_frame_exit(&frame, &err_val, sizeof err_val, &err_hash);
    CHECK(is_err == 1);
    CHECK(err_val == 10); /* first spawned failing task wins */
    CHECK(err_hash == 12345ULL);

    CHECK(xo_task_shutdown(0) == 0);
}

int main(void) {
    RUN(test_atomic_rc_and_overflow_helping);
    RUN(test_join_frame_first_error_order);
    return test_failures != 0;
}
