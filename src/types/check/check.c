/*
 * types/check/check.c - Shape field init, cycle checks, return fixpoint,
 * and public check entry points.
 */

#include "types/check/internal.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "modules/loader.h"

/* Allocates shape field type tables and evaluates default field initializers. */
static bool init_shape_fields(checker_t *k) {
    check_t *c = k->c;
    size_t nshapes = c->names.shapes.len;
    if (nshapes == 0) {
        return true;
    }
    c->shape_field_types = arena_alloc_zeroed(c->arena, nshapes * sizeof *c->shape_field_types);
    k->field_saw_literal = arena_alloc_zeroed(c->arena, nshapes * sizeof *k->field_saw_literal);
    k->shape_cap = nshapes;
    if (c->shape_field_types == nullptr || k->field_saw_literal == nullptr) {
        ck_set_oom(k);
        return false;
    }
    for (size_t s = 0; s < nshapes; s++) {
        const shape_info_t *shape = &c->names.shapes.items[s];
        if (shape->nfields == 0) {
            continue;
        }
        c->shape_field_types[s] = ck_alloc_u32(c->arena, shape->nfields);
        k->field_saw_literal[s] = arena_alloc_zeroed(c->arena, shape->nfields * sizeof(bool));
        if (c->shape_field_types[s] == nullptr || k->field_saw_literal[s] == nullptr) {
            ck_set_oom(k);
            return false;
        }
        ck_fill_u32(c->shape_field_types[s], shape->nfields, TYPE_UNKNOWN);
    }
    if (!ck_ensure_scratch(k)) {
        return false;
    }
    for (size_t s = 0; s < nshapes && !c->oom; s++) {
        const shape_info_t *shape = &c->names.shapes.items[s];
        for (size_t m = 0; m < shape->members.len && !c->oom; m++) {
            const shape_member_t *mem = &shape->members.items[m];
            if (mem->kind != MEMBER_FIELD || !mem->has_default ||
                mem->default_expr == NODE_NONE) {
                continue;
            }
            fn_instance_t *outer = k->inst;
            k->inst = k->scratch;
            k->scratch->diags.len = 0;
            type_id_t ty = ck_check_expr(k, mem->default_expr);
            node_id_t bad = ck_non_constant(k, mem->default_expr);
            if (bad != NODE_NONE) {
                REPORT(k, bad, NOT_CONSTANT_DEFAULT_FMT, STR_ARG(mem->name),
                       STR_ARG(shape->name));
            }
            for (size_t d = 0; d < k->scratch->diags.len && !c->oom; d++) {
                if (!array_push(c->arena, &k->persist, k->scratch->diags.items[d]) ||
                    !array_push(c->arena, &k->persist_from, INSTANCE_NONE)) {
                    ck_set_oom(k);
                }
            }
            k->scratch->diags.len = 0;
            k->inst = outer;
            if (ty == TYPE_UNIT) {
                REPORT_PERSIST(k, nullptr, mem->default_expr,
                               "field '%.*s' of shape '%.*s' cannot have type unit",
                               STR_ARG(mem->name), STR_ARG(shape->name));
                ty = TYPE_ERROR;
            } else if (type_fn_node(&c->types, ty) != NODE_NONE) {
                ty = ck_wrap_escaping_closure(k, mem->default_expr, ty, TYPE_NONE);
            }
            if (type_is_sentinel(ty)) {
                ty = TYPE_ERROR;
            }
            c->shape_field_types[s][mem->field_index] = ty;
        }
    }
    return !c->oom;
}

/* Detects value-containment cycles among shapes using 3-color DFS. */
static bool shape_cycle_dfs(checker_t *k, shape_id_t sid, uint8_t *color) {
    color[sid] = 1;
    shape_info_t *shape = &k->c->names.shapes.items[sid];
    bool in_cycle = false;
    for (size_t m = 0; m < shape->members.len; m++) {
        const shape_member_t *mem = &shape->members.items[m];
        if (mem->kind != MEMBER_FIELD) {
            continue;
        }
        type_id_t ft = k->c->shape_field_types[sid][mem->field_index];
        if (!type_is_shape(&k->c->types, ft)) {
            continue;
        }
        shape_id_t child = type_shape_id(&k->c->types, ft);
        if (color[child] == 1) {
            in_cycle = true;
        } else if (color[child] == 0 && shape_cycle_dfs(k, child, color)) {
            in_cycle = true;
        }
    }
    color[sid] = 2;
    if (in_cycle && !shape->cyclic) {
        shape->cyclic = true;
        REPORT_PERSIST(k, nullptr, shape->decl, "shape '%.*s' contains itself by value",
                       STR_ARG(shape->name));
    }
    return in_cycle;
}

