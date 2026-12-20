/*
 * syntax/parser.c - Recursive-descent parser for NORTHSTAR.md section 1.
 *
 * Statements and match arms are read by their leader when their first
 * token starts its line (parse_statement(), parse_arm()). Binary operators
 * are one precedence-climbing loop over a table (parse_binary()): each
 * level folds left, comparison and range report a second operator, and a
 * newline after an operator is skipped. Newlines are skipped nowhere else
 * the grammar has no `nl`, so a postfix "(", "[", ".", or a "{" must sit on
 * the line of the token before it. A newline is its own token and no other
 * token spans one, so that is a check of the previous token (here()).
 *
 * Expression mode: with `allow` set (allowStruct) "(" may start a function
 * and an ident may take a "{" as a named struct. Conditions, loop headers,
 * and match scrutinees clear it (noStruct), so their "{" is left for the
 * block. Anything inside delimiters is allowStruct again.
 *
 * Errors
 * ------
 * A syntax error appends one diagnostic and an error node, then
 * synchronizes: it consumes through the next newline and stops before "}",
 * TOK_EOF, or a closer or comma that an open (), [], or object still needs
 * (at_preserve()). The open delimiters are counted per body: a block or
 * match body starts with none open (parse_braced()). A rule whose closer
 * recovery stopped on takes it (expect_closer()). TOK_ERROR is never
 * diagnosed again, and a "$", "#", "@", "?", or "\" that does not start
 * its line reads as TOK_ERROR and is reported once, when it is consumed.
 *
 * After an error the cursor is remembered (`quiet_at`). Until a token is
 * consumed, another error there is the same mistake seen from an enclosing
 * rule: it is not reported and skips nothing. Each statement and arm starts
 * with that cleared. "nesting too deep" and "internal parser limit" are
 * always reported. Every loop spends `fuel`, so a bad file ends at TOK_EOF.
 *
 * Memory
 * ------
 * Nodes collect in a malloc() buffer and child ids on a malloc() stack of
 * (owner, child) pairs. A node's pairs are moved into the child-list pool
 * once a node with a smaller id adds a child: a node created after another
 * is part of it or was created after its own operands, so its list is done.
 * At the end the nodes and the pool are copied into the arena once, at
 * their exact size. After an allocation failure the tree is discarded, so
 * writes to a node that could not be created go to a scratch node (`sink`)
 * instead of being checked at every call site.
 */

#include "syntax/parser.h"

#include <stdlib.h>
#include <string.h>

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

static node_id_t parse_expression(parser_t *p);
static node_id_t parse_block(parser_t *p);
static node_id_t parse_statement(parser_t *p);

/* ---- cursor ---- */

static inline bool starts_line(const parser_t *p, uint32_t i) {
    return i == 0 || p->t[i - 1].kind == TOK_NEWLINE;
}

/* A leader-only character that does not start its line is unexpected. */
static inline bool is_stray(const parser_t *p, uint32_t i) {
    return (LEADER_ONLY & K_OF(p->t[i].kind)) != 0 && !starts_line(p, i);
}

/* The kind the grammar sees at token `i`: a stray leader reads as TOK_ERROR. */
static inline token_kind_t kind_at(const parser_t *p, uint32_t i) {
    return is_stray(p, i) ? TOK_ERROR : p->t[i].kind;
}

static inline token_kind_t peek(const parser_t *p) {
    return kind_at(p, p->pos);
}

/* Only looks past tokens that are not TOK_EOF. */
static inline token_kind_t peek_n(const parser_t *p, uint32_t n) {
    return kind_at(p, p->pos + n);
}

static inline bool is(const parser_t *p, token_kind_t kind) {
    return peek(p) == kind;
}

/* `kind` on the line of the token before it. */
static inline bool here(const parser_t *p, token_kind_t kind) {
    return is(p, kind) && !starts_line(p, p->pos);
}

static void push_diag(parser_t *p, uint32_t tok, const char *message) {
    diag_t diag = {p->t[tok].offset, p->t[tok].line, p->t[tok].col, message};
    if (!array_push(p->arena, p->diags, diag)) {
        p->oom = true;
    }
}

/* Moves past the current token, reporting it if it is a stray leader. */
static inline void advance(parser_t *p) {
    if (p->pos + 1 < p->count) {
        if (is_stray(p, p->pos) && p->diags != nullptr && !p->oom) {
            push_diag(p, p->pos, "unexpected character");
        }
        p->pos++;
    }
}

static inline bool accept(parser_t *p, token_kind_t kind) {
    if (!is(p, kind)) {
        return false;
    }
    advance(p);
    return true;
}

/* nl = { newline } ; */
static inline void skip_nl(parser_t *p) {
    while (is(p, TOK_NEWLINE)) {
        advance(p);
    }
}

static uint32_t skip_nl_from(const parser_t *p, uint32_t i) {
    while (p->t[i].kind == TOK_NEWLINE) {
        i++;
    }
    return i;
}

/* ---- diagnostics and recovery ---- */

/* A token recovery must not consume: the newline that ends the statement, or one a rule needs. */
static bool at_preserve(const parser_t *p) {
    token_kind_t kind = peek(p);
    return kind == TOK_NEWLINE || kind == TOK_EOF ||
           (kind == TOK_RBRACE && (p->block > 0 || p->object > 0)) ||
           (kind == TOK_COMMA && p->in_comma) ||
           (kind == TOK_RPAREN && p->paren > 0) || (kind == TOK_RBRACKET && p->bracket > 0);
}

static bool quiet(const parser_t *p) {
    return p->pos == p->quiet_at;
}

