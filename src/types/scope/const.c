/*
 * types/scope/const.c - SCREAMING_SNAKE and compile-time constant
 * expression checks.
 */

#include "types/scope/internal.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "base/map.h"
#include "modules/loader.h"
#include "syntax/parser.h"
#include "types/types.h"

/* True when `name` is SCREAMING_SNAKE_CASE: A-Z first, then A-Z, 0-9, or `_`. */
bool sc_screaming_snake(str_t name) {
    if (name.len == 0 || name.ptr[0] < 'A' || name.ptr[0] > 'Z') {
        return false;
    }
    for (size_t i = 1; i < name.len; i++) {
        char c = name.ptr[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) {
            return false;
        }
    }
    return true;
}

/*
 * The first node of expression `id` that is not known at compile time, or
 * NODE_NONE. A `#` value may use literals, `|` and `_`, other `#`
 * constants, function literals, and operators, casts, and parentheses over
 * them. Nodes already diagnosed (unsupported, too deep, unresolved names,
 * error nodes) count as constant so they are not reported twice. A `#`
 * constant that was itself rejected is returned too: one built on it is
 * rejected as well (and reads like it), but sc_check_constant() reports only
 * the first.
 */
/* True when constant expression `id` is a `str`, `bytes`, or `locator` value. */
static bool is_const_str_like(const resolver_t *r, node_id_t id, uint32_t depth) {
    if (depth > 32) {
        return false;
    }
    const ast_node_t *node = ast_get(r->ast, id);
    if (node == nullptr) {
        return false;
    }
    switch (node->kind) {
    case AST_STRING:
    case AST_BYTES:
    case AST_LOCATOR:
        return true;
    case AST_GROUP:
        return is_const_str_like(r, node->a, depth + 1);
    case AST_BINARY:
        return node->op == TOK_PLUS &&
               (is_const_str_like(r, node->a, depth + 1) ||
                is_const_str_like(r, node->b, depth + 1));
    case AST_IDENT: {
        symbol_id_t sym_id = r->out->symbol_of[id];
        if (sym_id == SYMBOL_NONE) {
            return false;
        }
        const symbol_t *sym = &r->out->symbols.items[sym_id];
        if (sym->kind != BIND_HASH) {
            return false;
        }
        const ast_node_t *decl = ast_get(r->ast, sym->decl);
        return decl != nullptr && decl->kind == AST_BIND_ITEM &&
               is_const_str_like(r, decl->b, depth + 1);
    }
    default:
        return false;
    }
}

