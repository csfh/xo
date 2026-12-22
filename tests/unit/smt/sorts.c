/*
 * tests/unit/smt/sorts.c - Unit tests for src/smt/sorts.c.
 */

#include "smt/internal.h"
#include "smt_fixture.h"

static void test_datatypes_and_literals(void) {
    smt_fixture_t f;
    fixture_compile(&f, "% Range {\n  ~ lo\n  ~ hi\n}\n"
                        "$ pick = (r, names) [\n"
                        "  ? names.len > 0,\n"
                        "  ^ . == 'a\"b',\n"
                        "  ! . == -1\n"
                        "] {\n"
                        "  ? r.lo < 0 {\n"
                        "    ! -1\n"
                        "  }\n"
                        "  ^ names[0]\n"
                        "}\n"
                        "pick(Range { lo: 1, hi: 2 }, ['a\"b'])\n");
    REQUIRE(f.ok);
    const char *text = fixture_text(&f, fixture_encode(&f, "pick"));
    CHECK(strstr(text, "(declare-datatypes ((S.Range 0)) "
                       "(((mk.S.Range (S.Range.lo Int) (S.Range.hi Int)))))") != nullptr);
    CHECK(strstr(text, "(declare-datatypes ((R<str+i64> 0)) "
                       "(((c0.R<str+i64> (v0.R<str+i64> String)) "
                       "(c1.R<str+i64> (v1.R<str+i64> Int)))))") != nullptr);
    CHECK(strstr(text, "(Array Int (Array Int String))") != nullptr);
    /* A quote is doubled inside an SMT string. */
    CHECK(strstr(text, "\"a\"\"b\"") != nullptr);
    CHECK(strstr(text, "(- 1)") != nullptr);
    arena_destroy(f.arena);
}

static void test_integer_bounds_by_width(void) {
    smt_fixture_t f;
    fixture_compile(&f, "$ f = (a, b) {\n  ^ a\n}\nf(<ui8> (1), <ui64> (2))\n");
    REQUIRE(f.ok);
    const char *text = fixture_text(&f, fixture_encode(&f, "f"));
    CHECK(strstr(text, "(<= 0 arg.a) (<= arg.a 255)") != nullptr);
    CHECK(strstr(text, "(<= arg.b 18446744073709551615)") != nullptr);
    arena_destroy(f.arena);
}

/* Writing nothing is not running out of memory. */
static void test_empty_text_is_not_a_failure(void) {
    arena_t *arena = arena_create(4 * 1024);
    REQUIRE(arena != nullptr);
    smt_sb_t sb = {.arena = arena};
    smt_sb_printf(&sb, "%s", "");
    CHECK(!sb.oom);
    smt_sb_printf(&sb, "%s", "a");
    CHECK(!sb.oom && sb.len == 1);
    arena_destroy(arena);
}

/* Types nested past what a name spells out still get names of their own. */
static void test_deep_types_keep_their_own_names(void) {
    smt_fixture_t f;
    /* Reading down to the bottom declares the heap of every level. */
    fixture_compile(&f, "$ f = (a, b) {\n"
                        "  $ x = a[0][0][0][0][0][0][0][0][0][0][0][0][0][0][0][0][0][0][0]\n"
                        "  $ y = b[0][0][0][0][0][0][0][0][0][0][0][0][0][0][0][0][0][0][0]\n"
                        "  ^ 0\n}\n"
                        "f([[[[[[[[[[[[[[[[[[[1]]]]]]]]]]]]]]]]]]],"
                        " [[[[[[[[[[[[[[[[[[['a']]]]]]]]]]]]]]]]]]])\n");
    REQUIRE(f.ok);
    const char *text = fixture_text(&f, fixture_encode(&f, "f"));
    size_t heaps = 0;
    static const char decl[] = "(declare-const data0.";
    for (const char *p = strstr(text, decl); p != nullptr; p = strstr(p + 1, decl)) {
        const char *name = p + sizeof decl - 1;
        size_t n = strcspn(name, " ") + 1;
        for (const char *q = strstr(name, decl); q != nullptr; q = strstr(q + 1, decl)) {
            CHECK(strncmp(q + sizeof decl - 1, name, n) != 0);
        }
        heaps++;
    }
    CHECK(heaps == 38);
    arena_destroy(f.arena);
}

int main(void) {
    RUN(test_empty_text_is_not_a_failure);
    RUN(test_deep_types_keep_their_own_names);
    RUN(test_datatypes_and_literals);
    RUN(test_integer_bounds_by_width);
    return test_failures != 0;
}
