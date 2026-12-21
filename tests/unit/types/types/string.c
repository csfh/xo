/*
 * tests/unit/types/types/string.c - Unit tests for
 * src/types/types/string.c.
 */

#include <string.h>

#include "base/arena.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "test.h"
#include "types/types.h"

static void test_decode_string_escapes(void) {
    arena_t *arena = arena_create(16 * 1024);
    REQUIRE(arena != nullptr);
    diag_array_t diags = {0};
    str_t src = STR("\"hello\\nworld\"\n");
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    REQUIRE(diags.len == 0);
    node_id_t sid = NODE_NONE;
    for (size_t i = 0; i < ast.nodes.len; i++) {
        if (ast.nodes.items[i].kind == AST_STRING) { sid = (node_id_t)i; break; }
    }
    REQUIRE(sid != NODE_NONE);
    str_t out = {0};
    CHECK(type_decode_string(arena, &ast, sid, &out) == STRING_OK);
    CHECK(out.len == 11);
    CHECK(memcmp(out.ptr, "hello\nworld", 11) == 0);
    arena_destroy(arena);
}

int main(void) {
    RUN(test_decode_string_escapes);
    return test_failures != 0;
}
