/*
 * types/types/core.h - Core type ids, type table, predicates, and formatting.
 */

#ifndef XO_TYPES_TYPES_CORE_H
#define XO_TYPES_TYPES_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "base/arena.h"
#include "base/array.h"
#include "base/map.h"
#include "base/str.h"
#include "syntax/ast.h"

#define XO_TYPES_TYPES_H

#include <stdint.h>
#include <stdio.h>

#include "base/arena.h"
#include "base/array.h"
#include "base/map.h"
#include "base/str.h"
#include "syntax/ast.h"
#include "syntax/lexer.h"

/* Index of a type in `type_table_t.types`, or TYPE_NONE. */
typedef uint32_t type_id_t;

/* No type. Never a valid index; side tables use it for "not recorded". */
constexpr type_id_t TYPE_NONE = UINT32_MAX;

/*
 * Fixed ids of the types type_table_init() interns first, in this order.
 * `byte` is spelled in source but is the same type as ui8, so it has no id
 * of its own. Function types start at TYPE_FIRST_FN.
 */
constexpr type_id_t TYPE_ERROR = 0;
constexpr type_id_t TYPE_UNKNOWN = 1;
constexpr type_id_t TYPE_UNIT = 2;
constexpr type_id_t TYPE_BOOL = 3;
constexpr type_id_t TYPE_I8 = 4;
constexpr type_id_t TYPE_I16 = 5;
constexpr type_id_t TYPE_I32 = 6;
constexpr type_id_t TYPE_I64 = 7;
constexpr type_id_t TYPE_UI8 = 8;
constexpr type_id_t TYPE_UI16 = 9;
constexpr type_id_t TYPE_UI32 = 10;
constexpr type_id_t TYPE_UI64 = 11;
constexpr type_id_t TYPE_F32 = 12;
constexpr type_id_t TYPE_F64 = 13;
constexpr type_id_t TYPE_STR = 14;
constexpr type_id_t TYPE_NEVER = 15;
constexpr type_id_t TYPE_BYTES = 16;
constexpr type_id_t TYPE_LOCATOR = 17;
constexpr type_id_t TYPE_DURATION = 18;
constexpr type_id_t TYPE_FIRST_FN = 19;

/* What a type is. The underlying type keeps type_t small. */
typedef enum : uint8_t {
    TYPE_KIND_ERROR,   /* TYPE_ERROR only */
    TYPE_KIND_UNKNOWN, /* TYPE_UNKNOWN only */
    TYPE_KIND_UNIT,    /* the type of a function that returns nothing */
    TYPE_KIND_BOOL,    /* `|` and `_` */
    TYPE_KIND_INT,     /* signed or unsigned integer; see `is_signed`, `bits` */
    TYPE_KIND_FLOAT,   /* f32 or f64; see `bits` */
    TYPE_KIND_STR,      /* immutable UTF-8 slice `{ ptr, i64, ptr }` */
    TYPE_KIND_NEVER,    /* TYPE_NEVER only (uninhabited ok/err slot in task(Ok, Err)) */
    TYPE_KIND_BYTES,    /* immutable byte slice `{ ptr, i64, ptr }` */
    TYPE_KIND_LOCATOR,  /* immutable locator slice `{ ptr, i64, ptr }` */
    TYPE_KIND_DURATION, /* i64 nanosecond duration */
    TYPE_KIND_FN,      /* a function value; see `fn_node` */
    TYPE_KIND_SHAPE,   /* a named shape value type; see `shape_id` */
    TYPE_KIND_LIST,       /* heap list reference `[T]`; see `elem_type` */
    TYPE_KIND_MAP,        /* heap map reference `map(K, V)`; see `map_id` */
    TYPE_KIND_TUPLE,      /* immutable stack tuple `(T0, T1, ...)`; see `tuple_id` */
    TYPE_KIND_CLOSURE,     /* erased callable `fn(T1, ...) -> R`; see `closure_id` */
    TYPE_KIND_FN_PENDING,  /* checker-only pending callable group; see `pending_id` */
    TYPE_KIND_MAP_PENDING, /* checker-only pending map group; see `pending_id` */
    TYPE_KIND_RESULT,      /* tagged result sum `result(Ok, Err)`; see `result_id` */
    TYPE_KIND_OPTION,     /* tagged option sum `option(T)`; see `elem_type` */
    TYPE_KIND_UNION,      /* tagged shape union `union(S0, S1, ...)`; see `union_id` */
    TYPE_KIND_TASK,       /* concurrent task handle `task(Ok, Err)`; see `task_id` */
} type_kind_t;

/*
 * One interned type, 8 bytes. Fields that do not apply to `kind` are zero
 * (or NODE_NONE for `fn_node`/`shape_id`/`elem_type`/`closure_id`), which keeps
 * the interning key canonical.
 */
