/*
 * syntax/parser/contracts.c - Bracketed contract lists for functions, loops,
 * and shapes:
 *
 *   contractList  = "[", nl, [ contract, nl, { ",", nl, contract, nl } ], "]" ;
 *   invariantList = "[", nl, [ invariant, nl, { ",", nl, invariant, nl } ], "]" ;
 *   contract      = ( "?" | "^" | "!" ), expression ;
 *   invariant     = "?", expression ;
 *   function      = "(", nl, [ paramList ], ")", [ nl, contractList ], nl, block ;
 *   loop          = leadStar, header, [ nl, invariantList ], nl, block ;
 *   shape         = leadPercent, ident, [ nl, invariantList ], nl, block ;
 *
 * Clauses are always comma-separated; newlines are permitted anywhere inside
 * and around `[ ... ]`. Empty `[]` is permitted before `{`.
 */

#include "syntax/parser/internal.h"

/* The longest bracketed contract list a lookahead scans before giving up. */
static constexpr uint32_t CLAUSE_SCAN_MAX = 4096;

static bool is_clause_leader(token_kind_t kind) {
    return kind == TOK_QUESTION || kind == TOK_CARET || kind == TOK_BANG;
}

static bool has_separator(const parser_t *p, uint32_t i) {
    const token_t *leader = &p->t[i], *next = leader + 1;
    return next->kind == TOK_NEWLINE || next->kind == TOK_EOF ||
           next->offset > leader->offset + leader->len;
}

/* Scans from `open` ("[" ) to its matching "]", or UINT32_MAX if none. */
static uint32_t scan_bracket_close(const parser_t *p, uint32_t open) {
    int depth = 0;
    uint32_t i = open;
    for (uint32_t n = 0; n < CLAUSE_SCAN_MAX; n++, i++) {
        switch (p->t[i].kind) {
        case TOK_EOF:
            return UINT32_MAX;
        case TOK_LBRACKET:
        case TOK_LPAREN:
        case TOK_LBRACE:
            depth++;
            break;
        case TOK_RBRACKET:
            depth--;
            if (depth == 0) {
                return i;
            }
            if (depth < 0) {
                return UINT32_MAX;
            }
            break;
        case TOK_RPAREN:
        case TOK_RBRACE:
            depth--;
            if (depth < 0) {
                return UINT32_MAX;
            }
            break;
        default:
            break;
        }
    }
    return UINT32_MAX;
}

/*
 * Whether `[` at `lbracket` starts a contract list (`[? ...]`, `[^ ...]`,
 * `[! ...]`, or `[]` followed by `{`). Never matches an index expression
 * like `xs[0]` or `(a)[0]`.
 */
bool ps_looks_like_contract_list(const parser_t *p, uint32_t lbracket) {
    if (p->t[lbracket].kind != TOK_LBRACKET) {
        return false;
    }
    uint32_t first = ps_skip_nl_from(p, lbracket + 1);
    token_kind_t fk = p->t[first].kind;
    if (fk == TOK_QUESTION || fk == TOK_CARET) {
        return true;
    }
    if (fk == TOK_BANG && has_separator(p, first)) {
        return true;
    }
    if (fk == TOK_RBRACKET) {
        uint32_t close = scan_bracket_close(p, lbracket);
        return close != UINT32_MAX &&
               p->t[ps_skip_nl_from(p, close + 1)].kind == TOK_LBRACE;
    }
    return false;
}

/* Whether the tokens after a parameter list's ")" at `close` continue a function. */
bool ps_function_follows(const parser_t *p, uint32_t close) {
    uint32_t i = close + 1;
    if (p->t[i].kind == TOK_LBRACE) {
        return true;
    }
    uint32_t j = ps_skip_nl_from(p, i);
    return ps_looks_like_contract_list(p, j);
}

/* Whether a bracketed contract list for `site` sits at the cursor (after optional newlines). */
bool ps_at_contract_list(const parser_t *p, clause_site_t site) {
    uint32_t j = ps_skip_nl_from(p, p->pos);
    if (p->t[j].kind != TOK_LBRACKET) {
        return false;
    }
    if (site == CLAUSE_SHAPE) {
        return true;
    }
    return ps_looks_like_contract_list(p, j);
}

/* One clause inside `[ ... ]`: ("?" | "^" | "!"), expression. */
static node_id_t parse_clause(parser_t *p, clause_site_t site) {
    uint32_t start = p->pos;
    token_kind_t kind = p->t[start].kind;
    if (!is_clause_leader(kind)) {
        return ps_recover(p, site == CLAUSE_FUNCTION
                                 ? "expected '?', '^', or '!' contract clause"
                                 : "expected '?' invariant");
    }
    if (site != CLAUSE_FUNCTION && kind != TOK_QUESTION) {
        ps_report_at(p, start, site == CLAUSE_LOOP ? "a loop takes only '?' invariants"
                                                   : "a shape takes only '?' invariants");
    }
    node_id_t id = ps_add_node(p, AST_CONTRACT, start);
    ps_node(p, id)->op = kind;
    ps_node(p, id)->aux_token = start;
    ps_check_separator(p);
    p->pos++; /* a "?" off the start of its line is not stray here */
    if (is(p, TOK_NEWLINE) || is(p, TOK_COMMA) || is(p, TOK_RBRACKET) || is(p, TOK_EOF)) {
        ps_set_a(p, id, ps_recover(p, "expected expression"));
    } else {
        ps_set_a(p, id, ps_parse_expression(p));
    }
    return id;
}

/* Reads `[ nl [ clause nl { "," nl clause nl } ] ]` into `owner`. */
static void parse_contract_list(parser_t *p, node_id_t owner, clause_site_t site) {
    ps_skip_nl(p);
    if (!ps_push_depth(p)) {
        ps_add_kid(p, owner, ps_too_deep(p));
        return;
    }
    bool prev_comma = p->in_comma;
    ps_advance(p); /* consume '[' */
    p->bracket++;
    p->in_comma = true;
    ps_skip_nl(p);
    if (!is(p, TOK_RBRACKET)) {
        uint32_t comma;
        do {
            ps_add_kid(p, owner, parse_clause(p, site));
            ps_skip_nl(p);
            if (!ps_tick(p) || !is(p, TOK_COMMA)) {
                goto close;
            }
            comma = p->pos;
            ps_advance(p);
            ps_skip_nl(p);
        } while (!is(p, TOK_RBRACKET));
        ps_diagnose_at(p, comma, "trailing comma");
    }
close:
    p->in_comma = false;
    ps_expect_closer(p, TOK_RBRACKET, "expected ']'");
    ps_stretch(p, owner, p->pos - 1);
    p->in_comma = prev_comma;
    p->bracket--;
    p->depth--;
}

/* A contracts node holding the bracketed clauses at the cursor. */
node_id_t ps_parse_contracts(parser_t *p, clause_site_t site) {
    node_id_t list = ps_add_node(p, AST_CONTRACTS, ps_skip_nl_from(p, p->pos));
    parse_contract_list(p, list, site);
    return list;
}

/* A loop's invariants are its kids. */
void ps_parse_loop_clauses(parser_t *p, node_id_t loop) {
    parse_contract_list(p, loop, CLAUSE_LOOP);
}
