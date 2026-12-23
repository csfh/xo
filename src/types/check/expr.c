/*
 * types/check/expr.c - Binary, unary, cast, and call expression checking.
 */

#include "types/check/internal.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "modules/loader.h"
#include "types/rtcall.h"

type_id_t ck_check_binary(checker_t *k, node_id_t id, const ast_node_t *node) {
    op_class_t cls = ck_binary_class((token_kind_t)node->op);
    /* Logic, order, and equality give bool whatever went wrong. */
    type_id_t fixed = cls == OPS_ARITH || cls == OPS_INT ? TYPE_NONE : TYPE_BOOL;
    type_id_t failed = fixed != TYPE_NONE ? fixed : TYPE_ERROR;
    type_id_t left = TYPE_ERROR;
    type_id_t right = TYPE_ERROR;
    /*
     * An untagged integer literal on one side adopts the other side's
     * integer type (see "Literals" in types/check.h); against a side still
     * TYPE_UNKNOWN it must not decide the result, so it stays unknown.
     */
    bool literal_left = cls != OPS_LOGIC && ck_int_literal(k, node->a) != NODE_NONE;
    bool literal_right = cls != OPS_LOGIC && ck_int_literal(k, node->b) != NODE_NONE;
    bool empty_left = cls == OPS_EQUALITY && ck_is_empty_list(k, node->a);
    bool empty_right = cls == OPS_EQUALITY && ck_is_empty_list(k, node->b);
    bool adopting = (literal_left != literal_right) || (empty_left != empty_right);
    if (empty_left != empty_right) {
        node_id_t empty = empty_left ? node->a : node->b;
        type_id_t other = ck_check_expr(k, empty_left ? node->b : node->a);
        type_id_t hint = type_is_list(&k->c->types, other) ? other : TYPE_NONE;
        type_id_t own = other == TYPE_UNKNOWN ? TYPE_UNKNOWN
                        : other == TYPE_ERROR ? TYPE_ERROR
                        : ck_check_expr_hint(k, empty, hint);
        left = empty_left ? own : other;
        right = empty_left ? other : own;
    } else if (adopting) {
        node_id_t literal = literal_left ? node->a : node->b;
        type_id_t other = ck_check_expr(k, literal_left ? node->b : node->a);
        /* Next to an error, the type it would adopt is not known either. */
        type_id_t own = type_is_int(other) ? ck_check_literal_as(k, literal, other)
                        : other == TYPE_UNKNOWN || other == TYPE_ERROR
                            ? ck_literal_pending(k, literal)
                            : ck_check_expr(k, literal);
        left = literal_left ? own : other;
        right = literal_left ? other : own;
    } else {
        left = ck_check_expr(k, node->a);
        right = ck_check_expr(k, node->b);
    }
    str_t op = ck_op_text(k, node);
    char a[32];
    char b[32];
    /*
     * An operand of the wrong class (unit for '+', say) is wrong whatever
     * the other one is, so it is reported even next to an error operand:
     * that is no cascade, and it does not depend on whether the other side
     * was already known to be an error when this check ran.
     */
    type_id_t sides[2] = {left, right};
    for (int i = 0; i < 2; i++) {
        if (sides[i] != TYPE_UNKNOWN && sides[i] != TYPE_ERROR &&
            !(node->op == TOK_PLUS && (sides[i] == TYPE_STR || sides[i] == TYPE_BYTES)) &&
            !((node->op == TOK_PLUS || node->op == TOK_MINUS) && sides[i] == TYPE_DURATION) &&
            !ck_class_accepts(&k->c->types, cls, sides[i])) {
            if (sides[i] == TYPE_STR) {
                REPORT(k, id, "operator '%.*s' needs %s, found str", STR_ARG(op),
                       ck_class_needs(cls));
            } else if (type_is_list(&k->c->types, sides[i])) {
                REPORT(k, id, "operator '%.*s' on list %s is not supported yet", STR_ARG(op),
                       ck_tname(k, sides[i], a));
            } else if (type_is_task(&k->c->types, sides[i])) {
                if (cls == OPS_EQUALITY) {
                    REPORT(k, id, "cannot compare task handles");
                } else {
                    REPORT(k, id, "operator '%.*s' needs %s, found %s", STR_ARG(op),
                           ck_class_needs(cls), ck_tname(k, sides[i], a));
                }
            } else {
                REPORT(k, id, "operator '%.*s' needs %s, found %s", STR_ARG(op), ck_class_needs(cls),
                       ck_tname(k, sides[i], a));
            }
            return failed;
        }
    }
    if (cls == OPS_EQUALITY) {
        for (int i = 0; i < 2; i++) {
            if (type_is_list(&k->c->types, sides[i]) &&
                !ck_list_supports_eq(&k->c->types, sides[i])) {
                REPORT(k, id, "cannot compare task handles");
                return failed;
            }
            if ((type_is_shape(&k->c->types, sides[i]) ||
                 type_is_list(&k->c->types, sides[i]) ||
                 type_is_sum(&k->c->types, sides[i]) ||
                 type_is_tuple(&k->c->types, sides[i]) ||
                 ck_is_map_like(&k->c->types, sides[i])) &&
                !ck_sum_supports_eq(k, sides[i])) {
                REPORT(k, id, "operator '%.*s' is not supported on %s (contains non-comparable variant)",
                       STR_ARG(op), ck_tname(k, sides[i], a));
                return failed;
            }
        }
        if (ck_is_map_like(&k->c->types, left) && ck_is_map_like(&k->c->types, right) &&
            left != right) {
            type_id_t um = ck_unify_map_types(k, id, left, right);
            if (um != TYPE_ERROR) {
                left = um;
                right = um;
            } else {
                return failed;
            }
        }
    }
    if (left == TYPE_ERROR || right == TYPE_ERROR) {
        return failed;
    }
    if (left == TYPE_UNKNOWN || right == TYPE_UNKNOWN) {
        ck_saw_unknown(k);
        if (fixed != TYPE_NONE || adopting) {
            return fixed != TYPE_NONE ? fixed : TYPE_UNKNOWN;
        }
        /* The operands must match, so the known one is the result. */
        return left == TYPE_UNKNOWN ? right : left;
    }
    if (left != right) {
        REPORT(k, id, "mismatched operand types for '%.*s': %s and %s (no implicit conversion)",
               STR_ARG(op), ck_tname(k, left, a), ck_tname(k, right, b));
        return failed;
    }
    return fixed != TYPE_NONE ? fixed : left;
}

