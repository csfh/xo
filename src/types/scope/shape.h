/*
 * types/scope/shape.h - Binding kinds, shapes, symbols, and local slots.
 */

#ifndef XO_TYPES_SCOPE_SHAPE_H
#define XO_TYPES_SCOPE_SHAPE_H

#include "base/map.h"
#include "syntax/ast.h"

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

    /* True for anonymous structural `{ k: v }` object types (no declared name). */
    bool is_anon;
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

    /* True when declared in the file scope (a global). */
    bool global;

    /* True when this symbol is a synthetic capture slot created by a closure. */
    bool is_capture;
} symbol_t;

/* Arena-backed list of symbols. A zeroed value is an empty list. */
typedef array_t(symbol_t) symbol_array_t;


#endif
