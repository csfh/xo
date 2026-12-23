/*
 * syntax/parser/stmt.c - Blocks, bindings, assignments, control flow,
 * matches, and statement parsing.
 */

#include "syntax/parser/internal.h"

#include <string.h>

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
void ps_parse_body(parser_t *p, node_id_t owner, rule_t rule) {
    while (ps_tick(p) && !at_body_end(p)) {
        p->quiet_at = UINT32_MAX;
        ps_add_kid(p, owner, rule(p));
        if (p->oom || p->stuck || at_body_end(p)) {
            break;
        }
        /* Mid-line and not at a newline: the statement did not end, even by recovery. */
        if (!is(p, TOK_NEWLINE) && !starts_line(p, p->pos)) {
            ps_diagnose_at(p, p->pos, "expected newline between statements");
            ps_synchronize(p);
        }
        ps_skip_nl(p);
    }
}

/* Reads a braced body into `owner`. No "(", "[", or object outside it is open inside. */
void ps_parse_braced(parser_t *p, node_id_t owner, rule_t rule) {
    int paren = p->paren, bracket = p->bracket, object = p->object;
    bool prev_comma = p->in_comma;
    p->paren = p->bracket = p->object = 0;
    p->in_comma = false;
    ps_advance(p);
    p->block++;
    ps_skip_nl(p);
    ps_parse_body(p, owner, rule);
    if (!ps_accept(p, TOK_RBRACE)) {
        ps_diagnose_at(p, p->pos, "expected '}'");
    }
    ps_stretch(p, owner, p->pos - 1);
    p->paren = paren, p->bracket = bracket, p->object = object;
    p->in_comma = prev_comma;
    p->block--;
}

/* A block at the "{" under the cursor. */
static node_id_t open_block(parser_t *p) {
    if (!ps_push_depth(p)) {
        return ps_too_deep(p);
    }
    node_id_t block = ps_add_node(p, AST_BLOCK, p->pos);
    ps_parse_braced(p, block, ps_parse_statement);
    p->depth--;
    return block;
}

node_id_t ps_parse_block(parser_t *p) {
    if (!here(p, TOK_LBRACE)) {
        return ps_recover(p, "expected '{'");
    }
    return open_block(p);
}

/* The body after contract clauses, whose "{" may start its own line. */
node_id_t ps_parse_clause_body(parser_t *p) {
    if (is(p, TOK_NEWLINE) && p->t[ps_skip_nl_from(p, p->pos)].kind == TOK_LBRACE) {
        ps_skip_nl(p);
    }
    if (!is(p, TOK_LBRACE)) {
        return ps_recover(p, "expected '{'");
    }
    return open_block(p);
}

/*
 * A node at `start` whose children are a list that is not inside a
 * delimiter: rule, { ",", nl, rule }. A comma stays on its item's line. One
 * with nothing in `first` after it is trailing at the end of the line or
 * body, and otherwise an error.
 */
node_id_t ps_parse_list(parser_t *p, ast_kind_t kind, uint32_t start, uint64_t first, rule_t rule,
                            const char *message) {
    node_id_t owner = ps_add_node(p, kind, start);
    ps_add_kid(p, owner, rule(p));
    while (ps_tick(p) && here(p, TOK_COMMA)) {
        uint32_t comma = p->pos;
        ps_advance(p);
        uint32_t after = p->pos;
        ps_skip_nl(p);
        if ((first & K_OF(peek(p))) != 0) {
            ps_add_kid(p, owner, rule(p));
            continue;
        }
        if (p->pos != after || at_body_end(p)) {
            ps_diagnose_at(p, comma, "trailing comma");
        } else {
            ps_add_kid(p, owner, ps_recover(p, message));
        }
        break;
    }
    return owner;
}

/*
 * Scans balanced `(` ... `)` starting at `i` containing only tuple-pattern
 * elements (`ident`, `_`, or nested tuple patterns) separated by commas,
 * with at least two elements at each tuple-pattern level. Returns the token
 * index right after the closing `)`, or `0` when it is not a tuple pattern.
 */
static uint32_t scan_tuple_pat(const parser_t *p, uint32_t i, uint32_t depth) {
    if (depth > 64 || p->t[i].kind != TOK_LPAREN) {
        return 0;
    }
    i = ps_skip_nl_from(p, i + 1);
    uint32_t count = 0;
    for (;;) {
        if (p->t[i].kind == TOK_LPAREN) {
            i = scan_tuple_pat(p, i, depth + 1);
            if (i == 0) {
                return 0;
            }
        } else if (p->t[i].kind == TOK_IDENT || p->t[i].kind == TOK_FALSE) {
            i++;
        } else {
            return 0;
        }
        count++;
        i = ps_skip_nl_from(p, i);
        if (p->t[i].kind == TOK_COMMA) {
            uint32_t after_comma = ps_skip_nl_from(p, i + 1);
            if (p->t[after_comma].kind == TOK_RPAREN) {
                return count >= 2 ? after_comma + 1 : 0;
            }
            i = after_comma;
            continue;
        }
        break;
    }
    if (count < 2 || p->t[i].kind != TOK_RPAREN) {
        return 0;
    }
    return i + 1;
}

