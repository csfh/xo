/*
 * types/check/methods.c - Method call specialization and field assignment
 * checking.
 */

#include "types/check/internal.h"

#include <inttypes.h>
#include <string.h>

/*
 * Checks a built-in method call on a `std/collections/map` value.
 *
 * Maps are standard-library heap objects rather than primitive types: `$ m`
 * only prevents reassigning the binding `m` itself (`~ m = other`), while
 * mutating methods (`put`, `remove`, `seed`) are intentionally allowed through
 * `$` bindings. Do not add a `~` receiver mutability check here to mirror
 * primitive list element assignment.
 */
static type_id_t check_map_method(checker_t *k, node_id_t call_id, node_id_t name_node,
                                  str_t mname, type_id_t recv_ty, node_list_t args,
                                  type_id_t *arg_types, bool any_error, bool any_unknown) {
    type_id_t cur_k = TYPE_NONE;
    type_id_t cur_v = TYPE_NONE;
    if (!ck_map_query_kv(k, recv_ty, &cur_k, &cur_v)) {
        return TYPE_ERROR;
    }
    if (str_eq_cstr(mname, "len") || str_eq_cstr(mname, "is_empty")) {
        if (args.len != 0) {
            REPORT(k, call_id, "'map.%.*s' takes 0 arguments, got %u", STR_ARG(mname), args.len);
            return TYPE_ERROR;
        }
        return str_eq_cstr(mname, "len") ? TYPE_I64 : TYPE_BOOL;
    }
    if (str_eq_cstr(mname, "put")) {
        if (args.len != 2) {
            REPORT(k, call_id, "'map.put' takes 2 arguments, got %u", args.len);
            return TYPE_ERROR;
        }
        if (cur_k != TYPE_NONE && type_is_int(cur_k) &&
            ck_int_literal(k, args.items[0]) != NODE_NONE) {
            arg_types[0] = ck_check_literal_as(k, args.items[0], cur_k);
        }
        if (cur_v != TYPE_NONE && type_is_int(cur_v) &&
            ck_int_literal(k, args.items[1]) != NODE_NONE) {
            arg_types[1] = ck_check_literal_as(k, args.items[1], cur_v);
        }
        if (any_error || arg_types[0] == TYPE_ERROR || arg_types[1] == TYPE_ERROR) {
            return TYPE_ERROR;
        }
        if (any_unknown || arg_types[0] == TYPE_UNKNOWN || arg_types[1] == TYPE_UNKNOWN) {
            ck_saw_unknown(k);
            return TYPE_UNKNOWN;
        }
        return ck_map_constrain_put(k, call_id, args.items[0], args.items[1], recv_ty,
                                    arg_types[0], arg_types[1]);
    }
    if (str_eq_cstr(mname, "get") || str_eq_cstr(mname, "remove")) {
        if (args.len != 1) {
            REPORT(k, call_id, "'map.%.*s' takes 1 argument, got %u", STR_ARG(mname), args.len);
            return TYPE_ERROR;
        }
        if (any_error) {
            return TYPE_ERROR;
        }
        if (any_unknown) {
            ck_saw_unknown(k);
            return TYPE_UNKNOWN;
        }
        if (!ck_map_constrain_lookup_key(k, args.items[0], recv_ty, &arg_types[0])) {
            return arg_types[0] == TYPE_UNKNOWN ? TYPE_UNKNOWN : TYPE_ERROR;
        }
        ck_map_mark_needed(k, recv_ty, call_id, true, true);
        if (!ck_map_query_kv(k, recv_ty, &cur_k, &cur_v) || cur_v == TYPE_NONE) {
            ck_saw_unknown(k);
            return TYPE_UNKNOWN;
        }
        type_id_t oty = type_option(&k->c->types, cur_v);
        if (oty == TYPE_NONE) {
            ck_set_oom(k);
            return TYPE_ERROR;
        }
        return oty;
    }
    if (str_eq_cstr(mname, "has") || str_eq_cstr(mname, "hash_key") ||
        str_eq_cstr(mname, "bucket_index")) {
        if (args.len != 1) {
            REPORT(k, call_id, "'map.%.*s' takes 1 argument, got %u", STR_ARG(mname), args.len);
            return TYPE_ERROR;
        }
        if (!any_error && !any_unknown) {
            if (!ck_map_constrain_lookup_key(k, args.items[0], recv_ty, &arg_types[0]) &&
                arg_types[0] != TYPE_UNKNOWN) {
                return TYPE_ERROR;
            }
        } else if (any_unknown) {
            ck_saw_unknown(k);
        } else if (any_error) {
            return TYPE_ERROR;
        }
        return str_eq_cstr(mname, "has")        ? TYPE_BOOL
               : str_eq_cstr(mname, "hash_key") ? TYPE_UI64
                                                : TYPE_I64;
    }
    if (str_eq_cstr(mname, "seed")) {
        if (args.len != 2) {
            REPORT(k, call_id, "'map.seed' takes 2 arguments, got %u", args.len);
            return TYPE_ERROR;
        }
        bool bad = any_error;
        for (uint32_t i = 0; i < 2; i++) {
            if (ck_int_literal(k, args.items[i]) != NODE_NONE) {
                arg_types[i] = ck_check_literal_as(k, args.items[i], TYPE_UI64);
            }
            if (arg_types[i] == TYPE_ERROR) {
                bad = true;
            } else if (arg_types[i] == TYPE_UNKNOWN) {
                ck_saw_unknown(k);
            } else if (arg_types[i] != TYPE_UI64) {
                char ab[64];
                REPORT(k, args.items[i], "argument %" PRIu32 " to 'map.seed' has type %s, expected ui64",
                       i + 1, ck_tname(k, arg_types[i], ab));
                bad = true;
            }
        }
        if (bad) {
            return TYPE_ERROR;
        }
        type_id_t rty = type_result(&k->c->types, recv_ty, TYPE_STR);
        if (rty == TYPE_NONE) {
            ck_set_oom(k);
            return TYPE_ERROR;
        }
        return rty;
    }
    if (str_eq_cstr(mname, "keys")) {
        if (args.len != 0) {
            REPORT(k, call_id, "'map.keys' takes 0 arguments, got %u", args.len);
            return TYPE_ERROR;
        }
        ck_map_mark_needed(k, recv_ty, call_id, true, false);
        if (cur_k == TYPE_NONE) {
            ck_saw_unknown(k);
            return TYPE_UNKNOWN;
        }
        type_id_t lty = type_list(&k->c->types, cur_k);
        if (lty == TYPE_NONE) {
            ck_set_oom(k);
            return TYPE_ERROR;
        }
        return lty;
    }
    if (str_eq_cstr(mname, "values")) {
        if (args.len != 0) {
            REPORT(k, call_id, "'map.values' takes 0 arguments, got %u", args.len);
            return TYPE_ERROR;
        }
        ck_map_mark_needed(k, recv_ty, call_id, false, true);
        if (cur_v == TYPE_NONE) {
            ck_saw_unknown(k);
            return TYPE_UNKNOWN;
        }
        type_id_t lty = type_list(&k->c->types, cur_v);
        if (lty == TYPE_NONE) {
            ck_set_oom(k);
            return TYPE_ERROR;
        }
        return lty;
    }
    if (str_eq_cstr(mname, "entries") || str_eq_cstr(mname, "to_list")) {
        if (args.len != 0) {
            REPORT(k, call_id, "'map.%.*s' takes 0 arguments, got %u", STR_ARG(mname), args.len);
            return TYPE_ERROR;
        }
        ck_map_mark_needed(k, recv_ty, call_id, true, true);
        if (cur_k == TYPE_NONE || cur_v == TYPE_NONE) {
            ck_saw_unknown(k);
            return TYPE_UNKNOWN;
        }
        type_id_t elems[2] = {cur_k, cur_v};
        type_id_t pair = type_tuple(&k->c->types, elems, 2);
        if (pair == TYPE_NONE) {
            ck_set_oom(k);
            return TYPE_ERROR;
        }
        type_id_t lty = type_list(&k->c->types, pair);
        if (lty == TYPE_NONE) {
            ck_set_oom(k);
            return TYPE_ERROR;
        }
        return lty;
    }
    REPORT(k, name_node, "map has no method '%.*s'", STR_ARG(mname));
    return TYPE_ERROR;
}

