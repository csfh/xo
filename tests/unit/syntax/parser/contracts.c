/*
 * tests/unit/syntax/parser/contracts.c - Unit tests for
 * src/syntax/parser/contracts.c.
 */

#include <string.h>

#include "base/arena.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "test.h"

typedef struct counts_t {
    size_t diags;
    size_t functions;
    size_t ifs;
    size_t loops;
    size_t indices;
    size_t clauses;
    size_t requires; /* "?" */
    size_t ensures;  /* "^" */
    size_t errors;   /* "!" */
} counts_t;

static counts_t parse(const char *text) {
    counts_t n = {0};
    arena_t *arena = arena_create(64 * 1024);
    if (arena == nullptr) {
        n.diags = SIZE_MAX;
        return n;
    }
    str_t src = {.ptr = text, .len = strlen(text)};
    diag_array_t diags = {0};
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    n.diags = diags.len;
    for (size_t i = 0; i < ast.nodes.len; i++) {
        const ast_node_t *node = &ast.nodes.items[i];
        n.functions += node->kind == AST_FUNCTION ? 1 : 0;
        n.ifs += node->kind == AST_IF ? 1 : 0;
        n.loops += node->kind == AST_LOOP ? 1 : 0;
        n.indices += node->kind == AST_INDEX ? 1 : 0;
        if (node->kind == AST_CONTRACT) {
            n.clauses++;
            n.requires += node->op == TOK_QUESTION ? 1 : 0;
            n.ensures += node->op == TOK_CARET ? 1 : 0;
            n.errors += node->op == TOK_BANG ? 1 : 0;
        }
    }
    arena_destroy(arena);
    return n;
}

static void test_function_clauses(void) {
    counts_t n = parse("$ f = (x, lo) [? lo > 0, ? x > lo, ^ . > 0, ! . == 'no'] {\n  ^ x\n}\n");
    CHECK(n.diags == 0);
    CHECK(n.functions == 1 && n.clauses == 4);
    CHECK(n.requires == 2 && n.ensures == 1 && n.errors == 1);

    n = parse("$ f = (x) [\n  ? x > 0,\n  ^ . >= x &&\n    . > 0\n] {\n  ^ x\n}\n");
    CHECK(n.diags == 0);
    CHECK(n.functions == 1 && n.requires == 1 && n.ensures == 1);

    /* Empty contract list and free newline placement around `[` / `]` / `{`. */
    n = parse("$ f = (a, b) []\n{\n  ^ a + b\n}\n");
    CHECK(n.diags == 0 && n.functions == 1 && n.clauses == 0);

    n = parse("$ f = (a, b)\n[\n  ? b > 0\n]\n{\n  ^ a / b\n}\n");
    CHECK(n.diags == 0 && n.functions == 1 && n.requires == 1);

    /* XOR `^` works naturally inside bracketed clauses. */
    n = parse("$ f = (a, b) [? a ^ b > 0, ^ . == a ^ b] {\n  ^ a ^ b\n}\n");
    CHECK(n.diags == 0 && n.functions == 1 && n.requires == 1 && n.ensures == 1);
}

static void test_loop_and_shape_clauses(void) {
    counts_t n = parse("~ s = 0\n* i: 0..3 [? s >= 0, ? s < 100] {\n  ~ s = s + i\n}\n");
    CHECK(n.diags == 0 && n.loops == 1 && n.requires == 2);

    n = parse("* i < 3 [\n  ? i >= 0\n] {\n}\n");
    CHECK(n.diags == 0 && n.loops == 1 && n.requires == 1);

    n = parse("* [? | ] {\n}\n");
    CHECK(n.diags == 0 && n.loops == 1 && n.requires == 1);

    n = parse("% Range [? .lo <= .hi, ? .lo >= 0] {\n  ~ lo\n  ~ hi\n}\n");
    CHECK(n.diags == 0 && n.requires == 2 && n.ifs == 0);

    n = parse("% Range []\n{\n  ~ lo\n}\n");
    CHECK(n.diags == 0 && n.clauses == 0);
}

/* Indexing, groups, XOR, and conditionals stay unambiguous. */
static void test_lookalikes(void) {
    /* A group, then a conditional. */
    counts_t n = parse("$ a = 1\n$ b = (a)\n? b > 0 {\n}\n");
    CHECK(n.diags == 0 && n.clauses == 0 && n.functions == 0 && n.ifs == 1);
    /* "^" after a group is XOR. */
    n = parse("$ a = 1\n$ b = (a) ^ 3\n");
    CHECK(n.diags == 0 && n.clauses == 0 && n.functions == 0);
    /* Indexing a grouped expression. */
    n = parse("$ xs = [1, 2]\n$ v = (xs)[0]\n");
    CHECK(n.diags == 0 && n.clauses == 0 && n.functions == 0 && n.indices == 1);
    /* Group followed by list statement on next line. */
    n = parse("$ a = 1\n$ b = (a)\n[1, 2]\n");
    CHECK(n.diags == 0 && n.clauses == 0 && n.functions == 0);
    /* Iterating an indexed list in a loop, with and without invariants. */
    n = parse("$ xs = [[1, 2]]\n* x: xs[0] {\n}\n");
    CHECK(n.diags == 0 && n.loops == 1 && n.indices == 1 && n.clauses == 0);
    n = parse("$ xs = [[1, 2]]\n~ s = 0\n* x: xs[0] [? s >= 0] {\n  ~ s = s + x\n}\n");
    CHECK(n.diags == 0 && n.loops == 1 && n.indices == 1 && n.requires == 1);
    /* A conditional after a shape. */
    n = parse("% P {\n  ~ x\n}\n? | {\n}\n");
    CHECK(n.diags == 0 && n.clauses == 0 && n.ifs == 1);
}

/* A bare "." is the value; ".lo" is a field; "0.5" is a number. */
static void test_receiver_forms(void) {
    counts_t n = parse("$ f = (x) [\n"
                       "  ^ . >= 0.5 && . < x,\n"
                       "  ^ .lo <= .hi,\n"
                       "  ^ . == x\n"
                       "] {\n  ^ x\n}\n");
    CHECK(n.diags == 0 && n.ensures == 3);
}

static void test_bad_clauses(void) {
    /* Non-'?' clauses on loops and shapes. */
    CHECK(parse("~ s = 0\n* s < 3 [? s >= 0, ^ . > 0] {\n}\n").diags > 0);
    CHECK(parse("% P [! .x > 0] {\n  ~ x\n}\n").diags > 0);
    /* Missing expression after leader. */
    CHECK(parse("$ f = (x) [? ] {\n  ^ x\n}\n").diags > 0);
    /* Missing comma between clauses. */
    CHECK(parse("$ f = (x) [? x > 0 ? x < 10] {\n  ^ x\n}\n").diags > 0);
    /* Trailing comma is disallowed like all xo comma lists. */
    CHECK(parse("$ f = (x) [? x > 0,] {\n  ^ x\n}\n").diags > 0);
    /* Missing leader on shape invariant. */
    CHECK(parse("% P [.x > 0] {\n  ~ x\n}\n").diags > 0);
    /* Old outside-bracket syntax is rejected. */
    CHECK(parse("$ f = (x)\n  ? x > 0\n{\n  ^ x\n}\n").diags > 0);
}

int main(void) {
    RUN(test_function_clauses);
    RUN(test_loop_and_shape_clauses);
    RUN(test_lookalikes);
    RUN(test_receiver_forms);
    RUN(test_bad_clauses);
    return test_failures != 0;
}