/* Appends a diagnostic with no cascade check and marks the error point. */
static void report_at(parser_t *p, uint32_t tok, const char *message) {
    p->quiet_at = tok;
    /* The lexer reported TOK_ERROR, and a stray leader is reported when consumed. */
    if (p->diags != nullptr && !p->oom && kind_at(p, tok) != TOK_ERROR) {
        push_diag(p, tok, message);
    }
}

/* Appends a limit diagnostic unconditionally (never suppressed by TOK_ERROR). */
static void report_limit(parser_t *p, const char *message) {
    p->quiet_at = p->pos;
    if (p->diags != nullptr && !p->oom) {
        push_diag(p, p->pos, message);
    }
}

/* Appends a diagnostic unless it repeats the error at the cursor. */
static void diagnose_at(parser_t *p, uint32_t tok, const char *message) {
    if (!quiet(p)) {
        report_at(p, tok, message);
    }
}

/* Spends fuel. False when parsing must stop. */
static bool tick(parser_t *p) {
    if (p->oom || p->stuck) {
        return false;
    }
    if (p->steps++ >= p->fuel) {
        p->stuck = true;
        report_limit(p, "internal parser limit");
        return false;
    }
    return true;
}

/* Skips through the next newline, stopping before what at_preserve() keeps. */
static void synchronize(parser_t *p) {
    if (p->oom || at_preserve(p)) {
        return;
    }
    do {
        advance(p);
    } while (!at_preserve(p));
    accept(p, TOK_NEWLINE);
    p->quiet_at = p->pos;
}

/* ---- nodes ---- */

#ifdef XO_TEST
/* Test-only, like lex_test_fail_growth_after(): lets `count` growths of the
 * scratch buffers succeed, fails the next one, then turns itself off. */
static int growth_fail_countdown = -1;

void parse_test_fail_growth_after(int count);

void parse_test_fail_growth_after(int count) {
    growth_fail_countdown = count;
}

static bool growth_should_fail(void) {
    return growth_fail_countdown >= 0 && growth_fail_countdown-- == 0;
}
#else
static bool growth_should_fail(void) {
    return false;
}
#endif

/*
 * Makes room for `need` more elements in a malloc() buffer of `*cap`
 * holding `len`. Returns false, with oom set and the buffer unchanged,
 * when it cannot grow.
 */
static bool reserve(parser_t *p, void *buf_slot, uint32_t len, uint32_t *cap, uint32_t need,
                    size_t size) {
    constexpr uint32_t MAX_ITEMS = UINT32_MAX - 1; /* keep UINT32_MAX free for NODE_NONE */
    if (p->oom || len > MAX_ITEMS || need > MAX_ITEMS - len) {
        p->oom = true;
        return false;
    }
    if (len + need <= *cap) {
        return true;
    }
    size_t ncap = *cap < 1024 ? 1024 : (size_t)*cap * 2;
    ncap = ncap < (size_t)len + need ? (size_t)len + need : ncap > MAX_ITEMS ? MAX_ITEMS : ncap;
    void *buf;
    memcpy(&buf, buf_slot, sizeof buf);
    bool fits = ncap <= SIZE_MAX / size && !growth_should_fail();
    void *grown = fits ? realloc(buf, ncap * size) : nullptr;
    if (grown == nullptr) {
        p->oom = true;
        return false;
    }
    memcpy(buf_slot, &grown, sizeof grown);
    *cap = (uint32_t)ncap;
    return true;
}

/* The node `id`, or the scratch node when it could not be created. */
static inline ast_node_t *node(parser_t *p, node_id_t id) {
    return id < p->nnodes ? &p->nodes[id] : &p->sink;
}

static node_id_t add_node(parser_t *p, ast_kind_t kind, uint32_t tok) {
    if (!reserve(p, &p->nodes, p->nnodes, &p->nodes_cap, 1, sizeof *p->nodes)) {
        return NODE_NONE;
    }
    p->nodes[p->nnodes] = (ast_node_t){
        .kind = kind, .op = TOK_EOF, .first_token = tok, .last_token = tok,
        .aux_token = UINT32_MAX, .a = NODE_NONE, .b = NODE_NONE, .c = NODE_NONE,
    };
    return p->nnodes++;
}

/* Extends the span of `id` through token `tok`. */
static inline void stretch(parser_t *p, node_id_t id, uint32_t tok) {
    ast_node_t *n = node(p, id);
    if (tok > n->last_token) {
        n->last_token = tok;
    }
}

/* Extends the span of `id` over `child`. */
static inline void adopt(parser_t *p, node_id_t id, node_id_t child) {
    if (child != NODE_NONE) {
        stretch(p, id, node(p, child)->last_token);
    }
}

/* Sets one child slot and extends the span over it. */
#define SETTER(slot)                                                    \
    static void set_##slot(parser_t *p, node_id_t id, node_id_t child) { \
        node(p, id)->slot = child;                                      \
        adopt(p, id, child);                                            \
    }
SETTER(a)
SETTER(b)
SETTER(c)

/* Moves the pairs of the owner on top of the stack into the pool. */
static void finish_kids(parser_t *p) {
    uint32_t end = p->nstack, start = end;
    node_id_t owner = p->stack[end - 1].owner;
    while (start > 0 && p->stack[start - 1].owner == owner) {
        start--;
    }
    if (!reserve(p, &p->pool, p->npool, &p->pool_cap, end - start + 1, sizeof *p->pool)) {
        return;
    }
    p->nodes[owner].kids = p->npool;
    p->pool[p->npool++] = end - start;
    for (uint32_t i = start; i < end; i++) {
        p->pool[p->npool++] = p->stack[i].child;
    }
    p->nstack = start;
}

