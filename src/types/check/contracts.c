/*
 * types/check/contracts.c - Types and purity of contract clauses.
 *
 * A function's clauses are checked with each of its instances, so a `?`,
 * `^` or `!` is specialized like the body: `?` once the parameters are
 * bound, `^` and `!` once the body has said what it returns. Each shape
 * invariant is a function instance of its own (a method with no
 * parameters that returns bool), created for every shape that has one. A
 * loop's invariants are checked with the loop statement.
 *
 * Purity is checked last, when every call has its target: a clause may only
 * call functions directly, and only ones that neither print, sleep, read
 * the clock, change a list, nor call a function value, themselves or
 * through what they call.
 */

#include "types/check/internal.h"

#include "modules/loader.h"

#include <inttypes.h>
#include <string.h>

bool ck_is_invariant(const checker_t *k, node_id_t fn) {
    /* names.ast, not ast: that one is a hole's tree during a hole. */
    const ast_node_t *node = ast_get(k->c->names.ast, fn);
    return node != nullptr && node->kind == AST_CONTRACT;
}

/* Checks the expression of clause `id`, a `what`, which must be bool. */
static void check_clause(checker_t *k, node_id_t id, const char *what) {
    const ast_node_t *node = ast_get(k->c->ast, id);
    if (node == nullptr || node->kind != AST_CONTRACT) {
        return;
    }
    type_id_t type = ck_check_expr(k, node->a);
    if (type == TYPE_UNKNOWN) {
        ck_saw_unknown(k);
    } else if (type_is_task(&k->c->types, type)) {
        REPORT(k, node->a, "cannot use a task handle in a contract");
    } else if (!type_is_sentinel(type) && type != TYPE_BOOL) {
        char a[64];
        REPORT(k, node->a, "%s must be bool, found %s", what,
               type_name(&k->c->types, type, a, sizeof a));
    }
}

void ck_check_shape_invariant(checker_t *k, node_id_t clause) {
    check_clause(k, clause, "a shape invariant");
}

/* The clauses of the function `k->inst` specializes. */
static node_list_t fn_clauses(const checker_t *k) {
    const ast_node_t *fn = ast_get(k->c->ast, ck_inst_info(k, k->inst)->node);
    if (fn == nullptr || fn->kind != AST_FUNCTION || fn->b == NODE_NONE) {
        return (node_list_t){0};
    }
    return ast_kids(k->c->ast, fn->b);
}

void ck_check_preconditions(checker_t *k) {
    node_list_t clauses = fn_clauses(k);
    for (uint32_t i = 0; i < clauses.len && !k->c->oom; i++) {
        const ast_node_t *clause = ast_get(k->c->ast, clauses.items[i]);
        if (clause != nullptr && clause->op == TOK_QUESTION) {
            check_clause(k, clauses.items[i], "a '?' precondition");
        }
    }
}

void ck_check_postconditions(checker_t *k) {
    node_list_t clauses = fn_clauses(k);
    const fn_instance_t *inst = k->inst;
    bool is_res = inst->has_err_return;
    for (uint32_t i = 0; i < clauses.len && !k->c->oom; i++) {
        const ast_node_t *clause = ast_get(k->c->ast, clauses.items[i]);
        if (clause == nullptr || clause->op == TOK_QUESTION) {
            continue;
        }
        bool err = clause->op == TOK_BANG;
        if (err && !is_res) {
            if (ck_inst_info(k, inst)->has_unbound_effect &&
                !type_is_sentinel(inst->return_type)) {
                REPORT(k, clauses.items[i],
                       "'!' postcondition on a function that never returns an error");
            }
            continue;
        }
        type_id_t result = !err ? (is_res ? inst->ok_type : inst->return_type)
                                : inst->err_type;
        type_id_t outer = k->result_type;
        k->result_type = result;
        check_clause(k, clauses.items[i], err ? "a '!' postcondition" : "a '^' postcondition");
        k->result_type = outer;
    }
}

/* The type of the returned value `.` at `id`, inside a `^` or `!` clause. */
type_id_t ck_result_value(checker_t *k, node_id_t id) {
    type_id_t type = k->result_type;
    if (type == TYPE_UNIT) {
        REPORT(k, id, "'.' is the returned value, but this function returns none");
        return TYPE_ERROR;
    }
    if (type == TYPE_UNKNOWN) {
        ck_saw_unknown(k);
    }
    return type;
}

void ck_check_loop_invariants(checker_t *k, node_id_t loop) {
    node_list_t clauses = ast_kids(k->c->ast, loop);
    for (uint32_t i = 0; i < clauses.len && !k->c->oom; i++) {
        check_clause(k, clauses.items[i], "a loop invariant");
    }
}

