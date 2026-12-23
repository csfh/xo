/*
 * types/check/closure.c - Capture type collection, TYPE_KIND_FN ->
 * TYPE_KIND_CLOSURE coercion, and pending callable unification groups.
 */

#include "types/check/internal.h"

#include <inttypes.h>
#include <string.h>

static bool same_types(const type_id_t *a, const type_id_t *b, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        if (a[i] != b[i]) {
            return false;
        }
    }
    return true;
}

static uint32_t fn_nparams(const checker_t *k, node_id_t fn_node) {
    uint32_t fi = k->c->names.fn_index[fn_node];
    if (fi == UINT32_MAX) {
        return 0;
    }
    return k->c->names.fns.items[fi].nparams;
}

bool ck_fn_has_captures(const checker_t *k, node_id_t fn_node) {
    /* Function node ids always index the main AST, even while checking an interpolation hole. */
    const ast_t *main_ast = k->in_hole ? k->main_ast : k->c->ast;
    if (fn_node == NODE_NONE || main_ast == nullptr || fn_node >= main_ast->nodes.len) {
        return false;
    }
    uint32_t fi = k->c->names.fn_index[fn_node];
    if (fi == UINT32_MAX) {
        return false;
    }
    return k->c->names.fns.items[fi].captures.len > 0;
}

bool ck_is_callable_type(const type_table_t *types, type_id_t ty) {
    const type_t *t = type_get(types, ty);
    if (t == nullptr) {
        return false;
    }
    return t->kind == TYPE_KIND_FN || t->kind == TYPE_KIND_CLOSURE ||
           t->kind == TYPE_KIND_FN_PENDING;
}

typedef struct map_group_t {
    instance_id_t owner_inst;
    node_id_t call_at;
    type_id_t self_type;
    type_id_t key_type;
    type_id_t val_type;
    type_id_t resolved_map;
    node_id_t key_needed_at;
    node_id_t val_needed_at;
    uint32_t merged_into;
    bool has_error;
} map_group_t;

static uint32_t map_group_root(const checker_t *k, uint32_t gid) {
    while ((size_t)gid < k->map_groups_len &&
           k->map_groups_items[gid].merged_into != UINT32_MAX) {
        gid = k->map_groups_items[gid].merged_into;
    }
    return gid;
}

bool ck_is_map_like(const type_table_t *types, type_id_t ty) {
    return type_is_map(types, ty) || type_is_map_pending(types, ty);
}

bool ck_is_valid_map_key(const type_table_t *types, type_id_t ty, uint32_t depth) {
    if (depth > 32) {
        return false;
    }
    if (type_is_int(ty) || ty == TYPE_BOOL || type_is_str_like(ty) || ty == TYPE_DURATION) {
        return true;
    }
    if (type_is_tuple(types, ty)) {
        const tuple_sig_t *ts = type_tuple_sig(types, ty);
        if (ts == nullptr || ts->nelems < 2) {
            return false;
        }
        for (uint32_t i = 0; i < ts->nelems; i++) {
            if (!ck_is_valid_map_key(types, ts->elems[i], depth + 1)) {
                return false;
            }
        }
        return true;
    }
    if (type_is_union(types, ty)) {
        const union_sig_t *us = type_union_sig(types, ty);
        if (us == nullptr || us->nvariants == 0) {
            return false;
        }
        for (uint32_t i = 0; i < us->nvariants; i++) {
            if (!ck_is_valid_map_key(types, us->variants[i], depth + 1)) {
                return false;
            }
        }
        return true;
    }
    return false;
}

static uint32_t group_root(const checker_t *k, uint32_t gid) {
    while (gid < k->fn_groups.len && k->fn_groups.items[gid].merged_into != UINT32_MAX) {
        gid = k->fn_groups.items[gid].merged_into;
    }
    return gid;
}

static bool type_has_pending_rec(const type_table_t *types, type_id_t ty, uint32_t depth) {
    if (depth > 32) {
        return false;
    }
    const type_t *t = type_get(types, ty);
    if (t == nullptr) {
        return false;
    }
    switch (t->kind) {
    case TYPE_KIND_FN_PENDING:
    case TYPE_KIND_MAP_PENDING:
        return true;
    case TYPE_KIND_MAP: {
        const map_sig_t *ms = type_map_sig(types, ty);
        return ms != nullptr && (type_has_pending_rec(types, ms->key, depth + 1) ||
                                 type_has_pending_rec(types, ms->val, depth + 1));
    }
    case TYPE_KIND_LIST:
    case TYPE_KIND_OPTION:
        return type_has_pending_rec(types, t->elem_type, depth + 1);
    case TYPE_KIND_TUPLE: {
        const tuple_sig_t *ts = type_tuple_sig(types, ty);
        if (ts == nullptr) {
            return false;
        }
        for (uint32_t i = 0; i < ts->nelems; i++) {
            if (type_has_pending_rec(types, ts->elems[i], depth + 1)) {
                return true;
            }
        }
        return false;
    }
    case TYPE_KIND_RESULT: {
        const result_sig_t *rs = type_result_sig(types, ty);
        return rs != nullptr && (type_has_pending_rec(types, rs->ok, depth + 1) ||
                                 type_has_pending_rec(types, rs->err, depth + 1));
    }
    case TYPE_KIND_TASK: {
        const task_sig_t *ts = type_task_sig(types, ty);
        return ts != nullptr && (type_has_pending_rec(types, ts->ok, depth + 1) ||
                                 type_has_pending_rec(types, ts->err, depth + 1));
    }
    case TYPE_KIND_UNION: {
        const union_sig_t *us = type_union_sig(types, ty);
        if (us == nullptr) {
            return false;
        }
        for (uint32_t i = 0; i < us->nvariants; i++) {
            if (type_has_pending_rec(types, us->variants[i], depth + 1)) {
                return true;
            }
        }
        return false;
    }
    case TYPE_KIND_CLOSURE: {
        const closure_sig_t *cs = type_closure_sig(types, ty);
        if (cs == nullptr) {
            return false;
        }
        for (uint32_t i = 0; i < cs->nparams; i++) {
            if (type_has_pending_rec(types, cs->params[i], depth + 1)) {
                return true;
            }
        }
        return type_has_pending_rec(types, cs->ret, depth + 1);
    }
    default:
        return false;
    }
}

bool ck_type_has_pending(const type_table_t *types, type_id_t ty) {
    return type_has_pending_rec(types, ty, 0);
}

/*
 * Unwraps a resolved `TYPE_KIND_FN_PENDING` (or compound type containing one)
 * to its concrete `TYPE_KIND_CLOSURE`. Unresolved pending types are returned as-is.
 * While type-checking (`!finalizing`), groups with `has_error` stay pending so
 * re-checks do not emit secondary signature diagnostics after the first mismatch.
 */
static type_id_t unwrap_pending_rec(checker_t *k, type_id_t ty, bool finalizing, uint32_t depth);

static type_id_t finalize_one_map_group(checker_t *k, uint32_t gid, uint32_t depth) {
    if (depth > 32 || (size_t)gid >= k->map_groups_len) {
        return TYPE_ERROR;
    }
    map_group_t *g = &k->map_groups_items[gid];
    if (g->merged_into != UINT32_MAX) {
        return finalize_one_map_group(k, map_group_root(k, gid), depth + 1);
    }
    if (g->has_error) {
        return TYPE_ERROR;
    }
    if (g->resolved_map != TYPE_NONE) {
        return g->resolved_map;
    }
    if (g->key_type != TYPE_NONE) {
        g->key_type = unwrap_pending_rec(k, g->key_type, true, depth + 1);
        if (g->key_type == TYPE_ERROR) {
            g->has_error = true;
            return TYPE_ERROR;
        }
    }
    if (g->val_type != TYPE_NONE) {
        g->val_type = unwrap_pending_rec(k, g->val_type, true, depth + 1);
        if (g->val_type == TYPE_ERROR) {
            g->has_error = true;
            return TYPE_ERROR;
        }
    }
    const fn_instance_t *owner = g->owner_inst < k->c->instances.len
                                     ? k->c->instances.items[g->owner_inst]
                                     : nullptr;
    if (g->val_needed_at != NODE_NONE && g->val_type == TYPE_NONE) {
        REPORT_PERSIST(k, owner, g->val_needed_at,
                       "cannot infer value type of empty map");
        g->has_error = true;
        return TYPE_ERROR;
    }
    if (g->key_needed_at != NODE_NONE && g->key_type == TYPE_NONE) {
        REPORT_PERSIST(k, owner, g->key_needed_at,
                       "cannot infer key type of empty map");
        g->has_error = true;
        return TYPE_ERROR;
    }
    type_id_t fk = g->key_type != TYPE_NONE ? g->key_type : TYPE_I64;
    type_id_t fv = g->val_type != TYPE_NONE ? g->val_type : TYPE_I64;
    g->resolved_map = type_map(&k->c->types, fk, fv);
    if (g->resolved_map == TYPE_NONE) {
        ck_set_oom(k);
        g->has_error = true;
        return TYPE_ERROR;
    }
    return g->resolved_map;
}

