/*
 * syntax/ast.c - Node store helpers and the S-expression dump.
 *
 * Dump format
 * -----------
 * ast_print() writes an indented S-expression. Two spaces per level. A node
 * with no children is one line; a node with children puts each child on its
 * own line and the closing ")" at the parent's indent:
 *
 *   (kind #id line:col annotations
 *     child
 *     child
 *   )
 *
 * `kind` is the snake_case name from ast_kind_name(). `#id` is the node's
 * index in the store. `line:col` is the 1-based position of its first token.
 * Annotations, when present, sit on the first line:
 *
 *   binary, unary     the operator token, quoted
 *   ident, number, duration, string, bytes, locator, true, false, dot,
 *                     dot_dot
 *                     that token's text, quoted
 *   error             the source slice of the node's span, quoted
 *   tagged            "-" when the literal is negative, then the number
 *                     token, quoted; the width name is an ident child
 *   index             `:append` when the write index is empty (`[]`)
 *   loop              `:infinite`, `:while`, or `:for`
 *   spawn, join, effect
 *                     `:result` when a result name is the first child
 *   closure           `:captures` when a capture list was written, including
 *                     an empty `[]`
 *
 * Children are printed in source order: a, then b, then c, then `kids`,
 * except function (parameter kids, contracts, then the block), closure
 * (capture kids, then the block), arm_cond (condition kids, then the
 * block), and loop (a, b, invariant kids, then the block). A contract line
 * is annotated with its quoted leader. A missing optional child
 * is omitted. Quoted text uses the same escapes as print_quoted() in main.c
 * (`\\`, `\"`, `\n`, `\r`, `\t`, and `\xHH` for other non-printable bytes).
 * The dump ends with a newline.
 */

#include "syntax/ast.h"

#include <inttypes.h>
#include <string.h>

const char *ast_kind_name(ast_kind_t kind) {
    switch (kind) {
#define XO_AST_NAME(kind, name) \
    case AST_##kind:            \
        return name;
        XO_AST_KINDS(XO_AST_NAME)
#undef XO_AST_NAME
    case AST_KIND_COUNT:
        break;
    }
    return "unknown";
}

const ast_node_t *ast_get(const ast_t *ast, node_id_t id) {
    if (ast == nullptr || id == NODE_NONE || (size_t)id >= ast->nodes.len) {
        return nullptr;
    }
    return &ast->nodes.items[id];
}

node_list_t ast_kids(const ast_t *ast, node_id_t id) {
    const ast_node_t *node = ast_get(ast, id);
    if (node == nullptr || ast->kids == nullptr || node->kids >= ast->nkids ||
        ast->kids[node->kids] == 0 ||
        ast->kids[node->kids] > ast->nkids - node->kids - 1) {
        return (node_list_t){0};
    }
    return (node_list_t){.items = &ast->kids[node->kids + 1], .len = ast->kids[node->kids]};
}

const token_t *ast_token(const ast_t *ast, uint32_t index) {
    if (ast == nullptr || ast->tokens == nullptr || index >= ast->ntokens) {
        return nullptr;
    }
    return &ast->tokens[index];
}

str_t ast_token_text(const ast_t *ast, uint32_t index) {
    const token_t *tok = ast_token(ast, index);
    if (tok == nullptr) {
        return (str_t){0};
    }
    return token_text(ast->src, tok);
}

str_t ast_node_text(const ast_t *ast, node_id_t id) {
    const ast_node_t *node = ast_get(ast, id);
    if (node == nullptr || ast->tokens == nullptr || ast->ntokens == 0) {
        return (str_t){0};
    }
    if (node->first_token >= ast->ntokens || node->last_token >= ast->ntokens ||
        node->last_token < node->first_token) {
        return (str_t){0};
    }
    const token_t *first = &ast->tokens[node->first_token];
    const token_t *last = &ast->tokens[node->last_token];
    if (first->offset > ast->src.len || first->len > ast->src.len - first->offset ||
        last->offset < first->offset || last->offset > ast->src.len ||
        last->len > ast->src.len - last->offset) {
        return (str_t){0};
    }
    size_t len = (size_t)last->offset + last->len - first->offset;
    if (ast->src.ptr == nullptr) {
        return len == 0 ? (str_t){.ptr = "", .len = 0} : (str_t){0};
    }
    return (str_t){.ptr = ast->src.ptr + first->offset, .len = len};
}

