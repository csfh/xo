/*
 * types/check/expr_list.c - List literal, indexing, and expression
 * dispatch checking.
 */

#include "types/check/internal.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "modules/loader.h"

type_id_t ck_check_binary(checker_t *k, node_id_t id, const ast_node_t *node);
type_id_t ck_check_unary(checker_t *k, node_id_t id, const ast_node_t *node);
type_id_t ck_check_cast(checker_t *k, node_id_t id, const ast_node_t *node);
type_id_t ck_check_call(checker_t *k, node_id_t id, const ast_node_t *node, type_id_t hint);

/* Checks a tuple literal `(e0, e1, ...)`, adopting `hint` element types when available. */
static type_id_t check_tuple(checker_t *k, node_id_t id, type_id_t hint) {
    node_list_t elems = ast_kids(k->c->ast, id);
    const tuple_sig_t *ht = (hint != TYPE_NONE && type_is_tuple(&k->c->types, hint))
                                ? type_tuple_sig(&k->c->types, hint)
                                : nullptr;
    if (elems.len < 2) {
        REPORT(k, id, "tuple requires at least two elements");
        return TYPE_ERROR;
    }
    type_id_t *types = arena_alloc(k->c->arena, elems.len * sizeof(type_id_t));
    if (types == nullptr) {
        ck_set_oom(k);
        return TYPE_ERROR;
    }
    bool saw_err = false;
    bool saw_unk = false;
    for (uint32_t i = 0; i < elems.len; i++) {
        node_id_t eid = elems.items[i];
        type_id_t eh = (ht != nullptr && i < ht->nelems) ? ht->elems[i] : TYPE_NONE;
        type_id_t et = TYPE_ERROR;
        if (ck_int_literal(k, eid) != NODE_NONE && type_is_int(eh)) {
            et = ck_check_literal_as(k, eid, eh);
        } else {
            et = ck_check_expr_hint(k, eid, eh);
        }
        if (et == TYPE_UNIT) {
            REPORT(k, eid, "cannot store a value of type unit in a tuple");
            saw_err = true;
            continue;
        }
        if (et == TYPE_ERROR) {
            saw_err = true;
            continue;
        }
        if (et == TYPE_UNKNOWN) {
            saw_unk = true;
            ck_saw_unknown(k);
            continue;
        }
        types[i] = et;
    }
    if (saw_err) {
        return TYPE_ERROR;
    }
    if (saw_unk) {
        return TYPE_UNKNOWN;
    }
    type_id_t tty = type_tuple(&k->c->types, types, elems.len);
    if (tty == TYPE_NONE) {
        ck_set_oom(k);
        return TYPE_ERROR;
    }
    return tty;
}

/* Checks a tuple projection `t.0`, `t.1`, ... */
static type_id_t check_tuple_index(checker_t *k, node_id_t id, const ast_node_t *node) {
    type_id_t base = ck_check_expr(k, node->a);
    if (type_is_sentinel(base)) {
        if (base == TYPE_UNKNOWN) {
            ck_saw_unknown(k);
        }
        return base;
    }
    if (!type_is_tuple(&k->c->types, base)) {
        char a[64];
        REPORT(k, id, "cannot index tuple element on value of type %s",
               ck_tname(k, base, a));
        return TYPE_ERROR;
    }
    const tuple_sig_t *ts = type_tuple_sig(&k->c->types, base);
    uint32_t idx = node->aux_token;
    if (ts == nullptr || idx >= ts->nelems) {
        char a[64];
        REPORT(k, id, "tuple index %" PRIu32 " out of range for %s", idx,
               ck_tname(k, base, a));
        return TYPE_ERROR;
    }
    return ts->elems[idx];
}

