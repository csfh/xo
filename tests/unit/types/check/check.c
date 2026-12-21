/*
 * tests/unit/types/check/check.c - Unit tests for the check stage (src/types).
 *
 * Golden output lives in tests/golden/check and is checked by tests/golden/check.sh.
 * These tests cover what the dump cannot show: the fixed type ids and
 * interning, literal edge cases, the per-instance lookup helpers, that
 * checking never mutates the tree, the AST_ASSIGN path for an identifier
 * target (which the parser never builds, so the test makes one), and that
 * an allocation failure anywhere in the check is reported and never crashes.
 */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/arena.h"
#include "base/str.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "test.h"
#include "types/check.h"
#include "types/scope.h"
#include "types/types.h"

static ast_t parse_text(arena_t *arena, const char *text, diag_array_t *diags) {
    str_t src = str_from_cstr(text);
    token_array_t tokens = lex_file(arena, src, diags);
    return parse_tokens(arena, src, &tokens, diags);
}

/* The id of the `nth` node of `kind` (0-based), or NODE_NONE. */
static node_id_t nth_kind(const ast_t *ast, ast_kind_t kind, int nth) {
    int seen = 0;
    for (size_t i = 0; i < ast->nodes.len; i++) {
        if (ast->nodes.items[i].kind != kind) {
            continue;
        }
        if (seen == nth) {
            return (node_id_t)i;
        }
        seen++;
    }
    return NODE_NONE;
}

/* True when some diagnostic's message contains `needle`. */
static bool has_diag(const diag_array_t *diags, const char *needle) {
    for (size_t i = 0; i < diags->len; i++) {
        if (strstr(diags->items[i].message, needle) != nullptr) {
            return true;
        }
    }
    return false;
}

static void test_fixed_types_and_interning(void) {
    arena_t *arena = arena_create(4096);
    REQUIRE(arena != nullptr);
    type_table_t table;
    REQUIRE(type_table_init(&table, arena));
    CHECK(table.types.len == TYPE_FIRST_FN);
    CHECK(type_get(&table, TYPE_I32)->kind == TYPE_KIND_INT);
    CHECK(type_get(&table, TYPE_I32)->bits == 32);
    CHECK(type_get(&table, TYPE_I32)->is_signed);
    CHECK(!type_get(&table, TYPE_UI16)->is_signed);
    CHECK(type_get(&table, TYPE_F32)->kind == TYPE_KIND_FLOAT);

    /* A primitive interned with zero-initialized unused fields still matches its fixed id. */
    CHECK(type_intern(&table, (type_t){.kind = TYPE_KIND_INT, .is_signed = true, .bits = 16}) ==
          TYPE_I16);
    CHECK(type_intern(&table, (type_t){.kind = TYPE_KIND_BOOL, .bits = 99}) == TYPE_BOOL);
    CHECK(type_fn(&table, NODE_NONE) == TYPE_NONE);
    type_id_t f = type_fn(&table, 7);
    CHECK(f == TYPE_FIRST_FN);
    CHECK(type_fn(&table, 7) == f);
    CHECK(type_fn(&table, 8) != f);
    CHECK(type_fn_node(&table, f) == 7);
    CHECK(type_fn_node(&table, TYPE_I64) == NODE_NONE);

    CHECK(type_from_width_name(STR("byte")) == TYPE_UI8);
    CHECK(type_from_width_name(STR("ui64")) == TYPE_UI64);
    CHECK(type_from_width_name(STR("i128")) == TYPE_NONE);

    char buf[32];
    CHECK(strcmp(type_name(&table, f, buf, sizeof buf), "fn#7") == 0);
    CHECK(strcmp(type_name(nullptr, TYPE_UI8, buf, sizeof buf), "ui8") == 0);
    CHECK(strcmp(type_name(&table, TYPE_ERROR, buf, sizeof buf), "<error>") == 0);
    CHECK(strcmp(type_name(&table, 999, buf, sizeof buf), "<none>") == 0);

    CHECK(type_is_primitive(TYPE_BOOL) && !type_is_numeric(TYPE_BOOL));
    CHECK(type_is_signed_int(TYPE_I8) && !type_is_signed_int(TYPE_UI8));
    CHECK(!type_is_primitive(f) && !type_is_primitive(TYPE_UNIT));
    arena_destroy(arena);
}

/*
 * The status and type of the one literal in `$ x = <text>`, checked as the
 * operand of a unary minus when `negated` is true.
 */
