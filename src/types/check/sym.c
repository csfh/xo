/*
 * types/check/sym.c - Checker helpers, symbol/constant lookup, operator
 * classification, and pending literal typing.
 */

#include "types/check/internal.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "modules/loader.h"

void ck_set_oom(checker_t *k) {
    k->c->oom = true;
}

/* A type name for a message; `buf` must hold 32 bytes. */
const char *ck_tname(const checker_t *k, type_id_t type, char buf[32]) {
    return type_name(&k->c->types, type, buf, 32);
}

/* The resolve record of `inst`'s function. */
const fn_info_t *ck_inst_info(const checker_t *k, const fn_instance_t *inst) {
    return &k->c->names.fns.items[inst->fn_info];
}

/* True when the instance is `<main>`. */
bool ck_is_main(const fn_instance_t *inst) {
    return inst->key.fn.node == 0;
}

/* Allocates `count` uint32_t entries, or returns NULL. `count` may be 0. */
uint32_t *ck_alloc_u32(arena_t *arena, size_t count) {
    if (count > SIZE_MAX / sizeof(uint32_t)) {
        return nullptr;
    }
    return arena_alloc(arena, count == 0 ? 1 : count * sizeof(uint32_t));
}

/* Fills `count` entries of `items` with `value`. */
void ck_fill_u32(uint32_t *items, size_t count, uint32_t value) {
    for (size_t i = 0; i < count; i++) {
        items[i] = value;
    }
}

/* Notes that the current check observed TYPE_UNKNOWN. */
void ck_saw_unknown(checker_t *k) {
    k->inst->saw_unknown = true;
}

/* Records `type` for `node` in the current instance, when the node is covered. */
void ck_set_type(checker_t *k, node_id_t node, type_id_t type) {
    fn_instance_t *inst = k->inst;
    if (node >= inst->lo && node - inst->lo < inst->count) {
        inst->types[node - inst->lo] = type;
    }
}

/* The type that the active instance gave a node. */
static type_id_t type_of_node(const checker_t *k, node_id_t node) {
    const fn_instance_t *inst = k->inst;
    return node >= inst->lo && node - inst->lo < inst->count ? inst->types[node - inst->lo]
                                                             : TYPE_NONE;
}

/*
 * Enters one level of recursion at `id`. Returns false, reporting once,
 * at CHECK_MAX_DEPTH. Pair a true return with ck_leave().
 */
bool ck_enter(checker_t *k, node_id_t id) {
    if (k->depth >= CHECK_MAX_DEPTH) {
        if (!k->depth_reported) {
            REPORT_PERSIST(k, k->inst, id, "calls nest too deeply to check");
            k->depth_reported = true;
        }
        return false;
    }
    k->depth++;
    return true;
}

void ck_leave(checker_t *k) {
    k->depth--;
}

/*
 * A name for instance messages: `'fib'`, `the script`, or `this function`.
 * A name is copied into the arena, so a long one is never cut.
 */
const char *ck_fn_label(checker_t *k, const fn_instance_t *inst) {
    const fn_info_t *info = ck_inst_info(k, inst);
    if (ck_is_main(inst)) {
        return "the script";
    }
    if (info->name.len == 0) {
        return info->is_task ? "this task" : "this function";
    }
    char *label = arena_alloc(k->c->arena, info->name.len + 3);
    if (label == nullptr) {
        ck_set_oom(k);
        return "this function";
    }
    label[0] = '\'';
    memcpy(label + 1, info->name.ptr, info->name.len);
    label[info->name.len + 1] = '\'';
    label[info->name.len + 2] = '\0';
    return label;
}


/*
 * The first node of `id` that takes a run to work out although the resolver
 * let it pass as constant, or NODE_NONE: the length of a text, or two texts
 * joined. The active instance has checked `id`.
 */