type_id_t ck_check_unary(checker_t *k, node_id_t id, const ast_node_t *node) {
    type_id_t operand = TYPE_ERROR;
    const ast_node_t *literal = ast_get(k->c->ast, node->a);
    if (node->op == TOK_MINUS && literal != nullptr && literal->kind == AST_NUMBER) {
        /*
         * `-` on a literal is part of its range, as in the resolve pass. A
         * tagged literal after `-` was rejected there (RESOLVE_F_REJECTED).
         */
        type_id_t type = TYPE_ERROR;
        if (type_check_literal(k->c->ast, node->a, true, &type) == LITERAL_OK) {
            operand = type;
        }
        ck_set_type(k, node->a, operand);
    } else if (node->op == TOK_MINUS && literal != nullptr &&
               literal->kind == AST_DURATION) {
        operand = type_parse_duration(k->c->ast, node->a, true, nullptr) ? TYPE_DURATION
                                                                         : TYPE_ERROR;
        ck_set_type(k, node->a, operand);
    } else {
        operand = ck_check_expr(k, node->a);
    }
    str_t op = ck_op_text(k, node);
    char a[32];
    if (node->op == TOK_BANG) {
        if (operand == TYPE_UNKNOWN) {
            ck_saw_unknown(k);
        } else if (operand != TYPE_ERROR && operand != TYPE_BOOL) {
            REPORT(k, id, "operator '!' needs a bool operand, found %s", ck_tname(k, operand, a));
        }
        return TYPE_BOOL;
    }
    if (operand == TYPE_ERROR) {
        return TYPE_ERROR;
    }
    if (operand == TYPE_UNKNOWN) {
        ck_saw_unknown(k);
        return TYPE_UNKNOWN;
    }
    if (node->op == TOK_MINUS) {
        if (type_is_signed_int(operand) || type_is_float(operand) || operand == TYPE_DURATION) {
            return operand;
        }
        if (type_is_unsigned_int(operand)) {
            REPORT(k, id, "cannot negate a value of unsigned type %s", ck_tname(k, operand, a));
        } else {
            REPORT(k, id, "operator '-' needs a signed integer or float operand, found %s",
                   ck_tname(k, operand, a));
        }
        return TYPE_ERROR;
    }
    if (type_is_int(operand)) {
        return operand;
    }
    REPORT(k, id, "operator '%.*s' needs an integer operand, found %s", STR_ARG(op),
           ck_tname(k, operand, a));
    return TYPE_ERROR;
}