static bool looks_like_tuple_pat_before(const parser_t *p, token_kind_t follow) {
    uint32_t after = scan_tuple_pat(p, p->pos, 0);
    return after != 0 && p->t[after].kind == follow;
}

/* tuplePat = "(", nl, patElem, nl, { ",", nl, patElem, nl }, ")" ; */
static node_id_t parse_tuple_pat(parser_t *p);

static node_id_t parse_pat_elem(parser_t *p) {
    if (is(p, TOK_LPAREN)) {
        return parse_tuple_pat(p);
    }
    if (is(p, TOK_FALSE)) {
        return ps_take(p, AST_FALSE);
    }
    return ps_parse_name(p);
}

static node_id_t parse_tuple_pat(parser_t *p) {
    if (!ps_push_depth(p)) {
        return ps_too_deep(p);
    }
    uint32_t start = p->pos;
    node_id_t pat = ps_add_node(p, AST_TUPLE_PAT, start);
    ps_advance(p);
    ps_parse_items(p, pat, TOK_RPAREN, parse_pat_elem);
    ps_expect_closer(p, TOK_RPAREN, "expected ')'");
    ps_stretch(p, pat, p->pos - 1);
    p->depth--;
    return pat;
}

/* bindItem = ( ident | tuplePat ), [ "=", nl, expression ] ; */
static node_id_t parse_bind_item(parser_t *p) {
    if (is(p, TOK_LPAREN)) {
        node_id_t pat = parse_tuple_pat(p);
        node_id_t item = ps_add_node(p, AST_BIND_ITEM, ps_node(p, pat)->first_token);
        ps_set_a(p, item, pat);
        if (here(p, TOK_EQ)) {
            ps_set_b(p, item, ps_parse_value(p));
        } else {
            ps_diagnose_at(p, p->pos, "tuple destructuring binding requires '='");
        }
        return item;
    }
    node_id_t item = ps_parse_led(p, AST_BIND_ITEM, p->pos, ps_parse_name);
    if (here(p, TOK_EQ)) {
        ps_set_b(p, item, ps_parse_value(p));
    }
    return item;
}

/* { fieldAccess | writeIndex } after `target`, on its line. */
static node_id_t parse_write_target(parser_t *p, node_id_t target) {
    while (ps_tick(p)) {
        if (here(p, TOK_DOT)) {
            target = ps_parse_field_access(p, target);
        } else if (here(p, TOK_LBRACKET)) {
            target = ps_parse_delimited(p, AST_INDEX, target, true);
        } else {
            break;
        }
    }
    return target;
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
        assign = ps_add_node(p, AST_ASSIGN, start);
        uint32_t dot = p->pos;
        ps_advance(p);
        if (here(p, TOK_IDENT)) {
            target = parse_write_target(p, ps_parse_led(p, AST_RECEIVER, dot, ps_take_ident));
        } else {
            target = ps_recover(p, "expected field name");
        }
    } else if (here(p, TOK_LPAREN) && looks_like_tuple_pat_before(p, TOK_EQ)) {
        return ps_parse_list(p, AST_TILDE_BIND, start, K(IDENT) | K(LPAREN), parse_bind_item,
                             "expected identifier");
    } else if (!here(p, TOK_IDENT)) {
        return ps_recover(p, "expected identifier");
    } else {
        uint64_t next = K_OF(peek_n(p, 1));
        if (next & (K(EQ) | K(COMMA) | K(NEWLINE) | K(RBRACE) | K(EOF))) {
            return ps_parse_list(p, AST_TILDE_BIND, start, K(IDENT), parse_bind_item, "expected identifier");
        }
        if (!(next & (K(DOT) | K(LBRACKET)))) {
            ps_advance(p);
            return ps_recover(p, "unexpected token");
        }
        assign = ps_add_node(p, AST_ASSIGN, start);
        target = parse_write_target(p, ps_take_ident(p));
    }
    ps_set_a(p, assign, target);
    /* The error starts at the stray token, not after the skipped line. */
    ps_set_b(p, assign, here(p, TOK_EQ) ? ps_parse_value(p) : ps_recover(p, "expected '='"));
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
    node_id_t task = ps_add_node(p, kind, start), body;
    if (is(p, TOK_IDENT) && peek_n(p, 1) == TOK_EQ) {
        ps_set_a(p, task, ps_take_ident(p));
        ps_advance(p);
    }
    uint32_t close = is(p, TOK_LPAREN) ? ps_skip_nl_from(p, p->pos + 1) : p->pos;
    if (kind == AST_SPAWN && is(p, TOK_LPAREN) && p->t[close].kind == TOK_RPAREN &&
        (K_OF(p->t[close + 1].kind) & (K(LBRACE) | K(LBRACKET)))) {
        uint32_t open = p->pos;
        ps_advance(p);
        ps_skip_nl(p);
        ps_advance(p); /* ")" */
        body = ps_add_node(p, AST_CLOSURE, open);
        if (here(p, TOK_LBRACKET)) {
            bool prev_comma = p->in_comma;
            ps_node(p, body)->flags = AST_F_HAS_CAPTURES;
            ps_advance(p);
            p->bracket++;
            p->in_comma = true;
            ps_parse_items(p, body, TOK_RBRACKET, ps_parse_name);
            p->in_comma = false;
            ps_expect_closer(p, TOK_RBRACKET, "expected ']'");
            p->in_comma = prev_comma;
            p->bracket--;
        }
        ps_set_a(p, body, ps_parse_block(p));
    } else if (kind == AST_EFFECT || here(p, TOK_LBRACE)) {
        body = ps_parse_block(p);
    } else {
        body = ps_parse_expression(p);
        ast_kind_t got = ps_node(p, body)->kind;
        if (kind == AST_SPAWN && ps_node(p, task)->a == NODE_NONE && got != AST_CALL && got != AST_ERROR) {
            ps_diagnose_at(p, start, "spawn expression must be a call");
        }
    }
    ps_set_b(p, task, body);
    return task;
}

