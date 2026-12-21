/*
 * tests/unit/syntax/lexer/lexer.c - Lexer tests for the lex_file() contract.
 *
 * Golden output lives in tests/golden/lex and is checked by tests/golden/lex.sh.
 * These tests cover what the goldens cannot: the NULL arena, NULL source,
 * and NULL diagnostics cases; appending to a diagnostic list that already
 * holds entries; allocation failure at every point of a scan; and the
 * stream invariants from lexer.h checked over many generated inputs.
 */

#define _DEFAULT_SOURCE /* mmap(), MAP_ANONYMOUS, sysconf() */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "base/arena.h"
#include "base/str.h"
#include "syntax/lexer.h"
#include "test.h"

/* Lexes `len` bytes at `bytes`, which must be followed by a readable NUL. */
static token_array_t lex_bytes(arena_t *arena, const char *bytes, size_t len,
                               diag_array_t *diags) {
    return lex_file(arena, (str_t){.ptr = bytes, .len = len}, diags);
}

static bool same_token(const token_t *a, const token_t *b) {
    return a->kind == b->kind && a->offset == b->offset && a->len == b->len &&
           a->line == b->line && a->col == b->col;
}

static void test_null_arena_yields_no_tokens(void) {
    diag_array_t diags = {};
    token_array_t tokens = lex_bytes(nullptr, "~ x = 1\n", 8, &diags);
    CHECK(tokens.len == 0);
    CHECK(diags.len == 0);
}

static void test_null_source_is_lone_eof(void) {
    arena_t *arena = arena_create(256);
    REQUIRE(arena != nullptr);
    token_array_t tokens = lex_file(arena, (str_t){.ptr = nullptr, .len = 0}, nullptr);
    REQUIRE(tokens.len == 1);
    CHECK(tokens.items[0].kind == TOK_EOF);
    CHECK(tokens.items[0].len == 0 && tokens.items[0].offset == 0);
    CHECK(token_text((str_t){.ptr = nullptr, .len = 0}, &tokens.items[0]).ptr != nullptr);
    CHECK(tokens.items[0].line == 1 && tokens.items[0].col == 1);
    arena_destroy(arena);
}

static void test_empty_source_is_lone_eof(void) {
    arena_t *arena = arena_create(256);
    REQUIRE(arena != nullptr);
    const char *text = "";
    token_array_t tokens = lex_bytes(arena, text, 0, nullptr);
    REQUIRE(tokens.len == 1);
    CHECK(tokens.items[0].kind == TOK_EOF);
    CHECK(tokens.items[0].offset == 0);
    CHECK(token_text((str_t){.ptr = text, .len = 0}, &tokens.items[0]).ptr == text);
    arena_destroy(arena);
}

/*
 * Dropping diagnostics must not change the tokens. The input has three
 * errors: a bad escape, a stray byte, and an unterminated string.
 */
static void test_null_diags_keeps_tokens(void) {
    const char *text = "~ x = \"bad\\q\" `\n$ y = 'open\n";
    size_t len = strlen(text);
    arena_t *arena = arena_create(256);
    REQUIRE(arena != nullptr);
    diag_array_t diags = {};
    token_array_t with_diags = lex_bytes(arena, text, len, &diags);
    token_array_t without_diags = lex_bytes(arena, text, len, nullptr);
    CHECK(diags.len == 3);
    REQUIRE(with_diags.len == without_diags.len);
    for (size_t i = 0; i < with_diags.len; i++) {
        CHECK(same_token(&with_diags.items[i], &without_diags.items[i]));
    }
    arena_destroy(arena);
}

/* lex_file() appends; entries already in the list stay first and unchanged. */
static void test_appends_to_existing_diags(void) {
    arena_t *arena = arena_create(256);
    REQUIRE(arena != nullptr);
    diag_array_t diags = {};
    diag_t earlier = {.line = 7, .col = 3, .message = "earlier"};
    REQUIRE(array_push(arena, &diags, earlier));
    token_array_t tokens = lex_bytes(arena, "`\n", 2, &diags);
    CHECK(tokens.len > 0);
    REQUIRE(diags.len == 2);
    CHECK(diags.items[0].line == 7 && diags.items[0].col == 3);
    CHECK(strcmp(diags.items[0].message, "earlier") == 0);
    CHECK(diags.items[1].line == 1 && diags.items[1].col == 1);
    CHECK(strcmp(diags.items[1].message, "unexpected character") == 0);
    arena_destroy(arena);
}