static void check_shape_cycles(checker_t *k) {
    size_t nshapes = k->c->names.shapes.len;
    if (nshapes == 0) {
        return;
    }
    uint8_t *color = arena_alloc_zeroed(k->c->arena, nshapes);
    if (color == nullptr) {
        ck_set_oom(k);
        return;
    }
    for (size_t s = 0; s < nshapes && !k->c->oom; s++) {
        if (color[s] == 0) {
            (void)shape_cycle_dfs(k, (shape_id_t)s, color);
        }
    }
}

/*
 * Repeats check_pass() on instances that saw TYPE_UNKNOWN (callees before
 * callers) until no return type or shape field type changes and no new
 * instance is created.
 * When stuck, settles any unknown shape field that saw an untagged integer
 * literal to i64, then unknown instances with an untagged literal `^` to
 * i64 or an already-diagnosed `^` to TYPE_ERROR; whatever remains unknown
 * reports one "cannot infer" error and gets TYPE_ERROR, followed by another
 * fixpoint pass so callers do not cascade.
 */
static void resolve_unknown_returns(checker_t *k) {
    check_t *c = k->c;
    for (size_t round = 0; round <= (size_t)CHECK_MAX_INSTANCES * 2 + 64 && !c->oom; round++) {
        ck_sync_closure_spawns(k);
        bool progress = k->field_progress;
        k->field_progress = false;
        for (size_t i = c->instances.len; i-- > 0 && !c->oom;) {
            fn_instance_t *inst = c->instances.items[i];
            if (!inst->saw_unknown) {
                continue;
            }
            type_id_t before = inst->return_type;
            size_t count = c->instances.len;
            ck_run_passes(k, inst);
            if (before != inst->return_type || c->instances.len != count || k->field_progress) {
                progress = true;
            }
        }
        if (progress || c->oom) {
            continue;
        }
        bool has_unknown = false;
        bool settled_quiet = false;
        for (size_t s = 0; s < c->names.shapes.len && !c->oom; s++) {
            const shape_info_t *shape = &c->names.shapes.items[s];
            for (uint32_t f = 0; f < shape->nfields; f++) {
                if (c->shape_field_types[s][f] != TYPE_UNKNOWN) {
                    continue;
                }
                has_unknown = true;
                if (k->field_saw_literal[s][f]) {
                    c->shape_field_types[s][f] = TYPE_I64;
                    settled_quiet = true;
                }
            }
        }
        for (size_t i = 0; i < c->instances.len && !c->oom; i++) {
            fn_instance_t *inst = c->instances.items[i];
            if (inst->return_type != TYPE_UNKNOWN) {
                continue;
            }
            has_unknown = true;
            if ((inst->has_err_return && !ck_is_main(inst)) || inst->is_option) {
                if (inst->ok_type == TYPE_UNKNOWN && inst->returned_literal) {
                    inst->ok_type = TYPE_I64;
                    inst->saw_unknown = true;
                    settled_quiet = true;
                }
                if (inst->has_err_return && !ck_is_main(inst) &&
                    inst->err_type == TYPE_UNKNOWN && inst->returned_err_literal) {
                    inst->err_type = TYPE_I64;
                    inst->saw_unknown = true;
                    settled_quiet = true;
                }
                if (inst->returned_error) {
                    ck_fail_return(k, inst);
                    inst->saw_unknown = true;
                    settled_quiet = true;
                }
                continue;
            }
            if (inst->returned_literal) {
                inst->return_type = TYPE_I64;
                inst->saw_unknown = true;
                settled_quiet = true;
            } else if (inst->returned_error) {
                ck_fail_return(k, inst);
                inst->saw_unknown = true;
                settled_quiet = true;
            }
        }
        if (!has_unknown || c->oom) {
            return;
        }
        if (settled_quiet) {
            continue;
        }
        bool reported_field = false;
        for (size_t s = 0; s < c->names.shapes.len && !c->oom; s++) {
            const shape_info_t *shape = &c->names.shapes.items[s];
            for (size_t m = 0; m < shape->members.len && !c->oom; m++) {
                const shape_member_t *mem = &shape->members.items[m];
                if (mem->kind != MEMBER_FIELD ||
                    c->shape_field_types[s][mem->field_index] != TYPE_UNKNOWN) {
                    continue;
                }
                REPORT_PERSIST(k, nullptr, mem->decl,
                               "cannot infer the type of field '%.*s' of shape '%.*s'",
                               STR_ARG(mem->name), STR_ARG(shape->name));
                c->shape_field_types[s][mem->field_index] = TYPE_ERROR;
                reported_field = true;
            }
        }
        bool reported_fn = false;
        for (size_t i = 1; i < c->instances.len && !c->oom; i++) {
            fn_instance_t *inst = c->instances.items[i];
            if (inst->return_type != TYPE_UNKNOWN) {
                continue;
            }
            const char *who = ck_fn_label(k, inst);
            REPORT_PERSIST(k, inst, ck_inst_info(k, inst)->node,
                           "cannot infer the return type of %s: every '^' depends on its own result",
                           who);
            ck_fail_return(k, inst);
            inst->saw_unknown = true;
            reported_fn = true;
        }
        if (!reported_field && !reported_fn && !c->oom &&
            c->instances.items[0]->return_type == TYPE_UNKNOWN) {
            fn_instance_t *main_inst = c->instances.items[0];
            REPORT_PERSIST(k, main_inst, 0,
                           "cannot infer the return type of the script: every '^' depends on its own result");
            ck_fail_return(k, main_inst);
            main_inst->saw_unknown = true;
        }
    }
}