typedef struct type_t {
    /* Discriminator. */
    type_kind_t kind;

    /* TYPE_KIND_INT: true for i8..i64, false for ui8..ui64. */
    bool is_signed;

    /* TYPE_KIND_INT and TYPE_KIND_FLOAT: width in bits (8, 16, 32, 64). */
    uint8_t bits;

    /* Payload keyed by `kind`. */
    union {
        node_id_t fn_node;
        uint32_t shape_id;
        type_id_t elem_type;
        uint32_t tuple_id;
        uint32_t map_id;
        uint32_t closure_id;
        uint32_t pending_id;
        uint32_t result_id;
        uint32_t union_id;
        uint32_t task_id;
    };
} type_t;

/* Structural signature of an interned `TYPE_KIND_MAP` (`map(K, V)`). */
typedef struct map_sig_t {
    type_id_t key;
    type_id_t val;
} map_sig_t;

typedef array_t(map_sig_t) map_sig_array_t;

/* Structural signature of an interned `TYPE_KIND_TUPLE`. */
typedef struct tuple_sig_t {
    type_id_t *elems;
    uint32_t nelems;
} tuple_sig_t;

typedef array_t(tuple_sig_t) tuple_sig_array_t;

/* Structural signature of an interned `TYPE_KIND_TASK` (`task(Ok, Err)`). */
typedef struct task_sig_t {
    type_id_t ok;  /* TYPE_NEVER when the task has no success exit */
    type_id_t err; /* TYPE_NEVER when the task cannot fail */
} task_sig_t;

typedef array_t(task_sig_t) task_sig_array_t;

/* Structural signature of an interned `TYPE_KIND_RESULT`. */
typedef struct result_sig_t {
    type_id_t ok;
    type_id_t err;
} result_sig_t;

typedef array_t(result_sig_t) result_sig_array_t;

/* Canonical flattened sorted signature of an interned `TYPE_KIND_UNION`. */
typedef struct union_sig_t {
    type_id_t *variants;
    uint32_t nvariants;
} union_sig_t;

typedef array_t(union_sig_t) union_sig_array_t;

/* Structural signature of an interned `TYPE_KIND_CLOSURE`. */
typedef struct closure_sig_t {
    type_id_t *params;
    uint32_t nparams;
    type_id_t ret;
} closure_sig_t;

typedef array_t(closure_sig_t) closure_sig_array_t;

static_assert(sizeof(type_t) == 8, "type_t must stay 8 bytes");

/* Arena-backed list of types. A zeroed value is an empty list. */
typedef array_t(type_t) type_array_t;

/*
 * The interned type table.
 *
 * `types` is indexed by type_id_t. `index` maps the canonical bytes of a
 * type_t (see type_intern()) to its id, so a type is stored once. Both live
 * in `arena`. A zeroed table is not usable; call type_table_init().
 */
typedef struct type_table_t {
    /* Arena that owns `types` and the keys in `index`. Not owned. */
    arena_t *arena;

    /* Every interned type; a type's id is its index. */
    type_array_t types;

    /* Structural signatures indexed by `type_t.closure_id`. */
    closure_sig_array_t closures;

    /* Result signatures indexed by `type_t.result_id`. */
    result_sig_array_t results;

    /* Union signatures indexed by `type_t.union_id`. */
    union_sig_array_t unions;

    /* Task handle signatures indexed by `type_t.task_id`. */
    task_sig_array_t tasks;

    /* Tuple signatures indexed by `type_t.tuple_id`. */
    tuple_sig_array_t tuples;

    /* Map signatures indexed by `type_t.map_id`. */
    map_sig_array_t maps;

    /* Canonical key bytes -> id, stored as (void *)(uintptr_t)id. */
    map_t index;

    /* Optional shape names indexed by shape_id (for type_name()). Not owned. */
    const str_t *shape_names;
    uint32_t nshapes;
} type_table_t;

/*
 * Initializes `table` in `arena` and interns the fixed types, so that
 * TYPE_ERROR through TYPE_F64 name them.
 *
 * Returns false when an allocation fails; the table must then not be used.
 */
[[nodiscard]] bool type_table_init(type_table_t *table, arena_t *arena);

/*
 * Returns the id of `type`, interning it on first use. Two calls with equal
 * types return the same id.
 *
 * Returns TYPE_NONE when an allocation fails.
 */
[[nodiscard]] type_id_t type_intern(type_table_t *table, type_t type);

/*
 * Returns the function-value type of the AST_FUNCTION node `fn_node`,
 * interning it on first use. TYPE_NONE when an allocation fails.
 */
[[nodiscard]] type_id_t type_fn(type_table_t *table, node_id_t fn_node);

/*
 * Returns the shape value type for `shape_id`, interning it on first use.
 * TYPE_NONE when an allocation fails.
 */