type_id_t ck_check_cast(checker_t *k, node_id_t id, const ast_node_t *node) {
    type_id_t target = TYPE_NONE;
    if ((node->flags & AST_F_KNOWN_WIDTH) != 0) {
        target = type_from_width_name(ast_node_text(k->c->ast, node->a));
    }
    type_id_t operand = ck_check_expr(k, node->b);
    if (target == TYPE_NONE) {
        /* An unknown tag was reported by the resolve pass. */
        return TYPE_ERROR;
    }
    if (operand == TYPE_UNKNOWN) {
        ck_saw_unknown(k);
    } else if (operand != TYPE_ERROR && !type_is_numeric(operand)) {
        char a[32];
        char b[32];
        REPORT(k, id, "cannot cast %s to %s: casts convert between numeric types only",
               ck_tname(k, operand, a), ck_tname(k, target, b));
    }
    /* The tag says what the result is, so later uses need not cascade. */
    return target;
}


/* A call from the table in types/rtcall.h; the resolve pass checked the arity. */
static type_id_t check_rtcall(checker_t *k, node_id_t id, const ast_node_t *node) {
    str_t name = ast_node_text(k->c->ast, ast_get(k->c->ast, node->a)->b);
    const rtcall_t *call = rtcall_get(rtcall_find(name));
    node_list_t args = ast_kids(k->c->ast, id);
    bool any_err = call == nullptr || args.len != call->nargs;
    for (uint32_t i = 0; i < args.len; i++) {
        type_id_t want = any_err ? TYPE_NONE : call->args[i];
        type_id_t aty = (want == TYPE_I64 && ck_int_literal(k, args.items[i]) != NODE_NONE)
                            ? ck_check_literal_as(k, args.items[i], TYPE_I64)
                            : ck_check_expr(k, args.items[i]);
        if (aty == TYPE_UNKNOWN) {
            ck_saw_unknown(k);
        } else if (aty == TYPE_ERROR) {
            any_err = true;
        } else if (want != TYPE_NONE && aty != want) {
            char ab[64];
            char wb[64];
            REPORT(k, args.items[i], "'runtime.%.*s' expects %s, got %s", STR_ARG(name),
                   ck_tname(k, want, wb), ck_tname(k, aty, ab));
            any_err = true;
        }
    }
    if (any_err) {
        return TYPE_ERROR;
    }
    type_id_t type = rtcall_type(&k->c->types, call);
    if (type == TYPE_NONE) {
        ck_set_oom(k);
        return TYPE_ERROR;
    }
    return type;
}