static check_t check_common(arena_t *arena, const ast_t *ast,
                            const struct module_graph_t *mods, diag_array_t *diags) {
    check_t c = {.ast = ast, .arena = arena};
    if (arena == nullptr || ast == nullptr || ast->oom || ast->nodes.len == 0) {
        c.oom = true;
        return c;
    }
    map_init(&c.index, arena);
    if (!type_table_init(&c.types, arena)) {
        c.oom = true;
        return c;
    }
    c.names = mods != nullptr ? resolve_modules(arena, mods, diags)
                              : resolve_file(arena, ast, diags);
    if (c.names.oom) {
        c.oom = true;
        return c;
    }
    if (c.names.shapes.len > 0) {
        type_table_set_shape_names(&c.types, c.names.shape_names, (uint32_t)c.names.shapes.len);
    }
    c.has_errors = c.names.has_errors;

    checker_t k = {.c = &c, .result_type = TYPE_NONE};
    map_init(&k.anon_shapes, arena);
    str_t key = {0};
    if (!ck_build_key(&k, 0, nullptr, 0, nullptr, 0, &key)) {
        c.oom = true;
        return c;
    }
    k.main = ck_new_instance(&k, 0, nullptr, 0, nullptr, 0, key);
    if (k.main == nullptr) {
        return c;
    }
    if (!init_shape_fields(&k)) {
        return c;
    }
    k.inst = k.main;
    ck_check_new_instance(&k, k.main, 0);
    ck_specialize_invariants(&k);
    resolve_unknown_returns(&k);
    ck_finalize_fn_groups(&k);
    ck_check_purity(&k);
    check_shape_cycles(&k);

    /*
     * Transient errors from an earlier fixpoint pass are cleared when an
     * instance is re-checked (`inst->diags.len = 0`). Recompute `has_errors`
     * from the surviving diagnostics so a resolved program cannot exit 1
     * silently with no messages.
     */
    bool has_diags = c.names.has_errors || k.persist.len > 0;
    for (size_t i = 0; i < c.instances.len && !has_diags; i++) {
        const fn_instance_t *inst = c.instances.items[i];
        if (inst->kept.len > 0 || inst->diags.len > 0) {
            has_diags = true;
        }
    }
    c.has_errors = has_diags;

    if (diags != nullptr && !c.oom) {
        map_t seen;
        map_init(&seen, arena);
        ck_merge_diags(&k, &seen, &k.persist, &k.persist_from, nullptr, diags);
        for (size_t i = 0; i < c.instances.len && !c.oom; i++) {
            const fn_instance_t *inst = c.instances.items[i];
            ck_merge_diags(&k, &seen, &inst->kept, nullptr, inst, diags);
            ck_merge_diags(&k, &seen, &inst->diags, nullptr, inst, diags);
        }
    }
    return c;
}