void ck_specialize_invariants(checker_t *k) {
    size_t nshapes = k->c->names.shapes.len;
    for (size_t s = 0; s < nshapes && !k->c->oom; s++) {
        node_list_t clauses = resolve_shape_invariants(&k->c->names, (shape_id_t)s);
        if (clauses.len == 0) {
            continue;
        }
        type_id_t self = type_shape(&k->c->types, (shape_id_t)s);
        if (self == TYPE_NONE) {
            ck_set_oom(k);
            return;
        }
        for (uint32_t i = 0; i < clauses.len && !k->c->oom; i++) {
            k->inst = k->main;
            (void)ck_specialize_caps(k, clauses.items[i], clauses.items[i], &self, 1, nullptr, 0);
        }
    }
}

/* Why a function cannot be called from a clause. */
typedef enum : uint8_t {
    PURE,
    PRINTS,
    SLEEPS,
    READS_CLOCK,
    CHANGES_LIST,
    CHANGES_MAP,
    CALLS_VALUE,
    USES_EFFECT,
    USES_TASK,
} impurity_t;

static const char *const impurity_reason[] = {
    [PURE] = "",
    [PRINTS] = "prints",
    [SLEEPS] = "sleeps",
    [READS_CLOCK] = "reads the clock",
    [CHANGES_LIST] = "changes a list",
    [CHANGES_MAP] = "changes a map",
    [CALLS_VALUE] = "calls a function value",
    [USES_EFFECT] = "uses an effect block",
    [USES_TASK] = "spawns or joins a task",
};

typedef struct call_edge_t {
    instance_id_t from;
    instance_id_t to;
} call_edge_t;

/* One tree being walked: a function's own, or an interpolation hole's. */
typedef struct tree_t {
    const ast_t *ast;
    const uint16_t *flags;
    interp_info_t *const *interp_of;
    const type_id_t *types;
    const instance_id_t *targets;
    interp_instance_t *const *interp_types;
    /* The node `types`, `targets` and `interp_types` start at, and their length. */
    node_id_t lo;
    uint32_t count;
    /* In a hole: the string node of the function's tree, where errors point. */
    node_id_t at;
} tree_t;

typedef struct purity_t {
    checker_t *k;
    /* Per instance: why it cannot be called from a clause. */
    impurity_t *impure;
    array_t(call_edge_t) edges;
    /* The instance being walked. */
    const fn_instance_t *inst;
    uint32_t depth;
    /* True on the second walk, which reports what clauses call. */
    bool report;
} purity_t;

static void walk(purity_t *p, const tree_t *tree, node_id_t id, bool in_clause);

static void mark(purity_t *p, impurity_t why) {
    if (p->impure[p->inst->id] == PURE) {
        p->impure[p->inst->id] = why;
    }
}

