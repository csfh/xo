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

/* Canonicalizes unused fields so equal types share one key. */
static type_t canonical_type(type_t type) {
    if (type.kind != TYPE_KIND_INT) {
        type.is_signed = false;
    }
    if (type.kind != TYPE_KIND_INT && type.kind != TYPE_KIND_FLOAT) {
        type.bits = 0;
    }
    if (type.kind != TYPE_KIND_FN && type.kind != TYPE_KIND_SHAPE &&
        type.kind != TYPE_KIND_LIST) {
        type.fn_node = NODE_NONE;
    }
    return type;
}

type_id_t type_intern(type_table_t *table, type_t type) {
    if (table == nullptr || table->arena == nullptr) {
        return TYPE_NONE;
    }
    if ((type.kind == TYPE_KIND_FN && type.fn_node == NODE_NONE) ||
        (type.kind == TYPE_KIND_SHAPE && type.shape_id == UINT32_MAX) ||
        (type.kind == TYPE_KIND_LIST && type.elem_type == TYPE_NONE)) {
        return TYPE_NONE;
    }
    type = canonical_type(type);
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
        {.kind = TYPE_KIND_STR, .fn_node = NODE_NONE},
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

type_id_t type_shape(type_table_t *table, uint32_t shape_id) {
    return type_intern(table, (type_t){.kind = TYPE_KIND_SHAPE, .shape_id = shape_id});
}

type_id_t type_list(type_table_t *table, type_id_t elem) {
    if (elem == TYPE_NONE || elem == TYPE_UNIT || type_is_sentinel(elem)) {
        return TYPE_NONE;
    }
    return type_intern(table, (type_t){.kind = TYPE_KIND_LIST, .elem_type = elem});
}

void type_table_set_shape_names(type_table_t *table, const str_t *names, uint32_t count) {
    if (table == nullptr) {
        return;
    }
    table->shape_names = names;
    table->nshapes = count;
}

const type_t *type_get(const type_table_t *table, type_id_t id) {
    if (table == nullptr || id == TYPE_NONE || (size_t)id >= table->types.len) {
        return nullptr;
    }
    return &table->types.items[id];
}

bool type_is_shape(const type_table_t *table, type_id_t id) {
    const type_t *type = type_get(table, id);
    return type != nullptr && type->kind == TYPE_KIND_SHAPE;
}

uint32_t type_shape_id(const type_table_t *table, type_id_t id) {
    const type_t *type = type_get(table, id);
    if (type == nullptr || type->kind != TYPE_KIND_SHAPE) {
        return UINT32_MAX;
    }
    return type->shape_id;
}

bool type_is_list(const type_table_t *table, type_id_t id) {
    const type_t *type = type_get(table, id);
    return type != nullptr && type->kind == TYPE_KIND_LIST;
}

type_id_t type_list_elem(const type_table_t *table, type_id_t id) {
    const type_t *type = type_get(table, id);
    if (type == nullptr || type->kind != TYPE_KIND_LIST) {
        return TYPE_NONE;
    }
    return type->elem_type;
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
        "str",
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
    } else if (type->kind == TYPE_KIND_SHAPE) {
        if (table != nullptr && table->shape_names != nullptr &&
            type->shape_id < table->nshapes && table->shape_names[type->shape_id].len > 0) {
            snprintf(buf, size, "%.*s", STR_ARG(table->shape_names[type->shape_id]));
        } else {
            snprintf(buf, size, "shape#%" PRIu32, type->shape_id);
        }
    } else if (type->kind == TYPE_KIND_LIST) {
        size_t pos = 0;
        type_id_t cur = id;
        while (pos + 1 < size) {
            const type_t *ct = type_get(table, cur);
            if (ct == nullptr || ct->kind != TYPE_KIND_LIST) {
                break;
            }
            buf[pos++] = '[';
            cur = ct->elem_type;
        }
        size_t depth = pos;
        char inner[32];
        type_name(table, cur, inner, sizeof inner);
        size_t ilen = strlen(inner);
        if (pos + ilen >= size) {
            ilen = size - 1 - pos;
        }
        memcpy(buf + pos, inner, ilen);
        pos += ilen;
        for (size_t d = 0; d < depth && pos + 1 < size; d++) {
            buf[pos++] = ']';
        }
        buf[pos] = '\0';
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
 * Validates and parses decimal float (or decimal integer) `text`, allowing
 * `_` separators, into a binary64 double using a fixed stack buffer (zero
 * heap allocation). Keeps at most 768 significant digits plus a sticky '1'
 * for any non-zero tail so strtod() rounds bit-exactly for IEEE-754 binary64
 * regardless of input length. Returns LITERAL_OK, LITERAL_BAD_DIGIT, or
 * LITERAL_OUT_OF_RANGE.
 */
static literal_status_t parse_double(str_t text, bool negative, type_id_t target, double *out) {
    enum { MAX_SIG = 768 };
    char buf[MAX_SIG + 32];
    size_t n = 0;
    if (negative) {
        buf[n++] = '-';
    }
    bool saw_digit = false;
    bool saw_dot = false;
    bool saw_nonzero = false;
    bool sticky = false;
    size_t sig = 0;
    int64_t exp_adj = 0;
    size_t i = 0;

    for (; i < text.len; i++) {
        char c = text.ptr[i];
        if (c == '_') {
            continue;
        }
        if (c == '.') {
            if (saw_dot) {
                return LITERAL_BAD_DIGIT;
            }
            saw_dot = true;
            continue;
        }
        if (c == 'e' || c == 'E') {
            i++;
            break;
        }
        if (c < '0' || c > '9') {
            return LITERAL_BAD_DIGIT;
        }
        saw_digit = true;
        if (!saw_nonzero && c == '0') {
            if (saw_dot) {
                exp_adj--;
            }
            continue;
        }
        saw_nonzero = true;
        if (sig < MAX_SIG) {
            buf[n++] = c;
            sig++;
            if (saw_dot) {
                exp_adj--;
            }
        } else {
            if (c != '0') {
                sticky = true;
            }
            if (!saw_dot) {
                exp_adj++;
            }
        }
    }
    if (!saw_digit) {
        return LITERAL_NO_DIGITS;
    }

    int64_t exp = 0;
    if (i > 0 && i <= text.len && (text.ptr[i - 1] == 'e' || text.ptr[i - 1] == 'E')) {
        bool exp_neg = false;
        if (i < text.len && (text.ptr[i] == '+' || text.ptr[i] == '-')) {
            exp_neg = text.ptr[i] == '-';
            i++;
        }
        bool exp_digits = false;
        for (; i < text.len; i++) {
            char c = text.ptr[i];
            if (c == '_') {
                continue;
            }
            if (c < '0' || c > '9') {
                return LITERAL_BAD_DIGIT;
            }
            exp_digits = true;
            if (exp < 1000000) {
                exp = exp * 10 + (c - '0');
            }
        }
        if (!exp_digits) {
            return LITERAL_BAD_DIGIT;
        }
        if (exp_neg) {
            exp = -exp;
        }
    }
    if (!saw_nonzero) {
        *out = negative ? -0.0 : 0.0;
        return LITERAL_OK;
    }
    if (sticky) {
        buf[n++] = '1';
        exp_adj--;
    }
    int64_t total_exp = exp + exp_adj;
    /* Clamp outside binary64 range so strtod cleanly yields 0 or inf. */
    if (total_exp > 10000) {
        total_exp = 10000;
    } else if (total_exp < -10000) {
        total_exp = -10000;
    }
    int wrote = snprintf(buf + n, sizeof buf - n, "e%" PRId64, total_exp);
    if (wrote <= 0 || (size_t)wrote >= sizeof buf - n) {
        return LITERAL_OUT_OF_RANGE;
    }
    char *end = nullptr;
    double value = strtod(buf, &end);
    if (end == nullptr || *end != '\0' || isnan(value)) {
        return LITERAL_BAD_DIGIT;
    }
    if (isinf(value) || (target == TYPE_F32 && fabs(value) > (double)FLT_MAX)) {
        return LITERAL_OUT_OF_RANGE;
    }
    *out = value;
    return LITERAL_OK;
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
 * of the i64 default of an untagged integer literal. When `val` is non-NULL
 * and the result is LITERAL_OK, writes the decoded value to `*val`.
 */
static literal_status_t check_literal(const ast_t *ast, node_id_t id, bool negated, type_id_t as,
                                      type_id_t *type, literal_val_t *val) {
    if (type != nullptr) {
        *type = TYPE_ERROR;
    }
    const ast_node_t *node = ast_get(ast, id);
    if (node == nullptr || (node->kind != AST_NUMBER && node->kind != AST_TAGGED)) {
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
    const token_t *num_tok = ast_token(ast, token);
    if (num_tok == nullptr || num_tok->kind != TOK_NUMBER) {
        return LITERAL_NOT_NUMBER;
    }
    str_t text = token_text(ast->src, num_tok);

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
        literal_status_t status = parse_double(text, negative, target, &value);
        if (status != LITERAL_OK) {
            return status;
        }
        if (val != nullptr) {
            val->f = value;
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
        if (too_big) {
            return LITERAL_OUT_OF_RANGE;
        }
        if (val != nullptr) {
            val->f = negative ? -real : real;
        }
        return LITERAL_OK;
    }
    if (overflow) {
        return LITERAL_OUT_OF_RANGE;
    }
    if (type_is_int(target) && !int_fits(target, magnitude, negative)) {
        return LITERAL_OUT_OF_RANGE;
    }
    if (val != nullptr) {
        val->u = negative ? (uint64_t)0 - magnitude : magnitude;
    }
    return LITERAL_OK;
}

bool type_is_int_literal(const ast_t *ast, node_id_t id) {
    const ast_node_t *node = ast_get(ast, id);
    if (node == nullptr || node->kind != AST_NUMBER) {
        return false;
    }
    const token_t *tok = ast_token(ast, node->first_token);
    if (tok == nullptr || tok->kind != TOK_NUMBER) {
        return false;
    }
    str_t text = token_text(ast->src, tok);
    if (text.len >= 2 && text.ptr[0] == '0' &&
        (text.ptr[1] == 'x' || text.ptr[1] == 'X' || text.ptr[1] == 'b' || text.ptr[1] == 'B')) {
        return true;
    }
    for (size_t i = 0; i < text.len; i++) {
        char c = text.ptr[i];
        if (c == '.' || c == 'e' || c == 'E') {
            return false;
        }
    }
    return true;
}

literal_status_t type_check_literal(const ast_t *ast, node_id_t id, bool negated,
                                    type_id_t *type) {
    return check_literal(ast, id, negated, TYPE_NONE, type, nullptr);
}

literal_status_t type_check_literal_as(const ast_t *ast, node_id_t id, bool negated,
                                       type_id_t as) {
    return check_literal(ast, id, negated, type_is_int(as) ? as : TYPE_NONE, nullptr, nullptr);
}

literal_status_t type_eval_literal(const ast_t *ast, node_id_t id, bool negated, type_id_t as,
                                   literal_val_t *out) {
    return check_literal(ast, id, negated, type_is_int(as) ? as : TYPE_NONE, nullptr, out);
}

bool type_literal_range_deferred(const ast_t *ast, node_id_t id, bool negated) {
    type_id_t type = TYPE_ERROR;
    const ast_node_t *node = ast_get(ast, id);
    return !negated && node != nullptr && node->kind == AST_NUMBER &&
           check_literal(ast, id, false, TYPE_NONE, &type, nullptr) == LITERAL_OUT_OF_RANGE &&
           type == TYPE_I64 &&
           check_literal(ast, id, false, TYPE_UI64, nullptr, nullptr) == LITERAL_OK;
}

string_status_t type_decode_string(arena_t *arena, const ast_t *ast, node_id_t id, str_t *out) {
    const ast_node_t *node = ast_get(ast, id);
    if (node == nullptr || node->kind != AST_STRING) {
        return STRING_NOT_STRING;
    }
    str_t text = ast_token_text(ast, node->first_token);
    if (text.len < 2) {
        return STRING_NOT_STRING;
    }
    char quote = text.ptr[0];
    if (quote == '\'') {
        if (text.ptr[text.len - 1] != '\'') {
            return STRING_NOT_STRING;
        }
        if (out != nullptr) {
            size_t len = text.len - 2;
            *out = (str_t){.ptr = len == 0 ? "" : text.ptr + 1, .len = len};
        }
        return STRING_OK;
    }
    if (quote != '"' || text.ptr[text.len - 1] != '"') {
        return STRING_NOT_STRING;
    }

    size_t body_len = text.len - 2;
    const char *body = text.ptr + 1;
    char *buf = nullptr;
    if (out != nullptr && body_len > 0) {
        if (arena == nullptr) {
            return STRING_OOM;
        }
        buf = arena_alloc(arena, body_len);
        if (buf == nullptr) {
            return STRING_OOM;
        }
    }

    size_t n = 0;
    for (size_t i = 0; i < body_len; i++) {
        char c = body[i];
        if (c == '{') {
            return STRING_INTERPOLATION;
        }
        if (c == '\\' && i + 1 < body_len) {
            char next = body[++i];
            char decoded = next;
            switch (next) {
            case 'n':
                decoded = '\n';
                break;
            case 't':
                decoded = '\t';
                break;
            case 'r':
                decoded = '\r';
                break;
            case '\\':
            case '"':
            case '{':
            case '}':
                decoded = next;
                break;
            case 'x':
            case 'X':
                if (i + 2 < body_len) {
                    int hi = digit_value(body[i + 1]);
                    int lo = digit_value(body[i + 2]);
                    if (hi >= 0 && lo >= 0) {
                        decoded = (char)((hi << 4) | lo);
                        i += 2;
                    }
                }
                break;
            default:
                break;
            }
            if (buf != nullptr) {
                buf[n] = decoded;
            }
            n++;
        } else {
            if (buf != nullptr) {
                buf[n] = c;
            }
            n++;
        }
    }

    if (out != nullptr) {
        *out = n == 0 ? (str_t){.ptr = "", .len = 0} : (str_t){.ptr = buf, .len = n};
    }
    return STRING_OK;
}

interp_status_t type_scan_interp(arena_t *arena, const ast_t *ast, node_id_t id,
                                 str_interp_piece_array_t *out,
                                 size_t *err_offset, uint32_t *err_line, uint32_t *err_col) {
    const ast_node_t *node = ast_get(ast, id);
    if (node == nullptr || node->kind != AST_STRING) {
        return INTERP_NOT_STRING;
    }
    const token_t *tok = ast_token(ast, node->first_token);
    if (tok == nullptr || tok->kind != TOK_STRING) {
        return INTERP_NOT_STRING;
    }
    str_t text = token_text(ast->src, tok);
    if (text.len < 2 || text.ptr[0] != '"' || text.ptr[text.len - 1] != '"') {
        return INTERP_NOT_STRING;
    }

    size_t body_len = text.len - 2;
    const char *body = text.ptr + 1;
    char *lit_buf = body_len > 0 ? arena_alloc(arena, body_len) : nullptr;
    if (body_len > 0 && lit_buf == nullptr) {
        return INTERP_OOM;
    }
    size_t lit_start = 0;
    size_t lit_len = 0;

    for (size_t i = 0; i < body_len; i++) {
        char c = body[i];
        if (c == '{') {
            if (lit_len > 0) {
                str_interp_piece_t p = {
                    .text = {.ptr = lit_buf + lit_start, .len = lit_len},
                    .is_hole = false,
                };
                if (!array_push(arena, out, p)) {
                    return INTERP_OOM;
                }
                lit_start += lit_len;
                lit_len = 0;
            }
            size_t hole_open = i;
            size_t hole_start = i + 1;
            int depth = 1;
            bool in_pure = false;
            size_t j = hole_start;
            for (; j < body_len; j++) {
                char hc = body[j];
                if (in_pure) {
                    if (hc == '\'') {
                        in_pure = false;
                    }
                    continue;
                }
                if (hc == '\'') {
                    in_pure = true;
                } else if (hc == '"') {
                    if (err_offset != nullptr) *err_offset = tok->offset + 1 + j;
                    if (err_line != nullptr) *err_line = tok->line;
                    if (err_col != nullptr) *err_col = tok->col + (uint32_t)(1 + j);
                    return INTERP_DOUBLE_QUOTE;
                } else if (hc == '{') {
                    depth++;
                } else if (hc == '}') {
                    depth--;
                    if (depth == 0) {
                        break;
                    }
                }
            }
            if (depth != 0) {
                if (err_offset != nullptr) *err_offset = tok->offset + 1 + hole_open;
                if (err_line != nullptr) *err_line = tok->line;
                if (err_col != nullptr) *err_col = tok->col + (uint32_t)(1 + hole_open);
                return INTERP_UNTERMINATED;
            }
            size_t raw_len = j - hole_start;
            size_t trim_l = 0;
            while (trim_l < raw_len &&
                   (body[hole_start + trim_l] == ' ' || body[hole_start + trim_l] == '\t')) {
                trim_l++;
            }
            size_t trim_r = raw_len;
            while (trim_r > trim_l &&
                   (body[hole_start + trim_r - 1] == ' ' || body[hole_start + trim_r - 1] == '\t')) {
                trim_r--;
            }
            if (trim_r == trim_l) {
                if (err_offset != nullptr) *err_offset = tok->offset + 1 + hole_open;
                if (err_line != nullptr) *err_line = tok->line;
                if (err_col != nullptr) *err_col = tok->col + (uint32_t)(1 + hole_open);
                return INTERP_EMPTY;
            }
            str_interp_piece_t h = {
                .text = {.ptr = body + hole_start + trim_l, .len = trim_r - trim_l},
                .offset = tok->offset + 1 + hole_start + trim_l,
                .line = tok->line,
                .col = tok->col + (uint32_t)(1 + hole_start + trim_l),
                .is_hole = true,
            };
            if (!array_push(arena, out, h)) {
                return INTERP_OOM;
            }
            i = j;
            continue;
        }
        if (c == '\\' && i + 1 < body_len) {
            char next = body[++i];
            char decoded = next;
            switch (next) {
            case 'n': decoded = '\n'; break;
            case 't': decoded = '\t'; break;
            case 'r': decoded = '\r'; break;
            case '\\':
            case '"':
            case '{':
            case '}':
                decoded = next;
                break;
            case 'x':
            case 'X':
                if (i + 2 < body_len) {
                    int hi = digit_value(body[i + 1]);
                    int lo = digit_value(body[i + 2]);
                    if (hi >= 0 && lo >= 0) {
                        decoded = (char)((hi << 4) | lo);
                        i += 2;
                    }
                }
                break;
            default:
                break;
            }
            lit_buf[lit_start + lit_len++] = decoded;
        } else {
            lit_buf[lit_start + lit_len++] = c;
        }
    }

    if (lit_len > 0) {
        str_interp_piece_t p = {
            .text = {.ptr = lit_buf + lit_start, .len = lit_len},
            .is_hole = false,
        };
        if (!array_push(arena, out, p)) {
            return INTERP_OOM;
        }
    }
    return INTERP_OK;
}

bool types_report(arena_t *arena, diag_array_t *diags, const ast_t *ast, node_id_t id,
                  const char *fmt, ...) {
    if (diags == nullptr) {
        return true;
    }
    const ast_node_t *node = ast_get(ast, id);
    diag_t diag = {.line = 1, .col = 1};
    const token_t *tok = node != nullptr ? ast_token(ast, node->first_token) : nullptr;
    if (tok != nullptr) {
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
