/*
 * syntax/lexer/scan.c - UTF-8 text, comment, string, number, and operator scanners.
 */

#include "syntax/lexer/internal.h"

#include <string.h>

/* Length of UTF-8 sequence at s[0..avail)
 * (no overlongs, surrogates, or values past U+10FFFF), or 0. ASCII, NUL
 * included, is length 1. */
static size_t utf8_len(const unsigned char *s, size_t avail) {
    unsigned c = s[0];
    if (c < 0x80) {
        return 1;
    }
    if (c < 0xC2 || c > 0xF4) {
        return 0;
    }
    size_t n = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2;
    if (avail < n) {
        return 0;
    }
    unsigned lo = c == 0xE0 ? 0xA0 : c == 0xF0 ? 0x90 : 0x80;
    unsigned hi = c == 0xED ? 0x9F : c == 0xF4 ? 0x8F : 0xBF;
    if (s[1] < lo || s[1] > hi) {
        return 0;
    }
    for (size_t i = 2; i < n; i++) {
        if ((s[i] & 0xC0) != 0x80) {
            return 0;
        }
    }
    return n;
}

/* Consumes one character of a string or comment. A NUL or a byte that starts
 * no well-formed UTF-8 is consumed alone, and the first one is kept in *bad. */
static void text_char(lexer_t *lx, size_t *bad) {
    size_t n = lx->src[lx->pos] != 0 ? utf8_len(lx->src + lx->pos, lx->len - lx->pos) : 0;
    if (n == 0 && *bad == SIZE_MAX) {
        *bad = lx->pos;
    }
    lx->pos += n != 0 ? n : 1;
}

static void diagnose_text(lexer_t *lx, size_t bad) {
    lx_diagnose(lx, bad, lx->src[bad] == 0 ? "unexpected character" : "invalid UTF-8");
}

/* comment = ";", { ? any character except CR or LF ? } ; the break is left. */
void lx_skip_comment(lexer_t *lx) {
    size_t bad = SIZE_MAX;
    for (lx->pos++; lx->pos < lx->len && lx->src[lx->pos] != '\n' && lx->src[lx->pos] != '\r';) {
        text_char(lx, &bad);
    }
    if (bad != SIZE_MAX) {
        diagnose_text(lx, bad);
    }
}

/*
 * escape = "\", ( "n" | "t" | "r" | "\" | '"' | "{" | "}"
 *                | ( "x" | "X" ), hexDigit, hexDigit ) ;
 *
 * Consumes the escape and returns whether it matched. On failure it consumes
 * the backslash and the byte after it, unless that byte is a line break
 * (which ends the literal), or a NUL or non-ASCII byte (which the string
 * loop then reads as text).
 */
static bool consume_escape(lexer_t *lx) {
    unsigned c = lx_byte_at(lx, ++lx->pos);
    if (c == '\r' || c == '\n' || c == 0 || c >= 0x80) {
        return false;
    }
    lx->pos++;
    if (strchr("ntr\\\"{}", (int)c) != nullptr) {
        return true;
    }
    if ((c | 0x20) != 'x') {
        return false;
    }
    if (lx_is_hex(lx_byte_at(lx, lx->pos)) && lx_is_hex(lx_byte_at(lx, lx->pos + 1))) {
        lx->pos += 2;
        return true;
    }
    return false;
}

/*
 * string = pure | rich ;  bytes = "b", string ;  locator = "p", string ;
 * pure   = "'", { ? any character except apostrophe, CR or LF ? }, "'" ;
 * rich   = '"', { richChar | escape }, '"' ;
 *
 * A literal that does not close stops before the line break and reports
 * "unterminated string" at its start, then its first bad character. A closed
 * one reports its first bad character and its first bad escape, in source
 * order: by offset, which matters only when both columns saturate. Either
 * way a literal with a problem is one TOK_ERROR.
 */
void lx_scan_string(lexer_t *lx, token_kind_t kind) {
    size_t start = lx->pos;
    if (kind != TOK_STRING) {
        lx->pos++; /* the b or p prefix */
    }
    unsigned char quote = lx->src[lx->pos++];
    size_t bad = SIZE_MAX;
    size_t bad_escape = SIZE_MAX;
    bool closed = false;
    while (!closed && lx->pos < lx->len && lx->src[lx->pos] != '\n' && lx->src[lx->pos] != '\r') {
        unsigned char c = lx->src[lx->pos];
        size_t at = lx->pos;
        if (c == quote) {
            lx->pos++;
            closed = true;
        } else if (quote == '"' && c == '\\') {
            if (!consume_escape(lx) && bad_escape == SIZE_MAX) {
                bad_escape = at;
            }
        } else {
            text_char(lx, &bad);
        }
    }
    if (!closed) {
        lx_diagnose(lx, start, "unterminated string");
        bad_escape = SIZE_MAX;
    }
    if (bad_escape < bad) {
        lx_diagnose(lx, bad_escape, "invalid string escape");
    }
    if (bad != SIZE_MAX) {
        diagnose_text(lx, bad);
    }
    if (bad < bad_escape && bad_escape != SIZE_MAX) {
        lx_diagnose(lx, bad_escape, "invalid string escape");
    }
    lx_emit(lx, closed && bad == SIZE_MAX && bad_escape == SIZE_MAX ? kind : TOK_ERROR, start);
}

/* digits = digit, { digit | "_" } ; the caller has seen the first digit. */
static size_t skip_digits(const lexer_t *lx, size_t p) {
    while (++p < lx->len && (lx_is_digit(lx->src[p]) || lx->src[p] == '_')) {
    }
    return p;
}