static void add_kid(parser_t *p, node_id_t id, node_id_t child) {
    if (id == NODE_NONE || child == NODE_NONE) {
        return;
    }
    while (!p->oom && p->nstack > 0 && p->stack[p->nstack - 1].owner > id) {
        finish_kids(p);
    }
    if (!reserve(p, &p->stack, p->nstack, &p->stack_cap, 1, sizeof *p->stack)) {
        return;
    }
    p->stack[p->nstack].owner = id;
    p->stack[p->nstack++].child = child;
    adopt(p, id, child);
}

/* A call, index, or field starts at its base, as a binary starts at its left. */
static void set_base(parser_t *p, node_id_t id, node_id_t base) {
    set_a(p, id, base);
    ast_node_t *n = node(p, id), *b = node(p, base);
    if (base != NODE_NONE && b->first_token < n->first_token) {
        n->first_token = b->first_token;
    }
}

/* Skips what recovery does not keep and covers the skip with an error node. */
static node_id_t skip_error(parser_t *p) {
    uint32_t start = p->pos;
    synchronize(p);
    node_id_t id = add_node(p, AST_ERROR, start);
    stretch(p, id, p->pos > start ? p->pos - 1 : start);
    return id;
}

/*
 * Diagnoses at the cursor and skips. Right after another error nothing is
 * reported or skipped, so the statement on the next line stays intact; the
 * error node then sits on the newline recovery consumed.
 */
static node_id_t recover(parser_t *p, const char *message) {
    if (quiet(p)) {
        uint32_t at = p->pos > 0 && p->t[p->pos - 1].kind == TOK_NEWLINE ? p->pos - 1 : p->pos;
        return add_node(p, AST_ERROR, at);
    }
    report_at(p, p->pos, message);
    return skip_error(p);
}

/* Takes `closer`, or diagnoses (unless already quiet), skips, and takes it if found. */
static void expect_closer(parser_t *p, token_kind_t closer, const char *message) {
    if (accept(p, closer)) {
        return;
    }
    if (!quiet(p)) {
        report_at(p, p->pos, message);
    }
    synchronize(p);
    accept(p, closer);
}

/* True when another nested construct may be entered; pair with p->depth--. */
static bool push_depth(parser_t *p) {
    if (p->depth >= MAX_NEST) {
        return false;
    }
    p->depth++;
    return true;
}

/* Past MAX_NEST: diagnose once and skip the construct without parsing it. */
static node_id_t too_deep(parser_t *p) {
    if (!p->deep_reported) {
        report_limit(p, "nesting too deep");
        p->deep_reported = true;
    }
    return skip_error(p);
}

/* ---- expressions ---- */

/* A leaf for the current token. */
static node_id_t take(parser_t *p, ast_kind_t kind) {
    node_id_t id = add_node(p, kind, p->pos);
    advance(p);
    return id;
}

static node_id_t take_ident(parser_t *p) {
    return take(p, AST_IDENT);
}

/* An ident, or an error. */
static node_id_t parse_name(parser_t *p) {
    return is(p, TOK_IDENT) ? take_ident(p) : recover(p, "expected identifier");
}

/* The ident after a ".", on its line, or an error. */
static node_id_t parse_field_name(parser_t *p) {
    return here(p, TOK_IDENT) ? take_ident(p) : recover(p, "expected field name");
}

/* A node at `start` whose slot `a` is read by `rule`. */
static node_id_t parse_led(parser_t *p, ast_kind_t kind, uint32_t start, rule_t rule) {
    node_id_t id = add_node(p, kind, start);
    set_a(p, id, rule(p));
    return id;
}

/* The expression after the "=" or ":" at the cursor: nl, expression. */
static node_id_t parse_value(parser_t *p) {
    advance(p);
    skip_nl(p);
    return parse_expression(p);
}

/*
 * Rules separated by commas inside a delimiter, up to `closer`:
 * [ rule, nl, { ",", nl, rule, nl } ]. A comma before the closer is
 * reported as trailing. With parse_name() as the rule this is
 * paramList = ident, nl, { ",", nl, ident, nl } ; which ends at its first error.
 */
static void parse_items(parser_t *p, node_id_t owner, token_kind_t closer, rule_t rule) {
    skip_nl(p);
    if (is(p, closer)) {
        return;
    }
    uint32_t comma;
    do {
        node_id_t item = rule(p);
        add_kid(p, owner, item);
        if (rule == parse_name && node(p, item)->kind == AST_ERROR) {
            return;
        }
        skip_nl(p);
        if (!tick(p) || !is(p, TOK_COMMA)) {
            return;
        }
        comma = p->pos;
        advance(p);
        skip_nl(p);
    } while (!is(p, closer));
    diagnose_at(p, comma, "trailing comma");
}

/* field = ident, ":", nl, expression ; */
static node_id_t parse_obj_field(parser_t *p) {
    node_id_t field = parse_led(p, AST_OBJ_FIELD, p->pos, parse_name);
    set_b(p, field, here(p, TOK_COLON) ? parse_value(p) : recover(p, "expected ':'"));
    return field;
}

/*
 * A construct in "(", "[", or "{": a group, list, object, call, index, or
 * write index. `base` is the callee or the indexed expression.
 *   group       = "(", nl, expression, nl, ")" ;
 *   arguments   = "(", nl, [ exprList ], ")" ;
 *   list        = "[", nl, [ exprList ], "]" ;
 *   object      = "{", nl, [ field, nl, { ",", nl, field, nl } ], "}" ;
 *   indexAccess = "[", nl, expression, nl, "]" ;
 *   writeIndex  = "[", nl, [ expression, nl ], "]" ;  (`write`; [] appends)
 */
