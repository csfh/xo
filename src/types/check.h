/*
 * types/check.h - The check stage: type inference per specialization.
 *
 * Overview
 * --------
 * check_file() runs the resolve pass (types/scope.h) and then infers the
 * type of every expression that can run. It never mutates the tree; all it
 * learns is kept in side tables keyed by node_id_t.
 *
 * The file's top-level statements are checked first, as a function
 * instance named `<main>` with no arguments (its fn_node is 0, the file
 * node). Functions are checked lazily: a call to a function with a tuple of
 * argument types it has not been called with before creates a new
 * fn_instance_t, a specialization, and checks the function's body with its
 * parameters bound to those types. One AST_FUNCTION can therefore have
 * several instances, and each has its own side tables. A function that is
 * never called is resolved but not type-checked.
 *
 * Closed functions
 * ----------------
 * A function body reads only its own frame (parameters and locals), the
 * functions it can see, and `#` constants (see "Namespaces" in
 * types/scope.c). A function's type is its literal, known before anything
 * runs, and a constant's type is computed once from its value, which
 * involves nothing but literals and other constants. So an instance's
 * types depend only on its argument types and on the return types of the
 * instances it calls, never on how far another body has been checked.
 *
 * Literals
 * --------
 * There is no implicit widening, but an untagged integer literal (`1`,
 * `-1`, `(2)`) has no width of its own beyond the i64 default: it adopts
 * the integer type its context gives it. The contexts are the other
 * operand of a binary operator (comparisons included), the matched value
 * of a match arm, the binding a `~` assigns, and the return type for a
 * `^`. Its value must fit the adopted type (`<i8> x + 200` is an error,
 * `<ui64> x + 18446744073709551615` is not). A minus directly on the
 * literal is part of its value, as in the resolve pass (`<i8> x + -128`
 * fits); one further out negates at run time, so in `<i8> x + -(128)` the
 * 128 is out of range. A float, a tagged literal, a call argument, and a
 * `$` initializer adopt nothing, and two explicit widths never mix.
 *
 * A literal never decides a type that is still unknown. Next to an operand
 * of type TYPE_UNKNOWN, a binary operator's result stays unknown, rather
 * than the literal's i64, so `^ count(n - 1) + 1` waits for count's return
 * type. A `^` of a literal leaves an unknown return type open the same
 * way, so a later `^ n` with n i32 decides it; only when every other `^`
 * had a type, or none can get one, is the return type the literal's i64.
 * Until then nothing about the literal is reported, not even a value too
 * big for i64, since the type it adopts may yet be ui64.
 *
 * Recursion
 * ---------
 * An instance is registered before its body is checked, with
 * `return_type == TYPE_UNKNOWN` and state INST_CHECKING, so a recursive
 * call finds it and sees TYPE_UNKNOWN. (One whose function the resolve
 * pass found option- or result-shaped starts with TYPE_ERROR instead: see
 * fn_info_t.return_unsupported.) The first `^` with a concrete type sets
 * the return type; every other `^` must agree. A bare `^` returns unit, in
 * a function with no `^ value`. TYPE_UNKNOWN flows through expressions
 * without diagnostics.
 *
 * After `<main>` finishes, resolve_unknown_returns() repeats a simple
 * fixpoint pass over instances that observed TYPE_UNKNOWN, callees before
 * callers, until no return type changes. If any instance is still
 * TYPE_UNKNOWN, ones with an untagged literal `^` settle to i64 and ones
 * with an already-diagnosed `^` settle to TYPE_ERROR; the loop runs again.
 * Whatever is still TYPE_UNKNOWN after that reports one "cannot infer"
 * error and gets TYPE_ERROR, followed by one final pass so callers do not
 * cascade.
 *
 * A return type that becomes TYPE_ERROR keeps the diagnostics of the check
 * that settled it (fn_instance_t.kept): a later check may see the error
 * come back through a recursive call and report nothing, which would leave
 * the error unexplained.
 *
 * Notes
 * -----
 * A type error inside a specialization points at the function's body, so
 * on its own it does not say which call gave the body the types it failed
 * with. Every instance remembers the call that created it, its first call
 * with those argument types (fn_instance_t.called_at, .caller), and each
 * diagnostic of an instance other than `<main>` gets one note per call on
 * that chain, innermost first, back to the call in the script:
 *
 *     2:5: error: mismatched operand types for '+': i64 and f64 ...
 *     5:9: note: in add(i64, f64), called here
 *
 * Calls with the same argument types share the instance, so the note names
 * the first of them. A chain longer than CHECK_MAX_NOTES shows its first
 * CHECK_MAX_NOTES - 1 calls and then the outermost one, with how many it
 * leaves out. The notes are in check_t.notes, apart from the diagnostic
 * list, which the lexer and parser share.
 *
 * Limits
 * ------
 * Specializations multiply: a function that recurses with its arguments
 * permuted can reach millions of type tuples. Checking stops creating
 * instances at CHECK_MAX_INSTANCES with one diagnostic.
 *
 * Side tables
 * -----------
 * Each instance records, for the nodes of its function:
 *   - the type of every expression it checked, and of each binding;
 *   - the target instance of every AST_CALL;
 * and exposes, through the lookup helpers below, the resolved symbol of
 * every AST_IDENT it checked and the scope / local slot of every binding.
 * Symbols and slots come from the resolve pass: they do not depend on
 * argument types, so every instance of a function shares them.
 */

#ifndef XO_TYPES_CHECK_H
#define XO_TYPES_CHECK_H

