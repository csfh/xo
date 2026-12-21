/*
 * syntax/lexer/lexer.c - Scanner for the lexical grammar in NORTHSTAR.md section 2.
 *
 * One pass with no context: skip trivia, then the longest match wins.
 * Lookahead reads through byte_at(), which returns 0 past `len`, so `src`
 * never needs a trailing NUL sentinel. An embedded NUL before `len` matches
 * nothing and is an unexpected character, even in a string or comment.
 * Strings and comments never span a line, so every diagnostic is on the
 * current line.
 */

#include "syntax/lexer/internal.h"

#include <stdlib.h>
#include <string.h>

#ifdef XO_TEST
/* Test-only, like arena_test_fail_after(): lets `count` token-buffer growths
 * succeed, fails the next one, then turns itself off. Negative disables it. */
static int growth_fail_countdown = -1;

void lex_test_fail_growth_after(int count);

void lex_test_fail_growth_after(int count) {
    growth_fail_countdown = count;
}

static bool growth_should_fail(void) {
    if (growth_fail_countdown < 0) {
        return false;
    }
    return growth_fail_countdown-- == 0;
}
#else
static bool growth_should_fail(void) {
    return false;
}
#endif

/* Byte at `pos`, or 0 when `pos >= lx->len`. */
static uint32_t col_of(const lexer_t *lx, size_t pos) {
    size_t dist = pos - lx->line_start;
    return dist < TOKEN_COL_MAX - 1 ? (uint32_t)dist + 1 : TOKEN_COL_MAX;
}

void lx_diagnose(lexer_t *lx, size_t pos, const char *message) {
    diag_t diag = {
        .offset = (uint32_t)pos,
        .line = lx->line,
        .col = col_of(lx, pos),
        .message = message,
    };
    if (lx->diags != nullptr && !lx->oom && !array_push(lx->arena, lx->diags, diag)) {
        lx->oom = true;
    }
}

/* Appends the token that runs from `start` to the cursor. */
void lx_emit(lexer_t *lx, token_kind_t kind, size_t start) {
    token_t tok = {
        .offset = (uint32_t)start,
        .len = (uint32_t)(lx->pos - start),
        .line = lx->line,
        .col = col_of(lx, start),
        .kind = kind,
    };
    if (lx->oom) {
        return;
    }
    if (lx->count == lx->cap) {
        size_t cap = lx->cap * 2 + 64;
        bool fits = cap <= SIZE_MAX / sizeof *lx->tokens && !growth_should_fail();
        token_t *grown = fits ? realloc(lx->tokens, cap * sizeof *grown) : nullptr;
        if (grown == nullptr) {
            lx->oom = true;
            return;
        }
        lx->tokens = grown;
        lx->cap = cap;
    }
    lx->tokens[lx->count++] = tok;
}

const char *token_kind_name(token_kind_t kind) {
    switch (kind) {
#define XO_TOKEN_NAME(kind, name) \
    case TOK_##kind:              \
        return name;
        XO_TOKEN_KINDS(XO_TOKEN_NAME)
#undef XO_TOKEN_NAME
    case TOK_KIND_COUNT:
        break;
    }
    return "unknown";
}

/* See lexer.h. */
token_array_t lex_file(arena_t *arena, str_t src, diag_array_t *diags) {
    if (arena == nullptr || (src.ptr == nullptr && src.len > 0)) {
        return (token_array_t){};
    }
    lexer_t lx = {
        .arena = arena,
        .diags = diags,
        .src = (const unsigned char *)(src.ptr != nullptr ? src.ptr : ""),
        .len = src.len,
        .line = 1,
    };
    if (lx.len > LEX_SOURCE_MAX) {
        lx_diagnose(&lx, 0, "source file is too large");
        lx.len = 0;
    }
    const unsigned char *s = lx.src;
    while (lx.pos < lx.len && !lx.oom) {
        size_t start = lx.pos;
        unsigned char c = s[start];
        if (c == ' ' || c == '\t') {
            lx.pos++;
        } else if (c == ';') {
            lx_skip_comment(&lx);
        } else if (c == '\n' || c == '\r') {
            /* newline = cr, lf | cr | lf ; each break is its own token. */
            lx.pos += 1 + (c == '\r' && lx_byte_at(&lx, start + 1) == '\n');
            lx_emit(&lx, TOK_NEWLINE, start);
            lx.line++;
            lx.line_start = lx.pos;
        } else if ((c == 'b' || c == 'p') &&
                   (lx_byte_at(&lx, start + 1) == '\'' || lx_byte_at(&lx, start + 1) == '"')) {
            lx_scan_string(&lx, c == 'b' ? TOK_BYTES : TOK_LOCATOR);
        } else if (c == '\'' || c == '"') {
            lx_scan_string(&lx, TOK_STRING);
        } else if (c == '_' && !lx_is_name_char(lx_byte_at(&lx, start + 1))) {
            /* A lone "_" is false; ident = letter, { nameChar } | "_", nameChar, { nameChar } ; */
            lx.pos++;
            lx_emit(&lx, TOK_FALSE, start);
        } else if (lx_is_letter(c) || c == '_') {
            while (++lx.pos < lx.len && lx_is_name_char(s[lx.pos])) {
            }
            lx_emit(&lx, TOK_IDENT, start);
        } else if (lx_is_digit(c)) {
            lx_scan_number(&lx);
        } else {
            lx_scan_operator(&lx);
        }
    }
    if (!lx.oom) {
        lx_emit(&lx, TOK_EOF, lx.pos);
    }
    token_array_t out = {};
    if (!lx.oom && lx.count > 0) {
        out.items = arena_alloc(arena, lx.count * sizeof *out.items);
        if (out.items != nullptr) {
            memcpy(out.items, lx.tokens, lx.count * sizeof *out.items);
            out.len = out.cap = lx.count;
        }
    }
    free(lx.tokens);
    return out;
}