static type_id_t unwrap_pending_rec(checker_t *k, type_id_t ty, bool finalizing, uint32_t depth) {
    if (depth > 32) {
        return ty;
    }
    const type_t *t = type_get(&k->c->types, ty);
    if (t == nullptr) {
        return ty;
    }
    if (t->kind == TYPE_KIND_FN_PENDING) {
        uint32_t gid = group_root(k, t->pending_id);
        if (gid < k->fn_groups.len) {
            const fn_group_t *g = &k->fn_groups.items[gid];
            if (g->resolved_closure != TYPE_NONE && (finalizing || !g->has_error)) {
                return g->resolved_closure;
            }
            if (g->has_error) {
                return g->resolved_closure != TYPE_NONE ? g->self_type : TYPE_ERROR;
            }
            return g->self_type;
        }
        return ty;
    }
    if (t->kind == TYPE_KIND_MAP_PENDING) {
        uint32_t gid = map_group_root(k, t->pending_id);
        if ((size_t)gid < k->map_groups_len) {
            if (finalizing) {
                return finalize_one_map_group(k, gid, depth + 1);
            }
            return k->map_groups_items[gid].self_type;
        }
        return ty;
    }
    if (t->kind == TYPE_KIND_MAP) {
        const map_sig_t *ms = type_map_sig(&k->c->types, ty);
        if (ms == nullptr) {
            return ty;
        }
        type_id_t nk = unwrap_pending_rec(k, ms->key, finalizing, depth + 1);
        type_id_t nv = unwrap_pending_rec(k, ms->val, finalizing, depth + 1);
        if (nk == TYPE_ERROR || nv == TYPE_ERROR) {
            return TYPE_ERROR;
        }
        if (nk != ms->key || nv != ms->val) {
            type_id_t mty = type_map(&k->c->types, nk, nv);
            if (mty == TYPE_NONE) {
                ck_set_oom(k);
                return TYPE_ERROR;
            }
            return mty;
        }
        return ty;
    }
    if (t->kind == TYPE_KIND_LIST) {
        type_id_t inner = unwrap_pending_rec(k, t->elem_type, finalizing, depth + 1);
        if (inner == TYPE_ERROR) {
            return TYPE_ERROR;
        }
        if (inner != t->elem_type) {
            type_id_t list_ty = type_list(&k->c->types, inner);
            if (list_ty == TYPE_NONE) {
                ck_set_oom(k);
                return TYPE_ERROR;
            }
            return list_ty;
        }
        return ty;
    }
    if (t->kind == TYPE_KIND_TUPLE) {
        const tuple_sig_t *ts = type_tuple_sig(&k->c->types, ty);
        if (ts == nullptr) {
            return ty;
        }
        bool changed = false;
        type_id_t *elems = arena_alloc(k->c->arena, ts->nelems * sizeof(type_id_t));
        if (elems == nullptr) {
            ck_set_oom(k);
            return TYPE_ERROR;
        }
        for (uint32_t i = 0; i < ts->nelems; i++) {
            type_id_t ne = unwrap_pending_rec(k, ts->elems[i], finalizing, depth + 1);
            if (ne == TYPE_ERROR) {
                return TYPE_ERROR;
            }
            if (ne != ts->elems[i]) {
                changed = true;
            }
            elems[i] = ne;
        }
        if (changed) {
            type_id_t tty = type_tuple(&k->c->types, elems, ts->nelems);
            if (tty == TYPE_NONE) {
                ck_set_oom(k);
                return TYPE_ERROR;
            }
            return tty;
        }
        return ty;
    }
    if (t->kind == TYPE_KIND_OPTION) {
        type_id_t inner = unwrap_pending_rec(k, t->elem_type, finalizing, depth + 1);
        if (inner == TYPE_ERROR) {
            return TYPE_ERROR;
        }
        if (inner != t->elem_type) {
            type_id_t opt_ty = type_option(&k->c->types, inner);
            if (opt_ty == TYPE_NONE) {
                ck_set_oom(k);
                return TYPE_ERROR;
            }
            return opt_ty;
        }
        return ty;
    }
    if (t->kind == TYPE_KIND_RESULT) {
        const result_sig_t *rs = type_result_sig(&k->c->types, ty);
        if (rs == nullptr) {
            return ty;
        }
        type_id_t ok_ty = rs->ok;
        type_id_t err_ty = rs->err;
        type_id_t new_ok = unwrap_pending_rec(k, ok_ty, finalizing, depth + 1);
        type_id_t new_err = unwrap_pending_rec(k, err_ty, finalizing, depth + 1);
        if (new_ok == TYPE_ERROR || new_err == TYPE_ERROR) {
            return TYPE_ERROR;
        }
        if (new_ok != ok_ty || new_err != err_ty) {
            type_id_t res_ty = type_result(&k->c->types, new_ok, new_err);
            if (res_ty == TYPE_NONE) {
                ck_set_oom(k);
                return TYPE_ERROR;
            }
            return res_ty;
        }
        return ty;
    }
    if (t->kind == TYPE_KIND_TASK) {
        const task_sig_t *ts = type_task_sig(&k->c->types, ty);
        if (ts == nullptr) {
            return ty;
        }
        type_id_t ok_ty = ts->ok;
        type_id_t err_ty = ts->err;
        type_id_t new_ok = unwrap_pending_rec(k, ok_ty, finalizing, depth + 1);
        type_id_t new_err = unwrap_pending_rec(k, err_ty, finalizing, depth + 1);
        if (new_ok == TYPE_ERROR || new_err == TYPE_ERROR) {
            return TYPE_ERROR;
        }
        if (new_ok != ok_ty || new_err != err_ty) {
            type_id_t task_ty = type_task(&k->c->types, new_ok, new_err);
            if (task_ty == TYPE_NONE) {
                ck_set_oom(k);
                return TYPE_ERROR;
            }
            return task_ty;
        }
        return ty;
    }
    if (t->kind == TYPE_KIND_UNION) {
        const union_sig_t *us = type_union_sig(&k->c->types, ty);
        if (us == nullptr || us->nvariants == 0) {
            return ty;
        }
        uint32_t nv = us->nvariants;
        type_id_t stack_buf[16];
        type_id_t *vars = nv <= 16 ? stack_buf : arena_alloc(k->c->arena, nv * sizeof(type_id_t));
        if (vars == nullptr) {
            ck_set_oom(k);
            return TYPE_ERROR;
        }
        bool changed = false;
        bool still_pending = false;
        for (uint32_t i = 0; i < nv; i++) {
            type_id_t orig = type_union_sig(&k->c->types, ty)->variants[i];
            type_id_t uw = unwrap_pending_rec(k, orig, finalizing, depth + 1);
            if (uw == TYPE_ERROR) {
                return TYPE_ERROR;
            }
            if (ck_type_has_pending(&k->c->types, uw)) {
                still_pending = true;
            }
            if (uw != orig) {
                changed = true;
            }
            vars[i] = uw;
        }
        if (changed && !still_pending) {
            type_id_t uni_ty = type_union(&k->c->types, vars, nv);
            if (uni_ty == TYPE_NONE) {
                ck_set_oom(k);
                return TYPE_ERROR;
            }
            return uni_ty;
        }
        return ty;
    }
    if (t->kind == TYPE_KIND_CLOSURE) {
        const closure_sig_t *cs = type_closure_sig(&k->c->types, ty);
        if (cs == nullptr) {
            return ty;
        }
        uint32_t np = cs->nparams;
        type_id_t stack_buf[16];
        type_id_t *params = np <= 16 ? stack_buf : arena_alloc(k->c->arena, np * sizeof(type_id_t));
        if (np > 0 && params == nullptr) {
            ck_set_oom(k);
            return TYPE_ERROR;
        }
        bool changed = false;
        for (uint32_t i = 0; i < np; i++) {
            type_id_t orig = type_closure_sig(&k->c->types, ty)->params[i];
            type_id_t uw = unwrap_pending_rec(k, orig, finalizing, depth + 1);
            if (uw == TYPE_ERROR) {
                return TYPE_ERROR;
            }
            if (uw != orig) {
                changed = true;
            }
            params[i] = uw;
        }
        type_id_t orig_ret = type_closure_sig(&k->c->types, ty)->ret;
        type_id_t new_ret = unwrap_pending_rec(k, orig_ret, finalizing, depth + 1);
        if (new_ret == TYPE_ERROR) {
            return TYPE_ERROR;
        }
        if (new_ret != orig_ret) {
            changed = true;
        }
        if (changed) {
            type_id_t cl_ty = type_closure(&k->c->types, np > 0 ? params : nullptr, np, new_ret);
            if (cl_ty == TYPE_NONE) {
                ck_set_oom(k);
                return TYPE_ERROR;
            }
            return cl_ty;
        }
        return ty;
    }
    return ty;
}

