/*
 * types/types/literal.c - Numeric literal parsing and width/range checking.
 */

#include "types/types.h"

#include <errno.h>
#include <float.h>
#include <inttypes.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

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

bool type_parse_duration(const ast_t *ast, node_id_t id, bool negated, int64_t *out_ns) {
    const ast_node_t *node = ast_get(ast, id);
    if (node == nullptr || node->kind != AST_DURATION) {
        return false;
    }
    str_t text = ast_token_text(ast, node->first_token);
    if (text.len < 2) {
        return false;
    }
    uint64_t scale = 0;
    size_t unit_len = 0;
    if (text.len >= 3 && text.ptr[text.len - 2] == 'u' && text.ptr[text.len - 1] == 's') {
        scale = UINT64_C(1000);
        unit_len = 2;
    } else if (text.len >= 3 && text.ptr[text.len - 2] == 'm' && text.ptr[text.len - 1] == 's') {
        scale = UINT64_C(1000000);
        unit_len = 2;
    } else if (text.ptr[text.len - 1] == 's') {
        scale = UINT64_C(1000000000);
        unit_len = 1;
    } else if (text.ptr[text.len - 1] == 'm') {
        scale = UINT64_C(60000000000);
        unit_len = 1;
    } else if (text.ptr[text.len - 1] == 'h') {
        scale = UINT64_C(3600000000000);
        unit_len = 1;
    } else {
        return false;
    }

    size_t body_len = text.len - unit_len;
    const char *p = text.ptr;
    uint64_t base = 10;
    if (body_len >= 2 && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        base = 16;
        p += 2;
        body_len -= 2;
    } else if (body_len >= 2 && p[0] == '0' && (p[1] == 'b' || p[1] == 'B')) {
        base = 2;
        p += 2;
        body_len -= 2;
    } else if (body_len >= 2 && p[0] == '0' && (p[1] == 'o' || p[1] == 'O')) {
        base = 8;
        p += 2;
        body_len -= 2;
    }

    uint64_t limit = negated ? ((uint64_t)INT64_MAX + 1u) : (uint64_t)INT64_MAX;
    uint64_t max_mag = limit / scale;
    uint64_t val = 0;
    bool saw_digit = false;
    for (size_t i = 0; i < body_len; i++) {
        char c = p[i];
        if (c == '_') {
            continue;
        }
        int d = digit_value(c);
        if (d < 0 || (uint64_t)d >= base) {
            return false;
        }
        saw_digit = true;
        if (val > (max_mag - (uint64_t)d) / base) {
            return false;
        }
        val = val * base + (uint64_t)d;
    }
    if (!saw_digit) {
        return false;
    }
    uint64_t ns = val * scale;
    if (ns > limit) {
        return false;
    }
    if (out_ns != nullptr) {
        if (negated) {
            *out_ns = ns == (uint64_t)INT64_MAX + 1u ? INT64_MIN : -(int64_t)ns;
        } else {
            *out_ns = (int64_t)ns;
        }
    }
    return true;
}

