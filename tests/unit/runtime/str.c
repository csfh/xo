/*
 * tests/unit/runtime/str.c - Unit tests for runtime/axon_str.c helpers.
 */

#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "test.h"
#include "axon_rt.h"

static void test_cmp_and_slice_check(void) {
    CHECK(axon_str_cmp("abc", 3, "abc", 3) == 0);
    CHECK(axon_str_cmp("ab", 2, "abc", 3) < 0);
    CHECK(axon_str_cmp("abc", 3, "ab", 2) > 0);
    CHECK(axon_str_cmp("", 0, "", 0) == 0);
    CHECK(axon_str_cmp("", 0, "a", 1) < 0);
    /* Unsigned byte order: 0xC3 ('é' lead byte) > 0x7A ('z'). */
    CHECK(axon_str_cmp("z", 1, "\xC3\xA9", 2) < 0);

    const char *utf8 = "h\xC3\xA9llo"; /* 6 bytes: 'h'(0), C3(1), A9(2), 'l'(3), 'l'(4), 'o'(5) */
    CHECK(axon_str_slice_check(utf8, 6, 0, 6) == 0);
    CHECK(axon_str_slice_check(utf8, 6, 0, 3) == 0);
    CHECK(axon_str_slice_check(utf8, 6, 3, 3) == 0);
    CHECK(axon_str_slice_check(utf8, 6, -1, 3) == 1);
    CHECK(axon_str_slice_check(utf8, 6, 4, 2) == 1);
    CHECK(axon_str_slice_check(utf8, 6, 0, 7) == 1);
    CHECK(axon_str_slice_check(utf8, 6, 0, 2) == 2);
    CHECK(axon_str_slice_check(utf8, 6, 2, 6) == 2);
}

static void test_cat_case_repeat_join(void) {
    axon_region_t reg;
    axon_region_init(&reg);

    int64_t len = -1;
    char *empty = axon_str_cat_region(&reg, "", 0, "", 0, &len);
    CHECK(empty == nullptr && len == 0);

    char *cat = axon_str_cat_region(&reg, "hi ", 3, "axon", 4, &len);
    REQUIRE(cat != nullptr && len == 7);
    CHECK(memcmp(cat, "hi axon", 7) == 0);

    char *rc_cat = axon_str_cat_rc("a", 1, "", 0, &len);
    REQUIRE(rc_cat != nullptr && len == 1 && rc_cat[0] == 'a');
    axon_rc_release(rc_cat);

    char *up = axon_str_case_region(&reg, "h\xC3\xA9lloZ", 7, 1);
    REQUIRE(up != nullptr);
    CHECK(memcmp(up, "H\xC3\xA9LLOZ", 7) == 0);

    char *lo = axon_str_case_rc("AbC!", 4, 0);
    REQUIRE(lo != nullptr);
    CHECK(memcmp(lo, "abc!", 4) == 0);
    axon_rc_release(lo);

    char *rep0 = axon_str_repeat_region(&reg, "ab", 2, 0, &len);
    CHECK(rep0 == nullptr && len == 0);

    char *rep = axon_str_repeat_rc("ab", 2, 4, &len);
    REQUIRE(rep != nullptr && len == 8);
    CHECK(memcmp(rep, "abababab", 8) == 0);
    axon_rc_release(rep);

    axon_str_t elems[3] = {{"a", 1, nullptr}, {"", 0, nullptr}, {"cd", 2, nullptr}};
    axon_list_t list = {.data = elems, .len = 3, .cap = 3, .owner = nullptr, .region = nullptr};
    char *joined = axon_str_join_region(&reg, &list, "-", 1, &len);
    REQUIRE(joined != nullptr && len == 5);
    CHECK(memcmp(joined, "a--cd", 5) == 0);

    axon_region_destroy(&reg);
}

static void test_parse_numbers(void) {
    int64_t iv = 0;
    CHECK(axon_str_parse_int("0", 1, &iv) && iv == 0);
    CHECK(axon_str_parse_int("-42", 3, &iv) && iv == -42);
    CHECK(axon_str_parse_int("+123", 4, &iv) && iv == 123);
    CHECK(axon_str_parse_int("9223372036854775807", 19, &iv) && iv == INT64_MAX);
    CHECK(axon_str_parse_int("-9223372036854775808", 20, &iv) && iv == INT64_MIN);
    CHECK(!axon_str_parse_int("9223372036854775808", 19, &iv));
    CHECK(!axon_str_parse_int("-9223372036854775809", 20, &iv));
    CHECK(!axon_str_parse_int("", 0, &iv));
    CHECK(!axon_str_parse_int(" 1", 2, &iv));
    CHECK(!axon_str_parse_int("1 ", 2, &iv));
    CHECK(!axon_str_parse_int("12a", 3, &iv));
    /* Digits that end where their block ends: reading past them must not trouble ASan. */
    int64_t want = 0;
    for (int64_t n = 1; n <= 16; n++) {
        char *digits = malloc((size_t)n);
        REQUIRE(digits != nullptr);
        memset(digits, '7', (size_t)n);
        want = want * 10 + 7;
        CHECK(axon_str_parse_int(digits, n, &iv) && iv == want);
        free(digits);
    }

    double fv = 0.0;
    CHECK(axon_str_parse_float("3.5", 3, &fv) && fabs(fv - 3.5) < 1e-12);
    CHECK(axon_str_parse_float("-1.25e2", 7, &fv) && fabs(fv + 125.0) < 1e-12);
    CHECK(!axon_str_parse_float("", 0, &fv));
    CHECK(!axon_str_parse_float(" 1.0", 4, &fv));
    CHECK(!axon_str_parse_float("nan", 3, &fv));
    CHECK(!axon_str_parse_float("inf", 3, &fv));
    CHECK(!axon_str_parse_float("0x1p2", 5, &fv));
    CHECK(!axon_str_parse_float("1e999", 5, &fv));
}

int main(void) {
    RUN(test_cmp_and_slice_check);
    RUN(test_cat_case_repeat_join);
    RUN(test_parse_numbers);
    return test_failures != 0;
}
