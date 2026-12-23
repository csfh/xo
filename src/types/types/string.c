/*
 * types/types/string.c - String/interpolation literal decoding and type
 * diagnostics.
 */

#include "types/types.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static int digit_value(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return 10 + (c - 'a');
    }
    if (c >= 'A' && c <= 'F') {
        return 10 + (c - 'A');
    }
    return -1;
}

string_status_t type_decode_string(arena_t *arena, const ast_t *ast, node_id_t id, str_t *out) {
    const ast_node_t *node = ast_get(ast, id);
    if (node == nullptr ||
        (node->kind != AST_STRING && node->kind != AST_BYTES && node->kind != AST_LOCATOR)) {
        return STRING_NOT_STRING;
    }
    str_t text = ast_token_text(ast, node->first_token);
    if (node->kind == AST_BYTES || node->kind == AST_LOCATOR) {
        if (text.len < 3) {
            return STRING_NOT_STRING;
        }
        text.ptr++;
        text.len--;
    }
    if (text.len < 2) {
        return STRING_NOT_STRING;
    }
    char quote = text.ptr[0];
    if (quote == '\'') {
        if (text.ptr[text.len - 1] != '\'') {
            return STRING_NOT_STRING;
        }
        if (out != nullptr) {
            size_t len = text.len - 2;
            *out = (str_t){.ptr = len == 0 ? "" : text.ptr + 1, .len = len};
        }
        return STRING_OK;
    }
    if (quote != '"' || text.ptr[text.len - 1] != '"') {
        return STRING_NOT_STRING;
    }

    size_t body_len = text.len - 2;
    const char *body = text.ptr + 1;
    char *buf = nullptr;
    if (out != nullptr && body_len > 0) {
        if (arena == nullptr) {
            return STRING_OOM;
        }
        buf = arena_alloc(arena, body_len);
        if (buf == nullptr) {
            return STRING_OOM;
        }
    }

    size_t n = 0;
    for (size_t i = 0; i < body_len; i++) {
        char c = body[i];
        if (c == '{') {
            return STRING_INTERPOLATION;
        }
        if (c == '\\' && i + 1 < body_len) {
            char next = body[++i];
            char decoded = next;
            switch (next) {
            case 'n':
                decoded = '\n';
                break;
            case 't':
                decoded = '\t';
                break;
            case 'r':
                decoded = '\r';
                break;
            case '\\':
            case '"':
            case '{':
            case '}':
                decoded = next;
                break;
            case 'x':
            case 'X':
                if (i + 2 < body_len) {
                    int hi = digit_value(body[i + 1]);
                    int lo = digit_value(body[i + 2]);
                    if (hi >= 0 && lo >= 0) {
                        decoded = (char)((hi << 4) | lo);
                        i += 2;
                    }
                }
                break;
            default:
                break;
            }
            if (buf != nullptr) {
                buf[n] = decoded;
            }
            n++;
        } else {
            if (buf != nullptr) {
                buf[n] = c;
            }
            n++;
        }
    }

    if (out != nullptr) {
        *out = n == 0 ? (str_t){.ptr = "", .len = 0} : (str_t){.ptr = buf, .len = n};
    }
    return STRING_OK;
}

