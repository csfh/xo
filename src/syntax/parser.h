/*
 * syntax/parser.h - Recursive-descent parser for NORTHSTAR.md section 1.
 *
 * Overview
 * --------
 * parse_tokens() walks a token array from lex_file() and builds an ast_t.
 * The parse is syntax only: width-tag names are recorded and unknown names
 * are kept, not rejected. The parser decides leader position: a leader
 * character starts a statement only when it is the first token on its line,
 * and a leader missing its separator is diagnosed here. A syntax error
 * appends one diagnostic (unless the current token is TOK_ERROR, which the
 * lexer already reported, or a "$", "#", "@", "?", or "\" that does not
 * start its line, which is reported once as an unexpected character when
 * it is consumed), and keeps going. Structural errors that cannot produce a
 * node insert an AST_ERROR node; non-structural errors (such as a trailing
 * comma or missing separator) keep the parsed subtree. The tree is still
 * produced when diagnostics were reported, and a successful parse consumes
 * the token array through TOK_EOF.
 *
 * Diagnostics use the same diag_t as the lexer. The message is a string
 * literal. The driver prints `file:line:col: error: message`.
 */

#ifndef XO_SYNTAX_PARSER_H
#define XO_SYNTAX_PARSER_H

#include "base/arena.h"
#include "syntax/ast.h"
#include "syntax/lexer.h"

/*
 * Parses `tokens` as a file.
 *
 * Parameters:
 *   arena  - Arena that owns the node store and any growth of `diags`.
 *            Must be non-NULL. A NULL arena returns an empty tree with
 *            `oom` set.
 *   src    - The source `tokens` were lexed from. Stored on the tree so a
 *            node's text can be recovered. Not copied. `src.ptr` may be NULL
 *            only when `src.len` is 0; otherwise returns an empty tree with
 *            `oom` set.
 *   tokens - Token array ending in TOK_EOF, as lex_file() makes it: a line
 *            ends only at a TOK_NEWLINE token, so adjacent tokens with no
 *            newline token between them are on one line. Not copied; the
 *            tree keeps the pointer. NULL, an empty or NULL-items array, a
 *            length >= UINT32_MAX, or an array that does not end in TOK_EOF
 *            yields an empty tree with `oom` set and parses nothing.
 *   diags  - Diagnostic list to append to, or NULL to keep the tree but drop
 *            the messages. When non-NULL, the list must be zeroed or already
 *            backed by `arena`. Lexer diagnostics already in the list are
 *            left in place.
 *
 * Returns:
 *   The tree. `nodes` and `kids` are empty and `oom` is true when parsing
 *   could not start or an allocation failed. Otherwise `nodes.items[0]` is
 *   the file node. Both arrays are allocated from `arena` at their exact
 *   size; the parser's growing buffers are malloc() memory, freed before
 *   it returns.
 */
[[nodiscard]] ast_t parse_tokens(arena_t *arena, str_t src,
                                 const token_array_t *tokens,
                                 diag_array_t *diags);

#endif
