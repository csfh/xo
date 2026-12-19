/*
 * tests/test_parse.c - Parser tests for node ids, width tags, and recovery.
 *
 * Golden output lives in tests/parse and is checked by tests/test_parse.sh.
 * These tests walk the node store directly: every child id names a node,
 * width-tag and append flags are recorded, and a syntax
 * error does not drop a later statement. They also check what the dump
 * cannot show: postfix and write-target spans cover their base, recovery
 * inside a function literal stays bounded, an allocation failure yields an
 * empty tree, and ast_print() reports a print stack it could not allocate.
 */

#include <stdio.h>
#include <string.h>

#include "base/arena.h"
#include "base/str.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "test.h"

static ast_t parse_text(arena_t *arena, const char *text, diag_array_t *diags) {
    str_t src = str_from_cstr(text);
    token_array_t tokens = lex_file(arena, src, diags);
    return parse_tokens(arena, src, &tokens, diags);
}

static bool child_ok(const ast_t *ast, node_id_t id) {
    if (id == NODE_NONE) {
        return true;
    }
    return (size_t)id < ast->nodes.len;
}

/* The id of `node`, which points into `ast->nodes`. */
static node_id_t id_of(const ast_t *ast, const ast_node_t *node) {
    return (node_id_t)(node - ast->nodes.items);
}

/* 1-based line and column of the first token of `node`. */
static uint32_t line_of(const ast_t *ast, const ast_node_t *node) {
    return ast->tokens[node->first_token].line;
}

static uint32_t col_of(const ast_t *ast, const ast_node_t *node) {
    return ast->tokens[node->first_token].col;
}

static const ast_node_t *nth_kind(const ast_t *ast, ast_kind_t kind, int nth) {
    int seen = 0;
    for (size_t i = 0; i < ast->nodes.len; i++) {
        if (ast->nodes.items[i].kind != kind) {
            continue;
        }
        if (seen == nth) {
            return &ast->nodes.items[i];
        }
        seen++;
    }
    return nullptr;
}

static bool ident_is(const ast_t *ast, node_id_t id, const char *name) {
    const ast_node_t *node = ast_get(ast, id);
    if (node == nullptr || node->kind != AST_IDENT) {
        return false;
    }
    return str_eq_cstr(ast_node_text(ast, id), name);
}

/* Binding a handful of names grows the node buffer; every child id stays valid. */
static void test_child_ids_valid(void) {
    arena_t *arena = arena_create(1024);
    REQUIRE(arena != nullptr);
    diag_array_t diags = {0};
    const char *text = "~ a = 1\n~ b = 2\n~ c = 3\n~ d = 4\n"
                       "~ e = 5\n~ f = 6\n~ g = 7\n~ h = 8\n";
    ast_t ast = parse_text(arena, text, &diags);
    REQUIRE(!ast.oom);
    REQUIRE(ast.nodes.len > 8);
    CHECK(diags.len == 0);
    CHECK(ast.nodes.items[0].kind == AST_FILE);
    for (size_t i = 0; i < ast.nodes.len; i++) {
        const ast_node_t *node = &ast.nodes.items[i];
        CHECK(child_ok(&ast, node->a));
        CHECK(child_ok(&ast, node->b));
        CHECK(child_ok(&ast, node->c));
        node_list_t kids = ast_kids(&ast, (node_id_t)i);
        for (uint32_t k = 0; k < kids.len; k++) {
            CHECK(kids.items[k] != NODE_NONE);
            CHECK(child_ok(&ast, kids.items[k]));
        }
    }
    arena_destroy(arena);
}