node_id_t ck_non_constant(const checker_t *k, node_id_t id) {
    const ast_node_t *node = ast_get(k->c->ast, id);
    if (node == nullptr) {
        return NODE_NONE;
    }
    switch (node->kind) {
    case AST_GROUP:
    case AST_UNARY:
        return ck_non_constant(k, node->a);
    case AST_CAST:
    case AST_OBJ_FIELD:
    case AST_NAMED_STRUCT:
        return ck_non_constant(k, node->b);
    case AST_FIELD: {
        node_id_t bad = ck_non_constant(k, node->a);
        return bad == NODE_NONE && type_is_str_like(type_of_node(k, node->a)) ? id : bad;
    }
    case AST_BINARY: {
        node_id_t bad = ck_non_constant(k, node->a);
        if (bad == NODE_NONE) {
            bad = ck_non_constant(k, node->b);
        }
        /* One that cannot be joined has no type, and was reported. */
        return bad == NODE_NONE && node->op == TOK_PLUS && type_is_str_like(type_of_node(k, id))
                   ? id
                   : bad;
    }
    case AST_OBJECT: {
        node_list_t fields = ast_kids(k->c->ast, id);
        for (uint32_t i = 0; i < fields.len; i++) {
            node_id_t bad = ck_non_constant(k, fields.items[i]);
            if (bad != NODE_NONE) {
                return bad;
            }
        }
        return NODE_NONE;
    }
    default:
        return NODE_NONE;
    }
}

/* Reports the `#` bind item `item`, just checked, if its value takes a run. */
void ck_check_constant(checker_t *k, node_id_t item) {
    const ast_node_t *node = ast_get(k->c->ast, item);
    if ((k->c->names.flags[item] & RESOLVE_F_CONSTANT) == 0) {
        return; /* reported by the resolver */
    }
    node_id_t bad = ck_non_constant(k, node->b);
    if (bad != NODE_NONE) {
        REPORT(k, bad, NOT_CONSTANT_FMT, STR_ARG(ast_node_text(k->c->ast, node->a)));
    }
}

/*
 * The type of the `#` constant `symbol`, whose bind item passed the
 * constant rules (RESOLVE_F_CONSTANT). Such a value is built only from
 * literals, other constants, and operators over them, so its type is the
 * same wherever it is read. It is computed once, on the first read, by
 * checking the value in the scratch instance, whose diagnostics are
 * dropped: the instance that runs the binding checks it again and reports
 * them. A read therefore never depends on how far the code around the
 * binding has been checked, and a function can read a constant whose
 * binding comes after the function's first call.
 */
type_id_t ck_constant_type(checker_t *k, symbol_id_t symbol) {
    check_t *c = k->c;
    const ast_t *saved_ast = c->ast;
    symbol_id_t *saved_sym = c->names.symbol_of;
    shape_id_t *saved_shape = c->names.shape_of;
    uint32_t *saved_mem = c->names.member_of;
    uint32_t *saved_scope = c->names.scope_of;
    interp_info_t **saved_interp = c->names.interp_of;
    uint16_t *saved_flags = c->names.flags;
    bool saved_in_hole = k->in_hole;
    if (saved_in_hole) {
        c->ast = k->main_ast;
        c->names.symbol_of = k->main_symbol_of;
        c->names.shape_of = k->main_shape_of;
        c->names.member_of = k->main_member_of;
        c->names.scope_of = k->main_scope_of;
        c->names.interp_of = k->main_interp_of;
        c->names.flags = k->main_flags;
        k->in_hole = false;
    }
    type_id_t res_type = TYPE_ERROR;
    if (!ck_ensure_scratch(k)) {
        goto restore;
    }
    if (k->const_types == nullptr) {
        type_id_t *const_types = ck_alloc_u32(c->arena, c->names.symbols.len);
        if (const_types == nullptr) {
            ck_set_oom(k);
            goto restore;
        }
        ck_fill_u32(const_types, c->names.symbols.len, TYPE_NONE);
        k->const_types = const_types;
    }
    type_id_t known = k->const_types[symbol];
    if (known == TYPE_UNKNOWN) {
        /* Reading itself: the resolver rules this out ("used before its definition"). */
        goto restore;
    }
    if (known != TYPE_NONE) {
        res_type = known;
        goto restore;
    }
    k->const_types[symbol] = TYPE_UNKNOWN;
    const ast_node_t *item = ast_get(c->ast, c->names.symbols.items[symbol].decl);
    fn_instance_t *outer = k->inst;
    bool enter_scratch = outer != k->scratch;
    uint32_t saved_depth = k->depth;
    if (enter_scratch) {
        /* Caller call-chain depth must not poison a constant's cached type;
         * nested constant chains still share depth and stay bounded. */
        k->depth = 0;
    }
    k->inst = k->scratch;
    type_id_t type = ck_check_expr(k, item->b);
    ck_check_constant(k, c->names.symbols.items[symbol].decl);
    /* Keep constant diagnostics in persist so an error in an unreachable `#`
     * read by a reachable pre-declared function is never swallowed;
     * merge_diags() deduplicates if the binding itself is also checked. */
    for (size_t i = 0; i < k->scratch->diags.len && !c->oom; i++) {
        if (!array_push(c->arena, &k->persist, k->scratch->diags.items[i]) ||
            !array_push(c->arena, &k->persist_from, INSTANCE_NONE)) {
            ck_set_oom(k);
        }
    }
    k->scratch->diags.len = 0;
    k->inst = outer;
    if (enter_scratch) {
        k->depth = saved_depth;
    }
    if (type == TYPE_UNKNOWN) {
        ck_saw_unknown(k);
        res_type = TYPE_UNKNOWN;
        goto restore;
    }
    if (type_is_sentinel(type)) {
        type = TYPE_ERROR;
    }
    k->const_types[symbol] = type;
    res_type = type;
restore:
    if (saved_in_hole) {
        c->ast = saved_ast;
        c->names.symbol_of = saved_sym;
        c->names.shape_of = saved_shape;
        c->names.member_of = saved_mem;
        c->names.scope_of = saved_scope;
        c->names.interp_of = saved_interp;
        c->names.flags = saved_flags;
        k->in_hole = true;
    }
    return res_type;
}