/* Same escapes as print_quoted() in main.c. `text` may be NULL when `len` is 0. */
static void print_quoted(FILE *out, const char *text, size_t len) {
    fputc('"', out);
    if (text == nullptr) {
        fputc('"', out);
        return;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)text[i];
        if (c == '\\' || c == '"') {
            fputc('\\', out);
            fputc((int)c, out);
        } else if (c == '\n') {
            fputs("\\n", out);
        } else if (c == '\r') {
            fputs("\\r", out);
        } else if (c == '\t') {
            fputs("\\t", out);
        } else if (c < 0x20 || c > 0x7e) {
            fprintf(out, "\\x%02x", c);
        } else {
            fputc((int)c, out);
        }
    }
    fputc('"', out);
}

static void print_indent(FILE *out, int indent) {
    for (int i = 0; i < indent; i++) {
        fputs("  ", out);
    }
}

/* Quotes tokens[index], or `""` when the index is out of range. */
static void print_token(FILE *out, const ast_t *ast, uint32_t index) {
    const token_t *tok = ast_token(ast, index);
    if (tok == nullptr) {
        fputs("\"\"", out);
        return;
    }
    str_t text = token_text(ast->src, tok);
    print_quoted(out, text.ptr, text.len);
}

/*
 * One frame of the iterative dump.
 *
 * `phase` 0 prints the opening line. `phase` 1 walks children. `phase` 2
 * prints the closing parenthesis. `step` and `kid` remember how far the
 * child walk has got, so a long `.field` or `()` chain does not recurse.
 */
typedef struct print_frame_t {
    /* Node this frame is printing. */
    node_id_t id;

    /* Indent of this node, in steps of two spaces. */
    int indent;

    /* 0 open, 1 children, 2 close. */
    uint8_t phase;

    /* Which child slot is next. Meaning depends on the node kind. */
    uint8_t step;

    /* Next index in `kids` when the current step is the kid list. */
    uint32_t kid;
} print_frame_t;

/* Function, closure, and arm_cond print kids before slot `a`. */
static bool kids_before_slots(ast_kind_t kind) {
    return kind == AST_FUNCTION || kind == AST_CLOSURE || kind == AST_ARM_COND;
}

/* Annotations on the opening line. See the dump-format comment above. */
static void print_annotations(FILE *out, const ast_t *ast, node_id_t id, const ast_node_t *node) {
    switch (node->kind) {
    case AST_BINARY:
    case AST_UNARY:
    case AST_CONTRACT:
        fputc(' ', out);
        print_token(out, ast, node->aux_token);
        break;
    case AST_NUMBER:
    case AST_DURATION:
    case AST_STRING:
    case AST_BYTES:
    case AST_LOCATOR:
    case AST_TRUE:
    case AST_FALSE:
    case AST_IDENT:
    case AST_DOT:
    case AST_DOT_DOT:
        fputc(' ', out);
        print_token(out, ast, node->first_token);
        break;
    case AST_ERROR: {
        str_t text = ast_node_text(ast, id);
        fputc(' ', out);
        print_quoted(out, text.ptr, text.len);
        break;
    }
    case AST_TAGGED:
        if ((node->flags & AST_F_NEGATIVE) != 0) {
            fputs(" \"-\"", out);
        }
        fputc(' ', out);
        print_token(out, ast, node->last_token);
        break;
    case AST_INDEX:
        if ((node->flags & AST_F_APPEND) != 0) {
            fputs(" :append", out);
        }
        break;
    case AST_LOOP:
        if (node->a != NODE_NONE) {
            fputs(" :for", out);
        } else if (node->b != NODE_NONE) {
            fputs(" :while", out);
        } else {
            fputs(" :infinite", out);
        }
        break;
    case AST_SPAWN:
    case AST_JOIN:
    case AST_EFFECT:
        if (node->a != NODE_NONE) {
            fputs(" :result", out);
        }
        break;
    case AST_CLOSURE:
        if ((node->flags & AST_F_HAS_CAPTURES) != 0) {
            fputs(" :captures", out);
        }
        break;
    default:
        break;
    }
}

/*
 * Next child of `node` in dump order, or NODE_NONE when this step has none.
 * Sets `*more` when the walk is finished.
 */
