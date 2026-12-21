/*
 * syntax/lexer/internal.h - Shared state and scanner helpers for the lexer.
 */

#ifndef XO_SYNTAX_LEXER_INTERNAL_H
#define XO_SYNTAX_LEXER_INTERNAL_H

#include "syntax/lexer.h"

typedef struct lexer_t {
    arena_t *arena;
    diag_array_t *diags;
    token_t *tokens;
    size_t count, cap;
    const unsigned char *src;
    size_t len, pos, line_start;
    uint32_t line;
    bool oom; /* a push failed: stop scanning */
} lexer_t;

static inline bool lx_is_digit(unsigned c) { return c - '0' < 10; }
static inline bool lx_is_letter(unsigned c) { return (c | 0x20) - 'a' < 26; }
static inline bool lx_is_hex(unsigned c) { return lx_is_digit(c) || (c | 0x20) - 'a' < 6; }
static inline bool lx_is_name_char(unsigned c) { return lx_is_letter(c) || lx_is_digit(c) || c == '_'; }

static inline unsigned char lx_byte_at(const lexer_t *lx, size_t pos) {
    return pos < lx->len ? lx->src[pos] : 0;
}

void lx_diagnose(lexer_t *lx, size_t pos, const char *message);
void lx_emit(lexer_t *lx, token_kind_t kind, size_t start);
void lx_skip_comment(lexer_t *lx);
void lx_scan_string(lexer_t *lx, token_kind_t kind);
void lx_scan_number(lexer_t *lx);
void lx_scan_operator(lexer_t *lx);

#endif
