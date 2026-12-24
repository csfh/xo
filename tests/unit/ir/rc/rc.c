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

/* How often an op stands in the function `f` of a source; `moved` asks only for
 * slots that are cleared rather than released. */
static int count_ops(const char *text, ir_op_t op, bool moved) {
    arena_t *arena = arena_create(256 * 1024);
    diag_array_t diags = {0};
    str_t src = {.ptr = text, .len = strlen(text)};
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    check_t chk = check_file(arena, &ast, &diags);
    ir_module_t ir = ir_lower(arena, &chk);
    int n = -1;
    /* That runs all passes, this one included. */
    if (!chk.oom && diags.len == 0 && ir.ok && ir_infer_regions(&ir) && ir_verify(&ir, &diags)) {
        n = 0;
        for (size_t f = 1; f < ir.fns.len; f++) {
            if (!str_eq_cstr(ir.fns.items[f].name, "f")) {
                continue;
            }
            for (size_t i = 0; i < ir.fns.items[f].insts.len; i++) {
                const ir_inst_t *in = &ir.fns.items[f].insts.items[i];
                n += in->op == op && (!moved || (in->flags & IR_F_MOVED) != 0);
            }
        }
    }
    arena_destroy(arena);
    return n;
}

static void test_borrowed_reads(void) {
    /* What a slot, a field, or a list holds is only looked at. */
    CHECK(count_ops("$ f = (s) {\n  ^ s.len + s.len\n}\n^ f(\"a{1}\")\n", IR_RETAIN, false) == 0);
    CHECK(count_ops("$ f = (p) {\n  ^ p.a.len\n}\n^ f({ a: \"a{1}\" })\n", IR_RETAIN, false) == 0);
    CHECK(count_ops("$ f = (l) {\n  ^ l[0].len\n}\n^ f([\"a{1}\"])\n", IR_RETAIN, false) == 0);
    /* The list may drop what was read from it before the last use. */
    CHECK(count_ops("$ f = (l) {\n  ^ l[0].len + g(l)\n}\n"
                    "$ g = (l) {\n  ~ l[0] = 'b'\n  ^ 1\n}\n^ f([\"a{1}\"])\n",
                    IR_RETAIN, false) == 0);
    CHECK(count_ops("$ f = (l) {\n  ^ g(l[0], l)\n}\n"
                    "$ g = (s, l) {\n  ~ l[0] = 'b'\n  ^ s.len\n}\n^ f([\"a{1}\"])\n",
                    IR_RETAIN, false) == 1);
}

static void test_moves(void) {
    /* The last read of a slot takes its count, also into what is returned. */
    const char *last = "$ f = (n) {\n  $ s = \"a{n}\"\n  ^ (s, n)\n}\n$ x = f(1)\n^ x.1\n";
    CHECK(count_ops(last, IR_RETAIN, false) == 0);
    CHECK(count_ops(last, IR_RELEASE_SLOT, true) == 1);
    /* An earlier one does not. */
    const char *twice = "$ f = (n) {\n  $ s = \"a{n}\"\n  $ t = s\n  ^ (s, t)\n}\n"
                        "$ x = f(1)\n^ x.0.len\n";
    CHECK(count_ops(twice, IR_RETAIN, false) == 1);
    CHECK(count_ops(twice, IR_RELEASE_SLOT, true) == 2);
    /* In a loop the read happens again. */
    const char *loop = "$ f = (n) {\n  $ s = \"a{n}\"\n  ~ l = ['']\n  * i: 0..n {\n"
                       "    ~ l[] = s\n  }\n  ^ l\n}\n^ f(3).len\n";
    CHECK(count_ops(loop, IR_RETAIN, false) == 1);
}

int main(void) {
    /* RC retain/release insertion */
    RUN(run_case);
    RUN(test_tuple_get_rc);
    RUN(test_borrowed_reads);
    RUN(test_moves);
    return test_failures != 0;
}
