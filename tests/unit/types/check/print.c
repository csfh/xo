/*
 * tests/unit/types/check/print.c - Unit tests for
 * src/types/check/print.c.
 */

#include <stdio.h>
#include <string.h>

#include "base/arena.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "test.h"
#include "types/check.h"

static void test_check_print_outputs_instance(void) {
    arena_t *arena = arena_create(64 * 1024);
    REQUIRE(arena != nullptr);
    str_t src = STR("$ x = 1 + 2\n");
    diag_array_t diags = {0};
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    check_t c = check_file(arena, &ast, &diags);
    CHECK(diags.len == 0);
    char buf[1024];
    FILE *fp = fmemopen(buf, sizeof buf, "w");
    REQUIRE(fp != nullptr);
    CHECK(check_print(&c, fp));
    fclose(fp);
    CHECK(strstr(buf, "instance 0 <main>() -> unit") != nullptr);
    arena_destroy(arena);
}

int main(void) {
    RUN(test_check_print_outputs_instance);
    return test_failures != 0;
}
