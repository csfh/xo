/*
 * syntax/parser/internal.h - Shared state, token sets, cursor helpers, and
 * parser entry points.
 */

#ifndef XO_SYNTAX_PARSER_INTERNAL_H
#define XO_SYNTAX_PARSER_INTERNAL_H

#include "syntax/parser.h"

/* Sets of token kinds. Every kind is below 64. */
/* A kind outside token_kind_t, which lex_file() never makes, is in no set. */
#define K_OF(kind) ((kind) < 64 ? 1ull << (kind) : 0)
#define K(kind) K_OF(TOK_##kind)
static_assert(TOK_KIND_COUNT <= 64, "token kinds must fit a 64-bit set");

/* Leader characters that have no other use. */
constexpr uint64_t LEADER_ONLY = K(DOLLAR) | K(HASH) | K(AT) | K(QUESTION) | K(BACKSLASH);
/* An operator that begins with a leader character, read at leader position. */
constexpr uint64_t FUSED_LEADERS = K(PIPE_PIPE) | K(AMP_AMP) | K(BANG_EQ) | K(BANG_EQ_EQ) |
                                   K(LT_EQ) | K(GT_EQ) | K(LT_LT) | K(GT_GT);
constexpr uint64_t ARM_LEADERS = K(DOLLAR) | K(BANG) | K(PERCENT) | K(COLON) | K(PIPE);
constexpr uint64_t ARM_FUSED_LEADERS = K(PIPE_PIPE) | K(BANG_EQ) | K(BANG_EQ_EQ);
constexpr uint64_t STMT_LEADERS = LEADER_ONLY | ARM_LEADERS | K(TILDE) | K(CARET) | K(STAR) |
                                  K(LT) | K(GT) | K(PLUS) | K(MINUS) | K(AMP) | K(SLASH);
/* The tokens that can start a condExpr. */
constexpr uint64_t EXPR_START = K(IDENT) | K(NUMBER) | K(DURATION) | K(STRING) | K(BYTES) |
                                K(LOCATOR) | K(FALSE) | K(PIPE) | K(DOT) | K(LPAREN) |
                                K(LBRACKET) | K(LBRACE) | K(MINUS) | K(BANG) | K(TILDE) | K(LT);

/* Deepest nesting the parser enters. One more is an error, not a crash. */
constexpr int MAX_NEST = 1000;

/* Binding power of each binary operator, weakest first; 0 is not one. */
enum { PREC_CMP = 6, PREC_RANGE = 7 };
static const uint8_t PREC[256] = {
    [TOK_PIPE_PIPE] = 1, [TOK_AMP_AMP] = 2, [TOK_PIPE] = 3,  [TOK_CARET] = 4,   [TOK_AMP] = 5,
    [TOK_EQ_EQ_EQ] = 6,  [TOK_BANG_EQ_EQ] = 6, [TOK_EQ_EQ] = 6, [TOK_BANG_EQ] = 6, [TOK_LT_EQ] = 6,
    [TOK_GT_EQ] = 6,     [TOK_LT] = 6,      [TOK_GT] = 6,    [TOK_DOT_DOT] = 7, [TOK_LT_LT] = 8,
    [TOK_GT_GT] = 8,     [TOK_PLUS] = 9,    [TOK_MINUS] = 9, [TOK_STAR] = 10,   [TOK_SLASH] = 10,
    [TOK_PERCENT] = 10,
};

/* The node for a one-token atom; AST_ERROR when the token is not one. */
static const uint8_t LEAF[256] = {
    [TOK_NUMBER] = AST_NUMBER, [TOK_DURATION] = AST_DURATION, [TOK_STRING] = AST_STRING,
    [TOK_BYTES] = AST_BYTES,   [TOK_LOCATOR] = AST_LOCATOR,   [TOK_PIPE] = AST_TRUE,
    [TOK_FALSE] = AST_FALSE,
};

/*
 * Cursor over a token array that ends in TOK_EOF, so any other token has
 * one after it. `paren`, `bracket`, and `object` count the delimiters open
 * in the innermost body, `block` the open bodies; recovery reads them.
 */
typedef struct parser_t {
    arena_t *arena;
    ast_t *ast;
    const token_t *t;
    diag_array_t *diags;
    uint32_t count, pos, quiet_at;
    int paren, bracket, block, object, depth;
    bool in_comma, oom, stuck, deep_reported;
    size_t steps, fuel;
    ast_node_t sink, *nodes;
    struct { node_id_t owner, child; } *stack;
    node_id_t *pool;
    uint32_t nnodes, nodes_cap, nstack, stack_cap, npool, pool_cap;
} parser_t;

typedef node_id_t (*rule_t)(parser_t *p);

static inline bool starts_line(const parser_t *p, uint32_t i) {
    return i == 0 || p->t[i - 1].kind == TOK_NEWLINE;
}