static void test_width_append_flags(void) {
    arena_t *arena = arena_create(4096);
    REQUIRE(arena != nullptr);
    diag_array_t diags = {0};
    const char *text = "~ a[] = 1\n"
                       "~ n = <i32> 7\n"
                       "~ neg = <i32> -7\n"
                       "~ u = <nope> 1\n"
                       "~ c = <i32> x\n";
    ast_t ast = parse_text(arena, text, &diags);
    REQUIRE(!ast.oom);
    CHECK(diags.len == 0);

    const ast_node_t *index = nth_kind(&ast, AST_INDEX, 0);
    REQUIRE(index != nullptr);
    CHECK((index->flags & AST_F_APPEND) != 0);
    CHECK(index->b == NODE_NONE);
    CHECK(ident_is(&ast, index->a, "a"));

    const ast_node_t *positive = nth_kind(&ast, AST_TAGGED, 0);
    REQUIRE(positive != nullptr);
    CHECK((positive->flags & AST_F_KNOWN_WIDTH) != 0);
    CHECK((positive->flags & AST_F_NEGATIVE) == 0);
    CHECK(ident_is(&ast, positive->a, "i32"));

    const ast_node_t *negative = nth_kind(&ast, AST_TAGGED, 1);
    REQUIRE(negative != nullptr);
    CHECK((negative->flags & AST_F_KNOWN_WIDTH) != 0);
    CHECK((negative->flags & AST_F_NEGATIVE) != 0);
    CHECK(ident_is(&ast, negative->a, "i32"));

    const ast_node_t *unknown = nth_kind(&ast, AST_TAGGED, 2);
    REQUIRE(unknown != nullptr);
    CHECK((unknown->flags & AST_F_KNOWN_WIDTH) == 0);
    CHECK(ident_is(&ast, unknown->a, "nope"));

    const ast_node_t *cast = nth_kind(&ast, AST_CAST, 0);
    REQUIRE(cast != nullptr);
    CHECK((cast->flags & AST_F_KNOWN_WIDTH) != 0);
    CHECK(ident_is(&ast, cast->a, "i32"));
    CHECK(ident_is(&ast, cast->b, "x"));

    arena_destroy(arena);
}

/* A bad line and a bad block still leave the statement that follows them. */
static void test_recovery_keeps_later_statement(void) {
    arena_t *arena = arena_create(4096);
    REQUIRE(arena != nullptr);
    diag_array_t diags = {0};
    const char *text = "~\n? c {\n~\n}\n~ y = 1\n";
    ast_t ast = parse_text(arena, text, &diags);
    REQUIRE(!ast.oom);
    CHECK(diags.len >= 2);
    CHECK(ast.nodes.items[0].kind == AST_FILE);

    bool saw_y = false;
    for (size_t i = 0; i < ast.nodes.len; i++) {
        if (ast.nodes.items[i].kind == AST_IDENT &&
            str_eq_cstr(ast_node_text(&ast, (node_id_t)i), "y")) {
            saw_y = true;
        }
    }
    CHECK(saw_y);
    arena_destroy(arena);
}

/* 1001 groups must diagnose once and still print, instead of overflowing. */
static void test_nesting_limit(void) {
    arena_t *arena = arena_create(4 * 1024 * 1024);
    REQUIRE(arena != nullptr);
    char *text = arena_alloc(arena, 1001 + 1 + 1001 + 2);
    REQUIRE(text != nullptr);
    memset(text, '(', 1001);
    text[1001] = '1';
    memset(text + 1002, ')', 1001);
    text[2003] = '\n';
    text[2004] = '\0';

    diag_array_t diags = {0};
    ast_t ast = parse_text(arena, text, &diags);
    REQUIRE(!ast.oom);
    CHECK(ast.nodes.len > 0);
    int deep = 0;
    for (size_t i = 0; i < diags.len; i++) {
        if (strcmp(diags.items[i].message, "nesting too deep") == 0) {
            deep++;
        }
    }
    CHECK(deep == 1);

    FILE *out = tmpfile();
    REQUIRE(out != nullptr);
    CHECK(ast_print(&ast, out));
    fflush(out);
    CHECK(ftell(out) > 0);
    fclose(out);
    arena_destroy(arena);
}

/* A long field chain is a deep tree. Printing it must not recurse. */
static void test_print_long_chain(void) {
    arena_t *arena = arena_create(8 * 1024 * 1024);
    REQUIRE(arena != nullptr);
    enum { LINKS = 4000 };
    size_t bytes = (size_t)LINKS * 2 + 2;
    char *text = arena_alloc(arena, bytes);
    REQUIRE(text != nullptr);
    text[0] = 'a';
    for (int i = 0; i < LINKS; i++) {
        text[1 + (size_t)i * 2] = '.';
        text[2 + (size_t)i * 2] = 'b';
    }
    text[1 + (size_t)LINKS * 2] = '\0';

    diag_array_t diags = {0};
    ast_t ast = parse_text(arena, text, &diags);
    REQUIRE(!ast.oom);
    CHECK(diags.len == 0);
    CHECK(ast.nodes.len > (size_t)LINKS);

    FILE *out = tmpfile();
    REQUIRE(out != nullptr);
    CHECK(ast_print(&ast, out));
    fflush(out);
    CHECK(ftell(out) > 0);
    fclose(out);
    arena_destroy(arena);
}