/*
 * The type of `symbol` as read by the current instance. A pre-declared
 * function (`$ name = (...) { ... }`, in any block) is always ready: its
 * value is its literal, so its type is known before its block runs, from
 * any function that can see it. A `#` constant's type comes from
 * ck_constant_type(). Anything else is read from the instance's own frame:
 * functions are closed, so the resolver binds no other use.
 */
type_id_t ck_symbol_type(checker_t *k, symbol_id_t symbol) {
    if (symbol == SYMBOL_NONE) {
        return TYPE_ERROR;
    }
    const symbol_t *sym = &k->c->names.symbols.items[symbol];
    if (sym->fn_value != NODE_NONE) {
        type_id_t type = type_fn(&k->c->types, sym->fn_value);
        if (type == TYPE_NONE) {
            ck_set_oom(k);
            return TYPE_ERROR;
        }
        return type;
    }
    const uint16_t *flags = k->in_hole ? k->main_flags : k->c->names.flags;
    if (sym->kind == BIND_HASH && (flags[sym->decl] & RESOLVE_F_CONSTANT) != 0) {
        return ck_constant_type(k, symbol);
    }
    if (sym->fn != k->inst->key.fn.node) {
        /* A rejected `#` constant of an outer function: reported at its binding. */
        return TYPE_ERROR;
    }
    for (size_t i = k->narrow_stack.len; i-- > 0;) {
        if (k->narrow_stack.items[i].sym == symbol) {
            return k->narrow_stack.items[i].type;
        }
    }
    type_id_t type = k->inst->slot_types[sym->slot.index];
    if (type == TYPE_NONE) {
        return TYPE_ERROR;
    }
    if (type == TYPE_UNKNOWN) {
        ck_saw_unknown(k);
    }
    return type;
}


/* Operand rules of a binary operator. */
op_class_t ck_binary_class(token_kind_t op) {
    switch (op) {
    case TOK_PLUS:
    case TOK_MINUS:
    case TOK_STAR:
    case TOK_SLASH:
        return OPS_ARITH;
    case TOK_PERCENT:
    case TOK_AMP:
    case TOK_PIPE:
    case TOK_CARET:
    case TOK_LT_LT:
    case TOK_GT_GT:
        return OPS_INT;
    case TOK_AMP_AMP:
    case TOK_PIPE_PIPE:
        return OPS_LOGIC;
    case TOK_LT:
    case TOK_LT_EQ:
    case TOK_GT:
    case TOK_GT_EQ:
        return OPS_ORDER;
    case TOK_EQ_EQ:
    case TOK_BANG_EQ:
    case TOK_EQ_EQ_EQ:
    case TOK_BANG_EQ_EQ:
        return OPS_EQUALITY;
    default:
        return OPS_EQUALITY;
    }
}