#include <stdint.h>
#include <stdio.h>

#include "base/arena.h"
#include "base/array.h"
#include "base/map.h"
#include "syntax/ast.h"
#include "syntax/lexer.h"
#include "types/scope.h"
#include "types/types.h"

/* Index of an instance in `check_t.instances`, or INSTANCE_NONE. */
typedef uint32_t instance_id_t;

/* No instance. Never a valid index. */
constexpr instance_id_t INSTANCE_NONE = UINT32_MAX;

/* Most notes under one diagnostic. See "Notes" above. */
constexpr uint32_t CHECK_MAX_NOTES = 8;

/*
 * Abstract identity of a function. Today it wraps the AST_FUNCTION node id
 * (0 for `<main>`); it can become a content hash later without changing
 * how instances are keyed.
 */
typedef struct fn_key_t {
    node_id_t node;
} fn_key_t;

/*
 * Key of one specialization: a function and the concrete type of each
 * argument. `args` has `nargs` entries and lives in the check arena.
 */
typedef struct inst_key_t {
    /* The function. */
    fn_key_t fn;

    /* Argument types, none of them TYPE_ERROR or TYPE_UNKNOWN. */
    const type_id_t *args;

    /* Number of arguments; equals the function's parameter count. */
    uint32_t nargs;
} inst_key_t;

/* Where an instance is in its check. */
typedef enum : uint8_t {
    INST_CHECKING, /* its body is being checked; return_type may be TYPE_UNKNOWN */
    INST_DONE,     /* checked; return_type is final once check_file() returns */
} inst_state_t;

/* Per-instance inferred types and call targets for one interpolated string piece. */
typedef struct interp_hole_types_t {
    type_id_t *types;
    instance_id_t *targets;
    uint32_t count;
    type_id_t expr_type;
} interp_hole_types_t;

/* Per-string array of hole types (one entry per `interp_info_t.pieces` element). */
typedef struct interp_instance_t {
    interp_hole_types_t *holes;
    uint32_t nholes;
} interp_instance_t;

/* Arena-backed list of instance ids. A zeroed value is an empty list. */
typedef array_t(instance_id_t) instance_id_array_t;

/*
 * One specialization of a function (or `<main>`) and its side tables.
 *
 * The tables cover node ids `lo` through `lo + count - 1`, the function's
 * subtree (fn_info_t.lo / hi), and are indexed by `node - lo`. An entry is
 * TYPE_NONE / INSTANCE_NONE when this instance did not record it: a node of
 * a nested function, a statement, or a node the check never reached.
 */
typedef struct fn_instance_t {
    /* This instance's index in `check_t.instances`. */
    instance_id_t id;

    /* The function and argument types this instance was created for. */
    inst_key_t key;

    /* Index of the function in `check_t.names.fns`. */
    uint32_t fn_info;

    /*
     * The AST_CALL that created this instance, the first call with these
     * argument types, and the instance whose body holds that call: 0 and
     * INSTANCE_NONE for `<main>`. A caller is always created before its
     * callee, so following `caller` ends at `<main>` (see "Notes").
     */
    node_id_t called_at;
    instance_id_t caller;

    /*
     * Number of calls on that chain from `<main>` (0 for `<main>`), and the
     * instance on it that the script itself calls (INSTANCE_NONE for
     * `<main>`), so the notes of a diagnostic never walk a long chain.
     */
    uint32_t chain;
    instance_id_t outer;

    /* INST_CHECKING while the body is being checked. */
    inst_state_t state;

    /*
     * Inferred return type: TYPE_UNKNOWN until a `^` gives it, TYPE_UNIT when
     * the body has no `^` with a value, TYPE_ERROR when it could not be
     * inferred. Once known it never changes.
     */
    type_id_t return_type;

    /* First node id the side tables cover. */
    node_id_t lo;

    /* Number of node ids the side tables cover. */
    uint32_t count;

    /* Per covered node: its type, or TYPE_NONE. */
    type_id_t *types;

    /* Per covered node: for AST_CALL, the instance called; else INSTANCE_NONE. */
    instance_id_t *targets;

    /* Per covered node: for interpolated AST_STRING, per-hole types/targets; else NULL. */
    interp_instance_t **interp_types;

    /* Per frame slot of the function: the type of the binding in it. */
    type_id_t *slot_types;

    /* Number of entries in `slot_types`. */
    uint32_t nslots;

    /*
     * Type diagnostics from this instance's latest check. A re-check starts
     * the list over, so a diagnostic is reported once; check_file() merges
     * every instance's list into the caller's at the end.
     */
    diag_array_t diags;

    /*
     * Diagnostics of the check that gave this instance TYPE_ERROR as its
     * return type, kept because later checks may no longer report them
     * (see fail_return() in types/check.c). check_file() merges them just
     * before `diags`; a diagnostic in both is shown once.
     */
    diag_array_t kept;

    /* True when the latest check observed TYPE_UNKNOWN anywhere. */
    bool saw_unknown;

    /* True when the latest check reached a `^` of type TYPE_UNKNOWN. */
    bool returned_unknown;

    /* True when the latest check reached a `^` of type TYPE_ERROR. */
    bool returned_error;

    /*
     * True when the latest check reached a `^` of an untagged integer
     * literal while the return type was unknown; see "Literals".
     */
    bool returned_literal;

} fn_instance_t;

/* Arena-backed list of instance pointers. A zeroed value is an empty list. */
typedef array_t(fn_instance_t *) fn_instance_array_t;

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