static void test_node_text_covers_span(void) {
    arena_t *arena = arena_create(1024);
    REQUIRE(arena != nullptr);
    diag_array_t diags = {0};
    ast_t ast = parse_text(arena, "~ name = 1\n", &diags);
    REQUIRE(!ast.oom);
    CHECK(diags.len == 0);
    const ast_node_t *bind = nth_kind(&ast, AST_TILDE_BIND, 0);
    REQUIRE(bind != nullptr);
    CHECK(str_eq_cstr(ast_node_text(&ast, id_of(&ast, bind)), "~ name = 1"));
    arena_destroy(arena);
}

/* True when some ident node in `ast` has the text `name`. */
static bool has_ident(const ast_t *ast, const char *name) {
    for (size_t i = 0; i < ast->nodes.len; i++) {
        if (ast->nodes.items[i].kind == AST_IDENT &&
            str_eq_cstr(ast_node_text(ast, (node_id_t)i), name)) {
            return true;
        }
    }
    return false;
}

/* True when `diags` holds `message`. */
static bool has_diag(const diag_array_t *diags, const char *message) {
    for (size_t i = 0; i < diags->len; i++) {
        if (strcmp(diags->items[i].message, message) == 0) {
            return true;
        }
    }
    return false;
}

/* A field, call, or index node's span starts at its base, not at its operator. */
static void test_postfix_spans_cover_base(void) {
    arena_t *arena = arena_create(4096);
    REQUIRE(arena != nullptr);
    diag_array_t diags = {0};
    ast_t ast = parse_text(arena, "a.b()[2] + 1\n~ c.d[3] = 4\n", &diags);
    REQUIRE(!ast.oom);
    CHECK(diags.len == 0);

    const ast_node_t *field = nth_kind(&ast, AST_FIELD, 0);
    REQUIRE(field != nullptr);
    CHECK(str_eq_cstr(ast_node_text(&ast, id_of(&ast, field)), "a.b"));
    CHECK(line_of(&ast, field) == 1 && col_of(&ast, field) == 1);

    const ast_node_t *call = nth_kind(&ast, AST_CALL, 0);
    REQUIRE(call != nullptr);
    CHECK(str_eq_cstr(ast_node_text(&ast, id_of(&ast, call)), "a.b()"));
    CHECK(col_of(&ast, call) == 1);

    const ast_node_t *index = nth_kind(&ast, AST_INDEX, 0);
    REQUIRE(index != nullptr);
    CHECK(str_eq_cstr(ast_node_text(&ast, id_of(&ast, index)), "a.b()[2]"));
    CHECK(col_of(&ast, index) == 1);

    const ast_node_t *binary = nth_kind(&ast, AST_BINARY, 0);
    REQUIRE(binary != nullptr);
    CHECK(str_eq_cstr(ast_node_text(&ast, id_of(&ast, binary)), "a.b()[2] + 1"));

    /* Write targets: `~ c.d[3] = 4`. */
    const ast_node_t *target_field = nth_kind(&ast, AST_FIELD, 1);
    REQUIRE(target_field != nullptr);
    CHECK(str_eq_cstr(ast_node_text(&ast, id_of(&ast, target_field)), "c.d"));
    const ast_node_t *target_index = nth_kind(&ast, AST_INDEX, 1);
    REQUIRE(target_index != nullptr);
    CHECK(str_eq_cstr(ast_node_text(&ast, id_of(&ast, target_index)), "c.d[3]"));
    CHECK(line_of(&ast, target_index) == 2 && col_of(&ast, target_index) == 3);
    arena_destroy(arena);
}

/*
 * A comma inside a function literal's body is not the enclosing call's
 * comma. Recovery must stay bounded and keep the binding after the call.
 */
static void test_recovery_in_function_body(void) {
    arena_t *arena = arena_create(4096);
    REQUIRE(arena != nullptr);
    diag_array_t diags = {0};
    ast_t ast = parse_text(arena, "f(() {\n,\n})\n~ y = 1\n", &diags);
    REQUIRE(!ast.oom);
    CHECK(diags.len >= 1 && diags.len <= 3);
    CHECK(!has_diag(&diags, "internal parser limit"));
    CHECK(has_ident(&ast, "y"));
    const ast_node_t *bind = nth_kind(&ast, AST_TILDE_BIND, 0);
    REQUIRE(bind != nullptr);
    CHECK(line_of(&ast, bind) == 4);

    diag_array_t two = {0};
    ast_t ast2 = parse_text(arena, "f(() {\na, b\n})\n", &two);
    REQUIRE(!ast2.oom);
    CHECK(two.len == 1);
    if (two.len == 1) {
        CHECK(two.items[0].line == 2 && two.items[0].col == 2);
    }
    arena_destroy(arena);
}

