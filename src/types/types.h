/*
 * types/types.h - Interned types for the check stage, and the numeric
 * literal rules every pass shares.
 *
 * Overview
 * --------
 * Every type the checker talks about is interned once in a type_table_t, so
 * two types are equal exactly when their type_id_t values are equal. The
 * table lives in an arena and has no removal: a type is valid for as long as
 * its table.
 *
 * The primitive types are interned first, in a fixed order, so their ids are
 * compile-time constants (TYPE_I64, TYPE_BOOL, ...) that need no lookup. Only
 * function types are interned on demand. A function type names the
 * AST_FUNCTION node it was written as: currently a function value is known
 * statically and is only ever called directly, so the node is the whole
 * identity of the value.
 *
 * Two ids are sentinels rather than types a program can have:
 *
 *   TYPE_ERROR    the type of something already diagnosed. Every rule that
 *                 sees it stays quiet, so one mistake gives one diagnostic.
 *   TYPE_UNKNOWN  the return type of a function whose body is still being
 *                 checked, seen through a recursive call. The checker
 *                 re-checks a body once that return type is known.
 *
 * Literals
 * --------
 * type_check_literal() decides the type of an AST_NUMBER or AST_TAGGED node
 * and whether its value fits. Both the resolve pass, which reports a bad
 * literal once, and the checker, which only needs the type, call it, so the
 * two can never disagree.
 */

#ifndef XO_TYPES_TYPES_H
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
constexpr type_id_t TYPE_FIRST_FN = 15;

/* What a type is. The underlying type keeps type_t small. */
typedef enum : uint8_t {
    TYPE_KIND_ERROR,   /* TYPE_ERROR only */
    TYPE_KIND_UNKNOWN, /* TYPE_UNKNOWN only */
    TYPE_KIND_UNIT,    /* the type of a function that returns nothing */
    TYPE_KIND_BOOL,    /* `|` and `_` */
    TYPE_KIND_INT,     /* signed or unsigned integer; see `is_signed`, `bits` */
    TYPE_KIND_FLOAT,   /* f32 or f64; see `bits` */
    TYPE_KIND_STR,     /* immutable UTF-8 slice `{ ptr, i64, ptr }` */
    TYPE_KIND_FN,      /* a function value; see `fn_node` */
    TYPE_KIND_SHAPE,   /* a named shape value type; see `shape_id` */
    TYPE_KIND_LIST,    /* heap list reference `[T]`; see `elem_type` */
} type_kind_t;

/*
 * One interned type, 8 bytes. Fields that do not apply to `kind` are zero
 * (or NODE_NONE for `fn_node`/`shape_id`/`elem_type`), which keeps the
 * interning key canonical.
 */
typedef struct type_t {
    /* Discriminator. */
    type_kind_t kind;

    /* TYPE_KIND_INT: true for i8..i64, false for ui8..ui64. */
    bool is_signed;

    /* TYPE_KIND_INT and TYPE_KIND_FLOAT: width in bits (8, 16, 32, 64). */
    uint8_t bits;

    /* TYPE_KIND_FN: fn node. TYPE_KIND_SHAPE: shape id. TYPE_KIND_LIST: elem type id. */
    union {
        node_id_t fn_node;
        uint32_t shape_id;
        type_id_t elem_type;
    };
} type_t;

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

/* Outcome of type_check_literal(). */
typedef enum : uint8_t {
    LITERAL_OK,           /* the literal has the returned type */
    LITERAL_NOT_NUMBER,   /* the node is not AST_NUMBER or AST_TAGGED */
    LITERAL_UNKNOWN_TAG,  /* AST_TAGGED without AST_F_KNOWN_WIDTH */
    LITERAL_NO_DIGITS,    /* `0x`, `0b`, or `0x_` with no digit */
    LITERAL_BAD_DIGIT,    /* a digit outside the radix, such as `0b2` */
    LITERAL_FLOAT_TO_INT, /* a float literal tagged with an integer type */
    LITERAL_OUT_OF_RANGE, /* the value does not fit the literal's type */
} literal_status_t;

/* Decoded value of a numeric literal returned by type_eval_literal(). */
typedef struct literal_val_t {
    union {
        uint64_t u; /* two's-complement bits for signed/unsigned integers */
        double f;   /* signed value for f32/f64 */
    };
} literal_val_t;

/*
 * Decides the type of the AST_NUMBER or AST_TAGGED node `id` and checks that
 * its value fits that type.
 *
 * An untagged integer (decimal, `0x`, or `0b`, with `_` separators) is i64;
 * an untagged decimal with `.` or an exponent is f64. A tagged literal has
 * its tag's type, and AST_F_NEGATIVE makes the value negative, so `<i8> -128`
 * fits and `<ui8> -1` does not. An integer literal may carry a float tag
 * (`<f32> 1`); a float literal may not carry an integer tag.
 *
 * `negated` says the literal is the direct operand of a unary minus
 * (`-9223372036854775808`). The range is then checked for the negated
 * value, so the most negative value of each type can be written; for a
 * tagged literal it flips the sign AST_F_NEGATIVE gives (the checker rejects
 * a tag after a minus, `- <i8> 128`, but the value is still defined here).
 * It is ignored for an unsigned type: negating an unsigned value is a type
 * error the checker reports, not a range error.
 *
 * Returns the status. `*type` receives the type the literal was written as
 * (its tag's type, or the i64 / f64 default) whenever that is known, even
 * when the status is not LITERAL_OK, so a diagnostic can name it; it is
 * TYPE_ERROR for LITERAL_NOT_NUMBER and LITERAL_UNKNOWN_TAG. Callers that
 * need the literal's checked type use it only on LITERAL_OK. `type` may be
 * NULL.
 */
