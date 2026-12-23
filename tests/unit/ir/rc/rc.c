/*
 * tests/unit/ir/rc/rc.c - Unit tests for src/ir/rc/rc.c.
 */

#include <stdio.h>
#include <string.h>

#include "base/arena.h"
#include "ir/borrow.h"
#include "ir/bounds.h"
#include "ir/hash.h"
#include "ir/inline.h"
#include "ir/ir.h"
#include "ir/lower.h"
#include "ir/presize.h"
#include "ir/rc.h"
#include "ir/region.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "test.h"
#include "types/check.h"

static void run_case(void) {
    arena_t *arena = arena_create(128 * 1024);
    REQUIRE(arena != nullptr);
    str_t src = STR("$ mk = () {\n  ^ [1, 2, 3]\n}\n$ a = mk()\n$ b = a\n^ b.len\n");
    diag_array_t diags = {0};
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    check_t chk = check_file(arena, &ast, &diags);
    REQUIRE(!chk.oom && diags.len == 0);
    ir_module_t ir = ir_lower(arena, &chk);
    REQUIRE(ir.ok);
    CHECK(ir_infer_regions(&ir));
    CHECK(ir_verify(&ir, &diags));

    arena_destroy(arena);
}

static void test_tuple_get_rc(void) {
    arena_t *arena = arena_create(256 * 1024);
    REQUIRE(arena != nullptr);
    str_t src = STR("$ mkpair = (n) {\n"
                    "  ^ (\"left-{n}\", \"right-{n}\")\n"
                    "}\n"
                    "$ x = mkpair(42).0\n"
                    "^ 0\n");
    diag_array_t diags = {0};
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    check_t chk = check_file(arena, &ast, &diags);
    REQUIRE(!chk.oom && diags.len == 0);
    ir_module_t ir = ir_lower(arena, &chk);
    REQUIRE(ir.ok);
    REQUIRE(ir_infer_regions(&ir));
    bool **borrowed = nullptr;
    REQUIRE(ir_compute_borrowed_params(arena, &ir, &borrowed));
    REQUIRE(ir_insert_rc(arena, &ir, (const bool *const *)borrowed));
    CHECK(ir_verify(&ir, &diags));

    /* `<main>` is fn 0: `IR_TUPLE_GET` on `mkpair(42)` must retain the projected
     * string element and release the borrowed temporary tuple base. */
    REQUIRE(ir.fns.len > 0);
    const ir_fn_t *main_fn = &ir.fns.items[0];
    ir_val_t tup_base = IR_VAL_NONE;
    ir_val_t proj_val = IR_VAL_NONE;
    bool retained_proj = false;
    bool released_base = false;
    for (size_t i = 0; i < main_fn->insts.len; i++) {
        const ir_inst_t *in = &main_fn->insts.items[i];
        if (in->op == IR_TUPLE_GET) {
            tup_base = in->field_get.base;
            proj_val = in->result;
        } else if (in->op == IR_RETAIN && proj_val != IR_VAL_NONE &&
                   in->unop.operand == proj_val) {
            retained_proj = true;
        } else if (in->op == IR_RELEASE && tup_base != IR_VAL_NONE &&
                   in->unop.operand == tup_base) {
            released_base = true;
        }
    }
    CHECK(proj_val != IR_VAL_NONE);
    CHECK(retained_proj);
    CHECK(released_base);

    arena_destroy(arena);
}

int main(void) {
    /* RC retain/release insertion */
    RUN(run_case);
    RUN(test_tuple_get_rc);
    return test_failures != 0;
}
