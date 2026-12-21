/*
 * types/check_shapes.c - Type checking for named shapes, fields, receivers, and methods.
 */

#include "types/check_internal.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

/*
 * Checks a value expression `val_id` stored into field `mem` of shape `sid`
 * (used by both named struct literals and field assignments). Returns the
 * checked value type.
 */
type_id_t ck_check_field_value(checker_t *k, shape_id_t sid, const shape_member_t *mem,
                                   node_id_t val_id, bool is_assign) {
    const shape_info_t *shape = &k->c->names.shapes.items[sid];
    uint32_t fi = mem->field_index;
    type_id_t ft = k->c->shape_field_types[sid][fi];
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

    type_id_t vty = ck_check_expr_hint(k, val_id, ft);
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
    const type_t *vt = type_get(&k->c->types, vty);
    if (vt != nullptr && vt->kind == TYPE_KIND_FN) {
        REPORT(k, val_id, "function-typed fields are not supported yet");
        if (ft == TYPE_UNKNOWN) {
            /* Avoid cascading "cannot infer" once this field has been diagnosed. */
            k->c->shape_field_types[sid][fi] = TYPE_ERROR;
        }
        return TYPE_ERROR;
    }
    if (ft == TYPE_UNKNOWN) {
        k->c->shape_field_types[sid][fi] = vty;
        k->field_progress = true;
        return vty;
    }
    if (ft != TYPE_ERROR && ft != vty) {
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
    if (node->kind == AST_RECEIVER) {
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
    if (type_is_list(&k->c->types, base_ty) && str_eq_cstr(fname, "len")) {
        return TYPE_I64;
    }
    if (!type_is_shape(&k->c->types, base_ty)) {
        char a[32];
        REPORT(k, name_node, "cannot access field '%.*s' on value of type %s",
               STR_ARG(fname), ck_tname(k, base_ty, a));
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
    if (ft == TYPE_UNKNOWN) {
        ck_saw_unknown(k);
    }
    return ft;
}

/*
 * Checks a method call `x.m(args)` or `.m(args)` whose argument buffer starts
 * at `base` (reserving `base + 0` for the implicit receiver).
 */
type_id_t ck_check_method_call_at(checker_t *k, node_id_t id, const ast_node_t *node,
                                      size_t base) {
    const ast_node_t *callee = ast_get(k->c->ast, node->a);
    type_id_t recv_ty = TYPE_ERROR;
    node_id_t name_node = NODE_NONE;
    if (callee->kind == AST_RECEIVER) {
        shape_id_t sid = k->c->names.shape_of[node->a];
        if (sid != SHAPE_NONE) {
            recv_ty = type_shape(&k->c->types, sid);
            if (recv_ty == TYPE_NONE) {
                ck_set_oom(k);
                return TYPE_ERROR;
            }
        }
        name_node = callee->a;
    } else {
        recv_ty = ck_check_expr(k, callee->a);
        name_node = callee->b;
    }

    node_list_t args = ast_kids(k->c->ast, id);
    if (!array_reserve(k->c->arena, &k->arg_types, base + 1 + args.len)) {
        ck_set_oom(k);
        return TYPE_ERROR;
    }
    k->arg_types.len = base + 1 + args.len;
    k->arg_types.items[base] = recv_ty;

    bool any_error = false;
    bool any_unknown = false;
    for (uint32_t i = 0; i < args.len; i++) {
        type_id_t type = ck_check_expr(k, args.items[i]);
        k->arg_types.items[base + 1 + i] = type;
        any_error = any_error || type == TYPE_ERROR;
        any_unknown = any_unknown || type == TYPE_UNKNOWN;
    }

    if (recv_ty == TYPE_ERROR) {
        return TYPE_ERROR;
    }
    if (recv_ty == TYPE_UNKNOWN) {
        ck_saw_unknown(k);
        return TYPE_UNKNOWN;
    }
    str_t mname = ast_node_text(k->c->ast, name_node);
    if (!type_is_shape(&k->c->types, recv_ty)) {
        char a[32];
        REPORT(k, name_node, "cannot call method '%.*s' on value of type %s",
               STR_ARG(mname), ck_tname(k, recv_ty, a));
        return TYPE_ERROR;
    }
    shape_id_t sid = type_shape_id(&k->c->types, recv_ty);
    const shape_info_t *shape = &k->c->names.shapes.items[sid];
    const shape_member_t *mem = resolve_find_member(&k->c->names, sid, mname);
    if (mem == nullptr) {
        REPORT(k, name_node, "shape '%.*s' has no method '%.*s'",
               STR_ARG(shape->name), STR_ARG(mname));
        return TYPE_ERROR;
    }
    if (mem->kind != MEMBER_METHOD) {
        REPORT(k, name_node, "'%.*s' of shape '%.*s' is a field, not a method",
               STR_ARG(mname), STR_ARG(shape->name));
        return TYPE_ERROR;
    }
    node_id_t fn = mem->fn_node;
    type_id_t fn_ty = type_fn(&k->c->types, fn);
    if (fn_ty == TYPE_NONE) {
        ck_set_oom(k);
        return TYPE_ERROR;
    }
    ck_set_type(k, node->a, fn_ty);

    uint32_t fi = k->c->names.fn_index[fn];
    if (fi == UINT32_MAX) {
        return TYPE_ERROR;
    }
    const fn_info_t *info = &k->c->names.fns.items[fi];
    if (args.len != info->nparams) {
        REPORT(k, id, "'%.*s.%.*s' takes %" PRIu32 " argument%s, but %" PRIu32 " %s given",
               STR_ARG(shape->name), STR_ARG(mname), info->nparams, info->nparams == 1 ? "" : "s",
               args.len, args.len == 1 ? "was" : "were");
        return TYPE_ERROR;
    }
    for (uint32_t i = 0; i < args.len; i++) {
        if (k->arg_types.items[base + 1 + i] == TYPE_UNIT) {
            REPORT(k, args.items[i], "cannot pass a value of type unit to '%.*s.%.*s'",
                   STR_ARG(shape->name), STR_ARG(mname));
            any_error = true;
        }
    }
    if (any_error) {
        return TYPE_ERROR;
    }
    if (any_unknown) {
        if (info->return_unsupported) {
            ck_saw_unknown(k);
            return TYPE_ERROR;
        }
        ck_saw_unknown(k);
        return TYPE_UNKNOWN;
    }
    fn_instance_t *callee_inst =
        ck_specialize(k, id, fn, k->arg_types.items + base, 1 + args.len);
    if (callee_inst == nullptr) {
        return TYPE_ERROR;
    }
    fn_instance_t *inst = k->inst;
    if (id >= inst->lo && id - inst->lo < inst->count) {
        inst->targets[id - inst->lo] = callee_inst->id;
    }
    if (callee_inst->return_type == TYPE_UNKNOWN) {
        ck_saw_unknown(k);
    }
    return callee_inst->return_type;
}

/*
 * Checks call `id`, whose argument types are at `base` of k->arg_types
 * (see check_call()).
 */

/* Checks a field or index assignment (`~ x.f = v`, `~ xs[i] = v`, `~ obj.f[] = v`, `~ .f[i] = v`). */
void ck_check_field_assign(checker_t *k, const ast_node_t *node) {
    array_t(node_id_t) path = {0};
    node_id_t cur_id = node->a;
    const ast_node_t *cur = ast_get(k->c->ast, cur_id);
    while (cur != nullptr && (cur->kind == AST_FIELD || cur->kind == AST_INDEX)) {
        if (!array_push(k->c->arena, &path, cur_id)) {
            ck_set_oom(k);
            return;
        }
        cur_id = cur->a;
        cur = ast_get(k->c->ast, cur_id);
    }
    if (cur == nullptr || cur->kind == AST_ERROR) {
        (void)ck_check_expr(k, node->b);
        return;
    }

    type_id_t cur_ty = TYPE_ERROR;
    shape_id_t last_sid = SHAPE_NONE;
    const shape_member_t *last_mem = nullptr;
    bool last_is_index = false;

    if (cur->kind == AST_RECEIVER) {
        shape_id_t sid = k->c->names.shape_of[cur_id];
        if (sid == SHAPE_NONE || cur->a == NODE_NONE) {
            (void)ck_check_expr(k, node->b);
            return;
        }
        cur_ty = type_shape(&k->c->types, sid);
        if (cur_ty == TYPE_NONE) {
            ck_set_oom(k);
            return;
        }
        str_t fname = ast_node_text(k->c->ast, cur->a);
        const shape_info_t *shape = &k->c->names.shapes.items[sid];
        const shape_member_t *mem = resolve_find_member(&k->c->names, sid, fname);
        if (mem == nullptr) {
            REPORT(k, cur->a, "shape '%.*s' has no field '%.*s'", STR_ARG(shape->name),
                   STR_ARG(fname));
            (void)ck_check_expr(k, node->b);
            return;
        }
        if (mem->kind == MEMBER_METHOD) {
            REPORT(k, cur->a, "'%.*s' of shape '%.*s' is a method, not a field", STR_ARG(fname),
                   STR_ARG(shape->name));
            (void)ck_check_expr(k, node->b);
            return;
        }
        if (mem->bind_kind != BIND_TILDE && path.len == 0) {
            const char *why = mem->bind_kind == BIND_HASH ? "it is a constant bound with '#'"
                                                          : "it is immutable, bound with '$'";
            REPORT(k, cur->a, "cannot assign to field '%.*s' of shape '%.*s': %s",
                   STR_ARG(fname), STR_ARG(shape->name), why);
        } else if (mem->bind_kind != BIND_TILDE) {
            const char *why = mem->bind_kind == BIND_HASH ? "it is a constant bound with '#'"
                                                          : "it is immutable, bound with '$'";
            REPORT(k, cur->a, "cannot assign through field '%.*s' of shape '%.*s': %s",
                   STR_ARG(fname), STR_ARG(shape->name), why);
        }
        last_sid = sid;
        last_mem = mem;
        cur_ty = k->c->shape_field_types[sid][mem->field_index];
        ck_set_type(k, cur_id, cur_ty);
    } else if (cur->kind == AST_IDENT) {
        cur_ty = ck_symbol_type(k, k->c->names.symbol_of[cur_id]);
        ck_set_type(k, cur_id, cur_ty);
    } else {
        /* Temporary receiver: already diagnosed in resolve. */
        (void)ck_check_expr(k, node->b);
        return;
    }

    for (size_t i = path.len; i-- > 0;) {
        node_id_t step_id = path.items[i];
        const ast_node_t *step = ast_get(k->c->ast, step_id);
        if (step->kind == AST_INDEX) {
            if (step->b != NODE_NONE) {
                type_id_t idx = ck_check_expr(k, step->b);
                if (!type_is_sentinel(idx) && !type_is_int(idx)) {
                    char a[32];
                    REPORT(k, step->b, "list index must be an integer, found %s",
                           ck_tname(k, idx, a));
                }
            }
            if (type_is_sentinel(cur_ty)) {
                if (cur_ty == TYPE_UNKNOWN) {
                    ck_saw_unknown(k);
                }
                (void)ck_check_expr(k, node->b);
                return;
            }
            if (cur_ty == TYPE_STR) {
                REPORT(k, step_id, "indexing on str is not supported yet");
                (void)ck_check_expr(k, node->b);
                return;
            }
            if (!type_is_list(&k->c->types, cur_ty)) {
                char a[32];
                REPORT(k, step_id, "cannot index a value of type %s", ck_tname(k, cur_ty, a));
                (void)ck_check_expr(k, node->b);
                return;
            }
            cur_ty = type_list_elem(&k->c->types, cur_ty);
            last_is_index = true;
            last_mem = nullptr;
            ck_set_type(k, step_id, cur_ty);
            continue;
        }
        str_t fname = ast_node_text(k->c->ast, step->b);
        if (type_is_sentinel(cur_ty)) {
            if (cur_ty == TYPE_UNKNOWN) {
                ck_saw_unknown(k);
            }
            (void)ck_check_expr(k, node->b);
            return;
        }
        if (!type_is_shape(&k->c->types, cur_ty)) {
            char a[32];
            REPORT(k, step->b, "cannot access field '%.*s' on value of type %s",
                   STR_ARG(fname), ck_tname(k, cur_ty, a));
            (void)ck_check_expr(k, node->b);
            return;
        }
        shape_id_t sid = type_shape_id(&k->c->types, cur_ty);
        const shape_info_t *shape = &k->c->names.shapes.items[sid];
        const shape_member_t *mem = resolve_find_member(&k->c->names, sid, fname);
        if (mem == nullptr) {
            REPORT(k, step->b, "shape '%.*s' has no field '%.*s'", STR_ARG(shape->name),
                   STR_ARG(fname));
            (void)ck_check_expr(k, node->b);
            return;
        }
        if (mem->kind == MEMBER_METHOD) {
            REPORT(k, step->b, "'%.*s' of shape '%.*s' is a method, not a field", STR_ARG(fname),
                   STR_ARG(shape->name));
            (void)ck_check_expr(k, node->b);
            return;
        }
        if (mem->bind_kind != BIND_TILDE) {
            const char *why = mem->bind_kind == BIND_HASH ? "it is a constant bound with '#'"
                                                          : "it is immutable, bound with '$'";
            REPORT(k, step->b, "cannot assign to field '%.*s' of shape '%.*s': %s",
                   STR_ARG(fname), STR_ARG(shape->name), why);
        }
        last_sid = sid;
        last_mem = mem;
        last_is_index = false;
        cur_ty = k->c->shape_field_types[sid][mem->field_index];
        ck_set_type(k, step_id, cur_ty);
    }

    if (last_is_index) {
        type_id_t val_ty = ck_check_assigned(k, node->b, cur_ty);
        if (!type_is_sentinel(cur_ty) && !type_is_sentinel(val_ty) && val_ty != cur_ty) {
            char a[32];
            char b[32];
            REPORT(k, node->b, "cannot assign %s to list element of type %s",
                   ck_tname(k, val_ty, a), ck_tname(k, cur_ty, b));
        }
    } else if (last_mem != nullptr) {
        (void)ck_check_field_value(k, last_sid, last_mem, node->b, true);
    } else {
        (void)ck_check_expr(k, node->b);
    }
}

void ck_check_shape_methods(checker_t *k, node_id_t stmt_id) {
    (void)k;
    (void)stmt_id;
    /* Method bodies are checked lazily on first call, just like free functions. */
}