static literal_status_t literal_as(const char *text, bool negated, type_id_t *type) {
    arena_t *arena = arena_create(4096);
    char source[256];
    snprintf(source, sizeof source, "$ x = %s\n", text);
    diag_array_t diags = {0};
    ast_t ast = parse_text(arena, source, &diags);
    node_id_t id = nth_kind(&ast, AST_TAGGED, 0);
    if (id == NODE_NONE) {
        id = nth_kind(&ast, AST_NUMBER, 0);
    }
    literal_status_t status = type_check_literal(&ast, id, negated, type);
    arena_destroy(arena);
    return status;
}

/* literal_as() for a literal that is not negated. */
static literal_status_t literal_of(const char *text, type_id_t *type) {
    return literal_as(text, false, type);
}

static void test_literals(void) {
    type_id_t type = TYPE_NONE;
    CHECK(literal_of("0xE", &type) == LITERAL_OK && type == TYPE_I64);
    CHECK(literal_of("1e3", &type) == LITERAL_OK && type == TYPE_F64);
    CHECK(literal_of("0b1_0", &type) == LITERAL_OK && type == TYPE_I64);
    CHECK(literal_of("9223372036854775807", &type) == LITERAL_OK);
    CHECK(literal_of("9223372036854775808", &type) == LITERAL_OUT_OF_RANGE && type == TYPE_I64);
    CHECK(literal_of("99999999999999999999999", &type) == LITERAL_OUT_OF_RANGE);
    CHECK(literal_of("<i64> -9223372036854775808", &type) == LITERAL_OK && type == TYPE_I64);
    CHECK(literal_of("<i64> -9223372036854775809", &type) == LITERAL_OUT_OF_RANGE);
    CHECK(literal_of("<ui64> 18446744073709551615", &type) == LITERAL_OK && type == TYPE_UI64);
    CHECK(literal_of("<ui64> 18446744073709551616", &type) == LITERAL_OUT_OF_RANGE);
    CHECK(literal_of("<i8> -128", &type) == LITERAL_OK && type == TYPE_I8);
    CHECK(literal_of("<i8> 128", &type) == LITERAL_OUT_OF_RANGE && type == TYPE_I8);
    CHECK(literal_of("<ui8> -0", &type) == LITERAL_OK);
    CHECK(literal_of("<ui8> -1", &type) == LITERAL_OUT_OF_RANGE);
    CHECK(literal_of("<i16> 0x7fff", &type) == LITERAL_OK && type == TYPE_I16);
    CHECK(literal_of("<i16> 0x8000", &type) == LITERAL_OUT_OF_RANGE);
    CHECK(literal_of("<f32> 3.4e38", &type) == LITERAL_OK && type == TYPE_F32);
    CHECK(literal_of("<f32> 3.5e38", &type) == LITERAL_OUT_OF_RANGE);
    CHECK(literal_of("<f64> 7", &type) == LITERAL_OK && type == TYPE_F64);
    CHECK(literal_of("<i32> 2.5", &type) == LITERAL_FLOAT_TO_INT);
    CHECK(literal_of("<nope> 1", &type) == LITERAL_UNKNOWN_TAG && type == TYPE_ERROR);
    /* The operand of a unary minus is range-checked as the negated value. */
    CHECK(literal_as("9223372036854775808", true, &type) == LITERAL_OK && type == TYPE_I64);
    CHECK(literal_as("9223372036854775809", true, &type) == LITERAL_OUT_OF_RANGE);
    CHECK(literal_as("<i8> 128", true, &type) == LITERAL_OK && type == TYPE_I8);
    CHECK(literal_as("<i8> -128", true, &type) == LITERAL_OUT_OF_RANGE && type == TYPE_I8);
    CHECK(literal_as("<i8> -127", true, &type) == LITERAL_OK);
    CHECK(literal_as("1.5", true, &type) == LITERAL_OK && type == TYPE_F64);
    /* Not for an unsigned type: negating it is the checker's error. */
    CHECK(literal_as("<ui8> 5", true, &type) == LITERAL_OK && type == TYPE_UI8);
    CHECK(literal_as("<ui8> -1", true, &type) == LITERAL_OUT_OF_RANGE);
    CHECK(literal_of("0x", &type) == LITERAL_NO_DIGITS);
    CHECK(literal_of("0b_", &type) == LITERAL_NO_DIGITS);
    /* Lexer splits `0b2` into `0b` and `2`, so test LITERAL_BAD_DIGIT via a synthetic token. */
    {
        arena_t *arena = arena_create(256);
        REQUIRE(arena != nullptr);
        token_t toks[2] = {
            {.offset = 0, .len = 3, .line = 1, .col = 1, .kind = TOK_NUMBER},
            {.offset = 3, .len = 0, .line = 1, .col = 4, .kind = TOK_EOF},
        };
        ast_node_t node = {.kind = AST_NUMBER, .op = TOK_EOF, .first_token = 0, .last_token = 0,
                           .aux_token = UINT32_MAX, .a = NODE_NONE, .b = NODE_NONE, .c = NODE_NONE};
        ast_t ast = {.arena = arena, .nodes = {.items = &node, .len = 1, .cap = 1},
                     .tokens = toks, .ntokens = 2, .src = STR("0b2")};
        CHECK(type_check_literal(&ast, 0, false, &type) == LITERAL_BAD_DIGIT);
        /* Malformed decimal float tokens must not slip through strtod(). */
        ast.src = STR("1.2.3");
        toks[0].len = 5;
        CHECK(type_check_literal(&ast, 0, false, &type) == LITERAL_BAD_DIGIT);
        ast.src = STR("1e");
        toks[0].len = 2;
        CHECK(type_check_literal(&ast, 0, false, &type) == LITERAL_BAD_DIGIT);
        arena_destroy(arena);
    }

    /* type_is_int_literal() and type_eval_literal(). */
    {
        arena_t *arena = arena_create(4096);
        REQUIRE(arena != nullptr);
        diag_array_t diags = {0};
        ast_t ast = parse_text(arena, "$ a = 128\n$ b = 1.5\n$ c = <f64> 0x1_0000_0000_0000_0000\n",
                               &diags);
        node_id_t n128 = nth_kind(&ast, AST_NUMBER, 0);
        node_id_t n15 = nth_kind(&ast, AST_NUMBER, 1);
        node_id_t nhex = nth_kind(&ast, AST_TAGGED, 0);
        CHECK(type_is_int_literal(&ast, n128));
        CHECK(!type_is_int_literal(&ast, n15));
        CHECK(!type_is_int_literal(&ast, nhex));
        literal_val_t v = {0};
        CHECK(type_eval_literal(&ast, n128, true, TYPE_I8, &v) == LITERAL_OK &&
              (int8_t)v.u == -128);
        CHECK(type_eval_literal(&ast, n15, false, TYPE_NONE, &v) == LITERAL_OK && v.f == 1.5);
        CHECK(type_eval_literal(&ast, nhex, false, TYPE_NONE, &v) == LITERAL_OK &&
              v.f == 18446744073709551616.0);
        arena_destroy(arena);
    }

    /* 128+ byte float literal exercises the malloc() underscore-stripping path. */
    char long_float[200];
    memset(long_float, '_', 140);
    long_float[0] = '1';
    long_float[140] = '.';
    long_float[141] = '5';
    long_float[142] = '\0';
    CHECK(literal_of(long_float, &type) == LITERAL_OK && type == TYPE_F64);

    /* type_check_literal_as() and type_literal_range_deferred(). */
    {
        arena_t *arena = arena_create(4096);
        REQUIRE(arena != nullptr);
        diag_array_t diags = {0};
        ast_t ast = parse_text(arena, "$ a = 18446744073709551615\n$ b = 200\n", &diags);
        node_id_t big = nth_kind(&ast, AST_NUMBER, 0);
        node_id_t small = nth_kind(&ast, AST_NUMBER, 1);
        CHECK(type_literal_range_deferred(&ast, big, false));
        CHECK(!type_literal_range_deferred(&ast, big, true));
        CHECK(!type_literal_range_deferred(&ast, small, false));
        CHECK(type_check_literal_as(&ast, big, false, TYPE_UI64) == LITERAL_OK);
        CHECK(type_check_literal_as(&ast, big, false, TYPE_I64) == LITERAL_OUT_OF_RANGE);
        CHECK(type_check_literal_as(&ast, small, false, TYPE_I8) == LITERAL_OUT_OF_RANGE);
        CHECK(type_check_literal_as(&ast, small, false, TYPE_UI8) == LITERAL_OK);
        arena_destroy(arena);
    }
}

