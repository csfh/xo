/*
 * syntax/parser/contracts.c - Contract clauses: lookahead that tells a
 * clause from the code that looks like one, and the clause parser.
 *
 *   function = "(", nl, [ paramList ], ")", { contract }, block ;
 *   contract = ( "?" | "^" | "!" ), condExpr ;
 *   loop     = leadStar, header, { "?", condExpr }, block ;
 *   shape    = leadPercent, ident, block, { "?", condExpr } ;
 *
 * No clause changes the meaning of a program that parsed without clauses:
 *
 *   - "?" or "!" on the line of a function's ")" was an error, so it starts
 *     a clause. "^" there is XOR unless the clauses lead to a "{".
 *   - "(x)" followed by one "?" or "^" line that ends in "{" is a group
 *     followed by a conditional or a return, and stays that. Everything else
 *     on later lines was an error, so it is a function: a body "{" on its
 *     own line, two clause lines or more, and "()" or "(x, y)", which are
 *     no groups.
 *   - A loop header had to end in "{", so a "?" line after it is a clause.
 *   - A "?" line after a "%" shape is an invariant when it has no block: a
 *     conditional needs its "{" on the same line.
 *
 * Inside a clause "^" at depth 0 starts the next clause, not an XOR.
 */

#include "syntax/parser/internal.h"

/* The longest run of clause tokens a lookahead reads before giving up. */
static constexpr uint32_t CLAUSE_SCAN_MAX = 4096;

/* How a scan over clause lines ended. */
typedef enum : uint8_t {
    SCAN_NONE,      /* no "{" */
    SCAN_BRACE,     /* "{" after other tokens on its line */
    SCAN_OWN_LINE,  /* "{" that starts its line */
} scan_t;

static bool is_clause_leader(token_kind_t kind) {
    return kind == TOK_QUESTION || kind == TOK_CARET || kind == TOK_BANG;
}

/* Whether a token of this kind can be the last of an operand. */
static bool ends_operand(token_kind_t kind) {
    return kind == TOK_IDENT || kind == TOK_NUMBER || kind == TOK_DURATION ||
           kind == TOK_STRING || kind == TOK_BYTES || kind == TOK_LOCATOR ||
           kind == TOK_FALSE || kind == TOK_DOT || kind == TOK_RPAREN || kind == TOK_RBRACKET;
}

/* Whether the expression goes on past the newline at `i`: a binary operator is waiting. */
static bool continues_line(const parser_t *p, uint32_t i) {
    if (i == 0 || PREC[p->t[i - 1].kind] == 0) {
        return false;
    }
    /* "|" is also the literal true, which ends a line like any operand. */
    return p->t[i - 1].kind != TOK_PIPE || (i >= 2 && ends_operand(p->t[i - 2].kind));
}

/*
 * Reads from the clause leader or "?" at `i` for the "{" at depth 0. With
 * `more`, the scan goes on to the next line when that is a clause too, and
 * `*lines` (if not NULL) counts the clause lines read.
 */
static scan_t scan_clauses(const parser_t *p, uint32_t i, bool more, uint32_t *lines) {
    int depth = 0;
    if (lines != nullptr) {
        *lines = 1;
    }
    for (uint32_t n = 0; n < CLAUSE_SCAN_MAX; n++, i++) {
        switch (p->t[i].kind) {
        case TOK_EOF:
            return SCAN_NONE;
        case TOK_LPAREN:
        case TOK_LBRACKET:
            depth++;
            break;
        case TOK_LBRACE:
            if (depth == 0) {
                return starts_line(p, i) ? SCAN_OWN_LINE : SCAN_BRACE;
            }
            depth++;
            break;
        case TOK_RPAREN:
        case TOK_RBRACKET:
        case TOK_RBRACE:
            if (depth == 0) {
                return SCAN_NONE;
            }
            depth--;
            break;
        case TOK_COMMA:
            if (depth == 0) {
                return SCAN_NONE;
            }
            break;
        case TOK_NEWLINE:
            if (depth == 0 && !continues_line(p, i)) {
                uint32_t next = ps_skip_nl_from(p, i);
                if (!more) {
                    return SCAN_NONE;
                }
                if (p->t[next].kind == TOK_LBRACE) {
                    return SCAN_OWN_LINE;
                }
                if (!is_clause_leader(p->t[next].kind)) {
                    return SCAN_NONE;
                }
                if (lines != nullptr) {
                    (*lines)++;
                }
                i = next - 1;
            }
            break;
        default:
            break;
        }
    }
    return SCAN_NONE;
}