type_id_t ck_unwrap_pending(checker_t *k, type_id_t ty) {
    return unwrap_pending_rec(k, ty, false, 0);
}

/*
 * Collects capture types for `fn_node` from the active enclosing instance
 * (`k->inst`). Returns TYPE_NONE on success, TYPE_UNKNOWN if any captured
 * binding's type is still unknown, or TYPE_ERROR on failure/OOM.
 */
type_id_t ck_collect_cap_types(checker_t *k, node_id_t fn_node,
                               const type_id_t **out_caps, uint32_t *out_ncaps) {
    *out_caps = nullptr;
    *out_ncaps = 0;
    uint32_t fi = k->c->names.fn_index[fn_node];
    if (fi == UINT32_MAX) {
        return TYPE_ERROR;
    }
    const fn_info_t *info = &k->c->names.fns.items[fi];
    uint32_t ncaps = (uint32_t)info->captures.len;
    if (ncaps == 0) {
        return TYPE_NONE;
    }
    type_id_t *caps = arena_alloc(k->c->arena, ncaps * sizeof(type_id_t));
    if (caps == nullptr) {
        ck_set_oom(k);
        return TYPE_ERROR;
    }
    bool saw_unk = false;
    bool saw_err = false;
    for (uint32_t i = 0; i < ncaps; i++) {
        symbol_id_t outer_sym = info->captures.items[i].outer_sym;
        type_id_t ct = ck_symbol_type(k, outer_sym);
        if (ct == TYPE_UNKNOWN) {
            saw_unk = true;
        } else if (ct == TYPE_ERROR || ct == TYPE_NONE) {
            saw_err = true;
        } else {
            ct = ck_unwrap_pending(k, ct);
            if (type_is_fn_pending(&k->c->types, ct)) {
                saw_unk = true;
                ck_saw_unknown(k);
            } else if (ct == TYPE_ERROR) {
                saw_err = true;
            }
        }
        caps[i] = ct;
    }
    if (saw_err) {
        return TYPE_ERROR;
    }
    if (saw_unk) {
        ck_saw_unknown(k);
        return TYPE_UNKNOWN;
    }
    *out_caps = caps;
    *out_ncaps = ncaps;
    return TYPE_NONE;
}

/*
 * Finds capture types for a `TYPE_KIND_FN(fn_node)` used in `k->inst`:
 * either directly owned by `k->inst`, or passed as a parameter from an
 * enclosing caller along `k->inst->caller`.
 */
bool ck_lookup_fn_caps(checker_t *k, node_id_t fn_node,
                       const type_id_t **out_caps, uint32_t *out_ncaps,
                       bool *out_unknown) {
    *out_caps = nullptr;
    *out_ncaps = 0;
    *out_unknown = false;
    if (!ck_fn_has_captures(k, fn_node)) {
        return true;
    }
    uint32_t fi = k->c->names.fn_index[fn_node];
    const fn_info_t *info = &k->c->names.fns.items[fi];
    /* First check if the current instance is the closure's lexical parent. */
    if (k->inst->key.fn.node == info->parent_fn) {
        type_id_t st = ck_collect_cap_types(k, fn_node, out_caps, out_ncaps);
        if (st == TYPE_UNKNOWN) {
            *out_unknown = true;
            return false;
        }
        return st == TYPE_NONE;
    }
    /* Next check if the current instance is a sibling/nested fn capturing the same root_syms. */
    node_id_t cur_node = k->inst->key.fn.node;
    const ast_t *main_ast = k->in_hole ? k->main_ast : k->c->ast;
    uint32_t cur_fi = main_ast != nullptr && cur_node < main_ast->nodes.len
                          ? k->c->names.fn_index[cur_node]
                          : UINT32_MAX;
    if (cur_fi != UINT32_MAX && k->c->names.fns.items[cur_fi].captures.len > 0) {
        const fn_info_t *cur_info = &k->c->names.fns.items[cur_fi];
        uint32_t ncaps = (uint32_t)info->captures.len;
        type_id_t *caps = arena_alloc(k->c->arena, ncaps * sizeof(type_id_t));
        if (caps == nullptr) {
            ck_set_oom(k);
            return false;
        }
        bool matched_all = true;
        bool saw_unk = false;
        for (uint32_t i = 0; i < ncaps; i++) {
            symbol_id_t want_root = info->captures.items[i].root_sym;
            bool found = false;
            for (size_t j = 0; j < cur_info->captures.len; j++) {
                if (cur_info->captures.items[j].root_sym == want_root) {
                    type_id_t ct = k->inst->slot_types[cur_info->captures.items[j].slot_index];
                    if (ct == TYPE_UNKNOWN) {
                        saw_unk = true;
                    } else if (ct == TYPE_NONE || ct == TYPE_ERROR) {
                        matched_all = false;
                    }
                    caps[i] = ct;
                    found = true;
                    break;
                }
            }
            if (!found) {
                matched_all = false;
                break;
            }
        }
        if (matched_all) {
            if (saw_unk) {
                *out_unknown = true;
                ck_saw_unknown(k);
                return false;
            }
            *out_caps = caps;
            *out_ncaps = ncaps;
            return true;
        }
    }
    /* Otherwise walk active parameter capture metadata up the caller chain. */
    for (const fn_instance_t *cur = k->inst; cur != nullptr;
         cur = cur->caller == INSTANCE_NONE ? nullptr : k->c->instances.items[cur->caller]) {
        if (cur->arg_cap_types != nullptr) {
            for (uint32_t i = 0; i < cur->key.nargs; i++) {
                if (type_fn_node(&k->c->types, cur->key.args[i]) == fn_node &&
                    cur->arg_cap_types[i] != nullptr) {
                    *out_caps = cur->arg_cap_types[i];
                    *out_ncaps = cur->arg_ncaps[i];
                    return true;
                }
            }
        }
    }
    return false;
}

static bool group_add_member(checker_t *k, fn_group_t *g, node_id_t fn_node,
                             const type_id_t *cap_types, uint32_t ncaps) {
    for (size_t i = 0; i < g->members.len; i++) {
        const fn_group_member_t *m = &g->members.items[i];
        if (m->fn_node == fn_node && m->ncaps == ncaps &&
            (ncaps == 0 || same_types(m->cap_types, cap_types, ncaps))) {
            return true;
        }
    }
    fn_group_member_t mem = {
        .fn_node = fn_node,
        .cap_types = cap_types,
        .ncaps = ncaps,
        .resolved_inst = INSTANCE_NONE,
    };
    if (!array_push(k->c->arena, &g->members, mem)) {
        ck_set_oom(k);
        return false;
    }
    return true;
}

static fn_group_t *new_fn_group(checker_t *k, node_id_t at, uint32_t nparams) {
    uint32_t gid = (uint32_t)k->fn_groups.len;
    type_id_t self_ty = type_fn_pending(&k->c->types, gid);
    if (self_ty == TYPE_NONE) {
        ck_set_oom(k);
        return nullptr;
    }
    fn_group_t g = {
        .self_type = self_ty,
        .nparams = nparams,
        .resolved_closure = TYPE_NONE,
        .merged_into = UINT32_MAX,
        .first_at = at,
    };
    if (!array_push(k->c->arena, &k->fn_groups, g)) {
        ck_set_oom(k);
        return nullptr;
    }
    return &k->fn_groups.items[gid];
}

/*
 * Specializes every member of `g` using `g->args` (or 0 args when nparams==0)
 * and sets `g->resolved_closure` when all members settle on the same concrete
 * return type.
 */