/* Checks a list literal `[e1, e2, ...]`, adopting `hint` for empty `[]` or element literals. */
static type_id_t check_list(checker_t *k, node_id_t id, type_id_t hint) {
    node_list_t elems = ast_kids(k->c->ast, id);
    if (elems.len == 0) {
        if (hint != TYPE_NONE && type_is_list(&k->c->types, hint)) {
            return hint;
        }
        REPORT(k, id, "cannot infer element type of empty list");
        return TYPE_ERROR;
    }
    type_id_t elem_hint = (hint != TYPE_NONE && type_is_list(&k->c->types, hint))
                              ? type_list_elem(&k->c->types, hint)
                              : TYPE_NONE;
    type_id_t elem_ty = elem_hint != TYPE_NONE ? elem_hint : TYPE_UNKNOWN;
    bool saw_err = false;
    bool saw_unk = false;
    char a[32];
    char b[32];
    for (uint32_t i = 0; i < elems.len; i++) {
        node_id_t eid = elems.items[i];
        type_id_t et = TYPE_ERROR;
        if (ck_int_literal(k, eid) != NODE_NONE && type_is_int(elem_ty)) {
            et = ck_check_literal_as(k, eid, elem_ty);
        } else {
            et = ck_check_expr_hint(k, eid, elem_ty == TYPE_UNKNOWN ? TYPE_NONE : elem_ty);
        }
        if (et == TYPE_UNIT) {
            REPORT(k, eid, "cannot store a value of type unit in a list");
            saw_err = true;
            continue;
        }
        if (et == TYPE_ERROR) {
            saw_err = true;
            continue;
        }
        if (et == TYPE_UNKNOWN) {
            saw_unk = true;
            ck_saw_unknown(k);
            continue;
        }
        if (ck_is_callable_type(&k->c->types, et)) {
            if (elem_ty == TYPE_UNKNOWN) {
                elem_ty = et;
            } else if (ck_is_callable_type(&k->c->types, elem_ty)) {
                type_id_t unified = ck_unify_callable(k, eid, elem_ty, et);
                if (unified == TYPE_ERROR) {
                    saw_err = true;
                } else {
                    elem_ty = unified;
                }
            } else {
                REPORT(k, eid, "list element has type %s, expected %s",
                       ck_tname(k, et, a), ck_tname(k, elem_ty, b));
                saw_err = true;
            }
            continue;
        }
        if (elem_ty == TYPE_UNKNOWN) {
            elem_ty = et;
        } else if (elem_ty != et) {
            if (ck_is_map_like(&k->c->types, elem_ty) && ck_is_map_like(&k->c->types, et)) {
                type_id_t um = ck_unify_map_types(k, eid, elem_ty, et);
                if (um == TYPE_ERROR) {
                    saw_err = true;
                } else {
                    elem_ty = um;
                }
                continue;
            }
            type_id_t unified = ck_unify_shape_types(k, elem_ty, et);
            if (unified != TYPE_NONE && unified != TYPE_ERROR) {
                elem_ty = unified;
            } else if (unified == TYPE_ERROR) {
                saw_err = true;
            } else {
                REPORT(k, eid, "list element has type %s, expected %s",
                       ck_tname(k, et, a), ck_tname(k, elem_ty, b));
                saw_err = true;
            }
        }
    }
    if (saw_err && elem_ty == TYPE_UNKNOWN) {
        return TYPE_ERROR;
    }
    if (elem_ty == TYPE_UNKNOWN) {
        return saw_unk ? TYPE_UNKNOWN : TYPE_ERROR;
    }
    /* A single function in a list still erases to a closure. */
    if (type_fn_node(&k->c->types, elem_ty) != NODE_NONE) {
        type_id_t wrapped = ck_wrap_escaping_closure(k, elems.items[0], elem_ty, elem_hint);
        if (wrapped == TYPE_ERROR) {
            return TYPE_ERROR;
        }
        if (wrapped == TYPE_UNKNOWN) {
            ck_saw_unknown(k);
            return TYPE_UNKNOWN;
        }
        elem_ty = wrapped;
    }
    elem_ty = ck_unwrap_pending(k, elem_ty);
    if (type_is_closure(&k->c->types, elem_ty)) {
        for (uint32_t i = 0; i < elems.len; i++) {
            node_id_t eid = elems.items[i];
            type_id_t et = check_type_of(k->c, k->inst->id, eid);
            if (type_fn_node(&k->c->types, et) != NODE_NONE ||
                type_is_fn_pending(&k->c->types, et)) {
                (void)ck_coerce_expr_to_closure(k, eid, et, elem_ty);
            }
        }
    }
    type_id_t list_ty = type_list(&k->c->types, elem_ty);
    if (list_ty == TYPE_NONE) {
        ck_set_oom(k);
        return TYPE_ERROR;
    }
    return list_ty;
}

