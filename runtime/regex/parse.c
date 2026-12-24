/*
 * runtime/regex/parse.c - Reads a pattern in Perl's syntax into a syntax tree.
 *
 * What a function reads is past `p->at` when it returns. One that gives a node
 * gives null after an error.
 */

#include "regex.h"

#include <string.h>

static constexpr uint32_t MAX_DEPTH = 250;
static constexpr uint32_t MAX_COUNT = 65535;
static constexpr uint32_t UNLIMITED = UINT32_MAX;

typedef struct parser_t {
    xo_region_t *mem;
    const char *src;
    uint32_t len;
    uint32_t at;
    uint32_t flags;
    uint32_t depth;
    uint32_t names_cap;
    uint32_t last_ref; /* the largest number of a group referred to */
    bool quoted;       /* between \Q and \E */
    rx_ast_t *ast;
    rx_error_t *err;
} parser_t;

typedef struct nodes_t {
    rx_node_t **items;
    uint32_t len;
    uint32_t cap;
} nodes_t;

static rx_node_t *alternation(parser_t *p);

static rx_node_t *fail(parser_t *p, const char *msg) {
    if (p->err->msg == nullptr) {
        *p->err = (rx_error_t){.msg = msg, .at = p->at};
    }
    return nullptr;
}

static bool is_on(const parser_t *p, uint32_t flag) {
    return (p->flags & flag) != 0;
}

/* The byte `ahead` of the current one, or -1 past the end. */
static int peek(const parser_t *p, uint32_t ahead) {
    return ahead < p->len - p->at ? (unsigned char)p->src[p->at + ahead] : -1;
}

static bool eat(parser_t *p, const char *text) {
    size_t n = strlen(text);
    if (n > p->len - p->at || memcmp(p->src + p->at, text, n) != 0) {
        return false;
    }
    p->at += (uint32_t)n;
    return true;
}

/* Moves past the next `end`, or to the end of the pattern. */
static bool skip_past(parser_t *p, char end) {
    const char *at = memchr(p->src + p->at, end, p->len - p->at);
    p->at = at != nullptr ? (uint32_t)(at - p->src) + 1 : p->len;
    return at != nullptr;
}

/* Skips what stands for nothing: comments, blanks with (?x), \Q, and \E. */
static void skip_blanks(parser_t *p) {
    for (;;) {
        int c = peek(p, 0);
        if (eat(p, "\\E")) {
            p->quoted = false;
        } else if (p->quoted) {
            return;
        } else if (eat(p, "\\Q")) {
            p->quoted = true;
        } else if (eat(p, "(?#")) {
            if (!skip_past(p, ')')) {
                fail(p, "missing closing parenthesis");
            }
        } else if (is_on(p, RX_VERBOSE) && c == '#') {
            (void)skip_past(p, '\n');
        } else if (is_on(p, RX_VERBOSE) && (c == ' ' || (c >= '\t' && c <= '\r'))) {
            p->at++;
        } else {
            return;
        }
    }
}

static bool is_digit(int c) {
    return c >= '0' && c <= '9';
}

