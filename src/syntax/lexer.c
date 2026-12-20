/*
 * syntax/lexer.c - Scanner for the lexical grammar in NORTHSTAR.md section 2.
 *
 * One pass with no context: skip trivia, then the longest match wins.
 * Lookahead reads through byte_at(), which returns 0 past `len`, so `src`
 * never needs a trailing NUL sentinel. An embedded NUL before `len` matches
 * nothing and is an unexpected character, even in a string or comment.
 * Strings and comments never span a line, so every diagnostic is on the
 * current line.
 */

#include "syntax/lexer.h"

#include <stdlib.h>
#include <string.h>

/*
 * Invariants: pos <= len, and line_start is the offset of the current line.
 * Tokens collect in a malloc() buffer grown by realloc(), which can extend
 * in place, and are copied into the arena once at their exact size: growing
 * an arena array would leave every outgrown buffer behind in the arena.
 */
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

/* ASCII classes. Unsigned wrap-around makes each range one comparison, and
 * `| 0x20` folds upper case onto lower case. */
static bool is_digit(unsigned c) { return c - '0' < 10; }
static bool is_letter(unsigned c) { return (c | 0x20) - 'a' < 26; }
static bool is_hex(unsigned c) { return is_digit(c) || (c | 0x20) - 'a' < 6; }
static bool is_name_char(unsigned c) { return is_letter(c) || is_digit(c) || c == '_'; }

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
static inline unsigned char byte_at(const lexer_t *lx, size_t pos) {
    return pos < lx->len ? lx->src[pos] : 0;
}

/* 1-based byte column of `pos`, saturating at TOKEN_COL_MAX without wrapping. */
static uint32_t col_of(const lexer_t *lx, size_t pos) {
    size_t dist = pos - lx->line_start;
    return dist < TOKEN_COL_MAX - 1 ? (uint32_t)dist + 1 : TOKEN_COL_MAX;
}

