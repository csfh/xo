/*
 * base/str.c - String slice helpers declared in base/str.h.
 */

#include "base/str.h"

#include <string.h>

str_t str_from_cstr(const char *s) {
    if (s == NULL) {
        return (str_t){ .ptr = NULL, .len = 0 };
    }
    return (str_t){ .ptr = s, .len = strlen(s) };
}

bool str_eq(str_t a, str_t b) {
    if (a.len != b.len) {
        return false;
    }
    /* memcmp() with a NULL pointer is undefined even for length 0. */
    return a.len == 0 || memcmp(a.ptr, b.ptr, a.len) == 0;
}

bool str_eq_cstr(str_t a, const char *b) {
    return str_eq(a, str_from_cstr(b));
}

str_t str_slice(str_t s, size_t start, size_t end) {
    if (start > s.len) {
        start = s.len;
    }
    if (end > s.len) {
        end = s.len;
    }
    if (end < start) {
        end = start;
    }
    /* Avoid NULL + 0 arithmetic, which UBSan reports. */
    if (s.ptr == NULL) {
        return s;
    }
    return (str_t){ .ptr = s.ptr + start, .len = end - start };
}

uint64_t str_hash(str_t s) {
    uint64_t hash = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < s.len; i++) {
        hash ^= (unsigned char)s.ptr[i];
        hash *= UINT64_C(1099511628211);
    }
    return hash;
}

str_t str_dup(arena_t *arena, str_t s) {
    char *copy = arena_strndup(arena, s.ptr, s.len);
    if (copy == NULL) {
        return (str_t){ .ptr = NULL, .len = 0 };
    }
    return (str_t){ .ptr = copy, .len = s.len };
}
