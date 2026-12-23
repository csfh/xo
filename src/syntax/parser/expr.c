/*
 * syntax/parser/expr.c - Expression parser (atoms, postfix, unary, and
 * precedence-climbing binary expressions).
 */

#include "syntax/parser/internal.h"

#include <string.h>

/* ---- expressions ---- */

/* A leaf for the current token. */
node_id_t ps_take(parser_t *p, ast_kind_t kind) {
    node_id_t id = ps_add_node(p, kind, p->pos);
    ps_advance(p);
    return id;
}

node_id_t ps_take_ident(parser_t *p) {
    return ps_take(p, AST_IDENT);
}

/* An ident, or an error. */
node_id_t ps_parse_name(parser_t *p) {
    return is(p, TOK_IDENT) ? ps_take_ident(p) : ps_recover(p, "expected identifier");
}

/* The ident after a ".", on its line, or an error. */
node_id_t ps_parse_field_name(parser_t *p) {
    return here(p, TOK_IDENT) ? ps_take_ident(p) : ps_recover(p, "expected field name");
}

/* A node at `start` whose slot `a` is read by `rule`. */
node_id_t ps_parse_led(parser_t *p, ast_kind_t kind, uint32_t start, rule_t rule) {
    node_id_t id = ps_add_node(p, kind, start);
    ps_set_a(p, id, rule(p));
    return id;
}

/* The expression after the "=" or ":" at the cursor: nl, expression. */
node_id_t ps_parse_value(parser_t *p) {
    ps_advance(p);
    ps_skip_nl(p);
    return ps_parse_expression(p);
}

/*
 * Rules separated by commas inside a delimiter, up to `closer`:
 * [ rule, nl, { ",", nl, rule, nl } ]. A comma before the closer is
 * reported as trailing. With ps_parse_name() as the rule this is
 * paramList = ident, nl, { ",", nl, ident, nl } ; which ends at its first error.
 */
void ps_parse_items(parser_t *p, node_id_t owner, token_kind_t closer, rule_t rule) {
    ps_skip_nl(p);
    if (is(p, closer)) {
        return;
    }
    uint32_t comma;
    do {
        node_id_t item = rule(p);
        ps_add_kid(p, owner, item);
        if (rule == ps_parse_name && ps_node(p, item)->kind == AST_ERROR) {
            return;
        }
        ps_skip_nl(p);
        if (!ps_tick(p) || !is(p, TOK_COMMA)) {
            return;
        }
        comma = p->pos;
        ps_advance(p);
        ps_skip_nl(p);
    } while (!is(p, closer));
    ps_diagnose_at(p, comma, "trailing comma");
}

