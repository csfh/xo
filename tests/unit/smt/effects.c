/*
 * tests/unit/smt/effects.c - Unit tests for src/smt/effects.c.
 */

#include "smt_fixture.h"
#include "smt/internal.h"

static const smt_fx_t *effects(smt_fixture_t *f, const char *name) {
    uint32_t id = fixture_fn(f, name);
    return f->ok && id != UINT32_MAX ? &f->prog->fx[id] : nullptr;
}

static void test_writes_reads_and_recursion(void) {
    smt_fixture_t f;
    fixture_compile(&f, "$ set = (xs) {\n  ~ xs[0] = 1\n}\n"
                        "$ through = (ys) {\n  set(ys)\n}\n"
                        "$ grow = (xs) {\n  ~ xs[] = 1\n}\n"
                        "$ read = (xs) {\n  ^ xs[0]\n}\n"
                        "$ pure = (n) {\n  ^ n + 1\n}\n"
                        "$ down = (n) {\n"
                        "  ? n > 0 {\n    down(n - 1)\n  }\n"
                        "}\n"
                        "~ q = [0]\n"
                        "through(q)\ngrow(q)\nread(q)\npure(1)\ndown(2)\n");
    REQUIRE(f.ok);
    const smt_fx_t *set = effects(&f, "set");
    const smt_fx_t *through = effects(&f, "through");
    const smt_fx_t *grow = effects(&f, "grow");
    const smt_fx_t *read = effects(&f, "read");
    const smt_fx_t *pure = effects(&f, "pure");
    const smt_fx_t *down = effects(&f, "down");
    REQUIRE(set != nullptr && through != nullptr && grow != nullptr && read != nullptr);
    REQUIRE(pure != nullptr && down != nullptr);

    REQUIRE(set->writes.len == 1);
    CHECK(!set->writes.items[0].len && !set->writes.items[0].any);
    CHECK(set->writes.items[0].param == 0);
    /* A callee's writes are its caller's, to the matching argument. */
    REQUIRE(through->writes.len == 1);
    CHECK(through->writes.items[0].param == 0);
    REQUIRE(grow->writes.len >= 1);
    CHECK(grow->writes.items[0].len);
    CHECK(read->writes.len == 0 && read->reads_heap);
    CHECK(pure->writes.len == 0 && !pure->reads_heap && !pure->nondet && !pure->recursive);
    CHECK(down->recursive);
    arena_destroy(f.arena);
}

static void test_types_that_hold_lists_or_floats(void) {
    smt_fixture_t f;
    fixture_compile(&f, "% P {\n  ~ x\n  ~ w\n}\n"
                        "$ apply = (cb) {\n  ^ cb()\n}\n"
                        "$ make_one = () {\n  ^ 1\n}\n"
                        "$ p = P { x: [1], w: 1.5 }\n"
                        "$ s = ['a']\n"
                        "$ n = apply(make_one)\n");
    REQUIRE(f.ok);
    CHECK(!smt_type_has_list(&f.ir, TYPE_I64));
    CHECK(!smt_type_has_float(&f.ir, TYPE_I64));
    CHECK(!smt_type_has_fn(&f.ir, TYPE_I64));
    CHECK(smt_type_has_float(&f.ir, TYPE_F64));
    type_id_t shape = type_shape(&f.check.types, 0);
    type_id_t i64_list = type_list(&f.check.types, TYPE_I64);
    type_id_t str_list = type_list(&f.check.types, TYPE_STR);
    CHECK(smt_type_has_list(&f.ir, shape));
    CHECK(smt_type_has_list_of(&f.ir, shape, i64_list));
    CHECK(!smt_type_has_list_of(&f.ir, shape, str_list));
    CHECK(smt_type_has_float(&f.ir, shape));
    uint32_t apply_id = fixture_fn(&f, "apply");
    REQUIRE(apply_id != UINT32_MAX);
    type_id_t cb_ty = f.ir.fns.items[apply_id].slots.items[f.ir.fns.items[apply_id].params[0]].type;
    CHECK(smt_type_has_fn(&f.ir, cb_ty));
    arena_destroy(f.arena);
}

int main(void) {
    RUN(test_writes_reads_and_recursion);
    RUN(test_types_that_hold_lists_or_floats);
    return test_failures != 0;
}