static type_id_t check_call_at(checker_t *k, node_id_t id, const ast_node_t *node, size_t base,
                               type_id_t hint) {
    if ((k->c->names.flags[id] & RESOLVE_F_BUILTIN_PRINT) != 0) {
        node_list_t args = ast_kids(k->c->ast, id);
        for (uint32_t i = 0; i < args.len; i++) {
            type_id_t aty = ck_check_expr(k, args.items[i]);
            if (args.len != 1) {
                continue;
            }
            if (aty == TYPE_UNKNOWN) {
                ck_saw_unknown(k);
            } else if (aty == TYPE_UNIT) {
                REPORT(k, args.items[i], "cannot print a value of type unit");
            } else if (aty != TYPE_ERROR) {
                const type_t *t = type_get(&k->c->types, aty);
                if (t != nullptr && (t->kind == TYPE_KIND_FN || t->kind == TYPE_KIND_CLOSURE ||
                                     t->kind == TYPE_KIND_FN_PENDING)) {
                    REPORT(k, args.items[i], "cannot print a function value");
                } else if (t != nullptr && t->kind == TYPE_KIND_TASK) {
                    REPORT(k, args.items[i], "cannot print a task handle");
                } else if (!ck_is_printable_type(&k->c->types, aty)) {
                    char buf[64];
                    REPORT(k, args.items[i], "cannot print a value of type %s",
                           type_name(&k->c->types, aty, buf, sizeof buf));
                }
            }
        }
        return TYPE_UNIT;
    }
    if ((k->c->names.flags[id] & RESOLVE_F_SLEEP_MS) != 0) {
        node_list_t args = ast_kids(k->c->ast, id);
        for (uint32_t i = 0; i < args.len; i++) {
            type_id_t aty = ck_check_expr(k, args.items[i]);
            if (args.len != 1) {
                continue;
            }
            if (aty == TYPE_UNKNOWN) {
                ck_saw_unknown(k);
            } else if (aty != TYPE_ERROR && aty != TYPE_I64) {
                char buf[32];
                REPORT(k, args.items[i], "'runtime.sleep_ms' expects i64, got %s",
                       ck_tname(k, aty, buf));
            }
        }
        return TYPE_UNIT;
    }
    if ((k->c->names.flags[id] & RESOLVE_F_NOW_MS) != 0) {
        node_list_t args = ast_kids(k->c->ast, id);
        for (uint32_t i = 0; i < args.len; i++) {
            (void)ck_check_expr(k, args.items[i]);
        }
        return TYPE_I64;
    }
    if ((k->c->names.flags[id] & RESOLVE_F_MAP_MAKE) != 0) {
        node_list_t args = ast_kids(k->c->ast, id);
        for (uint32_t i = 0; i < args.len; i++) {
            (void)ck_check_expr(k, args.items[i]);
        }
        if (args.len != 0) {
            REPORT(k, id, "'runtime.map_make' expects 0 arguments, got %u", args.len);
        }
        return ck_map_make_pending(k, id, hint);
    }
    if ((k->c->names.flags[id] & RESOLVE_F_RTCALL) != 0) {
        return check_rtcall(k, id, node);
    }
    if ((k->c->names.flags[id] & RESOLVE_F_STR_INTRINSIC) != 0) {
        const ast_node_t *callee = ast_get(k->c->ast, node->a);
        str_t mname = callee != nullptr ? ast_node_text(k->c->ast, callee->b) : STR("");
        node_list_t args = ast_kids(k->c->ast, id);
        bool is_slice = str_eq_cstr(mname, "str_slice");
        bool is_repeat = str_eq_cstr(mname, "str_repeat");
        bool is_join = str_eq_cstr(mname, "str_join");
        bool is_pi = str_eq_cstr(mname, "str_parse_int");
        bool is_pf = str_eq_cstr(mname, "str_parse_float");
        type_id_t str_list_ty = is_join ? type_list(&k->c->types, TYPE_STR) : TYPE_NONE;
        if (is_join && str_list_ty == TYPE_NONE) {
            ck_set_oom(k);
            return TYPE_ERROR;
        }
        bool any_err = false;
        bool any_unk = false;
        for (uint32_t i = 0; i < args.len; i++) {
            type_id_t want = TYPE_STR;
            if (is_slice && i >= 1) {
                want = TYPE_I64;
            } else if (is_repeat && i == 1) {
                want = TYPE_I64;
            } else if (is_join && i == 0) {
                want = str_list_ty;
            }
            type_id_t aty = (want == TYPE_I64 && ck_int_literal(k, args.items[i]) != NODE_NONE)
                                ? ck_check_literal_as(k, args.items[i], TYPE_I64)
                                : ck_check_expr_hint(k, args.items[i], want);
            if (aty == TYPE_ERROR) {
                any_err = true;
            } else if (aty == TYPE_UNKNOWN) {
                any_unk = true;
            } else if (aty != want) {
                char ab[64];
                char wb[64];
                REPORT(k, args.items[i], "'runtime.%.*s' expects %s, got %s", STR_ARG(mname),
                       ck_tname(k, want, wb), ck_tname(k, aty, ab));
                any_err = true;
            }
        }
        if (any_unk) {
            ck_saw_unknown(k);
        }
        if (any_err) {
            return TYPE_ERROR;
        }
        if (is_slice) {
            type_id_t rty = type_result(&k->c->types, TYPE_STR, TYPE_STR);
            if (rty == TYPE_NONE) {
                ck_set_oom(k);
                return TYPE_ERROR;
            }
            return rty;
        }
        if (is_pi || is_pf) {
            type_id_t rty = type_result(&k->c->types, is_pi ? TYPE_I64 : TYPE_F64, TYPE_STR);
            if (rty == TYPE_NONE) {
                ck_set_oom(k);
                return TYPE_ERROR;
            }
            return rty;
        }
        return TYPE_STR;
    }
    const ast_node_t *callee_node = ast_get(k->c->ast, node->a);
    if (callee_node != nullptr &&
        ((callee_node->kind == AST_FIELD &&
          (k->c->names.flags[node->a] & RESOLVE_F_MOD_REF) == 0) ||
         (callee_node->kind == AST_RECEIVER && callee_node->a != NODE_NONE))) {
        return ck_check_method_call_at(k, id, node, base);
    }
    /* The callee is a name or an error node; resolve_unsupported() did the rest. */
    type_id_t callee = ck_check_expr(k, node->a);
    node_list_t args = ast_kids(k->c->ast, id);
    if (!array_reserve(k->c->arena, &k->arg_types, base + args.len)) {
        ck_set_oom(k);
        return TYPE_ERROR;
    }
    k->arg_types.len = base + args.len;
    bool any_error = false;
    bool any_unknown = false;
    for (uint32_t i = 0; i < args.len; i++) {
        /* A call in the argument may grow the stack, so index it afresh. */
        type_id_t type = ck_unwrap_pending(k, ck_check_expr(k, args.items[i]));
        k->arg_types.items[base + i] = type;
        if (ck_type_has_pending(&k->c->types, type)) {
            ck_saw_unknown(k);
        }
        any_error = any_error || type == TYPE_ERROR;
        any_unknown = any_unknown || type == TYPE_UNKNOWN;
    }
    /* No more checks run before ck_specialize() reads it. */
    const type_id_t *types = args.len > 0 ? k->arg_types.items + base : nullptr;
    if (callee == TYPE_ERROR) {
        return TYPE_ERROR;
    }
    if (callee == TYPE_UNKNOWN) {
        ck_saw_unknown(k);
        return TYPE_UNKNOWN;
    }
    str_t name = ast_node_text(k->c->ast, node->a);
    /* Erased closure call: `TYPE_KIND_CLOSURE` (`fn(T1, ...) -> R`). */
    if (type_is_closure(&k->c->types, callee)) {
        const closure_sig_t *cs = type_closure_sig(&k->c->types, callee);
        if (cs == nullptr) {
            return TYPE_ERROR;
        }
        if (args.len != cs->nparams) {
            REPORT(k, id, "'%.*s' takes %" PRIu32 " argument%s, but %" PRIu32 " %s given",
                   STR_ARG(name), cs->nparams, cs->nparams == 1 ? "" : "s", args.len,
                   args.len == 1 ? "was" : "were");
            return TYPE_ERROR;
        }
        for (uint32_t i = 0; i < args.len; i++) {
            type_id_t pt = cs->params[i];
            type_id_t at = types[i];
            if (ck_int_literal(k, args.items[i]) != NODE_NONE && type_is_int(pt)) {
                at = ck_check_literal_as(k, args.items[i], pt);
                k->arg_types.items[base + i] = at;
            } else if (type_is_closure(&k->c->types, pt) &&
                       (type_fn_node(&k->c->types, at) != NODE_NONE ||
                        type_is_fn_pending(&k->c->types, at))) {
                at = ck_coerce_expr_to_closure(k, args.items[i], at, pt);
                k->arg_types.items[base + i] = at;
            }
            if (at == TYPE_ERROR) {
                any_error = true;
            } else if (at == TYPE_UNKNOWN) {
                any_unknown = true;
            } else if (at != pt) {
                char ab[32];
                char pb[32];
                REPORT(k, args.items[i],
                       "argument %" PRIu32 " to '%.*s' has type %s, expected %s",
                       i + 1, STR_ARG(name), ck_tname(k, at, ab), ck_tname(k, pt, pb));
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
            ck_propagate_closure_spawns(k, callee);
        }
        return cs->ret;
    }
    /* Pending callable group: feed observed concrete argument types into it. */
    if (type_is_fn_pending(&k->c->types, callee)) {
        if (any_error) {
            return TYPE_ERROR;
        }
        if (any_unknown) {
            ck_saw_unknown(k);
            return TYPE_UNKNOWN;
        }
        return ck_call_pending_group(k, id, callee, types, args.len);
    }
    node_id_t fn = type_fn_node(&k->c->types, callee);
    if (fn == NODE_NONE) {
        char a[32];
        REPORT(k, node->a, "'%.*s' is not a function; it has type %s", STR_ARG(name),
               ck_tname(k, callee, a));
        return TYPE_ERROR;
    }
    uint32_t fi = k->c->names.fn_index[fn];
    if (fi == UINT32_MAX) {
        return TYPE_ERROR;
    }
    const fn_info_t *info = &k->c->names.fns.items[fi];
    if (args.len != info->nparams) {
        REPORT(k, id, "'%.*s' takes %" PRIu32 " argument%s, but %" PRIu32 " %s given",
               STR_ARG(name), info->nparams, info->nparams == 1 ? "" : "s", args.len,
               args.len == 1 ? "was" : "were");
        return TYPE_ERROR;
    }
    for (uint32_t i = 0; i < args.len; i++) {
        if (types[i] == TYPE_UNIT) {
            /* A parameter is a binding, and a unit value cannot be bound. */
            REPORT(k, args.items[i], "cannot pass a value of type unit to '%.*s'", STR_ARG(name));
            any_error = true;
        }
    }
    if (any_error) {
        return TYPE_ERROR;
    }
    if (any_unknown) {
        if (info->return_unsupported) {
            /*
             * Every specialization of this function returns TYPE_ERROR (see
             * new_instance()), so the result is known without the argument
             * types. The re-check with concrete types still specializes, so
             * the callee's own diagnostics are not lost.
             */
            ck_saw_unknown(k);
            return TYPE_ERROR;
        }
        /* Specialize only on concrete types; the re-check will get here. */
        ck_saw_unknown(k);
        return TYPE_UNKNOWN;
    }
    if (info->is_map_make && args.len == 0) {
        return ck_map_make_pending(k, id, hint);
    }
    fn_instance_t *callee_inst = ck_specialize(k, id, fn, types, args.len);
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
    type_id_t ret = ck_unwrap_pending(k, callee_inst->return_type);
    if (ret == TYPE_UNKNOWN || ck_type_has_pending(&k->c->types, ret)) {
        ck_saw_unknown(k);
    }
    return ret;
}

/*
 * Checks call `id`. Its argument types sit on top of k->arg_types while it
 * is checked and are given back as it returns, whichever way it returns.
 */
type_id_t ck_check_call(checker_t *k, node_id_t id, const ast_node_t *node, type_id_t hint) {
    size_t base = k->arg_types.len;
    type_id_t result = check_call_at(k, id, node, base, hint);
    k->arg_types.len = base;
    return result;
}