/* field = ident, ":", nl, expression ; */
static node_id_t parse_obj_field(parser_t *p) {
    node_id_t field = ps_parse_led(p, AST_OBJ_FIELD, p->pos, ps_parse_name);
    ps_set_b(p, field, here(p, TOK_COLON) ? ps_parse_value(p) : ps_recover(p, "expected ':'"));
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
node_id_t ps_parse_delimited(parser_t *p, ast_kind_t kind, node_id_t base, bool write) {
    if (!ps_push_depth(p)) {
        if (base == NODE_NONE) {
            return ps_too_deep(p);
        }
        /* Keep `base` attached to the tree instead of orphaning it. */
        node_id_t id = ps_add_node(p, kind, p->pos);
        ps_set_base(p, id, base);
        node_id_t err = ps_too_deep(p);
        if (kind == AST_CALL) {
            ps_add_kid(p, id, err);
        } else {
            ps_set_b(p, id, err);
        }
        return id;
    }
    uint32_t start = p->pos;
    token_kind_t open = peek(p);
    token_kind_t closer = open == TOK_LPAREN ? TOK_RPAREN : open == TOK_LBRACKET ? TOK_RBRACKET : TOK_RBRACE;
    int *open_count = open == TOK_LPAREN ? &p->paren : open == TOK_LBRACKET ? &p->bracket : &p->object;
    bool prev_comma = p->in_comma;
    ps_advance(p);
    (*open_count)++;
    p->in_comma = false;
    node_id_t id = ps_add_node(p, kind, start);
    ps_set_base(p, id, base);
    if (kind != AST_GROUP && kind != AST_INDEX) {
        p->in_comma = true;
        ps_parse_items(p, id, closer, kind == AST_OBJECT ? parse_obj_field : ps_parse_expression);
        p->in_comma = false;
    } else {
        ps_skip_nl(p);
        if (write && is(p, TOK_RBRACKET)) {
            ps_node(p, id)->flags = AST_F_APPEND;
        } else if (kind == AST_GROUP) {
            node_id_t first = ps_parse_expression(p);
            ps_skip_nl(p);
            if (is(p, TOK_COMMA)) {
                ps_node(p, id)->kind = AST_TUPLE;
                ps_add_kid(p, id, first);
                p->in_comma = true;
                while (ps_tick(p) && is(p, TOK_COMMA)) {
                    uint32_t comma = p->pos;
                    ps_advance(p);
                    ps_skip_nl(p);
                    if (is(p, TOK_RPAREN)) {
                        ps_diagnose_at(p, comma, "trailing comma");
                        break;
                    }
                    ps_add_kid(p, id, ps_parse_expression(p));
                    ps_skip_nl(p);
                }
                p->in_comma = false;
            } else {
                ps_set_a(p, id, first);
            }
        } else {
            ps_set_b(p, id, ps_parse_expression(p));
        }
        ps_skip_nl(p);
    }
    ps_expect_closer(p, closer, closer == TOK_RPAREN     ? "expected ')'"
                             : closer == TOK_RBRACKET ? "expected ']'"
                                                      : "expected '}'");
    ps_stretch(p, id, p->pos - 1);
    p->in_comma = prev_comma;
    (*open_count)--;
    p->depth--;
    return id;
}

/*
 * Parses a numeric tuple index after `.` (such as `t.0` or nested `t.0.1`,
 * which the context-free lexer scans as one `NUMBER` token `"0.1"`).
 */
static bool parse_u32_slice(const char *s, size_t len, uint32_t *out) {
    if (len == 0) {
        return false;
    }
    uint64_t val = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return false;
        }
        val = val * 10 + (uint64_t)(s[i] - '0');
        if (val > UINT32_MAX) {
            return false;
        }
    }
    *out = (uint32_t)val;
    return true;
}

/* fieldAccess = ".", ( ident | int | int "." int ) ; with the "." on the line of `base`. */
node_id_t ps_parse_field_access(parser_t *p, node_id_t base) {
    if (here(p, TOK_DOT) && peek_n(p, 1) == TOK_NUMBER) {
        uint32_t dot_pos = p->pos;
        ps_advance(p);
        uint32_t num_pos = p->pos;
        str_t txt = token_text(p->ast->src, &p->t[num_pos]);
        const char *dot = memchr(txt.ptr, '.', txt.len);
        if (dot != nullptr) {
            uint32_t i0 = 0, i1 = 0;
            size_t len0 = (size_t)(dot - txt.ptr);
            size_t len1 = txt.len - len0 - 1;
            if (parse_u32_slice(txt.ptr, len0, &i0) &&
                parse_u32_slice(dot + 1, len1, &i1)) {
                ps_advance(p);
                node_id_t n0 = ps_add_node(p, AST_TUPLE_INDEX, dot_pos);
                ps_set_base(p, n0, base);
                ps_node(p, n0)->aux_token = i0;
                ps_stretch(p, n0, num_pos);
                node_id_t n1 = ps_add_node(p, AST_TUPLE_INDEX, num_pos);
                ps_set_base(p, n1, n0);
                ps_node(p, n1)->aux_token = i1;
                ps_stretch(p, n1, num_pos);
                return n1;
            }
        }
        uint32_t idx = 0;
        if (parse_u32_slice(txt.ptr, txt.len, &idx)) {
            ps_advance(p);
            node_id_t n = ps_add_node(p, AST_TUPLE_INDEX, dot_pos);
            ps_set_base(p, n, base);
            ps_node(p, n)->aux_token = idx;
            ps_stretch(p, n, num_pos);
            return n;
        }
        ps_advance(p);
        return ps_recover(p, "expected field name or tuple index");
    }
    node_id_t field = ps_take(p, AST_FIELD);
    ps_set_base(p, field, base);
    ps_set_b(p, field, ps_parse_field_name(p));
    return field;
}