/*
 * number   = digits, fraction, [ exponent ] | digits, exponent | integer ;
 * integer  = hexadecimal | binary | digits ;
 * fraction = ".", digits ;  exponent = ( "e" | "E" ), [ "+" | "-" ], digits ;
 * duration = integer, ( "us" | "ms" | ( "s" | "m" | "h" ), unitBoundary ) ;
 *
 * Radix tails may be empty or hold any underscores ("0x", "0b_"). A fraction
 * or exponent is taken only when a digit follows, so "1..3" is a range and
 * "1e" is a number then an ident.
 */
void lx_scan_number(lexer_t *lx) {
    size_t start = lx->pos;
    size_t p = start;
    bool integer = true;
    unsigned radix = lx->src[p] == '0' ? lx_byte_at(lx, p + 1) | 0x20 : 0;
    if (radix == 'x') {
        for (p += 2; p < lx->len && (lx_is_hex(lx->src[p]) || lx->src[p] == '_'); p++) {
        }
    } else if (radix == 'b') {
        for (p += 2; p < lx->len && (lx->src[p] == '0' || lx->src[p] == '1' || lx->src[p] == '_'); p++) {
        }
    } else {
        p = skip_digits(lx, p);
        if (lx_byte_at(lx, p) == '.' && lx_is_digit(lx_byte_at(lx, p + 1))) {
            p = skip_digits(lx, p + 1);
            integer = false;
        }
        if ((lx_byte_at(lx, p) | 0x20) == 'e') {
            unsigned next = lx_byte_at(lx, p + 1);
            size_t digit = p + 1 + (next == '+' || next == '-');
            if (lx_is_digit(lx_byte_at(lx, digit))) {
                p = skip_digits(lx, digit);
                integer = false;
            }
        }
    }
    size_t unit = 0;
    unsigned u0 = lx_byte_at(lx, p);
    unsigned u1 = lx_byte_at(lx, p + 1);
    if (integer && (u0 == 'u' || u0 == 'm') && u1 == 's') {
        unit = 2;
    } else if (integer && (u0 == 's' || u0 == 'm' || u0 == 'h') && !lx_is_name_char(u1)) {
        unit = 1;
    }
    lx->pos = p + unit;
    lx_emit(lx, unit != 0 ? TOK_DURATION : TOK_NUMBER, start);
}

/* Multi-byte operators, each before any spelling that is its prefix. The
 * second byte of every one is "=" or a repeat of the first. */
static const struct {
    char text[4];
    token_kind_t kind;
} LONG_OPERATORS[] = {
    {"!==", TOK_BANG_EQ_EQ}, {"===", TOK_EQ_EQ_EQ}, {"||", TOK_PIPE_PIPE}, {"&&", TOK_AMP_AMP},
    {"==", TOK_EQ_EQ},       {"!=", TOK_BANG_EQ},   {"<=", TOK_LT_EQ},     {">=", TOK_GT_EQ},
    {"..", TOK_DOT_DOT},     {"<<", TOK_LT_LT},     {">>", TOK_GT_GT},
};

/* One-byte operators and the five leader-only characters. TOK_EOF (0) is "none". */
static const token_kind_t SHORT_OPERATORS[256] = {
    ['|'] = TOK_PIPE,     ['^'] = TOK_CARET,    ['&'] = TOK_AMP,      ['<'] = TOK_LT,
    ['>'] = TOK_GT,       ['+'] = TOK_PLUS,     ['-'] = TOK_MINUS,    ['*'] = TOK_STAR,
    ['/'] = TOK_SLASH,    ['%'] = TOK_PERCENT,  ['!'] = TOK_BANG,     ['~'] = TOK_TILDE,
    ['='] = TOK_EQ,       ['.'] = TOK_DOT,      [','] = TOK_COMMA,    [':'] = TOK_COLON,
    ['('] = TOK_LPAREN,   [')'] = TOK_RPAREN,   ['{'] = TOK_LBRACE,   ['}'] = TOK_RBRACE,
    ['['] = TOK_LBRACKET, [']'] = TOK_RBRACKET, ['$'] = TOK_DOLLAR,   ['#'] = TOK_HASH,
    ['@'] = TOK_AT,       ['?'] = TOK_QUESTION, ['\\'] = TOK_BACKSLASH,
};

/* Emits the longest operator at the cursor, or TOK_ERROR for a byte that
 * starts no production. */
void lx_scan_operator(lexer_t *lx) {
    size_t start = lx->pos;
    unsigned char c0 = lx->src[start];
    unsigned char c1 = lx_byte_at(lx, start + 1);
    bool may_be_long = c1 == '=' || c1 == c0;
    for (size_t i = 0; may_be_long && i < sizeof LONG_OPERATORS / sizeof LONG_OPERATORS[0]; i++) {
        const char *text = LONG_OPERATORS[i].text;
        size_t n = 0;
        while (text[n] != 0 && lx_byte_at(lx, start + n) == (unsigned char)text[n]) {
            n++;
        }
        if (text[n] == 0) {
            lx->pos += n;
            lx_emit(lx, LONG_OPERATORS[i].kind, start);
            return;
        }
    }
    token_kind_t kind = SHORT_OPERATORS[c0];
    if (kind == TOK_EOF) {
        lx_diagnose(lx, start, "unexpected character");
        kind = TOK_ERROR;
    }
    lx->pos++;
    lx_emit(lx, kind, start);
}

/* See lexer.h. */
