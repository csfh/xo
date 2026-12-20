/*
 * syntax/lexer.h - Lexer for the lexical grammar in NORTHSTAR.md section 2.
 *
 * Overview
 * --------
 * The lexer walks a whole source slice once and produces a flat array of
 * tokens. Token text is a pointer and length into that buffer; nothing is
 * copied. Trivia (spaces, tabs, and `;` line comments) is skipped. Newlines
 * are tokens. `src` does not need to be NUL-terminated.
 *
 * The scan has no context: the same bytes always make the same tokens, and
 * the longest match wins. A leader character is lexed as its ordinary token
 * ("-" is TOK_MINUS, "$" is TOK_DOLLAR); whether it starts a statement is
 * decided by the parser, which also reports a leader that is missing its
 * separator. See NORTHSTAR.md section 1.
 *
 * Errors do not stop the scan. A bad byte or a malformed string becomes a
 * TOK_ERROR token covering the bad span, a diagnostic is appended, and
 * scanning continues. The array always ends with TOK_EOF when allocation
 * succeeds. A string or comment must be well-formed UTF-8 with no NUL byte:
 * the first bad byte in one is diagnosed ("invalid UTF-8" or "unexpected
 * character"), and such a string is TOK_ERROR.
 */

#ifndef XO_SYNTAX_LEXER_H
#define XO_SYNTAX_LEXER_H

#include <stddef.h>
#include <stdint.h>

#include "base/arena.h"
#include "base/array.h"
#include "base/str.h"

/*
 * Kind of one lexical token, listed once as X(KIND, "name"): the enum
 * constant is TOK_KIND and token_kind_name() returns "name".
 *
 * The underlying type is uint8_t so a token stays small when stored in the
 * arena-backed array. Values are contiguous from zero. TOK_EOF is only
 * synthesized at the end of the scan; it does not cover a source byte.
 * TOK_FALSE is the lone `_` token. TOK_ERROR covers a span that matched no
 * production, or a string literal that did not close or contained an
 * illegal escape, a NUL byte, or invalid UTF-8. TOK_DOLLAR, TOK_HASH,
 * TOK_AT, TOK_QUESTION, and TOK_BACKSLASH are the leader characters that
 * are not also operators; the parser accepts them only as statement or arm
 * leaders.
 */
#define XO_TOKEN_KINDS(X) \
    X(EOF, "eof") X(ERROR, "error") X(NEWLINE, "newline") \
    X(BANG_EQ_EQ, "bang_eq_eq") X(EQ_EQ_EQ, "eq_eq_eq") \
    X(PIPE_PIPE, "pipe_pipe") X(AMP_AMP, "amp_amp") X(EQ_EQ, "eq_eq") \
    X(BANG_EQ, "bang_eq") X(LT_EQ, "lt_eq") X(GT_EQ, "gt_eq") \
    X(DOT_DOT, "dot_dot") X(LT_LT, "lt_lt") X(GT_GT, "gt_gt") \
    X(PIPE, "pipe") X(CARET, "caret") X(AMP, "amp") X(LT, "lt") X(GT, "gt") \
    X(PLUS, "plus") X(MINUS, "minus") X(STAR, "star") X(SLASH, "slash") \
    X(PERCENT, "percent") X(BANG, "bang") X(TILDE, "tilde") X(EQ, "eq") \
    X(DOT, "dot") X(COMMA, "comma") X(COLON, "colon") X(LPAREN, "lparen") \
    X(RPAREN, "rparen") X(LBRACE, "lbrace") X(RBRACE, "rbrace") \
    X(LBRACKET, "lbracket") X(RBRACKET, "rbracket") X(DOLLAR, "dollar") \
    X(HASH, "hash") X(AT, "at") X(QUESTION, "question") \
    X(BACKSLASH, "backslash") X(IDENT, "ident") X(FALSE, "false") \
    X(NUMBER, "number") X(DURATION, "duration") X(STRING, "string") \
    X(BYTES, "bytes") X(LOCATOR, "locator")

typedef enum : uint8_t {
#define XO_TOKEN_ENUM(kind, name) TOK_##kind,
    XO_TOKEN_KINDS(XO_TOKEN_ENUM)
#undef XO_TOKEN_ENUM
    TOK_KIND_COUNT,
} token_kind_t;

/* Columns past this saturate: a token stores its column in 24 bits. */
constexpr uint32_t TOKEN_COL_MAX = 0xFFFFFFu;

/* Largest source length accepted by lex_file(). Keeping len < UINT32_MAX
 * guarantees tokens.len (including TOK_EOF) fits in uint32_t for the parser
 * and prevents offset/line collisions with UINT32_MAX sentinels. */
constexpr size_t LEX_SOURCE_MAX = UINT32_MAX - 1;

