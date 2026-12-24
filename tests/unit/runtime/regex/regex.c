/*
 * tests/unit/runtime/regex/regex.c - Unit tests for runtime/regex.
 *
 * The parser, compiler, and matchers are reached through the calls that
 * programs make.
 */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "test.h"
#include "xo_rt.h"

static uint8_t compile(const char *pattern, const char *flags, xo_str_t *re) {
    return xo_regex_compile(pattern, (int64_t)strlen(pattern), flags, (int64_t)strlen(flags), re);
}

static void drop_names(void *payload) {
    xo_list_t *names = payload;
    const xo_str_t *items = names->data;
    for (int64_t i = 0; i < names->len; i++) {
        xo_rc_release(items[i].owner);
    }
    xo_list_drop_plain(names);
}

/* Writes "0-3 5-7" for the matches in `text`, with "[1-2,-]" for groups. */
static void matches(const char *pattern, const char *flags, const char *text, char *out) {
    *out = '\0';
    xo_str_t re = {0};
    if (!compile(pattern, flags, &re)) {
        (void)snprintf(out, 256, "error");
        xo_rc_release(re.owner);
        return;
    }
    xo_list_t *names = xo_regex_names(re.ptr, re.len, drop_names);
    int64_t slots = names->len * 2;
    xo_rc_release(names->owner);
    int64_t len = (int64_t)strlen(text);
    xo_list_t *found = xo_regex_matches(re.ptr, re.len, text, len, 0, len, slots, -1, nullptr);
    const int64_t *at = found->data;
    size_t used = 0;
    for (int64_t i = 0; i < found->len && used < 200; i += 2) {
        bool whole = i % slots == 0;
        if (whole && i > 0) {
            out[used++] = ' ';
        }
        if (!whole) {
            out[used++] = ':';
        }
        if (at[i] < 0) {
            out[used++] = '-';
            out[used] = '\0';
        } else {
            used += (size_t)snprintf(out + used, 32, "%lld-%lld", (long long)at[i],
                                     (long long)at[i + 1]);
        }
    }
    CHECK(xo_regex_has(re.ptr, re.len, text, len, 0) == (found->len > 0));
    xo_rc_release(found->owner);
    xo_rc_release(re.owner);
}

typedef struct {
    const char *pattern;
    const char *flags;
    const char *text;
    const char *want;
} case_t;

static void check_cases(const case_t *cases, size_t n) {
    for (size_t i = 0; i < n; i++) {
        char got[256];
        matches(cases[i].pattern, cases[i].flags, cases[i].text, got);
        if (strcmp(got, cases[i].want) != 0) {
            (void)fprintf(stderr, "/%s/%s on \"%s\": got %s, want %s\n", cases[i].pattern,
                          cases[i].flags, cases[i].text, got, cases[i].want);
        }
        CHECK(strcmp(got, cases[i].want) == 0);
    }
}

static void test_matches(void) {
    static const case_t cases[] = {
        {"foo", "", "a foo foo", "2-5 6-9"},
        {"a|ab", "", "ab", "0-1"},
        {"(a)|(b)", "", "ba", "0-1:-:0-1 1-2:1-2:-"},
        {"(a+?)(a*)", "", "aaa", "0-3:0-1:1-3"},
        {"x*", "", "axb", "0-0 1-2 3-3"},
        {"(?:ab){2,3}", "", "abababab", "0-6"},
        {"\\bfoo\\b", "", "foo food foo", "0-3 9-12"},
        {"^b$", "m", "a\nb\nc", "2-3"},
        {"^b$", "", "a\nb\nc", ""},
        {"a.b", "", "a\nb", ""},
        {"a.b", "s", "a\nb", "0-3"},
        {"FOO", "i", "foo", "0-3"},
        {"\xc3\x89t", "i", "\xc3\xa9T", "0-3"},
        {"\\w+", "", "\xc3\xa9t\xc3\xa9 a", "0-5 6-7"},
        {"\\w+", "u", "\xc3\xa9t", "2-3"},
        {"\\p{Greek}", "", "a\xce\xb1", "1-3"},
        {"[[:alpha:]-]+", "", "a-1\xc3\xa9", "0-2 3-5"},
        {"foo$", "", "foo\nfoo\n", "4-7"},
        {"^", "m", "a\nb\n", "0-0 2-2"},
        {"[^\\W\\d_]+", "", "a_b1c", "0-1 2-3 4-5"},
        {"a b # c", "x", "ab", "0-2"},
        {"(?i)a(?-i)b", "", "Ab AB", "0-2"},
    };
    check_cases(cases, sizeof cases / sizeof *cases);
}

