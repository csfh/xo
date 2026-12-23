/*
 * types/scope/internal.h - Private state and helpers shared by resolve modules.
 */

#ifndef XO_TYPES_SCOPE_INTERNAL_H
#define XO_TYPES_SCOPE_INTERNAL_H

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "base/map.h"
#include "syntax/parser.h"
#include "types/scope.h"
#include "types/types.h"

typedef struct scope_t {
    /* Enclosing scope, or NULL for the file scope. */
    struct scope_t *parent;

    /* Name -> symbol id declared directly in this scope. */
    map_t names;

    /* The AST_FUNCTION whose frame this scope's bindings live in; 0 for <main>. */
    node_id_t fn;

    /* The block (or file) whose statements this scope holds, or NODE_NONE. */
    node_id_t block;

    /* Index in `block`'s kids of the statement being resolved. */
    uint32_t cur;

    /* Scope id, as stored in local_slot_t.scope. */
    uint32_t id;

    /* True for the file scope, whose bindings are globals. */
    bool file;

    /*
     * Name -> later_name_t, for every binding of `block`'s statements:
     * built by declared_later() the first time a lookup fails in this
     * scope (`indexed` tells), so a block with many failed lookups is
     * still scanned once.
     */
    map_t later;
    bool indexed;
} scope_t;

/*
 * One binding item of a block, as declared_later() indexes it: the item,
 * its statement and that statement's index in the block, and the next item
 * of the block that binds the same name.
 */
typedef struct later_bind_t {
    struct later_bind_t *next;
    node_id_t item;
    node_id_t stmt;
    uint32_t index;
} later_bind_t;

/*
 * The bindings of one name in a block, in statement order, and `at`, the
 * first of them at or after statement `from`, where the last search began.
 */
typedef struct later_name_t {
    later_bind_t *first;
    later_bind_t *at;
    uint32_t from;
} later_name_t;

/* The contract clause the walk is inside. */
typedef enum : uint8_t {
    CONTRACT_NONE,     /* ordinary code */
    CONTRACT_FUNCTION, /* a function's `?`, `^` or `!` */
    CONTRACT_SHAPE,    /* a shape's `?` invariant */
    CONTRACT_LOOP,     /* a loop's `?` invariant */
} contract_site_t;

/* Per-function state of the walk. */
typedef struct fn_ctx_t {
    /* Enclosing function frame (NULL for <main>). */
    struct fn_ctx_t *parent;

    /* The AST_FUNCTION being resolved, or 0 for <main>. */
    node_id_t fn;

    /* Body scope id (used for synthetic capture slots). */
    uint32_t body_scope;

    /* Flat ordered captures accumulated while walking this function body. */
    fn_capture_array_t captures;

    /* Slots handed out so far in this function's frame. */
    uint32_t nslots;

    /* Loops around the current statement, within this function. */
    uint32_t loops;

    /* The innermost of them, the one a `<` leaves, or NODE_NONE. */
    node_id_t loop;

    /* The first bare `^` of the function, or NODE_NONE. */
    node_id_t bare_return;

    /* True once the function has a `^ value`. */
    bool value_return;

    /* True once the function has a `^ value` in unreachable code. */
    bool dead_value_return;

    /* True once the function has a `!` error return. */
    bool error_return;

    /* Active `&` effect block nesting inside this function (and bound subset). */
    uint32_t effect_depth;
    uint32_t bound_effect_depth;

    /* True when the innermost `&` effect block contains a reachable `^`. */
    bool effect_has_return;

    /* Active `- { ... }` join block nesting inside this function (and bound subset). */
    uint32_t join_depth;
    uint32_t bound_join_depth;

    /* True when the innermost `- { ... }` join block contains a reachable `^`. */
    bool join_has_return;

    /* True when the innermost exit block (`&` or `- { ... }`) is a join block. */
    bool innermost_is_join;

    /* True when the function has a reachable unbound `&`, `- h`, or `- { ... }` not inside a bound block. */
    bool has_unbound_effect;

    /* True when a `%` match with all-terminating arms guards the function end. */
    bool has_percent_match;

    /*
     * True when the walk stopped at the depth limit somewhere in the body's
     * code that can run (see enter()).
     */
    bool cut;

    /* Owning shape while resolving a method body; SHAPE_NONE otherwise. */
    shape_id_t shape;
} fn_ctx_t;

/* One exported entry of a resolved module (`\ name`). */
typedef struct mod_export_t {
    bool is_shape;
    symbol_id_t sym;
    shape_id_t shape;
} mod_export_t;