static node_id_t parse_delimited(parser_t *p, ast_kind_t kind, node_id_t base, bool write) {
    if (!push_depth(p)) {
        if (base == NODE_NONE) {
            return too_deep(p);
        }
        /* Keep `base` attached to the tree instead of orphaning it. */
        node_id_t id = add_node(p, kind, p->pos);
        set_base(p, id, base);
        node_id_t err = too_deep(p);
        if (kind == AST_CALL) {
            add_kid(p, id, err);
        } else {
            set_b(p, id, err);
        }
        return id;
    }
    uint32_t start = p->pos;
    token_kind_t open = peek(p);
    token_kind_t closer = open == TOK_LPAREN ? TOK_RPAREN : open == TOK_LBRACKET ? TOK_RBRACKET : TOK_RBRACE;
    int *open_count = open == TOK_LPAREN ? &p->paren : open == TOK_LBRACKET ? &p->bracket : &p->object;
    bool prev_comma = p->in_comma;
    advance(p);
    (*open_count)++;
    p->in_comma = false;
    node_id_t id = add_node(p, kind, start);
    set_base(p, id, base);
    if (kind != AST_GROUP && kind != AST_INDEX) {
        p->in_comma = true;
        parse_items(p, id, closer, kind == AST_OBJECT ? parse_obj_field : parse_expression);
        p->in_comma = false;
    } else {
        skip_nl(p);
        if (write && is(p, TOK_RBRACKET)) {
            node(p, id)->flags = AST_F_APPEND;
        } else if (kind == AST_GROUP) {
            set_a(p, id, parse_expression(p));
        } else {
            set_b(p, id, parse_expression(p));
        }
        skip_nl(p);
    }
    expect_closer(p, closer, closer == TOK_RPAREN     ? "expected ')'"
                             : closer == TOK_RBRACKET ? "expected ']'"
                                                      : "expected '}'");
    stretch(p, id, p->pos - 1);
    p->in_comma = prev_comma;
    (*open_count)--;
    p->depth--;
    return id;
}

/* fieldAccess = ".", ident ; with the "." on the line of `base`. */
static node_id_t parse_field_access(parser_t *p, node_id_t base) {
    node_id_t field = take(p, AST_FIELD);
    set_base(p, field, base);
    set_b(p, field, parse_field_name(p));
    return field;
}

/*
 * "(" in allowStruct is a function when nl and an optional paramList reach
 * ")" with "{" right after it. A trailing comma still counts; the
 * parameter list reports it.
 */
static bool looks_like_function(const parser_t *p) {
    uint32_t i = skip_nl_from(p, p->pos + 1);
    while (p->t[i].kind == TOK_IDENT) {
        i = skip_nl_from(p, i + 1);
        if (p->t[i].kind != TOK_COMMA) {
            break;
        }
        i = skip_nl_from(p, i + 1);
    }
    return p->t[i].kind == TOK_RPAREN && p->t[i + 1].kind == TOK_LBRACE;
}

/* path = ident, { fieldAccess } ; at an ident. */
static node_id_t parse_path(parser_t *p) {
    node_id_t path = add_node(p, AST_PATH, p->pos);
    add_kid(p, path, take_ident(p));
    while (tick(p) && here(p, TOK_DOT)) {
        advance(p);
        add_kid(p, path, parse_field_name(p));
    }
    return path;
}

/* An ident, field accesses, then "{", with no newline between. */
static bool looks_like_named_struct(const parser_t *p) {
    uint32_t i = p->pos + 1;
    while (p->t[i].kind == TOK_DOT && p->t[i + 1].kind == TOK_IDENT) {
        i += 2;
    }
    return p->t[i].kind == TOK_LBRACE;
}

/*
 * atom(S) = function | pathExpr(S) | object | list | group | number
 *         | duration | string | bytes | locator | "|" | "_" | receiver ;
 * function and a named struct (pathExpr = path, object) need allowStruct.
 * function = "(", nl, [ paramList ], ")", block ;
 * receiver = ".", [ ident ] ;
 */
static node_id_t parse_atom(parser_t *p, bool allow) {
    token_kind_t kind = peek(p);
    uint32_t start = p->pos;
    if (at_preserve(p) || kind == TOK_RBRACE) {
        return recover(p, "expected expression");
    }
    if (LEAF[kind] != AST_ERROR) {
        return take(p, LEAF[kind]);
    }
    node_id_t id;
    switch (kind) {
    case TOK_LPAREN:
        if (!allow || !looks_like_function(p)) {
            return parse_delimited(p, AST_GROUP, NODE_NONE, false);
        }
        /* looks_like_function() saw the list through its ")": nothing in it needs recovery. */
        id = take(p, AST_FUNCTION);
        parse_items(p, id, TOK_RPAREN, parse_name);
        if (is(p, TOK_RPAREN)) {
            advance(p);
        }
        set_a(p, id, parse_block(p));
        return id;
    case TOK_IDENT:
        if (!allow || !looks_like_named_struct(p)) {
            return take_ident(p);
        }
        node_id_t path = parse_path(p);
        node_id_t object = parse_delimited(p, AST_OBJECT, NODE_NONE, false);
        id = add_node(p, AST_NAMED_STRUCT, start);
        set_a(p, id, path);
        set_b(p, id, object);
        return id;
    case TOK_LBRACE:
        return parse_delimited(p, AST_OBJECT, NODE_NONE, false);
    case TOK_LBRACKET:
        return parse_delimited(p, AST_LIST, NODE_NONE, false);
    case TOK_DOT:
        id = take(p, AST_RECEIVER);
        if (here(p, TOK_IDENT)) {
            set_a(p, id, take_ident(p));
        }
        return id;
    default:
        return recover(p, "unexpected token");
    }
}

