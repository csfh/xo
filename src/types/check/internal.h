/*
 * types/check/internal.h - Private state and helpers shared by checker modules.
 */

#ifndef XO_TYPES_CHECK_INTERNAL_H
#define XO_TYPES_CHECK_INTERNAL_H

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "base/map.h"
#include "types/check.h"
#include "types/types.h"

/* One function/closure instance contributing to a pending callable group. */
typedef struct fn_group_member_t {
    node_id_t fn_node;
    const type_id_t *cap_types;
    uint32_t ncaps;
    instance_id_t resolved_inst;
} fn_group_member_t;

/*
 * Checker-internal group of `TYPE_KIND_FN` values that must unify into a
 * single concrete `TYPE_KIND_CLOSURE` (e.g., list elements, `if`/`match`
 * branches, `~ f` reassignments, shape fields, or escaped capturing closures).
 */
typedef struct fn_group_t {
    type_id_t self_type;
    uint32_t nparams;
    bool has_args;
    bool has_error;
    bool arity_mismatch;
    type_id_t *args;
    type_id_t resolved_closure;
    uint32_t merged_into;
    node_id_t first_at;
    array_t(fn_group_member_t) members;
} fn_group_t;

typedef array_t(fn_group_t) fn_group_array_t;

/* Per `closure_id` tracking of coerced instances and their unjoined spawned errors. */
typedef struct closure_spawn_info_t {
    instance_id_array_t members;
    type_id_array_t err_types;
    bool saw_unknown;
    instance_id_array_t callers;
} closure_spawn_info_t;

typedef array_t(closure_spawn_info_t) closure_spawn_array_t;

/* Temporary identifier narrowing inside a `% ShapeName { ... }` match arm. */
typedef struct narrow_entry_t {
    symbol_id_t sym;
    type_id_t type;
} narrow_entry_t;

typedef array_t(narrow_entry_t) narrow_array_t;

/* One recorded success or failure exit of an active bound `&` effect block. */
typedef struct effect_exit_t {
    type_id_t type;
    node_id_t expr;
} effect_exit_t;

typedef array_t(effect_exit_t) effect_exit_array_t;

/* One spawned task tracked in an active join block or function/task frame. */
typedef struct spawned_handle_t {
    symbol_id_t sym; /* SYMBOL_NONE for unbound spawns or transitive callee spawns */
    type_id_t err_ty;
    uint32_t branch_depth;
    size_t effect_depth;
    bool maybe_bypassed;
    bool joined;
} spawned_handle_t;

typedef array_t(spawned_handle_t) spawned_handle_array_t;

/* Active `&` effect block or `- { ... }` join block state during statement checking. */
typedef struct effect_ctx_t {
    node_id_t node;
    bool bound;
    bool is_join;
    effect_exit_array_t ok_exits;
    effect_exit_array_t err_exits;
    spawned_handle_array_t spawned;
    bool saw_none;
    bool saw_spawn_unknown;
    bool saw_unknown;
    bool saw_error;
} effect_ctx_t;

typedef array_t(effect_ctx_t) effect_array_t;
typedef array_t(symbol_id_t) symbol_id_array_t;