static node_id_t next_print_child(const ast_node_t *node, node_list_t kids, print_frame_t *frame,
                                   bool *more) {
    bool kids_first = kids_before_slots(node->kind);
    if (node->kind == AST_LOOP) {
        /* Source order: name, header, invariants, block. */
        if (frame->step == 0) {
            frame->step = 1;
            return node->a;
        }
        if (frame->step == 1) {
            frame->step = 2;
            return node->b;
        }
        if (frame->step == 2) {
            if (frame->kid < kids.len) {
                return kids.items[frame->kid++];
            }
            frame->step = 3;
            return node->c;
        }
        *more = false;
        return NODE_NONE;
    }
    for (;;) {
        if (!kids_first) {
            if (frame->step == 0) {
                frame->step = 1;
                return node->a;
            }
            if (frame->step == 1) {
                frame->step = 2;
                return node->b;
            }
            if (frame->step == 2) {
                frame->step = 3;
                return node->c;
            }
            if (frame->step == 3) {
                if (frame->kid < kids.len) {
                    return kids.items[frame->kid++];
                }
                frame->step = 4;
            }
            *more = false;
            return NODE_NONE;
        }
        if (frame->step == 0) {
            if (frame->kid < kids.len) {
                return kids.items[frame->kid++];
            }
            frame->step = 1;
        }
        if (frame->step == 1) {
            frame->step = 2;
            if (node->kind == AST_FUNCTION && node->b != NODE_NONE) {
                return node->b;
            }
        }
        if (frame->step == 2) {
            frame->step = 3;
            return node->a;
        }
        *more = false;
        return NODE_NONE;
    }
}

/*
 * Grow the print stack. The old buffer stays in the arena until reset;
 * pointers into it are not kept. Returns NULL when the arena cannot grow.
 */
static print_frame_t *grow_print_stack(arena_t *arena, print_frame_t *stack, size_t used,
                                       size_t *cap) {
    size_t ncap = *cap == 0 ? 64 : *cap * 2;
    if (ncap < *cap || ncap > SIZE_MAX / sizeof(print_frame_t)) {
        return nullptr;
    }
    print_frame_t *grown = arena_alloc(arena, ncap * sizeof(print_frame_t));
    if (grown == nullptr) {
        return nullptr;
    }
    if (used > 0 && stack != nullptr) {
        memcpy(grown, stack, used * sizeof(print_frame_t));
    }
    *cap = ncap;
    return grown;
}

/*
 * Prints the tree with an explicit stack allocated from `ast->arena`.
 *
 * A chain of fields or calls is as deep as it is long. Recursing that walk
 * overflows the C stack; the frame array does not. The bytes are the same
 * as the format comment at the top of this file.
 *
 * Returns false, with the dump cut short, when the frame array cannot be
 * allocated or grown. A tree with nodes but no arena to allocate from is
 * the same failure. See ast.h.
 */
bool ast_print(const ast_t *ast, FILE *out) {
    if (ast == nullptr || out == nullptr || ast->nodes.len == 0) {
        return true;
    }
    if (ast->arena == nullptr) {
        return false;
    }

    size_t cap = 0;
    size_t used = 0;
    print_frame_t *stack = grow_print_stack(ast->arena, nullptr, 0, &cap);
    if (stack == nullptr) {
        return false;
    }
    stack[used++] = (print_frame_t){.id = 0};

    while (used > 0) {
        print_frame_t *frame = &stack[used - 1];
        const ast_node_t *node = ast_get(ast, frame->id);
        if (node == nullptr) {
            used--;
            continue;
        }

        node_list_t kids = ast_kids(ast, frame->id);
        if (frame->phase == 0) {
            const token_t *first = ast_token(ast, node->first_token);
            uint32_t line = first != nullptr ? first->line : 0;
            uint32_t col = first != nullptr ? (uint32_t)first->col : 0;
            print_indent(out, frame->indent);
            fprintf(out, "(%s #%" PRIu32 " %" PRIu32 ":%" PRIu32, ast_kind_name(node->kind),
                    frame->id, line, col);
            print_annotations(out, ast, frame->id, node);
            bool has_child = node->a != NODE_NONE || node->b != NODE_NONE || node->c != NODE_NONE ||
                             kids.len > 0;
            if (!has_child) {
                fputs(")\n", out);
                used--;
                continue;
            }
            fputc('\n', out);
            frame->phase = 1;
            continue;
        }

        if (frame->phase == 1) {
            bool more = true;
            node_id_t child = next_print_child(node, kids, frame, &more);
            if (!more) {
                frame->phase = 2;
                continue;
            }
            if (child == NODE_NONE) {
                continue;
            }
            /* Copy before a possible growth; growth moves `stack`. */
            int child_indent = frame->indent + 1;
            if (used == cap) {
                stack = grow_print_stack(ast->arena, stack, used, &cap);
                if (stack == nullptr) {
                    return false;
                }
            }
            stack[used++] = (print_frame_t){
                .id = child,
                .indent = child_indent,
            };
            continue;
        }

        print_indent(out, frame->indent);
        fputs(")\n", out);
        used--;
    }
    return true;
}
