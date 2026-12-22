/*
 * tests/unit/report.c - Unit tests for src/report.c.
 */

#include <stdio.h>
#include <string.h>

#include "report.h"
#include "test.h"

static void test_profile_and_bench_report(void) {
    xo_profile_t p = {
        .read_ns = 1000000,
        .cache_hits = 2,
        .cache_misses = 1,
        .cache_used = true,
        .main_hash = "deadbeef",
    };
    xo_rt_stats_t st = {.peak_bytes = 4096};
    char buf[1024];
    FILE *fp = fmemopen(buf, sizeof buf, "w");
    REQUIRE(fp != nullptr);
    print_profile_report(fp, "foo.xo", &p, &st, false, true);
    fclose(fp);
    CHECK(strstr(buf, "\"cache_hits\":2") != nullptr);
    CHECK(strstr(buf, "\"cache_misses\":1") != nullptr);
    CHECK(strstr(buf, "\"peak_bytes\":4096") != nullptr);

    memset(buf, 0, sizeof buf);
    fp = fmemopen(buf, sizeof buf, "w");
    REQUIRE(fp != nullptr);
    print_profile_report(fp, "foo.xo", &p, &st, false, false);
    fclose(fp);
    CHECK(strstr(buf, "    peak     4096 B\n") != nullptr);
}

int main(void) {
    RUN(test_profile_and_bench_report);
    return test_failures != 0;
}