static const char FIB[] = "$ fib = (n) {\n"
                          "  ? n < 2 {\n"
                          "    ^ n\n"
                          "  }\n"
                          "  ^ fib(n - 1) + fib(n - 2)\n"
                          "}\n"
                          "^ fib(10)\n";

static void test_lookup_helpers(void) {
    arena_t *arena = arena_create(16 * 1024);
    REQUIRE(arena != nullptr);
    diag_array_t diags = {0};
    ast_t ast = parse_text(arena, FIB, &diags);
    check_t check = check_file(arena, &ast, &diags);
    REQUIRE(!check.oom);
    CHECK(diags.len == 0);
    REQUIRE(check.instances.len == 2);

    node_id_t fn = nth_kind(&ast, AST_FUNCTION, 0);
    type_id_t i64 = TYPE_I64;
    instance_id_t inst = check_find_instance(&check, (inst_key_t){.fn = {fn}, .args = &i64,
                                                                  .nargs = 1});
    CHECK(inst == 1);
    type_id_t i32 = TYPE_I32;
    CHECK(check_find_instance(&check, (inst_key_t){.fn = {fn}, .args = &i32, .nargs = 1}) ==
          INSTANCE_NONE);
    CHECK(check_find_instance(&check, (inst_key_t){.fn = {0}}) == 0);
    CHECK(check_instance(&check, 0)->return_type == TYPE_I64);
    CHECK(check_instance(&check, 1)->return_type == TYPE_I64);
    CHECK(check_instance(&check, 2) == nullptr);

    /* The parameter is a binding with a slot; its uses name its symbol. */
    node_list_t params = ast_kids(&ast, fn);
    REQUIRE(params.len == 1);
    node_id_t param = params.items[0];
    symbol_id_t n = check_symbol_of(&check, 1, param);
    REQUIRE(n != SYMBOL_NONE);
    CHECK(check.names.symbols.items[n].kind == BIND_PARAM);
    CHECK(check_type_of(&check, 1, param) == TYPE_I64);
    local_slot_t slot = check_slot_of(&check, 1, param);
    CHECK(slot.index == 0 && slot.scope != 0);
    CHECK(check_symbol_of(&check, 0, param) == SYMBOL_NONE);

    node_id_t use = nth_kind(&ast, AST_IDENT, 2); /* the `n` in `n < 2` */
    CHECK(check_symbol_of(&check, 1, use) == n);
    CHECK(check_slot_of(&check, 1, use).index == LOCAL_SLOT_NONE.index);
    CHECK(check_type_of(&check, 1, use) == TYPE_I64);

    /* Every call targets an instance: the recursive ones instance 1. */
    int calls = 0;
    for (size_t i = 0; i < ast.nodes.len; i++) {
        if (ast.nodes.items[i].kind != AST_CALL) {
            continue;
        }
        instance_id_t in_main = check_call_target(&check, 0, (node_id_t)i);
        instance_id_t in_fib = check_call_target(&check, 1, (node_id_t)i);
        CHECK(in_main == 1 || in_fib == 1);
        calls++;
    }
    CHECK(calls == 3);

    /* The binding of `fib` is a global in <main>'s frame. */
    node_id_t bind = nth_kind(&ast, AST_BIND_ITEM, 0);
    symbol_id_t fib = check_symbol_of(&check, 0, bind);
    REQUIRE(fib != SYMBOL_NONE);
    CHECK(check.names.symbols.items[fib].global);
    CHECK(check.names.symbols.items[fib].fn_value == fn);
    CHECK(check_slot_of(&check, 0, bind).scope == 0);
    CHECK(check_type_of(&check, 0, bind) == type_fn(&check.types, fn));
    arena_destroy(arena);
}

