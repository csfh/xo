/*
 * base/arena.h - Growable, linked-block bump allocator.
 *
 * Allocations advance an offset through contiguous heap blocks, reusing
 * blocks retained after arena_reset() before appending new ones. Pointers
 * stay stable across growth and are invalidated by arena_reset() or
 * arena_destroy(). Never pass arena pointers to free() or realloc().
 */

#ifndef XO_BASE_ARENA_H
#define XO_BASE_ARENA_H

#include <stddef.h>

typedef struct arena_t arena_t;

/* Creates an arena with initial and growth block size `capacity` (> 0). NULL on error. */
arena_t *arena_create(size_t capacity);

/* Destroys `arena` and frees all blocks. NULL is a no-op. */
void arena_destroy(arena_t *arena);

/*
 * Allocates `size` uninitialized bytes aligned to alignof(max_align_t).
 * Requests larger than default capacity get a dedicated block.
 * Returns NULL if `arena` is NULL, `size` is 0, or allocation fails.
 */
void *arena_alloc(arena_t *arena, size_t size);

/* Rewinds all block cursors to 0 while retaining backing memory. NULL is a no-op. */
void arena_reset(arena_t *arena);

/* Same as arena_alloc(), with all returned bytes zeroed. */
void *arena_alloc_zeroed(arena_t *arena, size_t size);

/* Allocates one zero-initialized object of type `T` from arena `a`. */
#define arena_new(a, T)                                        \
    ((void)sizeof(struct {                                     \
         static_assert(alignof(T) <= alignof(max_align_t),     \
                       "arena_new: type exceeds max_align_t"); \
         char _;                                               \
     }),                                                       \
     (T *)arena_alloc_zeroed((a), sizeof(T)))

/* Copies NUL-terminated string `s` into `arena`. NULL on error or NULL input. */
char *arena_strdup(arena_t *arena, const char *s);

/* Copies `len` bytes of `s` into `arena` with a trailing NUL. `s` may be NULL only when `len` is 0. */
char *arena_strndup(arena_t *arena, const char *s, size_t len);

/* Prints a block-level summary of `arena` to stdout. */
void arena_print_debug(const arena_t *arena);

#endif