/*
 * Whether the tokens after a parameter list's ")" at `close` continue a
 * function. `group` says the list is one name, so also a group.
 */
bool ps_function_follows(const parser_t *p, uint32_t close, bool group) {
    uint32_t i = close + 1;
    token_kind_t kind = p->t[i].kind;
    if (kind == TOK_LBRACE || kind == TOK_QUESTION || kind == TOK_BANG) {
        return true;
    }
    if (kind == TOK_CARET) {
        return scan_clauses(p, i, true, nullptr) != SCAN_NONE;
    }
    if (kind != TOK_NEWLINE) {
        return false;
    }
    i = ps_skip_nl_from(p, i);
    if (!is_clause_leader(p->t[i].kind)) {
        return false;
    }
    uint32_t lines = 0;
    scan_t scan = scan_clauses(p, i, true, &lines);
    return scan == SCAN_OWN_LINE || (scan == SCAN_BRACE && (!group || lines > 1));
}

/*
 * Whether a clause of `site` is at the cursor, on this line or after
 * newlines. Loops and shapes take "?" clauses, but a "^" or "!" on their
 * line is read as one too, to be reported by name rather than as strays.
 */
bool ps_at_clause(const parser_t *p, clause_site_t site) {
    uint32_t i = ps_skip_nl_from(p, p->pos);
    bool later = i != p->pos;
    token_kind_t kind = p->t[i].kind;
    if (!is_clause_leader(kind) || (!later && starts_line(p, i))) {
        return false;
    }
    if (site == CLAUSE_FUNCTION) {
        return true;
    }
    if (later) {
        return kind == TOK_QUESTION &&
               (site == CLAUSE_LOOP || scan_clauses(p, i, false, nullptr) == SCAN_NONE);
    }
    return true;
}

/* One clause at the raw leader under the cursor: leader, condExpr. */
static node_id_t parse_clause(parser_t *p, clause_site_t site) {
    uint32_t start = p->pos;
    token_kind_t kind = p->t[start].kind;
    if (site != CLAUSE_FUNCTION && kind != TOK_QUESTION) {
        ps_report_at(p, start, site == CLAUSE_LOOP ? "a loop takes only '?' invariants"
                                                   : "a shape takes only '?' invariants");
    }
    node_id_t id = ps_add_node(p, AST_CONTRACT, start);
    ps_node(p, id)->op = kind;
    ps_node(p, id)->aux_token = start;
    ps_check_separator(p);
    p->pos++; /* a "?" off the start of its line is not stray here */
    bool prev_clause = p->in_clause;
    p->in_clause = true;
    ps_set_a(p, id, starts_line(p, p->pos) ? ps_recover(p, "expected expression")
                                           : ps_parse_cond_expr(p));
    p->in_clause = prev_clause;
    return id;
}

/* Reads every clause of `site` at the cursor into `owner`. */
static void parse_clauses(parser_t *p, node_id_t owner, clause_site_t site) {
    while (ps_tick(p) && ps_at_clause(p, site)) {
        ps_skip_nl(p);
        ps_add_kid(p, owner, parse_clause(p, site));
    }
}

/* A contracts node holding the clauses at the cursor. */
node_id_t ps_parse_contracts(parser_t *p, clause_site_t site) {
    node_id_t list = ps_add_node(p, AST_CONTRACTS, ps_skip_nl_from(p, p->pos));
    parse_clauses(p, list, site);
    return list;
}

/* A loop's invariants are its kids. */
void ps_parse_loop_clauses(parser_t *p, node_id_t loop) {
    parse_clauses(p, loop, CLAUSE_LOOP);
}
