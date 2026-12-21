/*
 * types/scope.h - Lexical scopes, the symbol table, and the resolve pass
 * that runs before type checking.
 *
 * Overview
 * --------
 * resolve_file() walks the whole tree once, in source order, with a stack
 * of lexical scopes. It binds every identifier use to the symbol it names,
 * gives every binding a local slot in its function's frame, and reports
 * every rule that does not depend on types:
 *
 *   - undefined names, use before definition, and redeclaration (nothing
 *     may be shadowed; see below);
 *   - captures: functions are closed, so a function body naming a `$`,
 *     `~`, or parameter bound outside it is an error, top-level bindings
 *     included; outer functions and `#` constants are usable;
 *   - bindings without an initializer;
 *   - assignment to a `$` or `#` binding;
 *   - `#` constants: a SCREAMING_SNAKE_CASE name and a value known at
 *     compile time (literals, `|` / `_`, other `#` constants, function
 *     literals, and operators, casts, and parentheses over them);
 *   - break / continue outside a loop, and a `:` else that does not follow
 *     a `?` or a conditional `:`;
 *   - code that can never run (see "Reachability" below);
 *   - a match without arms, and a `!` error return outside a function;
 *   - a width-tagged literal after a unary `-` or `!` (`-<i32> 32`: the
 *     sign belongs after the tag, `<i32> -32`); a cast is an expression
 *     like any other, so `-<i32> (x)` is fine;
 *   - unknown width tags and out-of-range numeric literals, except an
 *     untagged integer that fits ui64: whether it fits depends on the
 *     integer type it adopts, so the checker reports it (see "Literals" in
 *     types/check.h);
 *   - every construct the checker does not support yet.
 *
 * Resolution does not depend on argument types, so it is done once per
 * function rather than once per specialization, and each of these
 * diagnostics is reported once even when a function is specialized several
 * times or never called. The one exception is an untagged integer literal
 * too big for i64: the checker reports it, where the type it adopts is
 * known, so not in a function nobody calls. The checker (types/check.h)
 * then only computes types. An unsupported node is reported here and
 * never entered; the checker gives it TYPE_ERROR without a second message.
 *
 * Reachability
 * ------------
 * A statement that cannot complete ends the code of its block that can
 * run: a `^`, a `!` in a function, a `<` or a `>` in a loop (elsewhere
 * those two and a top-level `!` are errors of their own, and leave
 * nothing); an if / else chain that ends in an
 * unconditional `:` and none of whose blocks can reach its end; a match
 * with a `:` arm (or both `|` and `_` arms) none of whose arms can; and a
 * loop with neither a condition nor a `<` that can run. Everything after it
 * in the block is unreachable code, reported once, at its first statement
 * ("nothing after the '^' on line 2 can run"). Conditions are not
 * evaluated: `? _ { ... }` may run as far as this is concerned. A call is
 * not a jump either, even to a function that never returns. Unreachable
 * code is still resolved, so a function bound there can be called, but it
 * reports nothing more, adds nothing to its function's returns, and is
 * flagged RESOLVE_F_UNREACHABLE for the checker, which does not check it;
 * the body of a function literal in it is resolved as usual. A construct
 * the checker does not support counts as one that can complete.
 *
 * Returns
 * -------
 * `^ value` returns from the function (a bare `^` returns unit); at the
 * top level it is the script's result. `! value` is an error return, not
 * supported yet, and an error outside a function. A bare `^`
 * in a function that also has a `^ value` is "none", and so is reaching
 * the end of its body: either makes the function option-shaped, also not
 * supported yet (fn_info_t.return_unsupported). It is reported once, at
 * the first bare `^`, else at the function, and not for an end that can
 * be reached when a `!` already makes the function result-shaped.
 * Whether a `^` has a value is read from the source, not from its type:
 * `^ f()` has one even when `f` returns unit. The script follows the same
 * rules, as the function the file's top level is.
 */

#ifndef XO_TYPES_SCOPE_H
#define XO_TYPES_SCOPE_H

#include <stdint.h>

#include "base/arena.h"
#include "base/array.h"
#include "base/map.h"
#include "base/str.h"
#include "syntax/ast.h"
#include "syntax/lexer.h"

/* How a symbol or shape member was bound. */
typedef enum : uint8_t {
    BIND_DOLLAR, /* `$ name = value`: immutable */
    BIND_TILDE,  /* `~ name = value`: mutable */
    BIND_HASH,   /* `# name = value`: constant (immutable) */
    BIND_PARAM,  /* a function parameter: mutable, like `~` */
    BIND_MODULE, /* `/ path`: imported module namespace (not a runtime value) */
} bind_kind_t;

/* Index of a shape in `resolve_t.shapes`, or SHAPE_NONE. */
typedef uint32_t shape_id_t;

/* No shape. Never a valid index. */
constexpr shape_id_t SHAPE_NONE = UINT32_MAX;

