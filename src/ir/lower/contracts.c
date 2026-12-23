/*
 * ir/lower/contracts.c - Contract clauses as IR.
 *
 * Every clause is lowered twice:
 *
 *   - inline, where it must hold, ending in IR_CHECK: preconditions at
 *     entry, postconditions before each return (on the payload, before it
 *     is wrapped into a result), loop invariants before the loop and at the
 *     end of each iteration, shape invariants (a call of the hidden method)
 *     after a literal and after each field write;
 *   - alone, as a predicate in ir_module_t.clauses, which the verifier
 *     evaluates to assume it, or to prove it at a call.
 *
 * A postcondition sees each parameter as it was on entry, so one that the
 * body assigns is copied there first.
 */

#include "ir/lower/internal.h"

#include "modules/loader.h"

/* Appends `s` to `buf`, folding a newline and the indentation after it into one space. */
static size_t append_folded(char *buf, size_t at, str_t s) {
    for (size_t i = 0; i < s.len; i++) {
        char ch = s.ptr[i];
        if (ch == '\n' || ch == '\r' || ch == '\t') {
            if (at > 0 && buf[at - 1] != ' ') {
                buf[at++] = ' ';
            }
            while (i + 1 < s.len && (s.ptr[i + 1] == ' ' || s.ptr[i + 1] == '\t' ||
                                     s.ptr[i + 1] == '\n' || s.ptr[i + 1] == '\r')) {
                i++;
            }
            continue;
        }
        buf[at++] = ch;
    }
    return at;
}

/* Interns "file:line: <who> failed: <clause>", the message of a failed check of `clause`. */
static uint32_t check_message(lower_t *l, node_id_t clause, const char *what, str_t who) {
    const ast_t *ast = l->check->ast;
    const ast_node_t *node = ast_get(ast, clause);
    const token_t *tok = node != nullptr ? ast_token(ast, node->first_token) : nullptr;
    uint32_t line = tok != nullptr ? tok->line : 0;
    const char *path = module_path_for_node(l->check->names.mods, clause, nullptr);
    if (path != nullptr) {
        const char *slash = strrchr(path, '/');
        path = slash != nullptr ? slash + 1 : path;
    }
    str_t text = ast_node_text(ast, clause);
    size_t cap = text.len + who.len + strlen(what) + (path != nullptr ? strlen(path) : 0) + 64;
    char *buf = arena_alloc(l->arena, cap);
    if (buf == nullptr) {
        l->oom = true;
        return 0;
    }
    int n = path != nullptr ? snprintf(buf, cap, "%s:%" PRIu32 ": %s", path, line, what)
                            : snprintf(buf, cap, "line %" PRIu32 ": %s", line, what);
    size_t at = n > 0 ? (size_t)n : 0;
    if (who.len > 0) {
        at += (size_t)snprintf(buf + at, cap - at, " '%.*s'", STR_ARG(who));
    }
    at += (size_t)snprintf(buf + at, cap - at, " failed: ");
    at = append_folded(buf, at, text);
    return lw_intern_string(l, (str_t){.ptr = buf, .len = at});
}

static uint32_t add_clause(lower_t *l, ir_clause_t clause) {
    uint32_t id = (uint32_t)l->mod->clauses.len;
    if (!array_push(l->arena, &l->mod->clauses, clause)) {
        l->oom = true;
    }
    return id;
}

static void list_push(lower_t *l, ir_clause_list_t *list, uint32_t id) {
    if (!array_push(l->arena, list, id)) {
        l->oom = true;
    }
}

/* Emits the clause's own expression and returns its value. */
static ir_val_t lower_clause_expr(lower_t *l, node_id_t clause) {
    const ast_node_t *node = ast_get(l->check->ast, clause);
    if (node == nullptr || node->kind != AST_CONTRACT) {
        lw_fail(l, "missing contract clause #%" PRIu32, clause);
        return IR_VAL_NONE;
    }
    node_id_t outer = l->node;
    l->node = clause;
    ir_val_t v = lw_lower_expr(l, node->a);
    l->node = outer;
    return v;
}

/*
 * The check is recorded at the statement that runs it (a return, a
 * construction), so that `xo verify` can say where a clause breaks; at the
 * clause itself when there is none, as on entry.
 */
