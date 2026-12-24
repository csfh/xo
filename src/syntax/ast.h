/*
 * syntax/ast.h - Syntax tree for the token grammar in NORTHSTAR.md
 * section 1.
 *
 * Overview
 * --------
 * Nodes live in one arena-backed array, `ast_t.nodes`, 32 bytes each. A
 * node's id is its index in that array. `NODE_NONE` means "no node" and is
 * never a valid index. Children point at other nodes by id, not by
 * pointer, and the checker can key side tables by id. Every node gets an
 * id, including error nodes.
 *
 * `tokens` and `src` are borrowed. They must outlive the tree (the driver
 * keeps them in the same arena). A node's source text is the slice from its
 * first token through its last token; see ast_node_text(). Its line and
 * column are those of `tokens[first_token]`.
 *
 * Payload
 * -------
 * `a`, `b`, and `c` are child ids or `NODE_NONE`. `kids` is an ordered list
 * of child ids, read with ast_kids(). Which slots a kind uses:
 *
 *   file, block             kids = statements
 *   assign                  a = target, b = value
 *   tilde/dollar/hash bind  kids = bind items
 *   bind_item               a = name ident, b = initializer or NODE_NONE
 *   percent/at shape        a = name ident, b = block; percent only:
 *                           c = contracts (invariants) or NODE_NONE
 *   if                      a = condition, b = block
 *   else                    a = condition or NODE_NONE, b = block
 *   return                  a = expression or NODE_NONE
 *   err_return              a = expression
 *   break, continue         (none)
 *   loop                    a = for-in name or NODE_NONE,
 *                           b = condition/iterable or NODE_NONE,
 *                           c = block
 *                           infinite: a and b are NODE_NONE
 *                           while:    a is NODE_NONE and b is set
 *                           for-in:   a and b are set
 *                           kids = contract (invariant) nodes, if any
 *   match                   a = scrutinee, kids = arms
 *   arm_dollar/bang/percent a = type name ident, b = block
 *   arm_colon/pipe/false    a = block
 *   arm_cond                kids = conditions, a = block
 *   spawn, join, effect     a = result ident or NODE_NONE, b = body
 *   closure                 kids = capture idents, a = block,
 *                           AST_F_HAS_CAPTURES when `[]` was present
 *   import                  kids = segments (path, dot, dot_dot)
 *   dot, dot_dot            leaf; "." and ".." import segments
 *   export                  kids = name idents
 *   expr_stmt               a = expression
 *   binary                  a = left, b = right, op and aux_token = operator
 *   unary                   a = operand, op and aux_token = operator
 *   call                    a = callee, kids = arguments
 *   index                   a = base, b = index or NODE_NONE,
 *                           AST_F_APPEND when the write index is empty
 *   field                   a = base, b = name ident
 *   tuple_index             a = base, aux_token = the index itself
 *   number, duration, string, bytes, locator, true, false
 *                           leaf; text is tokens[first_token]
 *   ident                   leaf
 *   path                    kids = component idents
 *   receiver                a = field ident or NODE_NONE when the receiver
 *                           is a bare "."
 *   object                  kids = obj_field nodes
 *   obj_field               a = name ident, b = value
 *   list                    kids = elements
 *   group                   a = inner expression
 *   function                kids = parameter idents, a = block,
 *                           b = contracts or NODE_NONE
 *   contracts               kids = contract nodes, in source order
 *   contract                a = expression, op = the clause leader ("?",
 *                           "^", or "!"), aux_token = the leader token
 *   named_struct            a = path, b = object
 *   cast                    a = tag ident, b = operand,
 *                           AST_F_KNOWN_WIDTH when the tag is one the
 *                           grammar lists
 *   tagged                  a = tag ident, AST_F_NEGATIVE when a minus was
 *                           part of the literal, AST_F_KNOWN_WIDTH as on
 *                           cast; the number is the last token
 *   error                   no children; the span is the tokens that were
 *                           skipped, or the single unexpected token
 *
 * `op` is meaningful for binary, unary, and contract only. `aux_token` is
 * the operator token for those kinds, as listed for tuple_index and
 * contract, and UINT32_MAX otherwise. `flags` is a
 * mask of AST_F_* bits.
 *
 * When diagnostics were emitted, any required child slot or `kids` element
 * may hold an `error` node (AST_ERROR) instead of the kind listed above.
 */

