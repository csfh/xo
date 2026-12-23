/*
 * types/scope/expr.c - Function literal, literal, and expression name
 * resolution.
 */

#include "types/scope/internal.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "base/map.h"
#include "modules/loader.h"
#include "syntax/parser.h"
#include "types/rtcall.h"
#include "types/types.h"

/*
 * Resolves the function literal `id` as a function of its own, bound to
 * `name` (empty when it is not a binding's initializer). When `method_shape`
 * is not SHAPE_NONE, reserves slot 0 for the implicit receiver `.` and
 * enables receiver expressions inside the method body.
 */
void sc_resolve_function_or_method(resolver_t *r, node_id_t id, str_t name,
                                       shape_id_t method_shape) {
    const ast_node_t *node = ast_get(r->ast, id);
    if (!sc_enter(r, id)) {
        return;
    }
    bool is_method = method_shape != SHAPE_NONE;
    str_t full_name = name;
    if (is_method && (size_t)method_shape < r->out->shapes.len) {
        str_t sname = r->out->shapes.items[method_shape].name;
        size_t len = sname.len + 1 + name.len;
        char *buf = arena_alloc(r->arena, len + 1);
        if (buf == nullptr) {
            sc_set_oom(r);
            sc_leave(r);
            return;
        }
        memcpy(buf, sname.ptr, sname.len);
        buf[sname.len] = '.';
        memcpy(buf + sname.len + 1, name.ptr, name.len);
        buf[len] = '\0';
        full_name = (str_t){.ptr = buf, .len = len};
    }

    fn_info_t info = {
        .node = id,
        .body = node->a,
        .name = full_name,
        .is_method = is_method,
        .shape = method_shape,
        .recv_sym = SYMBOL_NONE,
    };
    sc_subtree_range(r, id, &info.lo, &info.hi);
    uint32_t index = (uint32_t)r->out->fns.len;
    if (r->out->oom || !array_push(r->arena, &r->out->fns, info)) {
        sc_set_oom(r);
        sc_leave(r);
        return;
    }
    r->out->fn_index[id] = index;

    fn_ctx_t *outer_fn = r->fn;
    fn_ctx_t ctx = {
        .parent = outer_fn,
        .fn = id,
        .loop = NODE_NONE,
        .bare_return = NODE_NONE,
        .shape = method_shape,
    };
    r->fn = &ctx;
    /* A function bound in unreachable code can still be called. */
    uint32_t outer_dead = r->dead;
    r->dead = 0;
    scope_t *scope = sc_push_scope(r, node->a, false);
    if (scope != nullptr) {
        ctx.body_scope = scope->id;
    }
    uint32_t nparams = 0;
    symbol_id_t recv_sym = SYMBOL_NONE;
    if (scope != nullptr) {
        if (is_method) {
            recv_sym = sc_declare_receiver(r, id, scope->id);
        }
        node_list_t params = ast_kids(r->ast, id);
        for (uint32_t i = 0; i < params.len; i++) {
            nparams++;
            const ast_node_t *param = ast_get(r->ast, params.items[i]);
            if (param == nullptr || param->kind != AST_IDENT) {
                continue;
            }
            /* A repeated parameter name is reported as a redeclaration. */
            (void)sc_declare(r, params.items[i], params.items[i], BIND_PARAM, NODE_NONE);
        }
        /* Before the body, so a clause sees the parameters and no local. */
        if (node->b != NODE_NONE) {
            sc_resolve_fn_contracts(r, node->b);
        }
        const ast_node_t *body = ast_get(r->ast, node->a);
        if (body != nullptr && body->kind == AST_BLOCK) {
            sc_resolve_stmts(r, node->a);
        } else {
            ctx.cut = true;
        }
        if (node->b != NODE_NONE && !ctx.error_return && !ctx.has_unbound_effect && !ctx.cut) {
            sc_report_err_clauses(r, node->b);
        }
        sc_pop_scope(r, scope);
    }
    r->fn = outer_fn;
    r->dead = outer_dead;

    /*
     * A bare `^`, or reaching the end, is "none" in a function that also
     * returns values, which makes it option-shaped, as a `!` makes it
     * result-shaped. A plain method with no `^` at all falls off and returns
     * its receiver `.`, which sc_report_option_shape() leaves alone.
     */
    bool falls_off = sc_walked_completes(r, node->a);
    bool option = sc_is_option_shape(&ctx, falls_off);
    fn_info_t *done = &r->out->fns.items[index];
    done->nslots = ctx.nslots;
    done->nparams = nparams;
    done->captures = ctx.captures;
    done->parent_fn = outer_fn != nullptr ? outer_fn->fn : NODE_NONE;
    done->body_scope = ctx.body_scope;
    done->recv_sym = recv_sym;
    done->falls_off = falls_off;
    done->has_err_return = ctx.error_return;
    done->has_unbound_effect = ctx.has_unbound_effect;
    done->has_val_return = ctx.value_return;
    done->is_option = option;
    done->return_unsupported = sc_fn_return_unsupported(&ctx, falls_off);
    sc_leave(r);
}