/* postfix(S) = atom(S), { arguments | fieldAccess | indexAccess } ; */
static node_id_t parse_postfix(parser_t *p, bool allow) {
    node_id_t expr = parse_atom(p, allow);
    while (tick(p)) {
        if (here(p, TOK_LPAREN)) {
            expr = parse_delimited(p, AST_CALL, expr, false);
        } else if (here(p, TOK_LBRACKET)) {
            expr = parse_delimited(p, AST_INDEX, expr, false);
        } else if (here(p, TOK_DOT)) {
            expr = parse_field_access(p, expr);
        } else {
            break;
        }
    }
    return expr;
}

/* A binary or unary node for the operator at token `op`. */
static node_id_t make_op(parser_t *p, ast_kind_t kind, uint32_t op, node_id_t a, node_id_t b) {
    node_id_t id = add_node(p, kind, op);
    ast_node_t *n = node(p, id);
    n->op = p->t[op].kind;
    n->aux_token = op;
    set_base(p, id, a);
    set_b(p, id, b);
    return id;
}

static bool is_known_width(str_t name) {
    static const char *const names[] = {"i8",   "i16",  "i32",  "i64", "ui8", "ui16",
                                        "ui32", "ui64", "byte", "f32", "f64"};
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        if (str_eq_cstr(name, names[i])) {
            return true;
        }
    }
    return false;
}

/*
 * unary(S) = ( "-" | "!" | "~" ), unary(S)
 *          | widthTag, nl, ( [ "-" ], number | unary(S) )
 *          | postfix(S) ;
 * widthTag = "<", ident, ">" ;
 * After the tag, a number or "-" and a number is a tagged literal and
 * anything else is a cast. Unknown tag names are kept.
 */
static node_id_t parse_unary(parser_t *p, bool allow) {
    uint32_t start = p->pos;
    token_kind_t kind = peek(p);
    if (kind == TOK_MINUS || kind == TOK_BANG || kind == TOK_TILDE) {
        if (!push_depth(p)) {
            return too_deep(p);
        }
        advance(p);
        node_id_t operand = parse_unary(p, allow);
        p->depth--;
        return make_op(p, AST_UNARY, start, operand, NODE_NONE);
    }
    if (kind != TOK_LT || peek_n(p, 1) != TOK_IDENT || peek_n(p, 2) != TOK_GT) {
        return parse_postfix(p, allow);
    }
    uint32_t after = skip_nl_from(p, start + 3);
    bool negative = kind_at(p, after) == TOK_MINUS && kind_at(p, after + 1) == TOK_NUMBER;
    bool tagged = negative || kind_at(p, after) == TOK_NUMBER;
    if (!tagged && !push_depth(p)) {
        return too_deep(p);
    }
    advance(p);
    node_id_t tag = take_ident(p);
    uint8_t flags = is_known_width(token_text(p->ast->src, &p->t[start + 1])) ? AST_F_KNOWN_WIDTH : 0;
    advance(p);
    skip_nl(p);
    node_id_t id = add_node(p, tagged ? AST_TAGGED : AST_CAST, start);
    set_a(p, id, tag);
    node(p, id)->flags = flags | (negative ? AST_F_NEGATIVE : 0);
    if (tagged) {
        if (negative) {
            advance(p);
        }
        stretch(p, id, p->pos);
        advance(p);
    } else {
        set_b(p, id, parse_unary(p, allow));
        p->depth--;
    }
    return id;
}

/*
 * expr(S) = logicalAnd(S), { "||", nl, logicalAnd(S) } ; and so on, down to
 * product(S) = unary(S), { ( "*" | "/" | "%" ), nl, unary(S) } ;
 * Reads operators of binding power `min` and up. comparison(S) and
 * range(S) take one operator: a second is reported and folded in, so the
 * rest of the line stays in the tree. A token starting its line is never
 * an operator here.
 */
static node_id_t parse_binary(parser_t *p, bool allow, int min) {
    node_id_t left = parse_unary(p, allow);
    uint32_t seen = 0; /* the binding powers this level has read */
    for (int prec; tick(p) && !starts_line(p, p->pos) && (prec = PREC[peek(p)]) >= min;) {
        if ((prec == PREC_CMP || prec == PREC_RANGE) && (seen & 1u << prec) != 0) {
            diagnose_at(p, p->pos,
                        prec == PREC_CMP ? "chained comparison operator" : "chained range operator");
        }
        seen |= 1u << prec;
        uint32_t op = p->pos;
        advance(p);
        skip_nl(p);
        left = make_op(p, AST_BINARY, op, left, parse_binary(p, allow, prec + 1));
    }
    return left;
}

static node_id_t parse_expression(parser_t *p) {
    return parse_binary(p, true, 1);
}

static node_id_t parse_cond_expr(parser_t *p) {
    return parse_binary(p, false, 1);
}

/* ---- statements ---- */

/* Only the file's body is outside every block, and it ends at TOK_EOF alone. */
static bool at_body_end(const parser_t *p) {
    return is(p, TOK_EOF) || (p->block > 0 && is(p, TOK_RBRACE));
}

/*
 * file  = nl, { statement, ( sep | ? at endOfInput ? ) }, endOfInput ;
 * block = "{", nl, { statement, ( sep | ? at "}" ? ) }, "}" ;
 * and the arms of a match. A statement ends at a newline (consumed with any
 * that follow), at the end of the body, or where recovery consumed one.
 * A rule always consumes a token here: no delimiter is open, so recovery
 * keeps nothing but the newline and the end of the body.
 */