static type_id_t resolve_group(checker_t *k, node_id_t at, fn_group_t *g) {
    if (g->has_error) {
        return TYPE_ERROR;
    }
    if (g->resolved_closure != TYPE_NONE) {
        return g->resolved_closure;
    }
    if (g->nparams > 0 && !g->has_args) {
        ck_saw_unknown(k);
        return g->self_type;
    }
    uint32_t gid = type_fn_pending_id(&k->c->types, g->self_type);
    type_id_t ret = TYPE_NONE;
    bool saw_unk = false;
    bool saw_err = false;
    size_t nmembers = g->members.len;
    for (size_t i = 0; i < nmembers; i++) {
        node_id_t fn_node = k->fn_groups.items[gid].members.items[i].fn_node;
        const type_id_t *caps = k->fn_groups.items[gid].members.items[i].cap_types;
        uint32_t ncaps = k->fn_groups.items[gid].members.items[i].ncaps;
        const type_id_t *args = k->fn_groups.items[gid].args;
        uint32_t nparams = k->fn_groups.items[gid].nparams;
        fn_instance_t *inst = ck_specialize_caps(k, at, fn_node, args, nparams, caps, ncaps);
        if (inst == nullptr) {
            saw_err = true;
            continue;
        }
        k->fn_groups.items[gid].members.items[i].resolved_inst = inst->id;
        type_id_t rty = ck_unwrap_pending(k, inst->return_type);
        if (rty == TYPE_UNKNOWN || type_is_fn_pending(&k->c->types, rty)) {
            saw_unk = true;
            ck_saw_unknown(k);
            continue;
        }
        if (rty == TYPE_ERROR) {
            saw_err = true;
            continue;
        }
        if (ret == TYPE_NONE) {
            ret = rty;
        } else if (ret != rty) {
            char a[32];
            char b[32];
            REPORT_PERSIST(k, k->inst, at, "incompatible function return types: %s and %s",
                           ck_tname(k, rty, a), ck_tname(k, ret, b));
            saw_err = true;
        }
    }
    g = &k->fn_groups.items[gid];
    if (saw_err) {
        g->has_error = true;
        return TYPE_ERROR;
    }
    if (saw_unk || ret == TYPE_NONE) {
        ck_saw_unknown(k);
        return g->self_type;
    }
    type_id_t closure_ty = type_closure(&k->c->types, g->args, g->nparams, ret);
    if (closure_ty == TYPE_NONE) {
        ck_set_oom(k);
        g->has_error = true;
        return TYPE_ERROR;
    }
    g->resolved_closure = closure_ty;
    k->field_progress = true;
    for (size_t i = 0; i < g->members.len; i++) {
        if (g->members.items[i].resolved_inst != INSTANCE_NONE) {
            ck_register_closure_member(k, closure_ty, g->members.items[i].resolved_inst);
        }
    }
    return closure_ty;
}

static bool set_group_args(checker_t *k, node_id_t at, fn_group_t *g,
                           const type_id_t *args, uint32_t nargs) {
    if (g->nparams != nargs) {
        if (!g->arity_mismatch) {
            REPORT_PERSIST(k, k->inst, at,
                           "function takes %" PRIu32 " argument%s, but %" PRIu32 " %s given",
                           g->nparams, g->nparams == 1 ? "" : "s", nargs,
                           nargs == 1 ? "was" : "were");
            g->arity_mismatch = true;
        }
        g->has_error = true;
        return false;
    }
    if (g->has_args) {
        for (uint32_t i = 0; i < nargs; i++) {
            if (g->args[i] != args[i]) {
                char a[32];
                char b[32];
                REPORT_PERSIST(k, k->inst, at,
                               "mismatched function argument type: %s, expected %s",
                               ck_tname(k, args[i], a), ck_tname(k, g->args[i], b));
                g->has_error = true;
                return false;
            }
        }
        return true;
    }
    if (nargs > 0) {
        type_id_t *copy = arena_alloc(k->c->arena, nargs * sizeof(type_id_t));
        if (copy == nullptr) {
            ck_set_oom(k);
            g->has_error = true;
            return false;
        }
        memcpy(copy, args, nargs * sizeof(type_id_t));
        g->args = copy;
    }
    g->has_args = true;
    k->field_progress = true;
    return true;
}

type_id_t ck_coerce_fn_to_closure(checker_t *k, node_id_t at, type_id_t fn_ty,
                                  type_id_t target_closure) {
    const closure_sig_t *cs = type_closure_sig(&k->c->types, target_closure);
    node_id_t fn_node = type_fn_node(&k->c->types, fn_ty);
    if (cs == nullptr || fn_node == NODE_NONE) {
        return TYPE_ERROR;
    }
    uint32_t np = fn_nparams(k, fn_node);
    if (np != cs->nparams) {
        char buf[64];
        type_name(&k->c->types, target_closure, buf, sizeof buf);
        REPORT(k, at, "function takes %" PRIu32 " argument%s, expected %s",
               np, np == 1 ? "" : "s", buf);
        return TYPE_ERROR;
    }
    const type_id_t *caps = nullptr;
    uint32_t ncaps = 0;
    bool unk = false;
    if (!ck_lookup_fn_caps(k, fn_node, &caps, &ncaps, &unk)) {
        if (unk) {
            ck_saw_unknown(k);
            return TYPE_UNKNOWN;
        }
        return TYPE_ERROR;
    }
    fn_instance_t *inst = ck_specialize_caps(k, at, fn_node, cs->params, cs->nparams, caps, ncaps);
    if (inst == nullptr) {
        return TYPE_ERROR;
    }
    type_id_t rty = ck_unwrap_pending(k, inst->return_type);
    if (rty == TYPE_UNKNOWN || type_is_fn_pending(&k->c->types, rty)) {
        ck_saw_unknown(k);
        return TYPE_UNKNOWN;
    }
    if (rty == TYPE_ERROR) {
        return TYPE_ERROR;
    }
    if (rty != cs->ret) {
        char a[32];
        char b[32];
        REPORT(k, at, "function returns %s, expected %s",
               ck_tname(k, rty, a), ck_tname(k, cs->ret, b));
        return TYPE_ERROR;
    }
    ck_register_closure_member(k, target_closure, inst->id);
    return target_closure;
}

static closure_spawn_info_t *ensure_closure_spawn_info(checker_t *k, type_id_t closure_ty) {
    const type_t *t = type_get(&k->c->types, closure_ty);
    if (t == nullptr || t->kind != TYPE_KIND_CLOSURE) {
        return nullptr;
    }
    uint32_t cid = t->closure_id;
    while (k->closure_spawns.len <= cid) {
        closure_spawn_info_t empty = {0};
        if (!array_push(k->c->arena, &k->closure_spawns, empty)) {
            ck_set_oom(k);
            return nullptr;
        }
    }
    return &k->closure_spawns.items[cid];
}

static bool sync_one_closure_spawn_info(checker_t *k, closure_spawn_info_t *info) {
    bool changed = false;
    bool any_unk = false;
    for (size_t i = 0; i < info->members.len; i++) {
        instance_id_t mid = info->members.items[i];
        if (mid >= k->c->instances.len) {
            continue;
        }
        const fn_instance_t *m = k->c->instances.items[mid];
        if (m->spawned_unknown || m->state == INST_CHECKING) {
            any_unk = true;
        }
        for (size_t j = 0; j < m->spawned_err_types.len; j++) {
            type_id_t ety = m->spawned_err_types.items[j];
            if (ety == TYPE_NEVER || ety == TYPE_NONE || ety == TYPE_ERROR ||
                ety == TYPE_UNKNOWN) {
                continue;
            }
            bool dup = false;
            for (size_t d = 0; d < info->err_types.len; d++) {
                if (info->err_types.items[d] == ety) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                if (!array_push(k->c->arena, &info->err_types, ety)) {
                    ck_set_oom(k);
                    return false;
                }
                changed = true;
            }
        }
    }
    if (any_unk != info->saw_unknown) {
        info->saw_unknown = any_unk;
        changed = true;
    }
    if (changed) {
        k->field_progress = true;
        for (size_t c = 0; c < info->callers.len; c++) {
            instance_id_t caller_id = info->callers.items[c];
            if (caller_id < k->c->instances.len) {
                k->c->instances.items[caller_id]->saw_unknown = true;
            }
        }
    }
    return changed;
}

static void register_closure_caller(checker_t *k, closure_spawn_info_t *info) {
    instance_id_t cid = k->inst->id;
    for (size_t i = 0; i < info->callers.len; i++) {
        if (info->callers.items[i] == cid) {
            return;
        }
    }
    if (!array_push(k->c->arena, &info->callers, cid)) {
        ck_set_oom(k);
    }
}

void ck_register_closure_member(checker_t *k, type_id_t closure_ty, instance_id_t member_id) {
    if (member_id == INSTANCE_NONE) {
        return;
    }
    closure_spawn_info_t *info = ensure_closure_spawn_info(k, closure_ty);
    if (info == nullptr) {
        return;
    }
    bool found = false;
    for (size_t i = 0; i < info->members.len; i++) {
        if (info->members.items[i] == member_id) {
            found = true;
            break;
        }
    }
    if (!found && !array_push(k->c->arena, &info->members, member_id)) {
        ck_set_oom(k);
        return;
    }
    (void)sync_one_closure_spawn_info(k, info);
}

void ck_sync_closure_spawns(checker_t *k) {
    for (size_t i = 0; i < k->closure_spawns.len && !k->c->oom; i++) {
        (void)sync_one_closure_spawn_info(k, &k->closure_spawns.items[i]);
    }
}

void ck_propagate_closure_spawns(checker_t *k, type_id_t closure_ty) {
    closure_spawn_info_t *info = ensure_closure_spawn_info(k, closure_ty);
    if (info == nullptr) {
        return;
    }
    register_closure_caller(k, info);
    (void)sync_one_closure_spawn_info(k, info);
    if (info->saw_unknown) {
        ck_record_spawned_task(k, SYMBOL_NONE, TYPE_UNKNOWN);
    }
    for (size_t i = 0; i < info->err_types.len; i++) {
        ck_record_spawned_task(k, SYMBOL_NONE, info->err_types.items[i]);
    }
}