void sc_resolve_function(resolver_t *r, node_id_t id, str_t name) {
    sc_resolve_function_or_method(r, id, name, SHAPE_NONE);
}

/*
 * Reports a literal that type_check_literal() rejects. `negated` is true for
 * the direct operand of a unary minus; see type_check_literal().
 */
static void resolve_literal(resolver_t *r, node_id_t id, bool negated) {
    const ast_node_t *node = ast_get(r->ast, id);
    type_id_t type = TYPE_ERROR;
    literal_status_t status = type_check_literal(r->ast, id, negated, &type);
    uint32_t token = node->kind == AST_TAGGED ? node->last_token : node->first_token;
    str_t text = ast_token_text(r->ast, token);
    /* Mirrors type_check_literal(): `negated` does not apply to unsigned types. */
    bool negative =
        ((node->flags & AST_F_NEGATIVE) != 0) != (negated && !type_is_unsigned_int(type));
    const char *minus = negative ? "-" : "";
    char name[32];
    type_name(nullptr, type, name, sizeof name);
    switch (status) {
    case LITERAL_OK:
    case LITERAL_NOT_NUMBER:
        break;
    case LITERAL_UNKNOWN_TAG: {
        str_t tag = ast_node_text(r->ast, node->a);
        REPORT(r, id, "unknown width tag '%.*s'", STR_ARG(tag));
        break;
    }
    case LITERAL_NO_DIGITS:
        REPORT(r, id, "integer literal '%.*s' has no digits", STR_ARG(text));
        break;
    case LITERAL_BAD_DIGIT:
        REPORT(r, id, "invalid digit in integer literal '%.*s'", STR_ARG(text));
        break;
    case LITERAL_FLOAT_TO_INT:
        REPORT(r, id, "float literal '%s%.*s' cannot have integer type %s", minus, STR_ARG(text),
               name);
        break;
    case LITERAL_OUT_OF_RANGE:
        /* Its range depends on the type it adopts; the checker reports it. */
        if (type_literal_range_deferred(r->ast, id, negated)) {
            break;
        }
        REPORT(r, id, "literal '%s%.*s' is out of range for %s", minus, STR_ARG(text), name);
        break;
    }
}

/*
 * Reports the unary `node` (`id`) written before the width-tagged literal
 * `operand`, as in `-<i32> 32`: the sign belongs after the tag, and `!`
 * cannot apply to a tagged number. The node is flagged RESOLVE_F_REJECTED.
 */
static void report_unary_tag(resolver_t *r, node_id_t id, const ast_node_t *node,
                             const ast_node_t *operand) {
    r->out->flags[id] |= RESOLVE_F_REJECTED;
    if (node->op != TOK_MINUS) {
        REPORT(r, id, "a width tag cannot follow a unary '!'");
        return;
    }
    str_t tag = ast_node_text(r->ast, operand->a);
    str_t digits = ast_token_text(r->ast, operand->last_token);
    type_id_t type = TYPE_ERROR;
    literal_status_t status = type_check_literal(r->ast, node->a, true, &type);
    /* The suggestion has the sign the whole expression has: `-<i8> -1` is `<i8> 1`. */
    bool minus = (operand->flags & AST_F_NEGATIVE) == 0;
    if (status == LITERAL_UNKNOWN_TAG) {
        REPORT(r, id, "unknown width tag '%.*s'", STR_ARG(tag));
        return;
    }
    if (status == LITERAL_OK && !(minus && type_is_unsigned_int(type))) {
        REPORT(r, id, "a width tag cannot follow a unary '-': write '<%.*s> %s%.*s'", STR_ARG(tag),
               minus ? "-" : "", STR_ARG(digits));
        return;
    }
    if (type_is_unsigned_int(type) && (minus || status == LITERAL_OUT_OF_RANGE)) {
        /* `<ui8> -5` would be out of range, and `-<ui8> -5` came from a negative tag. */
        REPORT(r, id, "a width tag cannot follow a unary '-', and %.*s has no negative values",
               STR_ARG(tag));
        return;
    }
    if (status == LITERAL_OUT_OF_RANGE) {
        REPORT(r, id, "a width tag cannot follow a unary '-', and %s%.*s is out of range for %.*s",
               minus ? "-" : "", STR_ARG(digits), STR_ARG(tag));
        return;
    }
    REPORT(r, id, "a width tag cannot follow a unary '-'");
}