interp_status_t type_scan_interp(arena_t *arena, const ast_t *ast, node_id_t id,
                                 str_interp_piece_array_t *out,
                                 size_t *err_offset, uint32_t *err_line, uint32_t *err_col) {
    const ast_node_t *node = ast_get(ast, id);
    if (node == nullptr ||
        (node->kind != AST_STRING && node->kind != AST_BYTES && node->kind != AST_LOCATOR)) {
        return INTERP_NOT_STRING;
    }
    const token_t *tok = ast_token(ast, node->first_token);
    if (tok == nullptr ||
        (tok->kind != TOK_STRING && tok->kind != TOK_BYTES && tok->kind != TOK_LOCATOR)) {
        return INTERP_NOT_STRING;
    }
    str_t text = token_text(ast->src, tok);
    size_t prefix = (node->kind == AST_BYTES || node->kind == AST_LOCATOR) ? 1 : 0;
    if (text.len < prefix + 2 || text.ptr[prefix] != '"' || text.ptr[text.len - 1] != '"') {
        return INTERP_NOT_STRING;
    }

    size_t body_len = text.len - prefix - 2;
    const char *body = text.ptr + prefix + 1;
    char *lit_buf = body_len > 0 ? arena_alloc(arena, body_len) : nullptr;
    if (body_len > 0 && lit_buf == nullptr) {
        return INTERP_OOM;
    }
    size_t lit_start = 0;
    size_t lit_len = 0;

    for (size_t i = 0; i < body_len; i++) {
        char c = body[i];
        if (c == '{') {
            if (lit_len > 0) {
                str_interp_piece_t p = {
                    .text = {.ptr = lit_buf + lit_start, .len = lit_len},
                    .is_hole = false,
                };
                if (!array_push(arena, out, p)) {
                    return INTERP_OOM;
                }
                lit_start += lit_len;
                lit_len = 0;
            }
            size_t hole_open = i;
            size_t hole_start = i + 1;
            int depth = 1;
            bool in_pure = false;
            size_t j = hole_start;
            for (; j < body_len; j++) {
                char hc = body[j];
                if (in_pure) {
                    if (hc == '\'') {
                        in_pure = false;
                    }
                    continue;
                }
                if (hc == '\'') {
                    in_pure = true;
                } else if (hc == '"') {
                    if (err_offset != nullptr) *err_offset = tok->offset + 1 + j;
                    if (err_line != nullptr) *err_line = tok->line;
                    if (err_col != nullptr) *err_col = tok->col + (uint32_t)(1 + j);
                    return INTERP_DOUBLE_QUOTE;
                } else if (hc == '{') {
                    depth++;
                } else if (hc == '}') {
                    depth--;
                    if (depth == 0) {
                        break;
                    }
                }
            }
            if (depth != 0) {
                if (err_offset != nullptr) *err_offset = tok->offset + 1 + hole_open;
                if (err_line != nullptr) *err_line = tok->line;
                if (err_col != nullptr) *err_col = tok->col + (uint32_t)(1 + hole_open);
                return INTERP_UNTERMINATED;
            }
            size_t raw_len = j - hole_start;
            size_t trim_l = 0;
            while (trim_l < raw_len &&
                   (body[hole_start + trim_l] == ' ' || body[hole_start + trim_l] == '\t')) {
                trim_l++;
            }
            size_t trim_r = raw_len;
            while (trim_r > trim_l &&
                   (body[hole_start + trim_r - 1] == ' ' || body[hole_start + trim_r - 1] == '\t')) {
                trim_r--;
            }
            if (trim_r == trim_l) {
                if (err_offset != nullptr) *err_offset = tok->offset + 1 + hole_open;
                if (err_line != nullptr) *err_line = tok->line;
                if (err_col != nullptr) *err_col = tok->col + (uint32_t)(1 + hole_open);
                return INTERP_EMPTY;
            }
            str_interp_piece_t h = {
                .text = {.ptr = body + hole_start + trim_l, .len = trim_r - trim_l},
                .offset = tok->offset + 1 + hole_start + trim_l,
                .line = tok->line,
                .col = tok->col + (uint32_t)(1 + hole_start + trim_l),
                .is_hole = true,
            };
            if (!array_push(arena, out, h)) {
                return INTERP_OOM;
            }
            i = j;
            continue;
        }
        if (c == '\\' && i + 1 < body_len) {
            char next = body[++i];
            char decoded = next;
            switch (next) {
            case 'n': decoded = '\n'; break;
            case 't': decoded = '\t'; break;
            case 'r': decoded = '\r'; break;
            case '\\':
            case '"':
            case '{':
            case '}':
                decoded = next;
                break;
            case 'x':
            case 'X':
                if (i + 2 < body_len) {
                    int hi = digit_value(body[i + 1]);
                    int lo = digit_value(body[i + 2]);
                    if (hi >= 0 && lo >= 0) {
                        decoded = (char)((hi << 4) | lo);
                        i += 2;
                    }
                }
                break;
            default:
                break;
            }
            lit_buf[lit_start + lit_len++] = decoded;
        } else {
            lit_buf[lit_start + lit_len++] = c;
        }
    }

    if (lit_len > 0) {
        str_interp_piece_t p = {
            .text = {.ptr = lit_buf + lit_start, .len = lit_len},
            .is_hole = false,
        };
        if (!array_push(arena, out, p)) {
            return INTERP_OOM;
        }
    }
    return INTERP_OK;
}

bool types_report(arena_t *arena, diag_array_t *diags, const ast_t *ast, node_id_t id,
                  const char *fmt, ...) {
    if (diags == nullptr) {
        return true;
    }
    const ast_node_t *node = ast_get(ast, id);
    diag_t diag = {.line = 1, .col = 1};
    const token_t *tok = node != nullptr ? ast_token(ast, node->first_token) : nullptr;
    if (tok != nullptr) {
        diag.offset = tok->offset;
        diag.line = tok->line;
        diag.col = tok->col;
    }

    va_list args;
    va_start(args, fmt);
    va_list copy;
    va_copy(copy, args);
    int len = vsnprintf(nullptr, 0, fmt, copy);
    va_end(copy);
    char *message = len < 0 ? nullptr : arena_alloc(arena, (size_t)len + 1);
    if (message != nullptr) {
        vsnprintf(message, (size_t)len + 1, fmt, args);
    }
    va_end(args);
    if (message == nullptr) {
        return false;
    }
    diag.message = message;
    return array_push(arena, diags, diag);
}