/* True when operand type `type` is allowed for class `cls`. */
/* True when a value of `ty` can be printed or interpolated into a string. */
bool ck_is_printable_type(const type_table_t *types, type_id_t ty) {
    if (ty == TYPE_UNIT || ty == TYPE_NONE || type_is_sentinel(ty)) {
        return false;
    }
    const type_t *t = type_get(types, ty);
    if (t == nullptr || t->kind == TYPE_KIND_FN || t->kind == TYPE_KIND_CLOSURE ||
        t->kind == TYPE_KIND_FN_PENDING || t->kind == TYPE_KIND_TASK ||
        t->kind == TYPE_KIND_NEVER) {
        return false;
    }
    if (t->kind == TYPE_KIND_LIST) {
        return ck_is_printable_type(types, t->elem_type);
    }
    if (t->kind == TYPE_KIND_MAP_PENDING) {
        return true;
    }
    if (t->kind == TYPE_KIND_MAP) {
        const map_sig_t *ms = type_map_sig(types, ty);
        return ms != nullptr && ck_is_printable_type(types, ms->key) &&
               ck_is_printable_type(types, ms->val);
    }
    if (t->kind == TYPE_KIND_TUPLE) {
        const tuple_sig_t *ts = type_tuple_sig(types, ty);
        if (ts == nullptr) {
            return false;
        }
        for (uint32_t i = 0; i < ts->nelems; i++) {
            if (!ck_is_printable_type(types, ts->elems[i])) {
                return false;
            }
        }
        return true;
    }
    if (t->kind == TYPE_KIND_OPTION) {
        return t->elem_type == TYPE_UNIT || ck_is_printable_type(types, t->elem_type);
    }
    if (t->kind == TYPE_KIND_RESULT) {
        const result_sig_t *rs = type_result_sig(types, ty);
        if (rs == nullptr) {
            return false;
        }
        bool ok_ok = rs->ok == TYPE_UNIT || ck_is_printable_type(types, rs->ok);
        bool err_ok = rs->err == TYPE_UNIT || ck_is_printable_type(types, rs->err);
        return ok_ok && err_ok;
    }
    if (t->kind == TYPE_KIND_UNION) {
        const union_sig_t *us = type_union_sig(types, ty);
        if (us == nullptr) {
            return false;
        }
        for (uint32_t i = 0; i < us->nvariants; i++) {
            if (us->variants[i] != TYPE_UNIT && !ck_is_printable_type(types, us->variants[i])) {
                return false;
            }
        }
        return true;
    }
    return true;
}

static bool sum_eq_rec(const checker_t *k, type_id_t ty, uint32_t depth) {
    if (depth > 64) {
        return false;
    }
    if (ty == TYPE_UNKNOWN) {
        return true;
    }
    const type_table_t *types = &k->c->types;
    if (ty == TYPE_UNIT || type_is_primitive(ty) || type_is_str_like(ty) ||
        ty == TYPE_DURATION) {
        return true;
    }
    if (type_is_list(types, ty)) {
        return sum_eq_rec(k, type_list_elem(types, ty), depth + 1);
    }
    if (type_is_map_pending(types, ty)) {
        type_id_t mk = TYPE_NONE;
        type_id_t mv = TYPE_NONE;
        if (!ck_map_query_kv(k, ty, &mk, &mv)) {
            return false;
        }
        return (mk == TYPE_NONE || sum_eq_rec(k, mk, depth + 1)) &&
               (mv == TYPE_NONE || sum_eq_rec(k, mv, depth + 1));
    }
    if (type_is_map(types, ty)) {
        const map_sig_t *ms = type_map_sig(types, ty);
        return ms != nullptr && sum_eq_rec(k, ms->key, depth + 1) &&
               sum_eq_rec(k, ms->val, depth + 1);
    }
    if (type_is_tuple(types, ty)) {
        const tuple_sig_t *ts = type_tuple_sig(types, ty);
        if (ts == nullptr) {
            return false;
        }
        for (uint32_t i = 0; i < ts->nelems; i++) {
            if (!sum_eq_rec(k, ts->elems[i], depth + 1)) {
                return false;
            }
        }
        return true;
    }
    if (type_is_option(types, ty)) {
        return sum_eq_rec(k, type_option_elem(types, ty), depth + 1);
    }
    if (type_is_result(types, ty)) {
        const result_sig_t *rs = type_result_sig(types, ty);
        return rs != nullptr && sum_eq_rec(k, rs->ok, depth + 1) &&
               sum_eq_rec(k, rs->err, depth + 1);
    }
    if (type_is_union(types, ty)) {
        const union_sig_t *us = type_union_sig(types, ty);
        if (us == nullptr) {
            return false;
        }
        for (uint32_t i = 0; i < us->nvariants; i++) {
            if (!sum_eq_rec(k, us->variants[i], depth + 1)) {
                return false;
            }
        }
        return true;
    }
    if (type_is_shape(types, ty)) {
        shape_id_t sid = type_shape_id(types, ty);
        if (sid >= k->c->names.shapes.len || k->c->shape_field_types == nullptr) {
            return false;
        }
        const shape_info_t *sh = &k->c->names.shapes.items[sid];
        for (uint32_t f = 0; f < sh->nfields; f++) {
            if (!sum_eq_rec(k, k->c->shape_field_types[sid][f], depth + 1)) {
                return false;
            }
        }
        return true;
    }
    return false;
}