/*
 * Fails each arena allocation of a scan in turn: every growth of the
 * diagnostic list (the source has enough errors to grow it past its first
 * capacity) and the final copy of the tokens into the arena. A failed scan
 * returns an empty token array (`len == 0 && items == nullptr`) while keeping
 * a prefix of the diagnostics. Completion is monotonic in the countdown:
 * once a countdown is large enough to finish, every larger one finishes too.
 */
static void test_oom_returns_empty(void) {
    char text[2048] = "";
    for (int i = 0; i < 20; i++) {
        strcat(text, "? f((a) {\n  - r = [a, `] ; c\n}) {\n}\n");
    }
    size_t len = strlen(text);

    arena_t *full_arena = arena_create(1 << 16);
    REQUIRE(full_arena != nullptr);
    diag_array_t full_diags = {};
    token_array_t full = lex_bytes(full_arena, text, len, &full_diags);
    REQUIRE(full.len > 0 && full.items[full.len - 1].kind == TOK_EOF);
    REQUIRE(full.cap == full.len);
    REQUIRE(full_diags.len == 20);

    bool reached_success = false;
    for (int countdown = 0; countdown < 256; countdown++) {
        arena_t *arena = arena_create(64);
        REQUIRE(arena != nullptr);
        diag_array_t diags = {};
        arena_test_fail_after(countdown);
        token_array_t tokens = lex_bytes(arena, text, len, &diags);
        arena_test_fail_after(-1);

        bool complete = tokens.len > 0;
        CHECK(diags.len <= full_diags.len);
        for (size_t i = 0; i < diags.len && i < full_diags.len; i++) {
            CHECK(diags.items[i].offset == full_diags.items[i].offset);
            CHECK(diags.items[i].line == full_diags.items[i].line);
            CHECK(diags.items[i].col == full_diags.items[i].col);
        }
        if (complete) {
            CHECK(tokens.len == full.len && tokens.cap == tokens.len);
            CHECK(tokens.items[tokens.len - 1].kind == TOK_EOF);
            for (size_t i = 0; i < tokens.len && i < full.len; i++) {
                CHECK(same_token(&tokens.items[i], &full.items[i]));
            }
            CHECK(diags.len == full_diags.len);
            reached_success = true;
        } else {
            CHECK(tokens.len == 0 && tokens.items == nullptr);
            if (reached_success) {
                fprintf(stderr, "scan failed at countdown %d after an earlier one finished\n",
                        countdown);
                CHECK(!reached_success);
            }
        }
        arena_destroy(arena);
    }
    CHECK(reached_success);
    arena_destroy(full_arena);
}

void lex_test_fail_growth_after(int count);

/*
 * Fails each growth of the lexer's scratch token buffer in turn. Each failure
 * returns an empty token array without copying a partial prefix into the
 * arena; once no growth fails the scan is whole at its exact size.
 * LeakSanitizer checks the buffer is freed on every path.
 */
static void test_growth_failure_returns_empty(void) {
    char text[4096] = "";
    for (int i = 0; i < 200; i++) {
        strcat(text, "a b c\n");
    }
    size_t len = strlen(text);
    arena_t *arena = arena_create(1 << 16);
    REQUIRE(arena != nullptr);
    token_array_t full = lex_bytes(arena, text, len, nullptr);
    REQUIRE(full.len == 801 && full.cap == full.len);
    /* 801 tokens take four growths (to 64, 192, 448, and 960 tokens). */
    for (int countdown = 0; countdown < 4; countdown++) {
        lex_test_fail_growth_after(countdown);
        token_array_t tokens = lex_bytes(arena, text, len, nullptr);
        lex_test_fail_growth_after(-1);
        CHECK(tokens.len == 0 && tokens.items == nullptr && tokens.cap == 0);
    }
    lex_test_fail_growth_after(4);
    token_array_t tokens = lex_bytes(arena, text, len, nullptr);
    lex_test_fail_growth_after(-1);
    REQUIRE(tokens.len == full.len && tokens.cap == tokens.len);
    for (size_t i = 0; i < tokens.len; i++) {
        CHECK(same_token(&tokens.items[i], &full.items[i]));
    }
    arena_destroy(arena);
}