[[nodiscard]] type_id_t type_shape(type_table_t *table, uint32_t shape_id);

/*
 * Returns the list type `[elem]`, interning it on first use.
 * TYPE_NONE when an allocation fails or `elem` is invalid.
 */
[[nodiscard]] type_id_t type_list(type_table_t *table, type_id_t elem);

/*
 * Interns the immutable stack tuple type `(elems[0], ..., elems[nelems-1])`
 * (`nelems >= 2`). TYPE_NONE on OOM or invalid element types.
 */
[[nodiscard]] type_id_t type_tuple(type_table_t *table, const type_id_t *elems,
                                   uint32_t nelems);

/* True when `id` is a `TYPE_KIND_TUPLE`. */
bool type_is_tuple(const type_table_t *table, type_id_t id);

/* Returns the signature of tuple type `id`, or NULL. */
const tuple_sig_t *type_tuple_sig(const type_table_t *table, type_id_t id);

/*
 * Interns the heap map type `map(key, val)`.
 * TYPE_NONE on OOM or invalid key/val types.
 */
[[nodiscard]] type_id_t type_map(type_table_t *table, type_id_t key, type_id_t val);

/* True when `id` is a `TYPE_KIND_MAP`. */
bool type_is_map(const type_table_t *table, type_id_t id);

/* Returns the signature of map type `id`, or NULL. */
const map_sig_t *type_map_sig(const type_table_t *table, type_id_t id);

/*
 * Interns a checker-internal pending map group type.
 * Always resolved to `TYPE_KIND_MAP` or `TYPE_ERROR` before `check_file()` returns.
 */
[[nodiscard]] type_id_t type_map_pending(type_table_t *table, uint32_t group_id);

/* True when `id` is a checker-internal `TYPE_KIND_MAP_PENDING`. */
bool type_is_map_pending(const type_table_t *table, type_id_t id);

/* Returns the group id of a `TYPE_KIND_MAP_PENDING` type, or `UINT32_MAX`. */
uint32_t type_map_pending_id(const type_table_t *table, type_id_t id);

/*
 * Returns the erased structural callable type `fn(params...) -> ret`,
 * interning it on first use. TYPE_NONE on OOM or invalid signature.
 */
[[nodiscard]] type_id_t type_closure(type_table_t *table, const type_id_t *params,
                                     uint32_t nparams, type_id_t ret);

/* True when `id` is an erased callable `TYPE_KIND_CLOSURE`. */
bool type_is_closure(const type_table_t *table, type_id_t id);

/* Returns the structural signature of closure type `id`, or NULL. */
const closure_sig_t *type_closure_sig(const type_table_t *table, type_id_t id);

/*
 * Interns a checker-internal pending callable group type.
 * Always resolved to TYPE_KIND_CLOSURE or TYPE_ERROR before check_file() returns.
 */
[[nodiscard]] type_id_t type_fn_pending(type_table_t *table, uint32_t group_id);

/* True when `id` is a checker-internal `TYPE_KIND_FN_PENDING`. */
bool type_is_fn_pending(const type_table_t *table, type_id_t id);

/* Returns the group id of a `TYPE_KIND_FN_PENDING` type, or UINT32_MAX. */
uint32_t type_fn_pending_id(const type_table_t *table, type_id_t id);

/*
 * Interns the tagged result type `result(ok, err)`. `TYPE_UNIT` is permitted
 * for `ok` (e.g., error-only functions returning `result(unit, str)`).
 * TYPE_NONE on OOM or invalid operand types.
 */
[[nodiscard]] type_id_t type_result(type_table_t *table, type_id_t ok, type_id_t err);

/* Looks up an already-interned `result(ok, err)` type without mutating `table`. */
type_id_t type_find_result(const type_table_t *table, type_id_t ok, type_id_t err);

/* True when `id` is a `TYPE_KIND_RESULT`. */
bool type_is_result(const type_table_t *table, type_id_t id);

/* Returns the signature of result type `id`, or NULL. */
const result_sig_t *type_result_sig(const type_table_t *table, type_id_t id);

/*
 * Interns the tagged option type `option(elem)` (variant 0 = `some(elem)`,
 * variant 1 = `none` with `TYPE_UNIT` payload). TYPE_NONE on OOM or invalid elem.
 */
[[nodiscard]] type_id_t type_option(type_table_t *table, type_id_t elem);

/* Looks up an already-interned `option(elem)` type without mutating `table`. */
type_id_t type_find_option(const type_table_t *table, type_id_t elem);

/* True when `id` is a `TYPE_KIND_OPTION`. */
bool type_is_option(const type_table_t *table, type_id_t id);

/* Returns the payload element type of option type `id`, or TYPE_NONE. */
type_id_t type_option_elem(const type_table_t *table, type_id_t id);