check_t check_file(arena_t *arena, const ast_t *ast, diag_array_t *diags) {
    return check_common(arena, ast, nullptr, diags);
}

check_t check_modules(arena_t *arena, const struct module_graph_t *mods, diag_array_t *diags) {
    if (mods == nullptr) {
        check_t c = {.oom = true};
        return c;
    }
    return check_common(arena, &mods->ast, mods, diags);
}

const fn_instance_t *check_instance(const check_t *check, instance_id_t id) {
    if (check == nullptr || check->oom || id == INSTANCE_NONE || id >= check->instances.len) {
        return nullptr;
    }
    return check->instances.items[id];
}

instance_id_t check_find_instance(const check_t *check, inst_key_t key) {
    if (check == nullptr || check->oom || (key.nargs > 0 && key.args == nullptr) ||
        (key.ncaps > 0 && key.cap_types == nullptr)) {
        return INSTANCE_NONE;
    }
    if (key.nargs + key.ncaps <= 8) {
        uint32_t buf[9];
        buf[0] = key.fn.node;
        for (uint32_t i = 0; i < key.nargs; i++) {
            buf[1 + i] = key.args[i];
        }
        for (uint32_t i = 0; i < key.ncaps; i++) {
            buf[1 + key.nargs + i] = key.cap_types[i];
        }
        str_t slice = {.ptr = (const char *)buf,
                       .len = (1 + (size_t)key.nargs + key.ncaps) * sizeof(uint32_t)};
        void *found = nullptr;
        if (map_lookup(&check->index, slice, &found)) {
            return ((const fn_instance_t *)found)->id;
        }
        return INSTANCE_NONE;
    }
    for (size_t i = 0; i < check->instances.len; i++) {
        const fn_instance_t *inst = check->instances.items[i];
        if (inst->key.fn.node != key.fn.node || inst->key.nargs != key.nargs ||
            inst->key.ncaps != key.ncaps) {
            continue;
        }
        if ((key.nargs == 0 ||
             memcmp(inst->key.args, key.args, (size_t)key.nargs * sizeof *key.args) == 0) &&
            (key.ncaps == 0 ||
             memcmp(inst->key.cap_types, key.cap_types,
                    (size_t)key.ncaps * sizeof *key.cap_types) == 0)) {
            return inst->id;
        }
    }
    return INSTANCE_NONE;
}

type_id_t check_type_of(const check_t *check, instance_id_t id, node_id_t node) {
    const fn_instance_t *inst = check_instance(check, id);
    if (inst == nullptr || node < inst->lo || node - inst->lo >= inst->count) {
        return TYPE_NONE;
    }
    return inst->types[node - inst->lo];
}

symbol_id_t check_symbol_of(const check_t *check, instance_id_t id, node_id_t node) {
    if (check_type_of(check, id, node) == TYPE_NONE) {
        return SYMBOL_NONE;
    }
    const ast_node_t *n = ast_get(check->ast, node);
    if (n == nullptr || (n->kind != AST_IDENT && n->kind != AST_BIND_ITEM &&
                         n->kind != AST_EFFECT && n->kind != AST_SPAWN && n->kind != AST_JOIN &&
                         !(n->kind == AST_FIELD &&
                           (check->names.flags[node] & RESOLVE_F_MOD_REF) != 0))) {
        return SYMBOL_NONE;
    }
    return check->names.symbol_of[node];
}

