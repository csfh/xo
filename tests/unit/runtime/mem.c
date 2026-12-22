/*
 * tests/unit/runtime/mem.c - Unit tests for runtime memory-limit accounting,
 * limit string parsing, and Linux MemTotal / cgroup v2 parsing helpers.
 */

#define _POSIX_C_SOURCE 200809L

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "test.h"
#include "xo_internal.h"

static void test_parse_mem_limit_valid(void) {
    size_t out = 123;
    char err[128] = {0};
    const uint64_t avail = 8ULL * 1024ULL * 1024ULL * 1024ULL; /* 8 GiB */

    CHECK(xo_rt_parse_mem_limit("0", avail, &out, err, sizeof err) && out == 0);
    CHECK(xo_rt_parse_mem_limit("off", avail, &out, err, sizeof err) && out == 0);
    CHECK(xo_rt_parse_mem_limit("OFF", avail, &out, err, sizeof err) && out == 0);
    CHECK(xo_rt_parse_mem_limit("unlimited", avail, &out, err, sizeof err) && out == 0);
    CHECK(xo_rt_parse_mem_limit("  Unlimited \t", avail, &out, err, sizeof err) && out == 0);

    CHECK(xo_rt_parse_mem_limit("4096", avail, &out, err, sizeof err) && out == 4096);
    CHECK(xo_rt_parse_mem_limit("4096B", avail, &out, err, sizeof err) && out == 4096);
    CHECK(xo_rt_parse_mem_limit("64K", avail, &out, err, sizeof err) && out == 64ULL * 1024ULL);
    CHECK(xo_rt_parse_mem_limit("64KiB", avail, &out, err, sizeof err) && out == 64ULL * 1024ULL);
    CHECK(xo_rt_parse_mem_limit("512M", avail, &out, err, sizeof err) &&
          out == 512ULL * 1024ULL * 1024ULL);
    CHECK(xo_rt_parse_mem_limit("512mib", avail, &out, err, sizeof err) &&
          out == 512ULL * 1024ULL * 1024ULL);
    CHECK(xo_rt_parse_mem_limit("2G", avail, &out, err, sizeof err) &&
          out == 2ULL * 1024ULL * 1024ULL * 1024ULL);
    CHECK(xo_rt_parse_mem_limit("  2 GiB ", avail, &out, err, sizeof err) &&
          out == 2ULL * 1024ULL * 1024ULL * 1024ULL);

    CHECK(xo_rt_parse_mem_limit("50%", avail, &out, err, sizeof err) &&
          out == 4ULL * 1024ULL * 1024ULL * 1024ULL);
    CHECK(xo_rt_parse_mem_limit("1%", 1000, &out, err, sizeof err) && out == 10);
    CHECK(xo_rt_parse_mem_limit("100%", avail, &out, err, sizeof err) && out == (size_t)avail);
}

static void test_parse_mem_limit_invalid(void) {
    size_t out = 0;
    char err[128] = {0};
    const uint64_t avail = 1024ULL * 1024ULL * 1024ULL;

    CHECK(!xo_rt_parse_mem_limit(nullptr, avail, &out, err, sizeof err) && err[0] != '\0');
    err[0] = '\0';
    CHECK(!xo_rt_parse_mem_limit("", avail, &out, err, sizeof err) && err[0] != '\0');
    err[0] = '\0';
    CHECK(!xo_rt_parse_mem_limit("   ", avail, &out, err, sizeof err) && err[0] != '\0');
    err[0] = '\0';
    CHECK(!xo_rt_parse_mem_limit("0%", avail, &out, err, sizeof err) && err[0] != '\0');
    err[0] = '\0';
    CHECK(!xo_rt_parse_mem_limit("101%", avail, &out, err, sizeof err) && err[0] != '\0');
    err[0] = '\0';
    CHECK(!xo_rt_parse_mem_limit("-512M", avail, &out, err, sizeof err) && err[0] != '\0');
    err[0] = '\0';
    CHECK(!xo_rt_parse_mem_limit("512Mx", avail, &out, err, sizeof err) && err[0] != '\0');
    err[0] = '\0';
    CHECK(!xo_rt_parse_mem_limit("nope", avail, &out, err, sizeof err) && err[0] != '\0');
    err[0] = '\0';
    CHECK(!xo_rt_parse_mem_limit("999999999999999G", avail, &out, err, sizeof err) &&
          err[0] != '\0');
}