void sc_resolve_expr(resolver_t *r, node_id_t id) {
    const ast_node_t *node = ast_get(r->ast, id);
    if (node == nullptr || r->out->oom) {
        return;
    }
    const char *unsupported = resolve_unsupported(r->ast, id);
    if (unsupported != nullptr) {
        REPORT(r, id, "%s", unsupported);
        return;
    }
    if (node->kind == AST_FUNCTION) {
        if (r->contract != CONTRACT_NONE) {
            REPORT(r, id, "a contract cannot contain a function literal");
            r->out->flags[id] |= RESOLVE_F_REJECTED;
            return;
        }
        sc_resolve_function(r, id, (str_t){0});
        return;
    }
    if (!sc_enter(r, id)) {
        return;
    }
    switch (node->kind) {
    case AST_IDENT:
        sc_resolve_use(r, id);
        break;
    case AST_NUMBER:
    case AST_TAGGED:
        resolve_literal(r, id, false);
        break;
    case AST_STRING:
    case AST_BYTES:
    case AST_LOCATOR: {
        string_status_t st = type_decode_string(r->arena, r->ast, id, nullptr);
        if (st == STRING_INTERPOLATION) {
            sc_resolve_interp_string(r, id);
        }
        break;
    }
    case AST_DURATION:
        if (!type_parse_duration(r->ast, id, false, nullptr)) {
            str_t text = ast_token_text(r->ast, node->first_token);
            REPORT(r, id, "duration literal '%.*s' is out of range", STR_ARG(text));
        }
        break;
    case AST_TUPLE:
    case AST_LIST: {
        node_list_t elems = ast_kids(r->ast, id);
        for (uint32_t i = 0; i < elems.len; i++) {
            sc_resolve_expr(r, elems.items[i]);
        }
        break;
    }
    case AST_OBJECT: {
        node_list_t fields = ast_kids(r->ast, id);
        for (uint32_t i = 0; i < fields.len; i++) {
            const ast_node_t *f = ast_get(r->ast, fields.items[i]);
            if (f == nullptr || f->kind != AST_OBJ_FIELD) {
                continue;
            }
            str_t key = ast_node_text(r->ast, f->a);
            for (uint32_t j = 0; j < i; j++) {
                const ast_node_t *prev = ast_get(r->ast, fields.items[j]);
                if (prev != nullptr && prev->kind == AST_OBJ_FIELD &&
                    str_eq(key, ast_node_text(r->ast, prev->a))) {
                    REPORT(r, f->a, "duplicate field '%.*s' in object", STR_ARG(key));
                    break;
                }
            }
            sc_resolve_expr(r, f->b);
        }
        break;
    }
    case AST_TUPLE_INDEX:
        sc_resolve_expr(r, node->a);
        break;
    case AST_INDEX:
        sc_resolve_expr(r, node->a);
        if (node->b != NODE_NONE) {
            sc_resolve_expr(r, node->b);
        } else if ((node->flags & AST_F_APPEND) != 0) {
            REPORT(r, id, "empty '[]' index is only allowed as an append assignment target");
        }
        break;
    case AST_CAST:
        if ((node->flags & AST_F_KNOWN_WIDTH) == 0) {
            str_t tag = ast_node_text(r->ast, node->a);
            REPORT(r, id, "unknown width tag '%.*s'", STR_ARG(tag));
        }
        sc_resolve_expr(r, node->b);
        break;
    case AST_UNARY: {
        const ast_node_t *operand = ast_get(r->ast, node->a);
        if ((node->op == TOK_MINUS || node->op == TOK_BANG) && operand != nullptr &&
            operand->kind == AST_TAGGED) {
            report_unary_tag(r, id, node, operand);
        } else if (node->op == TOK_MINUS && operand != nullptr && operand->kind == AST_NUMBER) {
            /* `-` on a literal is part of the literal's range: -9223372036854775808. */
            resolve_literal(r, node->a, true);
        } else if (node->op == TOK_MINUS && operand != nullptr && operand->kind == AST_DURATION) {
            if (!type_parse_duration(r->ast, node->a, true, nullptr)) {
                str_t text = ast_token_text(r->ast, operand->first_token);
                REPORT(r, node->a, "duration literal '%.*s' is out of range", STR_ARG(text));
            }
        } else {
            sc_resolve_expr(r, node->a);
        }
        break;
    }
    case AST_GROUP:
        sc_resolve_expr(r, node->a);
        break;
    case AST_BINARY:
        sc_resolve_expr(r, node->a);
        sc_resolve_expr(r, node->b);
        break;
    case AST_FIELD: {
        const ast_node_t *base = ast_get(r->ast, node->a);
        if (base != nullptr && base->kind == AST_IDENT && r->mods != nullptr) {
            str_t bname = sc_ident_name(r->ast, node->a);
            symbol_id_t bsym = SYMBOL_NONE;
            lookup_t lk = sc_lookup(r, bname, &bsym);
            if ((lk == LOOKUP_FOUND || lk == LOOKUP_OUTER) &&
                r->out->symbols.items[bsym].kind == BIND_MODULE) {
                uint32_t tmod = r->out->symbols.items[bsym].mod_id;
                str_t mname = sc_ident_name(r->ast, node->b);
                if (tmod < r->mods->modules.len && r->mods->modules.items[tmod].is_virtual_runtime) {
                    REPORT(r, id, "runtime functions must be called directly");
                    break;
                }
                void *raw = nullptr;
                if (tmod < r->mods->modules.len && r->mod_exports != nullptr &&
                    map_lookup(&r->mod_exports[tmod], mname, &raw) && raw != nullptr) {
                    const mod_export_t *exp = raw;
                    if (exp->is_shape) {
                        REPORT(r, id, "'%.*s.%.*s' is a shape, not a value",
                               STR_ARG(bname), STR_ARG(mname));
                        break;
                    }
                    const symbol_t *esym = &r->out->symbols.items[exp->sym];
                    if (r->fn->fn != 0 && esym->fn_value == NODE_NONE && esym->kind != BIND_HASH) {
                        sc_report_capture(r, id, mname, false);
                        break;
                    }
                    r->out->symbol_of[id] = exp->sym;
                    r->out->flags[id] |= RESOLVE_F_MOD_REF;
                } else {
                    REPORT(r, node->b, "module '%.*s' does not export '%.*s'",
                           STR_ARG(bname), STR_ARG(mname));
                }
                break;
            }
        }
        sc_resolve_expr(r, node->a);
        break;
    }
    case AST_RECEIVER:
        if (r->result_receiver) {
            /* The returned value; the checker knows its type. */
        } else if (r->fn->shape == SHAPE_NONE) {
            REPORT(r, id, "'.' can only be used inside a method");
        } else {
            r->out->shape_of[id] = r->fn->shape;
        }
        break;
    case AST_NAMED_STRUCT:
        sc_resolve_named_struct(r, id, node);
        break;
    case AST_CALL: {
        const ast_node_t *callee = ast_get(r->ast, node->a);
        node_list_t args = ast_kids(r->ast, id);
        if (callee != nullptr && callee->kind == AST_FIELD && r->mods != nullptr) {
            const ast_node_t *base = ast_get(r->ast, callee->a);
            if (base != nullptr && base->kind == AST_IDENT) {
                str_t bname = sc_ident_name(r->ast, callee->a);
                symbol_id_t bsym = SYMBOL_NONE;
                lookup_t lk = sc_lookup(r, bname, &bsym);
                if ((lk == LOOKUP_FOUND || lk == LOOKUP_OUTER) &&
                    r->out->symbols.items[bsym].kind == BIND_MODULE) {
                    uint32_t tmod = r->out->symbols.items[bsym].mod_id;
                    str_t mname = sc_ident_name(r->ast, callee->b);
                    if (tmod < r->mods->modules.len &&
                        r->mods->modules.items[tmod].is_virtual_runtime) {
                        if (r->contract != CONTRACT_NONE) {
                            REPORT(r, id,
                                   "a contract cannot call 'runtime.%.*s' (contracts must be pure)",
                                   STR_ARG(mname));
                        }
                        if (str_eq_cstr(mname, "print_value")) {
                            r->out->flags[id] |= RESOLVE_F_BUILTIN_PRINT;
                            if (args.len != 1) {
                                REPORT(r, id, "'runtime.print_value' takes 1 argument, but %" PRIu32 " %s given",
                                       args.len, args.len == 1 ? "was" : "were");
                            }
                        } else if (str_eq_cstr(mname, "sleep_ms")) {
                            r->out->flags[id] |= RESOLVE_F_SLEEP_MS;
                            if (args.len != 1) {
                                REPORT(r, id, "'runtime.sleep_ms' takes 1 argument, but %" PRIu32 " %s given",
                                       args.len, args.len == 1 ? "was" : "were");
                            }
                        } else if (str_eq_cstr(mname, "now_ms")) {
                            r->out->flags[id] |= RESOLVE_F_NOW_MS;
                            if (args.len != 0) {
                                REPORT(r, id, "'runtime.now_ms' takes 0 arguments, but %" PRIu32 " %s given",
                                       args.len, args.len == 1 ? "was" : "were");
                            }
                        } else if (str_eq_cstr(mname, "map_make")) {
                            r->out->flags[id] |= RESOLVE_F_MAP_MAKE;
                            if (r->fn != nullptr && r->fn->fn != 0 &&
                                r->out->fn_index[r->fn->fn] < r->out->fns.len) {
                                r->out->fns.items[r->out->fn_index[r->fn->fn]].is_map_make = true;
                            }
                            if (args.len != 0) {
                                REPORT(r, id, "'runtime.map_make' takes 0 arguments, but %" PRIu32 " %s given",
                                       args.len, args.len == 1 ? "was" : "were");
                            }
                        } else if (str_eq_cstr(mname, "str_slice") ||
                                   str_eq_cstr(mname, "str_to_lower") ||
                                   str_eq_cstr(mname, "str_to_upper") ||
                                   str_eq_cstr(mname, "str_repeat") ||
                                   str_eq_cstr(mname, "str_join") ||
                                   str_eq_cstr(mname, "str_parse_int") ||
                                   str_eq_cstr(mname, "str_parse_float")) {
                            r->out->flags[id] |= RESOLVE_F_STR_INTRINSIC;
                            uint32_t want = str_eq_cstr(mname, "str_slice") ? 3u
                                            : (str_eq_cstr(mname, "str_repeat") ||
                                               str_eq_cstr(mname, "str_join"))
                                                ? 2u
                                                : 1u;
                            if (args.len != want) {
                                REPORT(r, id, "'runtime.%.*s' takes %" PRIu32 " argument%s, but %" PRIu32 " %s given",
                                       STR_ARG(mname), want, want == 1 ? "" : "s", args.len,
                                       args.len == 1 ? "was" : "were");
                            }
                        } else if (rtcall_find(mname) != RTCALL_NONE) {
                            r->out->flags[id] |= RESOLVE_F_RTCALL;
                            uint32_t want = rtcall_get(rtcall_find(mname))->nargs;
                            if (args.len != want) {
                                REPORT(r, id, "'runtime.%.*s' takes %" PRIu32 " argument%s, but %" PRIu32 " %s given",
                                       STR_ARG(mname), want, want == 1 ? "" : "s", args.len,
                                       args.len == 1 ? "was" : "were");
                            }
                        } else {
                            REPORT(r, callee->b, "module 'runtime' has no function '%.*s'",
                                   STR_ARG(mname));
                        }
                        for (uint32_t i = 0; i < args.len; i++) {
                            sc_resolve_expr(r, args.items[i]);
                        }
                        break;
                    }
                    void *raw = nullptr;
                    if (tmod < r->mods->modules.len && r->mod_exports != nullptr &&
                        map_lookup(&r->mod_exports[tmod], mname, &raw) && raw != nullptr) {
                        const mod_export_t *exp = raw;
                        if (exp->is_shape) {
                            REPORT(r, node->a, "'%.*s.%.*s' is a shape, not a function",
                                   STR_ARG(bname), STR_ARG(mname));
                        } else {
                            r->out->symbol_of[node->a] = exp->sym;
                            r->out->flags[node->a] |= RESOLVE_F_MOD_REF;
                        }
                    } else {
                        REPORT(r, callee->b, "module '%.*s' does not export '%.*s'",
                               STR_ARG(bname), STR_ARG(mname));
                    }
                    for (uint32_t i = 0; i < args.len; i++) {
                        sc_resolve_expr(r, args.items[i]);
                    }
                    break;
                }
            }
        }
        sc_resolve_expr(r, node->a);
        for (uint32_t i = 0; i < args.len; i++) {
            sc_resolve_expr(r, args.items[i]);
        }
        break;
    }
    default:
        if (node->kind == AST_ERROR) {
            r->out->has_errors = true;
        }
        break;
    }
    sc_leave(r);
}