/* scan_operator() tries the longer spellings only when the second byte is
 * "=" or repeats the first; pin that every one still lexes whole. */
static void test_long_operators_lex_whole(void) {
    static const char *const spellings[] = {"!==", "===", "||", "&&", "==", "!=",
                                            "<=",  ">=",  "..", "<<", ">>"};
    arena_t *arena = arena_create(256);
    REQUIRE(arena != nullptr);
    for (size_t i = 0; i < sizeof spellings / sizeof spellings[0]; i++) {
        token_array_t tokens = lex_bytes(arena, spellings[i], strlen(spellings[i]), nullptr);
        CHECK(tokens.len == 2 && tokens.items[0].len == strlen(spellings[i]));
    }
    arena_destroy(arena);
}

/* Deterministic xorshift64 so a failure reproduces from the iteration number. */
static uint64_t fuzz_state;

static uint64_t fuzz_next(void) {
    fuzz_state ^= fuzz_state << 13;
    fuzz_state ^= fuzz_state >> 7;
    fuzz_state ^= fuzz_state << 17;
    return fuzz_state;
}

/* Bytes that reach every scanner branch, plus raw non-ASCII and BOM bytes. */
static const char FUZZ_ALPHABET[] =
    "~$#%@?:!^*<>|+-&/\\ \t\n\n\r;()[]{}.,=\"'_abpxeusmh0123456789\x80\xc3\xa9\xef\xbb\xbf";

/* Statement-shaped seeds, mutated so every literal and operator path gets hit. */
static const char *const FUZZ_SEEDS[] = {
    "? f(() {\n}) && ok {\n  ~ y = <i32> -7\n}\n",
    "| x {\n  -1, ~m {\n  }\n  { a: 1 } {\n  }\n  : {\n  }\n}\n",
    "+ r = point{ x: 1 }\n- r = {\n}\n& {\n}\n",
    "/ github.com/a/../b\n\\ x, y\n$ s = \"a\\x4f{b}\" ; c\n",
    "~ n = 0x_ff + 1_000.5e-3 * 10ms .. 0b1\r\n# t = b'x' p\"y\"\r",
};

static char fuzz_byte(void) {
    if (fuzz_next() % 16 == 0) {
        return (char)(fuzz_next() & 0xff);
    }
    return FUZZ_ALPHABET[fuzz_next() % (sizeof FUZZ_ALPHABET - 1)];
}

/* Fills `buf` (capacity `cap`) with one input and returns its length. */
static size_t fuzz_input(char *buf, size_t cap) {
    if (fuzz_next() % 2 == 0) {
        size_t len = fuzz_next() % 160;
        for (size_t i = 0; i < len; i++) {
            buf[i] = fuzz_byte();
        }
        return len;
    }
    const char *seed = FUZZ_SEEDS[fuzz_next() % (sizeof FUZZ_SEEDS / sizeof FUZZ_SEEDS[0])];
    size_t len = strlen(seed);
    memcpy(buf, seed, len);
    int mutations = 1 + (int)(fuzz_next() % 6);
    for (int m = 0; m < mutations && len > 0; m++) {
        size_t at = fuzz_next() % len;
        switch (fuzz_next() % 3) {
        case 0:
            buf[at] = fuzz_byte();
            break;
        case 1:
            memmove(buf + at, buf + at + 1, len - at - 1);
            len--;
            break;
        default:
            if (len < cap) {
                memmove(buf + at + 1, buf + at, len - at);
                buf[at] = fuzz_byte();
                len++;
            }
            break;
        }
    }
    return len;
}

/* Position of source offset `to`, walking forward from a known position. */
typedef struct source_cursor_t {
    size_t offset;
    uint32_t line;
    uint32_t col;
} source_cursor_t;

static void advance_cursor(source_cursor_t *cursor, const char *src, size_t len, size_t to) {
    while (cursor->offset < to) {
        char c = src[cursor->offset];
        bool crlf = c == '\r' && cursor->offset + 1 < len && src[cursor->offset + 1] == '\n';
        if (crlf || c == '\r' || c == '\n') {
            cursor->offset += crlf ? 2 : 1;
            cursor->line++;
            cursor->col = 1;
        } else {
            cursor->offset++;
            cursor->col++;
        }
    }
}