/* One call node: records what it says about the function, or reports it in a clause. */
static void visit_call(purity_t *p, const tree_t *tree, node_id_t id, bool in_clause) {
    checker_t *k = p->k;
    uint16_t flags = tree->flags[id];
    /* What a function's own clauses call does not count against it. */
    if (in_clause && !p->report) {
        return;
    }
    if ((flags & (RESOLVE_F_BUILTIN_PRINT | RESOLVE_F_SLEEP_MS | RESOLVE_F_NOW_MS)) != 0) {
        /* Written in a clause, the resolve pass has reported it. */
        if (!p->report) {
            mark(p, (flags & RESOLVE_F_BUILTIN_PRINT) != 0 ? PRINTS
                    : (flags & RESOLVE_F_SLEEP_MS) != 0    ? SLEEPS
                                                           : READS_CLOCK);
        }
        return;
    }
    if ((flags & (RESOLVE_F_MAP_MAKE | RESOLVE_F_STR_INTRINSIC)) != 0) {
        return;
    }
    if (id < tree->lo || id - tree->lo >= tree->count) {
        return;
    }
    /* A call that was not checked, or failed to, says nothing. */
    type_id_t type = tree->types[id - tree->lo];
    if (type == TYPE_NONE || type_is_sentinel(type)) {
        return;
    }
    node_id_t at = tree->at != NODE_NONE ? tree->at : id;
    instance_id_t target = tree->targets[id - tree->lo];
    if (target == INSTANCE_NONE) {
        const ast_node_t *call_node = ast_get(tree->ast, id);
        const ast_node_t *callee_node =
            call_node != nullptr ? ast_get(tree->ast, call_node->a) : nullptr;
        /* Direct call to `map.make()`: allocating an empty map is pure. */
        if (call_node != nullptr && call_node->a >= tree->lo &&
            call_node->a - tree->lo < tree->count) {
            type_id_t cty = tree->types[call_node->a - tree->lo];
            node_id_t cfn = type_fn_node(&k->c->types, cty);
            if (cfn != NODE_NONE && k->c->names.fn_index[cfn] < k->c->names.fns.len &&
                k->c->names.fns.items[k->c->names.fn_index[cfn]].is_map_make) {
                return;
            }
        }
        /* Built-in map method call (`m.len()`, `m.get(k)`, `m.put(k, v)`, ...). */
        if (callee_node != nullptr && callee_node->kind == AST_FIELD &&
            (tree->flags[call_node->a] & RESOLVE_F_MOD_REF) == 0 &&
            callee_node->a >= tree->lo && callee_node->a - tree->lo < tree->count &&
            type_is_map(&k->c->types, tree->types[callee_node->a - tree->lo])) {
            str_t mname = ast_node_text(tree->ast, callee_node->b);
            bool mutates = str_eq_cstr(mname, "put") || str_eq_cstr(mname, "remove") ||
                           str_eq_cstr(mname, "seed");
            if (mutates) {
                if (!p->report) {
                    mark(p, CHANGES_MAP);
                } else if (in_clause) {
                    REPORT_PERSIST(k, p->inst, at,
                                   "a contract cannot call 'map.%.*s', which changes a map "
                                   "(contracts must be pure)",
                                   STR_ARG(mname));
                }
            }
            return;
        }
        if (!p->report) {
            mark(p, CALLS_VALUE);
        } else if (in_clause) {
            REPORT_PERSIST(k, p->inst, at,
                           "a contract cannot call a function value (contracts must be pure)");
        }
        return;
    }
    if (!p->report) {
        call_edge_t edge = {.from = p->inst->id, .to = target};
        if (!array_push(k->c->arena, &p->edges, edge)) {
            ck_set_oom(k);
        }
        return;
    }
    if (!in_clause) {
        return;
    }
    const fn_instance_t *callee = k->c->instances.items[target];
    const char *who = ck_fn_label(k, callee);
    if (callee->key.ncaps > 0) {
        REPORT_PERSIST(k, p->inst, at, "a contract cannot call %s, which captures variables", who);
    } else if (p->impure[target] != PURE) {
        REPORT_PERSIST(k, p->inst, at, "a contract cannot call %s, which %s (contracts must be pure)",
                       who, impurity_reason[p->impure[target]]);
    }
}

/* The holes of an interpolated string, each with its own tree and tables. */
static void walk_holes(purity_t *p, const tree_t *tree, node_id_t id, bool in_clause) {
    const interp_info_t *info = tree->interp_of != nullptr ? tree->interp_of[id] : nullptr;
    if (info == nullptr || tree->interp_types == nullptr || id < tree->lo ||
        id - tree->lo >= tree->count) {
        return;
    }
    const interp_instance_t *types = tree->interp_types[id - tree->lo];
    if (types == nullptr) {
        return;
    }
    for (uint32_t i = 0; i < info->npieces && i < types->nholes; i++) {
        const interp_piece_t *piece = &info->pieces[i];
        if (!piece->is_hole || piece->hole_expr == NODE_NONE || types->holes[i].types == nullptr) {
            continue;
        }
        tree_t hole = {
            .ast = &piece->hole_ast,
            .flags = piece->flags,
            .types = types->holes[i].types,
            .targets = types->holes[i].targets,
            .lo = 0,
            .count = types->holes[i].count,
            .at = tree->at != NODE_NONE ? tree->at : id,
        };
        walk(p, &hole, piece->hole_expr, in_clause);
    }
}

/*
 * Walks the subtree of `id` that belongs to `p->inst`. `in_clause` is true
 * inside a contract clause, whose own calls do not count against the
 * function: they are reported instead.
 */
