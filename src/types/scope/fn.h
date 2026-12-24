/*
 * types/scope/fn.h - Function metadata, interpolation pieces, resolve
 * result, and public resolver entry points.
 */

#ifndef XO_TYPES_SCOPE_FN_H
#define XO_TYPES_SCOPE_FN_H

#include "types/scope/shape.h"

/*
 * One captured binding in a function's flat capture list.
 * `outer_sym` belongs to the immediately enclosing function (either the
 * original binding or that function's own capture symbol); `local_sym` is the
 * synthetic immutable symbol inside this function stored at `slot_index`.
 */
typedef struct fn_capture_t {
    symbol_id_t outer_sym;
    symbol_id_t local_sym;
    symbol_id_t root_sym;
    uint32_t slot_index;
} fn_capture_t;

typedef array_t(fn_capture_t) fn_capture_array_t;

/* What the resolve pass learned about one function (or the file). */
typedef struct fn_info_t {
    /* The AST_FUNCTION node, or 0 (the file node) for <main>. */
    node_id_t node;

    /* The statements: the function's block, or the file node for <main>. */
    node_id_t body;

    /*
     * The name the function was bound to when it is the initializer of a
     * binding (`$ fib = (n) { ... }`); empty otherwise. Aliases `ast->src`.
     */
    str_t name;

    /*
     * Inclusive range of node ids in the function's subtree, including
     * nested functions. Per-instance side tables cover exactly this range.
     */
    node_id_t lo;
    node_id_t hi;

    /* Number of frame slots (implicit receiver included for methods, plus parameters). */
    uint32_t nslots;

    /* Number of explicit parameters (excluding the implicit receiver of a method). */
    uint32_t nparams;

    /* True when this function is a method declared inside a `%` or `@` block. */
    bool is_method;

    /* True when this function record is a spawned task body (`+ { ... }`). */
    bool is_task;

    /* Flat ordered capture list for nested functions / closures. */
    fn_capture_array_t captures;

    /* Enclosing function AST node (NODE_NONE for <main>). */
    node_id_t parent_fn;

    /* Body scope id (used for synthetic capture slots added post-walk). */
    uint32_t body_scope;

    /* Owning shape for a method, or SHAPE_NONE for a plain function / <main>. */
    shape_id_t shape;

    /* Implicit receiver symbol (slot 0) for a method, or SYMBOL_NONE. */
    symbol_id_t recv_sym;

    /*
     * True when control can reach the end of the body without a `^` (or a
     * `!`): the body's last statement that can run can complete (see
     * "Reachability" above). Reaching the end returns unit, or none in a
     * function that also has a `^ value`, which makes it option-shaped.
     */
    bool falls_off;

    /* True when the function contains at least one reachable `!` error return. */
    bool has_err_return;

    /* True when the function contains a reachable unbound `& { ... }` that can propagate errors. */
    bool has_unbound_effect;

    /* True when the function contains at least one reachable `^ value` return. */
    bool has_val_return;

    /*
     * True when the function is option-shaped: it has a reachable `^ value`
     * and also a reachable bare `^` or falls off the end (returning `none`).
     */
    bool is_option;

    /* True when this 0-arg stdlib constructor directly returns `runtime.map_make()`. */
    bool is_map_make;

    /*
     * True when the checker cannot know the function's return type:
     * `^ value` only in unreachable code, or code that can run where the pass
     * stopped at its depth limit. The resolve pass reports why, and every
     * instance gets TYPE_ERROR as its return type without another message.
     */
    bool return_unsupported;
} fn_info_t;

/* Arena-backed list of function records. A zeroed value is an empty list. */
typedef array_t(fn_info_t) fn_info_array_t;

/* What the resolver, or once types are known the checker, says about a value that
 * takes a run to work out: a `#` constant by its name, and the default of a field
 * by the names of the field and its shape. */
#define NOT_CONSTANT_FMT                                                                  \
    "the value of '#' constant '%.*s' must be known at compile time (literals, '#' "      \
    "constants, functions, operators, and casts)"