static void emit_check(lower_t *l, uint32_t clause, ir_val_t cond, node_id_t node) {
    node_id_t outer = l->node;
    l->node = outer != NODE_NONE ? outer : node;
    ir_inst_t in = {
        .op = IR_CHECK,
        .tok_op = TOK_EOF,
        .type = TYPE_UNIT,
        .aux_type = TYPE_NONE,
        .check = {.operand = cond, .clause = clause},
    };
    (void)lw_emit_inst(l, in, false);
    l->node = outer;
}

void lw_check_clauses(lower_t *l, const ir_clause_list_t *clauses) {
    for (size_t i = 0; i < clauses->len && !l->oom && l->error == nullptr; i++) {
        uint32_t id = clauses->items[i];
        node_id_t node = l->mod->clauses.items[id].node;
        ir_val_t v = lower_clause_expr(l, node);
        emit_check(l, id, v, node);
    }
}

ir_val_t lw_load_result(lower_t *l) {
    if (l->result_slot == UINT32_MAX) {
        lw_fail(l, "'.' used where nothing is returned");
        return IR_VAL_NONE;
    }
    return lw_emit_load_slot(l, l->result_slot, l->result_type);
}

/*
 * Lowers `clause` alone into a predicate over a copy of the current slots.
 * With `result` not TYPE_NONE it is a postcondition, and takes `.` as an
 * extra parameter of that type.
 */
static ir_fn_t *lower_predicate(lower_t *l, node_id_t clause, type_id_t result,
                                ir_slot_id_t *result_slot) {
    ir_fn_t *owner = l->fn;
    ir_fn_t *pred = arena_new(l->arena, ir_fn_t);
    uint32_t nparams = owner->nparams + 1;
    ir_slot_id_t *params = arena_alloc(l->arena, nparams * sizeof *params);
    if (pred == nullptr || params == nullptr) {
        l->oom = true;
        return nullptr;
    }
    *pred = (ir_fn_t){
        .id = owner->id,
        .name = owner->name,
        .params = params,
        .nparams = owner->nparams,
        .return_type = TYPE_BOOL,
        .is_method = owner->is_method,
        .shape = owner->shape,
        .recv_slot = owner->recv_slot,
        .node = owner->node,
    };
    for (uint32_t i = 0; i < owner->nparams; i++) {
        params[i] = owner->params[i];
    }
    for (size_t i = 0; i < owner->slots.len; i++) {
        if (!array_push(l->arena, &pred->slots, owner->slots.items[i])) {
            l->oom = true;
            return nullptr;
        }
    }

    blk_build_array_t outer_blocks = l->blocks;
    val_def_array_t outer_defs = l->defs;
    ir_block_id_t outer_bb = l->cur_bb;
    size_t outer_scopes = l->scope_stack.len;
    size_t outer_effects = l->effects.len;
    bool outer_post = l->in_post;
    ir_slot_id_t outer_slot = l->result_slot;
    type_id_t outer_type = l->result_type;
    bool outer_entry = l->use_entry;

    l->fn = pred;
    l->blocks = (blk_build_array_t){0};
    l->defs = (val_def_array_t){0};
    l->scope_stack.len = 0;
    l->effects.len = 0;
    l->use_entry = false;
    l->in_post = result != TYPE_NONE;
    l->result_slot = UINT32_MAX;
    l->result_type = result;
    l->cur_bb = lw_new_block(l, "entry");
    if (result != TYPE_NONE && result != TYPE_UNIT) {
        l->result_slot = lw_alloc_temp_slot(l, result);
        params[pred->nparams++] = l->result_slot;
    }
    if (result_slot != nullptr) {
        *result_slot = l->result_slot;
    }
    ir_val_t v = lower_clause_expr(l, clause);
    lw_emit_ret(l, v);
    lw_finalize_fn(l);

    l->fn = owner;
    l->blocks = outer_blocks;
    l->defs = outer_defs;
    l->cur_bb = outer_bb;
    l->scope_stack.len = outer_scopes;
    l->effects.len = outer_effects;
    l->in_post = outer_post;
    l->result_slot = outer_slot;
    l->result_type = outer_type;
    l->use_entry = outer_entry;
    return pred;
}

