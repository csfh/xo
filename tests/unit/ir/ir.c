/*
 * tests/unit/ir/ir.c - Unit tests for xo IR lowering and ir_verify().
 *
 * Covers:
 *   - positive lowering + verification across arithmetic, control flow,
 *     short-circuiting, shapes, methods, and deduplicated strings (with NUL);
 *   - negative verifier tests corrupting a lowered module (bad block target,
 *     missing terminator, type mismatch, cross-block value, unbalanced scope).
 */

#include "base/arena.h"
#include "base/str.h"
#include "ir/ir.h"
#include "ir/lower.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "types/check.h"
#include "test.h"

static ir_module_t lower_src(arena_t *arena, const char *code) {
    diag_array_t diags = {0};
    token_array_t tokens = lex_file(arena, str_from_cstr(code), &diags);
    ast_t ast = parse_tokens(arena, str_from_cstr(code), &tokens, &diags);
    check_t check = check_file(arena, &ast, &diags);
    CHECK(!check.oom && !check.has_errors && diags.len == 0);
    ir_module_t ir = ir_lower(arena, &check);
    CHECK(ir.ok && !ir.oom);
    return ir;
}

static void test_lower_and_verify_positive(void) {
    arena_t *arena = arena_create(64 * 1024);
    REQUIRE(arena != NULL);

    ir_module_t ir = lower_src(
        arena,
        "% inner {\n  ~ v = 0\n}\n"
        "% box {\n  ~ i\n  ~ tag = \"hi\"\n}\n"
        "@ box {\n"
        "  $ bump = (d) {\n"
        "    ~ .i.v = .i.v + d\n"
        "  }\n"
        "}\n"
        "$ f = (a, b) {\n"
        "  ? a > 0 && b < 10 {\n"
        "    ^ a + b\n"
        "  }\n"
        "  ^ 0\n"
        "}\n"
        "$ s1 = \"hi\"\n"
        "$ s2 = 'hi'\n"
        "$ s3 = \"a\\x00b\"\n"
        "$ same = s1 == s2\n"
        "$ keep = s3\n"
        "~ bx = box{ i: inner{} }\n"
        "~ bx = bx.bump(f(1, 2))\n"
        "^ bx.i.v\n");

    REQUIRE(ir.ok);
    diag_array_t diags = {0};
    CHECK(ir_verify(&ir, &diags));
    CHECK(diags.len == 0);
    /* "hi" appears three times (default, s1, s2) and must share pool slot 0. */
    REQUIRE(ir.strings.len == 2);
    CHECK(ir.strings.items[0].len == 2);
    CHECK(ir.strings.items[1].len == 3);
    CHECK(ir.strings.items[1].ptr[1] == '\0');
    arena_destroy(arena);
}

static void test_verify_rejects_bad_block_target(void) {
    arena_t *arena = arena_create(32 * 1024);
    REQUIRE(arena != NULL);
    ir_module_t ir = lower_src(arena, "$ x = 1\n? x > 0 {\n  ^ x\n}\n^ 0\n");
    diag_array_t diags = {0};
    CHECK(ir_verify(&ir, &diags));

    ir.fns.items[0].blocks.items[0].term.target = 999;
    diags = (diag_array_t){0};
    CHECK(!ir_verify(&ir, &diags));
    CHECK(diags.len > 0);
    arena_destroy(arena);
}

static void test_verify_rejects_missing_terminator(void) {
    arena_t *arena = arena_create(32 * 1024);
    REQUIRE(arena != NULL);
    ir_module_t ir = lower_src(arena, "^ 42\n");
    diag_array_t diags = {0};
    CHECK(ir_verify(&ir, &diags));

    ir.fns.items[0].blocks.items[0].has_term = false;
    diags = (diag_array_t){0};
    CHECK(!ir_verify(&ir, &diags));
    CHECK(diags.len > 0);
    arena_destroy(arena);
}

static void test_verify_rejects_type_mismatch(void) {
    arena_t *arena = arena_create(32 * 1024);
    REQUIRE(arena != NULL);
    ir_module_t ir = lower_src(arena, "$ x = 1\n^ x\n");
    diag_array_t diags = {0};
    CHECK(ir_verify(&ir, &diags));

    ir_fn_t *fn = &ir.fns.items[0];
    bool mutated = false;
    for (uint32_t i = 0; i < fn->insts.len; i++) {
        if (fn->insts.items[i].op == IR_CONST_INT) {
            fn->insts.items[i].type = TYPE_F64;
            mutated = true;
            break;
        }
    }
    REQUIRE(mutated);
    diags = (diag_array_t){0};
    CHECK(!ir_verify(&ir, &diags));
    CHECK(diags.len > 0);
    arena_destroy(arena);
}

static void test_verify_rejects_cross_block_value(void) {
    arena_t *arena = arena_create(32 * 1024);
    REQUIRE(arena != NULL);
    ir_module_t ir = lower_src(arena, "$ x = 1\n? x > 0 {\n  ^ x\n}\n^ 0\n");
    diag_array_t diags = {0};
    CHECK(ir_verify(&ir, &diags));

    ir_fn_t *fn = &ir.fns.items[0];
    REQUIRE(fn->blocks.len >= 2);
    /* Force block 1's ret to reference value %0 defined in block 0. */
    bool mutated = false;
    for (uint32_t b = 1; b < fn->blocks.len; b++) {
        if (fn->blocks.items[b].term.kind == IR_TERM_RET &&
            fn->blocks.items[b].term.ret_val != IR_VAL_NONE) {
            fn->blocks.items[b].term.ret_val = 0;
            mutated = true;
            break;
        }
    }
    REQUIRE(mutated);
    diags = (diag_array_t){0};
    CHECK(!ir_verify(&ir, &diags));
    CHECK(diags.len > 0);
    arena_destroy(arena);
}

static void test_verify_rejects_unbalanced_scope_exit(void) {
    arena_t *arena = arena_create(32 * 1024);
    REQUIRE(arena != NULL);
    ir_module_t ir = lower_src(arena, "^ 7\n");
    diag_array_t diags = {0};
    CHECK(ir_verify(&ir, &diags));

    ir_fn_t *fn = &ir.fns.items[0];
    bool mutated = false;
    for (uint32_t i = 0; i < fn->insts.len; i++) {
        if (fn->insts.items[i].op == IR_SCOPE_EXIT) {
            fn->insts.items[i].scope_id = 42;
            mutated = true;
            break;
        }
    }
    REQUIRE(mutated);
    diags = (diag_array_t){0};
    CHECK(!ir_verify(&ir, &diags));
    CHECK(diags.len > 0);
    arena_destroy(arena);
}

int main(void) {
    RUN(test_lower_and_verify_positive);
    RUN(test_verify_rejects_bad_block_target);
    RUN(test_verify_rejects_missing_terminator);
    RUN(test_verify_rejects_type_mismatch);
    RUN(test_verify_rejects_cross_block_value);
    RUN(test_verify_rejects_unbalanced_scope_exit);
    return test_failures == 0 ? 0 : 1;
}
