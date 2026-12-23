/*
 * types/check/shapes.c - Shape field defaults, named struct literals,
 * field/receiver lookups, and shape method checks.
 */

#include "types/check/internal.h"

#include <inttypes.h>
#include <string.h>

type_id_t ck_check_field_value(checker_t *k, shape_id_t sid, const shape_member_t *mem,
                                   node_id_t val_id, bool is_assign) {
    const shape_info_t *shape = &k->c->names.shapes.items[sid];
    uint32_t fi = mem->field_index;
    type_id_t ft = k->c->shape_field_types[sid][fi];
    if (ft != TYPE_NONE && !type_is_sentinel(ft) && ck_type_has_pending(&k->c->types, ft)) {
        type_id_t uft = ck_unwrap_pending(k, ft);
        if (uft != ft) {
            k->c->shape_field_types[sid][fi] = uft;
            ft = uft;
            k->field_progress = true;
        }
    }
    char a[32];
    char b[32];

    if (ck_int_literal(k, val_id) != NODE_NONE) {
        if (type_is_int(ft)) {
            return ck_check_literal_as(k, val_id, ft);
        }
        if (ft == TYPE_UNKNOWN) {
            k->field_saw_literal[sid][fi] = true;
            ck_saw_unknown(k);
            return ck_literal_pending(k, val_id);
        }
        if (ft == TYPE_ERROR) {
            return ck_literal_pending(k, val_id);
        }
    }

    type_id_t vty = is_assign ? ck_check_effect_rhs(k, val_id, ft)
                              : ck_check_expr_hint(k, val_id, ft);
    if (vty == TYPE_UNIT) {
        REPORT(k, val_id, "cannot %s field '%.*s' with a value of type unit",
               is_assign ? "assign" : "initialize", STR_ARG(mem->name));
        return TYPE_ERROR;
    }
    if (vty == TYPE_UNKNOWN) {
        ck_saw_unknown(k);
        return TYPE_UNKNOWN;
    }
    if (vty == TYPE_ERROR) {
        return TYPE_ERROR;
    }
    if (ck_is_callable_type(&k->c->types, vty)) {
        if (type_fn_node(&k->c->types, vty) != NODE_NONE) {
            type_id_t wrapped = ck_wrap_escaping_closure(k, val_id, vty, ft);
            if (wrapped == TYPE_ERROR) {
                if (ft == TYPE_UNKNOWN) {
                    k->c->shape_field_types[sid][fi] = TYPE_ERROR;
                }
                return TYPE_ERROR;
            }
            if (wrapped == TYPE_UNKNOWN) {
                ck_saw_unknown(k);
                return TYPE_UNKNOWN;
            }
            vty = wrapped;
        }
        if (ft == TYPE_UNKNOWN) {
            k->c->shape_field_types[sid][fi] = vty;
            k->field_progress = true;
            return vty;
        }
        if (ft != TYPE_ERROR && ck_is_callable_type(&k->c->types, ft)) {
            type_id_t unified = ck_unify_callable(k, val_id, ft, vty);
            if (unified == TYPE_ERROR) {
                return TYPE_ERROR;
            }
            if (unified == TYPE_UNKNOWN) {
                ck_saw_unknown(k);
                return TYPE_UNKNOWN;
            }
            if (unified != ft) {
                k->c->shape_field_types[sid][fi] = unified;
                k->field_progress = true;
            }
            return unified;
        }
    }
    if (ft == TYPE_UNKNOWN) {
        k->c->shape_field_types[sid][fi] = vty;
        k->field_progress = true;
        if (ck_type_has_pending(&k->c->types, vty)) {
            ck_saw_unknown(k);
        }
        return vty;
    }
    if (ft != TYPE_ERROR && ck_is_map_like(&k->c->types, ft) &&
        ck_is_map_like(&k->c->types, vty)) {
        type_id_t unified = ck_unify_map_types(k, val_id, ft, vty);
        if (unified == TYPE_ERROR) {
            return TYPE_ERROR;
        }
        if (unified != ft) {
            k->c->shape_field_types[sid][fi] = unified;
            k->field_progress = true;
        }
        if (ck_type_has_pending(&k->c->types, unified)) {
            ck_saw_unknown(k);
        }
        return unified;
    }
    if (ft != TYPE_ERROR && ft != vty) {
        type_id_t unified = ck_unify_shape_types(k, ft, vty);
        if (unified != TYPE_NONE && unified != TYPE_ERROR) {
            k->c->shape_field_types[sid][fi] = unified;
            if (unified != ft) {
                k->field_progress = true;
                ck_saw_unknown(k);
            }
            return unified;
        }
        if (is_assign) {
            REPORT(k, val_id, "cannot assign %s to field '%.*s' of shape '%.*s' of type %s",
                   ck_tname(k, vty, a), STR_ARG(mem->name), STR_ARG(shape->name), ck_tname(k, ft, b));
        } else {
            REPORT(k, val_id, "field '%.*s' of shape '%.*s' expects %s, found %s",
                   STR_ARG(mem->name), STR_ARG(shape->name), ck_tname(k, ft, a), ck_tname(k, vty, b));
        }
        return TYPE_ERROR;
    }
    return ft;
}

