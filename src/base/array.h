/*
 * base/array.h - Growable, arena-backed arrays.
 *
 * array_t(T) declares a struct with `items`, `len` and `cap`. A zeroed value
 * is a valid empty array, so no init call is needed:
 *
 *   typedef array_t(int) int_array_t;
 *
 *   int_array_t xs = {};
 *   if (!array_push(arena, &xs, 42)) { ... out of memory ... }
 *   for (size_t i = 0; i < xs.len; i++) use(xs.items[i]);
 *
 * Each array_t(T) expansion is a distinct anonymous struct type, so typedef
 * the ones you pass between functions.
 *
 * Growth allocates a new buffer from the arena and copies the old elements
 * over. The old buffer is not reclaimed until the arena is reset, and growth
 * moves `items`, so pointers into an array are invalidated by any push that
 * grows it. All storage belongs to the arena; never free() `items`.
 *
 * Lifetime with arena_reset():
 *   Calling arena_reset() on the backing arena invalidates `items`. Re-zero
 *   the array (e.g. `xs = (int_array_t){};`) before reusing it; do not merely
 *   call array_clear(&xs), which retains the invalidated `items` pointer and
 *   non-zero `cap`.
 *
 * Evaluation and re-entrancy:
 *   - `array_push(arena, arr, value)` evaluates `value` exactly once into a
 *     temporary before reading or mutating `arr`, so re-entrant pushes
 *     (`array_push(a, &p.nodes, parse_expr(&p))`) and self-referential pushes
 *     (`array_push(a, &xs, xs.items[0])`) are safe even across reallocations.
 *   - `array_reserve(arena, arr, n)` evaluates `n` exactly once.
 *   - Both `array_reserve()` and `array_push()` are `[[nodiscard]]`; callers
 *     must check the boolean return value.
 *   - `arr` is referenced multiple times by these macros; pass a plain pointer
 *     expression without side effects.
 */

#ifndef XO_BASE_ARRAY_H
#define XO_BASE_ARRAY_H

#include <stddef.h>
#include <stdint.h>

#include "base/arena.h"

/* Declares an array struct type holding elements of type T. */
#define array_t(T)        \
    struct {              \
        typeof(T) *items; \
        size_t len;       \
        size_t cap;       \
    }

/*
 * Implementation details of array_reserve() and array_push(); call the macros
 * instead. `items_slot` points to the array's `items` pointer field and is
 * accessed via memcpy() to stay strict-aliasing-legal and const-safe.
 */
[[nodiscard]] bool array_reserve_(arena_t *arena, void *items_slot,
                                  size_t len, size_t *cap, size_t need,
                                  size_t elem_size);

[[nodiscard]] bool array_push_(arena_t *arena, void *items_slot,
                               size_t *len, size_t *cap, const void *value,
                               size_t elem_size);

#define array_check_(arr)                                                   \
    ((void)sizeof(struct {                                                  \
        static_assert(sizeof((arr)->items) == sizeof(void *),               \
                      "array: element pointer size must match void *");     \
        static_assert(alignof(typeof_unqual(*(arr)->items)) <=              \
                          alignof(max_align_t),                             \
                      "array: element type exceeds max_align_t");           \
        char _;                                                             \
    }))

/*
 * Ensures `arr` can hold at least `n` elements without further growth.
 * Evaluates `n` once. Evaluates to true on success, false if the allocation
 * fails or the size overflows (in which case `arr` is unchanged).
 */
#define array_reserve(arena, arr, n)                                        \
    (array_check_(arr),                                                     \
     array_reserve_((arena), &(arr)->items, (arr)->len, &(arr)->cap, (n),   \
                    sizeof(*(arr)->items)))

/*
 * Appends `value` to `arr`, growing it if needed. Evaluates `value` once
 * before reading or updating `arr`, so re-entrant pushes and pushes reading
 * `arr->len` or `arr->items` are well defined even across growth. Evaluates
 * to true on success, false on allocation failure (leaving `arr` unchanged).
 */
#define array_push(arena, arr, value)                                       \
    (array_check_(arr),                                                     \
     (void)sizeof((typeof_unqual(*(arr)->items)){} = (value)),              \
     array_push_((arena), &(arr)->items, &(arr)->len, &(arr)->cap,          \
                 &((const struct {                                          \
                     typeof_unqual(*(arr)->items) v_;                       \
                 }){ .v_ = (value) }).v_,                                   \
                 sizeof(*(arr)->items)))

/* Removes and evaluates to the last element. `arr` must not be empty. */
#define array_pop(arr) ((arr)->items[--(arr)->len])

/* Evaluates to the last element as an lvalue. `arr` must not be empty. */
#define array_last(arr) ((arr)->items[(arr)->len - 1])

/* Drops every element while keeping the capacity. */
#define array_clear(arr) ((void)((arr)->len = 0))

#endif