/*
 * Interns the concurrent task handle type `task(ok, err)`. `TYPE_NEVER` is
 * permitted for `ok` (error-only task) or `err` (infallible task), and
 * `TYPE_UNIT` is permitted for either. TYPE_NONE on OOM or invalid operands.
 */
[[nodiscard]] type_id_t type_task(type_table_t *table, type_id_t ok, type_id_t err);

/* True when `id` is a `TYPE_KIND_TASK`. */
bool type_is_task(const type_table_t *table, type_id_t id);

/* Returns the signature of task handle type `id`, or NULL. */
const task_sig_t *type_task_sig(const type_table_t *table, type_id_t id);

/*
 * Interns a canonical, flattened, deduplicated tagged union of concrete types,
 * sorted canonically by `(shape_id, type_id)`. If flattening & deduplication
 * yield exactly one type, returns that `type_id_t` directly. Returns TYPE_NONE
 * on OOM or if any flattened element is invalid, a sentinel, or pending.
 */
[[nodiscard]] type_id_t type_union(type_table_t *table, const type_id_t *variants,
                                   uint32_t nvariants);

/* True when `id` is a `TYPE_KIND_UNION`. */
bool type_is_union(const type_table_t *table, type_id_t id);

/* Returns the signature of union type `id`, or NULL. */
const union_sig_t *type_union_sig(const type_table_t *table, type_id_t id);

/* True when `id` is `TYPE_KIND_RESULT`, `TYPE_KIND_OPTION`, or `TYPE_KIND_UNION`. */
bool type_is_sum(const type_table_t *table, type_id_t id);

/* Returns the variant index of `variant_ty` inside `union_ty`, or UINT32_MAX. */
uint32_t type_union_variant_index(const type_table_t *table, type_id_t union_ty,
                                  type_id_t variant_ty);

/* Number of variants in a sum type (`2` for result, `nvariants` for union, else `0`). */
uint32_t type_sum_variant_count(const type_table_t *table, type_id_t id);

/* Payload type for variant `idx` of a sum type, or TYPE_NONE. */
type_id_t type_sum_variant_type(const type_table_t *table, type_id_t id, uint32_t idx);

/*
 * Registers `names[0..count-1]` so type_name() can print shape names.
 * The slice array must outlive `table`.
 */
void type_table_set_shape_names(type_table_t *table, const str_t *names, uint32_t count);

/* The type with `id`, or NULL when `id` is not in the table. */
const type_t *type_get(const type_table_t *table, type_id_t id);

/* True when `id` is a named shape type. */
bool type_is_shape(const type_table_t *table, type_id_t id);

/* The shape index of shape type `id`, or UINT32_MAX when not a shape. */
uint32_t type_shape_id(const type_table_t *table, type_id_t id);

/* True when `id` is a list type `[T]`. */
bool type_is_list(const type_table_t *table, type_id_t id);

/* The element type of list type `id`, or TYPE_NONE when not a list. */
type_id_t type_list_elem(const type_table_t *table, type_id_t id);

/* True for i8..i64 and ui8..ui64. */
bool type_is_int(type_id_t id);

/* True for i8..i64. */
bool type_is_signed_int(type_id_t id);

/* True for ui8..ui64. */
bool type_is_unsigned_int(type_id_t id);

/* True for f32 and f64. */
bool type_is_float(type_id_t id);

/* True for every integer and float type. */
bool type_is_numeric(type_id_t id);

/* True for the types `==` can compare: integers, floats, and bool. */
bool type_is_primitive(type_id_t id);
static inline bool type_is_str_like(type_id_t id) {
    return id == TYPE_STR || id == TYPE_BYTES || id == TYPE_LOCATOR;
}

/* True when `id` is TYPE_ERROR or TYPE_UNKNOWN, the two sentinels. */
bool type_is_sentinel(type_id_t id);

/*
 * The AST_FUNCTION node of function type `id`, or NODE_NONE when `id` is
 * not a function type.
 */
node_id_t type_fn_node(const type_table_t *table, type_id_t id);

/*
 * The type a width tag names: i8, i16, i32, i64, ui8, ui16, ui32, ui64,
 * byte (ui8), f32, or f64. TYPE_NONE for any other name.
 */
type_id_t type_from_width_name(str_t name);

/*
 * Writes the name of type `id` into `buf` (at most `size` bytes, always
 * NUL-terminated when `size` > 0) and returns `buf`.
 *
 * Names are the source spelling for primitives (i64, ui8, f32, bool),
 * `unit`, `fn#<node>` for a function value, and `<error>` / `<unknown>` for
 * the sentinels. `byte` prints as ui8. An id not in the table is `<none>`.
 * The fixed types (below TYPE_FIRST_FN) are named even when `table` is NULL.
 * 32 bytes always hold the whole name.
 */
const char *type_name(const type_table_t *table, type_id_t id, char *buf, size_t size);

#endif
