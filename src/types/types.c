/*
 * types/types.c - The interned type table, numeric literal rules, and the
 * diagnostic helper declared in types/types.h.
 *
 * Interning key
 * -------------
 * A type is interned under 8 canonical bytes: kind, is_signed, bits, a zero
 * byte, and fn_node in little-endian order. The bytes are built field by
 * field rather than copied from the struct, so padding never leaks into a
 * key and two equal types always produce the same key.
 */

#include "types/types.h"

#include <float.h>
#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

/* Bytes in one interning key. */
constexpr size_t TYPE_KEY_LEN = 8;

/* Writes the canonical key of `type` into `key`. See the file comment. */
static void type_key(type_t type, char key[TYPE_KEY_LEN]) {
    key[0] = (char)type.kind;
    key[1] = (char)(type.is_signed ? 1 : 0);
    key[2] = (char)type.bits;
    key[3] = 0;
    for (int i = 0; i < 4; i++) {
        key[4 + i] = (char)((type.fn_node >> (8 * i)) & 0xFFu);
    }
}

type_id_t type_intern(type_table_t *table, type_t type) {
    if (table == nullptr || table->arena == nullptr) {
        return TYPE_NONE;
    }
    char key[TYPE_KEY_LEN];
    type_key(type, key);
    str_t slice = {.ptr = key, .len = TYPE_KEY_LEN};
    void *found = nullptr;
    if (map_lookup(&table->index, slice, &found)) {
        return (type_id_t)(uintptr_t)found;
    }
    if (table->types.len >= (size_t)TYPE_NONE) {
        return TYPE_NONE;
    }
    type_id_t id = (type_id_t)table->types.len;
    if (!array_push(table->arena, &table->types, type)) {
        return TYPE_NONE;
    }
    if (!map_put(&table->index, slice, (void *)(uintptr_t)id)) {
        /* Keep the table consistent: an id that is not indexed is dropped. */
        table->types.len--;
        return TYPE_NONE;
    }
    return id;
}

bool type_table_init(type_table_t *table, arena_t *arena) {
    if (table == nullptr || arena == nullptr) {
        return false;
    }
    *table = (type_table_t){.arena = arena};
    map_init(&table->index, arena);

    /* Interned in id order; the static_asserts below pin the order. */
    static const type_t fixed[] = {
        {.kind = TYPE_KIND_ERROR, .fn_node = NODE_NONE},
        {.kind = TYPE_KIND_UNKNOWN, .fn_node = NODE_NONE},
        {.kind = TYPE_KIND_UNIT, .fn_node = NODE_NONE},
        {.kind = TYPE_KIND_BOOL, .fn_node = NODE_NONE},
        {.kind = TYPE_KIND_INT, .is_signed = true, .bits = 8, .fn_node = NODE_NONE},
        {.kind = TYPE_KIND_INT, .is_signed = true, .bits = 16, .fn_node = NODE_NONE},
        {.kind = TYPE_KIND_INT, .is_signed = true, .bits = 32, .fn_node = NODE_NONE},
        {.kind = TYPE_KIND_INT, .is_signed = true, .bits = 64, .fn_node = NODE_NONE},
        {.kind = TYPE_KIND_INT, .bits = 8, .fn_node = NODE_NONE},
        {.kind = TYPE_KIND_INT, .bits = 16, .fn_node = NODE_NONE},
        {.kind = TYPE_KIND_INT, .bits = 32, .fn_node = NODE_NONE},
        {.kind = TYPE_KIND_INT, .bits = 64, .fn_node = NODE_NONE},
        {.kind = TYPE_KIND_FLOAT, .bits = 32, .fn_node = NODE_NONE},
        {.kind = TYPE_KIND_FLOAT, .bits = 64, .fn_node = NODE_NONE},
    };
    static_assert(sizeof fixed / sizeof fixed[0] == TYPE_FIRST_FN,
                  "every fixed type id needs an entry");
    for (size_t i = 0; i < sizeof fixed / sizeof fixed[0]; i++) {
        if (type_intern(table, fixed[i]) != (type_id_t)i) {
            return false;
        }
    }
    return true;
}

type_id_t type_fn(type_table_t *table, node_id_t fn_node) {
    return type_intern(table, (type_t){.kind = TYPE_KIND_FN, .fn_node = fn_node});
}

const type_t *type_get(const type_table_t *table, type_id_t id) {
    if (table == nullptr || id == TYPE_NONE || (size_t)id >= table->types.len) {
        return nullptr;
    }
    return &table->types.items[id];
}

bool type_is_int(type_id_t id) {
    return id >= TYPE_I8 && id <= TYPE_UI64;
}

bool type_is_signed_int(type_id_t id) {
    return id >= TYPE_I8 && id <= TYPE_I64;
}

bool type_is_unsigned_int(type_id_t id) {
    return id >= TYPE_UI8 && id <= TYPE_UI64;
}

bool type_is_float(type_id_t id) {
    return id == TYPE_F32 || id == TYPE_F64;
}

bool type_is_numeric(type_id_t id) {
    return type_is_int(id) || type_is_float(id);
}

