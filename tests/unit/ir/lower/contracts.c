/*
 * tests/unit/ir/lower/contracts.c - Unit tests for src/ir/lower/contracts.c.
 */

#include <string.h>

#include "check_fixture.h"
#include "ir/ir.h"
#include "ir/lower.h"

static size_t checks(const ir_fn_t *fn) {
    size_t n = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        n += fn->insts.items[i].op == IR_CHECK ? 1 : 0;
    }
    return n;
}

static bool message_is(const ir_module_t *ir, uint32_t clause, const char *part) {
    ir_str_t s = ir->strings.items[ir->clauses.items[clause].msg];
    size_t n = strlen(part);
    for (size_t i = 0; s.len >= n && i <= s.len - n; i++) {
        if (memcmp(s.ptr + i, part, n) == 0) {
            return true;
        }
    }
    return false;
}

static void test_function_contracts(void) {
    checked_t c;
    checked_source(&c, "$ f = (x) [\n"
                       "  ? x > 0,\n"
                       "  ? x < 9,\n"
                       "  ^ . > x,\n"
                       "  ! . == 'no'\n"
                       "] {\n"
                       "  ? x == 1 {\n    ! 'no'\n  }\n"
                       "  ^ x + 1\n"
                       "}\n"
                       "f(2)\n");
    REQUIRE(c.arena != nullptr && c.diags.len == 0);
    ir_module_t ir = ir_lower(c.arena, &c.check);
    REQUIRE(ir.ok && ir.fns.len == 2);
    CHECK(ir_verify(&ir, &c.diags));
    const ir_fn_t *f = &ir.fns.items[1];
    CHECK(f->preconds.len == 2 && f->ok_posts.len == 1 && f->err_posts.len == 1);
    /* Two on entry, one before each return. */
    CHECK(checks(f) == 4);
    REQUIRE(ir.clauses.len == 4 && f->preconds.len == 2 && f->ok_posts.len == 1);
    CHECK(ir.clauses.items[f->preconds.items[0]].kind == IR_CLAUSE_REQUIRES);
    CHECK(ir.clauses.items[f->ok_posts.items[0]].kind == IR_CLAUSE_ENSURES);
    CHECK(message_is(&ir, f->preconds.items[1], "precondition of 'f' failed: ? x < 9"));
    CHECK(message_is(&ir, f->ok_posts.items[0], "postcondition of 'f' failed: ^ . > x"));
    /* Each clause is also a predicate of its own, for the verifier. */
    for (size_t i = 0; i < ir.clauses.len; i++) {
        REQUIRE(ir.clauses.items[i].pred != nullptr);
        CHECK(checks(ir.clauses.items[i].pred) == 0);
        CHECK(ir.clauses.items[i].pred->return_type == TYPE_BOOL);
    }
    arena_destroy(c.arena);
}

static void test_loop_invariants(void) {
    checked_t c;
    checked_source(&c, "~ s = 0\n* i: 0..3 [? s >= 0] {\n  ~ s = s + i\n}\n");
    REQUIRE(c.arena != nullptr && c.diags.len == 0);
    ir_module_t ir = ir_lower(c.arena, &c.check);
    REQUIRE(ir.ok);
    CHECK(ir_verify(&ir, &c.diags));
    const ir_fn_t *fn = &ir.fns.items[0];
    REQUIRE(fn->loops.len == 1);
    CHECK(fn->loops.items[0].invariants.len == 1);
    CHECK(fn->loops.items[0].header < fn->blocks.len);
    CHECK(fn->loops.items[0].counter < fn->slots.len);
    /* On entry and at the end of an iteration. */
    CHECK(checks(fn) == 2);
    arena_destroy(c.arena);
}

static void test_shape_invariants(void) {
    checked_t c;
    checked_source(&c, "% R [? .lo <= .hi] {\n  ~ lo\n  ~ hi\n}\n"
                       "~ r = R { lo: 1, hi: 2 }\n"
                       "~ r.hi = 3\n");
    REQUIRE(c.arena != nullptr && c.diags.len == 0);
    ir_module_t ir = ir_lower(c.arena, &c.check);
    REQUIRE(ir.ok && ir.shape_specs != nullptr);
    CHECK(ir_verify(&ir, &c.diags));
    REQUIRE(ir.shape_specs[0].invariants.len == 1);
    uint32_t id = ir.shape_specs[0].invariants.items[0];
    CHECK(ir.clauses.items[id].kind == IR_CLAUSE_SHAPE);
    CHECK(ir.clauses.items[id].method < ir.fns.len);
    CHECK(message_is(&ir, id, "invariant of shape 'R' failed: ? .lo <= .hi"));
    /* At the construction and at the field write. */
    CHECK(checks(&ir.fns.items[0]) == 2);
    arena_destroy(c.arena);
}

int main(void) {
    RUN(test_function_contracts);
    RUN(test_loop_invariants);
    RUN(test_shape_invariants);
    return test_failures != 0;
}