/*
 * An arena allocation failure (the copies of the nodes and the child
 * lists, or a diagnostic) returns an empty tree with `oom` set, never a
 * partial one.
 */
static void test_oom_tree_is_empty(void) {
    const char *text = "~ a = f(1, 2, 3)\n? a {\n~ b = [1, 2, 3, 4]\n}\n| a {\n1 {\n}\n}\n";
    int failed = 0;
    for (int countdown = 0; countdown < 64; countdown++) {
        arena_t *arena = arena_create(256);
        REQUIRE(arena != nullptr);
        diag_array_t diags = {0};
        str_t src = str_from_cstr(text);
        token_array_t tokens = lex_file(arena, src, &diags);
        if (tokens.len == 0 || tokens.items[tokens.len - 1].kind != TOK_EOF) {
            arena_destroy(arena);
            continue;
        }
        arena_test_fail_after(countdown);
        ast_t ast = parse_tokens(arena, src, &tokens, &diags);
        arena_test_fail_after(-1);
        if (ast.oom) {
            failed++;
            CHECK(ast.nodes.len == 0 && ast.kids == nullptr && ast.nkids == 0);
            FILE *out = tmpfile();
            REQUIRE(out != nullptr);
            CHECK(ast_print(&ast, out));
            fflush(out);
            CHECK(ftell(out) == 0);
            fclose(out);
        }
        arena_destroy(arena);
    }
    /* At least one countdown must have hit the parse. */
    CHECK(failed > 0);
}

void parse_test_fail_growth_after(int count);

/*
 * Fails each growth of the parser's scratch buffers (nodes, the child
 * stack, and the child-list pool) in turn. Each failure returns an empty
 * tree; once no growth fails the tree is whole. LeakSanitizer checks the
 * buffers are freed on every path.
 */
static void test_growth_failure_is_empty_tree(void) {
    static char text[400 * 20 + 1];
    text[0] = '\0';
    for (int i = 0; i < 400; i++) {
        strcat(text, "~ a = f(1, [2, 3])\n");
    }
    arena_t *arena = arena_create(1 << 16);
    REQUIRE(arena != nullptr);
    diag_array_t diags = {0};
    str_t src = str_from_cstr(text);
    token_array_t tokens = lex_file(arena, src, &diags);
    REQUIRE(diags.len == 0 && tokens.len > 0);
    int failed = 0;
    bool whole = false;
    for (int countdown = 0; countdown < 64 && !whole; countdown++) {
        parse_test_fail_growth_after(countdown);
        ast_t ast = parse_tokens(arena, src, &tokens, &diags);
        parse_test_fail_growth_after(-1);
        if (ast.oom) {
            failed++;
            CHECK(ast.nodes.len == 0 && ast.kids == nullptr && ast.nkids == 0);
        } else {
            whole = true;
            CHECK(ast.nodes.len == 400 * 9 + 1);
        }
    }
    /* The first allocation of each buffer, then the node buffer doubling twice. */
    CHECK(failed >= 5);
    CHECK(whole);
    CHECK(diags.len == 0);
    arena_destroy(arena);
}

/* A token kind outside token_kind_t is an unexpected token, not undefined behaviour. */
static void test_unknown_token_kind(void) {
    arena_t *arena = arena_create(4096);
    REQUIRE(arena != nullptr);
    token_t items[] = {{.offset = 0, .len = 1, .line = 1, .col = 1, .kind = 200},
                       {.offset = 1, .len = 0, .line = 1, .col = 2, .kind = TOK_EOF}};
    token_array_t tokens = {.items = items, .len = 2, .cap = 2};
    diag_array_t diags = {0};
    ast_t ast = parse_tokens(arena, str_from_cstr("x"), &tokens, &diags);
    REQUIRE(!ast.oom);
    CHECK(diags.len == 1 && strcmp(diags.items[0].message, "unexpected token") == 0);
    arena_destroy(arena);
}

/* ast_print() returns false when its frame stack cannot be allocated. */
static void test_print_reports_oom(void) {
    arena_t *arena = arena_create(4096);
    REQUIRE(arena != nullptr);
    diag_array_t diags = {0};
    ast_t ast = parse_text(arena, "~ a = 1\n", &diags);
    REQUIRE(!ast.oom);
    REQUIRE(ast.nodes.len > 0);

    /* Fail the very first allocation so the initial frame stack cannot be created. */
    arena_t *tiny = arena_create(16);
    REQUIRE(tiny != nullptr);
    ast_t starved = ast;
    starved.arena = tiny;
    FILE *out = tmpfile();
    REQUIRE(out != nullptr);
    arena_test_fail_after(0);
    CHECK(!ast_print(&starved, out));
    arena_test_fail_after(-1);
    CHECK(ast_print(&ast, out));
    fclose(out);
    arena_destroy(tiny);
    arena_destroy(arena);
}