/* Bytes the lexer skipped must be spaces, tabs, or a comment up to CR/LF. */
static bool gap_is_trivia(const char *src, size_t from, size_t to) {
    size_t at = from;
    while (at < to) {
        if (src[at] == ' ' || src[at] == '\t') {
            at++;
        } else if (src[at] == ';') {
            while (at < to && src[at] != '\r' && src[at] != '\n') {
                at++;
            }
        } else {
            return false;
        }
    }
    return true;
}

static bool is_well_formed_newline(const char *text, size_t len) {
    if (len == 2) {
        return text[0] == '\r' && text[1] == '\n';
    }
    return len == 1 && (text[0] == '\r' || text[0] == '\n');
}

static bool has_line_break(const char *text, size_t len) {
    return len > 0 && (memchr(text, '\n', len) != nullptr || memchr(text, '\r', len) != nullptr);
}

static bool diag_inside(const diag_array_t *diags, const token_t *token) {
    for (size_t i = 0; i < diags->len; i++) {
        const diag_t *diag = &diags->items[i];
        if (diag->offset >= token->offset && diag->offset - token->offset < token->len) {
            return true;
        }
    }
    return false;
}

static bool diags_valid_and_ordered(const char *src, size_t len, const diag_array_t *diags) {
    source_cursor_t cursor = {.offset = 0, .line = 1, .col = 1};
    for (size_t i = 0; i < diags->len; i++) {
        const diag_t *d = &diags->items[i];
        if (d->message == nullptr || d->offset > len) {
            return false;
        }
        if (i > 0 && d->offset < diags->items[i - 1].offset) {
            return false;
        }
        advance_cursor(&cursor, src, len, d->offset);
        if (d->line != cursor.line || d->col != cursor.col) {
            return false;
        }
    }
    return true;
}

/* Returns false at the first broken invariant so one input reports once. */
static bool stream_invariants_hold(const char *src, size_t len, const token_array_t *tokens,
                                   const diag_array_t *diags) {
    if (tokens->len == 0 || tokens->cap != tokens->len ||
        tokens->items[tokens->len - 1].kind != TOK_EOF) {
        return false;
    }
    source_cursor_t cursor = {.offset = 0, .line = 1, .col = 1};
    for (size_t i = 0; i < tokens->len; i++) {
        const token_t *token = &tokens->items[i];
        size_t offset = token->offset;
        if (offset > len) {
            return false;
        }
        const char *text = src + offset;
        bool is_eof = token->kind == TOK_EOF;
        if (is_eof != (i == tokens->len - 1) || (is_eof && (token->len != 0 || offset != len))) {
            return false;
        }
        if (!is_eof && (token->len == 0 || token->len > len - offset)) {
            return false;
        }
        if (offset < cursor.offset || !gap_is_trivia(src, cursor.offset, offset)) {
            return false;
        }
        advance_cursor(&cursor, src, len, offset);
        if (token->line != cursor.line || token->col != cursor.col) {
            return false;
        }
        if (token->kind == TOK_NEWLINE) {
            if (!is_well_formed_newline(text, token->len)) {
                return false;
            }
        } else if (has_line_break(text, token->len)) {
            return false;
        }
        if (token->kind == TOK_ERROR && !diag_inside(diags, token)) {
            return false;
        }
        advance_cursor(&cursor, src, len, offset + token->len);
    }
    return diags_valid_and_ordered(src, len, diags);
}

/*
 * A long line's column saturates at TOKEN_COL_MAX, and offsets are 32 bits, so
 * a source longer than UINT32_MAX is refused before any byte is read. The
 * guard page has no access: any read of it faults.
 */