void ck_closure_spawn_status(checker_t *k, type_id_t closure_ty, bool *out_err, bool *out_unk) {
    *out_err = false;
    *out_unk = false;
    closure_spawn_info_t *info = ensure_closure_spawn_info(k, closure_ty);
    if (info == nullptr) {
        return;
    }
    register_closure_caller(k, info);
    (void)sync_one_closure_spawn_info(k, info);
    *out_err = info->err_types.len > 0;
    *out_unk = info->saw_unknown;
}

void ck_record_coerced_target(checker_t *k, node_id_t expr, type_id_t fn_ty,
                              type_id_t closure_ty) {
    node_id_t fn_node = type_fn_node(&k->c->types, fn_ty);
    const closure_sig_t *cs = type_closure_sig(&k->c->types, closure_ty);
    if (fn_node == NODE_NONE || cs == nullptr) {
        return;
    }
    const type_id_t *caps = nullptr;
    uint32_t ncaps = 0;
    bool unk = false;
    if (!ck_lookup_fn_caps(k, fn_node, &caps, &ncaps, &unk)) {
        return;
    }
    inst_key_t key = {
        .fn = {.node = fn_node},
        .args = cs->params,
        .nargs = cs->nparams,
        .cap_types = caps,
        .ncaps = ncaps,
    };
    instance_id_t tid = check_find_instance(k->c, key);
    if (tid == INSTANCE_NONE) {
        return;
    }
    fn_instance_t *inst = k->inst;
    node_id_t cur = expr;
    while (cur != NODE_NONE) {
        if (cur >= inst->lo && cur - inst->lo < inst->count) {
            inst->targets[cur - inst->lo] = tid;
            inst->types[cur - inst->lo] = closure_ty;
        }
        const ast_node_t *n = ast_get(k->c->ast, cur);
        if (n != nullptr && n->kind == AST_GROUP) {
            cur = n->a;
        } else {
            break;
        }
    }
    ck_register_closure_member(k, closure_ty, tid);
}

type_id_t ck_coerce_expr_to_closure(checker_t *k, node_id_t expr, type_id_t expr_ty,
                                    type_id_t target_closure) {
    if (type_is_closure(&k->c->types, target_closure)) {
        if (type_fn_node(&k->c->types, expr_ty) != NODE_NONE) {
            type_id_t res = ck_coerce_fn_to_closure(k, expr, expr_ty, target_closure);
            if (res == target_closure) {
                ck_record_coerced_target(k, expr, expr_ty, target_closure);
            }
            return res;
        }
        if (type_is_fn_pending(&k->c->types, expr_ty)) {
            return ck_unify_callable(k, expr, expr_ty, target_closure);
        }
    }
    return expr_ty;
}

type_id_t ck_unify_callable(checker_t *k, node_id_t at, type_id_t a, type_id_t b) {
    a = ck_unwrap_pending(k, a);
    b = ck_unwrap_pending(k, b);
    if (a == TYPE_ERROR || b == TYPE_ERROR) {
        return TYPE_ERROR;
    }
    if (a == TYPE_UNKNOWN || b == TYPE_UNKNOWN) {
        ck_saw_unknown(k);
        return TYPE_UNKNOWN;
    }
    if (a == b) {
        return a;
    }
    bool a_cl = type_is_closure(&k->c->types, a);
    bool b_cl = type_is_closure(&k->c->types, b);
    if (a_cl && b_cl) {
        char ab[64];
        char bb[64];
        type_name(&k->c->types, a, ab, sizeof ab);
        type_name(&k->c->types, b, bb, sizeof bb);
        REPORT(k, at, "incompatible function types: %s and %s", ab, bb);
        return TYPE_ERROR;
    }
    if (a_cl || b_cl) {
        type_id_t cl = a_cl ? a : b;
        type_id_t other = a_cl ? b : a;
        const closure_sig_t *cs = type_closure_sig(&k->c->types, cl);
        if (type_fn_node(&k->c->types, other) != NODE_NONE) {
            return ck_coerce_fn_to_closure(k, at, other, cl);
        }
        if (type_is_fn_pending(&k->c->types, other)) {
            uint32_t gid = group_root(k, type_fn_pending_id(&k->c->types, other));
            if (gid >= k->fn_groups.len) {
                return TYPE_ERROR;
            }
            if (!set_group_args(k, at, &k->fn_groups.items[gid], cs->params, cs->nparams)) {
                return TYPE_ERROR;
            }
            type_id_t r = resolve_group(k, at, &k->fn_groups.items[gid]);
            if (type_is_closure(&k->c->types, r) && r != cl) {
                char ab[64];
                char bb[64];
                type_name(&k->c->types, r, ab, sizeof ab);
                type_name(&k->c->types, cl, bb, sizeof bb);
                REPORT(k, at, "incompatible function types: %s and %s", ab, bb);
                return TYPE_ERROR;
            }
            return r;
        }
        return TYPE_ERROR;
    }
    bool a_fn = type_fn_node(&k->c->types, a) != NODE_NONE;
    bool b_fn = type_fn_node(&k->c->types, b) != NODE_NONE;
    bool a_pd = type_is_fn_pending(&k->c->types, a);
    bool b_pd = type_is_fn_pending(&k->c->types, b);
    if (!((a_fn || a_pd) && (b_fn || b_pd))) {
        return TYPE_ERROR;
    }
    uint32_t np_a = a_fn ? fn_nparams(k, type_fn_node(&k->c->types, a))
                         : k->fn_groups.items[type_fn_pending_id(&k->c->types, a)].nparams;
    uint32_t np_b = b_fn ? fn_nparams(k, type_fn_node(&k->c->types, b))
                         : k->fn_groups.items[type_fn_pending_id(&k->c->types, b)].nparams;
    if (np_a != np_b) {
        REPORT(k, at, "incompatible function arities: %" PRIu32 " and %" PRIu32, np_a, np_b);
        return TYPE_ERROR;
    }
    uint32_t gid = UINT32_MAX;
    if (a_pd) {
        gid = group_root(k, type_fn_pending_id(&k->c->types, a));
    } else if (b_pd) {
        gid = group_root(k, type_fn_pending_id(&k->c->types, b));
    } else {
        /* Reuse an existing group created at this same site across fixpoint passes. */
        for (uint32_t i = 0; i < k->fn_groups.len; i++) {
            if (k->fn_groups.items[i].merged_into == UINT32_MAX &&
                k->fn_groups.items[i].first_at == at &&
                k->fn_groups.items[i].nparams == np_a) {
                gid = i;
                break;
            }
        }
        if (gid == UINT32_MAX) {
            fn_group_t *g = new_fn_group(k, at, np_a);
            if (g == nullptr) {
                return TYPE_ERROR;
            }
            gid = type_fn_pending_id(&k->c->types, g->self_type);
        }
    }
    /* Add members from a and b. */
    type_id_t pair[2] = {a, b};
    for (int p = 0; p < 2; p++) {
        type_id_t ty = pair[p];
        if (type_fn_node(&k->c->types, ty) != NODE_NONE) {
            node_id_t fn_node = type_fn_node(&k->c->types, ty);
            const type_id_t *caps = nullptr;
            uint32_t ncaps = 0;
            bool unk = false;
            if (!ck_lookup_fn_caps(k, fn_node, &caps, &ncaps, &unk)) {
                if (unk) {
                    ck_saw_unknown(k);
                    return TYPE_UNKNOWN;
                }
                return TYPE_ERROR;
            }
            if (!group_add_member(k, &k->fn_groups.items[gid], fn_node, caps, ncaps)) {
                return TYPE_ERROR;
            }
        } else {
            uint32_t ogid = group_root(k, type_fn_pending_id(&k->c->types, ty));
            if (ogid == gid || ogid >= k->fn_groups.len) {
                continue;
            }
            if (k->fn_groups.items[ogid].has_args) {
                if (!set_group_args(k, at, &k->fn_groups.items[gid],
                                    k->fn_groups.items[ogid].args,
                                    k->fn_groups.items[ogid].nparams)) {
                    return TYPE_ERROR;
                }
            }
            size_t om = k->fn_groups.items[ogid].members.len;
            for (size_t i = 0; i < om; i++) {
                fn_group_member_t m = k->fn_groups.items[ogid].members.items[i];
                if (!group_add_member(k, &k->fn_groups.items[gid], m.fn_node,
                                      m.cap_types, m.ncaps)) {
                    return TYPE_ERROR;
                }
            }
            k->fn_groups.items[ogid].resolved_closure = TYPE_NONE;
            k->fn_groups.items[ogid].merged_into = gid;
        }
    }
    return resolve_group(k, at, &k->fn_groups.items[gid]);
}

/*
 * Wraps a single `TYPE_KIND_FN` that must become an erased closure (e.g., a
 * capturing closure returned from its defining function, or a function placed
 * in a list or shape field). If `hint` is a concrete `TYPE_KIND_CLOSURE`,
 * coerces directly; otherwise creates/reuses a pending group.
 */