/* Fused arm leaders (||, !=, !==) report missing separator, like statement leaders. */
static void test_fused_arm_leaders(void) {
    arena_t *arena = arena_create(4096);
    REQUIRE(arena != nullptr);
    diag_array_t diags = {0};
    const char *text = "| x {\n  || 1\n  != E\n  !== E\n}\n";
    ast_t ast = parse_text(arena, text, &diags);
    REQUIRE(!ast.oom);
    REQUIRE(diags.len == 3);
    CHECK(strcmp(diags.items[0].message, "missing separator after leader") == 0);
    CHECK(diags.items[0].line == 2 && diags.items[0].col == 3);
    CHECK(strcmp(diags.items[1].message, "missing separator after leader") == 0);
    CHECK(diags.items[1].line == 3 && diags.items[1].col == 3);
    CHECK(strcmp(diags.items[2].message, "missing separator after leader") == 0);
    CHECK(diags.items[2].line == 4 && diags.items[2].col == 3);
    arena_destroy(arena);
}

/* `~ a foo` diagnoses the offending token after `a`, and `~ a $` does not double-report. */
static void test_tilde_bad_follow_position(void) {
    arena_t *arena = arena_create(4096);
    REQUIRE(arena != nullptr);
    diag_array_t diags = {0};
    ast_t ast = parse_text(arena, "~ a foo\n", &diags);
    REQUIRE(!ast.oom);
    REQUIRE(diags.len == 1);
    CHECK(strcmp(diags.items[0].message, "unexpected token") == 0);
    CHECK(diags.items[0].line == 1 && diags.items[0].col == 5);

    diag_array_t stray = {0};
    ast_t ast2 = parse_text(arena, "~ a $\n", &stray);
    REQUIRE(!ast2.oom);
    REQUIRE(stray.len == 1);
    CHECK(strcmp(stray.items[0].message, "unexpected character") == 0);
    CHECK(stray.items[0].line == 1 && stray.items[0].col == 5);
    arena_destroy(arena);
}

/* ast_node_text() and ast_print() guard against out-of-range or inverted token spans. */
static void test_ast_bad_token_bounds(void) {
    arena_t *arena = arena_create(4096);
    REQUIRE(arena != nullptr);
    diag_array_t diags = {0};
    ast_t ast = parse_text(arena, "~ a = 1\n", &diags);
    REQUIRE(!ast.oom && ast.nodes.len > 0);

    ast_node_t *nodes = arena_alloc(arena, ast.nodes.len * sizeof *nodes);
    REQUIRE(nodes != nullptr);
    memcpy(nodes, ast.nodes.items, ast.nodes.len * sizeof *nodes);

    ast_t inverted = ast;
    inverted.nodes.items = nodes;
    nodes[0].first_token = 2;
    nodes[0].last_token = 1;
    CHECK(ast_node_text(&inverted, 0).len == 0);

    ast_t oob = ast;
    oob.nodes.items = nodes;
    nodes[0].first_token = ast.ntokens + 5;
    nodes[0].last_token = ast.ntokens + 5;
    FILE *out = tmpfile();
    REQUIRE(out != nullptr);
    CHECK(ast_print(&oob, out));
    oob.tokens = nullptr;
    oob.ntokens = 0;
    CHECK(ast_print(&oob, out));
    fclose(out);
    arena_destroy(arena);
}

int main(void) {
    RUN(test_child_ids_valid);
    RUN(test_width_append_flags);
    RUN(test_recovery_keeps_later_statement);
    RUN(test_node_text_covers_span);
    RUN(test_nesting_limit);
    RUN(test_print_long_chain);
    RUN(test_postfix_spans_cover_base);
    RUN(test_recovery_in_function_body);
    RUN(test_oom_tree_is_empty);
    RUN(test_growth_failure_is_empty_tree);
    RUN(test_unknown_token_kind);
    RUN(test_print_reports_oom);
    RUN(test_fused_arm_leaders);
    RUN(test_tilde_bad_follow_position);
    RUN(test_ast_bad_token_bounds);
    return test_failures == 0 ? 0 : 1;
}
