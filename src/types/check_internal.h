/*
 * types/check_internal.h - Private state and helpers shared by checker modules.
 */

#ifndef XO_TYPES_CHECK_INTERNAL_H
#define XO_TYPES_CHECK_INTERNAL_H

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "base/map.h"
#include "types/check.h"
#include "types/types.h"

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
type_id_t ck_symbol_type(checker_t *k, symbol_id_t symbol);
void ck_check_stmts(checker_t *k, node_id_t block);
fn_instance_t *ck_specialize(checker_t *k, node_id_t at, node_id_t fn, const type_id_t *args,
                             uint32_t nargs);
bool ck_is_printable_type(const type_table_t *types, type_id_t ty);
bool ck_is_empty_list(const checker_t *k, node_id_t id);
type_id_t ck_check_literal_as(checker_t *k, node_id_t id, type_id_t type);
node_id_t ck_int_literal(const checker_t *k, node_id_t id);
type_id_t ck_literal_pending(checker_t *k, node_id_t id);
type_id_t ck_check_assigned(checker_t *k, node_id_t value, type_id_t target);
void ck_check_assign_types(checker_t *k, node_id_t at, symbol_id_t symbol, type_id_t target,
                           type_id_t value);
void ck_check_block(checker_t *k, node_id_t id);

/* check_shapes.c */
type_id_t ck_check_field_value(checker_t *k, shape_id_t sid, const shape_member_t *mem,
                               node_id_t val_id, bool is_default);
type_id_t ck_check_named_struct(checker_t *k, node_id_t id, const ast_node_t *node);
type_id_t ck_check_field_or_receiver(checker_t *k, node_id_t id, const ast_node_t *node);
type_id_t ck_check_method_call_at(checker_t *k, node_id_t id, const ast_node_t *node,
                                  size_t base);
void ck_check_field_assign(checker_t *k, const ast_node_t *node);
void ck_check_shape_methods(checker_t *k, node_id_t stmt_id);

/* check_interp.c */
type_id_t ck_check_interp_string(checker_t *k, node_id_t id);

#endif
