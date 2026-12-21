/*
 * syntax/parser/nodes.c - Cursor, diagnostics, recovery, and node/child pool builders.
 */

#include "syntax/parser/internal.h"

#include <stdlib.h>
#include <string.h>

void ps_push_diag(parser_t *p, uint32_t tok, const char *message) {
    diag_t diag = {p->t[tok].offset, p->t[tok].line, p->t[tok].col, message};
    if (!array_push(p->arena, p->diags, diag)) {
        p->oom = true;
    }
}

/* Moves past the current token, reporting it if it is a stray leader. */
void ps_advance(parser_t *p) {
    if (p->pos + 1 < p->count) {
        if (is_stray(p, p->pos) && p->diags != nullptr && !p->oom) {
            ps_push_diag(p, p->pos, "unexpected character");
        }
        p->pos++;
    }
}

bool ps_accept(parser_t *p, token_kind_t kind) {
    if (!is(p, kind)) {
        return false;
    }
    ps_advance(p);
    return true;
}

/* nl = { newline } ; */
void ps_skip_nl(parser_t *p) {
    while (is(p, TOK_NEWLINE)) {
        ps_advance(p);
    }
}

uint32_t ps_skip_nl_from(const parser_t *p, uint32_t i) {
    while (p->t[i].kind == TOK_NEWLINE) {
        i++;
    }
    return i;
}

/* ---- diagnostics and recovery ---- */

/* A token recovery must not consume: the newline that ends the statement, or one a rule needs. */
bool ps_at_preserve(const parser_t *p) {
    token_kind_t kind = peek(p);
    return kind == TOK_NEWLINE || kind == TOK_EOF ||
           (kind == TOK_RBRACE && (p->block > 0 || p->object > 0)) ||
           (kind == TOK_COMMA && p->in_comma) ||
           (kind == TOK_RPAREN && p->paren > 0) || (kind == TOK_RBRACKET && p->bracket > 0);
}

bool ps_quiet(const parser_t *p) {
    return p->pos == p->quiet_at;
}

/* Appends a diagnostic with no cascade check and marks the error point. */
void ps_report_at(parser_t *p, uint32_t tok, const char *message) {
    p->quiet_at = tok;
    /* The lexer reported TOK_ERROR, and a stray leader is reported when consumed. */
    if (p->diags != nullptr && !p->oom && kind_at(p, tok) != TOK_ERROR) {
        ps_push_diag(p, tok, message);
    }
}

/* Appends a limit diagnostic unconditionally (never suppressed by TOK_ERROR). */
void ps_report_limit(parser_t *p, const char *message) {
    p->quiet_at = p->pos;
    if (p->diags != nullptr && !p->oom) {
        ps_push_diag(p, p->pos, message);
    }
}

/* Appends a diagnostic unless it repeats the error at the cursor. */
void ps_diagnose_at(parser_t *p, uint32_t tok, const char *message) {
    if (!ps_quiet(p)) {
        ps_report_at(p, tok, message);
    }
}

/* Spends fuel. False when parsing must stop. */
bool ps_tick(parser_t *p) {
    if (p->oom || p->stuck) {
        return false;
    }
    if (p->steps++ >= p->fuel) {
        p->stuck = true;
        ps_report_limit(p, "internal parser limit");
        return false;
    }
    return true;
}