type_id_t ck_check_method_call_at(checker_t *k, node_id_t id, const ast_node_t *node,
                                      size_t base) {
    const ast_node_t *callee = ast_get(k->c->ast, node->a);
    type_id_t recv_ty = TYPE_ERROR;
    node_id_t name_node = NODE_NONE;
    if (callee->kind == AST_RECEIVER && k->result_type != TYPE_NONE) {
        recv_ty = ck_result_value(k, node->a);
        name_node = callee->a;
    } else if (callee->kind == AST_RECEIVER) {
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
    if (ck_is_map_like(&k->c->types, recv_ty)) {
        type_id_t *types = args.len > 0 ? k->arg_types.items + base + 1 : nullptr;
        type_id_t res = check_map_method(k, id, name_node, mname, recv_ty, args, types, any_error,
                                         any_unknown);
        if (ck_type_has_pending(&k->c->types, res)) {
            ck_saw_unknown(k);
        }
        return res;
    }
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
        /* Allow calling a field holding a function/closure value (`h.cb(args)`). */
        type_id_t ft = k->c->shape_field_types[sid][mem->field_index];
        if (ft == TYPE_UNKNOWN) {
            ck_set_type(k, node->a, TYPE_UNKNOWN);
            ck_saw_unknown(k);
            return TYPE_UNKNOWN;
        }
        if (ck_is_callable_type(&k->c->types, ft)) {
            ck_set_type(k, node->a, ft);
            const type_id_t *types = args.len > 0 ? k->arg_types.items + base + 1 : nullptr;
            if (type_is_closure(&k->c->types, ft)) {
                const closure_sig_t *cs = type_closure_sig(&k->c->types, ft);
                if (cs == nullptr) {
                    return TYPE_ERROR;
                }
                if (args.len != cs->nparams) {
                    REPORT(k, id, "'%.*s.%.*s' takes %" PRIu32 " argument%s, but %" PRIu32 " %s given",
                           STR_ARG(shape->name), STR_ARG(mname), cs->nparams,
                           cs->nparams == 1 ? "" : "s", args.len,
                           args.len == 1 ? "was" : "were");
                    return TYPE_ERROR;
                }
                for (uint32_t i = 0; i < args.len; i++) {
                    type_id_t pt = cs->params[i];
                    type_id_t at = types[i];
                    if (ck_int_literal(k, args.items[i]) != NODE_NONE && type_is_int(pt)) {
                        at = ck_check_literal_as(k, args.items[i], pt);
                        k->arg_types.items[base + 1 + i] = at;
                    }
                    if (at == TYPE_ERROR) {
                        any_error = true;
                    } else if (at == TYPE_UNKNOWN) {
                        any_unknown = true;
                    } else if (at != pt) {
                        char ab[32];
                        char pb[32];
                        REPORT(k, args.items[i],
                               "argument %" PRIu32 " to '%.*s.%.*s' has type %s, expected %s",
                               i + 1, STR_ARG(shape->name), STR_ARG(mname),
                               ck_tname(k, at, ab), ck_tname(k, pt, pb));
                        any_error = true;
                    }
                }
                if (any_error) {
                    return TYPE_ERROR;
                }
                if (any_unknown) {
                    ck_saw_unknown(k);
                }
                if (!k->in_spawn_call) {
                    ck_propagate_closure_spawns(k, ft);
                }
                return cs->ret;
            }
            if (type_is_fn_pending(&k->c->types, ft)) {
                if (any_error) {
                    return TYPE_ERROR;
                }
                if (any_unknown) {
                    ck_saw_unknown(k);
                    return TYPE_UNKNOWN;
                }
                return ck_call_pending_group(k, id, ft, types, args.len);
            }
        }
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
    if (!k->in_spawn_call) {
        ck_propagate_callee_spawns(k, callee_inst);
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
                REPORT(k, step_id, "cannot assign to element of str: strings are immutable");
                (void)ck_check_expr(k, node->b);
                return;
            }
            if (cur_ty == TYPE_BYTES) {
                REPORT(k, step_id, "cannot assign to element of bytes: bytes are immutable");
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
        cur_ty = ck_unwrap_pending(k, cur_ty);
        type_id_t val_ty = ck_check_effect_assigned(k, node->b, cur_ty);
        val_ty = ck_unwrap_pending(k, val_ty);
        if (type_is_closure(&k->c->types, cur_ty) &&
            (type_fn_node(&k->c->types, val_ty) != NODE_NONE ||
             type_is_fn_pending(&k->c->types, val_ty))) {
            val_ty = ck_coerce_expr_to_closure(k, node->b, val_ty, cur_ty);
        } else if (ck_is_callable_type(&k->c->types, cur_ty) &&
                   ck_is_callable_type(&k->c->types, val_ty) &&
                   cur_ty != val_ty) {
            type_id_t unified = ck_unify_callable(k, node->b, cur_ty, val_ty);
            if (unified == TYPE_ERROR) {
                val_ty = TYPE_ERROR;
            } else if (unified == TYPE_UNKNOWN) {
                val_ty = TYPE_UNKNOWN;
            } else {
                val_ty = cur_ty;
                if (type_is_closure(&k->c->types, unified)) {
                    ck_saw_unknown(k);
                }
            }
        }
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
