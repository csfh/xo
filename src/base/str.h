/*
 * base/str.h - Non-owning string slices.
 *
 * A str_t is a pointer plus a byte length. It does not own its bytes and is
 * not required to be NUL-terminated, so it can point straight into a source
 * buffer (for example, an identifier the lexer just scanned). Copy a slice
 * into an arena with str_dup() when it must outlive its source.
 */

#ifndef XO_BASE_STR_H
#define XO_BASE_STR_H

#include <limits.h>
#include <stddef.h>
#include <stdint.h>

#include "base/arena.h"

/* A borrowed run of `len` bytes starting at `ptr`. `ptr` may be NULL only when `len` is 0. */
typedef struct str_t {
    const char *ptr;
    size_t len;
} str_t;

/* Slice over a string literal, without its terminating NUL. Example: STR("main"). */
#define STR(lit) ((str_t){ .ptr = "" lit, .len = sizeof(lit) - 1 })

/* Brace initializer for static tables, where a compound literal is not a
   constant expression: static const str_t kw = STR_INIT("while"); */
#define STR_INIT(lit) { .ptr = "" lit, .len = sizeof(lit) - 1 }

/*
 * printf helper: printf("%.*s\n", STR_ARG(s)).
 * Evaluates `s` more than once; pass a plain variable. Safe for empty slices
 * with `ptr == NULL`, and clamps lengths above INT_MAX.
 */
#define STR_ARG(s)                                              \
    ((s).len > (size_t)INT_MAX ? INT_MAX : (int)(s).len),       \
    ((s).ptr != NULL ? (s).ptr : "")

/* Slice over a NUL-terminated string. NULL yields the empty slice. */
str_t str_from_cstr(const char *s);

/* True when `a` and `b` contain the same bytes. */
bool str_eq(str_t a, str_t b);

/* True when `a` contains the same bytes as the NUL-terminated string `b`. */
bool str_eq_cstr(str_t a, const char *b);

/*
 * Sub-slice of `s` covering bytes [start, end). Both bounds are clamped to
 * `s.len`, and an inverted range yields an empty slice at `start`.
 */
str_t str_slice(str_t s, size_t start, size_t end);

/* 64-bit FNV-1a hash of the bytes in `s`. */
uint64_t str_hash(str_t s);

/*
 * Copies `s` into `arena`, NUL-terminating the copy so `result.ptr` is also a
 * valid C string. Returns a slice with `ptr == NULL` and `len == 0` if the
 * allocation fails.
 */
str_t str_dup(arena_t *arena, str_t s);

#endif