node_id_t sc_non_constant(const resolver_t *r, node_id_t id) {
    const ast_node_t *node = ast_get(r->ast, id);
    if (node == nullptr || (r->out->flags[id] & RESOLVE_F_TOO_DEEP) != 0 ||
        resolve_unsupported(r->ast, id) != nullptr) {
        return NODE_NONE;
    }
    switch (node->kind) {
    case AST_NUMBER:
    case AST_TAGGED:
    case AST_DURATION:
    case AST_TRUE:
    case AST_FALSE:
    case AST_FUNCTION:
    case AST_ERROR:
        return NODE_NONE;
    case AST_STRING:
    case AST_BYTES:
    case AST_LOCATOR:
        return (r->out->interp_of != nullptr && r->out->interp_of[id] != nullptr) ? id : NODE_NONE;
    case AST_GROUP:
    case AST_UNARY:
        return sc_non_constant(r, node->a);
    case AST_CAST:
        return sc_non_constant(r, node->b);
    case AST_BINARY: {
        node_id_t left = sc_non_constant(r, node->a);
        if (left != NODE_NONE) {
            return left;
        }
        node_id_t right = sc_non_constant(r, node->b);
        if (right != NODE_NONE) {
            return right;
        }
        /* `#` constants for str, bytes, and locator are literals only (no runtime `+` concat). */
        if (node->op == TOK_PLUS &&
            (is_const_str_like(r, node->a, 0) || is_const_str_like(r, node->b, 0))) {
            return id;
        }
        return NODE_NONE;
    }
    case AST_FIELD: {
        node_id_t base = sc_non_constant(r, node->a);
        if (base != NODE_NONE) {
            return base;
        }
        /* Reject `.len` (or any field read) on non-shape str/bytes/locator constants. */
        if (is_const_str_like(r, node->a, 0)) {
            return id;
        }
        return NODE_NONE;
    }
    case AST_OBJECT: {
        node_list_t fields = ast_kids(r->ast, id);
        for (uint32_t i = 0; i < fields.len; i++) {
            const ast_node_t *f = ast_get(r->ast, fields.items[i]);
            if (f == nullptr || f->kind != AST_OBJ_FIELD) {
                continue;
            }
            node_id_t bad = sc_non_constant(r, f->b);
            if (bad != NODE_NONE) {
                return bad;
            }
        }
        return NODE_NONE;
    }
    case AST_NAMED_STRUCT: {
        const ast_node_t *obj = ast_get(r->ast, node->b);
        if (obj == nullptr || obj->kind != AST_OBJECT) {
            return NODE_NONE;
        }
        node_list_t fields = ast_kids(r->ast, node->b);
        for (uint32_t i = 0; i < fields.len; i++) {
            const ast_node_t *f = ast_get(r->ast, fields.items[i]);
            if (f == nullptr || f->kind != AST_OBJ_FIELD) {
                continue;
            }
            node_id_t bad = sc_non_constant(r, f->b);
            if (bad != NODE_NONE) {
                return bad;
            }
        }
        return NODE_NONE;
    }
    case AST_IDENT: {
        symbol_id_t symbol = r->out->symbol_of[id];
        if (symbol == SYMBOL_NONE) {
            return NODE_NONE;
        }
        const symbol_t *sym = &r->out->symbols.items[symbol];
        if (sym->kind != BIND_HASH) {
            return id;
        }
        /*
         * A value `#` is checked before anything can read it; a function
         * `#` may be read (from a body) before its binding, and is valid.
         */
        const ast_node_t *decl = ast_get(r->ast, sym->decl);
        const ast_node_t *value = decl != nullptr ? ast_get(r->ast, decl->b) : nullptr;
        bool valid = (r->out->flags[sym->decl] & RESOLVE_F_CONSTANT) != 0 ||
                     (value != nullptr && value->kind == AST_FUNCTION);
        return valid ? NODE_NONE : id;
    }
    default:
        return id;
    }
}

/*
 * Reports a `#` bind item `item` whose name or value breaks the constant
 * rules, and flags it RESOLVE_F_CONSTANT when its value is known at compile
 * time.
 */
void sc_check_constant(resolver_t *r, node_id_t item) {
    const ast_node_t *node = ast_get(r->ast, item);
    node_id_t name_node = node->a;
    node_id_t init = node->b;
    str_t name = sc_ident_name(r->ast, name_node);
    if (!sc_screaming_snake(name)) {
        REPORT(r, name_node, "'#' constant name '%.*s' must be SCREAMING_SNAKE_CASE",
               STR_ARG(name));
    }
    node_id_t bad = sc_non_constant(r, init);
    if (bad == NODE_NONE) {
        r->out->flags[item] |= RESOLVE_F_CONSTANT;
        return;
    }
    if (ast_get(r->ast, bad)->kind == AST_IDENT &&
        r->out->symbols.items[r->out->symbol_of[bad]].kind == BIND_HASH) {
        /* Built on a rejected `#`: that one was reported. */
        return;
    }
    if (ast_get(r->ast, bad)->kind == AST_IDENT) {
        str_t other = sc_ident_name(r->ast, bad);
        REPORT(r, bad,
               "'%.*s' is not a '#' constant: the value of '%.*s' must be known at compile "
               "time",
               STR_ARG(other), STR_ARG(name));
    } else {
        REPORT(r, bad,
               "the value of '#' constant '%.*s' must be known at compile time (literals, '#' "
               "constants, functions, operators, and casts)",
               STR_ARG(name));
    }
}