static void walk(purity_t *p, const tree_t *tree, node_id_t id, bool in_clause) {
    const ast_node_t *node = ast_get(tree->ast, id);
    if (node == nullptr || node->kind == AST_FUNCTION || p->k->c->oom ||
        p->depth >= CHECK_MAX_DEPTH) {
        return;
    }
    p->depth++;
    in_clause = in_clause || node->kind == AST_CONTRACT;
    if (p->report && in_clause && id >= tree->lo && id - tree->lo < tree->count &&
        type_is_task(&p->k->c->types, tree->types[id - tree->lo]) &&
        node->kind != AST_CONTRACT) {
        node_id_t at = tree->at != NODE_NONE ? tree->at : id;
        REPORT_PERSIST(p->k, p->inst, at, "cannot use a task handle in a contract");
        p->depth--;
        return;
    }
    switch (node->kind) {
    case AST_CALL:
        visit_call(p, tree, id, in_clause);
        break;
    case AST_STRING:
        walk_holes(p, tree, id, in_clause);
        break;
    case AST_ASSIGN: {
        const ast_node_t *target = ast_get(tree->ast, node->a);
        if (!p->report && target != nullptr && target->kind == AST_INDEX) {
            mark(p, CHANGES_LIST);
        }
        break;
    }
    case AST_EFFECT:
        if (!p->report) {
            mark(p, USES_EFFECT);
        }
        break;
    case AST_SPAWN: {
        node_id_t at = tree->at != NODE_NONE ? tree->at : id;
        if (p->report && in_clause) {
            REPORT_PERSIST(p->k, p->inst, at,
                           "a contract cannot spawn a task (contracts must be pure)");
        } else if (!p->report && !in_clause) {
            mark(p, USES_TASK);
        }
        /* Do not walk into a block/closure task body (it is its own instance). */
        const ast_node_t *sbody = ast_get(tree->ast, node->b);
        if (sbody != nullptr && sbody->kind == AST_CALL) {
            walk(p, tree, node->b, in_clause);
        }
        p->depth--;
        return;
    }
    case AST_JOIN: {
        node_id_t at = tree->at != NODE_NONE ? tree->at : id;
        if (p->report && in_clause) {
            REPORT_PERSIST(p->k, p->inst, at,
                           "a contract cannot join a task (contracts must be pure)");
        } else if (!p->report && !in_clause) {
            mark(p, USES_TASK);
        }
        break;
    }
    default:
        break;
    }
    walk(p, tree, node->a, in_clause);
    walk(p, tree, node->b, in_clause);
    walk(p, tree, node->c, in_clause);
    node_list_t kids = ast_kids(tree->ast, id);
    for (uint32_t i = 0; i < kids.len; i++) {
        walk(p, tree, kids.items[i], in_clause);
    }
    p->depth--;
}

/* Walks what `inst` runs: its clauses and its body. */
static void walk_instance(purity_t *p, const fn_instance_t *inst) {
    checker_t *k = p->k;
    const fn_info_t *info = ck_inst_info(k, inst);
    p->inst = inst;
    tree_t tree = {
        .ast = k->c->ast,
        .flags = k->c->names.flags,
        .interp_of = k->c->names.interp_of,
        .types = inst->types,
        .targets = inst->targets,
        .interp_types = inst->interp_types,
        .lo = inst->lo,
        .count = inst->count,
        .at = NODE_NONE,
    };
    if (ck_is_main(inst)) {
        node_list_t stmts = ast_kids(k->c->ast, 0);
        for (uint32_t i = 0; i < stmts.len; i++) {
            walk(p, &tree, stmts.items[i], false);
        }
        if (k->c->names.mods != nullptr) {
            const module_graph_t *mods = k->c->names.mods;
            for (uint32_t i = 0; i < mods->modules.len; i++) {
                if (mods->modules.items[i].is_virtual_runtime || mods->modules.items[i].is_entry) {
                    continue;
                }
                walk(p, &tree, mods->modules.items[i].file_node, false);
            }
        }
        return;
    }
    const ast_node_t *fn = ast_get(k->c->ast, info->node);
    if (fn != nullptr && fn->kind == AST_FUNCTION) {
        walk(p, &tree, fn->b, false);
    }
    walk(p, &tree, info->body, false);
}

void ck_check_purity(checker_t *k) {
    check_t *c = k->c;
    bool any = false;
    for (size_t i = 0; i < c->ast->nodes.len && !any; i++) {
        const ast_node_t *node = ast_get(c->ast, (node_id_t)i);
        any = node != nullptr && node->kind == AST_CONTRACT;
    }
    if (!any || c->oom) {
        return;
    }
    size_t n = c->instances.len;
    purity_t p = {.k = k, .impure = arena_alloc_zeroed(c->arena, n * sizeof *p.impure)};
    if (p.impure == nullptr) {
        ck_set_oom(k);
        return;
    }
    for (size_t i = 0; i < n && !c->oom; i++) {
        walk_instance(&p, c->instances.items[i]);
    }
    /* A caller of an impure function is impure, however long the chain. */
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t i = 0; i < p.edges.len; i++) {
            const call_edge_t *e = &p.edges.items[i];
            if (p.impure[e->from] == PURE && p.impure[e->to] != PURE) {
                p.impure[e->from] = p.impure[e->to];
                changed = true;
            }
        }
    }
    p.report = true;
    for (size_t i = 0; i < n && !c->oom; i++) {
        walk_instance(&p, c->instances.items[i]);
    }
}