#define NOT_CONSTANT_DEFAULT_FMT                                                          \
    "default value for field '%.*s' of shape '%.*s' must be known at compile time"

/* Bits in `resolve_t.flags`. */
enum : uint16_t {
    /*
     * bind_item: a `~` item that reassigns an existing binding.
     * ident: the target of an AST_ASSIGN that assigns its symbol.
     */
    RESOLVE_F_ASSIGN = 1u << 0,

    /*
     * Any node: the walk reached its depth limit here and did not enter
     * the node. "nesting too deep to check" was reported once; the checker
     * gives the node TYPE_ERROR and does not enter it either.
     */
    RESOLVE_F_TOO_DEEP = 1u << 1,

    /*
     * bind_item: a `#` item whose value passed the constant rules, so its
     * type is the same wherever it is read and can be computed without
     * running anything else. A rejected `#` item does not get it.
     */
    RESOLVE_F_CONSTANT = 1u << 2,

    /*
     * Any node: the resolve pass reported the node itself as invalid (a
     * width tag after a unary, as in `-<i32> 32`) and did not enter it.
     * The checker gives it TYPE_ERROR without entering it or reporting.
     */
    RESOLVE_F_REJECTED = 1u << 3,

    /*
     * Statement: the first one of its block that can never run (see
     * "Reachability" above). "unreachable code" was reported here; the
     * checker checks neither it nor the rest of the block.
     */
    RESOLVE_F_UNREACHABLE = 1u << 4,

    /*
     * Call node: a direct call to the privileged `runtime.print_value(x)`.
     */
    RESOLVE_F_BUILTIN_PRINT = 1u << 5,

    /*
     * Field node: a module-qualified reference (`mod.name`) resolved to an
     * exported symbol in `symbol_of[node]`.
     */
    RESOLVE_F_MOD_REF = 1u << 6,

    /*
     * Call node: direct calls to privileged `runtime.sleep_ms(ms)` and
     * `runtime.now_ms()`.
     */
    RESOLVE_F_SLEEP_MS = 1u << 7,
    RESOLVE_F_NOW_MS = 1u << 8,

    /* Effect node: control can fall off the end of its block (succeeding with unit). */
    RESOLVE_F_FALLS_OFF = 1u << 9,

    /* Call node: direct call to privileged `runtime.map_make()`. */
    RESOLVE_F_MAP_MAKE = 1u << 10,

    /* Call node: direct call to a privileged `runtime.str_*` intrinsic. */
    RESOLVE_F_STR_INTRINSIC = 1u << 11,

    /* Call node: direct call to a `runtime.<name>` in the table of types/rtcall.h. */
    RESOLVE_F_RTCALL = 1u << 12,
};

/*
 * One decoded piece of an interpolated rich string (`"..."`).
 * Stored in `resolve_t.interp_of[node]` without mutating `ast_t`.
 */
typedef struct interp_piece_t {
    /* Decoded literal bytes when !is_hole; raw hole expression slice when is_hole. */
    str_t text;

    /* When is_hole: parsed hole AST, its expression node, and resolve side tables. */
    ast_t hole_ast;
    node_id_t hole_expr;
    symbol_id_t *symbol_of;
    shape_id_t *shape_of;
    uint32_t *member_of;
    uint32_t *scope_of;
    uint16_t *flags;

    /* Source offset/line/col of the hole expression for diagnostic adjustment. */
    size_t offset;
    uint32_t line;
    uint32_t col;
    bool is_hole;
} interp_piece_t;

typedef struct interp_info_t {
    interp_piece_t *pieces;
    uint32_t npieces;
} interp_info_t;

struct module_graph_t;

/*
 * Result of the resolve pass. Every per-node array has `ast->nodes.len`
 * entries and lives in the arena passed to resolve_file().
 */