static void test_tree_not_mutated(void) {
    arena_t *arena = arena_create(16 * 1024);
    REQUIRE(arena != nullptr);
    diag_array_t diags = {0};
    ast_t ast = parse_text(arena, FIB, &diags);
    size_t bytes = ast.nodes.len * sizeof(ast_node_t);
    ast_node_t *copy = malloc(bytes);
    REQUIRE(copy != nullptr);
    memcpy(copy, ast.nodes.items, bytes);
    node_id_t *kids = malloc(ast.nkids * sizeof *kids);
    REQUIRE(kids != nullptr);
    memcpy(kids, ast.kids, ast.nkids * sizeof *kids);

    check_t check = check_file(arena, &ast, &diags);
    CHECK(!check.oom);
    CHECK(memcmp(copy, ast.nodes.items, bytes) == 0);
    CHECK(memcmp(kids, ast.kids, ast.nkids * sizeof *kids) == 0);
    free(copy);
    free(kids);
    arena_destroy(arena);
}

/*
 * The parser builds AST_ASSIGN only for field, index, and receiver targets.
 * Point a copy of the tree's assign node at the field's base identifier to
 * reach the identifier-target path, which follows the `~` rules.
 */
static void check_assign_to_base(const char *text, const char *expect, bool clean) {
    arena_t *arena = arena_create(16 * 1024);
    REQUIRE(arena != nullptr);
    diag_array_t diags = {0};
    ast_t ast = parse_text(arena, text, &diags);
    REQUIRE(diags.len == 0);
    node_id_t assign = nth_kind(&ast, AST_ASSIGN, 0);
    REQUIRE(assign != NODE_NONE);
    ast_node_t *nodes = arena_alloc(arena, ast.nodes.len * sizeof *nodes);
    REQUIRE(nodes != nullptr);
    memcpy(nodes, ast.nodes.items, ast.nodes.len * sizeof *nodes);
    const ast_node_t *field = &nodes[nodes[assign].a];
    REQUIRE(field->kind == AST_FIELD);
    nodes[assign].a = field->a;
    ast_t edited = ast;
    edited.nodes.items = nodes;

    check_t check = check_file(arena, &edited, &diags);
    REQUIRE(!check.oom);
    if (clean) {
        CHECK(diags.len == 0);
        CHECK(check_type_of(&check, 0, field->a) == TYPE_I64);
        CHECK(check_symbol_of(&check, 0, field->a) != SYMBOL_NONE);
    } else {
        CHECK(diags.len == 1);
        CHECK(has_diag(&diags, expect));
    }
    arena_destroy(arena);
}

