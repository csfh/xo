/*
 * tests/unit/syntax/ast.c - Unit tests for src/syntax/ast.c.
 */

#include <stdio.h>
#include <string.h>

#include "base/arena.h"
#include "syntax/ast.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "test.h"

static void test_ast_kind_name_and_print(void) {
    CHECK(strcmp(ast_kind_name(AST_FILE), "file") == 0);
    CHECK(strcmp(ast_kind_name(AST_BINARY), "binary") == 0);
    arena_t *arena = arena_create(16 * 1024);
    REQUIRE(arena != nullptr);
    str_t src = STR("$ x = 1 + 2\n");
    diag_array_t diags = {0};
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    CHECK(diags.len == 0);
    CHECK(ast_get(&ast, 0) != nullptr);
    char buf[1024];
    FILE *fp = fmemopen(buf, sizeof buf, "w");
    REQUIRE(fp != nullptr);
    CHECK(ast_print(&ast, fp));
    fclose(fp);
    CHECK(strstr(buf, "binary") != nullptr);
    arena_destroy(arena);
}

int main(void) {
    RUN(test_ast_kind_name_and_print);
    return test_failures != 0;
}