#ifndef XO_SYNTAX_AST_H
#define XO_SYNTAX_AST_H

#include <stdint.h>
#include <stdio.h>

#include "base/array.h"
#include "base/str.h"
#include "syntax/lexer.h"

/* Index of a node in `ast_t.nodes`, or NODE_NONE. */
typedef uint32_t node_id_t;

/* No node. Never a valid index. */
constexpr node_id_t NODE_NONE = UINT32_MAX;

/*
 * Kind of one syntax node, listed once as X(KIND, "name"): the enum
 * constant is AST_KIND and ast_kind_name() returns "name". Values are
 * contiguous from zero.
 */
#define XO_AST_KINDS(X) \
    X(ERROR, "error") X(FILE, "file") X(BLOCK, "block") X(ASSIGN, "assign") \
    X(TILDE_BIND, "tilde_bind") X(DOLLAR_BIND, "dollar_bind") X(HASH_BIND, "hash_bind") \
    X(BIND_ITEM, "bind_item") X(PERCENT_SHAPE, "percent_shape") X(AT_SHAPE, "at_shape") \
    X(IF, "if") X(ELSE, "else") X(RETURN, "return") X(ERR_RETURN, "err_return") X(BREAK, "break") \
    X(CONTINUE, "continue") X(LOOP, "loop") X(MATCH, "match") X(ARM_DOLLAR, "arm_dollar") \
    X(ARM_BANG, "arm_bang") X(ARM_PERCENT, "arm_percent") X(ARM_COLON, "arm_colon") \
    X(ARM_PIPE, "arm_pipe") X(ARM_FALSE, "arm_false") X(ARM_COND, "arm_cond") \
    X(SPAWN, "spawn") X(JOIN, "join") X(EFFECT, "effect") X(CLOSURE, "closure") \
    X(IMPORT, "import") X(EXPORT, "export") X(EXPR_STMT, "expr_stmt") X(BINARY, "binary") \
    X(UNARY, "unary") X(CALL, "call") X(INDEX, "index") X(FIELD, "field") \
    X(NUMBER, "number") X(DURATION, "duration") X(STRING, "string") X(BYTES, "bytes") \
    X(LOCATOR, "locator") X(TRUE, "true") X(FALSE, "false") X(IDENT, "ident") \
    X(PATH, "path") X(RECEIVER, "receiver") X(OBJECT, "object") X(OBJ_FIELD, "obj_field") \
    X(LIST, "list") X(TUPLE, "tuple") X(TUPLE_INDEX, "tuple_index") X(TUPLE_PAT, "tuple_pat") \
    X(GROUP, "group") X(FUNCTION, "function") \
    X(NAMED_STRUCT, "named_struct") X(CAST, "cast") X(TAGGED, "tagged") X(DOT, "dot") \
    X(DOT_DOT, "dot_dot") X(CONTRACTS, "contracts") X(CONTRACT, "contract")

typedef enum : uint8_t {
#define XO_AST_ENUM(kind, name) AST_##kind,
    XO_AST_KINDS(XO_AST_ENUM)
#undef XO_AST_ENUM
    AST_KIND_COUNT,
} ast_kind_t;

/* Bits in `ast_node_t.flags`. Kinds that ignore a bit leave it clear. */
enum : uint8_t {
    AST_F_APPEND = 1u << 0,       /* index: empty write index `[]` */
    AST_F_NEGATIVE = 1u << 1,     /* tagged: the literal included a minus */
    AST_F_KNOWN_WIDTH = 1u << 2,  /* cast, tagged: tag is in the grammar's list */
    AST_F_HAS_CAPTURES = 1u << 3, /* closure: a `[]` capture list was written */
};

/* Ordered list of child ids, aliasing the tree. A zeroed value is an empty list. */
typedef struct node_list_t {
    const node_id_t *items;
    uint32_t len;
} node_list_t;

/*
 * One syntax node, 32 bytes.
 *
 * Its id is its index in `ast_t.nodes`. `first_token` and `last_token` are
 * inclusive indexes into `ast_t.tokens` and are the span the node was
 * parsed from; the node's position is that of `tokens[first_token]`. See
 * the file comment for what `a`, `b`, `c`, and `kids` mean for each kind.
 */