bool type_is_primitive(type_id_t id) {
    return type_is_numeric(id) || id == TYPE_BOOL;
}

bool type_is_sentinel(type_id_t id) {
    return id == TYPE_ERROR || id == TYPE_UNKNOWN;
}

node_id_t type_fn_node(const type_table_t *table, type_id_t id) {
    const type_t *type = type_get(table, id);
    if (type == nullptr || type->kind != TYPE_KIND_FN) {
        return NODE_NONE;
    }
    return type->fn_node;
}

type_id_t type_from_width_name(str_t name) {
    static const struct {
        const char *name;
        type_id_t id;
    } widths[] = {
        {"i8", TYPE_I8},     {"i16", TYPE_I16},   {"i32", TYPE_I32},   {"i64", TYPE_I64},
        {"ui8", TYPE_UI8},   {"ui16", TYPE_UI16}, {"ui32", TYPE_UI32}, {"ui64", TYPE_UI64},
        {"byte", TYPE_UI8},  {"f32", TYPE_F32},   {"f64", TYPE_F64},
    };
    for (size_t i = 0; i < sizeof widths / sizeof widths[0]; i++) {
        if (str_eq_cstr(name, widths[i].name)) {
            return widths[i].id;
        }
    }
    return TYPE_NONE;
}

const char *type_name(const type_table_t *table, type_id_t id, char *buf, size_t size) {
    if (buf == nullptr || size == 0) {
        return "";
    }
    static const char *const fixed[] = {
        "<error>", "<unknown>", "unit", "bool", "i8",   "i16", "i32",
        "i64",     "ui8",       "ui16", "ui32", "ui64", "f32", "f64",
    };
    static_assert(sizeof fixed / sizeof fixed[0] == TYPE_FIRST_FN,
                  "every fixed type id needs a name");
    const type_t *type = type_get(table, id);
    if (id < TYPE_FIRST_FN) {
        snprintf(buf, size, "%s", fixed[id]);
    } else if (type == nullptr) {
        snprintf(buf, size, "<none>");
    } else if (type->kind == TYPE_KIND_FN) {
        snprintf(buf, size, "fn#%" PRIu32, type->fn_node);
    } else {
        snprintf(buf, size, "<type %" PRIu32 ">", id);
    }
    return buf;
}

