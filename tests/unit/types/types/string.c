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

static void test_decode_bytes_and_locator(void) {
    arena_t *arena = arena_create(16 * 1024);
    REQUIRE(arena != nullptr);
    diag_array_t diags = {0};
    str_t src = STR("b'raw\\n'\nb\"a\\x00\\xff\"\np'a\\b'\np\"/tmp/\\n\"\n");
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    REQUIRE(diags.len == 0);
    int seen_b = 0;
    int seen_p = 0;
    for (size_t i = 0; i < ast.nodes.len; i++) {
        ast_kind_t k = ast.nodes.items[i].kind;
        if (k == AST_BYTES) {
            str_t out = {0};
            CHECK(type_decode_string(arena, &ast, (node_id_t)i, &out) == STRING_OK);
            if (seen_b == 0) {
                CHECK(out.len == 5 && memcmp(out.ptr, "raw\\n", 5) == 0);
            } else {
                CHECK(out.len == 3 && out.ptr[0] == 'a' && out.ptr[1] == '\0' &&
                      (unsigned char)out.ptr[2] == 0xff);
            }
            seen_b++;
        } else if (k == AST_LOCATOR) {
            str_t out = {0};
            CHECK(type_decode_string(arena, &ast, (node_id_t)i, &out) == STRING_OK);
            if (seen_p == 0) {
                CHECK(out.len == 3 && memcmp(out.ptr, "a\\b", 3) == 0);
            } else {
                CHECK(out.len == 6 && memcmp(out.ptr, "/tmp/\n", 6) == 0);
            }
            seen_p++;
        }
    }
    CHECK(seen_b == 2);
    CHECK(seen_p == 2);
    arena_destroy(arena);
}

int main(void) {
    RUN(test_decode_string_escapes);
    RUN(test_decode_bytes_and_locator);
    return test_failures != 0;
}