/* Registers `clause` of the current function, with its predicate. */
static uint32_t add_fn_clause(lower_t *l, ir_clause_kind_t kind, node_id_t clause,
                              type_id_t result, const char *what, str_t who) {
    ir_clause_t c = {
        .kind = kind,
        .node = clause,
        .method = INSTANCE_NONE,
        .result_slot = UINT32_MAX,
        .nshared = (uint32_t)l->fn->slots.len,
    };
    c.msg = check_message(l, clause, what, who);
    c.pred = lower_predicate(l, clause, result, &c.result_slot);
    return add_clause(l, c);
}

/* True when parameter symbol `sym` is assigned somewhere in the function. */
static bool param_assigned(const lower_t *l, symbol_id_t sym) {
    const ast_t *ast = l->check->ast;
    for (node_id_t id = l->info->lo; id <= l->info->hi && id < ast->nodes.len; id++) {
        const ast_node_t *node = ast_get(ast, id);
        if (node->kind == AST_BIND_ITEM) {
            if ((l->check->names.flags[id] & RESOLVE_F_ASSIGN) != 0 &&
                l->check->names.symbol_of[id] == sym) {
                return true;
            }
            continue;
        }
        if (node->kind != AST_ASSIGN) {
            continue;
        }
        /* `~ p = v` or `~ p.a.b = v`; an element write changes no slot. */
        node_id_t root = node->a;
        const ast_node_t *target = ast_get(ast, root);
        while (target != nullptr && target->kind == AST_FIELD) {
            root = target->a;
            target = ast_get(ast, root);
        }
        if (target != nullptr && target->kind == AST_IDENT &&
            l->check->names.symbol_of[root] == sym) {
            return true;
        }
    }
    return false;
}

/* Copies each parameter the body assigns, for postconditions to read. */
static void snapshot_params(lower_t *l) {
    node_list_t params = ast_kids(l->check->ast, l->info->node);
    for (uint32_t i = 0; i < params.len; i++) {
        symbol_id_t sym = l->check->names.symbol_of[params.items[i]];
        if (sym == SYMBOL_NONE || !param_assigned(l, sym)) {
            continue;
        }
        uint32_t slot = l->check->names.symbols.items[sym].slot.index;
        if (slot >= l->inst->nslots) {
            continue;
        }
        if (l->entry_slots == nullptr) {
            l->entry_slots = arena_alloc(l->arena, l->inst->nslots * sizeof *l->entry_slots);
            if (l->entry_slots == nullptr) {
                l->oom = true;
                return;
            }
            memset(l->entry_slots, 0xFF, l->inst->nslots * sizeof *l->entry_slots);
        }
        type_id_t ty = l->inst->slot_types[slot];
        ir_slot_id_t copy = lw_alloc_temp_slot(l, ty);
        lw_emit_store_slot(l, copy, lw_emit_load_slot(l, slot, ty));
        l->entry_slots[slot] = copy;
    }
}

void lw_lower_entry_contracts(lower_t *l) {
    l->entry_slots = nullptr;
    const ast_node_t *fn = ast_get(l->check->ast, l->info->node);
    if (l->is_main || fn == nullptr || fn->kind != AST_FUNCTION || fn->b == NODE_NONE) {
        return;
    }
    const result_sig_t *rs = (l->inst->has_err_return &&
                              type_is_result(&l->check->types, l->inst->return_type))
                                 ? type_result_sig(&l->check->types, l->inst->return_type)
                                 : nullptr;
    type_id_t ok = rs != nullptr ? rs->ok : l->inst->return_type;
    type_id_t err = rs != nullptr ? rs->err : TYPE_NONE;
    node_list_t clauses = ast_kids(l->check->ast, fn->b);
    for (uint32_t i = 0; i < clauses.len && !l->oom && l->error == nullptr; i++) {
        const ast_node_t *clause = ast_get(l->check->ast, clauses.items[i]);
        if (clause == nullptr || clause->kind != AST_CONTRACT) {
            continue;
        }
        node_id_t id = clauses.items[i];
        if (clause->op == TOK_QUESTION) {
            list_push(l, &l->fn->preconds,
                      add_fn_clause(l, IR_CLAUSE_REQUIRES, id, TYPE_NONE, "precondition of",
                                    l->fn->name));
        } else if (clause->op == TOK_CARET) {
            list_push(l, &l->fn->ok_posts,
                      add_fn_clause(l, IR_CLAUSE_ENSURES, id, ok, "postcondition of",
                                    l->fn->name));
        } else {
            list_push(l, &l->fn->err_posts,
                      add_fn_clause(l, IR_CLAUSE_ENSURES_ERR, id, err, "error postcondition of",
                                    l->fn->name));
        }
    }
    if (l->fn->ok_posts.len > 0 || l->fn->err_posts.len > 0) {
        snapshot_params(l);
    }
    lw_check_clauses(l, &l->fn->preconds);
}

