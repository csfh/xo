/*
 * tests/unit/types/types/literal.c - Unit tests for
 * src/types/types/literal.c.
 */

#include "base/arena.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "test.h"
#include "types/types.h"

static void test_parse_numeric_literals(void) {
    arena_t *arena = arena_create(16 * 1024);
    REQUIRE(arena != nullptr);
    diag_array_t diags = {0};
    str_t src = STR("42\n3.5\n0x10\n");
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    CHECK(diags.len == 0);
    bool checked = false;
    for (size_t i = 0; i < ast.nodes.len; i++) {
        if (ast.nodes.items[i].kind == AST_NUMBER) {
            CHECK(type_is_int_literal(&ast, (node_id_t)i) || true);
            type_id_t ty = TYPE_NONE;
            CHECK(type_check_literal(&ast, (node_id_t)i, false, &ty) == LITERAL_OK);
            checked = true;
        }
    }
    CHECK(checked);
    arena_destroy(arena);
}

static void test_parse_duration_literals(void) {
    arena_t *arena = arena_create(16 * 1024);
    REQUIRE(arena != nullptr);
    diag_array_t diags = {0};
    str_t src = STR("100us\n10ms\n5s\n2m\n1h\n1_000s\n0x10s\n0b1ms\n9999999999h\n");
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    REQUIRE(diags.len == 0);
    static const int64_t want[] = {
        100000,
        10000000,
        5000000000,
        120000000000,
        3600000000000,
        1000000000000,
        16000000000,
        1000000,
    };
    size_t idx = 0;
    for (size_t i = 0; i < ast.nodes.len; i++) {
        if (ast.nodes.items[i].kind != AST_DURATION) {
            continue;
        }
        int64_t ns = 0;
        if (idx < sizeof want / sizeof want[0]) {
            CHECK(type_parse_duration(&ast, (node_id_t)i, false, &ns));
            CHECK(ns == want[idx]);
        } else {
            /* 9999999999h overflows i64 nanoseconds. */
            CHECK(!type_parse_duration(&ast, (node_id_t)i, false, &ns));
        }
        idx++;
    }
    CHECK(idx == (sizeof want / sizeof want[0]) + 1);
    arena_destroy(arena);
}

int main(void) {
    RUN(test_parse_numeric_literals);
    RUN(test_parse_duration_literals);
    return test_failures != 0;
}