bool ck_sum_supports_eq(const checker_t *k, type_id_t ty) {
    return sum_eq_rec(k, ty, 0);
}

static bool is_shape_or_shape_union(const checker_t *k, type_id_t ty) {
    const type_table_t *types = &k->c->types;
    if (type_is_shape(types, ty)) {
        shape_id_t sid = type_shape_id(types, ty);
        return sid < k->c->names.shapes.len && !k->c->names.shapes.items[sid].is_anon;
    }
    if (!type_is_union(types, ty)) {
        return false;
    }
    const union_sig_t *us = type_union_sig(types, ty);
    if (us == nullptr) {
        return false;
    }
    for (uint32_t i = 0; i < us->nvariants; i++) {
        if (!type_is_shape(types, us->variants[i])) {
            return false;
        }
        shape_id_t sid = type_shape_id(types, us->variants[i]);
        if (sid >= k->c->names.shapes.len || k->c->names.shapes.items[sid].is_anon) {
            return false;
        }
    }
    return true;
}

/* Unifies two shape or shape-union types into their canonical flattened union type. */
type_id_t ck_unify_shape_types(checker_t *k, type_id_t a, type_id_t b) {
    if (a == b) {
        return a;
    }
    if (!is_shape_or_shape_union(k, a) || !is_shape_or_shape_union(k, b)) {
        return TYPE_NONE;
    }
    type_id_t pair[2] = {a, b};
    type_id_t u = type_union(&k->c->types, pair, 2);
    if (u == TYPE_NONE) {
        ck_set_oom(k);
        return TYPE_ERROR;
    }
    return u;
}

/* True when a list type supports deep equality (rejects lists of task handles). */
bool ck_list_supports_eq(const type_table_t *types, type_id_t ty) {
    while (type_is_list(types, ty)) {
        ty = type_list_elem(types, ty);
    }
    return !type_is_task(types, ty);
}

bool ck_class_accepts(const type_table_t *types, op_class_t cls, type_id_t type) {
    switch (cls) {
    case OPS_ARITH:
        return type_is_numeric(type);
    case OPS_ORDER:
        return type_is_numeric(type) || type_is_str_like(type) || type == TYPE_DURATION;
    case OPS_INT:
        return type_is_int(type);
    case OPS_LOGIC:
        return type == TYPE_BOOL;
    case OPS_EQUALITY:
        return type_is_primitive(type) || type_is_str_like(type) || type == TYPE_DURATION ||
               type_is_list(types, type) || ck_is_map_like(types, type) ||
               type_is_tuple(types, type) || type_is_sum(types, type) ||
               type_is_shape(types, type);
    }
    return false;
}

/* What class `cls` needs, for messages. */
const char *ck_class_needs(op_class_t cls) {
    switch (cls) {
    case OPS_ARITH:
    case OPS_ORDER:
        return "numeric operands";
    case OPS_INT:
        return "integer operands";
    case OPS_LOGIC:
        return "bool operands";
    case OPS_EQUALITY:
        return "integer, float, bool, or str operands";
    }
    return "other operands";
}

/* The operator token's text of binary or unary node `node`. */
str_t ck_op_text(const checker_t *k, const ast_node_t *node) {
    return ast_token_text(k->c->ast, node->aux_token);
}

/*
 * The untagged integer literal that expression `id` is, through any
 * parentheses and unary minuses (`1`, `-1`, `(-(2))`), or NODE_NONE. Such a
 * literal adopts the integer type its context gives it; see "Literals" in
 * types/check.h. A node the checker does not ck_enter(too deep, unsupported)
 * ends the search with NODE_NONE.
 */
node_id_t ck_int_literal(const checker_t *k, node_id_t id) {
    const ast_t *ast = k->c->ast;
    for (;;) {
        const ast_node_t *node = ast_get(ast, id);
        if (node == nullptr ||
            (k->c->names.flags[id] & (RESOLVE_F_TOO_DEEP | RESOLVE_F_REJECTED)) != 0 ||
            resolve_unsupported(ast, id) != nullptr) {
            return NODE_NONE;
        }
        if (node->kind == AST_GROUP || (node->kind == AST_UNARY && node->op == TOK_MINUS)) {
            id = node->a;
            continue;
        }
        return type_is_int_literal(ast, id) ? id : NODE_NONE;
    }
}

