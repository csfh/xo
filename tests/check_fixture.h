/*
 * tests/check_fixture.h - Lexes, parses and checks a source string, for the
 * front-end tests of contracts.
 */

#ifndef XO_TESTS_CHECK_FIXTURE_H
#define XO_TESTS_CHECK_FIXTURE_H

#include <string.h>

#include "base/arena.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "test.h"
#include "types/check.h"

typedef struct checked_t {
    arena_t *arena;
    ast_t ast;
    check_t check;
    diag_array_t diags;
} checked_t;

/* Free with arena_destroy(c->arena); `c->arena` is NULL when out of memory. */
[[maybe_unused]] static void checked_source(checked_t *c, const char *text) {
    *c = (checked_t){.arena = arena_create(256 * 1024)};
    if (c->arena == nullptr) {
        return;
    }
    str_t src = {.ptr = text, .len = strlen(text)};
    token_array_t toks = lex_file(c->arena, src, &c->diags);
    c->ast = parse_tokens(c->arena, src, &toks, &c->diags);
    /* As the command does: a tree with errors is still resolved and checked. */
    c->check = check_file(c->arena, &c->ast, &c->diags);
}

/* True when some diagnostic holds `part`. */
[[maybe_unused]] static bool reported(const checked_t *c, const char *part) {
    for (size_t i = 0; i < c->diags.len; i++) {
        if (strstr(c->diags.items[i].message, part) != nullptr) {
            return true;
        }
    }
    return false;
}

#endif