typedef struct ast_node_t {
    /* Discriminator. Never an unnamed integer outside ast_kind_t. */
    ast_kind_t kind;

    /* Operator or leader token kind for binary, unary, and contract; else TOK_EOF. */
    token_kind_t op;

    /* Mask of AST_F_* bits. Zero when the kind has no flags. */
    uint8_t flags;

    /* Inclusive first token of this node's span. */
    uint32_t first_token;

    /* Inclusive last token of this node's span. */
    uint32_t last_token;

    /*
     * Operator token index for binary and unary. UINT32_MAX when the kind
     * has no operator token.
     */
    uint32_t aux_token;

    /* First child, or NODE_NONE. Meaning depends on `kind`. */
    node_id_t a;

    /* Second child, or NODE_NONE. Meaning depends on `kind`. */
    node_id_t b;

    /* Third child, or NODE_NONE. Meaning depends on `kind`. */
    node_id_t c;

    /*
     * Additional children, in source order: an offset into `ast_t.kids`,
     * where the count and then the ids are stored. 0 is the empty list.
     * Read it with ast_kids().
     */
    uint32_t kids;
} ast_node_t;

static_assert(sizeof(ast_node_t) == 32, "ast_node_t must stay 32 bytes");

/* Arena-backed list of nodes. A zeroed value is an empty list. */
typedef array_t(ast_node_t) ast_node_array_t;

/*
 * A syntax tree.
 *
 * `nodes` and `kids` live in `arena`, each allocated once at its exact
 * size. `tokens` and `src` are not owned. `oom` is set when an allocation
 * fails; parse_tokens() then returns `nodes` and `kids` empty, as
 * parser.h says, rather than the partial tree built before the failure.
 * `ntokens` includes the trailing TOK_EOF.
 */
typedef struct ast_t {
    /* Arena that owns `nodes` and `kids`. Not owned. */
    arena_t *arena;

    /* Nodes in allocation order; a node's id is its index. */
    ast_node_array_t nodes;

    /* Every child list, each a count and then that many ids. kids[0] is 0. */
    const node_id_t *kids;

    /* Length of `kids`. */
    uint32_t nkids;

    /* Token array the spans index into. Not owned. NULL only before a parse. */
    const token_t *tokens;

    /* Length of `tokens`, including TOK_EOF. */
    uint32_t ntokens;

    /* Source the tokens were lexed from. Not owned. */
    str_t src;

    /* True when an allocation failed while building the tree. */
    bool oom;
} ast_t;

/*
 * Stable snake_case name for `kind`, used by the dump and by tests.
 *
 * Returns a non-NULL name such as "tilde_bind" or "arm_false". An
 * out-of-range value returns "unknown", which is not a kind the parser
 * builds.
 */
const char *ast_kind_name(ast_kind_t kind);

/*
 * Returns the node with `id`, or NULL when `ast` is NULL, `id` is
 * NODE_NONE, or `id` is past the end of the store.
 *
 * The pointer is valid as long as the tree.
 */
const ast_node_t *ast_get(const ast_t *ast, node_id_t id);

/*
 * The `kids` list of node `id`, aliasing `ast->kids`. Empty when `id` is
 * out of range or the node's offset does not name a whole list.
 */
node_list_t ast_kids(const ast_t *ast, node_id_t id);

/*
 * The token at `index` in `ast->tokens`, or NULL when `ast`, `ast->tokens`,
 * or `index` is out of range.
 */
const token_t *ast_token(const ast_t *ast, uint32_t index);

/*
 * Source slice of token `index` in `ast`, or an empty slice when out of
 * range. Aliases `ast->src` and is not NUL-terminated.
 */
str_t ast_token_text(const ast_t *ast, uint32_t index);

/*
 * Source slice covering tokens `[first_token, last_token]` of `id`.
 *
 * The slice includes the bytes between those tokens (trivia, and any
 * tokens in the middle). Returns an empty slice when `id` is out of range,
 * the token bounds are not ordered, or the span lies outside `ast->src`.
 * The slice aliases `ast->src` and is not NUL-terminated.
 */
str_t ast_node_text(const ast_t *ast, node_id_t id);

/*
 * Prints the tree as an S-expression. See the comment at the top of ast.c.
 *
 * Returns true when the whole tree was written, including when there is
 * nothing to print (an empty tree, or a NULL `ast` or `out`). Returns false
 * when the print stack could not be allocated from `ast->arena`; the dump
 * on `out` is then incomplete and must not be treated as the tree.
 */
[[nodiscard]] bool ast_print(const ast_t *ast, FILE *out);

#endif