/* Edge recorded when one function body references a predeclared function binding. */
typedef struct fn_ref_t {
    node_id_t caller_fn;
    node_id_t callee_fn;
} fn_ref_t;

typedef array_t(fn_ref_t) fn_ref_array_t;

/* Walk state. */
typedef struct resolver_t {
    /* Arena for every table, scope, and message. */
    arena_t *arena;

    /* The tree being resolved. */
    const ast_t *ast;

    /* Optional module graph (NULL for standalone single-file resolve). */
    const struct module_graph_t *mods;

    /* Module currently being resolved (0 for standalone / entry). */
    uint32_t cur_mod;

    /* Per-module shape maps (`str_t -> shape_id_t`) for isolation. */
    map_t *mod_shape_maps;

    /* Per-module export maps (`str_t -> mod_export_t *`). */
    map_t *mod_exports;

    /* Where diagnostics go, or NULL. */
    diag_array_t *diags;

    /* The result being filled in. */
    resolve_t *out;

    /* Innermost scope. */
    scope_t *scope;

    /* Innermost function. */
    fn_ctx_t *fn;

    /*
     * Per node, for a bind item: PREDECLARED when predeclare_functions()
     * declared it, then BOUND once the walk reaches its statement.
     */
    uint8_t *predeclared;

    /* Scratch stack for subtree_range(). */
    array_t(node_id_t) stack;

    /* The clause being resolved: what it may name and call depends on it. */
    contract_site_t contract;

    /* True in a `^` or `!` clause, where `.` is the returned value. */
    bool result_receiver;

    /* In a loop invariant, the loop's variable, which it cannot use; else empty. */
    str_t loop_var;

    /* Current recursion depth. */
    uint32_t depth;

    /* True once "nesting too deep to check" has been reported. */
    bool depth_reported;

    /*
     * Above 0 while the walk is in code that can never run (see
     * "Reachability" in types/scope.h): it is resolved, but REPORT is
     * silent and the function's returns are not counted. The body of a
     * function literal starts again at 0.
     */
    uint32_t dead;

    /* Per node, the REACH_* facts resolve_stmts() found. */
    uint8_t *reach;

    /* Cross-function references to predeclared functions for capture propagation. */
    fn_ref_array_t fn_refs;
} resolver_t;

/* Bits in `resolver_t.reach`. */
enum : uint8_t {
    /* Block (or the file): resolve_stmts() walked its statements. */
    REACH_WALKED = 1u << 0,

    /* Block (or the file): control can reach its end. */
    REACH_COMPLETES = 1u << 1,

    /* Loop: a `<` that can run leaves it. */
    REACH_BREAKS = 1u << 2,
};


/* Outcome of lookup(). */
typedef enum : uint8_t {
    LOOKUP_FOUND,   /* in the current function's namespace */
    LOOKUP_OUTER,   /* bound outside it, and usable: a function or a constant */
    LOOKUP_CAPTURE, /* bound outside it, and not usable: a capture */
    LOOKUP_MISSING, /* not visible */
} lookup_t;

void sc_set_oom(resolver_t *r);


/*
 * Reports at node `id`, unless the walk is in unreachable code, which
 * reports nothing beyond "unreachable code". A failed allocation sets
 * `oom`.
 */
#define REPORT(r, id, ...)                                                       \
    do {                                                                         \
        if ((r)->dead == 0) {                                                    \
            (r)->out->has_errors = true;                                         \
            if (!types_report((r)->arena, (r)->diags, (r)->ast, (id),            \
                              __VA_ARGS__)) {                                    \
                sc_set_oom(r);                                                      \
            }                                                                    \
        }                                                                        \
    } while (0)


bool sc_enter(resolver_t *r, node_id_t id);
void sc_leave(resolver_t *r);
scope_t *sc_push_scope(resolver_t *r, node_id_t block, bool file);
void sc_pop_scope(resolver_t *r, scope_t *scope);
str_t sc_ident_name(const ast_t *ast, node_id_t id);
lookup_t sc_lookup(const resolver_t *r, str_t name, symbol_id_t *out);
void sc_resolve_use(resolver_t *r, node_id_t id);
void sc_report_capture(resolver_t *r, node_id_t at, str_t name, bool assign);
void sc_report_missing(resolver_t *r, node_id_t at, str_t name, bool assign);
void sc_resolve_assign_to(resolver_t *r, node_id_t at, node_id_t record, symbol_id_t symbol);
void sc_resolve_expr(resolver_t *r, node_id_t id);
void sc_resolve_stmts(resolver_t *r, node_id_t block);
void sc_resolve_function(resolver_t *r, node_id_t id, str_t name);
void sc_resolve_function_or_method(resolver_t *r, node_id_t id, str_t name,
                                   shape_id_t method_shape);