static void test_assign_ident_target(void) {
    check_assign_to_base("~ x = 1\n~ x.f = 2\n", "", true);
    check_assign_to_base("$ x = 1\n~ x.f = 2\n", "cannot assign to 'x': it is immutable", false);
    check_assign_to_base("~ x = 1\n~ x.f = |\n", "cannot assign bool to 'x' of type i64", false);
    /* Captures are by value: assigning an outer binding is rejected. */
    check_assign_to_base("~ x = 1\n$ f = () {\n  ~ x.f = 2\n}\nf()\n",
                         "cannot assign to 'x' here: it is captured by value from an enclosing function", false);
    /* An outer function is visible, but bound with `$`. */
    check_assign_to_base("$ g = () {\n  ^ 1\n}\n$ f = () {\n  ~ g.f = 2\n}\nf()\n",
                         "cannot assign to 'g': it is immutable", false);
}

/* A type error in a function specialized twice is reported once. */
static void test_duplicate_diag_merged(void) {
    arena_t *arena = arena_create(16 * 1024);
    REQUIRE(arena != nullptr);
    diag_array_t diags = {0};
    ast_t ast = parse_text(arena,
                           "$ f = (x) {\n"
                           "  ^ <i8> 1 + <i16> 1\n"
                           "}\n"
                           "$ a = f(1)\n"
                           "$ b = f(|)\n",
                           &diags);
    check_t check = check_file(arena, &ast, &diags);
    REQUIRE(!check.oom);
    CHECK(check.instances.len == 3);
    CHECK(diags.len == 1);
    CHECK(has_diag(&diags, "mismatched operand types for '+': i8 and i16"));
    arena_destroy(arena);
}

/*
 * Fails every arena block allocation in turn while checking a program that
 * exercises recursion, re-checks, and diagnostics. Each failure must give
 * `oom`, never a crash, and some countdown must let the check finish.
 */
static void test_oom_is_reported(void) {
    static const char text[] = "# K = 10\n"
                               "$ f = (n) {\n"
                               "  ? n > 1 {\n"
                               "    ^ f(n - 1) * n\n"
                               "  }\n"
                               "  | n {\n"
                               "    0 { ^ K }\n"
                               "    : { ^ 1 }\n"
                               "  }\n"
                               "}\n"
                               "$ g = (n) {\n"
                               "  ^ g(n)\n"
                               "}\n"
                               "~ x = f(5) + <i8> 1\n"
                               "$ y = g(1)\n"
                               "^ f(2.5)\n";
    bool finished = false;
    int failed = 0;
    for (int countdown = 0; countdown < 4000 && !finished; countdown++) {
        /* Tiny blocks, so almost every allocation reaches the hook. */
        arena_t *arena = arena_create(64);
        REQUIRE(arena != nullptr);
        diag_array_t diags = {0};
        ast_t ast = parse_text(arena, text, &diags);
        REQUIRE(!ast.oom);
        arena_test_fail_after(countdown);
        check_t check = check_file(arena, &ast, &diags);
        arena_test_fail_after(-1);
        if (check.oom) {
            failed++;
            FILE *sink = fopen("/dev/null", "w");
            if (sink != nullptr) {
                CHECK(!check_print(&check, sink));
                fclose(sink);
            }
        } else {
            finished = true;
            CHECK(check.instances.len == 4);
            CHECK(has_diag(&diags, "cannot infer the return type of 'g'"));
        }
        arena_destroy(arena);
    }
    CHECK(finished);
    CHECK(failed > 10);
}

/* An unreachable pre-declared function shadowing an outer binding reports only unreachable code. */
static void test_unreachable_shadow_predeclare(void) {
    arena_t *arena = arena_create(4096);
    REQUIRE(arena != nullptr);
    diag_array_t diags = {0};
    ast_t ast = parse_text(arena,
                           "$ f = () {\n"
                           "  ^ 1\n"
                           "}\n"
                           "$ g = () {\n"
                           "  ^ 0\n"
                           "  $ f = () {\n"
                           "    ^ 2\n"
                           "  }\n"
                           "}\n"
                           "g()\n",
                           &diags);
    check_t check = check_file(arena, &ast, &diags);
    REQUIRE(!check.oom);
    CHECK(diags.len == 1);
    CHECK(has_diag(&diags, "unreachable code"));
    CHECK(!has_diag(&diags, "already declared"));
    arena_destroy(arena);
}