static inline bool is_stray(const parser_t *p, uint32_t i) {
    return (LEADER_ONLY & K_OF(p->t[i].kind)) != 0 && !starts_line(p, i);
}

static inline token_kind_t kind_at(const parser_t *p, uint32_t i) {
    return is_stray(p, i) ? TOK_ERROR : p->t[i].kind;
}

static inline token_kind_t peek(const parser_t *p) {
    return kind_at(p, p->pos);
}

static inline token_kind_t peek_n(const parser_t *p, uint32_t n) {
    return kind_at(p, p->pos + n);
}

static inline bool is(const parser_t *p, token_kind_t kind) {
    return peek(p) == kind;
}

static inline bool here(const parser_t *p, token_kind_t kind) {
    return is(p, kind) && !starts_line(p, p->pos);
}

void ps_push_diag(parser_t *p, uint32_t tok, const char *message);
void ps_advance(parser_t *p);
bool ps_accept(parser_t *p, token_kind_t kind);
void ps_skip_nl(parser_t *p);
uint32_t ps_skip_nl_from(const parser_t *p, uint32_t i);

bool ps_at_preserve(const parser_t *p);
bool ps_quiet(const parser_t *p);
void ps_report_at(parser_t *p, uint32_t tok, const char *message);
void ps_report_limit(parser_t *p, const char *message);
void ps_diagnose_at(parser_t *p, uint32_t tok, const char *message);
bool ps_tick(parser_t *p);
void ps_synchronize(parser_t *p);

ast_node_t *ps_node(parser_t *p, node_id_t id);
node_id_t ps_add_node(parser_t *p, ast_kind_t kind, uint32_t tok);
void ps_stretch(parser_t *p, node_id_t id, uint32_t tok);
void ps_adopt(parser_t *p, node_id_t id, node_id_t child);
void ps_finish_kids(parser_t *p);
void ps_add_kid(parser_t *p, node_id_t id, node_id_t child);
void ps_set_base(parser_t *p, node_id_t id, node_id_t base);
node_id_t ps_skip_error(parser_t *p);
node_id_t ps_recover(parser_t *p, const char *message);
void ps_expect_closer(parser_t *p, token_kind_t closer, const char *message);
bool ps_push_depth(parser_t *p);
node_id_t ps_too_deep(parser_t *p);

node_id_t ps_parse_expression(parser_t *p);
node_id_t ps_parse_cond_expr(parser_t *p);
node_id_t ps_parse_name(parser_t *p);
node_id_t ps_parse_field_name(parser_t *p);
node_id_t ps_parse_value(parser_t *p);
void ps_parse_items(parser_t *p, node_id_t owner, token_kind_t closer, rule_t rule);
node_id_t ps_parse_block(parser_t *p);
node_id_t ps_parse_statement(parser_t *p);
void ps_check_separator(parser_t *p);

/* contracts.c */

/* Where contract lists sit: between a function's ")", a loop header, or a shape name and "{". */
typedef enum : uint8_t { CLAUSE_FUNCTION, CLAUSE_LOOP, CLAUSE_SHAPE } clause_site_t;

bool ps_function_follows(const parser_t *p, uint32_t close);
bool ps_looks_like_contract_list(const parser_t *p, uint32_t lbracket);
bool ps_at_contract_list(const parser_t *p, clause_site_t site);
node_id_t ps_parse_contracts(parser_t *p, clause_site_t site);
void ps_parse_loop_clauses(parser_t *p, node_id_t loop);
node_id_t ps_parse_clause_body(parser_t *p);
void ps_parse_body(parser_t *p, node_id_t owner, rule_t rule);
void ps_parse_braced(parser_t *p, node_id_t owner, rule_t rule);
node_id_t ps_parse_list(parser_t *p, ast_kind_t kind, uint32_t start, uint64_t first, rule_t rule, const char *missing);
node_id_t ps_take(parser_t *p, ast_kind_t kind);
node_id_t ps_take_ident(parser_t *p);
node_id_t ps_parse_led(parser_t *p, ast_kind_t kind, uint32_t start, rule_t rule);
node_id_t ps_parse_delimited(parser_t *p, ast_kind_t kind, node_id_t base, bool write);
node_id_t ps_parse_field_access(parser_t *p, node_id_t base);
node_id_t ps_parse_path(parser_t *p);
void ps_set_a(parser_t *p, node_id_t id, node_id_t v);
void ps_set_b(parser_t *p, node_id_t id, node_id_t v);
void ps_set_c(parser_t *p, node_id_t id, node_id_t v);

bool ps_grow_nodes(parser_t *p);
bool ps_grow_pool(parser_t *p, size_t need);
bool ps_grow_stack(parser_t *p);
bool ps_reserve(parser_t *p, void *buf, uint32_t len, uint32_t *cap, uint32_t need, size_t elem);

#endif