/*
 * The literal at the bottom of expression `id` (ck_int_literal() found one),
 * in `*negated` whether a minus applies to it directly, which makes it part
 * of the literal's value as in the resolve pass (`-128`; in `-(128)` and
 * `- -128` the outer minus negates a value at run time), and in `*minus`
 * the outermost minus (NODE_NONE without any). Sets `*reported` when the
 * resolve pass reported the literal itself: malformed, or out of range for
 * every type.
 */
static node_id_t literal_chain(const checker_t *k, node_id_t id, bool *negated, node_id_t *minus,
                               bool *reported) {
    const ast_t *ast = k->c->ast;
    bool direct = false;
    *negated = false;
    *minus = NODE_NONE;
    node_id_t at = id;
    for (const ast_node_t *node = ast_get(ast, at); node->kind != AST_NUMBER;
         node = ast_get(ast, at)) {
        direct = node->kind == AST_UNARY;
        if (direct) {
            *minus = *minus == NODE_NONE ? at : *minus;
        }
        at = node->a;
    }
    *negated = direct;
    type_id_t own = TYPE_ERROR;
    *reported = type_check_literal(ast, at, direct, &own) != LITERAL_OK &&
                !type_literal_range_deferred(ast, at, direct);
    return at;
}

/* Records `type` for every node from `id` down to the literal `at`. */
static void set_chain_type(checker_t *k, node_id_t id, node_id_t at, type_id_t type) {
    for (node_id_t node = id;; node = ast_get(k->c->ast, node)->a) {
        ck_set_type(k, node, type);
        if (node == at) {
            break;
        }
    }
}

/*
 * Types the untagged integer literal expression `id` i64 for now, without
 * reporting anything, when what it stands next to is TYPE_UNKNOWN or
 * TYPE_ERROR, so the type it adopts is not known. For TYPE_UNKNOWN the
 * caller has noted ck_saw_unknown(), so the instance is checked again once it
 * is; next to TYPE_ERROR the error was reported and nothing more is. The
 * result is TYPE_ERROR when the resolve pass reported the literal itself.
 */
type_id_t ck_literal_pending(checker_t *k, node_id_t id) {
    bool negated = false;
    bool reported = false;
    node_id_t minus = NODE_NONE;
    node_id_t at = literal_chain(k, id, &negated, &minus, &reported);
    type_id_t type = reported ? TYPE_ERROR : TYPE_I64;
    set_chain_type(k, id, at, type);
    return type;
}

/*
 * Checks expression `id`, for which ck_int_literal() found an untagged integer
 * literal, as integer type `type`: the value, with a minus directly on it
 * (see literal_chain()), must fit, and any minus needs a signed type.
 * Records `type` (or
 * TYPE_ERROR) for every node from `id` down to the literal and returns it.
 * A literal the resolve pass already reported is TYPE_ERROR silently.
 */
type_id_t ck_check_literal_as(checker_t *k, node_id_t id, type_id_t type) {
    const ast_t *ast = k->c->ast;
    bool negated = false;
    bool reported = false;
    node_id_t minus = NODE_NONE;
    node_id_t at = literal_chain(k, id, &negated, &minus, &reported);
    char a[32];
    type_id_t result = type;
    if (reported) {
        result = TYPE_ERROR;
    } else if (minus != NODE_NONE && type_is_unsigned_int(type)) {
        REPORT(k, minus, "cannot negate a value of unsigned type %s", ck_tname(k, type, a));
        result = TYPE_ERROR;
    } else if (type_check_literal_as(ast, at, negated, type) != LITERAL_OK) {
        str_t text = ast_node_text(ast, at);
        REPORT(k, at, "literal '%s%.*s' is out of range for %s", negated ? "-" : "", STR_ARG(text),
               ck_tname(k, type, a));
        result = TYPE_ERROR;
    }
    set_chain_type(k, id, at, result);
    return result;
}


/* True when `id` is an empty list literal `[]`. */
bool ck_is_empty_list(const checker_t *k, node_id_t id) {
    const ast_node_t *n = ast_get(k->c->ast, id);
    return n != nullptr && n->kind == AST_LIST && ast_kids(k->c->ast, id).len == 0;
}