static void test_meminfo_and_cgroup_parsers(void) {
    uint64_t bytes = 0;
    const char *meminfo =
        "SwapCached:            0 kB\n"
        "MemTotal:       16384000 kB\n"
        "MemFree:         2048000 kB\n";
    CHECK(xo_rt_parse_meminfo_total(meminfo, &bytes));
    CHECK(bytes == 16384000ULL * 1024ULL);
    CHECK(!xo_rt_parse_meminfo_total("MemFree: 100 kB\n", &bytes));

    bool unlim = false;
    CHECK(xo_rt_parse_cgroup_max("max\n", &unlim, &bytes) && unlim);
    CHECK(xo_rt_parse_cgroup_max("536870912\n", &unlim, &bytes) && !unlim && bytes == 536870912ULL);
    CHECK(!xo_rt_parse_cgroup_max("", &unlim, &bytes));
    CHECK(!xo_rt_parse_cgroup_max("0\n", &unlim, &bytes));
    CHECK(!xo_rt_parse_cgroup_max("123abc\n", &unlim, &bytes));

    char path[256] = {0};
    const char *cg = "1:name=systemd:/\n0::/user.slice/user-1000.slice/session-2.scope\n";
    CHECK(xo_rt_parse_cgroup_v2_path(cg, path, sizeof path));
    CHECK(strcmp(path, "/user.slice/user-1000.slice/session-2.scope") == 0);
    CHECK(!xo_rt_parse_cgroup_v2_path("1:cpu:/\n", path, sizeof path));

    const uint64_t mib = 1024ULL * 1024ULL;
    CHECK(xo_rt_clamp_default_mem_limit(16384ULL * mib) == (size_t)(8192ULL * mib));
    CHECK(xo_rt_clamp_default_mem_limit(384ULL * mib) == (size_t)(256ULL * mib));
    CHECK(xo_rt_clamp_default_mem_limit(128ULL * mib) == (size_t)(128ULL * mib));

    CHECK(xo_rt_detect_avail_mem() > 0);
    CHECK(xo_rt_default_run_mem_limit() > 0);
}

static void test_reserve_release_resize_and_peak(void) {
    xo_rt_mem_set_limit(0);
    xo_rt_mem_reset();
    CHECK(xo_rt_mem_live() == 0);
    CHECK(xo_rt_mem_peak() == 0);

    xo_rt_mem_reserve(1000);
    xo_rt_mem_reserve(2000);
    CHECK(xo_rt_mem_live() == 3000);
    CHECK(xo_rt_mem_peak() == 3000);

    xo_rt_mem_release(1500);
    CHECK(xo_rt_mem_live() == 1500);
    CHECK(xo_rt_mem_peak() == 3000);

    xo_rt_mem_resize(1500, 500);
    CHECK(xo_rt_mem_live() == 500);
    CHECK(xo_rt_mem_peak() == 3000);

    xo_rt_mem_resize(500, 2500);
    CHECK(xo_rt_mem_live() == 2500);
    CHECK(xo_rt_mem_peak() == 3000);

    xo_rt_mem_resize(2500, 4500);
    CHECK(xo_rt_mem_live() == 4500);
    CHECK(xo_rt_mem_peak() == 4500);

    xo_rt_mem_set_limit(8192);
    xo_rt_mem_reset();
    CHECK(xo_rt_mem_live() == 0);
    CHECK(xo_rt_mem_peak() == 0);
    CHECK(xo_rt_mem_limit() == 8192);
    xo_rt_mem_set_limit(0);
}

static void custom_list_drop(void *payload) {
    xo_list_t *list = payload;
    xo_list_free_data(list->data);
    list->data = nullptr;
}