/*
 * "(" in allowStruct is a function when nl and an optional paramList reach
 * ")" with "{" right after it, or contract clauses that lead to one (see
 * ps_function_follows()). A trailing comma still counts; the parameter list
 * reports it.
 */
static bool looks_like_function(const parser_t *p) {
    uint32_t i = ps_skip_nl_from(p, p->pos + 1);
    while (p->t[i].kind == TOK_IDENT) {
        i = ps_skip_nl_from(p, i + 1);
        if (p->t[i].kind != TOK_COMMA) {
            break;
        }
        i = ps_skip_nl_from(p, i + 1);
    }
    return p->t[i].kind == TOK_RPAREN && ps_function_follows(p, i);
}

/* path = ident, { fieldAccess } ; at an ident. */
node_id_t ps_parse_path(parser_t *p) {
    node_id_t path = ps_add_node(p, AST_PATH, p->pos);
    ps_add_kid(p, path, ps_take_ident(p));
    while (ps_tick(p) && here(p, TOK_DOT)) {
        ps_advance(p);
        ps_add_kid(p, path, ps_parse_field_name(p));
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
 * function = "(", nl, [ paramList ], ")", { contract }, block ;
 * receiver = ".", [ ident ] ;
 */
static node_id_t parse_atom(parser_t *p, bool allow) {
    token_kind_t kind = peek(p);
    uint32_t start = p->pos;
    if (ps_at_preserve(p) || kind == TOK_RBRACE) {
        return ps_recover(p, "expected expression");
    }
    if (LEAF[kind] != AST_ERROR) {
        return ps_take(p, LEAF[kind]);
    }
    node_id_t id;
    switch (kind) {
    case TOK_LPAREN:
        if (!allow || !looks_like_function(p)) {
            return ps_parse_delimited(p, AST_GROUP, NODE_NONE, false);
        }
        /* looks_like_function() saw the list through its ")": nothing in it needs recovery. */
        id = ps_take(p, AST_FUNCTION);
        ps_parse_items(p, id, TOK_RPAREN, ps_parse_name);
        if (is(p, TOK_RPAREN)) {
            ps_advance(p);
        }
        if (ps_at_contract_list(p, CLAUSE_FUNCTION)) {
            ps_set_b(p, id, ps_parse_contracts(p, CLAUSE_FUNCTION));
            ps_set_a(p, id, ps_parse_clause_body(p));
        } else {
            ps_set_a(p, id, ps_parse_block(p));
        }
        return id;
    case TOK_IDENT:
        if (!allow || !looks_like_named_struct(p)) {
            return ps_take_ident(p);
        }
        node_id_t path = ps_parse_path(p);
        node_id_t object = ps_parse_delimited(p, AST_OBJECT, NODE_NONE, false);
        id = ps_add_node(p, AST_NAMED_STRUCT, start);
        ps_set_a(p, id, path);
        ps_set_b(p, id, object);
        return id;
    case TOK_LBRACE:
        return ps_parse_delimited(p, AST_OBJECT, NODE_NONE, false);
    case TOK_LBRACKET:
        return ps_parse_delimited(p, AST_LIST, NODE_NONE, false);
    case TOK_DOT:
        id = ps_take(p, AST_RECEIVER);
        if (here(p, TOK_IDENT)) {
            ps_set_a(p, id, ps_take_ident(p));
        }
        return id;
    default:
        return ps_recover(p, "unexpected token");
    }
}

/* postfix(S) = atom(S), { arguments | fieldAccess | indexAccess } ; */
static node_id_t parse_postfix(parser_t *p, bool allow) {
    node_id_t expr = parse_atom(p, allow);
    while (ps_tick(p)) {
        if (here(p, TOK_LPAREN)) {
            expr = ps_parse_delimited(p, AST_CALL, expr, false);
        } else if (here(p, TOK_LBRACKET)) {
            if (!allow && ps_looks_like_contract_list(p, p->pos)) {
                break;
            }
            expr = ps_parse_delimited(p, AST_INDEX, expr, false);
        } else if (here(p, TOK_DOT)) {
            expr = ps_parse_field_access(p, expr);
        } else {
            break;
        }
    }
    return expr;
}

/* A binary or unary node for the operator at token `op`. */
static node_id_t make_op(parser_t *p, ast_kind_t kind, uint32_t op, node_id_t a, node_id_t b) {
    node_id_t id = ps_add_node(p, kind, op);
    ast_node_t *n = ps_node(p, id);
    n->op = p->t[op].kind;
    n->aux_token = op;
    ps_set_base(p, id, a);
    ps_set_b(p, id, b);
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
        if (!ps_push_depth(p)) {
            return ps_too_deep(p);
        }
        ps_advance(p);
        node_id_t operand = parse_unary(p, allow);
        p->depth--;
        return make_op(p, AST_UNARY, start, operand, NODE_NONE);
    }
    if (kind != TOK_LT || peek_n(p, 1) != TOK_IDENT || peek_n(p, 2) != TOK_GT) {
        return parse_postfix(p, allow);
    }
    uint32_t after = ps_skip_nl_from(p, start + 3);
    bool negative = kind_at(p, after) == TOK_MINUS && kind_at(p, after + 1) == TOK_NUMBER;
    bool tagged = negative || kind_at(p, after) == TOK_NUMBER;
    if (!tagged && !ps_push_depth(p)) {
        return ps_too_deep(p);
    }
    ps_advance(p);
    node_id_t tag = ps_take_ident(p);
    uint8_t flags = is_known_width(token_text(p->ast->src, &p->t[start + 1])) ? AST_F_KNOWN_WIDTH : 0;
    ps_advance(p);
    ps_skip_nl(p);
    node_id_t id = ps_add_node(p, tagged ? AST_TAGGED : AST_CAST, start);
    ps_set_a(p, id, tag);
    ps_node(p, id)->flags = flags | (negative ? AST_F_NEGATIVE : 0);
    if (tagged) {
        if (negative) {
            ps_advance(p);
        }
        ps_stretch(p, id, p->pos);
        ps_advance(p);
    } else {
        ps_set_b(p, id, parse_unary(p, allow));
        p->depth--;
    }
    return id;
}

/*
 * expr(S) = logicalAnd(S), { "||", nl, logicalAnd(S) } ; and so on, down to
 * product(S) = unary(S), { ( "*" | "/" | "%" ), nl, unary(S) } ;
 * Reads operators of binding power `min` and up. comparison(S) and
 * range(S) ps_take one operator: a second is reported and folded in, so the
 * rest of the line stays in the tree. A token starting its line is never
 * an operator here.
 */
static node_id_t parse_binary(parser_t *p, bool allow, int min) {
    node_id_t left = parse_unary(p, allow);
    uint32_t seen = 0; /* the binding powers this level has read */
    for (int prec; ps_tick(p) && !starts_line(p, p->pos) && (prec = PREC[peek(p)]) >= min;) {
        if ((prec == PREC_CMP || prec == PREC_RANGE) && (seen & 1u << prec) != 0) {
            ps_diagnose_at(p, p->pos,
                        prec == PREC_CMP ? "chained comparison operator" : "chained range operator");
        }
        seen |= 1u << prec;
        uint32_t op = p->pos;
        ps_advance(p);
        ps_skip_nl(p);
        left = make_op(p, AST_BINARY, op, left, parse_binary(p, allow, prec + 1));
    }
    return left;
}

node_id_t ps_parse_expression(parser_t *p) {
    return parse_binary(p, true, 1);
}

node_id_t ps_parse_cond_expr(parser_t *p) {
    return parse_binary(p, false, 1);
}

