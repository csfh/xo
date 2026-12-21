/*
 * tests/unit/syntax/lexer/scan.c - Unit tests for
 * src/syntax/lexer/scan.c.
 */

#include "base/arena.h"
#include "syntax/lexer.h"
#include "test.h"

static void test_scan_literals_and_ops(void) {
    arena_t *arena = arena_create(8192);
    REQUIRE(arena != nullptr);
    diag_array_t diags = {0};
    token_array_t toks = lex_file(arena, STR("42 3.14 'hi' \"a\" == && // cmt\n"), &diags);
    CHECK(diags.len == 0);
    CHECK(toks.len >= 6);
    CHECK(toks.items[0].kind == TOK_NUMBER);
    CHECK(toks.items[1].kind == TOK_NUMBER);
    CHECK(toks.items[2].kind == TOK_STRING);
    CHECK(toks.items[3].kind == TOK_STRING);
    CHECK(toks.items[4].kind == TOK_EQ_EQ);
    CHECK(toks.items[5].kind == TOK_AMP_AMP);
    arena_destroy(arena);
}

int main(void) {
    RUN(test_scan_literals_and_ops);
    return test_failures != 0;
}