static void test_runtime_allocators_live_accounting(void) {
    xo_rt_mem_set_limit(0);
    xo_rt_stats_reset(true);

    /* 1. Region inline fast path charges 0 heap bytes; heap chunks return to 0 on destroy. */
    xo_region_t reg;
    xo_region_init(&reg);
    void *inline_ptr = xo_region_alloc(&reg, 64, 8);
    CHECK(inline_ptr != nullptr);
    CHECK(xo_rt_mem_live() == 0);

    void *chunk_ptr = xo_region_alloc(&reg, 16384, 32);
    CHECK(chunk_ptr != nullptr);
    CHECK(xo_rt_mem_live() >= 16384);
    xo_region_destroy(&reg);
    CHECK(xo_rt_mem_live() == 0);
    CHECK(xo_rt_mem_peak() >= 16384);

    /* 2. RC allocations return to 0 on final release. */
    xo_rt_mem_reset();
    void *rc = xo_rc_alloc(512, 64, nullptr);
    CHECK(rc != nullptr);
    CHECK(xo_rt_mem_live() >= 512);
    xo_rc_retain(rc);
    xo_rc_release(rc);
    CHECK(xo_rt_mem_live() >= 512);
    xo_rc_release(rc);
    CHECK(xo_rt_mem_live() == 0);

    /* 3. RC lists (plain + over-aligned + custom xo_list_free_data drop) return to 0. */
    xo_rt_mem_reset();
    xo_list_t *plain = xo_list_new_rc(4, sizeof(int64_t), alignof(int64_t), nullptr);
    plain->len = 4;
    xo_list_reserve(plain, 128, sizeof(int64_t), alignof(int64_t));
    CHECK(xo_rt_mem_live() >= 128 * sizeof(int64_t));
    xo_rc_release(plain->owner);
    CHECK(xo_rt_mem_live() == 0);

    xo_list_t *over = xo_list_new_rc(2, 64, 64, custom_list_drop);
    over->len = 2;
    memset(over->data, 0x5A, 128);
    xo_list_reserve(over, 32, 64, 64);
    CHECK(xo_rt_mem_live() >= 32 * 64);
    xo_rc_release(over->owner);
    CHECK(xo_rt_mem_live() == 0);

    /* 4. String builder scratch buffers return to 0 on finish and destroy. */
    xo_rt_mem_reset();
    xo_strbuf_t sb;
    xo_strbuf_init(&sb);
    char chunk[256];
    memset(chunk, 'x', sizeof chunk);
    for (int i = 0; i < 8; i++) {
        xo_strbuf_bytes(&sb, chunk, (int64_t)sizeof chunk);
    }
    CHECK(xo_rt_mem_live() >= 2048);
    int64_t out_len = 0;
    char *s = xo_strbuf_finish_rc(&sb, &out_len);
    CHECK(s != nullptr && out_len == 2048);
    xo_rc_release(s);
    CHECK(xo_rt_mem_live() == 0);

    xo_strbuf_init(&sb);
    xo_strbuf_str(&sb, "scratch");
    CHECK(xo_rt_mem_live() > 0);
    xo_strbuf_destroy(&sb);
    CHECK(xo_rt_mem_live() == 0);

    xo_rt_stats_t st = xo_rt_stats_get();
    CHECK(st.peak_bytes > 0);
    xo_rt_stats_reset(false);
}

static void test_limit_breach_and_aot_env_exit(void) {
    fflush(stdout);
    int fds[2];
    REQUIRE(pipe(fds) == 0);
    pid_t pid = fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
        close(fds[0]);
        (void)dup2(fds[1], STDERR_FILENO);
        close(fds[1]);
        xo_rt_mem_reset();
        xo_rt_mem_set_limit(4096);
        (void)xo_rc_alloc(8192, 8, nullptr);
        _Exit(0);
    }
    close(fds[1]);
    char buf[256] = {0};
    ssize_t n = read(fds[0], buf, sizeof buf - 1);
    close(fds[0]);
    int status = 0;
    REQUIRE(waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 1);
    CHECK(n > 0 && strstr(buf, "xo runtime: memory limit exceeded") != nullptr);

    fflush(stdout);
    REQUIRE(pipe(fds) == 0);
    pid = fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
        close(fds[0]);
        (void)dup2(fds[1], STDERR_FILENO);
        close(fds[1]);
        setenv("XO_MEM_LIMIT", "not-a-size", 1);
        xo_rt_aot_init();
        _Exit(0);
    }
    close(fds[1]);
    memset(buf, 0, sizeof buf);
    n = read(fds[0], buf, sizeof buf - 1);
    close(fds[0]);
    status = 0;
    REQUIRE(waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 2);
    CHECK(n > 0 && strstr(buf, "xo runtime: invalid XO_MEM_LIMIT") != nullptr);
}

int main(void) {
    RUN(test_parse_mem_limit_valid);
    RUN(test_parse_mem_limit_invalid);
    RUN(test_meminfo_and_cgroup_parsers);
    RUN(test_reserve_release_resize_and_peak);
    RUN(test_runtime_allocators_live_accounting);
    RUN(test_limit_breach_and_aot_env_exit);
    return test_failures != 0;
}