/* A '#' constant read at CHECK_MAX_DEPTH must not be poisoned as TYPE_ERROR. */
static void test_constant_at_max_depth(void) {
    arena_t *arena = arena_create(2 * 1024 * 1024);
    REQUIRE(arena != nullptr);
    /* <main> enters 2 frames, each wrapper 3 (check_new_instance, check_stmt, check_expr),
     * and f_N's `^ K` enters 3, reaching depth 6000 right as constant_type(K) runs. */
    enum { N = 1998 };
    size_t cap = (size_t)N * 48 + 256;
    char *src = malloc(cap);
    REQUIRE(src != nullptr);
    size_t pos = 0;
    pos += (size_t)snprintf(src + pos, cap - pos, "# K = 40 + 2\n");
    for (int i = 0; i < N; i++) {
        pos += (size_t)snprintf(src + pos, cap - pos, "$ f%d = (n) {\n  ^ f%d(n)\n}\n", i, i + 1);
    }
    pos += (size_t)snprintf(src + pos, cap - pos,
                            "$ f%d = (n) {\n  ^ K\n}\n"
                            "$ a = f0(1)\n"
                            "$ b = K + 1\n",
                            N);
    diag_array_t diags = {0};
    ast_t ast = parse_text(arena, src, &diags);
    REQUIRE(!ast.oom);
    check_t check = check_file(arena, &ast, &diags);
    REQUIRE(!check.oom);
    CHECK(diags.len == 0);
    node_id_t add = nth_kind(&ast, AST_BINARY, 1);
    REQUIRE(add != NODE_NONE);
    CHECK(check_type_of(&check, 0, add) == TYPE_I64);
    free(src);
    arena_destroy(arena);
}

/* Unary '-' before a tagged literal must not suggest an invalid or unknown tag. */
static void test_unary_tag_suggestions(void) {
    arena_t *arena = arena_create(4096);
    REQUIRE(arena != nullptr);
    diag_array_t diags = {0};
    ast_t ast = parse_text(arena,
                           "$ a = -<nope> 1\n"
                           "$ b = -<i8> -128\n"
                           "$ c = -<i8> 200\n"
                           "$ d = -<ui8> -5\n"
                           "$ e = !<i32> 1\n",
                           &diags);
    check_t check = check_file(arena, &ast, &diags);
    REQUIRE(!check.oom);
    REQUIRE(diags.len == 5);
    CHECK(strstr(diags.items[0].message, "unknown width tag 'nope'") != nullptr);
    CHECK(strstr(diags.items[1].message, "write '<i8> 128'") == nullptr);
    CHECK(strstr(diags.items[2].message, "write '<i8> -200'") == nullptr);
    CHECK(strstr(diags.items[3].message, "write '<ui8> 5'") == nullptr);
    CHECK(strstr(diags.items[3].message, "ui8 has no negative values") != nullptr);
    CHECK(strstr(diags.items[4].message, "unary '!'") != nullptr);
    arena_destroy(arena);
}

/* Call-chain note truncation pluralizes "1 call ... is" vs "2 calls ... are". */
static void test_note_truncation_plural(void) {
    for (int extra = 0; extra < 2; extra++) {
        /* Total chain length = 9 (extra=0, skipped=1) or 10 (extra=1, skipped=2). */
        int n = 9 + extra;
        arena_t *arena = arena_create(16 * 1024);
        REQUIRE(arena != nullptr);
        char src[2048];
        size_t pos = 0;
        pos += (size_t)snprintf(src + pos, sizeof src - pos,
                                "$ f0 = (x) {\n  ^ x + 1.5\n}\n");
        for (int i = 1; i < n; i++) {
            pos += (size_t)snprintf(src + pos, sizeof src - pos,
                                    "$ f%d = (x) {\n  ^ f%d(x)\n}\n", i, i - 1);
        }
        pos += (size_t)snprintf(src + pos, sizeof src - pos, "^ f%d(1)\n", n - 1);
        diag_array_t diags = {0};
        ast_t ast = parse_text(arena, src, &diags);
        check_t check = check_file(arena, &ast, &diags);
        REQUIRE(!check.oom);
        REQUIRE(check.notes.len == CHECK_MAX_NOTES);
        const char *last = check.notes.items[CHECK_MAX_NOTES - 1].note.message;
        if (extra == 0) {
            CHECK(strstr(last, "1 call in between is not shown") != nullptr);
        } else {
            CHECK(strstr(last, "2 calls in between are not shown") != nullptr);
        }
        arena_destroy(arena);
    }
}