/* Checks `posts` on the value in `slot` (UINT32_MAX for none). */
static void check_posts(lower_t *l, const ir_clause_list_t *posts, ir_slot_id_t slot,
                        type_id_t ty) {
    if (posts->len == 0) {
        return;
    }
    size_t outer_narrow = l->narrow_stack.len;
    size_t outer_recv = l->recv_stack.len;
    l->narrow_stack.len = 0;
    l->recv_stack.len = 0;
    l->in_post = true;
    l->result_slot = slot;
    l->result_type = ty;
    l->use_entry = true;
    lw_check_clauses(l, posts);
    l->in_post = false;
    l->result_slot = UINT32_MAX;
    l->use_entry = false;
    l->narrow_stack.len = outer_narrow;
    l->recv_stack.len = outer_recv;
}

ir_val_t lw_lower_postconditions(lower_t *l, ir_val_t val, type_id_t ty, bool err) {
    if (l->is_main || l->oom || l->error != nullptr) {
        return val;
    }
    const ir_clause_list_t *posts = err ? &l->fn->err_posts : &l->fn->ok_posts;
    if (posts->len == 0) {
        return val;
    }
    /* The checks can branch, so the value waits in a slot. */
    ir_slot_id_t slot = UINT32_MAX;
    if (ty != TYPE_UNIT && val != IR_VAL_NONE) {
        slot = lw_alloc_temp_slot(l, ty);
        lw_emit_store_slot(l, slot, val);
    }
    check_posts(l, posts, slot, ty);
    if (slot != UINT32_MAX) {
        return lw_emit_load_slot(l, slot, ty);
    }
    if (ty == TYPE_UNIT && val != IR_VAL_NONE) {
        ir_inst_t unit = {.op = IR_CONST_UNIT, .tok_op = TOK_EOF, .type = TYPE_UNIT,
                          .aux_type = TYPE_NONE};
        return lw_emit_inst(l, unit, true);
    }
    return val;
}

ir_clause_list_t lw_loop_invariants(lower_t *l, node_id_t loop) {
    ir_clause_list_t list = {0};
    node_list_t clauses = ast_kids(l->check->ast, loop);
    str_t who = l->is_main ? (str_t){0} : l->fn->name;
    for (uint32_t i = 0; i < clauses.len && !l->oom && l->error == nullptr; i++) {
        list_push(l, &list,
                  add_fn_clause(l, IR_CLAUSE_LOOP, clauses.items[i], TYPE_NONE,
                                who.len > 0 ? "loop invariant in" : "loop invariant", who));
    }
    return list;
}

void lw_add_loop(lower_t *l, ir_loop_t loop) {
    if (!array_push(l->arena, &l->fn->loops, loop)) {
        l->oom = true;
    }
}