typedef struct resolve_t {
    /* The tree that was resolved. Not owned. */
    const ast_t *ast;

    /* Loaded module graph when resolved via resolve_modules(), else NULL. */
    const struct module_graph_t *mods;

    /* Every symbol; a symbol's id is its index. Never grows after resolve_file(). */
    symbol_array_t symbols;

    /* Every function, in source order; fns.items[0] is <main>. */
    fn_info_array_t fns;

    /* Every named shape declared at file scope. */
    shape_info_array_t shapes;

    /* Shape name -> shape_id_t, stored as (void *)(uintptr_t)id. */
    map_t shape_map;

    /* Shape names indexed by shape_id (for type_table_set_shape_names()). */
    str_t *shape_names;

    /*
     * Per node. For an AST_IDENT use: the symbol it names. For an
     * AST_BIND_ITEM: the symbol it declares, or assigns when
     * RESOLVE_F_ASSIGN is set. For a parameter AST_IDENT: its own symbol.
     * SYMBOL_NONE when the node names nothing or the name was diagnosed.
     */
    symbol_id_t *symbol_of;

    /* Per node. Index into `fns` for AST_FUNCTION nodes and the file; else UINT32_MAX. */
    uint32_t *fn_index;

    /* Per node. Index into `shapes` for shape decls, literals, and receivers; else SHAPE_NONE. */
    shape_id_t *shape_of;

    /* Per node. Member index inside the owning shape for shape bind items; else UINT32_MAX. */
    uint32_t *member_of;

    /* Per node. Lexical scope id for AST_BLOCK and file node 0; else UINT32_MAX. */
    uint32_t *scope_of;

    /* Per node. Decoded interpolated string pieces for AST_STRING with holes; else NULL. */
    interp_info_t **interp_of;

    /* Per node. RESOLVE_F_* bits. */
    uint16_t *flags;

    /* Number of lexical scopes created, the file scope included. */
    uint32_t nscopes;

    /* True when an allocation failed; the result must then not be used. */
    bool oom;

    /* True when any resolve diagnostic was emitted or AST_ERROR was seen. */
    bool has_errors;
} resolve_t;

/*
 * Resolves every name in `ast` and reports the rules listed in the file
 * comment to `diags`.
 *
 * Parameters:
 *   arena - Arena that owns the result and any growth of `diags`. Messages
 *           that name a symbol or type are formatted into it.
 *   ast   - A tree from parse_tokens() without `oom` set. AST_ERROR nodes
 *           are skipped silently: the parser already reported them.
 *   diags - Diagnostic list to append to, or NULL to drop the messages.
 *
 * Returns:
 *   The tables described on resolve_t. `oom` is set, and the tables must
 *   not be used, when an allocation failed.
 */
[[nodiscard]] resolve_t resolve_file(arena_t *arena, const ast_t *ast, diag_array_t *diags);

/* Resolves a bundled multi-module graph loaded by `loader_load()`. */
[[nodiscard]] resolve_t resolve_modules(arena_t *arena, const struct module_graph_t *mods,
                                        diag_array_t *diags);

/*
 * The "not supported yet" message for node `id`, or NULL when the checker
 * handles its kind.
 *
 * The node itself is judged, not its children: a for-in AST_LOOP, a `..`
 * AST_BINARY, an AST_CALL whose callee is not a name, a typed match arm,
 * and kinds such as AST_STRING or AST_FIELD are unsupported. The resolve
 * pass reports the message and does not enter the node, so its subtree is
 * never cut at the depth limit, and no later walk enters it either; the
 * checker uses the same answer to give such a node TYPE_ERROR silently.
 */
const char *resolve_unsupported(const ast_t *ast, node_id_t id);

/* The source sigil of `kind`: "$", "~", "#", or "param". */
const char *bind_kind_name(bind_kind_t kind);

/* Looks up a shape by name in `names`, returning SHAPE_NONE when not found. */
shape_id_t resolve_find_shape(const resolve_t *names, str_t name);

/* Looks up a member by name on shape `sid`, returning NULL when not found. */
const shape_member_t *resolve_find_member(const resolve_t *names, shape_id_t sid, str_t name);

/*
 * The `?` invariant clauses (AST_CONTRACT nodes) of shape `sid`, in source
 * order. Each has a fn_info_t of its own, a method with no parameters.
 */
node_list_t resolve_shape_invariants(const resolve_t *names, shape_id_t sid);

#endif