static void test_backtracking(void) {
    static const case_t cases[] = {
        {"foo(?=bar)", "", "foo foobar", "4-7"},
        {"(?<!x)foo", "", "xfoo foo", "5-8"},
        {"(?<!\\w)foo(?!\\w)", "", "xfoo foo food", "5-8"},
        {"(\\w)\\1", "", "hello", "2-4:2-3"},
        {"(?<a>.)-\\k<a>", "", "a-b-b", "2-5:2-3"},
        {"foo\\Kbar", "", "foobar", "3-6"},
        {"(?>a+)ab", "", "aaab", ""},
        {"a*+b|\\Qa.\\E+", "", "a..", "0-3"},
        /* Rounds of a loop that match nothing end it, but do not undo it. */
        {"(|(a|-) *){2,}a", "", "-aa", "0-2:1-1:0-1 2-3:2-2:-"},
        {"B(?:x?|.)* ", "", "Ba b ", "0-3"},
        /* Looks next to a character of two bytes, and to a byte of none. */
        {"\\Ba|\\B\xc3\xa9", "", "\xc3\xa9" "a", "2-3"},
        {"a\\B", "", "a\xc3\xa9", "0-1"},
        {"(?<!\\w)foo", "", "\xff" "foo", "1-4"},
        {"\\bfoo\\b", "", "\xff" "foo", "1-4"},
        {"foo(?!\\w)", "", "foo\xff", "0-3"},
    };
    check_cases(cases, sizeof cases / sizeof *cases);
}

static void test_lines(void) {
    xo_str_t re = {0};
    REQUIRE(compile("foo$", "ml", &re));
    const char *text = "a foo\nfoo b\n\nfoo";
    xo_list_t *hits = xo_regex_lines(re.ptr, re.len, text, 16, 0, 16, -1, nullptr);
    const int64_t *at = hits->data;
    REQUIRE(hits->len == 4);
    CHECK(at[0] == 0 && at[1] == 5 && at[2] == 13 && at[3] == 16);
    xo_rc_release(hits->owner);
    hits = xo_regex_lines(re.ptr, re.len, text, 16, 0, 16, 1, nullptr);
    CHECK(hits->len == 2);
    xo_rc_release(hits->owner);
    xo_rc_release(re.owner);

    /* Without `l` a match may span lines, and gives all it touches as one. */
    REQUIRE(compile("foo\\nfoo", "m", &re));
    hits = xo_regex_lines(re.ptr, re.len, text, 16, 0, 16, -1, nullptr);
    at = hits->data;
    REQUIRE(hits->len == 2);
    CHECK(at[0] == 0 && at[1] == 11);
    xo_rc_release(hits->owner);
    xo_rc_release(re.owner);
}

/* The names outlive the pattern they were written in. */
static void test_names(void) {
    char pattern[] = "(?P<first>a)(b)(?<last>c)";
    xo_str_t re = {0};
    REQUIRE(compile(pattern, "", &re));
    memset(pattern, 'x', sizeof pattern - 1);
    xo_list_t *names = xo_regex_names(re.ptr, re.len, drop_names);
    static const char *const want[] = {"", "first", "", "last"};
    REQUIRE(names->len == 4);
    const xo_str_t *items = names->data;
    for (size_t i = 0; i < 4; i++) {
        CHECK(items[i].len == (int64_t)strlen(want[i]) &&
              (items[i].len == 0 || memcmp(items[i].ptr, want[i], strlen(want[i])) == 0));
    }
    xo_rc_release(names->owner);
    xo_rc_release(re.owner);
}

static void test_errors(void) {
    static const char *const cases[][2] = {
        {"a(", "offset 2: missing closing parenthesis"},
        {"a)", "offset 2: unmatched closing parenthesis"},
        {"[a", "offset 2: missing terminating ]"},
        {"*a", "offset 1: quantifier does not follow a repeatable item"},
        {"a{2,1}", "offset 6: numbers out of order"},
        {"\\p{Nope}", "offset 8: unknown property"},
        {"(?P<a>x)(?P<a>y)", "offset 14: two named subpatterns have the same name"},
        {"(a)\\2", "offset 5: reference to non-existent subpattern"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        xo_str_t err = {0};
        CHECK(!compile(cases[i][0], "", &err));
        char text[512];
        REQUIRE(err.len < (int64_t)sizeof text);
        memcpy(text, err.ptr, (size_t)err.len);
        text[err.len] = '\0';
        if (strstr(text, cases[i][1]) == nullptr) {
            (void)fprintf(stderr, "/%s/: %s\n", cases[i][0], text);
        }
        CHECK(strstr(text, cases[i][1]) != nullptr);
        xo_rc_release(err.owner);
    }
}

/* Text long enough for the vector paths, with matches at every offset. */
static void test_long_text(void) {
    enum { SIZE = 400 };
    char text[SIZE];
    xo_str_t literal = {0};
    xo_str_t fold = {0};
    REQUIRE(compile("needle", "", &literal));
    REQUIRE(compile("NEED[a-l]+e", "i", &fold));
    for (int64_t at = 0; at + 6 <= SIZE; at++) {
        memset(text, 'n', SIZE);
        memcpy(text + at, "needle", 6);
        const xo_str_t regexes[] = {literal, fold};
        for (size_t i = 0; i < 2; i++) {
            xo_list_t *found = xo_regex_matches(regexes[i].ptr, regexes[i].len, text, SIZE, 0,
                                                SIZE, 2, -1, nullptr);
            const int64_t *slots = found->data;
            CHECK(found->len == 2 && slots[0] == at && slots[1] == at + 6);
            xo_rc_release(found->owner);
        }
    }
    xo_rc_release(literal.owner);
    xo_rc_release(fold.owner);
}

int main(void) {
    RUN(test_matches);
    RUN(test_backtracking);
    RUN(test_lines);
    RUN(test_names);
    RUN(test_errors);
    RUN(test_long_text);
    return test_failures != 0;
}