static void test_source_too_large_is_refused(void) {
#if SIZE_MAX > UINT32_MAX
    long page = sysconf(_SC_PAGESIZE);
    REQUIRE(page > 0);
    void *guard = mmap(nullptr, (size_t)page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    REQUIRE(guard != MAP_FAILED);
    arena_t *arena = arena_create(256);
    REQUIRE(arena != nullptr);
    diag_array_t diags = {};
    token_array_t tokens = lex_bytes(arena, guard, LEX_SOURCE_MAX + 1, &diags);
    REQUIRE(tokens.len == 1 && diags.len == 1);
    CHECK(tokens.items[0].kind == TOK_EOF && tokens.items[0].offset == 0);
    CHECK(diags.items[0].offset == 0 && diags.items[0].line == 1 && diags.items[0].col == 1);
    CHECK(strcmp(diags.items[0].message, "source file is too large") == 0);
    arena_destroy(arena);
    munmap(guard, (size_t)page);
#endif
}

/* A column past TOKEN_COL_MAX saturates, for tokens and diagnostics alike. */
static void test_long_line_column_saturates(void) {
    size_t pad = (size_t)TOKEN_COL_MAX + 7;
    char *text = malloc(pad + 3);
    REQUIRE(text != nullptr);
    memset(text, ' ', pad);
    memcpy(text + pad, "x`", 3);
    arena_t *arena = arena_create(256);
    REQUIRE(arena != nullptr);
    diag_array_t diags = {};
    token_array_t tokens = lex_bytes(arena, text, pad + 2, &diags);
    REQUIRE(tokens.len == 3 && diags.len == 1);
    CHECK(tokens.items[0].kind == TOK_IDENT && tokens.items[0].offset == pad);
    CHECK(tokens.items[0].col == TOKEN_COL_MAX && tokens.items[1].col == TOKEN_COL_MAX);
    CHECK(tokens.items[2].kind == TOK_EOF && tokens.items[2].col == TOKEN_COL_MAX);
    CHECK(diags.items[0].offset == pad + 1);
    CHECK(diags.items[0].col == TOKEN_COL_MAX);
    arena_destroy(arena);
    free(text);
}

/*
 * The header's invariants over generated inputs: tokens tile the source
 * in order with only trivia between them, positions match a recount that
 * treats CR, LF, and CRLF as one break, only newline tokens contain a
 * break, every TOK_ERROR has a diagnostic inside its span, diagnostics
 * come in source order, and a NULL diagnostic list changes no token. Each
 * input sits in an exact-size heap buffer so ASan catches a read past
 * the sentinel.
 */
static void test_invariants_hold_under_fuzz(void) {
    enum { ITERATIONS = 20000, MAX_LEN = 512 };
    fuzz_state = 0x9E3779B97F4A7C15u;
    char scratch[MAX_LEN];
    for (int iteration = 0; iteration < ITERATIONS; iteration++) {
        size_t len = fuzz_input(scratch, MAX_LEN);
        char *src = len > 0 ? malloc(len) : nullptr;
        REQUIRE(len == 0 || src != nullptr);
        if (len > 0) {
            memcpy(src, scratch, len);
        }

        arena_t *arena = arena_create(256);
        REQUIRE(arena != nullptr);
        diag_array_t diags = {};
        token_array_t tokens = lex_bytes(arena, src, len, &diags);
        token_array_t silent = lex_bytes(arena, src, len, nullptr);

        bool same = silent.len == tokens.len;
        for (size_t i = 0; same && i < tokens.len; i++) {
            same = same_token(&tokens.items[i], &silent.items[i]);
        }
        bool held = same && stream_invariants_hold(src, len, &tokens, &diags);
        if (!held) {
            fprintf(stderr, "lexer invariant broken at fuzz iteration %d\n", iteration);
        }
        CHECK(held);
        arena_destroy(arena);
        free(src);
        if (!held) {
            return;
        }
    }
}

static void test_null_ptr_nonzero_len_is_empty(void) {
    arena_t *arena = arena_create(256);
    REQUIRE(arena != nullptr);
    diag_array_t diags = {};
    token_array_t tokens = lex_file(arena, (str_t){.ptr = nullptr, .len = 4}, &diags);
    CHECK(tokens.len == 0 && tokens.items == nullptr && diags.len == 0);
    arena_destroy(arena);
}

static void test_token_text_bounds(void) {
    str_t src = STR("abc");
    token_t ok = {.offset = 1, .len = 2, .line = 1, .col = 2, .kind = TOK_IDENT};
    CHECK(str_eq_cstr(token_text(src, &ok), "bc"));
    CHECK(token_text(src, nullptr).len == 0);

    token_t bad_null = {.offset = 0, .len = 2, .line = 1, .col = 1, .kind = TOK_IDENT};
    CHECK(token_text((str_t){.ptr = nullptr, .len = 0}, &bad_null).len == 0);

    token_t bad_off = {.offset = 4, .len = 0, .line = 1, .col = 5, .kind = TOK_EOF};
    CHECK(token_text(src, &bad_off).len == 0);

    token_t bad_len = {.offset = 2, .len = 2, .line = 1, .col = 3, .kind = TOK_IDENT};
    CHECK(token_text(src, &bad_len).len == 0);
}

/* Sub-slices of str_t are not NUL-terminated; lex_file() must stop at src.len. */
static void test_non_nul_slices(void) {
    arena_t *arena = arena_create(512);
    REQUIRE(arena != nullptr);
    struct {
        const char *backing;
        size_t len;
        token_kind_t kind;
        const char *want;
    } cases[] = {
        {"abcdef", 3, TOK_IDENT, "abc"},
        {"123456", 3, TOK_NUMBER, "123"},
        {"12.34", 2, TOK_NUMBER, "12"},
        {"10msx", 3, TOK_DURATION, "10m"},
        {"10ms", 4, TOK_DURATION, "10ms"},
        {"!==x", 2, TOK_BANG_EQ, "!="},
        {"b'hi'", 1, TOK_IDENT, "b"},
        {"_abc", 1, TOK_FALSE, "_"},
        {"\r\nx", 1, TOK_NEWLINE, "\r"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        diag_array_t diags = {};
        str_t slice = {.ptr = cases[i].backing, .len = cases[i].len};
        token_array_t tokens = lex_file(arena, slice, &diags);
        CHECK(diags.len == 0);
        REQUIRE(tokens.len == 2);
        CHECK(tokens.items[0].kind == cases[i].kind);
        CHECK(str_eq_cstr(token_text(slice, &tokens.items[0]), cases[i].want));
        CHECK(tokens.items[1].kind == TOK_EOF && tokens.items[1].offset == cases[i].len);
    }
    /* A multi-byte UTF-8 sequence split at src.len must fail cleanly without reading past len. */
    diag_array_t diags = {};
    str_t split_utf8 = {.ptr = "\"\xc3\xa9\"", .len = 2};
    token_array_t tokens = lex_file(arena, split_utf8, &diags);
    REQUIRE(tokens.len == 2 && tokens.items[0].kind == TOK_ERROR);
    REQUIRE(diags.len == 2);
    CHECK(strcmp(diags.items[0].message, "unterminated string") == 0);
    CHECK(strcmp(diags.items[1].message, "invalid UTF-8") == 0);
    arena_destroy(arena);
}

static void test_token_kind_names(void) {
    for (unsigned i = 0; i < TOK_KIND_COUNT; i++) {
        const char *name = token_kind_name((token_kind_t)i);
        CHECK(name != nullptr && name[0] != '\0' && strcmp(name, "unknown") != 0);
    }
    CHECK(strcmp(token_kind_name(TOK_KIND_COUNT), "unknown") == 0);
    CHECK(strcmp(token_kind_name((token_kind_t)255), "unknown") == 0);
}

static void test_string_error_order_and_escapes(void) {
    arena_t *arena = arena_create(1024);
    REQUIRE(arena != nullptr);

    /* bad UTF-8 before bad escape in a closed string reports invalid UTF-8 first. */
    {
        diag_array_t diags = {};
        const char *s = "\"\xff\\q\"";
        token_array_t tokens = lex_bytes(arena, s, 5, &diags);
        REQUIRE(tokens.len == 2 && tokens.items[0].kind == TOK_ERROR);
        REQUIRE(diags.len == 2);
        CHECK(diags.items[0].offset == 1 && strcmp(diags.items[0].message, "invalid UTF-8") == 0);
        CHECK(diags.items[1].offset == 2 &&
              strcmp(diags.items[1].message, "invalid string escape") == 0);
    }

    /* Same ordering past TOKEN_COL_MAX where columns saturate identically. */
    for (int flip = 0; flip < 2; flip++) {
        size_t pad = (size_t)TOKEN_COL_MAX + 5;
        char *buf = malloc(pad + 6);
        REQUIRE(buf != nullptr);
        memset(buf, ' ', pad);
        memcpy(buf + pad, flip == 0 ? "\"\xff\\q\"" : "\"\\q\xff\"", 5);
        diag_array_t diags = {};
        token_array_t tokens = lex_bytes(arena, buf, pad + 5, &diags);
        REQUIRE(tokens.len == 2 && tokens.items[0].kind == TOK_ERROR);
        REQUIRE(diags.len == 2);
        CHECK(diags.items[0].col == TOKEN_COL_MAX && diags.items[1].col == TOKEN_COL_MAX);
        if (flip == 0) {
            CHECK(diags.items[0].offset == pad + 1 &&
                  strcmp(diags.items[0].message, "invalid UTF-8") == 0);
            CHECK(diags.items[1].offset == pad + 2 &&
                  strcmp(diags.items[1].message, "invalid string escape") == 0);
        } else {
            CHECK(diags.items[0].offset == pad + 1 &&
                  strcmp(diags.items[0].message, "invalid string escape") == 0);
            CHECK(diags.items[1].offset == pad + 3 &&
                  strcmp(diags.items[1].message, "invalid UTF-8") == 0);
        }
        free(buf);
    }

    /* Trailing \, \x, and \x4 at EOL and EOF terminate cleanly. */
    static const char *const cases[] = {
        "\"\\", "\"\\\n", "\"\\\r\n", "\"\\x", "\"\\x\n", "\"\\x4", "\"\\x4\n", "\"\\x\"",
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        diag_array_t diags = {};
        token_array_t tokens = lex_bytes(arena, cases[i], strlen(cases[i]), &diags);
        CHECK(tokens.len >= 2 && tokens.items[0].kind == TOK_ERROR);
        CHECK(diags.len >= 1);
    }
    arena_destroy(arena);
}

static void test_utf8_boundaries(void) {
    arena_t *arena = arena_create(2048);
    REQUIRE(arena != nullptr);
    static const char *const valid[] = {
        "\"\xc2\x80\"",          /* U+0080 */
        "\"\xe0\xa0\x80\"",      /* U+0800 */
        "\"\xed\x9f\xbf\"",      /* U+D7FF */
        "\"\xee\x80\x80\"",      /* U+E000 */
        "\"\xf0\x90\x80\x80\"",  /* U+10000 */
        "\"\xf4\x8f\xbf\xbf\"",  /* U+10FFFF */
    };
    for (size_t i = 0; i < sizeof valid / sizeof valid[0]; i++) {
        diag_array_t diags = {};
        token_array_t tokens = lex_bytes(arena, valid[i], strlen(valid[i]), &diags);
        CHECK(diags.len == 0);
        CHECK(tokens.len == 2 && tokens.items[0].kind == TOK_STRING);
    }
    static const char *const invalid[] = {
        "\"\xc0\xaf\"",          /* overlong 2-byte */
        "\"\xc1\xbf\"",          /* overlong 2-byte */
        "\"\xe0\x9f\xbf\"",      /* overlong 3-byte */
        "\"\xed\xa0\x80\"",      /* surrogate U+D800 */
        "\"\xed\xbf\xbf\"",      /* surrogate U+DFFF */
        "\"\xf0\x8f\xbf\xbf\"",  /* overlong 4-byte */
        "\"\xf4\x90\x80\x80\"",  /* U+110000 */
        "\"\xe2\x82X\"",         /* bad 3rd continuation byte */
        "\"\xf0\x9f\x98X\"",     /* bad 4th continuation byte */
        "\"\xf0\x9f\x98",        /* truncated 4-byte at EOF */
    };
    for (size_t i = 0; i < sizeof invalid / sizeof invalid[0]; i++) {
        diag_array_t diags = {};
        token_array_t tokens = lex_bytes(arena, invalid[i], strlen(invalid[i]), &diags);
        CHECK(tokens.len == 2 && tokens.items[0].kind == TOK_ERROR);
        CHECK(diags.len >= 1);
    }
    arena_destroy(arena);
}

int main(void) {
    RUN(test_null_arena_yields_no_tokens);
    RUN(test_null_source_is_lone_eof);
    RUN(test_empty_source_is_lone_eof);
    RUN(test_null_ptr_nonzero_len_is_empty);
    RUN(test_token_text_bounds);
    RUN(test_non_nul_slices);
    RUN(test_token_kind_names);
    RUN(test_null_diags_keeps_tokens);
    RUN(test_appends_to_existing_diags);
    RUN(test_oom_returns_empty);
    RUN(test_growth_failure_returns_empty);
    RUN(test_long_operators_lex_whole);
    RUN(test_source_too_large_is_refused);
    RUN(test_long_line_column_saturates);
    RUN(test_string_error_order_and_escapes);
    RUN(test_utf8_boundaries);
    RUN(test_invariants_hold_under_fuzz);
    return test_failures == 0 ? 0 : 1;
}