void sc_predeclare_functions(resolver_t *r, node_id_t block);
void *sc_alloc_filled(arena_t *arena, size_t count, size_t size, int fill);
const char *sc_fn_label(resolver_t *r, const fn_info_t *info);
bool sc_screaming_snake(str_t name);
node_id_t sc_non_constant(const resolver_t *r, node_id_t id);
void sc_check_constant(resolver_t *r, node_id_t item);
const char *sc_unsupported_target(const ast_t *ast, node_id_t id);

/* scope_reach.c */
void sc_subtree_range(resolver_t *r, node_id_t root, node_id_t *lo, node_id_t *hi);
node_id_t sc_arm_block(const ast_node_t *arm);
bool sc_walked_completes(const resolver_t *r, node_id_t block);
bool sc_match_exhaustive(const ast_t *ast, node_id_t id);
bool sc_match_completes(const resolver_t *r, node_id_t id);
bool sc_loop_completes(const resolver_t *r, const ast_node_t *node, node_id_t id);
uint32_t sc_node_line(const ast_t *ast, node_id_t id);
void sc_report_unreachable(resolver_t *r, node_id_t at, node_id_t stop);
bool sc_is_option_shape(const fn_ctx_t *ctx, bool falls_off);
bool sc_report_script_option_shape(resolver_t *r, const fn_ctx_t *ctx, bool falls_off);
bool sc_fn_return_unsupported(const fn_ctx_t *ctx, bool falls_off);

/* scope_interp.c */
void sc_resolve_interp_string(resolver_t *r, node_id_t id);

/* scope_shapes.c */
shape_id_t sc_find_shape_in_mod(const resolver_t *r, str_t name);
void sc_resolve_named_struct(resolver_t *r, node_id_t id, const ast_node_t *node);
void sc_collect_shapes(resolver_t *r, node_id_t file_block);
void sc_resolve_shape_block(resolver_t *r, node_id_t stmt_id, const ast_node_t *stmt);
void sc_resolve_field_assign(resolver_t *r, const ast_node_t *node);

/* scope_contracts.c */
void sc_resolve_clause(resolver_t *r, node_id_t id, contract_site_t site);
void sc_resolve_fn_contracts(resolver_t *r, node_id_t contracts);
void sc_report_err_clauses(resolver_t *r, node_id_t contracts);
void sc_resolve_loop_invariants(resolver_t *r, node_id_t loop);
void sc_resolve_shape_invariants(resolver_t *r, node_id_t contracts, shape_id_t sid);
symbol_id_t sc_declare_receiver(resolver_t *r, node_id_t at, uint32_t scope);


constexpr uint32_t RESOLVE_MAX_DEPTH = 2000;

enum : uint8_t {
    NOT_PREDECLARED = 0,
    PREDECLARED = 1,
    BOUND = 2,
    PREDECLARED_SHADOW = 1u << 2,
};

symbol_id_t sc_capture_symbol(resolver_t *r, symbol_id_t target_sym);
void sc_propagate_fn_captures(resolver_t *r);
bool sc_in_namespace(const resolver_t *r, str_t name, symbol_id_t *out);
symbol_id_t sc_declare_sym(resolver_t *r, node_id_t name_node, node_id_t decl,
                           bind_kind_t kind, node_id_t block, bool *redeclared);
symbol_id_t sc_declare(resolver_t *r, node_id_t name_node, node_id_t decl,
                       bind_kind_t kind, node_id_t block);
void sc_resolve_expr(resolver_t *r, node_id_t id);
void sc_resolve_stmts(resolver_t *r, node_id_t block);
void sc_predeclare_functions(resolver_t *r, node_id_t block);
void *sc_alloc_filled(arena_t *arena, size_t count, size_t size, int fill);
const char *sc_fn_label(resolver_t *r, const fn_info_t *info);
void sc_resolve_function_or_method(resolver_t *r, node_id_t id, str_t name,
                                   shape_id_t method_shape);
void sc_resolve_function(resolver_t *r, node_id_t id, str_t name);
bool sc_screaming_snake(str_t name);
node_id_t sc_non_constant(const resolver_t *r, node_id_t id);
void sc_check_constant(resolver_t *r, node_id_t item);

#endif