/* Checks an index read `xs[i]`. */
static type_id_t check_index(checker_t *k, node_id_t id, const ast_node_t *node) {
    type_id_t base = ck_check_expr(k, node->a);
    type_id_t idx = node->b == NODE_NONE ? TYPE_ERROR : ck_check_expr(k, node->b);
    if (node->b != NODE_NONE && !type_is_sentinel(idx) && !type_is_int(idx)) {
        char a[32];
        REPORT(k, node->b, "list index must be an integer, found %s", ck_tname(k, idx, a));
    }
    if (type_is_sentinel(base)) {
        if (base == TYPE_UNKNOWN) {
            ck_saw_unknown(k);
        }
        return base;
    }
    if (base == TYPE_STR || base == TYPE_BYTES) {
        return TYPE_UI8;
    }
    if (!type_is_list(&k->c->types, base)) {
        char a[32];
        REPORT(k, id, "cannot index a value of type %s", ck_tname(k, base, a));
        return TYPE_ERROR;
    }
    return type_list_elem(&k->c->types, base);
}


static type_id_t expr_type(checker_t *k, node_id_t id, const ast_node_t *node, type_id_t hint) {
    switch (node->kind) {
    case AST_NUMBER:
    case AST_TAGGED: {
        type_id_t type = TYPE_ERROR;
        if (type_check_literal(k->c->ast, id, false, &type) == LITERAL_OK) {
            return type;
        }
        if (type_literal_range_deferred(k->c->ast, id, false)) {
            /* Nothing gave it a wider type, so it is i64 here, and too big. */
            str_t text = ast_node_text(k->c->ast, id);
            REPORT(k, id, "literal '%.*s' is out of range for i64", STR_ARG(text));
        }
        return TYPE_ERROR;
    }
    case AST_TRUE:
    case AST_FALSE:
        return TYPE_BOOL;
    case AST_STRING:
    case AST_BYTES:
    case AST_LOCATOR:
        return ck_check_interp_string(k, id);
    case AST_DURATION:
        return type_parse_duration(k->c->ast, id, false, nullptr) ? TYPE_DURATION : TYPE_ERROR;
    case AST_LIST:
        return check_list(k, id, hint);
    case AST_TUPLE:
        return check_tuple(k, id, hint);
    case AST_TUPLE_INDEX:
        return check_tuple_index(k, id, node);
    case AST_INDEX:
        return check_index(k, id, node);
    case AST_IDENT:
        return ck_symbol_type(k, k->c->names.symbol_of[id]);
    case AST_GROUP:
        return ck_check_expr_hint(k, node->a, hint);
    case AST_UNARY:
        return ck_check_unary(k, id, node);
    case AST_BINARY:
        return ck_check_binary(k, id, node);
    case AST_CAST:
        return ck_check_cast(k, id, node);
    case AST_CALL:
        return ck_check_call(k, id, node, hint);
    case AST_FIELD:
    case AST_RECEIVER:
        return ck_check_field_or_receiver(k, id, node);
    case AST_NAMED_STRUCT:
        return ck_check_named_struct(k, id, node);
    case AST_OBJECT:
        return ck_check_object(k, id, node, hint);
    case AST_FUNCTION: {
        type_id_t type = type_fn(&k->c->types, id);
        if (type == TYPE_NONE) {
            ck_set_oom(k);
            return TYPE_ERROR;
        }
        return type;
    }
    default:
        /* AST_ERROR, and kinds the resolve pass reported as unsupported. */
        return TYPE_ERROR;
    }
}

/* Checks expression `id` with optional type `hint`, records its type, and returns it. */
type_id_t ck_check_expr_hint(checker_t *k, node_id_t id, type_id_t hint) {
    const ast_node_t *node = ast_get(k->c->ast, id);
    if (node == nullptr) {
        return TYPE_ERROR;
    }
    type_id_t type = TYPE_ERROR;
    bool skip = k->c->oom ||
                (k->c->names.flags[id] & (RESOLVE_F_TOO_DEEP | RESOLVE_F_REJECTED)) != 0 ||
                resolve_unsupported(k->c->ast, id) != nullptr;
    if (!skip && ck_enter(k, id)) {
        type = expr_type(k, id, node, hint);
        ck_leave(k);
    }
    ck_set_type(k, id, type);
    return type;
}

/* Checks expression `id`, records its type, and returns it. */
type_id_t ck_check_expr(checker_t *k, node_id_t id) {
    return ck_check_expr_hint(k, id, TYPE_NONE);
}

