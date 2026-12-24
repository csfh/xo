/*
 * tests/unit/runtime/sys.c - Unit tests for runtime/xo_sys.c.
 */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "test.h"
#include "xo_rt.h"

static bool is_str(xo_str_t s, const char *want) {
    return s.len == (int64_t)strlen(want) && memcmp(s.ptr, want, strlen(want)) == 0;
}

static uint8_t read_file(const char *path, int64_t max, xo_str_t *out) {
    return xo_fs_read(path, (int64_t)strlen(path), max, out);
}

static void test_args(void) {
    char *argv[] = {"prog", "a", "b c", nullptr};
    xo_rt_set_main_args(3, argv);
    xo_list_t *args = xo_os_args(nullptr);
    REQUIRE(args != nullptr);
    REQUIRE(args->len == 2);
    const xo_str_t *items = args->data;
    CHECK(is_str(items[0], "a"));
    CHECK(is_str(items[1], "b c"));
    for (int64_t i = 0; i < args->len; i++) {
        xo_rc_release(items[i].owner);
    }
    xo_rc_release(args->owner);
    xo_rt_set_args(0, nullptr);
    args = xo_os_args(nullptr);
    REQUIRE(args != nullptr);
    CHECK(args->len == 0);
    xo_rc_release(args->owner);
}

static void test_read_limits_and_errors(void) {
    char path[] = "/tmp/xo_sys_XXXXXX";
    int fd = mkstemp(path);
    REQUIRE(fd >= 0);
    REQUIRE(write(fd, "ab\0cd", 5) == 5);
    close(fd);

    xo_str_t s = {0};
    CHECK(read_file(path, -1, &s) == 1);
    CHECK(s.len == 5 && memcmp(s.ptr, "ab\0cd", 5) == 0);
    xo_rc_release(s.owner);
    CHECK(read_file(path, 2, &s) == 1);
    CHECK(is_str(s, "ab"));
    xo_rc_release(s.owner);
    CHECK(read_file(path, 0, &s) == 1);
    CHECK(s.len == 0);
    xo_rc_release(s.owner);
    CHECK(xo_fs_kind(path, (int64_t)strlen(path)) == 1);

    unlink(path);
    CHECK(read_file(path, -1, &s) == 0);
    CHECK(is_str(s, "No such file or directory (os error 2)"));
    xo_rc_release(s.owner);
    /* A path holding NUL names nothing: it is not cut short. */
    CHECK(xo_fs_read("/tmp\0x", 6, -1, &s) == 0);
    xo_rc_release(s.owner);
    CHECK(xo_fs_kind("/tmp\0x", 6) == 0);
    CHECK(xo_fs_kind("/tmp", 4) == 2);
}

static void test_kinds(void) {
    char dir[] = "/tmp/xo_sys_XXXXXX";
    REQUIRE(mkdtemp(dir) != nullptr);
    char path[64];
    snprintf(path, sizeof path, "%s/pipe", dir);
    REQUIRE(mkfifo(path, 0600) == 0);
    CHECK(xo_fs_kind(path, (int64_t)strlen(path)) == 4);
    CHECK(xo_fs_kind("/dev/null", 9) == 5);

    xo_list_t *list = nullptr;
    xo_str_t err = {0};
    REQUIRE(xo_fs_list(dir, (int64_t)strlen(dir), nullptr, &list, &err) == 1);
    REQUIRE(list->len == 1);
    const xo_str_t *items = list->data;
    CHECK(is_str(items[0], "pipe4"));
    xo_rc_release(items[0].owner);
    xo_rc_release(list->owner);
    unlink(path);
    rmdir(dir);
}

/* What comes from stdin or a program has no size to go by. */
static void test_long_input(void) {
    static constexpr int64_t SIZE = 200000;
    static char bytes[SIZE];
    FILE *f = tmpfile();
    REQUIRE(f != nullptr && fwrite(bytes, 1, sizeof bytes, f) == sizeof bytes && fflush(f) == 0);
    int old = dup(STDIN_FILENO);
    REQUIRE(lseek(fileno(f), 0, SEEK_SET) == 0 && dup2(fileno(f), STDIN_FILENO) >= 0);
    xo_str_t text = {0};
    CHECK(xo_io_read(&text) == 1 && text.len == SIZE);
    xo_rc_release(text.owner);
    if (old >= 0) {
        (void)dup2(old, STDIN_FILENO);
        (void)close(old);
    }
    (void)fclose(f);
    static const char command[] = "head\0-c\000200000\0/dev/zero";
    CHECK(xo_os_run(command, sizeof command - 1, "", 0, &text) == 1 && text.len == SIZE);
    xo_rc_release(text.owner);
}

static void test_find_and_count(void) {
    const char *t = "abcabc";
    CHECK(xo_str_find(t, 6, "ca", 2, 0) == 2);
    CHECK(xo_str_find(t, 6, "abc", 3, 1) == 3);
    CHECK(xo_str_find(t, 6, "abc", 3, 4) == -1);
    CHECK(xo_str_find(t, 6, "", 0, 6) == 6);
    CHECK(xo_str_find(t, 6, "a", 1, 7) == -1);
    CHECK(xo_str_find_byte(t, 6, 'c', 3) == 5);
    CHECK(xo_str_find_byte(t, 6, 'c', 6) == -1);
    CHECK(xo_str_find_byte(t, 6, 'a', -4) == 0);
    CHECK(xo_str_find_last_byte(t, 6, 'a', 3) == 0);
    CHECK(xo_str_find_last_byte(t, 6, 'a', 100) == 3);
    CHECK(xo_str_find_last_byte(t, 6, 'c', 2) == -1);
    CHECK(xo_str_find_last_byte(t, 6, 'a', -1) == -1);
    CHECK(xo_str_count_byte(t, 6, 'b', 0, 6) == 2);
    CHECK(xo_str_count_byte(t, 6, 'b', 2, 100) == 1);
    CHECK(xo_str_count_byte(t, 6, 'b', 5, 2) == 0);
}

int main(void) {
    RUN(test_args);
    RUN(test_read_limits_and_errors);
    RUN(test_kinds);
    RUN(test_long_input);
    RUN(test_find_and_count);
    return test_failures != 0;
}