type_id_t ck_wrap_escaping_closure(checker_t *k, node_id_t expr, type_id_t ty,
                                   type_id_t hint) {
    ty = ck_unwrap_pending(k, ty);
    if (type_is_closure(&k->c->types, hint)) {
        return ck_coerce_expr_to_closure(k, expr, ty, hint);
    }
    node_id_t fn_node = type_fn_node(&k->c->types, ty);
    if (fn_node == NODE_NONE) {
        return ty;
    }
    const type_id_t *caps = nullptr;
    uint32_t ncaps = 0;
    bool unk = false;
    if (!ck_lookup_fn_caps(k, fn_node, &caps, &ncaps, &unk)) {
        if (unk) {
            ck_saw_unknown(k);
            return TYPE_UNKNOWN;
        }
        return TYPE_ERROR;
    }
    /* Reuse an existing group matching (fn_node, caps) at this site or as a singleton. */
    for (uint32_t gid = 0; gid < k->fn_groups.len; gid++) {
        fn_group_t *g = &k->fn_groups.items[gid];
        bool match = false;
        if (g->first_at == expr) {
            uint32_t root = group_root(k, gid);
            fn_group_t *rg = &k->fn_groups.items[root];
            for (size_t m = 0; m < rg->members.len; m++) {
                if (rg->members.items[m].fn_node == fn_node &&
                    rg->members.items[m].ncaps == ncaps &&
                    (ncaps == 0 || same_types(rg->members.items[m].cap_types, caps, ncaps))) {
                    g = rg;
                    match = true;
                    break;
                }
            }
        } else if (g->merged_into == UINT32_MAX && g->members.len == 1 &&
                   g->members.items[0].fn_node == fn_node &&
                   g->members.items[0].ncaps == ncaps &&
                   (ncaps == 0 || same_types(g->members.items[0].cap_types, caps, ncaps))) {
            match = true;
        }
        if (match) {
            type_id_t r = resolve_group(k, expr, g);
            if (type_is_closure(&k->c->types, r)) {
                ck_record_coerced_target(k, expr, ty, r);
            }
            return r;
        }
    }
    fn_group_t *g = new_fn_group(k, expr, fn_nparams(k, fn_node));
    if (g == nullptr) {
        return TYPE_ERROR;
    }
    uint32_t gid = type_fn_pending_id(&k->c->types, g->self_type);
    if (!group_add_member(k, g, fn_node, caps, ncaps)) {
        return TYPE_ERROR;
    }
    type_id_t r = resolve_group(k, expr, &k->fn_groups.items[gid]);
    if (type_is_closure(&k->c->types, r)) {
        ck_record_coerced_target(k, expr, ty, r);
    }
    return r;
}

type_id_t ck_call_pending_group(checker_t *k, node_id_t at, type_id_t callee,
                                const type_id_t *args, uint32_t nargs) {
    uint32_t gid = group_root(k, type_fn_pending_id(&k->c->types, callee));
    if (gid >= k->fn_groups.len) {
        return TYPE_ERROR;
    }
    if (!set_group_args(k, at, &k->fn_groups.items[gid], args, nargs)) {
        return TYPE_ERROR;
    }
    type_id_t r = resolve_group(k, at, &k->fn_groups.items[gid]);
    const closure_sig_t *cs = type_closure_sig(&k->c->types, r);
    if (cs != nullptr) {
        ck_saw_unknown(k);
        return cs->ret;
    }
    if (r == TYPE_ERROR) {
        return TYPE_ERROR;
    }
    /* Propagate a common pending return group so curried calls like make(1)(2)(3) resolve. */
    const fn_group_t *g = &k->fn_groups.items[gid];
    type_id_t common_ret = TYPE_NONE;
    for (size_t i = 0; i < g->members.len; i++) {
        instance_id_t mid = g->members.items[i].resolved_inst;
        if (mid == INSTANCE_NONE) {
            common_ret = TYPE_NONE;
            break;
        }
        type_id_t mrt = ck_unwrap_pending(k, k->c->instances.items[mid]->return_type);
        if (!type_is_fn_pending(&k->c->types, mrt) && !type_is_closure(&k->c->types, mrt)) {
            common_ret = TYPE_NONE;
            break;
        }
        if (common_ret == TYPE_NONE) {
            common_ret = mrt;
        } else if (common_ret != mrt) {
            common_ret = TYPE_NONE;
            break;
        }
    }
    ck_saw_unknown(k);
    return common_ret != TYPE_NONE ? common_ret : TYPE_UNKNOWN;
}

/*
 * Rewrites any surviving `TYPE_KIND_FN_PENDING` types after the fixpoint loop
 * ends. Any unresolved group with >0 params reports a clear error.
 */
void ck_finalize_fn_groups(checker_t *k) {
    check_t *c = k->c;
    if (k->fn_groups.len == 0 && k->map_groups_len == 0) {
        return;
    }
    for (uint32_t gid = 0; gid < k->fn_groups.len && !c->oom; gid++) {
        fn_group_t *g = &k->fn_groups.items[gid];
        if (g->merged_into != UINT32_MAX) {
            continue;
        }
        if (g->resolved_closure == TYPE_NONE && !g->has_error) {
            (void)resolve_group(k, g->first_at, g);
            g = &k->fn_groups.items[gid];
            if (g->resolved_closure == TYPE_NONE && !g->has_error) {
                REPORT_PERSIST(k, nullptr, g->first_at,
                               "cannot infer parameter types of function value");
                g->has_error = true;
            }
        }
    }
    for (size_t gid = 0; gid < k->map_groups_len && !c->oom; gid++) {
        if (k->map_groups_items[gid].merged_into != UINT32_MAX) {
            continue;
        }
        (void)finalize_one_map_group(k, (uint32_t)gid, 0);
    }
    for (size_t i = 0; i < c->instances.len && !c->oom; i++) {
        fn_instance_t *inst = c->instances.items[i];
        inst->return_type = unwrap_pending_rec(k, inst->return_type, true, 0);
        inst->ok_type = unwrap_pending_rec(k, inst->ok_type, true, 0);
        inst->err_type = unwrap_pending_rec(k, inst->err_type, true, 0);
        if (inst->key.nargs > 0 && inst->key.args != nullptr) {
            bool changed = false;
            for (uint32_t a = 0; a < inst->key.nargs; a++) {
                type_id_t uw = unwrap_pending_rec(k, inst->key.args[a], true, 0);
                if (uw != TYPE_ERROR && uw != inst->key.args[a]) {
                    changed = true;
                    break;
                }
            }
            if (changed) {
                type_id_t *copy = ck_alloc_u32(c->arena, inst->key.nargs);
                if (copy == nullptr) {
                    ck_set_oom(k);
                    return;
                }
                for (uint32_t a = 0; a < inst->key.nargs; a++) {
                    type_id_t uw = unwrap_pending_rec(k, inst->key.args[a], true, 0);
                    copy[a] = uw != TYPE_ERROR ? uw : inst->key.args[a];
                }
                inst->key.args = copy;
            }
        }
        if (inst->key.ncaps > 0 && inst->key.cap_types != nullptr) {
            bool changed = false;
            for (uint32_t a = 0; a < inst->key.ncaps; a++) {
                type_id_t uw = unwrap_pending_rec(k, inst->key.cap_types[a], true, 0);
                if (uw != TYPE_ERROR && uw != inst->key.cap_types[a]) {
                    changed = true;
                    break;
                }
            }
            if (changed) {
                type_id_t *copy = ck_alloc_u32(c->arena, inst->key.ncaps);
                if (copy == nullptr) {
                    ck_set_oom(k);
                    return;
                }
                for (uint32_t a = 0; a < inst->key.ncaps; a++) {
                    type_id_t uw = unwrap_pending_rec(k, inst->key.cap_types[a], true, 0);
                    copy[a] = uw != TYPE_ERROR ? uw : inst->key.cap_types[a];
                }
                inst->key.cap_types = copy;
            }
        }
        for (uint32_t j = 0; j < inst->count; j++) {
            inst->types[j] = unwrap_pending_rec(k, inst->types[j], true, 0);
        }
        if (inst->join_err_types != nullptr) {
            for (uint32_t j = 0; j < inst->count; j++) {
                if (inst->join_err_types[j] != TYPE_NONE) {
                    type_id_t uw = unwrap_pending_rec(k, inst->join_err_types[j], true, 0);
                    inst->join_err_types[j] = uw;
                    if (uw != TYPE_NONE && uw != TYPE_NEVER && !type_is_sentinel(uw)) {
                        (void)type_result(&k->c->types, TYPE_UNIT, uw);
                    }
                }
            }
        }
        for (uint32_t j = 0; j < inst->nslots; j++) {
            inst->slot_types[j] = unwrap_pending_rec(k, inst->slot_types[j], true, 0);
        }
        if (inst->interp_types != nullptr) {
            for (uint32_t j = 0; j < inst->count; j++) {
                interp_instance_t *ii = inst->interp_types[j];
                if (ii == nullptr) {
                    continue;
                }
                for (uint32_t h = 0; h < ii->nholes; h++) {
                    interp_hole_types_t *ht = &ii->holes[h];
                    ht->expr_type = unwrap_pending_rec(k, ht->expr_type, true, 0);
                    for (uint32_t t = 0; t < ht->count; t++) {
                        ht->types[t] = unwrap_pending_rec(k, ht->types[t], true, 0);
                    }
                }
            }
        }
    }
    if (c->shape_field_types != nullptr) {
        for (size_t s = 0; s < c->names.shapes.len && !c->oom; s++) {
            const shape_info_t *shape = &c->names.shapes.items[s];
            for (uint32_t f = 0; f < shape->nfields; f++) {
                c->shape_field_types[s][f] =
                    unwrap_pending_rec(k, c->shape_field_types[s][f], true, 0);
            }
        }
    }
}

