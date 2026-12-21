/*
 * types/scope_interp.c - Resolution and diagnostic shifting for interpolated strings.
 */

#include "types/scope_internal.h"

/* Shifts hole-local diagnostics to the enclosing file's offset/line/col. */
static void forward_hole_diags(resolver_t *r, const diag_array_t *hole_diags,
                               size_t base_off, uint32_t base_line, uint32_t base_col) {
    if (hole_diags->len == 0) {
        return;
    }
    r->out->has_errors = true;
    if (r->diags == nullptr) {
        return;
    }
    for (size_t i = 0; i < hole_diags->len; i++) {
        diag_t d = hole_diags->items[i];
        d.offset += base_off;
        if (d.line == 1) {
            d.col += base_col > 0 ? base_col - 1 : 0;
        }
        d.line += base_line > 0 ? base_line - 1 : 0;
        if (!array_push(r->arena, r->diags, d)) {
            sc_set_oom(r);
            return;
        }
    }
}

/* Reports a diagnostic positioned explicitly at `(offset, line, col)`. */
static void report_at(resolver_t *r, size_t offset, uint32_t line, uint32_t col,
                      const char *message) {
    r->out->has_errors = true;
    if (r->diags == nullptr) {
        return;
    }
    diag_t d = {.offset = offset, .line = line, .col = col, .message = message};
    if (!array_push(r->arena, r->diags, d)) {
        sc_set_oom(r);
    }
}

/* Decodes, parses, and resolves an interpolated rich string into `interp_of[id]`. */
void sc_resolve_interp_string(resolver_t *r, node_id_t id) {
    str_interp_piece_array_t raw = {0};
    size_t err_off = 0;
    uint32_t err_line = 1;
    uint32_t err_col = 1;
    interp_status_t st =
        type_scan_interp(r->arena, r->ast, id, &raw, &err_off, &err_line, &err_col);
    if (st == INTERP_OOM) {
        sc_set_oom(r);
        return;
    }
    if (st != INTERP_OK) {
        r->out->flags[id] |= RESOLVE_F_REJECTED;
        const char *msg = "invalid string interpolation";
        if (st == INTERP_UNTERMINATED) {
            msg = "unterminated interpolation hole in string";
        } else if (st == INTERP_EMPTY) {
            msg = "empty interpolation hole '{}' in string";
        } else if (st == INTERP_DOUBLE_QUOTE) {
            msg = "double-quoted string is not allowed inside interpolation hole";
        }
        report_at(r, err_off, err_line, err_col, msg);
        return;
    }

    interp_info_t *info = arena_new(r->arena, interp_info_t);
    if (info == nullptr) {
        sc_set_oom(r);
        return;
    }
    info->npieces = (uint32_t)raw.len;
    if (raw.len > 0) {
        info->pieces = arena_alloc_zeroed(r->arena, raw.len * sizeof *info->pieces);
        if (info->pieces == nullptr) {
            sc_set_oom(r);
            return;
        }
    }
    r->out->interp_of[id] = info;

    for (size_t i = 0; i < raw.len && !r->out->oom; i++) {
        str_interp_piece_t p = raw.items[i];
        interp_piece_t *dst = &info->pieces[i];
        dst->text = p.text;
        dst->offset = p.offset;
        dst->line = p.line;
        dst->col = p.col;
        dst->is_hole = p.is_hole;
        dst->hole_expr = NODE_NONE;
        if (!p.is_hole) {
            continue;
        }

        diag_array_t hole_diags = {0};
        token_array_t toks = lex_file(r->arena, p.text, &hole_diags);
        if (toks.len == 0) {
            sc_set_oom(r);
            return;
        }
        ast_t hast = parse_tokens(r->arena, p.text, &toks, &hole_diags);
        if (hast.oom) {
            sc_set_oom(r);
            return;
        }
        if (hole_diags.len > 0) {
            forward_hole_diags(r, &hole_diags, p.offset, p.line, p.col);
            continue;
        }
        node_list_t stmts = ast_kids(&hast, 0);
        if (stmts.len != 1) {
            report_at(r, p.offset, p.line, p.col,
                      "expected a single expression in interpolation hole");
            continue;
        }
        const ast_node_t *st_node = ast_get(&hast, stmts.items[0]);
        if (st_node == nullptr || st_node->kind != AST_EXPR_STMT) {
            report_at(r, p.offset, p.line, p.col,
                      "expected an expression in interpolation hole");
            continue;
        }
        node_id_t expr_id = st_node->a;
        size_t hn = hast.nodes.len;
        dst->hole_ast = hast;
        dst->hole_expr = expr_id;
        dst->symbol_of = sc_alloc_filled(r->arena, hn, sizeof *dst->symbol_of, 0xFF);
        dst->shape_of = sc_alloc_filled(r->arena, hn, sizeof *dst->shape_of, 0xFF);
        dst->member_of = sc_alloc_filled(r->arena, hn, sizeof *dst->member_of, 0xFF);
        dst->scope_of = sc_alloc_filled(r->arena, hn, sizeof *dst->scope_of, 0xFF);
        dst->flags = sc_alloc_filled(r->arena, hn, sizeof *dst->flags, 0);
        if (dst->symbol_of == nullptr || dst->shape_of == nullptr || dst->member_of == nullptr ||
            dst->scope_of == nullptr || dst->flags == nullptr) {
            sc_set_oom(r);
            return;
        }

        /* Temporarily redirect resolver state onto the hole AST so scope/capture/
         * receiver/list/shape checks are reused verbatim. Keep `r->predeclared`
         * and `r->reach` on the main AST because outer symbols' `decl` ids and
         * enclosing loop ids belong to the main AST. */
        const ast_t *saved_ast = r->ast;
        diag_array_t *saved_diags = r->diags;
        symbol_id_t *saved_sym = r->out->symbol_of;
        shape_id_t *saved_shape = r->out->shape_of;
        uint32_t *saved_mem = r->out->member_of;
        uint32_t *saved_scope = r->out->scope_of;
        interp_info_t **saved_interp = r->out->interp_of;
        uint16_t *saved_flags = r->out->flags;

        interp_info_t **hinterp = arena_alloc_zeroed(r->arena, hn * sizeof *hinterp);
        if (hinterp == nullptr) {
            sc_set_oom(r);
            return;
        }

        diag_array_t res_diags = {0};
        r->ast = &dst->hole_ast;
        r->diags = &res_diags;
        r->out->symbol_of = dst->symbol_of;
        r->out->shape_of = dst->shape_of;
        r->out->member_of = dst->member_of;
        r->out->scope_of = dst->scope_of;
        r->out->interp_of = hinterp;
        r->out->flags = dst->flags;

        sc_resolve_expr(r, expr_id);

        r->ast = saved_ast;
        r->diags = saved_diags;
        r->out->symbol_of = saved_sym;
        r->out->shape_of = saved_shape;
        r->out->member_of = saved_mem;
        r->out->scope_of = saved_scope;
        r->out->interp_of = saved_interp;
        r->out->flags = saved_flags;

        forward_hole_diags(r, &res_diags, p.offset, p.line, p.col);
    }
}