/* Value of hex digit `c`, or -1 when `c` is not one. */
static int digit_value(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

/*
 * Parses the decimal float (or decimal integer) `text`, with `_`
 * separators, as a double. Returns false when the copy without separators
 * cannot be allocated. strtod() reads the C locale's "." because the driver
 * never calls setlocale().
 */
static bool parse_double(str_t text, double *out) {
    char small[128];
    char *buf = small;
    if (text.len >= sizeof small) {
        buf = malloc(text.len + 1);
        if (buf == nullptr) {
            return false;
        }
    }
    size_t n = 0;
    for (size_t i = 0; i < text.len; i++) {
        if (text.ptr[i] != '_') {
            buf[n++] = text.ptr[i];
        }
    }
    buf[n] = '\0';
    *out = strtod(buf, nullptr);
    if (buf != small) {
        free(buf);
    }
    return true;
}

/* True when `magnitude`, negated when `negative`, fits integer type `type`. */
static bool int_fits(type_id_t type, uint64_t magnitude, bool negative) {
    static const uint8_t bits[] = {8, 16, 32, 64};
    if (type_is_signed_int(type)) {
        unsigned width = bits[type - TYPE_I8];
        uint64_t max_neg = UINT64_C(1) << (width - 1);
        return negative ? magnitude <= max_neg : magnitude <= max_neg - 1;
    }
    unsigned width = bits[type - TYPE_UI8];
    uint64_t max = width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
    return negative ? magnitude == 0 : magnitude <= max;
}

/*
 * type_check_literal(), with `as` (an integer type, or TYPE_NONE) in place
 * of the i64 default of an untagged integer literal.
 */
static literal_status_t check_literal(const ast_t *ast, node_id_t id, bool negated, type_id_t as,
                                      type_id_t *type) {
    if (type != nullptr) {
        *type = TYPE_ERROR;
    }
    const ast_node_t *node = ast_get(ast, id);
    if (node == nullptr || (node->kind != AST_NUMBER && node->kind != AST_TAGGED) ||
        ast->tokens == nullptr) {
        return LITERAL_NOT_NUMBER;
    }

    type_id_t target = TYPE_NONE;
    bool negative = false;
    uint32_t token = node->first_token;
    if (node->kind == AST_TAGGED) {
        if ((node->flags & AST_F_KNOWN_WIDTH) == 0) {
            return LITERAL_UNKNOWN_TAG;
        }
        target = type_from_width_name(ast_node_text(ast, node->a));
        if (target == TYPE_NONE) {
            return LITERAL_UNKNOWN_TAG;
        }
        negative = (node->flags & AST_F_NEGATIVE) != 0;
        token = node->last_token;
    }
    if (token >= ast->ntokens || ast->tokens[token].kind != TOK_NUMBER) {
        return LITERAL_NOT_NUMBER;
    }
    str_t text = token_text(ast->src, &ast->tokens[token]);

    /* A radix prefix wins over the float test: 0xE is hex, not an exponent. */
    unsigned radix = 10;
    size_t start = 0;
    if (text.len >= 2 && text.ptr[0] == '0' && (text.ptr[1] == 'x' || text.ptr[1] == 'X')) {
        radix = 16;
        start = 2;
    } else if (text.len >= 2 && text.ptr[0] == '0' && (text.ptr[1] == 'b' || text.ptr[1] == 'B')) {
        radix = 2;
        start = 2;
    }
    bool is_float = false;
    if (radix == 10) {
        for (size_t i = 0; i < text.len; i++) {
            char c = text.ptr[i];
            if (c == '.' || c == 'e' || c == 'E') {
                is_float = true;
            }
        }
    }
    if (target == TYPE_NONE) {
        target = is_float ? TYPE_F64 : as != TYPE_NONE ? as : TYPE_I64;
    }
    /* Negating an unsigned value is the checker's type error, not a range one. */
    if (negated && !type_is_unsigned_int(target)) {
        negative = !negative;
    }
    /* From here on the written type is known, even if the value is bad. */
    if (type != nullptr) {
        *type = target;
    }
    if (is_float && type_is_int(target)) {
        return LITERAL_FLOAT_TO_INT;
    }

    if (type_is_float(target) && radix == 10) {
        double value = 0;
        if (!parse_double(text, &value)) {
            return LITERAL_OOM;
        }
        if (isinf(value) || (target == TYPE_F32 && fabs(value) > (double)FLT_MAX)) {
            return LITERAL_OUT_OF_RANGE;
        }
        return LITERAL_OK;
    }

    /*
     * Accumulate the magnitude, refusing before a multiply could wrap. A
     * hex or binary literal with a float tag is also summed as a double,
     * since a float holds values past UINT64_MAX (`<f64> 0x1_0000_0000_0000_0000`).
     */
    uint64_t magnitude = 0;
    double real = 0;
    size_t digits = 0;
    bool overflow = false;
    for (size_t i = start; i < text.len; i++) {
        char c = text.ptr[i];
        if (c == '_') {
            continue;
        }
        int d = digit_value(c);
        if (d < 0 || (unsigned)d >= radix) {
            return LITERAL_BAD_DIGIT;
        }
        digits++;
        real = real * radix + d;
        if (magnitude > (UINT64_MAX - (uint64_t)d) / radix) {
            overflow = true;
        } else {
            magnitude = magnitude * radix + (uint64_t)d;
        }
    }
    if (digits == 0) {
        return LITERAL_NO_DIGITS;
    }
    if (type_is_float(target)) {
        bool too_big = isinf(real) || (target == TYPE_F32 && real > (double)FLT_MAX);
        return too_big ? LITERAL_OUT_OF_RANGE : LITERAL_OK;
    }
    if (overflow) {
        return LITERAL_OUT_OF_RANGE;
    }
    if (type_is_int(target) && !int_fits(target, magnitude, negative)) {
        return LITERAL_OUT_OF_RANGE;
    }
    return LITERAL_OK;
}

literal_status_t type_check_literal(const ast_t *ast, node_id_t id, bool negated,
                                    type_id_t *type) {
    return check_literal(ast, id, negated, TYPE_NONE, type);
}

literal_status_t type_check_literal_as(const ast_t *ast, node_id_t id, bool negated,
                                       type_id_t as) {
    return check_literal(ast, id, negated, type_is_int(as) ? as : TYPE_NONE, nullptr);
}

bool type_literal_range_deferred(const ast_t *ast, node_id_t id, bool negated) {
    type_id_t type = TYPE_ERROR;
    const ast_node_t *node = ast_get(ast, id);
    return !negated && node != nullptr && node->kind == AST_NUMBER &&
           check_literal(ast, id, false, TYPE_NONE, &type) == LITERAL_OUT_OF_RANGE &&
           type == TYPE_I64 && check_literal(ast, id, false, TYPE_UI64, nullptr) == LITERAL_OK;
}

bool types_report(arena_t *arena, diag_array_t *diags, const ast_t *ast, node_id_t id,
                  const char *fmt, ...) {
    if (diags == nullptr) {
        return true;
    }
    const ast_node_t *node = ast_get(ast, id);
    diag_t diag = {.line = 1, .col = 1};
    if (node != nullptr && ast->tokens != nullptr && node->first_token < ast->ntokens) {
        const token_t *tok = &ast->tokens[node->first_token];
        diag.offset = tok->offset;
        diag.line = tok->line;
        diag.col = tok->col;
    }

    va_list args;
    va_start(args, fmt);
    va_list copy;
    va_copy(copy, args);
    int len = vsnprintf(nullptr, 0, fmt, copy);
    va_end(copy);
    char *message = len < 0 ? nullptr : arena_alloc(arena, (size_t)len + 1);
    if (message != nullptr) {
        vsnprintf(message, (size_t)len + 1, fmt, args);
    }
    va_end(args);
    if (message == nullptr) {
        return false;
    }
    diag.message = message;
    return array_push(arena, diags, diag);
}
