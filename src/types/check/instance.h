/*
 * types/check/instance.h - Specialization keys, function instances, and
 * interpolation instance tables.
 */

#ifndef XO_TYPES_CHECK_INSTANCE_H
#define XO_TYPES_CHECK_INSTANCE_H

#include "base/arena.h"
#include "base/array.h"
#include "base/map.h"
#include "syntax/ast.h"
#include "syntax/lexer.h"
#include "types/scope.h"
#include "types/types.h"

/* Index of an instance in `check_t.instances`, or INSTANCE_NONE. */
typedef uint32_t instance_id_t;
typedef array_t(type_id_t) type_id_array_t;

/* No instance. Never a valid index. */
constexpr instance_id_t INSTANCE_NONE = UINT32_MAX;

/* Most notes under one diagnostic. See "Notes" above. */
constexpr uint32_t CHECK_MAX_NOTES = 8;

/* Per-node checker flags stored in `fn_instance_t.node_flags`. */
constexpr uint8_t CHECK_F_EFFECT_RESULT = 1u << 0;  /* bound AST_EFFECT / AST_JOIN wraps exits in result(Ok, Err) */
constexpr uint8_t CHECK_F_JOIN_UNWRAP = 1u << 1;    /* bound AST_JOIN handle auto-unwraps inside `&` */
constexpr uint8_t CHECK_F_SPAWN_CHILD_ERR = 1u << 2; /* call-body AST_SPAWN callee can spawn unjoined fallible tasks */
constexpr uint8_t CHECK_F_EFFECT_OPTION = 1u << 3;  /* bound AST_EFFECT wraps ok exits in option(T) */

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

    /* Capture slot types (in fn_info_t.captures order) for capturing closures. */
    const type_id_t *cap_types;

    /* Number of entries in `cap_types` (0 for non-capturing functions). */
    uint32_t ncaps;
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

    /* True when this specialization can return an error (via `!` or unbound `&`). */
    bool has_err_return;

    /* True when this specialization is option-shaped (bare `^`, fall-off, or unbound `&` option miss). */
    bool is_option;

    /* Inferred ok (or option inner) and err payload types when `has_err_return` or `is_option` is true. */
    type_id_t ok_type;
    type_id_t err_type;

    /* First node id the side tables cover. */
    node_id_t lo;

    /* Number of node ids the side tables cover. */
    uint32_t count;

    /* Per covered node: its type, or TYPE_NONE. */
    type_id_t *types;

    /* Per covered node: for AST_CALL, the instance called; else INSTANCE_NONE. */
    instance_id_t *targets;

    /* Per covered node: CHECK_F_* flags. */
    uint8_t *node_flags;

    /* Per covered node: for a join block, joined error type of owned tasks (or TYPE_NEVER); else NULL. */
    type_id_t *join_err_types;

    /* Per covered node: for interpolated AST_STRING, per-hole types/targets; else NULL. */
    interp_instance_t **interp_types;

    /* Per frame slot of the function: the type of the binding in it. */
    type_id_t *slot_types;

    /*
     * Per frame slot: widened type hint (union or closure) recorded by a later
     * reassignment in this instance, applied on re-check so earlier uses and
     * parameter slots agree on the widened type. Allocated lazily; NULL until needed.
     */
    type_id_t *slot_hints;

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

    /* Per-closure-arg capture types passed by caller (only when a param is a capturing TYPE_KIND_FN). */
    const type_id_t *const *arg_cap_types;
    const uint32_t *arg_ncaps;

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

    /* True when a `!` return had TYPE_UNKNOWN or an untagged integer literal. */
    bool returned_err_unknown;
    bool returned_err_literal;

    /* Error types of unjoined tasks spawned by this instance (outside inner join blocks). */
    type_id_array_t spawned_err_types;
    bool spawned_unknown;

    /* For task bodies: true when unjoined child tasks can fail (producing `task failed: ...`). */
    bool has_unjoined_err_children;

} fn_instance_t;

/* Arena-backed list of instance pointers. A zeroed value is an empty list. */
typedef array_t(fn_instance_t *) fn_instance_array_t;

#endif