typedef struct checker_t {
    /* The result being built. */
    check_t *c;

    /*
     * Diagnostics that belong to no single check of one instance: an
     * uninferable return type, and the depth and specialization limits.
     * They survive re-checks.
     */
    diag_array_t persist;

    /*
     * Per entry of `persist`: the instance it is about, whose call chain
     * its notes show, or INSTANCE_NONE.
     */
    instance_id_array_t persist_from;

    /* The instance whose body is being checked. */
    fn_instance_t *inst;

    /* `<main>`. */
    fn_instance_t *main;

    /* Scratch bytes for an instance key. */
    array_t(uint32_t) key;
    /*
     * The argument types of the calls being checked, innermost last: each
     * check_call() takes its slice on top and gives it back as it returns,
     * so this holds the deepest nest of calls, not every call of every
     * check; new_instance() copies what an instance keeps.
     */
    array_t(uint32_t) arg_types;

    /*
     * Per symbol: the type of a `#` constant once constant_type() computed
     * it, TYPE_UNKNOWN while it does, else TYPE_NONE. Allocated on first use.
     */
    type_id_t *const_types;

    /*
     * The instance constant_type() checks constant values in: it covers
     * every node, and its diagnostics are dropped. Not in check_t.instances.
     */
    fn_instance_t *scratch;

    /*
     * Per shape, per field_index: true when a literal or assignment passed an
     * untagged integer literal while the field's type was still TYPE_UNKNOWN.
     */
    bool **field_saw_literal;

    /* Set whenever a shape field type changes from TYPE_UNKNOWN during a pass. */
    bool field_progress;

    /* Pending callable unification groups (resolved to TYPE_KIND_CLOSURE before return). */
    fn_group_array_t fn_groups;

    /* Pending map specialization groups (resolved to TYPE_KIND_MAP before return). */
    struct map_group_t *map_groups_items;
    size_t map_groups_len;
    size_t map_groups_cap;

    /* Per-`closure_id` spawned-error summary for indirect calls through erased closures. */
    closure_spawn_array_t closure_spawns;

    /* Per-symbol callable/union type hint (for `~` promotion across re-checks). */
    /* Structural canonicalization map for anonymous `{ k: v }` objects -> shape_id_t. */
    map_t anon_shapes;

    /* Allocated capacity of `c->shape_field_types`, `field_saw_literal`, and `shape_names`. */
    size_t shape_cap;

    /* Per-symbol widened type hints now live per-instance on `fn_instance_t.slot_hints`. */

    /* Active `% Shape` match-arm subject narrowings (innermost last). */
    narrow_array_t narrow_stack;

    /* Active `&` effect blocks and `- { ... }` join blocks for the current function. */
    effect_array_t effects;
    size_t effect_base;

    /* For task bodies: accumulated ok and err exits during check_pass(). */
    effect_exit_array_t task_ok_exits;
    effect_exit_array_t task_err_exits;

    /* Unjoined tasks spawned in the current function outside any active join block. */
    spawned_handle_array_t fn_spawned;
    bool fn_spawn_unknown;

    /* Handle symbols joined on the current straight-line path (for static double-join). */
    symbol_id_array_t joined_syms;

    /* Nesting depth of conditional/match/loop branches in the current function. */
    uint32_t branch_depth;

    /* `effects.len` when entering the innermost enclosing loop (for `<` / `>` bypass checks). */
    size_t loop_effect_depth;

    /* True while type-checking the call expression of `+ f(...)` (callee spawns belong to the task). */
    bool in_spawn_call;

    /*
     * In a `^` or `!` clause, the type of `.` there, which is the returned
     * value rather than a receiver; TYPE_NONE everywhere else.
     */
    type_id_t result_type;

    /* Current recursion depth. */
    uint32_t depth;

    /* True once the depth limit was reported. */
    bool depth_reported;

    /* True once CHECK_MAX_INSTANCES was reported. */
    bool limit_reported;

    /* Saved main-AST pointers while type-checking an interpolation hole. */
    const ast_t *main_ast;
    symbol_id_t *main_symbol_of;
    shape_id_t *main_shape_of;
    uint32_t *main_member_of;
    uint32_t *main_scope_of;
    interp_info_t **main_interp_of;
    uint16_t *main_flags;
    bool in_hole;
} checker_t;

/* Marks the result unusable after an allocation failure. */

void ck_set_oom(checker_t *k);

/* Reports into the current instance's diagnostics. */
#define REPORT(k, id, ...)                                                             \
    do {                                                                               \
        (k)->c->has_errors = true;                                                     \
        if (!types_report((k)->c->arena, &(k)->inst->diags, (k)->c->ast, (id),         \
                          __VA_ARGS__)) {                                              \
            ck_set_oom(k);                                                                \
        }                                                                              \
    } while (0)

/*
 * Reports at `node` into the diagnostics that survive re-checks, about
 * instance `from` (NULL for none), whose call chain the notes show.
 */
#define REPORT_PERSIST(k, from, node, ...)                                             \
    do {                                                                               \
        const fn_instance_t *from_ = (from);                                           \
        instance_id_t from_id_ = from_ == nullptr ? INSTANCE_NONE : from_->id;         \
        (k)->c->has_errors = true;                                                     \
        if (!types_report((k)->c->arena, &(k)->persist, (k)->c->ast, (node), __VA_ARGS__) || \
            !array_push((k)->c->arena, &(k)->persist_from, from_id_)) {                \
            ck_set_oom(k);                                                                \
        }                                                                              \
    } while (0)


