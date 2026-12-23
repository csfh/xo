/*
 * types/check/result.h - Check notes, check_t result container, and public
 * checker entry points.
 */

#ifndef XO_TYPES_CHECK_RESULT_H
#define XO_TYPES_CHECK_RESULT_H

#include "types/check/instance.h"

/*
 * A note that follows one diagnostic: a call that led to it (see "Notes").
 * Printed as `path:line:col: note: message` right under that diagnostic.
 */
typedef struct check_note_t {
    /*
     * Index of the diagnostic the note follows, in the list check_file()
     * appended to (so counting the lexer's and parser's diagnostics too).
     */
    size_t diag;

    /* Where the call is, and the text, "in add(i64, f64), called here". */
    diag_t note;
} check_note_t;

/*
 * Arena-backed list of notes, sorted by `diag`, each diagnostic's own in
 * order. A zeroed value is an empty list.
 */
typedef array_t(check_note_t) check_note_array_t;

/*
 * Result of check_file().
 *
 * Instances are allocated one by one, so a `fn_instance_t *` stays valid
 * for the life of the arena. instances.items[0] is `<main>`; the rest are in
 * the order they were first called.
 */
typedef struct check_t {
    /* The tree that was checked. Not owned. */
    const ast_t *ast;

    /* Arena that owns every table. Not owned. */
    arena_t *arena;

    /* Every type the check interned. */
    type_table_t types;

    /* The resolve pass's symbols, functions, shapes, and per-node tables. */
    resolve_t names;

    /* Per shape, per field_index: inferred/default field type (or TYPE_UNKNOWN/TYPE_ERROR). */
    type_id_t **shape_field_types;

    /* Every instance, by id. */
    fn_instance_array_t instances;

    /* Instance key bytes (fn key, then argument types) -> fn_instance_t *. */
    map_t index;

    /*
     * Notes under the diagnostics check_file() appended (see "Notes"). Empty
     * when check_file() was given no diagnostic list.
     */
    check_note_array_t notes;

    /* True when an allocation failed; the result must then not be used. */
    bool oom;

    /* True when any resolve/check diagnostic was emitted or AST_ERROR was seen. */
    bool has_errors;
} check_t;

/*
 * Resolves and type-checks `ast`, appending every diagnostic to `diags`.
 *
 * Parameters:
 *   arena - Arena that owns the result and any growth of `diags`. Messages
 *           are formatted into it, so they live as long as the arena.
 *   ast   - A tree from parse_tokens(). AST_ERROR nodes get TYPE_ERROR
 *           without another diagnostic. A tree with `oom` set is not
 *           checked.
 *   diags - Diagnostic list to append to, or NULL to drop the messages.
 *           Resolve diagnostics come first, then type diagnostics, each
 *           reported once; the driver orders them by offset. The notes
 *           under them go to the result's `notes`, which name them by
 *           their index in this list.
 *
 * Returns:
 *   The check result. `oom` is set, and the result must not be used, when
 *   an allocation failed or `ast` has `oom` set.
 */
[[nodiscard]] check_t check_file(arena_t *arena, const ast_t *ast, diag_array_t *diags);

/* Checks a bundled multi-module graph loaded by `loader_load()`. */
[[nodiscard]] check_t check_modules(arena_t *arena, const struct module_graph_t *mods,
                                    diag_array_t *diags);

/* The instance with `id`, or NULL. */
const fn_instance_t *check_instance(const check_t *check, instance_id_t id);

/* The instance for `key`, or INSTANCE_NONE when it was never called. */
instance_id_t check_find_instance(const check_t *check, inst_key_t key);

/* The type instance `inst` gave node `node`, or TYPE_NONE. */
type_id_t check_type_of(const check_t *check, instance_id_t inst, node_id_t node);

/*
 * The symbol that AST_IDENT `node` names in instance `inst` (for a
 * parameter, its own symbol), or that AST_BIND_ITEM `node` declares or
 * assigns. SYMBOL_NONE when `inst` did not check the node or it names
 * nothing.
 */
symbol_id_t check_symbol_of(const check_t *check, instance_id_t inst, node_id_t node);

/* The instance AST_CALL `node` calls in instance `inst`, or INSTANCE_NONE. */
instance_id_t check_call_target(const check_t *check, instance_id_t inst, node_id_t node);

/*
 * True when bound AST_EFFECT or AST_JOIN `node` in instance `inst` wraps its
 * success and failure exits into `result(Ok, Err)`.
 */
bool check_effect_wraps_result(const check_t *check, instance_id_t inst, node_id_t node);

/* True when bound AST_EFFECT `node` in instance `inst` wraps its ok exits in `option(T)`. */
bool check_effect_wraps_option(const check_t *check, instance_id_t inst, node_id_t node);

/* True when bound handle AST_JOIN `node` in instance `inst` auto-unwraps inside `&`. */
bool check_join_unwraps(const check_t *check, instance_id_t inst, node_id_t node);

/* True when call-body AST_SPAWN `node` calls a function/closure that can spawn fallible children. */
bool check_spawn_has_child_err(const check_t *check, instance_id_t inst, node_id_t node);

/* Returns the joined error type of tasks owned by join block `node`, or TYPE_NEVER. */
type_id_t check_join_owned_err(const check_t *check, instance_id_t inst, node_id_t node);

/* The resolved type of field `field_index` on shape `sid`, or TYPE_NONE. */
type_id_t check_field_type(const check_t *check, shape_id_t sid, uint32_t field_index);

/* Read-only decoded pieces for an interpolated AST_STRING node, or NULL. */
const interp_info_t *check_interp_of(const check_t *check, node_id_t node);

/* Read-only per-instance hole types/targets for an interpolated AST_STRING node, or NULL. */
const interp_instance_t *check_interp_instance(const check_t *check, instance_id_t inst,
                                               node_id_t node);

/*
 * The scope and frame slot of the binding `node` (an AST_BIND_ITEM, or a
 * parameter AST_IDENT) in instance `inst`. For a `~` item that assigns an
 * existing binding, the slot it writes. LOCAL_SLOT_NONE for any other node.
 */
local_slot_t check_slot_of(const check_t *check, instance_id_t inst, node_id_t node);

/*
 * Prints every instance and its side tables. See the comment at the top of
 * check.c for the format.
 *
 * Returns false, without finishing, when `check` has `oom` set, arguments
 * are NULL, or writing to `out` fails.
 */
[[nodiscard]] bool check_print(const check_t *check, FILE *out);

#endif