type_id_t ck_check_named_struct(checker_t *k, node_id_t id, const ast_node_t *node) {
    shape_id_t sid = k->c->names.shape_of[id];
    if (sid == SHAPE_NONE) {
        const ast_node_t *obj = ast_get(k->c->ast, node->b);
        if (obj != nullptr && obj->kind == AST_OBJECT) {
            node_list_t fields = ast_kids(k->c->ast, node->b);
            for (uint32_t i = 0; i < fields.len; i++) {
                const ast_node_t *f = ast_get(k->c->ast, fields.items[i]);
                if (f != nullptr && f->kind == AST_OBJ_FIELD) {
                    (void)ck_check_expr(k, f->b);
                }
            }
        }
        return TYPE_ERROR;
    }
    const ast_node_t *obj = ast_get(k->c->ast, node->b);
    if (obj != nullptr && obj->kind == AST_OBJECT) {
        node_list_t fields = ast_kids(k->c->ast, node->b);
        for (uint32_t i = 0; i < fields.len; i++) {
            const ast_node_t *f = ast_get(k->c->ast, fields.items[i]);
            if (f == nullptr || f->kind != AST_OBJ_FIELD) {
                continue;
            }
            str_t key = ast_node_text(k->c->ast, f->a);
            const shape_member_t *mem = resolve_find_member(&k->c->names, sid, key);
            if (mem == nullptr || mem->kind != MEMBER_FIELD) {
                (void)ck_check_expr(k, f->b);
                continue;
            }
            (void)ck_check_field_value(k, sid, mem, f->b, false);
        }
    }
    type_id_t sty = type_shape(&k->c->types, sid);
    if (sty == TYPE_NONE) {
        ck_set_oom(k);
        return TYPE_ERROR;
    }
    return sty;
}

/* Types a field read (`AST_FIELD`) or receiver read (`AST_RECEIVER`) outside a call callee. */
type_id_t ck_check_field_or_receiver(checker_t *k, node_id_t id, const ast_node_t *node) {
    if (node->kind == AST_FIELD && (k->c->names.flags[id] & RESOLVE_F_MOD_REF) != 0) {
        symbol_id_t sym_id = k->c->names.symbol_of[id];
        if (sym_id == SYMBOL_NONE) {
            return TYPE_ERROR;
        }
        const symbol_t *sym = &k->c->names.symbols.items[sym_id];
        if (sym->fn_value != NODE_NONE) {
            type_id_t fty = type_fn(&k->c->types, sym->fn_value);
            return fty == TYPE_NONE ? TYPE_ERROR : fty;
        }
        if (sym->kind == BIND_HASH) {
            return ck_constant_type(k, sym_id);
        }
        if (sym->fn == k->inst->key.fn.node) {
            type_id_t st = k->inst->slot_types[sym->slot.index];
            return st == TYPE_NONE ? TYPE_ERROR : st;
        }
        return TYPE_ERROR;
    }
    type_id_t base_ty = TYPE_ERROR;
    node_id_t name_node = NODE_NONE;
    if (node->kind == AST_RECEIVER && k->result_type != TYPE_NONE) {
        base_ty = ck_result_value(k, id);
        if (node->a == NODE_NONE) {
            return base_ty;
        }
        name_node = node->a;
    } else if (node->kind == AST_RECEIVER) {
        shape_id_t sid = k->c->names.shape_of[id];
        if (sid == SHAPE_NONE) {
            return TYPE_ERROR;
        }
        base_ty = type_shape(&k->c->types, sid);
        if (base_ty == TYPE_NONE) {
            ck_set_oom(k);
            return TYPE_ERROR;
        }
        if (node->a == NODE_NONE) {
            return base_ty;
        }
        name_node = node->a;
    } else {
        base_ty = ck_check_expr(k, node->a);
        name_node = node->b;
    }
    if (type_is_sentinel(base_ty)) {
        if (base_ty == TYPE_UNKNOWN) {
            ck_saw_unknown(k);
        }
        return base_ty;
    }
    str_t fname = ast_node_text(k->c->ast, name_node);
    if ((type_is_list(&k->c->types, base_ty) || base_ty == TYPE_STR) &&
        str_eq_cstr(fname, "len")) {
        return TYPE_I64;
    }
    if (!type_is_shape(&k->c->types, base_ty)) {
        char a[32];
        const char *note = node->kind == AST_RECEIVER && k->result_type != TYPE_NONE
                               ? " ('.' in a '^' or '!' clause is the returned value)"
                               : "";
        REPORT(k, name_node, "cannot access field '%.*s' on value of type %s%s",
               STR_ARG(fname), ck_tname(k, base_ty, a), note);
        return TYPE_ERROR;
    }
    shape_id_t sid = type_shape_id(&k->c->types, base_ty);
    const shape_info_t *shape = &k->c->names.shapes.items[sid];
    const shape_member_t *mem = resolve_find_member(&k->c->names, sid, fname);
    if (mem == nullptr) {
        REPORT(k, name_node, "shape '%.*s' has no field or method '%.*s'",
               STR_ARG(shape->name), STR_ARG(fname));
        return TYPE_ERROR;
    }
    if (mem->kind == MEMBER_METHOD) {
        REPORT(k, name_node, "method '%.*s' of shape '%.*s' is not a value (call it with '()')",
               STR_ARG(fname), STR_ARG(shape->name));
        return TYPE_ERROR;
    }
    type_id_t ft = k->c->shape_field_types[sid][mem->field_index];
    if (ft != TYPE_NONE && !type_is_sentinel(ft) && ck_type_has_pending(&k->c->types, ft)) {
        ft = ck_unwrap_pending(k, ft);
        k->c->shape_field_types[sid][mem->field_index] = ft;
    }
    if (ft == TYPE_UNKNOWN || ck_type_has_pending(&k->c->types, ft)) {
        ck_saw_unknown(k);
    }
    return ft;
}

/*
 * Checks a method call `x.m(args)` or `.m(args)` whose argument buffer starts
 * at `base` (reserving `base + 0` for the implicit receiver).
 */


void ck_check_shape_methods(checker_t *k, node_id_t stmt_id) {
    (void)k;
    (void)stmt_id;
    /* Method bodies are checked lazily on first call, just like free functions. */
}