const char *ck_tname(const checker_t *k, type_id_t type, char buf[32]);
const fn_info_t *ck_inst_info(const checker_t *k, const fn_instance_t *inst);
bool ck_is_main(const fn_instance_t *inst);
uint32_t *ck_alloc_u32(arena_t *arena, size_t count);
void ck_fill_u32(uint32_t *items, size_t count, uint32_t value);
void ck_saw_unknown(checker_t *k);
void ck_set_type(checker_t *k, node_id_t node, type_id_t type);
bool ck_enter(checker_t *k, node_id_t id);
void ck_leave(checker_t *k);
const char *ck_fn_label(checker_t *k, const fn_instance_t *inst);
type_id_t ck_check_expr(checker_t *k, node_id_t id);
type_id_t ck_check_expr_hint(checker_t *k, node_id_t id, type_id_t hint);
bool ck_ensure_scratch(checker_t *k);
type_id_t ck_constant_type(checker_t *k, symbol_id_t symbol);
node_id_t ck_non_constant(const checker_t *k, node_id_t id);
void ck_check_constant(checker_t *k, node_id_t item);
type_id_t ck_symbol_type(checker_t *k, symbol_id_t symbol);
void ck_check_stmts(checker_t *k, node_id_t block);
fn_instance_t *ck_specialize(checker_t *k, node_id_t at, node_id_t fn, const type_id_t *args,
                             uint32_t nargs);
fn_instance_t *ck_specialize_caps(checker_t *k, node_id_t at, node_id_t fn,
                                  const type_id_t *args, uint32_t nargs,
                                  const type_id_t *cap_types, uint32_t ncaps);
bool ck_is_callable_type(const type_table_t *types, type_id_t ty);
type_id_t ck_collect_cap_types(checker_t *k, node_id_t fn_node,
                               const type_id_t **out_caps, uint32_t *out_ncaps);
bool ck_lookup_fn_caps(checker_t *k, node_id_t fn_node,
                       const type_id_t **out_caps, uint32_t *out_ncaps,
                       bool *out_unknown);
bool ck_fn_has_captures(const checker_t *k, node_id_t fn_node);
bool ck_type_has_pending(const type_table_t *types, type_id_t ty);
type_id_t ck_unwrap_pending(checker_t *k, type_id_t ty);
type_id_t ck_coerce_fn_to_closure(checker_t *k, node_id_t at, type_id_t fn_ty,
                                  type_id_t target_closure);
type_id_t ck_coerce_expr_to_closure(checker_t *k, node_id_t expr, type_id_t expr_ty,
                                    type_id_t target_closure);
type_id_t ck_unify_callable(checker_t *k, node_id_t at, type_id_t a, type_id_t b);
type_id_t ck_wrap_escaping_closure(checker_t *k, node_id_t expr, type_id_t ty,
                                   type_id_t hint);
type_id_t ck_call_pending_group(checker_t *k, node_id_t at, type_id_t callee,
                                const type_id_t *args, uint32_t nargs);
void ck_record_coerced_target(checker_t *k, node_id_t expr, type_id_t fn_ty,
                              type_id_t closure_ty);
void ck_register_closure_member(checker_t *k, type_id_t closure_ty, instance_id_t member_id);
void ck_sync_closure_spawns(checker_t *k);
void ck_propagate_closure_spawns(checker_t *k, type_id_t closure_ty);
void ck_closure_spawn_status(checker_t *k, type_id_t closure_ty, bool *out_err, bool *out_unk);
void ck_finalize_fn_groups(checker_t *k);
bool ck_is_map_like(const type_table_t *types, type_id_t ty);
bool ck_is_valid_map_key(const type_table_t *types, type_id_t ty, uint32_t depth);
type_id_t ck_map_make_pending(checker_t *k, node_id_t call_at, type_id_t hint);
bool ck_map_query_kv(const checker_t *k, type_id_t mty, type_id_t *out_k, type_id_t *out_v);
type_id_t ck_map_constrain_put(checker_t *k, node_id_t call_at, node_id_t key_node,
                               node_id_t val_node, type_id_t mty, type_id_t kty, type_id_t vty);
bool ck_map_constrain_lookup_key(checker_t *k, node_id_t key_node, type_id_t mty, type_id_t *io_kty);
void ck_map_mark_needed(checker_t *k, type_id_t mty, node_id_t at, bool need_k, bool need_v);
type_id_t ck_unify_map_types(checker_t *k, node_id_t at, type_id_t a, type_id_t b);
bool ck_is_printable_type(const type_table_t *types, type_id_t ty);
bool ck_sum_supports_eq(const checker_t *k, type_id_t ty);
type_id_t ck_unify_shape_types(checker_t *k, type_id_t a, type_id_t b);
bool ck_is_empty_list(const checker_t *k, node_id_t id);
type_id_t ck_check_literal_as(checker_t *k, node_id_t id, type_id_t type);
node_id_t ck_int_literal(const checker_t *k, node_id_t id);
type_id_t ck_literal_pending(checker_t *k, node_id_t id);
type_id_t ck_check_assigned(checker_t *k, node_id_t value, type_id_t target);
type_id_t ck_check_effect_rhs(checker_t *k, node_id_t expr_id, type_id_t hint);
type_id_t ck_check_effect_assigned(checker_t *k, node_id_t value, type_id_t target);
void ck_record_spawned_task(checker_t *k, symbol_id_t sym, type_id_t err_ty);
void ck_propagate_callee_spawns(checker_t *k, const fn_instance_t *callee);
void ck_clear_joined_sym(checker_t *k, symbol_id_t sym);
void ck_set_join_owned_err(checker_t *k, node_id_t node, type_id_t err_ty);
void ck_task_add_exit(checker_t *k, node_id_t at_id, node_id_t expr_id, type_id_t ty, bool is_err);
type_id_t ck_join_exit_types(checker_t *k, const effect_exit_array_t *list, bool *saw_pending);
void ck_check_assign_types(checker_t *k, node_id_t at, symbol_id_t symbol, type_id_t target,
                           type_id_t value);