/* Diagnostics that settled a return type to TYPE_ERROR survive re-checks. */
static void test_kept_diag_survives_recheck(void) {
    arena_t *arena = arena_create(4096);
    REQUIRE(arena != nullptr);
    diag_array_t diags = {0};
    ast_t ast = parse_text(arena,
                           "$ f = (n) {\n"
                           "  ^ f(n) + 2.5 + 1\n"
                           "}\n"
                           "^ f(1)\n",
                           &diags);
    check_t check = check_file(arena, &ast, &diags);
    REQUIRE(!check.oom);
    CHECK(diags.len == 1);
    CHECK(has_diag(&diags, "mismatched operand types for '+': f64 and i64"));
    CHECK(check.notes.len == 1);
    arena_destroy(arena);
}

/* check_find_instance() handles both hashed arity (<=8) and fallback arity (>8). */
static void test_find_instance_arities(void) {
    arena_t *arena = arena_create(8192);
    REQUIRE(arena != nullptr);
    diag_array_t diags = {0};
    ast_t ast = parse_text(arena,
                           "$ f = (a, b, c, d, e, f1, g, h, i) {\n"
                           "  ^ a\n"
                           "}\n"
                           "^ f(1, 1, 1, 1, 1, 1, 1, 1, 1)\n",
                           &diags);
    check_t check = check_file(arena, &ast, &diags);
    REQUIRE(!check.oom && diags.len == 0);
    node_id_t fn = nth_kind(&ast, AST_FUNCTION, 0);
    type_id_t args[9] = {TYPE_I64, TYPE_I64, TYPE_I64, TYPE_I64, TYPE_I64,
                         TYPE_I64, TYPE_I64, TYPE_I64, TYPE_I64};
    CHECK(check_find_instance(&check, (inst_key_t){.fn = {fn}, .args = args, .nargs = 9}) == 1);
    args[8] = TYPE_I32;
    CHECK(check_find_instance(&check, (inst_key_t){.fn = {fn}, .args = args, .nargs = 9}) ==
          INSTANCE_NONE);
    arena_destroy(arena);
}

/* check_file() accepts NULL diags and rejects an OOM AST. */
static void test_check_null_diags_and_oom_ast(void) {
    arena_t *arena = arena_create(4096);
    REQUIRE(arena != nullptr);
    diag_array_t diags = {0};
    ast_t ast = parse_text(arena, "$ x = 1 + |\n", &diags);
    check_t silent = check_file(arena, &ast, nullptr);
    CHECK(!silent.oom);
    CHECK(silent.notes.len == 0);

    ast_t failed = ast;
    failed.oom = true;
    check_t bad = check_file(arena, &failed, &diags);
    CHECK(bad.oom);
    arena_destroy(arena);
}

/* Regression tests for unreachable constants, failed immutable reassigns,
 * redeclared function fn_value, dead_value_return, match arms after ':',
 * unnamed note signatures, and check.has_errors. */
