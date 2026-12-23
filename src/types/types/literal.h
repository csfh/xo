/*
 * types/types/literal.h - Literal numeric, string, and interpolation
 * decoding plus type diagnostic reporting.
 */

#ifndef XO_TYPES_TYPES_LITERAL_H
#define XO_TYPES_TYPES_LITERAL_H

#include "types/types/core.h"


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

/*
 * Parses an AST_DURATION literal (units us, ms, s, m, h; decimal, 0x, 0b, 0o,
 * with '_' separators) into an i64 nanosecond count. Returns false when the
 * literal is malformed or its nanosecond value does not fit in i64 (respecting
 * `negated` for unary `-` so the minimum i64 magnitude is representable).
 */
bool type_parse_duration(const ast_t *ast, node_id_t id, bool negated, int64_t *out_ns);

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