/* ---- Pending map specialization groups ---- */

static map_group_t *alloc_map_group(checker_t *k, instance_id_t owner_inst, node_id_t call_at) {
    if (k->map_groups_len >= k->map_groups_cap) {
        size_t ncap = k->map_groups_cap == 0 ? 8 : k->map_groups_cap * 2;
        map_group_t *nitems = arena_alloc(k->c->arena, ncap * sizeof *nitems);
        if (nitems == nullptr) {
            ck_set_oom(k);
            return nullptr;
        }
        if (k->map_groups_len > 0) {
            memcpy(nitems, k->map_groups_items, k->map_groups_len * sizeof *nitems);
        }
        k->map_groups_items = nitems;
        k->map_groups_cap = ncap;
    }
    uint32_t gid = (uint32_t)k->map_groups_len;
    type_id_t self = type_map_pending(&k->c->types, gid);
    if (self == TYPE_NONE) {
        ck_set_oom(k);
        return nullptr;
    }
    map_group_t *g = &k->map_groups_items[k->map_groups_len++];
    *g = (map_group_t){
        .owner_inst = owner_inst,
        .call_at = call_at,
        .self_type = self,
        .key_type = TYPE_NONE,
        .val_type = TYPE_NONE,
        .resolved_map = TYPE_NONE,
        .key_needed_at = NODE_NONE,
        .val_needed_at = NODE_NONE,
        .merged_into = UINT32_MAX,
        .has_error = false,
    };
    return g;
}

static bool widen_map_key_types(checker_t *k, type_id_t a, type_id_t b, type_id_t *out) {
    if (a == TYPE_NONE) {
        *out = b;
        return true;
    }
    if (b == TYPE_NONE || a == b) {
        *out = a;
        return true;
    }
    type_id_t pair[2] = {a, b};
    type_id_t u = type_union(&k->c->types, pair, 2);
    if (u == TYPE_NONE) {
        ck_set_oom(k);
        return false;
    }
    *out = u;
    return true;
}

/* True when `sub` equals `sup` or every variant of `sub` belongs to union `sup`. */
static bool ck_type_fits_union(const type_table_t *types, type_id_t sub, type_id_t sup) {
    if (sub == sup) {
        return true;
    }
    if (!type_is_union(types, sup)) {
        return false;
    }
    if (!type_is_union(types, sub)) {
        return type_union_variant_index(types, sup, sub) != UINT32_MAX;
    }
    const union_sig_t *us = type_union_sig(types, sub);
    if (us == nullptr || us->nvariants == 0) {
        return false;
    }
    for (uint32_t i = 0; i < us->nvariants; i++) {
        if (type_union_variant_index(types, sup, us->variants[i]) == UINT32_MAX) {
            return false;
        }
    }
    return true;
}

static bool unify_map_val_types(checker_t *k, node_id_t at, node_id_t val_node,
                                type_id_t cur_v, type_id_t new_v, type_id_t *out) {
    if (type_fn_node(&k->c->types, new_v) != NODE_NONE && val_node != NODE_NONE) {
        type_id_t wrapped = ck_wrap_escaping_closure(k, val_node, new_v, cur_v);
        if (wrapped == TYPE_ERROR) {
            return false;
        }
        if (wrapped == TYPE_UNKNOWN) {
            ck_saw_unknown(k);
            *out = cur_v;
            return true;
        }
        new_v = wrapped;
    }
    if (cur_v == TYPE_NONE) {
        *out = new_v;
        return true;
    }
    if (new_v == TYPE_NONE || cur_v == new_v || ck_type_fits_union(&k->c->types, new_v, cur_v)) {
        *out = cur_v;
        return true;
    }
    if (ck_type_fits_union(&k->c->types, cur_v, new_v)) {
        *out = new_v;
        return true;
    }
    if (ck_is_callable_type(&k->c->types, cur_v) && ck_is_callable_type(&k->c->types, new_v)) {
        type_id_t u = ck_unify_callable(k, val_node != NODE_NONE ? val_node : at, cur_v, new_v);
        if (u == TYPE_ERROR) {
            return false;
        }
        if (u == TYPE_UNKNOWN) {
            ck_saw_unknown(k);
            *out = cur_v;
            return true;
        }
        if (val_node != NODE_NONE && type_is_closure(&k->c->types, u)) {
            (void)ck_coerce_expr_to_closure(k, val_node, new_v, u);
        }
        *out = u;
        return true;
    }
    if (ck_is_map_like(&k->c->types, cur_v) && ck_is_map_like(&k->c->types, new_v)) {
        type_id_t u = ck_unify_map_types(k, val_node != NODE_NONE ? val_node : at, cur_v, new_v);
        if (u == TYPE_ERROR) {
            return false;
        }
        *out = u;
        return true;
    }
    type_id_t su = ck_unify_shape_types(k, cur_v, new_v);
    if (su == TYPE_ERROR) {
        return false;
    }
    if (su != TYPE_NONE) {
        *out = su;
        return true;
    }
    char ab[64];
    char bb[64];
    REPORT(k, val_node != NODE_NONE ? val_node : at,
           "map value has type %s, expected %s",
           ck_tname(k, new_v, ab), ck_tname(k, cur_v, bb));
    return false;
}

type_id_t ck_map_make_pending(checker_t *k, node_id_t call_at, type_id_t hint) {
    instance_id_t owner_id = (k->inst != nullptr && k->inst != k->scratch)
                                 ? k->inst->id
                                 : INSTANCE_NONE;
    map_group_t *g = nullptr;
    if (owner_id != INSTANCE_NONE) {
        for (size_t i = 0; i < k->map_groups_len; i++) {
            if (k->map_groups_items[i].owner_inst == owner_id &&
                k->map_groups_items[i].call_at == call_at) {
                uint32_t root = map_group_root(k, (uint32_t)i);
                g = &k->map_groups_items[root];
                break;
            }
        }
    }
    if (g == nullptr) {
        g = alloc_map_group(k, owner_id, call_at);
        if (g == nullptr) {
            return TYPE_ERROR;
        }
    }
    type_id_t self = g->self_type;
    if (hint != TYPE_NONE && ck_is_map_like(&k->c->types, hint)) {
        type_id_t u = ck_unify_map_types(k, call_at, self, hint);
        if (u != TYPE_ERROR) {
            return u;
        }
    }
    return self;
}

bool ck_map_query_kv(const checker_t *k, type_id_t mty, type_id_t *out_k, type_id_t *out_v) {
    if (type_is_map(&k->c->types, mty)) {
        const map_sig_t *ms = type_map_sig(&k->c->types, mty);
        if (ms == nullptr) {
            return false;
        }
        *out_k = ms->key;
        *out_v = ms->val;
        return true;
    }
    if (type_is_map_pending(&k->c->types, mty)) {
        uint32_t gid = map_group_root(k, type_map_pending_id(&k->c->types, mty));
        if ((size_t)gid >= k->map_groups_len) {
            return false;
        }
        const map_group_t *g = &k->map_groups_items[gid];
        *out_k = g->key_type;
        *out_v = g->val_type;
        return true;
    }
    return false;
}

void ck_map_mark_needed(checker_t *k, type_id_t mty, node_id_t at, bool need_k, bool need_v) {
    if (!type_is_map_pending(&k->c->types, mty)) {
        return;
    }
    uint32_t gid = map_group_root(k, type_map_pending_id(&k->c->types, mty));
    if ((size_t)gid >= k->map_groups_len) {
        return;
    }
    map_group_t *g = &k->map_groups_items[gid];
    if (need_k && g->key_needed_at == NODE_NONE) {
        g->key_needed_at = at;
    }
    if (need_v && g->val_needed_at == NODE_NONE) {
        g->val_needed_at = at;
    }
}