static bool is_letter(int c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static int hex_value(int c) {
    return is_digit(c) ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10
                               : c >= 'A' && c <= 'F'   ? c - 'A' + 10
                                                        : -1;
}

/* Reads one code point, or without RX_UNICODE a byte. A stray byte stands for
 * itself. */
static uint32_t next_char(parser_t *p) {
    uint32_t c = (uint32_t)peek(p, 0);
    uint32_t n = c < 0xC0 || !is_on(p, RX_UNICODE) ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
    uint32_t cp = n == 1 ? c : c & (0x7Fu >> n);
    for (uint32_t i = 1; i < n; i++) {
        int b = peek(p, i);
        if ((b & 0xC0) != 0x80) {
            n = 1;
            cp = c;
            break;
        }
        cp = cp << 6 | (uint32_t)(b & 0x3F);
    }
    p->at += n;
    return cp;
}

/* Reads a decimal number; false when there is none. */
static bool number(parser_t *p, uint32_t *out) {
    uint32_t start = p->at;
    *out = 0;
    for (; is_digit(peek(p, 0)); p->at++) {
        *out = *out <= MAX_COUNT ? *out * 10 + (uint32_t)(p->src[p->at] - '0') : *out;
    }
    return p->at > start;
}

/* ---- Nodes ---- */

static rx_node_t *node(parser_t *p, rx_kind_t kind, rx_node_t *kid) {
    rx_node_t *n = RX_NEW(p->mem, rx_node_t, 1);
    *n = (rx_node_t){.kind = kind, .bytes = !is_on(p, RX_UNICODE), .fold = is_on(p, RX_FOLD)};
    if (kid != nullptr) {
        n->kids = RX_NEW(p->mem, rx_node_t *, 1);
        n->kids[0] = kid;
        n->nkids = 1;
    }
    p->ast->backtracks |= kind >= RX_AROUND;
    return n;
}

static void push(parser_t *p, nodes_t *list, rx_node_t *n) {
    if (list->len == list->cap) {
        list->cap = list->cap == 0 ? 4 : list->cap * 2;
        rx_node_t **items = RX_NEW(p->mem, rx_node_t *, list->cap);
        if (list->len > 0) {
            memcpy(items, list->items, list->len * sizeof *items);
        }
        list->items = items;
    }
    list->items[list->len++] = n;
}

/* One node for a list: `kind` unless there is just one. */
static rx_node_t *join(parser_t *p, rx_kind_t kind, const nodes_t *list) {
    if (list->len == 1) {
        return list->items[0];
    }
    rx_node_t *n = node(p, list->len == 0 ? RX_EMPTY : kind, nullptr);
    n->kids = list->items;
    n->nkids = list->len;
    return n;
}

static rx_node_t *look_node(parser_t *p, rx_look_t look) {
    if (is_on(p, RX_LINES)) {
        /* A line is all there is. */
        look = look == RX_TEXT_START                          ? RX_LINE_START
               : look == RX_TEXT_END || look == RX_FINAL_END ? RX_LINE_END
                                                              : look;
    }
    rx_node_t *n = node(p, RX_LOOK, nullptr);
    n->look = look;
    return n;
}

/* The largest member a set may have under the current flags. */
static uint32_t top(const parser_t *p) {
    return is_on(p, RX_UNICODE) ? RX_MAX_CODE_POINT : 0xFF;
}

static void remove_char(parser_t *p, rx_set_t *set, uint32_t c) {
    if (rx_set_has(set, c)) {
        rx_set_negate(p->mem, set, top(p));
        rx_set_add(p->mem, set, c, c);
        rx_set_negate(p->mem, set, top(p));
    }
}

static void fold(parser_t *p, rx_set_t *set) {
    if (is_on(p, RX_FOLD)) {
        rx_set_fold(p->mem, set, is_on(p, RX_UNICODE));
    }
}

/* A node for one character of a set. With RX_LINES none ends a line. */
static rx_node_t *set_node(parser_t *p, rx_set_t set) {
    rx_set_normalize(&set);
    while (set.len > 0 && set.items[set.len - 1].hi > top(p)) {
        rx_range_t *last = &set.items[set.len - 1];
        last->hi = top(p);
        set.len -= last->lo > last->hi;
    }
    if (is_on(p, RX_LINES)) {
        remove_char(p, &set, is_on(p, RX_NUL) ? '\0' : '\n');
        if (is_on(p, RX_CRLF)) {
            remove_char(p, &set, '\r');
        }
    }
    rx_node_t *n = node(p, RX_SET, nullptr);
    n->set = set;
    return n;
}

static rx_node_t *char_node(parser_t *p, uint32_t cp) {
    rx_set_t set = {0};
    rx_set_add(p->mem, &set, cp, cp);
    fold(p, &set);
    return set_node(p, set);
}

/* ---- Escapes ---- */

/* What a \-escape stands for. */
typedef enum : uint8_t { ESC_ERROR, ESC_CHAR, ESC_SET, ESC_OTHER } escape_t;

static escape_t escape_error(parser_t *p, const char *msg) {
    fail(p, msg);
    return ESC_ERROR;
}

static escape_t hex_escape(parser_t *p, uint32_t *cp) {
    bool braced = eat(p, "{");
    uint32_t start = p->at;
    *cp = 0;
    for (; hex_value(peek(p, 0)) >= 0 && (braced || p->at - start < 2); p->at++) {
        *cp = *cp << 4 | (uint32_t)hex_value(peek(p, 0));
        if (*cp > top(p)) {
            return escape_error(p, "character code point value in \\x{} is too large");
        }
    }
    if (p->at == start) {
        return escape_error(p, "digits missing after \\x or in \\x{}");
    }
    if (*cp >> 11 == 0x1B) {
        return escape_error(p, "disallowed Unicode code point (>= 0xd800 && <= 0xdfff)");
    }
    if (braced && !eat(p, "}")) {
        return escape_error(p, "non-hex character in \\x{} (closing brace missing?)");
    }
    return ESC_CHAR;
}

/* Adds what a POSIX class of that name holds; false when there is none. */
static bool add_class(parser_t *p, rx_set_t *set, const char *name, size_t len) {
    return rx_set_class(p->mem, set, name, len, is_on(p, RX_UNICODE));
}

/* Reads the name after \p or \P. */
static escape_t property_escape(parser_t *p, bool negated, rx_set_t *set) {
    bool braced = eat(p, "{");
    negated ^= braced && eat(p, "^");
    const char *name = p->src + p->at;
    p->at += !braced && p->at < p->len;
    if (braced && !skip_past(p, '}')) {
        return escape_error(p, "malformed \\P or \\p sequence");
    }
    if (!rx_set_property(p->mem, set, name, (size_t)(p->src + p->at - name) - braced)) {
        return escape_error(p, "unknown property after \\P or \\p");
    }
    if (negated) {
        fold(p, set); /* so that (?i)\P{Lu} leaves out both cases */
        rx_set_negate(p->mem, set, top(p));
    }
    return ESC_SET;
}

/* Whether the digit just read starts an octal number: it does unless it can be
 * the number of a group. */
static bool is_octal(const parser_t *p, int c, bool in_class) {
    if (c < '1' || c > '7' || in_class) {
        return c >= '0' && c <= '7';
    }
    uint32_t n = (uint32_t)c - '0';
    for (uint32_t i = 0; is_digit(peek(p, i)) && n < MAX_COUNT; i++) {
        n = n * 10 + (uint32_t)peek(p, i) - '0';
    }
    return n >= 10 && n >= p->ast->ngroups;
}

/* Reads an escape after its backslash, up to its letter if it is another than
 * for a character or a set. */
static escape_t escape(parser_t *p, bool in_class, uint32_t *cp, rx_set_t *set) {
    static const char letters[] = "aefnrt";
    static const char meanings[] = "\a\x1B\f\n\r\t";
    int c = peek(p, 0);
    if (c < 0) {
        return escape_error(p, "\\ at end of pattern");
    }
    *cp = next_char(p);
    if (is_octal(p, c, in_class)) {
        *cp -= '0';
        for (int i = 0; i < 2 && peek(p, 0) >= '0' && peek(p, 0) <= '7'; i++) {
            *cp = *cp * 8 + (uint32_t)(p->src[p->at++] - '0');
        }
        return ESC_CHAR;
    }
    if (!is_letter(c) && !is_digit(c)) {
        return ESC_CHAR;
    }
    const char *letter = strchr(letters, c);
    if (letter != nullptr || (c == 'b' && in_class)) {
        *cp = letter != nullptr ? (uint32_t)meanings[letter - letters] : '\b';
        return ESC_CHAR;
    }
    switch (c | 0x20) {
    case 'd': (void)add_class(p, set, "digit", 5); break;
    case 's': (void)add_class(p, set, "space", 5); break;
    case 'w': (void)add_class(p, set, "word", 4); break;
    case 'h': (void)add_class(p, set, "blank", 5); break;
    case 'v': (void)add_class(p, set, "vertspace", 9); break;
    case 'n': rx_set_add(p->mem, set, '\n', '\n'); break;
    case 'p': return property_escape(p, c == 'P', set);
    case 'x':
        if (c == 'x') {
            return hex_escape(p, cp);
        }
        [[fallthrough]];
    default: return ESC_OTHER;
    }
    if (c < 'a') {
        rx_set_negate(p->mem, set, top(p));
    }
    return ESC_SET;
}

/* ---- Classes ---- */

/* Reads [:name:] or [:^name:] into `set`; false when there is none here. */
static bool posix_class(parser_t *p, rx_set_t *set) {
    uint32_t start = p->at;
    if (eat(p, "[:")) {
        bool negated = eat(p, "^");
        const char *name = p->src + p->at;
        while (is_letter(peek(p, 0))) {
            p->at++;
        }
        size_t len = (size_t)(p->src + p->at - name);
        if (eat(p, ":]")) {
            rx_set_t found = {0};
            if (!add_class(p, &found, name, len)) {
                fail(p, "unknown POSIX class name");
            }
            if (negated) {
                rx_set_negate(p->mem, &found, top(p));
            }
            rx_set_join(p->mem, set, &found);
            return true;
        }
    }
    p->at = start;
    return false;
}

/* Reads one end of a range. What stands for several characters goes to `set`
 * instead, and is no end of one. */
static escape_t class_item(parser_t *p, rx_set_t *set, uint32_t *cp) {
    if (posix_class(p, set)) {
        return p->err->msg == nullptr ? ESC_SET : ESC_ERROR;
    }
    if (!eat(p, "\\")) {
        *cp = next_char(p);
        return ESC_CHAR;
    }
    rx_set_t found = {0};
    escape_t e = escape(p, true, cp, &found);
    rx_set_join(p->mem, set, &found);
    return e != ESC_OTHER ? e : escape_error(p, "escape sequence is invalid in character class");
}

/* Reads a class after its '['. */
static rx_node_t *class_node(parser_t *p) {
    rx_set_t set = {0};
    bool negated = eat(p, "^");
    for (bool first = true; first || !eat(p, "]"); first = false) {
        uint32_t lo = 0;
        uint32_t hi = 0;
        if (peek(p, 0) < 0) {
            return fail(p, "missing terminating ] for character class");
        }
        escape_t from = class_item(p, &set, &lo);
        if (from == ESC_ERROR) {
            return nullptr;
        }
        if (peek(p, 0) != '-' || peek(p, 1) == ']' || peek(p, 1) < 0) {
            if (from == ESC_CHAR) {
                rx_set_add(p->mem, &set, lo, lo);
            }
            continue;
        }
        p->at++;
        escape_t to = class_item(p, &set, &hi);
        if (to == ESC_ERROR) {
            return nullptr;
        }
        if (from != ESC_CHAR || to != ESC_CHAR) {
            return fail(p, "invalid range in character class");
        }
        if (hi < lo) {
            return fail(p, "range out of order in character class");
        }
        rx_set_add(p->mem, &set, lo, hi);
    }
    fold(p, &set);
    if (negated) {
        rx_set_negate(p->mem, &set, top(p));
    }
    return set_node(p, set);
}

/* ---- Groups ---- */

static uint32_t find_group(const parser_t *p, rx_name_t name) {
    for (uint32_t i = 1; i < p->ast->ngroups; i++) {
        const rx_name_t *n = &p->ast->names[i];
        if (n->ptr != nullptr && n->len == name.len && memcmp(n->ptr, name.ptr, name.len) == 0) {
            return i;
        }
    }
    return 0;
}

static uint32_t add_group(parser_t *p, rx_name_t name) {
    if (p->ast->ngroups == p->names_cap) {
        p->names_cap = p->names_cap == 0 ? 8 : p->names_cap * 2;
        rx_name_t *names = RX_NEW(p->mem, rx_name_t, p->names_cap);
        if (p->ast->ngroups > 0) {
            memcpy(names, p->ast->names, p->ast->ngroups * sizeof *names);
        }
        p->ast->names = names;
    }
    p->ast->names[p->ast->ngroups] = name;
    return p->ast->ngroups++;
}

/* Reads a group's name up to `close`; its length is 0 after an error. */
static rx_name_t group_name(parser_t *p, char close) {
    uint32_t start = p->at;
    while (is_letter(peek(p, 0)) || is_digit(peek(p, 0)) || peek(p, 0) == '_' ||
           peek(p, 0) >= 0x80) {
        p->at++;
    }
    rx_name_t name = {.ptr = p->src + start, .len = p->at - start};
    if (name.len == 0) {
        fail(p, "subpattern name expected");
    } else if (is_digit(*name.ptr)) {
        fail(p, "subpattern name must start with a non-digit");
    } else if (peek(p, 0) != close) {
        fail(p, "syntax error in subpattern name (missing terminator?)");
    }
    p->at++;
    return p->err->msg == nullptr ? name : (rx_name_t){0};
}

static rx_node_t *backref(parser_t *p, uint32_t index) {
    if (index == 0) {
        return fail(p, "reference to non-existent subpattern");
    }
    p->last_ref = index > p->last_ref ? index : p->last_ref;
    rx_node_t *n = node(p, RX_BACKREF, nullptr);
    n->index = index;
    return n;
}

static rx_node_t *named_backref(parser_t *p, char close) {
    rx_name_t name = group_name(p, close);
    return name.len > 0 ? backref(p, find_group(p, name)) : nullptr;
}

/* Reads flags up to the ':' or ')' that ends them, which it returns, or -1. */
static int read_flags(parser_t *p) {
    static const char letters[] = "imsUx";
    bool on = true;
    if (eat(p, "^")) {
        p->flags &= ~(uint32_t)(RX_FOLD | RX_MULTILINE | RX_DOTALL | RX_VERBOSE);
    }
    for (;;) {
        int c = peek(p, 0);
        p->at += c >= 0;
        if (c == ':' || c == ')') {
            return c;
        }
        const char *letter = c > 0 ? strchr(letters, c) : nullptr;
        if (letter != nullptr) {
            uint32_t flag = 1u << (letter - letters);
            p->flags = on ? p->flags | flag : p->flags & ~flag;
        } else if (c == '-' && on) {
            on = false;
        } else {
            fail(p, c < 0 ? "missing closing parenthesis"
                          : "unrecognized character after (? or (?-");
            return -1;
        }
    }
}

/* Reads a group after its '('. */
static rx_node_t *group(parser_t *p) {
    static const struct {
        const char *open;
        rx_kind_t kind;
        rx_look_t look;
        bool behind;
        bool negated;
    } kinds[] = {
        /* These two are as easy to tell as \b is. */
        {"?<!\\w)", RX_LOOK, .look = RX_WORD_START_HALF},
        {"?!\\w)", RX_LOOK, .look = RX_WORD_END_HALF},
        {"?=", RX_AROUND, .behind = false},
        {"?!", RX_AROUND, .negated = true},
        {"?<=", RX_AROUND, .behind = true},
        {"?<!", RX_AROUND, .behind = true, .negated = true},
        {"?>", RX_ATOMIC, .behind = false},
    };
    static constexpr size_t NKINDS = sizeof kinds / sizeof *kinds;
    uint32_t saved = p->flags;
    uint32_t index = 0;
    size_t k = 0;
    while (k < NKINDS && !eat(p, kinds[k].open)) {
        k++;
    }
    rx_kind_t kind = k < NKINDS ? kinds[k].kind : RX_CAT;
    if (kind == RX_LOOK) {
        return node(p, RX_CAT, look_node(p, kinds[k].look));
    }
    if (kind == RX_CAT) {
        char close = eat(p, "?P<") || eat(p, "?<") ? '>' : eat(p, "?'") ? '\'' : '\0';
        if (close != '\0') {
            rx_name_t name = group_name(p, close);
            if (name.len > 0 && find_group(p, name) != 0) {
                fail(p, "two named subpatterns have the same name");
            }
            index = add_group(p, name);
        } else if (eat(p, "?P=")) {
            return named_backref(p, ')');
        } else if (!eat(p, "?")) {
            index = add_group(p, (rx_name_t){0});
        } else if (read_flags(p) == ')') {
            return node(p, RX_EMPTY, nullptr); /* they hold until the group around ends */
        }
        kind = index > 0 ? RX_GROUP : RX_CAT;
    }
    rx_node_t *body = p->err->msg == nullptr ? alternation(p) : nullptr;
    if (body == nullptr) {
        return nullptr;
    }
    if (!eat(p, ")")) {
        return fail(p, "missing closing parenthesis");
    }
    p->flags = saved;
    rx_node_t *n = node(p, kind, body);
    n->index = index;
    n->behind = k < NKINDS && kinds[k].behind;
    n->negated = k < NKINDS && kinds[k].negated;
    return n;
}

/* Reads \g or \k after the letter: a number, one counted back from here, or a
 * name. */
static rx_node_t *any_backref(parser_t *p) {
    char close = eat(p, "{") ? '}' : eat(p, "<") ? '>' : eat(p, "'") ? '\'' : '\0';
    bool back = eat(p, "-");
    uint32_t index = 0;
    if (!number(p, &index)) {
        return named_backref(p, close);
    }
    if (close != '\0' && (peek(p, 0) != close || p->at++ == p->len)) {
        return fail(p, "syntax error in subpattern number (missing terminator?)");
    }
    uint32_t n = p->ast->ngroups;
    return backref(p, !back ? index : index < n ? n - index : 0);
}

/* \R is (?>\r\n|\v). */
static rx_node_t *line_break(parser_t *p) {
    rx_set_t set = {0};
    (void)add_class(p, &set, "vertspace", 9);
    rx_node_t *one = set_node(p, set);
    if (is_on(p, RX_LINES)) {
        return one;
    }
    nodes_t pair = {0};
    push(p, &pair, char_node(p, '\r'));
    push(p, &pair, char_node(p, '\n'));
    nodes_t either = {0};
    push(p, &either, join(p, RX_CAT, &pair));
    push(p, &either, one);
    return node(p, RX_ATOMIC, join(p, RX_ALT, &either));
}

/* ---- Expressions ---- */

static rx_node_t *escape_node(parser_t *p) {
    uint32_t cp = 0;
    rx_set_t set = {0};
    switch (escape(p, false, &cp, &set)) {
    case ESC_ERROR: return nullptr;
    case ESC_CHAR: return char_node(p, cp);
    case ESC_SET: fold(p, &set); return set_node(p, set);
    case ESC_OTHER: break;
    }
    switch (cp) {
    case 'A': return look_node(p, RX_TEXT_START);
    case 'z': return look_node(p, RX_TEXT_END);
    case 'Z': return look_node(p, RX_FINAL_END);
    case 'b': return look_node(p, RX_WORD);
    case 'B': return look_node(p, RX_NOT_WORD);
    case 'K': return node(p, RX_KEEP, nullptr);
    case 'R': return line_break(p);
    case 'g':
    case 'k': return any_backref(p);
    default: break;
    }
    if (!is_digit((int)cp)) {
        return fail(p, "unrecognized character follows \\");
    }
    p->at--;
    (void)number(p, &cp);
    return backref(p, cp);
}

/* Reads {n}, {n,}, {n,m}, or {,m}; anything else in braces is just text. */
static bool count(parser_t *p, uint32_t *min, uint32_t *max) {
    uint32_t start = p->at;
    if (!eat(p, "{")) {
        return false;
    }
    bool any = number(p, min);
    *max = *min;
    if (eat(p, ",")) {
        bool has_max = number(p, max);
        any |= has_max;
        *max = has_max ? *max : UNLIMITED;
    }
    if (!any || !eat(p, "}")) {
        p->at = start;
        return false;
    }
    if (*min > MAX_COUNT || (*max > MAX_COUNT && *max != UNLIMITED)) {
        fail(p, "number too big in {} quantifier");
    } else if (*max < *min) {
        fail(p, "numbers out of order in {} quantifier");
    }
    return true;
}

/* Reads what repeats an atom, if anything does. */
static bool quantifier(parser_t *p, uint32_t *min, uint32_t *max) {
    *min = peek(p, 0) == '+';
    *max = peek(p, 0) == '?' ? 1 : UNLIMITED;
    return !p->quoted && (eat(p, "*") || eat(p, "+") || eat(p, "?") || count(p, min, max));
}

static rx_node_t *atom(parser_t *p) {
    bool crlf = is_on(p, RX_CRLF);
    uint32_t unused;
    if (p->quoted) {
        return char_node(p, next_char(p));
    }
    if (quantifier(p, &unused, &unused)) {
        return fail(p, "quantifier does not follow a repeatable item");
    }
    uint32_t c = next_char(p);
    switch (c) {
    case '(': return group(p);
    case '[': return class_node(p);
    case '\\': return escape_node(p);
    case '.': {
        rx_set_t set = {0};
        if (!is_on(p, RX_DOTALL)) {
            uint32_t term = is_on(p, RX_NUL) ? '\0' : '\n';
            rx_set_add(p->mem, &set, term, term);
            if (crlf) {
                rx_set_add(p->mem, &set, '\r', '\r');
            }
        }
        rx_set_negate(p->mem, &set, top(p));
        return set_node(p, set);
    }
    case '^':
        return look_node(p, !is_on(p, RX_MULTILINE) ? RX_TEXT_START
                            : crlf                  ? RX_CRLF_START
                                                    : RX_LINE_START);
    case '$':
        return look_node(p, !is_on(p, RX_MULTILINE) ? RX_FINAL_END
                            : crlf                  ? RX_CRLF_END
                                                    : RX_LINE_END);
    default: return char_node(p, c);
    }
}

/* An atom and what repeats it. */
static rx_node_t *piece(parser_t *p) {
    rx_node_t *n = atom(p);
    skip_blanks(p);
    uint32_t min = 0;
    uint32_t max = 0;
    if (n == nullptr || n->kind == RX_EMPTY || n->kind == RX_LOOK || n->kind == RX_KEEP ||
        !quantifier(p, &min, &max)) {
        return n;
    }
    n = node(p, RX_REPEAT, n);
    n->min = min;
    n->max = max;
    bool swapped = eat(p, "?");
    n->greedy = swapped == is_on(p, RX_SWAP_GREED);
    return !swapped && eat(p, "+") ? node(p, RX_ATOMIC, n) : n;
}

static rx_node_t *concatenation(parser_t *p) {
    nodes_t list = {0};
    for (;;) {
        skip_blanks(p);
        int c = peek(p, 0);
        if (c < 0 || (!p->quoted && (c == '|' || c == ')'))) {
            return join(p, RX_CAT, &list);
        }
        rx_node_t *n = piece(p);
        if (n == nullptr) {
            return nullptr;
        }
        push(p, &list, n);
    }
}

static rx_node_t *alternation(parser_t *p) {
    if (++p->depth > MAX_DEPTH) {
        return fail(p, "parentheses are too deeply nested");
    }
    nodes_t list = {0};
    do {
        rx_node_t *n = concatenation(p);
        if (n == nullptr) {
            return nullptr;
        }
        push(p, &list, n);
    } while (eat(p, "|"));
    p->depth--;
    return join(p, RX_ALT, &list);
}

bool rx_parse(xo_region_t *mem, const char *src, uint32_t len, uint32_t flags, rx_ast_t *ast,
              rx_error_t *err) {
    *ast = (rx_ast_t){0};
    *err = (rx_error_t){0};
    parser_t p = {.mem = mem, .src = src, .len = len, .flags = flags, .ast = ast, .err = err};
    (void)add_group(&p, (rx_name_t){0});
    ast->root = alternation(&p);
    if (eat(&p, ")")) {
        fail(&p, "unmatched closing parenthesis");
    } else if (p.last_ref >= ast->ngroups) {
        fail(&p, "reference to non-existent subpattern");
    }
    return err->msg == nullptr;
}
