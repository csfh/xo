/*
 * tests/unit/runtime/str.c - Unit tests for runtime/xo_str.c helpers.
 */

#include <limits.h>
#include <math.h>
#include <string.h>

#include "test.h"
#include "xo_rt.h"

static void test_cmp_and_slice_check(void) {
    CHECK(xo_str_cmp("abc", 3, "abc", 3) == 0);
    CHECK(xo_str_cmp("ab", 2, "abc", 3) < 0);
    CHECK(xo_str_cmp("abc", 3, "ab", 2) > 0);
    CHECK(xo_str_cmp("", 0, "", 0) == 0);
    CHECK(xo_str_cmp("", 0, "a", 1) < 0);
    /* Unsigned byte order: 0xC3 ('é' lead byte) > 0x7A ('z'). */
    CHECK(xo_str_cmp("z", 1, "\xC3\xA9", 2) < 0);

    const char *utf8 = "h\xC3\xA9llo"; /* 6 bytes: 'h'(0), C3(1), A9(2), 'l'(3), 'l'(4), 'o'(5) */
    CHECK(xo_str_slice_check(utf8, 6, 0, 6) == 0);
    CHECK(xo_str_slice_check(utf8, 6, 0, 3) == 0);
    CHECK(xo_str_slice_check(utf8, 6, 3, 3) == 0);
    CHECK(xo_str_slice_check(utf8, 6, -1, 3) == 1);
    CHECK(xo_str_slice_check(utf8, 6, 4, 2) == 1);
    CHECK(xo_str_slice_check(utf8, 6, 0, 7) == 1);
    CHECK(xo_str_slice_check(utf8, 6, 0, 2) == 2);
    CHECK(xo_str_slice_check(utf8, 6, 2, 6) == 2);
}

static void test_cat_case_repeat_join(void) {
    xo_region_t reg;
    xo_region_init(&reg);

    int64_t len = -1;
    char *empty = xo_str_cat_region(&reg, "", 0, "", 0, &len);
    CHECK(empty == nullptr && len == 0);

    char *cat = xo_str_cat_region(&reg, "hi ", 3, "xo", 2, &len);
    REQUIRE(cat != nullptr && len == 5);
    CHECK(memcmp(cat, "hi xo", 5) == 0);

    char *rc_cat = xo_str_cat_rc("a", 1, "", 0, &len);
    REQUIRE(rc_cat != nullptr && len == 1 && rc_cat[0] == 'a');
    xo_rc_release(rc_cat);

    char *up = xo_str_case_region(&reg, "h\xC3\xA9lloZ", 7, 1);
    REQUIRE(up != nullptr);
    CHECK(memcmp(up, "H\xC3\xA9LLOZ", 7) == 0);

    char *lo = xo_str_case_rc("AbC!", 4, 0);
    REQUIRE(lo != nullptr);
    CHECK(memcmp(lo, "abc!", 4) == 0);
    xo_rc_release(lo);

    char *rep0 = xo_str_repeat_region(&reg, "ab", 2, 0, &len);
    CHECK(rep0 == nullptr && len == 0);

    char *rep = xo_str_repeat_rc("ab", 2, 4, &len);
    REQUIRE(rep != nullptr && len == 8);
    CHECK(memcmp(rep, "abababab", 8) == 0);
    xo_rc_release(rep);

    xo_str_t elems[3] = {{"a", 1, nullptr}, {"", 0, nullptr}, {"cd", 2, nullptr}};
    xo_list_t list = {.data = elems, .len = 3, .cap = 3, .owner = nullptr, .region = nullptr};
    char *joined = xo_str_join_region(&reg, &list, "-", 1, &len);
    REQUIRE(joined != nullptr && len == 5);
    CHECK(memcmp(joined, "a--cd", 5) == 0);

    xo_region_destroy(&reg);
}

static void test_parse_numbers(void) {
    int64_t iv = 0;
    CHECK(xo_str_parse_int("0", 1, &iv) && iv == 0);
    CHECK(xo_str_parse_int("-42", 3, &iv) && iv == -42);
    CHECK(xo_str_parse_int("+123", 4, &iv) && iv == 123);
    CHECK(xo_str_parse_int("9223372036854775807", 19, &iv) && iv == INT64_MAX);
    CHECK(xo_str_parse_int("-9223372036854775808", 20, &iv) && iv == INT64_MIN);
    CHECK(!xo_str_parse_int("9223372036854775808", 19, &iv));
    CHECK(!xo_str_parse_int("-9223372036854775809", 20, &iv));
    CHECK(!xo_str_parse_int("", 0, &iv));
    CHECK(!xo_str_parse_int(" 1", 2, &iv));
    CHECK(!xo_str_parse_int("1 ", 2, &iv));
    CHECK(!xo_str_parse_int("12a", 3, &iv));

    double fv = 0.0;
    CHECK(xo_str_parse_float("3.5", 3, &fv) && fabs(fv - 3.5) < 1e-12);
    CHECK(xo_str_parse_float("-1.25e2", 7, &fv) && fabs(fv + 125.0) < 1e-12);
    CHECK(!xo_str_parse_float("", 0, &fv));
    CHECK(!xo_str_parse_float(" 1.0", 4, &fv));
    CHECK(!xo_str_parse_float("nan", 3, &fv));
    CHECK(!xo_str_parse_float("inf", 3, &fv));
    CHECK(!xo_str_parse_float("0x1p2", 5, &fv));
    CHECK(!xo_str_parse_float("1e999", 5, &fv));
}

int main(void) {
    RUN(test_cmp_and_slice_check);
    RUN(test_cat_case_repeat_join);
    RUN(test_parse_numbers);
    return test_failures != 0;
}