/* Kind of one member declared inside a `%` or `@` shape block. */
typedef enum : uint8_t {
    MEMBER_FIELD,  /* non-function binding: stored in the shape struct */
    MEMBER_METHOD, /* function literal binding: specialized with implicit receiver */
} member_kind_t;

/* One member (field or method) of a named shape. */
typedef struct shape_member_t {
    /* Member name, aliasing `ast->src`. */
    str_t name;

    /* Declaring AST_BIND_ITEM node id. */
    node_id_t decl;

    /* For MEMBER_METHOD: the AST_FUNCTION node id. NODE_NONE for fields. */
    node_id_t fn_node;

    /* For MEMBER_FIELD: default initializer expression, or NODE_NONE if required. */
    node_id_t default_expr;

    /* Zero-based index among MEMBER_FIELD entries, or UINT32_MAX for methods. */
    uint32_t field_index;

    /* Field or method. */
    member_kind_t kind;

    /* Binding sigil: BIND_DOLLAR, BIND_TILDE, or BIND_HASH. */
    bind_kind_t bind_kind;

    /* True when default_expr passed the compile-time constant rules. */
    bool has_default;
} shape_member_t;

typedef array_t(shape_member_t) shape_member_array_t;

/* One named shape declared with `% name { ... }` and extended with `@ name { ... }`. */
typedef struct shape_info_t {
    /* Shape name, aliasing `ast->src`. */
    str_t name;

    /* Primary `% name { ... }` node id. */
    node_id_t decl;

    /* All members across `%` (first) and all `@` blocks (in source order). */
    shape_member_array_t members;

    /* Member name -> index in `members`, stored as (void *)(uintptr_t)idx. */
    map_t member_map;

    /* Number of MEMBER_FIELD members. */
    uint32_t nfields;

    /* True when check detected a value-containment cycle through this shape. */
    bool cyclic;
} shape_info_t;

typedef array_t(shape_info_t) shape_info_array_t;

/* Index of a symbol in `resolve_t.symbols`, or SYMBOL_NONE. */
typedef uint32_t symbol_id_t;

/* No symbol. Never a valid index. */
constexpr symbol_id_t SYMBOL_NONE = UINT32_MAX;

/*
 * Where a binding lives.
 *
 * `scope` is the id of the lexical scope that declared it: 0 is the file
 * scope, and every other block or function scope gets the next id in source
 * order. `index` is the binding's slot in its function's frame, counted
 * from 0 with the parameters first and then each binding in declaration
 * order; a shadowing binding gets a slot of its own. `<main>`'s frame holds
 * the top-level bindings (the globals) and the locals of its nested blocks.
 */
typedef struct local_slot_t {
    /* Declaring scope id, or UINT32_MAX in LOCAL_SLOT_NONE. */
    uint32_t scope;

    /* Frame slot within the owning function, or UINT32_MAX. */
    uint32_t index;
} local_slot_t;

/* No slot. */
constexpr local_slot_t LOCAL_SLOT_NONE = {.scope = UINT32_MAX, .index = UINT32_MAX};

/* One declared name. */
typedef struct symbol_t {
    /* The name's source text, aliasing `ast->src`. */
    str_t name;

    /* The declaring AST_BIND_ITEM, or the parameter's AST_IDENT. */
    node_id_t decl;

    /* The AST_FUNCTION whose frame holds the symbol; 0 (the file) for <main>. */
    node_id_t fn;

    /*
     * For a pre-declared `$ name = (...) { ... }` or `# NAME = (...) { ... }`
     * (see "Functions before their binding" in types/scope.c), the
     * AST_FUNCTION, whose type is known before any statement of its block
     * runs. NODE_NONE otherwise.
     */
    node_id_t fn_value;

    /* Scope and frame slot. */
    local_slot_t slot;

    /* `$`, `~`, `#`, parameter (mutable, like `~`), or imported module. */
    bind_kind_t kind;

    /* For BIND_MODULE: target module id in `resolve_t.mods`; else UINT32_MAX. */
    uint32_t mod_id;

    /*
     * True when declared in the file scope: a global. Functions are closed,
     * so a function body can use one only when it is a pre-declared
     * function or a `#` constant, like any other outer binding.
     */
    bool global;
} symbol_t;

/* Arena-backed list of symbols. A zeroed value is an empty list. */
typedef array_t(symbol_t) symbol_array_t;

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

    /*
     * True when the checker cannot know the function's return type: the body
     * has a `!` (result-shaped), a `^ value` and either a bare `^` or an
     * end that can be reached (option-shaped), `^ value` only in
     * unreachable code, or code that can run where the pass stopped at its
     * depth limit. The resolve pass reports why, and every instance gets
     * TYPE_ERROR as its return type without another message.
     */
    bool return_unsupported;
} fn_info_t;

/* Arena-backed list of function records. A zeroed value is an empty list. */
typedef array_t(fn_info_t) fn_info_array_t;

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

#endif