/* segment = ".." | "." | path ; */
static node_id_t parse_segment(parser_t *p) {
    if (here(p, TOK_DOT_DOT) || here(p, TOK_DOT)) {
        return ps_take(p, is(p, TOK_DOT) ? AST_DOT : AST_DOT_DOT);
    }
    return here(p, TOK_IDENT) ? ps_parse_path(p) : ps_recover(p, "expected import path");
}

/* Except for "<" and ">", a leader must be followed by trivia, a newline, or end of input. */
void ps_check_separator(parser_t *p) {
    const token_t *leader = &p->t[p->pos], *next = leader + 1;
    if (leader->kind != TOK_LT && leader->kind != TOK_GT && next->kind != TOK_NEWLINE &&
        next->kind != TOK_EOF && next->offset == leader->offset + leader->len) {
        ps_diagnose_at(p, p->pos, "missing separator after leader");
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
        return ps_recover(p, "missing separator after leader");
    }
    if (starts_line(p, start) && (ARM_LEADERS & K_OF(kind))) {
        ps_check_separator(p);
        ps_advance(p);
        if (kind == TOK_COLON || kind == TOK_PIPE) {
            return ps_parse_led(p, kind == TOK_COLON ? AST_ARM_COLON : AST_ARM_PIPE, start, ps_parse_block);
        }
        arm = ps_parse_led(p, kind == TOK_DOLLAR ? AST_ARM_DOLLAR : kind == TOK_BANG ? AST_ARM_BANG : AST_ARM_PERCENT,
                        start, ps_parse_name);
        ps_set_b(p, arm, ps_parse_block(p));
        return arm;
    }
    if (kind == TOK_FALSE && peek_n(p, 1) == TOK_LBRACE) {
        ps_advance(p);
        return ps_parse_led(p, AST_ARM_FALSE, start, ps_parse_block);
    }
    arm = ps_parse_list(p, AST_ARM_COND, start, EXPR_START, ps_parse_cond_expr, "expected expression");
    ps_set_a(p, arm, ps_parse_block(p));
    return arm;
}