instance_id_t check_call_target(const check_t *check, instance_id_t id, node_id_t node) {
    const fn_instance_t *inst = check_instance(check, id);
    if (inst == nullptr || node < inst->lo || node - inst->lo >= inst->count) {
        return INSTANCE_NONE;
    }
    return inst->targets[node - inst->lo];
}

bool check_effect_wraps_result(const check_t *check, instance_id_t id, node_id_t node) {
    const fn_instance_t *inst = check_instance(check, id);
    if (inst == nullptr || inst->node_flags == nullptr || node < inst->lo ||
        node - inst->lo >= inst->count) {
        return false;
    }
    return (inst->node_flags[node - inst->lo] & CHECK_F_EFFECT_RESULT) != 0;
}

bool check_effect_wraps_option(const check_t *check, instance_id_t id, node_id_t node) {
    const fn_instance_t *inst = check_instance(check, id);
    if (inst == nullptr || inst->node_flags == nullptr || node < inst->lo ||
        node - inst->lo >= inst->count) {
        return false;
    }
    return (inst->node_flags[node - inst->lo] & CHECK_F_EFFECT_OPTION) != 0;
}

bool check_join_unwraps(const check_t *check, instance_id_t id, node_id_t node) {
    const fn_instance_t *inst = check_instance(check, id);
    if (inst == nullptr || inst->node_flags == nullptr || node < inst->lo ||
        node - inst->lo >= inst->count) {
        return false;
    }
    return (inst->node_flags[node - inst->lo] & CHECK_F_JOIN_UNWRAP) != 0;
}

bool check_spawn_has_child_err(const check_t *check, instance_id_t id, node_id_t node) {
    const fn_instance_t *inst = check_instance(check, id);
    if (inst == nullptr || inst->node_flags == nullptr || node < inst->lo ||
        node - inst->lo >= inst->count) {
        return false;
    }
    return (inst->node_flags[node - inst->lo] & CHECK_F_SPAWN_CHILD_ERR) != 0;
}

type_id_t check_join_owned_err(const check_t *check, instance_id_t id, node_id_t node) {
    const fn_instance_t *inst = check_instance(check, id);
    if (inst == nullptr || inst->join_err_types == nullptr || node < inst->lo ||
        node - inst->lo >= inst->count) {
        return TYPE_NEVER;
    }
    type_id_t t = inst->join_err_types[node - inst->lo];
    return t == TYPE_NONE ? TYPE_NEVER : t;
}

type_id_t check_field_type(const check_t *check, shape_id_t sid, uint32_t field_index) {
    if (check == nullptr || check->oom || check->shape_field_types == nullptr ||
        sid == SHAPE_NONE || (size_t)sid >= check->names.shapes.len) {
        return TYPE_NONE;
    }
    const shape_info_t *shape = &check->names.shapes.items[sid];
    if (field_index >= shape->nfields) {
        return TYPE_NONE;
    }
    return check->shape_field_types[sid][field_index];
}

const interp_info_t *check_interp_of(const check_t *check, node_id_t node) {
    if (check == nullptr || check->oom || check->names.interp_of == nullptr ||
        node >= check->ast->nodes.len) {
        return nullptr;
    }
    return check->names.interp_of[node];
}

const interp_instance_t *check_interp_instance(const check_t *check, instance_id_t id,
                                               node_id_t node) {
    const fn_instance_t *inst = check_instance(check, id);
    if (inst == nullptr || inst->interp_types == nullptr || node < inst->lo ||
        node - inst->lo >= inst->count) {
        return nullptr;
    }
    return inst->interp_types[node - inst->lo];
}

local_slot_t check_slot_of(const check_t *check, instance_id_t id, node_id_t node) {
    symbol_id_t symbol = check_symbol_of(check, id, node);
    if (symbol == SYMBOL_NONE) {
        return LOCAL_SLOT_NONE;
    }
    const symbol_t *sym = &check->names.symbols.items[symbol];
    const ast_node_t *n = ast_get(check->ast, node);
    /* An identifier is a binding only when it is the parameter itself. */
    if (n->kind == AST_IDENT && sym->decl != node) {
        return LOCAL_SLOT_NONE;
    }
    return sym->slot;
}