void ck_check_block(checker_t *k, node_id_t id);

/* check_shapes.c */
type_id_t ck_check_field_value(checker_t *k, shape_id_t sid, const shape_member_t *mem,
                               node_id_t val_id, bool is_default);
type_id_t ck_check_named_struct(checker_t *k, node_id_t id, const ast_node_t *node);
type_id_t ck_check_object(checker_t *k, node_id_t id, const ast_node_t *node, type_id_t hint);
type_id_t ck_check_field_or_receiver(checker_t *k, node_id_t id, const ast_node_t *node);
type_id_t ck_check_method_call_at(checker_t *k, node_id_t id, const ast_node_t *node,
                                  size_t base);
void ck_check_field_assign(checker_t *k, const ast_node_t *node);
void ck_check_shape_methods(checker_t *k, node_id_t stmt_id);

/* check_interp.c */
type_id_t ck_check_interp_string(checker_t *k, node_id_t id);

/* check_contracts.c */
bool ck_is_invariant(const checker_t *k, node_id_t fn);
void ck_check_shape_invariant(checker_t *k, node_id_t clause);
void ck_check_preconditions(checker_t *k);
void ck_check_postconditions(checker_t *k);
void ck_check_loop_invariants(checker_t *k, node_id_t loop);
void ck_specialize_invariants(checker_t *k);
void ck_check_purity(checker_t *k);
type_id_t ck_result_value(checker_t *k, node_id_t id);


constexpr uint32_t CHECK_MAX_DEPTH = 6000;
constexpr uint32_t CHECK_MAX_INSTANCES = 10000;

typedef enum : uint8_t {
    OPS_ARITH,
    OPS_INT,
    OPS_ORDER,
    OPS_EQUALITY,
    OPS_LOGIC,
} op_class_t;

op_class_t ck_binary_class(token_kind_t op);
bool ck_list_supports_eq(const type_table_t *types, type_id_t ty);
bool ck_class_accepts(const type_table_t *types, op_class_t cls, type_id_t type);
const char *ck_class_needs(op_class_t cls);
str_t ck_op_text(const checker_t *k, const ast_node_t *node);

type_id_t ck_check_binary(checker_t *k, node_id_t id, const ast_node_t *node);
type_id_t ck_check_unary(checker_t *k, node_id_t id, const ast_node_t *node);
type_id_t ck_check_cast(checker_t *k, node_id_t id, const ast_node_t *node);
type_id_t ck_check_call(checker_t *k, node_id_t id, const ast_node_t *node, type_id_t hint);
void ck_check_block(checker_t *k, node_id_t id);
void ck_fail_return(checker_t *k, fn_instance_t *inst);
void ck_run_passes(checker_t *k, fn_instance_t *inst);
void ck_check_new_instance(checker_t *k, fn_instance_t *inst, node_id_t at);
bool ck_build_key(checker_t *k, node_id_t fn, const type_id_t *args, uint32_t nargs,
                  const type_id_t *cap_types, uint32_t ncaps, str_t *out);
fn_instance_t *ck_new_instance(checker_t *k, node_id_t fn, const type_id_t *args,
                               uint32_t nargs, const type_id_t *cap_types, uint32_t ncaps,
                               str_t key);
void ck_add_notes(checker_t *k, const fn_instance_t *inst, size_t diag);
void ck_merge_diags(checker_t *k, map_t *seen, const diag_array_t *list,
                    const instance_id_array_t *from_each, const fn_instance_t *origin,
                    diag_array_t *out);
void ck_check_shape_methods(checker_t *k, node_id_t stmt_id);
bool ck_init_shape_fields(checker_t *k);
void ck_check_shape_cycles(checker_t *k);
void ck_resolve_unknown_returns(checker_t *k);

#endif