static void parse_body(parser_t *p, node_id_t owner, rule_t rule) {
    while (tick(p) && !at_body_end(p)) {
        p->quiet_at = UINT32_MAX;
        add_kid(p, owner, rule(p));
        if (p->oom || p->stuck || at_body_end(p)) {
            break;
        }
        /* Mid-line and not at a newline: the statement did not end, even by recovery. */
        if (!is(p, TOK_NEWLINE) && !starts_line(p, p->pos)) {
            diagnose_at(p, p->pos, "expected newline between statements");
            synchronize(p);
        }
        skip_nl(p);
    }
}

/* Reads a braced body into `owner`. No "(", "[", or object outside it is open inside. */
static void parse_braced(parser_t *p, node_id_t owner, rule_t rule) {
    int paren = p->paren, bracket = p->bracket, object = p->object;
    bool prev_comma = p->in_comma;
    p->paren = p->bracket = p->object = 0;
    p->in_comma = false;
    advance(p);
    p->block++;
    skip_nl(p);
    parse_body(p, owner, rule);
    if (!accept(p, TOK_RBRACE)) {
        diagnose_at(p, p->pos, "expected '}'");
    }
    stretch(p, owner, p->pos - 1);
    p->paren = paren, p->bracket = bracket, p->object = object;
    p->in_comma = prev_comma;
    p->block--;
}

static node_id_t parse_block(parser_t *p) {
    if (!here(p, TOK_LBRACE)) {
        return recover(p, "expected '{'");
    }
    if (!push_depth(p)) {
        return too_deep(p);
    }
    node_id_t block = add_node(p, AST_BLOCK, p->pos);
    parse_braced(p, block, parse_statement);
    p->depth--;
    return block;
}

/*
 * A node at `start` whose children are a list that is not inside a
 * delimiter: rule, { ",", nl, rule }. A comma stays on its item's line. One
 * with nothing in `first` after it is trailing at the end of the line or
 * body, and otherwise an error.
 */
static node_id_t parse_list(parser_t *p, ast_kind_t kind, uint32_t start, uint64_t first, rule_t rule,
                            const char *message) {
    node_id_t owner = add_node(p, kind, start);
    add_kid(p, owner, rule(p));
    while (tick(p) && here(p, TOK_COMMA)) {
        uint32_t comma = p->pos;
        advance(p);
        uint32_t after = p->pos;
        skip_nl(p);
        if ((first & K_OF(peek(p))) != 0) {
            add_kid(p, owner, rule(p));
            continue;
        }
        if (p->pos != after || at_body_end(p)) {
            diagnose_at(p, comma, "trailing comma");
        } else {
            add_kid(p, owner, recover(p, message));
        }
        break;
    }
    return owner;
}

/* bindItem = ident, [ "=", nl, expression ] ; */
static node_id_t parse_bind_item(parser_t *p) {
    node_id_t item = parse_led(p, AST_BIND_ITEM, p->pos, parse_name);
    if (here(p, TOK_EQ)) {
        set_b(p, item, parse_value(p));
    }
    return item;
}

/* { fieldAccess }, [ writeIndex ] after `target`, on its line. */
static node_id_t parse_write_target(parser_t *p, node_id_t target) {
    while (tick(p) && here(p, TOK_DOT)) {
        target = parse_field_access(p, target);
    }
    return here(p, TOK_LBRACKET) ? parse_delimited(p, AST_INDEX, target, true) : target;
}

/*
 * tildeStmt = leadTilde, ( fieldPath, [ writeIndex ], "=", nl, expression
 *                        | ident, ( writeTarget, "=", nl, expression
 *                                 | [ "=", nl, expression ], { ",", nl, bindItem } ) ) ;
 * "." starts a receiver-field assignment; its first access is a receiver.
 * ident then "." or "[" is a named target. ident then "=", ",", or the end
 * of the statement is a mutable binding.
 */
static node_id_t parse_tilde(parser_t *p, uint32_t start) {
    node_id_t assign, target;
    if (here(p, TOK_DOT)) {
        assign = add_node(p, AST_ASSIGN, start);
        uint32_t dot = p->pos;
        advance(p);
        if (here(p, TOK_IDENT)) {
            target = parse_write_target(p, parse_led(p, AST_RECEIVER, dot, take_ident));
        } else {
            target = recover(p, "expected field name");
        }
    } else if (!here(p, TOK_IDENT)) {
        return recover(p, "expected identifier");
    } else {
        uint64_t next = K_OF(peek_n(p, 1));
        if (next & (K(EQ) | K(COMMA) | K(NEWLINE) | K(RBRACE) | K(EOF))) {
            return parse_list(p, AST_TILDE_BIND, start, K(IDENT), parse_bind_item, "expected identifier");
        }
        if (!(next & (K(DOT) | K(LBRACKET)))) {
            advance(p);
            return recover(p, "unexpected token");
        }
        assign = add_node(p, AST_ASSIGN, start);
        target = parse_write_target(p, take_ident(p));
    }
    set_a(p, assign, target);
    /* The error starts at the stray token, not after the skipped line. */
    set_b(p, assign, here(p, TOK_EQ) ? parse_value(p) : recover(p, "expected '='"));
    return assign;
}

/*
 * spawn  = leadPlus, ( resultName, ( taskClosure | block | expression )
 *                    | taskClosure | block | spawnCall ) ;
 * join   = leadMinus, [ resultName ], ( block | expression ) ;
 * effect = leadAmpersand, [ resultName ], block ;
 * resultName  = ident, "=" ;
 * taskClosure = "(", nl, ")", [ "[", nl, [ paramList ], "]" ], block ;
 * An unbound spawn expression must be a call at the outside.
 */