static void diagnose(lexer_t *lx, size_t pos, const char *message) {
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
static void emit(lexer_t *lx, token_kind_t kind, size_t start) {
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

/* Length of the well-formed UTF-8 sequence at `s` within `avail` bytes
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
    diagnose(lx, bad, lx->src[bad] == 0 ? "unexpected character" : "invalid UTF-8");
}

/* comment = ";", { ? any character except CR or LF ? } ; the break is left. */
static void skip_comment(lexer_t *lx) {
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
    unsigned c = byte_at(lx, ++lx->pos);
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
    if (is_hex(byte_at(lx, lx->pos)) && is_hex(byte_at(lx, lx->pos + 1))) {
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
static void scan_string(lexer_t *lx, token_kind_t kind) {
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
        diagnose(lx, start, "unterminated string");
        bad_escape = SIZE_MAX;
    }
    if (bad_escape < bad) {
        diagnose(lx, bad_escape, "invalid string escape");
    }
    if (bad != SIZE_MAX) {
        diagnose_text(lx, bad);
    }
    if (bad < bad_escape && bad_escape != SIZE_MAX) {
        diagnose(lx, bad_escape, "invalid string escape");
    }
    emit(lx, closed && bad == SIZE_MAX && bad_escape == SIZE_MAX ? kind : TOK_ERROR, start);
}

/* digits = digit, { digit | "_" } ; the caller has seen the first digit. */
static size_t skip_digits(const lexer_t *lx, size_t p) {
    while (++p < lx->len && (is_digit(lx->src[p]) || lx->src[p] == '_')) {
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
static void scan_number(lexer_t *lx) {
    size_t start = lx->pos;
    size_t p = start;
    bool integer = true;
    unsigned radix = lx->src[p] == '0' ? byte_at(lx, p + 1) | 0x20 : 0;
    if (radix == 'x') {
        for (p += 2; p < lx->len && (is_hex(lx->src[p]) || lx->src[p] == '_'); p++) {
        }
    } else if (radix == 'b') {
        for (p += 2; p < lx->len && (lx->src[p] == '0' || lx->src[p] == '1' || lx->src[p] == '_'); p++) {
        }
    } else {
        p = skip_digits(lx, p);
        if (byte_at(lx, p) == '.' && is_digit(byte_at(lx, p + 1))) {
            p = skip_digits(lx, p + 1);
            integer = false;
        }
        if ((byte_at(lx, p) | 0x20) == 'e') {
            unsigned next = byte_at(lx, p + 1);
            size_t digit = p + 1 + (next == '+' || next == '-');
            if (is_digit(byte_at(lx, digit))) {
                p = skip_digits(lx, digit);
                integer = false;
            }
        }
    }
    size_t unit = 0;
    unsigned u0 = byte_at(lx, p);
    unsigned u1 = byte_at(lx, p + 1);
    if (integer && (u0 == 'u' || u0 == 'm') && u1 == 's') {
        unit = 2;
    } else if (integer && (u0 == 's' || u0 == 'm' || u0 == 'h') && !is_name_char(u1)) {
        unit = 1;
    }
    lx->pos = p + unit;
    emit(lx, unit != 0 ? TOK_DURATION : TOK_NUMBER, start);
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
static void scan_operator(lexer_t *lx) {
    size_t start = lx->pos;
    unsigned char c0 = lx->src[start];
    unsigned char c1 = byte_at(lx, start + 1);
    bool may_be_long = c1 == '=' || c1 == c0;
    for (size_t i = 0; may_be_long && i < sizeof LONG_OPERATORS / sizeof LONG_OPERATORS[0]; i++) {
        const char *text = LONG_OPERATORS[i].text;
        size_t n = 0;
        while (text[n] != 0 && byte_at(lx, start + n) == (unsigned char)text[n]) {
            n++;
        }
        if (text[n] == 0) {
            lx->pos += n;
            emit(lx, LONG_OPERATORS[i].kind, start);
            return;
        }
    }
    token_kind_t kind = SHORT_OPERATORS[c0];
    if (kind == TOK_EOF) {
        diagnose(lx, start, "unexpected character");
        kind = TOK_ERROR;
    }
    lx->pos++;
    emit(lx, kind, start);
}

/* See lexer.h. */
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
        diagnose(&lx, 0, "source file is too large");
        lx.len = 0;
    }
    const unsigned char *s = lx.src;
    while (lx.pos < lx.len && !lx.oom) {
        size_t start = lx.pos;
        unsigned char c = s[start];
        if (c == ' ' || c == '\t') {
            lx.pos++;
        } else if (c == ';') {
            skip_comment(&lx);
        } else if (c == '\n' || c == '\r') {
            /* newline = cr, lf | cr | lf ; each break is its own token. */
            lx.pos += 1 + (c == '\r' && byte_at(&lx, start + 1) == '\n');
            emit(&lx, TOK_NEWLINE, start);
            lx.line++;
            lx.line_start = lx.pos;
        } else if ((c == 'b' || c == 'p') &&
                   (byte_at(&lx, start + 1) == '\'' || byte_at(&lx, start + 1) == '"')) {
            scan_string(&lx, c == 'b' ? TOK_BYTES : TOK_LOCATOR);
        } else if (c == '\'' || c == '"') {
            scan_string(&lx, TOK_STRING);
        } else if (c == '_' && !is_name_char(byte_at(&lx, start + 1))) {
            /* A lone "_" is false; ident = letter, { nameChar } | "_", nameChar, { nameChar } ; */
            lx.pos++;
            emit(&lx, TOK_FALSE, start);
        } else if (is_letter(c) || c == '_') {
            while (++lx.pos < lx.len && is_name_char(s[lx.pos])) {
            }
            emit(&lx, TOK_IDENT, start);
        } else if (is_digit(c)) {
            scan_number(&lx);
        } else {
            scan_operator(&lx);
        }
    }
    if (!lx.oom) {
        emit(&lx, TOK_EOF, lx.pos);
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