/* Skips through the next newline, stopping before what ps_at_preserve() keeps. */
void ps_synchronize(parser_t *p) {
    if (p->oom || ps_at_preserve(p)) {
        return;
    }
    do {
        ps_advance(p);
    } while (!ps_at_preserve(p));
    ps_accept(p, TOK_NEWLINE);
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
bool ps_reserve(parser_t *p, void *buf_slot, uint32_t len, uint32_t *cap, uint32_t need,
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
ast_node_t *ps_node(parser_t *p, node_id_t id) {
    return id < p->nnodes ? &p->nodes[id] : &p->sink;
}

node_id_t ps_add_node(parser_t *p, ast_kind_t kind, uint32_t tok) {
    if (!ps_reserve(p, &p->nodes, p->nnodes, &p->nodes_cap, 1, sizeof *p->nodes)) {
        return NODE_NONE;
    }
    p->nodes[p->nnodes] = (ast_node_t){
        .kind = kind, .op = TOK_EOF, .first_token = tok, .last_token = tok,
        .aux_token = UINT32_MAX, .a = NODE_NONE, .b = NODE_NONE, .c = NODE_NONE,
    };
    return p->nnodes++;
}

/* Extends the span of `id` through token `tok`. */
void ps_stretch(parser_t *p, node_id_t id, uint32_t tok) {
    ast_node_t *n = ps_node(p, id);
    if (tok > n->last_token) {
        n->last_token = tok;
    }
}

/* Extends the span of `id` over `child`. */
void ps_adopt(parser_t *p, node_id_t id, node_id_t child) {
    if (child != NODE_NONE) {
        ps_stretch(p, id, ps_node(p, child)->last_token);
    }
}

/* Sets one child slot and extends the span over it. */
#define SETTER(slot)                                                    \
    void ps_set_##slot(parser_t *p, node_id_t id, node_id_t child) {    \
        ps_node(p, id)->slot = child;                                   \
        ps_adopt(p, id, child);                                         \
    }
SETTER(a)
SETTER(b)
SETTER(c)

/* Moves the pairs of the owner on top of the stack into the pool. */
void ps_finish_kids(parser_t *p) {
    uint32_t end = p->nstack, start = end;
    node_id_t owner = p->stack[end - 1].owner;
    while (start > 0 && p->stack[start - 1].owner == owner) {
        start--;
    }
    if (!ps_reserve(p, &p->pool, p->npool, &p->pool_cap, end - start + 1, sizeof *p->pool)) {
        return;
    }
    p->nodes[owner].kids = p->npool;
    p->pool[p->npool++] = end - start;
    for (uint32_t i = start; i < end; i++) {
        p->pool[p->npool++] = p->stack[i].child;
    }
    p->nstack = start;
}

void ps_add_kid(parser_t *p, node_id_t id, node_id_t child) {
    if (id == NODE_NONE || child == NODE_NONE) {
        return;
    }
    while (!p->oom && p->nstack > 0 && p->stack[p->nstack - 1].owner > id) {
        ps_finish_kids(p);
    }
    if (!ps_reserve(p, &p->stack, p->nstack, &p->stack_cap, 1, sizeof *p->stack)) {
        return;
    }
    p->stack[p->nstack].owner = id;
    p->stack[p->nstack++].child = child;
    ps_adopt(p, id, child);
}

/* A call, index, or field starts at its base, as a binary starts at its left. */
void ps_set_base(parser_t *p, node_id_t id, node_id_t base) {
    ps_set_a(p, id, base);
    ast_node_t *n = ps_node(p, id), *b = ps_node(p, base);
    if (base != NODE_NONE && b->first_token < n->first_token) {
        n->first_token = b->first_token;
    }
}

/* Skips what recovery does not keep and covers the skip with an error node. */
node_id_t ps_skip_error(parser_t *p) {
    uint32_t start = p->pos;
    ps_synchronize(p);
    node_id_t id = ps_add_node(p, AST_ERROR, start);
    ps_stretch(p, id, p->pos > start ? p->pos - 1 : start);
    return id;
}

/*
 * Diagnoses at the cursor and skips. Right after another error nothing is
 * reported or skipped, so the statement on the next line stays intact; the
 * error node then sits on the newline recovery consumed.
 */
node_id_t ps_recover(parser_t *p, const char *message) {
    if (ps_quiet(p)) {
        uint32_t at = p->pos > 0 && p->t[p->pos - 1].kind == TOK_NEWLINE ? p->pos - 1 : p->pos;
        return ps_add_node(p, AST_ERROR, at);
    }
    ps_report_at(p, p->pos, message);
    return ps_skip_error(p);
}

/* Takes `closer`, or diagnoses (unless already quiet), skips, and takes it if found. */
void ps_expect_closer(parser_t *p, token_kind_t closer, const char *message) {
    if (ps_accept(p, closer)) {
        return;
    }
    if (!ps_quiet(p)) {
        ps_report_at(p, p->pos, message);
    }
    ps_synchronize(p);
    ps_accept(p, closer);
}

/* True when another nested construct may be entered; pair with p->depth--. */
bool ps_push_depth(parser_t *p) {
    if (p->depth >= MAX_NEST) {
        return false;
    }
    p->depth++;
    return true;
}

/* Past MAX_NEST: diagnose once and skip the construct without parsing it. */
node_id_t ps_too_deep(parser_t *p) {
    if (!p->deep_reported) {
        ps_report_limit(p, "nesting too deep");
        p->deep_reported = true;
    }
    return ps_skip_error(p);
}