type_id_t ck_map_constrain_put(checker_t *k, node_id_t call_at, node_id_t key_node,
                               node_id_t val_node, type_id_t mty, type_id_t kty, type_id_t vty) {
    char kb[64];
    char vb[64];
    if (!ck_is_valid_map_key(&k->c->types, kty, 0)) {
        REPORT(k, key_node, "cannot use value of type %s as a map key",
               ck_tname(k, kty, kb));
        return TYPE_ERROR;
    }
    if (vty == TYPE_UNIT) {
        REPORT(k, val_node, "cannot store a value of type unit in a map");
        return TYPE_ERROR;
    }
    if (type_is_map(&k->c->types, mty)) {
        const map_sig_t *ms = type_map_sig(&k->c->types, mty);
        if (ms == nullptr) {
            return TYPE_ERROR;
        }
        bool key_ok = ck_type_fits_union(&k->c->types, kty, ms->key);
        if (!key_ok) {
            REPORT(k, key_node, "map key has type %s, expected %s",
                   ck_tname(k, kty, kb), ck_tname(k, ms->key, vb));
            return TYPE_ERROR;
        }
        if (type_is_closure(&k->c->types, ms->val) &&
            (type_fn_node(&k->c->types, vty) != NODE_NONE ||
             type_is_fn_pending(&k->c->types, vty))) {
            vty = ck_coerce_expr_to_closure(k, val_node, vty, ms->val);
        }
        bool val_ok = ck_type_fits_union(&k->c->types, vty, ms->val);
        if (!val_ok) {
            REPORT(k, val_node, "map value has type %s, expected %s",
                   ck_tname(k, vty, kb), ck_tname(k, ms->val, vb));
            return TYPE_ERROR;
        }
        return mty;
    }
    if (!type_is_map_pending(&k->c->types, mty)) {
        return TYPE_ERROR;
    }
    uint32_t gid = map_group_root(k, type_map_pending_id(&k->c->types, mty));
    if ((size_t)gid >= k->map_groups_len) {
        return TYPE_ERROR;
    }
    type_id_t old_k = k->map_groups_items[gid].key_type;
    type_id_t old_v = k->map_groups_items[gid].val_type;
    type_id_t next_k = old_k;
    if (!widen_map_key_types(k, old_k, kty, &next_k)) {
        k->map_groups_items[gid].has_error = true;
        return TYPE_ERROR;
    }
    type_id_t next_v = old_v;
    if (!unify_map_val_types(k, call_at, val_node, old_v, vty, &next_v)) {
        k->map_groups_items[gid].has_error = true;
        return TYPE_ERROR;
    }
    map_group_t *g = &k->map_groups_items[gid];
    if (next_k != old_k || next_v != old_v) {
        g->key_type = next_k;
        g->val_type = next_v;
        k->field_progress = true;
        ck_saw_unknown(k);
    }
    return g->self_type;
}

bool ck_map_constrain_lookup_key(checker_t *k, node_id_t key_node, type_id_t mty,
                                 type_id_t *io_kty) {
    char kb[64];
    char eb[64];
    type_id_t cur_k = TYPE_NONE;
    type_id_t cur_v = TYPE_NONE;
    if (!ck_map_query_kv(k, mty, &cur_k, &cur_v)) {
        return false;
    }
    if (cur_k != TYPE_NONE && type_is_int(cur_k) && ck_int_literal(k, key_node) != NODE_NONE) {
        *io_kty = ck_check_literal_as(k, key_node, cur_k);
    }
    type_id_t kty = *io_kty;
    if (type_is_sentinel(kty)) {
        if (kty == TYPE_UNKNOWN) {
            ck_saw_unknown(k);
        }
        return false;
    }
    if (!ck_is_valid_map_key(&k->c->types, kty, 0)) {
        REPORT(k, key_node, "cannot use value of type %s as a map key",
               ck_tname(k, kty, kb));
        return false;
    }
    if (type_is_map(&k->c->types, mty)) {
        bool key_ok = ck_type_fits_union(&k->c->types, kty, cur_k);
        if (!key_ok) {
            REPORT(k, key_node, "map key has type %s, expected %s",
                   ck_tname(k, kty, kb), ck_tname(k, cur_k, eb));
            return false;
        }
        return true;
    }
    uint32_t gid = map_group_root(k, type_map_pending_id(&k->c->types, mty));
    if ((size_t)gid >= k->map_groups_len) {
        return false;
    }
    type_id_t next_k = cur_k;
    if (!widen_map_key_types(k, cur_k, kty, &next_k)) {
        k->map_groups_items[gid].has_error = true;
        return false;
    }
    if (next_k != cur_k) {
        k->map_groups_items[gid].key_type = next_k;
        k->field_progress = true;
        ck_saw_unknown(k);
    }
    return true;
}

type_id_t ck_unify_map_types(checker_t *k, node_id_t at, type_id_t a, type_id_t b) {
    if (a == b) {
        return a;
    }
    if (type_is_map(&k->c->types, a) && type_is_map(&k->c->types, b)) {
        char ab[64];
        char bb[64];
        REPORT(k, at, "incompatible map types %s and %s",
               ck_tname(k, a, ab), ck_tname(k, b, bb));
        return TYPE_ERROR;
    }
    if (type_is_map(&k->c->types, b) && type_is_map_pending(&k->c->types, a)) {
        type_id_t tmp = a;
        a = b;
        b = tmp;
    }
    if (type_is_map(&k->c->types, a) && type_is_map_pending(&k->c->types, b)) {
        const map_sig_t *ms = type_map_sig(&k->c->types, a);
        uint32_t gid = map_group_root(k, type_map_pending_id(&k->c->types, b));
        if (ms == nullptr || (size_t)gid >= k->map_groups_len) {
            return TYPE_ERROR;
        }
        type_id_t old_k = k->map_groups_items[gid].key_type;
        type_id_t old_v = k->map_groups_items[gid].val_type;
        if (old_k != TYPE_NONE && !ck_type_fits_union(&k->c->types, old_k, ms->key)) {
            char ab[64];
            char bb[64];
            REPORT(k, at, "map key type %s does not match expected %s",
                   ck_tname(k, old_k, ab), ck_tname(k, ms->key, bb));
            k->map_groups_items[gid].has_error = true;
            return TYPE_ERROR;
        }
        type_id_t next_v = ms->val;
        if (old_v != TYPE_NONE && !unify_map_val_types(k, at, NODE_NONE, ms->val, old_v, &next_v)) {
            k->map_groups_items[gid].has_error = true;
            return TYPE_ERROR;
        }
        if (next_v != ms->val) {
            char ab[64];
            char bb[64];
            REPORT(k, at, "map value type %s does not match expected %s",
                   ck_tname(k, old_v, ab), ck_tname(k, ms->val, bb));
            k->map_groups_items[gid].has_error = true;
            return TYPE_ERROR;
        }
        if (old_k != ms->key || old_v != ms->val) {
            k->map_groups_items[gid].key_type = ms->key;
            k->map_groups_items[gid].val_type = ms->val;
            k->field_progress = true;
            ck_saw_unknown(k);
        }
        return a;
    }
    if (!type_is_map_pending(&k->c->types, a) || !type_is_map_pending(&k->c->types, b)) {
        return TYPE_ERROR;
    }
    uint32_t ga = map_group_root(k, type_map_pending_id(&k->c->types, a));
    uint32_t gb = map_group_root(k, type_map_pending_id(&k->c->types, b));
    if ((size_t)ga >= k->map_groups_len || (size_t)gb >= k->map_groups_len) {
        return TYPE_ERROR;
    }
    if (ga == gb) {
        return k->map_groups_items[ga].self_type;
    }
    /* Merge higher id into lower id for determinism across passes. */
    if (ga > gb) {
        uint32_t tmp = ga;
        ga = gb;
        gb = tmp;
    }
    type_id_t ka = k->map_groups_items[ga].key_type;
    type_id_t kb_ty = k->map_groups_items[gb].key_type;
    type_id_t va = k->map_groups_items[ga].val_type;
    type_id_t vb_ty = k->map_groups_items[gb].val_type;
    type_id_t next_k = ka;
    if (!widen_map_key_types(k, ka, kb_ty, &next_k)) {
        k->map_groups_items[ga].has_error = true;
        return TYPE_ERROR;
    }
    type_id_t next_v = va;
    if (!unify_map_val_types(k, at, NODE_NONE, va, vb_ty, &next_v)) {
        k->map_groups_items[ga].has_error = true;
        return TYPE_ERROR;
    }
    map_group_t *ra = &k->map_groups_items[ga];
    map_group_t *rb = &k->map_groups_items[gb];
    ra->key_type = next_k;
    ra->val_type = next_v;
    if (ra->key_needed_at == NODE_NONE) {
        ra->key_needed_at = rb->key_needed_at;
    }
    if (ra->val_needed_at == NODE_NONE) {
        ra->val_needed_at = rb->val_needed_at;
    }
    ra->has_error = ra->has_error || rb->has_error;
    rb->merged_into = ga;
    k->field_progress = true;
    ck_saw_unknown(k);
    return ra->self_type;
}