static node_id_t parse_task(parser_t *p, ast_kind_t kind, uint32_t start) {
    node_id_t task = add_node(p, kind, start), body;
    if (is(p, TOK_IDENT) && peek_n(p, 1) == TOK_EQ) {
        set_a(p, task, take_ident(p));
        advance(p);
    }
    uint32_t close = is(p, TOK_LPAREN) ? skip_nl_from(p, p->pos + 1) : p->pos;
    if (kind == AST_SPAWN && is(p, TOK_LPAREN) && p->t[close].kind == TOK_RPAREN &&
        (K_OF(p->t[close + 1].kind) & (K(LBRACE) | K(LBRACKET)))) {
        uint32_t open = p->pos;
        advance(p);
        skip_nl(p);
        advance(p); /* ")" */
        body = add_node(p, AST_CLOSURE, open);
        if (here(p, TOK_LBRACKET)) {
            bool prev_comma = p->in_comma;
            node(p, body)->flags = AST_F_HAS_CAPTURES;
            advance(p);
            p->bracket++;
            p->in_comma = true;
            parse_items(p, body, TOK_RBRACKET, parse_name);
            p->in_comma = false;
            expect_closer(p, TOK_RBRACKET, "expected ']'");
            p->in_comma = prev_comma;
            p->bracket--;
        }
        set_a(p, body, parse_block(p));
    } else if (kind == AST_EFFECT || here(p, TOK_LBRACE)) {
        body = parse_block(p);
    } else {
        body = parse_expression(p);
        ast_kind_t got = node(p, body)->kind;
        if (kind == AST_SPAWN && node(p, task)->a == NODE_NONE && got != AST_CALL && got != AST_ERROR) {
            diagnose_at(p, start, "spawn expression must be a call");
        }
    }
    set_b(p, task, body);
    return task;
}

/* segment = ".." | "." | path ; */
static node_id_t parse_segment(parser_t *p) {
    if (here(p, TOK_DOT_DOT) || here(p, TOK_DOT)) {
        return take(p, is(p, TOK_DOT) ? AST_DOT : AST_DOT_DOT);
    }
    return here(p, TOK_IDENT) ? parse_path(p) : recover(p, "expected import path");
}

/* Except for "<" and ">", a leader must be followed by trivia, a newline, or end of input. */
static void check_separator(parser_t *p) {
    const token_t *leader = &p->t[p->pos], *next = leader + 1;
    if (leader->kind != TOK_LT && leader->kind != TOK_GT && next->kind != TOK_NEWLINE &&
        next->kind != TOK_EOF && next->offset == leader->offset + leader->len) {
        diagnose_at(p, p->pos, "missing separator after leader");
    }
}

/*
 * arm = ( leadDollar | leadBang | leadPercent ), ident, block
 *     | leadColon, block | leadPipe, block | "_", block
 *     | condExprs, block ;
 * condExprs = condExpr, { ",", nl, condExpr } ;
 * Arm leaders count only at the start of a line; "-", "~", and "<" are
 * never arm leaders, so `-1 {` is a condition.
 */
static node_id_t parse_arm(parser_t *p) {
    uint32_t start = p->pos;
    token_kind_t kind = peek(p);
    node_id_t arm;
    if (starts_line(p, start) && (ARM_FUSED_LEADERS & K_OF(kind))) {
        return recover(p, "missing separator after leader");
    }
    if (starts_line(p, start) && (ARM_LEADERS & K_OF(kind))) {
        check_separator(p);
        advance(p);
        if (kind == TOK_COLON || kind == TOK_PIPE) {
            return parse_led(p, kind == TOK_COLON ? AST_ARM_COLON : AST_ARM_PIPE, start, parse_block);
        }
        arm = parse_led(p, kind == TOK_DOLLAR ? AST_ARM_DOLLAR : kind == TOK_BANG ? AST_ARM_BANG : AST_ARM_PERCENT,
                        start, parse_name);
        set_b(p, arm, parse_block(p));
        return arm;
    }
    if (kind == TOK_FALSE && peek_n(p, 1) == TOK_LBRACE) {
        advance(p);
        return parse_led(p, AST_ARM_FALSE, start, parse_block);
    }
    arm = parse_list(p, AST_ARM_COND, start, EXPR_START, parse_cond_expr, "expected expression");
    set_a(p, arm, parse_block(p));
    return arm;
}

/* match = leadPipe, condExpr, "{", nl, { arm, ( sep | ? at "}" ? ) }, "}" ; */
static node_id_t parse_match(parser_t *p, uint32_t start) {
    if (!push_depth(p)) {
        return too_deep(p);
    }
    advance(p);
    node_id_t match = parse_led(p, AST_MATCH, start, parse_cond_expr);
    if (here(p, TOK_LBRACE)) {
        parse_braced(p, match, parse_arm);
    } else {
        add_kid(p, match, recover(p, "expected '{'"));
    }
    p->depth--;
    return match;
}

/*
 * statement = tildeStmt | binding | shape | conditional | jump | loop
 *           | match | spawn | join | effect | import | export | expression ;
 * A leader at leader position selects its statement, even when it lacks
 * its separator. Anything else is an expression statement.
 */