/*
 * One token, 16 bytes. Its text is `len` bytes at `offset` in the source
 * passed to lex_file(); token_text() returns that slice. `line` and `col`
 * are 1-based and name the first byte. Columns count bytes, so a tab is one
 * column, and saturate at TOKEN_COL_MAX. TOK_EOF has `len == 0` and
 * `offset == src.len` (0 for a source lex_file() refuses as too large).
 */
typedef struct token_t {
    uint32_t offset;
    uint32_t len;
    uint32_t line;
    uint32_t col : 24;
    uint32_t kind : 8; /* a token_kind_t; one type for both fields packs on every ABI */
} token_t;

static_assert(sizeof(token_t) == 16, "token_t must stay 16 bytes");

/* The source bytes of `tok`, aliasing `src`, the buffer it was lexed from.
 * Returns an empty slice when `tok` is NULL or outside `src`. */
static inline str_t token_text(str_t src, const token_t *tok) {
    if (tok == nullptr || (src.ptr == nullptr && tok->len > 0) || tok->offset > src.len ||
        tok->len > src.len - tok->offset) {
        return (str_t){.ptr = "", .len = 0};
    }
    return (str_t){.ptr = src.ptr == nullptr ? "" : src.ptr + tok->offset, .len = tok->len};
}

/* Arena-backed list of tokens. A zeroed value is an empty list. */
typedef array_t(token_t) token_array_t;

/*
 * One diagnostic. The lexer's and parser's `message` points at a string
 * literal owned by the program. The check stage (types/) formats messages
 * that name symbols and types into the arena it was given, so those live
 * as long as that arena. `line` and `col` are 1-based and refer to the
 * start of the offending span: for the lexer, the bad byte, the start of an
 * unterminated literal including any b or p prefix, or the bad escape.
 */
typedef struct diag_t {
    /* Byte offset in the source. Unlike `col` it never saturates, so it is
       what orders diagnostics. */
    uint32_t offset;

    /* 1-based line of the diagnostic. */
    uint32_t line;

    /* 1-based byte column of the diagnostic, saturating at TOKEN_COL_MAX. */
    uint32_t col;

    /* Short English explanation. Never NULL for a diagnostic the lexer appends. */
    const char *message;
} diag_t;

/*
 * Arena-backed list of diagnostics. A zeroed value is an empty list.
 * lex_file() appends to whatever is already here; it does not clear it.
 * Storage allocated for this list must come from the same arena passed to
 * lex_file(), which is automatic when the list starts zeroed.
 */
typedef array_t(diag_t) diag_array_t;

/*
 * Stable name for `kind`, used by the driver and by tests.
 *
 * Returns a non-NULL snake_case name such as "dollar" or "eq_eq_eq".
 * An out-of-range value returns "unknown", which is not a kind the lexer
 * emits.
 */
const char *token_kind_name(token_kind_t kind);

/*
 * Lexes the source file `src` into an array of tokens allocated from `arena`.
 *
 * Parameters:
 *   arena - Arena that owns the token array and any growth of `diags`.
 *           Must be non-NULL. A NULL arena yields an empty array because
 *           nothing can be stored.
 *   src   - Source bytes. Need not be NUL-terminated. `src.ptr` may be NULL
 *           only when `src.len` is 0; a NULL `ptr` with non-zero `len`
 *           yields an empty array. An embedded NUL before `src.len` is an
 *           unexpected character, including inside a string or comment,
 *           where it does not end the literal or comment and is diagnosed
 *           if it is the first bad byte there. A source longer than
 *           LEX_SOURCE_MAX bytes is not read at all: it is diagnosed as
 *           "source file is too large" at 1:1 and gives a lone TOK_EOF at
 *           offset 0.
 *   diags - Diagnostic list to append to, or NULL to keep the tokens but
 *           drop the messages. When non-NULL, the list must be zeroed or
 *           already backed by `arena`.
 *
 * Returns:
 *   The tokens in source order, ending with TOK_EOF (`tokens.len >= 1`).
 *   On allocation failure or invalid arguments (`arena == NULL`, or
 *   `src.ptr == NULL && src.len > 0`), returns an empty array
 *   (`tokens.len == 0 && tokens.items == NULL`).
 *
 * Invariants:
 *   - Every non-EOF token's slice lies entirely inside `src.ptr[0, src.len)`.
 *   - The array is allocated once, at its exact size (`cap == len`).
 *   - Trivia is not represented. Each CR, LF, or CRLF is its own newline
 *     token; the grammar does not collapse a run of blank lines.
 *   - A lexical error appends at most the diagnostics described above and
 *     always leaves the lexer positioned to continue.
 */
[[nodiscard]] token_array_t lex_file(arena_t *arena, str_t src, diag_array_t *diags);

#endif