static void test_check_regressions(void) {
    /* Unreachable `#` constant read by reachable pre-declared function still reports its error. */
    {
        arena_t *arena = arena_create(4096);
        REQUIRE(arena != nullptr);
        diag_array_t diags = {0};
        ast_t ast = parse_text(arena,
                               "$ caller = () {\n"
                               "  ^ f()\n"
                               "}\n"
                               "$ r = caller()\n"
                               "^ 0\n"
                               "# BAD = <i8> 1 + <i16> 1\n"
                               "$ f = () {\n"
                               "  ^ BAD\n"
                               "}\n",
                               &diags);
        check_t check = check_file(arena, &ast, &diags);
        REQUIRE(!check.oom && check.has_errors);
        CHECK(has_diag(&diags, "mismatched operand types"));
        arena_destroy(arena);
    }

    /* Failed `~` reassign to `$`/`#` must not cascade into new-binding or i64-range errors. */
    {
        arena_t *arena = arena_create(4096);
        REQUIRE(arena != nullptr);
        diag_array_t diags = {0};
        ast_t ast = parse_text(arena,
                               "$ u = () {}\n"
                               "$ x = <ui64> 1\n"
                               "~ x = 18446744073709551615\n"
                               "~ x = u()\n",
                               &diags);
        check_t check = check_file(arena, &ast, &diags);
        REQUIRE(!check.oom && check.has_errors);
        CHECK(diags.len == 2);
        CHECK(!has_diag(&diags, "cannot bind"));
        CHECK(!has_diag(&diags, "out of range"));
        arena_destroy(arena);
    }

    /* Redeclared `$` function keeps fn_value so later functions do not emit false capture. */
    {
        arena_t *arena = arena_create(4096);
        REQUIRE(arena != nullptr);
        diag_array_t diags = {0};
        ast_t ast = parse_text(arena,
                               "$ f = () {\n"
                               "  ^ 1\n"
                               "}\n"
                               "$ f = () {\n"
                               "  ^ 2.5\n"
                               "}\n"
                               "$ g = () {\n"
                               "  ^ f()\n"
                               "}\n"
                               "$ r = g()\n",
                               &diags);
        check_t check = check_file(arena, &ast, &diags);
        REQUIRE(!check.oom && check.has_errors);
        CHECK(diags.len == 1);
        CHECK(has_diag(&diags, "already declared"));
        CHECK(!has_diag(&diags, "bound outside this function"));
        arena_destroy(arena);
    }

    /* dead_value_return matches between <main> and functions; live bare '^' yields unit. */
    {
        arena_t *arena = arena_create(4096);
        REQUIRE(arena != nullptr);
        diag_array_t d1 = {0};
        ast_t a1 = parse_text(arena, "* {}\n^ 1\n", &d1);
        check_t c1 = check_file(arena, &a1, &d1);
        REQUIRE(!c1.oom);
        CHECK(check_instance(&c1, 0)->return_type == TYPE_ERROR);

        diag_array_t d2 = {0};
        ast_t a2 = parse_text(arena, "$ f = () {\n  ^\n  ^ 1\n}\nf()\n", &d2);
        check_t c2 = check_file(arena, &a2, &d2);
        REQUIRE(!c2.oom);
        CHECK(check_instance(&c2, 1)->return_type == TYPE_UNIT);
        arena_destroy(arena);
    }

    /* Arms after ':' and duplicate '|'/'_' arms are unreachable and do not skew option shape. */
    {
        arena_t *arena = arena_create(4096);
        REQUIRE(arena != nullptr);
        diag_array_t diags = {0};
        ast_t ast = parse_text(arena,
                               "$ f = (n) {\n"
                               "  | n {\n"
                               "    : {\n"
                               "      ^ 1\n"
                               "    }\n"
                               "    2 {\n"
                               "      $ x = 1\n"
                               "    }\n"
                               "  }\n"
                               "}\n"
                               "$ r = f(1)\n",
                               &diags);
        check_t check = check_file(arena, &ast, &diags);
        REQUIRE(!check.oom && check.has_errors);
        CHECK(diags.len == 1);
        CHECK(has_diag(&diags, "nothing after the ':' arm"));
        CHECK(!has_diag(&diags, "option-shaped"));
        arena_destroy(arena);
    }

    /* Anonymous function signature in notes uses <fn#N>(...) rather than "this function(...)". */
    {
        arena_t *arena = arena_create(4096);
        REQUIRE(arena != nullptr);
        diag_array_t diags = {0};
        ast_t ast = parse_text(arena,
                               "$ apply = (fn, x) {\n"
                               "  ^ fn(x)\n"
                               "}\n"
                               "$ r = apply((x) {\n"
                               "  ^ x + 2.5\n"
                               "}, 1)\n",
                               &diags);
        check_t check = check_file(arena, &ast, &diags);
        REQUIRE(!check.oom && check.has_errors && check.notes.len > 0);
        CHECK(strstr(check.notes.items[0].note.message, "in <fn#") != nullptr);
        arena_destroy(arena);
    }

    /* has_errors is true even when diags == nullptr, and false on a clean file. */
    {
        arena_t *arena = arena_create(4096);
        REQUIRE(arena != nullptr);
        diag_array_t diags = {0};
        ast_t bad = parse_text(arena, "$ x = 1 + |\n", &diags);
        check_t c_bad = check_file(arena, &bad, nullptr);
        CHECK(!c_bad.oom && c_bad.has_errors);
        ast_t ok = parse_text(arena, "$ x = 1 === 1\n$ y = 1 !== 2\n", &diags);
        check_t c_ok = check_file(arena, &ok, nullptr);
        CHECK(!c_ok.oom && !c_ok.has_errors);
        arena_destroy(arena);
    }
}

int main(void) {
    RUN(test_fixed_types_and_interning);
    RUN(test_literals);
    RUN(test_lookup_helpers);
    RUN(test_tree_not_mutated);
    RUN(test_assign_ident_target);
    RUN(test_duplicate_diag_merged);
    RUN(test_unreachable_shadow_predeclare);
    RUN(test_constant_at_max_depth);
    RUN(test_unary_tag_suggestions);
    RUN(test_note_truncation_plural);
    RUN(test_kept_diag_survives_recheck);
    RUN(test_find_instance_arities);
    RUN(test_check_null_diags_and_oom_ast);
    RUN(test_check_regressions);
    RUN(test_oom_is_reported);
    return test_failures != 0;
}