static node_id_t parse_statement(parser_t *p) {
    uint32_t start = p->pos;
    /* Off leader position no case below matches. */
    token_kind_t kind = starts_line(p, start) ? peek(p) : TOK_EOF;
    node_id_t id;
    if (FUSED_LEADERS & K_OF(kind)) {
        return recover(p, "missing separator after leader");
    }
    if (STMT_LEADERS & K_OF(kind)) {
        check_separator(p);
        if (kind == TOK_PIPE) {
            return parse_match(p, start);
        }
        advance(p);
    }
    switch (kind) {
    case TOK_TILDE:
        return parse_tilde(p, start);
    case TOK_DOLLAR:
    case TOK_HASH:
        /* binding = ( leadDollar | leadHash ), bindItem, { ",", nl, bindItem } ; */
        return parse_list(p, kind == TOK_DOLLAR ? AST_DOLLAR_BIND : AST_HASH_BIND, start, K(IDENT),
                          parse_bind_item, "expected identifier");
    case TOK_PERCENT:
    case TOK_AT:
        /* shape = ( leadPercent | leadAt ), ident, block ; */
        id = parse_led(p, kind == TOK_PERCENT ? AST_PERCENT_SHAPE : AST_AT_SHAPE, start, parse_name);
        set_b(p, id, parse_block(p));
        return id;
    case TOK_QUESTION:
    case TOK_COLON:
        /* conditional = leadQuestion, condExpr, block | leadColon, [ condExpr ], block ; */
        id = add_node(p, kind == TOK_QUESTION ? AST_IF : AST_ELSE, start);
        if (kind == TOK_QUESTION || !here(p, TOK_LBRACE)) {
            set_a(p, id, parse_cond_expr(p));
        }
        set_b(p, id, parse_block(p));
        return id;
    case TOK_LT:
    case TOK_GT:
        /* jump = leadBang, expression | leadCaret, [ expression ] | leadLt | leadGt ; */
        return add_node(p, kind == TOK_LT ? AST_BREAK : AST_CONTINUE, start);
    case TOK_BANG:
        return parse_led(p, AST_ERR_RETURN, start, parse_expression);
    case TOK_CARET:
        id = add_node(p, AST_RETURN, start);
        if (!is(p, TOK_NEWLINE) && !is(p, TOK_RBRACE) && !is(p, TOK_EOF)) {
            set_a(p, id, parse_expression(p));
        }
        return id;
    case TOK_STAR:
        /* loop = leadStar, ( ident, ":", nl, condExpr | [ condExpr ] ), block ; */
        id = add_node(p, AST_LOOP, start);
        if (!here(p, TOK_LBRACE)) {
            if (is(p, TOK_IDENT) && peek_n(p, 1) == TOK_COLON) {
                set_a(p, id, take_ident(p));
                advance(p);
                skip_nl(p);
            }
            set_b(p, id, parse_cond_expr(p));
        }
        set_c(p, id, parse_block(p));
        return id;
    case TOK_PLUS:
    case TOK_MINUS:
    case TOK_AMP:
        return parse_task(p, kind == TOK_PLUS ? AST_SPAWN : kind == TOK_MINUS ? AST_JOIN : AST_EFFECT, start);
    case TOK_SLASH:
        /* import = leadSlash, segment, { "/", segment } ; */
        id = add_node(p, AST_IMPORT, start);
        add_kid(p, id, parse_segment(p));
        while (tick(p) && here(p, TOK_SLASH)) {
            advance(p);
            add_kid(p, id, parse_segment(p));
        }
        return id;
    case TOK_BACKSLASH:
        /* export = leadBackslash, ident, { ",", nl, ident } ; */
        return parse_list(p, AST_EXPORT, start, K(IDENT), parse_name, "expected identifier");
    default:
        return parse_led(p, AST_EXPR_STMT, start, parse_expression);
    }
}

ast_t parse_tokens(arena_t *arena, str_t src, const token_array_t *tokens, diag_array_t *diags) {
    ast_t ast = {.arena = arena, .src = src};
    if (arena == nullptr || (src.ptr == nullptr && src.len > 0) || tokens == nullptr ||
        tokens->items == nullptr || tokens->len == 0 || tokens->len >= UINT32_MAX ||
        tokens->items[tokens->len - 1].kind != TOK_EOF) {
        ast.oom = true;
        return ast;
    }
    ast.tokens = tokens->items;
    ast.ntokens = (uint32_t)tokens->len;
    parser_t p = {
        .arena = arena,
        .ast = &ast,
        .t = tokens->items,
        .diags = diags,
        .count = ast.ntokens,
        .quiet_at = UINT32_MAX,
        .fuel = tokens->len <= (SIZE_MAX - 4096u) / 256u ? tokens->len * 256u + 4096u : SIZE_MAX,
    };
    skip_nl(&p);
    if (reserve(&p, &p.pool, 0, &p.pool_cap, 1, sizeof *p.pool)) {
        p.pool[p.npool++] = 0; /* kids offset 0: the empty list */
    }
    parse_body(&p, add_node(&p, AST_FILE, p.pos), parse_statement);
    while (!p.oom && p.nstack > 0) {
        finish_kids(&p);
    }
    ast_node_t *nodes = p.oom ? nullptr : arena_alloc(arena, p.nnodes * sizeof *nodes);
    node_id_t *kids = nodes == nullptr ? nullptr : arena_alloc(arena, p.npool * sizeof *kids);
    /* parser.h promises an empty tree after a failure, not a partial one. */
    ast.oom = kids == nullptr;
    if (!ast.oom) {
        memcpy(nodes, p.nodes, p.nnodes * sizeof *nodes);
        memcpy(kids, p.pool, p.npool * sizeof *kids);
        ast.nodes = (ast_node_array_t){.items = nodes, .len = p.nnodes, .cap = p.nnodes};
        ast.kids = kids;
        ast.nkids = p.npool;
    }
    free(p.nodes);
    free(p.stack);
    free(p.pool);
    return ast;
}