void lw_register_shape_invariants(lower_t *l) {
    const resolve_t *names = &l->check->names;
    size_t nshapes = names->shapes.len;
    if (nshapes == 0) {
        return;
    }
    l->mod->shape_specs = arena_alloc_zeroed(l->arena, nshapes * sizeof *l->mod->shape_specs);
    if (l->mod->shape_specs == nullptr) {
        l->oom = true;
        return;
    }
    for (size_t s = 0; s < nshapes && !l->oom && l->error == nullptr; s++) {
        node_list_t clauses = resolve_shape_invariants(names, (shape_id_t)s);
        if (clauses.len == 0) {
            continue;
        }
        type_id_t self = lw_lookup_shape_type(l, (shape_id_t)s);
        for (uint32_t i = 0; i < clauses.len && !l->oom; i++) {
            inst_key_t key = {.fn = {.node = clauses.items[i]}, .args = &self, .nargs = 1};
            instance_id_t method = check_find_instance(l->check, key);
            if (method == INSTANCE_NONE) {
                lw_fail(l, "missing shape invariant instance for node #%" PRIu32,
                        clauses.items[i]);
                return;
            }
            ir_clause_t c = {
                .kind = IR_CLAUSE_SHAPE,
                .node = clauses.items[i],
                .method = method,
                .result_slot = UINT32_MAX,
            };
            c.msg = check_message(l, clauses.items[i], "invariant of shape",
                                  names->shapes.items[s].name);
            list_push(l, &l->mod->shape_specs[s].invariants, add_clause(l, c));
        }
    }
}

/* Calls each invariant of shape `sid` on the value in `slot`, and checks it. */
static void check_shape_slot(lower_t *l, shape_id_t sid, type_id_t ty, ir_slot_id_t slot) {
    const ir_clause_list_t *list = &l->mod->shape_specs[sid].invariants;
    for (size_t i = 0; i < list->len && !l->oom && l->error == nullptr; i++) {
        uint32_t id = list->items[i];
        const ir_clause_t *c = &l->mod->clauses.items[id];
        node_id_t node = c->node;
        uint32_t arg_start = (uint32_t)l->fn->args.len;
        instance_id_t method = c->method;
        ir_val_t self = lw_emit_load_slot(l, slot, ty);
        if (!array_push(l->arena, &l->fn->args, self)) {
            l->oom = true;
            return;
        }
        ir_inst_t call = {
            .op = IR_CALL,
            .tok_op = TOK_EOF,
            .type = TYPE_BOOL,
            .aux_type = TYPE_NONE,
            .call = {.target = method, .arg_start = arg_start, .arg_count = 1,
                     .env = IR_VAL_NONE},
        };
        emit_check(l, id, lw_emit_inst(l, call, true), node);
    }
}

static bool has_invariants(const lower_t *l, shape_id_t sid) {
    return l->mod->shape_specs != nullptr && sid != SHAPE_NONE &&
           (size_t)sid < l->check->names.shapes.len &&
           l->mod->shape_specs[sid].invariants.len > 0;
}

ir_val_t lw_check_shape(lower_t *l, shape_id_t sid, type_id_t ty, ir_val_t val) {
    if (!has_invariants(l, sid) || l->oom || l->error != nullptr) {
        return val;
    }
    ir_slot_id_t slot = lw_alloc_temp_slot(l, ty);
    lw_emit_store_slot(l, slot, val);
    check_shape_slot(l, sid, ty, slot);
    return lw_emit_load_slot(l, slot, ty);
}

/*
 * After a write through `path` (`len` field indexes) from `slot`: checks
 * the invariants of every shape the write changed, innermost first.
 */
void lw_check_shape_path(lower_t *l, ir_slot_id_t slot, const uint32_t *path, uint32_t len) {
    for (uint32_t depth = len; depth-- > 0 && !l->oom && l->error == nullptr;) {
        /* The type of the shape that holds the field written at `depth`. */
        type_id_t ty = l->fn->slots.items[slot].type;
        for (uint32_t i = 0; i < depth; i++) {
            ty = check_field_type(l->check, type_shape_id(&l->check->types, ty), path[i]);
        }
        shape_id_t sid = type_shape_id(&l->check->types, ty);
        if (!has_invariants(l, sid)) {
            continue;
        }
        if (depth == 0) {
            check_shape_slot(l, sid, ty, slot);
            continue;
        }
        ir_val_t v = lw_emit_load_slot(l, slot, l->fn->slots.items[slot].type);
        type_id_t at = l->fn->slots.items[slot].type;
        for (uint32_t i = 0; i < depth; i++) {
            shape_id_t owner = type_shape_id(&l->check->types, at);
            at = check_field_type(l->check, owner, path[i]);
            v = lw_emit_field_get(l, v, owner, path[i], at);
        }
        ir_slot_id_t inner = lw_alloc_temp_slot(l, ty);
        lw_emit_store_slot(l, inner, v);
        check_shape_slot(l, sid, ty, inner);
    }
}
