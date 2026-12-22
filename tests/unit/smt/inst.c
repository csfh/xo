/*
 * tests/unit/smt/inst.c - Unit tests for src/smt/inst.c.
 */

#include "smt_fixture.h"

static void test_division_truncates_and_is_guarded(void) {
    smt_fixture_t f;
    fixture_compile(&f, "$ f = (a, b) {\n  ^ a / b + a % b\n}\nf(7, 2)\n");
    REQUIRE(f.ok);
    smt_script_t *s = fixture_encode(&f, "f");
    REQUIRE(s != nullptr);
    CHECK(fixture_count(s, "divisor is not zero") == 2);
    CHECK(fixture_count(s, "division does not overflow") == 2);
    REQUIRE(s->obligations.len == 4);
    CHECK(strstr(s->obligations.items[0].broken, "t.xo:2: division by zero") != nullptr);
    CHECK(strstr(s->obligations.items[1].broken, "t.xo:2: signed division overflow") != nullptr);
    CHECK(strcmp(s->obligations.items[1].goal,
                 "(not (and (= arg.a (- 9223372036854775808)) (= arg.b (- 1))))") == 0);
    const char *text = fixture_text(&f, s);
    CHECK(strstr(text, "(ite (>= arg.a 0) (div arg.a arg.b) (- (div (- arg.a) arg.b)))") !=
          nullptr);
    CHECK(strstr(text, "(ite (>= arg.a 0) (mod arg.a arg.b) (- (mod (- arg.a) arg.b)))") !=
          nullptr);
    arena_destroy(f.arena);
}

/* Each signed width overflows at its own minimum; unsigned division cannot. */
static void test_division_overflow_follows_the_type(void) {
    smt_fixture_t f;
    fixture_compile(&f, "$ f = (a, b) {\n  ^ a % b\n}\nf(<i8> (7), <i8> (2))\n");
    REQUIRE(f.ok);
    smt_script_t *s = fixture_encode(&f, "f");
    REQUIRE(s != nullptr);
    REQUIRE(s->obligations.len == 2);
    CHECK(strcmp(s->obligations.items[1].goal,
                 "(not (and (= arg.a (- 128)) (= arg.b (- 1))))") == 0);
    arena_destroy(f.arena);

    fixture_compile(&f, "$ f = (a, b) {\n  ^ a / b\n}\nf(<ui8> (7), <ui8> (2))\n");
    REQUIRE(f.ok);
    s = fixture_encode(&f, "f");
    REQUIRE(s != nullptr);
    CHECK(s->obligations.len == 1);
    CHECK(fixture_count(s, "division does not overflow") == 0);
    arena_destroy(f.arena);
}

static void test_arithmetic_wraps(void) {
    smt_fixture_t f;
    fixture_compile(&f, "$ f = (a, b) {\n  ^ a * b - a\n}\nf(<i8> (7), <i8> (2))\n");
    REQUIRE(f.ok);
    const char *text = fixture_text(&f, fixture_encode(&f, "f"));
    CHECK(strstr(text, "(+ (mod (- (* arg.a arg.b) (- 128)) 256) (- 128))") != nullptr);
    CHECK(strstr(text, "(ite (> ") != nullptr);
    CHECK(strstr(text, "(<= arg.a 127)") != nullptr);
    arena_destroy(f.arena);
}

static void test_index_is_guarded(void) {
    smt_fixture_t f;
    fixture_compile(&f, "$ f = (xs, i) {\n"
                        "  ~ xs[i] = 1\n"
                        "  ^ xs[i]\n"
                        "}\n"
                        "~ q = [0]\n"
                        "f(q, 0)\n");
    REQUIRE(f.ok);
    smt_script_t *s = fixture_encode(&f, "f");
    REQUIRE(s != nullptr);
    CHECK(fixture_count(s, "index is in bounds") == 2);
    REQUIRE(s->obligations.len == 2);
    CHECK(strstr(s->obligations.items[1].broken, "index out of bounds") != nullptr);
    CHECK(strstr(fixture_text(&f, s), "len0.i64") != nullptr);
    arena_destroy(f.arena);
}

static void test_strings_and_interpolation(void) {
    smt_fixture_t f;
    fixture_compile(&f, "$ f = (n, b) [\n"
                        "  ^ . != 'x'\n"
                        "] {\n"
                        "  ^ \"a{n}{b}\"\n"
                        "}\n"
                        "f(1, |)\n");
    REQUIRE(f.ok);
    smt_script_t *s = fixture_encode(&f, "f");
    REQUIRE(s != nullptr && s->obligations.len == 1);
    CHECK(s->obligations.items[0].doubt == nullptr);
    const char *text = fixture_text(&f, s);
    CHECK(strstr(text, "str.++") != nullptr);
    CHECK(strstr(text, "str.from_int") != nullptr);
    CHECK(strstr(text, "(ite arg.b \"|\" \"_\")") != nullptr);
    arena_destroy(f.arena);
}

/* Floats have no model, in a value or inside one. */
static void test_floats_are_doubted(void) {
    smt_fixture_t f;
    fixture_compile(&f, "$ direct = (x) [\n  ^ . > 0.0\n] {\n  ^ x * 2.0\n}\n"
                        "$ inside = (v) [\n  ^ .\n] {\n  ^ v == v\n}\n"
                        "direct(1.5)\n"
                        "inside([1.5])\n");
    REQUIRE(f.ok);
    const char *names[] = {"direct", "inside"};
    for (int i = 0; i < 2; i++) {
        smt_script_t *s = fixture_encode(&f, names[i]);
        REQUIRE(s != nullptr && s->obligations.len == 1);
        const char *doubt = s->obligations.items[0].doubt;
        REQUIRE(doubt != nullptr);
        CHECK(strstr(doubt, "float") != nullptr);
    }
    arena_destroy(f.arena);
}

static void test_function_values_are_not_checked(void) {
    smt_fixture_t f;
    fixture_compile(&f, "$ g = (x) {\n  ^ x\n}\n"
                        "$ h = (x) {\n  ^ x + 1\n}\n"
                        "$ pick = (i) [\n"
                        "  ? i >= 0 && i < 2\n"
                        "] {\n"
                        "  ~ fs = [g, h]\n"
                        "  ^ fs[i](5)\n"
                        "}\n"
                        "pick(1)\n");
    REQUIRE(f.ok);
    smt_script_t *s = fixture_encode(&f, "pick");
    REQUIRE(s != nullptr);
    size_t unsupported = 0;
    for (size_t i = 0; i < s->obligations.len; i++) {
        unsupported += s->obligations.items[i].unsupported != nullptr ? 1 : 0;
    }
    CHECK(unsupported == 1);
    arena_destroy(f.arena);
}

int main(void) {
    RUN(test_division_truncates_and_is_guarded);
    RUN(test_division_overflow_follows_the_type);
    RUN(test_arithmetic_wraps);
    RUN(test_index_is_guarded);
    RUN(test_strings_and_interpolation);
    RUN(test_floats_are_doubted);
    RUN(test_function_values_are_not_checked);
    return test_failures != 0;
}