literal_status_t type_check_literal(const ast_t *ast, node_id_t id, bool negated,
                                    type_id_t *type);

/*
 * Checks the untagged integer literal `id` as integer type `as`, the type
 * it adopts from its context (see "Literals" in types/check.h): the value,
 * negated when `negated`, must fit `as`. For a tagged or float literal, or
 * when `as` is not an integer type, this is type_check_literal().
 */
literal_status_t type_check_literal_as(const ast_t *ast, node_id_t id, bool negated,
                                       type_id_t as);

/*
 * True when node `id` is an untagged integer AST_NUMBER (decimal without `.`,
 * `e`, or `E`, or `0x`/`0b` radix). Does not parse or allocate.
 */
bool type_is_int_literal(const ast_t *ast, node_id_t id);

/*
 * Decodes and range-checks numeric literal `id` (with `negated` and optional
 * adopted integer type `as`, or TYPE_NONE for default i64/f64). Writes the
 * exact bit pattern (`u`) or float value (`f`) to `*out` on LITERAL_OK.
 */
literal_status_t type_eval_literal(const ast_t *ast, node_id_t id, bool negated, type_id_t as,
                                   literal_val_t *out);

/*
 * True when the untagged integer literal `id` does not fit i64 but would
 * fit ui64, and is not `negated` (a negative value never fits ui64). Its
 * range then depends on the type it ends up with: `x + 18446744073709551615`
 * is fine when `x` is ui64. The resolve pass leaves such a literal to the
 * checker, which reports it against its final type; every other range
 * error is the resolve pass's.
 */
bool type_literal_range_deferred(const ast_t *ast, node_id_t id, bool negated);

/* Outcome of type_decode_string(). */
typedef enum : uint8_t {
    STRING_OK,            /* decoded cleanly into *out (when non-NULL) */
    STRING_NOT_STRING,    /* node is not AST_STRING or has invalid delimiters */
    STRING_INTERPOLATION, /* rich string contains an unescaped '{' */
    STRING_OOM,           /* arena allocation failed */
} string_status_t;

/*
 * Decodes AST_STRING node `id` according to NORTHSTAR.md section 2:
 *   - pure `'...'`: raw bytes (backslash has no escape meaning)
 *   - rich `"..."`: decodes \n \t \r \\ \" \{ \} and \xHH / \XHH; rejects
 *     any unescaped '{' with STRING_INTERPOLATION.
 *
 * When `out` is NULL, only validates the string (zero allocation). When
 * `out` is non-NULL, pure strings alias `ast->src` and rich strings are
 * decoded into `arena`.
 */
string_status_t type_decode_string(arena_t *arena, const ast_t *ast, node_id_t id, str_t *out);

/* One scanned piece of an interpolated rich string (`"..."`). */
typedef struct str_interp_piece_t {
    /* Decoded literal bytes when !is_hole, or raw expression slice when is_hole. */
    str_t text;
    /* Source position of the hole's `{` (or first byte inside). */
    size_t offset;
    uint32_t line;
    uint32_t col;
    bool is_hole;
} str_interp_piece_t;

typedef array_t(str_interp_piece_t) str_interp_piece_array_t;

typedef enum : uint8_t {
    INTERP_OK,
    INTERP_NOT_STRING,
    INTERP_UNTERMINATED,
    INTERP_EMPTY,
    INTERP_DOUBLE_QUOTE,
    INTERP_OOM,
} interp_status_t;

/*
 * Splits an interpolated rich string AST_STRING node `id` into alternating
 * decoded literal pieces and raw `{expr}` hole slices. Tracks nested `{}` and
 * pure `'...'` quotes inside holes; rejects `"` inside a hole, empty holes
 * `{}`, and unterminated holes. On error writes the offending byte position
 * to `*err_offset` / `*err_line` / `*err_col` (when non-NULL).
 */
interp_status_t type_scan_interp(arena_t *arena, const ast_t *ast, node_id_t id,
                                 str_interp_piece_array_t *out,
                                 size_t *err_offset, uint32_t *err_line, uint32_t *err_col);

/*
 * Appends a diagnostic positioned at the first token of node `id`, with a
 * message formatted by vsnprintf() into `arena`.
 *
 * The message lives as long as `arena`, which also backs `diags`. A NULL
 * `diags` drops the message. Returns false when an allocation fails (the
 * diagnostic is then not appended).
 */
[[nodiscard, gnu::format(printf, 5, 6)]]
bool types_report(arena_t *arena, diag_array_t *diags, const ast_t *ast, node_id_t id,
                  const char *fmt, ...);

#endif