/* match = leadPipe, condExpr, "{", nl, { arm, ( sep | ? at "}" ? ) }, "}" ; */
static node_id_t parse_match(parser_t *p, uint32_t start) {
    if (!ps_push_depth(p)) {
        return ps_too_deep(p);
    }
    ps_advance(p);
    node_id_t match = ps_parse_led(p, AST_MATCH, start, ps_parse_cond_expr);
    if (here(p, TOK_LBRACE)) {
        ps_parse_braced(p, match, parse_arm);
    } else {
        ps_add_kid(p, match, ps_recover(p, "expected '{'"));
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
node_id_t ps_parse_statement(parser_t *p) {
    uint32_t start = p->pos;
    /* Off leader position no case below matches. */
    token_kind_t kind = starts_line(p, start) ? peek(p) : TOK_EOF;
    node_id_t id;
    if (FUSED_LEADERS & K_OF(kind)) {
        return ps_recover(p, "missing separator after leader");
    }
    if (STMT_LEADERS & K_OF(kind)) {
        ps_check_separator(p);
        if (kind == TOK_PIPE) {
            return parse_match(p, start);
        }
        ps_advance(p);
    }
    switch (kind) {
    case TOK_TILDE:
        return parse_tilde(p, start);
    case TOK_DOLLAR:
    case TOK_HASH:
        /* binding = ( leadDollar | leadHash ), bindItem, { ",", nl, bindItem } ; */
        return ps_parse_list(p, kind == TOK_DOLLAR ? AST_DOLLAR_BIND : AST_HASH_BIND, start,
                             kind == TOK_DOLLAR ? (K(IDENT) | K(LPAREN)) : K(IDENT),
                             parse_bind_item, "expected identifier");
    case TOK_PERCENT:
    case TOK_AT:
        /* shape = leadPercent, ident, [ nl, invariantList ], nl, block | leadAt, ident, block ; */
        id = ps_parse_led(p, kind == TOK_PERCENT ? AST_PERCENT_SHAPE : AST_AT_SHAPE, start, ps_parse_name);
        if (kind == TOK_PERCENT && ps_at_contract_list(p, CLAUSE_SHAPE)) {
            ps_set_c(p, id, ps_parse_contracts(p, CLAUSE_SHAPE));
            ps_set_b(p, id, ps_parse_clause_body(p));
        } else {
            ps_set_b(p, id, ps_parse_block(p));
        }
        return id;
    case TOK_QUESTION:
    case TOK_COLON:
        /* conditional = leadQuestion, condExpr, block | leadColon, [ condExpr ], block ; */
        id = ps_add_node(p, kind == TOK_QUESTION ? AST_IF : AST_ELSE, start);
        if (kind == TOK_QUESTION || !here(p, TOK_LBRACE)) {
            ps_set_a(p, id, ps_parse_cond_expr(p));
        }
        ps_set_b(p, id, ps_parse_block(p));
        return id;
    case TOK_LT:
    case TOK_GT:
        /* jump = leadBang, expression | leadCaret, [ expression ] | leadLt | leadGt ; */
        return ps_add_node(p, kind == TOK_LT ? AST_BREAK : AST_CONTINUE, start);
    case TOK_BANG:
        return ps_parse_led(p, AST_ERR_RETURN, start, ps_parse_expression);
    case TOK_CARET:
        id = ps_add_node(p, AST_RETURN, start);
        if (!is(p, TOK_NEWLINE) && !is(p, TOK_RBRACE) && !is(p, TOK_EOF)) {
            ps_set_a(p, id, ps_parse_expression(p));
        }
        return id;
    case TOK_STAR:
        /* loop = leadStar, ( ( ident | tuplePat ), ":", nl, condExpr | [ condExpr ] ), [ nl, invariantList ], nl, block ; */
        id = ps_add_node(p, AST_LOOP, start);
        if (!here(p, TOK_LBRACE) && !ps_at_contract_list(p, CLAUSE_LOOP)) {
            if (is(p, TOK_LPAREN) && looks_like_tuple_pat_before(p, TOK_COLON)) {
                ps_set_a(p, id, parse_tuple_pat(p));
                ps_advance(p);
                ps_skip_nl(p);
            } else if (is(p, TOK_IDENT) && peek_n(p, 1) == TOK_COLON) {
                ps_set_a(p, id, ps_take_ident(p));
                ps_advance(p);
                ps_skip_nl(p);
            }
            ps_set_b(p, id, ps_parse_cond_expr(p));
        }
        if (ps_at_contract_list(p, CLAUSE_LOOP)) {
            ps_parse_loop_clauses(p, id);
            ps_set_c(p, id, ps_parse_clause_body(p));
        } else {
            ps_set_c(p, id, ps_parse_block(p));
        }
        return id;
    case TOK_PLUS:
    case TOK_MINUS:
    case TOK_AMP:
        return parse_task(p, kind == TOK_PLUS ? AST_SPAWN : kind == TOK_MINUS ? AST_JOIN : AST_EFFECT, start);
    case TOK_SLASH:
        /* import = leadSlash, segment, { "/", segment } ; */
        id = ps_add_node(p, AST_IMPORT, start);
        ps_add_kid(p, id, parse_segment(p));
        while (ps_tick(p) && here(p, TOK_SLASH)) {
            ps_advance(p);
            ps_add_kid(p, id, parse_segment(p));
        }
        return id;
    case TOK_BACKSLASH:
        /* export = leadBackslash, ident, { ",", nl, ident } ; */
        return ps_parse_list(p, AST_EXPORT, start, K(IDENT), ps_parse_name, "expected identifier");
    default:
        return ps_parse_led(p, AST_EXPR_STMT, start, ps_parse_expression);
    }
}
