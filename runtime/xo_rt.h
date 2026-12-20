/*
 * runtime/xo_rt.h - Standalone C23 runtime support for xo (zero LLVM dependency).
 *
 * Overview
 * --------
 * Holds the value-formatting helpers shared between `xo run` (in-process ORC
 * LLJIT) and AOT executables produced by `xo build`, so both modes print
 * identical output for every scalar and shape type:
 *   - signed integers:   decimal (PRId64)
 *   - unsigned integers: decimal (PRIu64)
 *   - f32:               %.*g with FLT_DECIMAL_DIG (round-trips IEEE-754 binary32)
 *   - f64:               %.*g with DBL_DECIMAL_DIG (round-trips IEEE-754 binary64)
 *   - bool:              `|` for true (low bit 1), `_` for false (low bit 0)
 *   - str:               raw UTF-8 bytes (`xo_print_bytes`); double-quoted with
 *                        `\"` and `\\` escaped inside shapes (`xo_write_str_quoted`)
 *   - shapes:            `name{ f1: v1, f2: v2 }` (or `name{}` if empty)
 *
 * The `xo_write_*` helpers emit without a trailing newline and are called by
 * IR-generated shape printers (`xo.print.<shape_id>`) in both `xo run` and
 * `xo build`. The `xo_print_*` helpers append a newline.
 */

#ifndef XO_RUNTIME_XO_RT_H
#define XO_RUNTIME_XO_RT_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* Stream-targeted formatting helpers (shared by `xo run`). */
void xo_fprint_i64(FILE *out, int64_t val);
void xo_fprint_ui64(FILE *out, uint64_t val);
void xo_fprint_f32(FILE *out, float val);
void xo_fprint_f64(FILE *out, double val);
void xo_fprint_bool(FILE *out, uint8_t val);

/* Field-level stdout helpers without trailing newline (for shape printing). */
void xo_write_str(const char *s);
void xo_write_bytes(const char *ptr, int64_t len);
void xo_write_str_quoted(const char *ptr, int64_t len);
void xo_write_i64(int64_t val);
void xo_write_ui64(uint64_t val);
void xo_write_f32(float val);
void xo_write_f64(double val);
void xo_write_bool(uint8_t val);
void xo_write_nl(void);

/* Stdout helpers with trailing newline linked into AOT executables. */
void xo_print_i64(int64_t val);
void xo_print_ui64(uint64_t val);
void xo_print_f32(float val);
void xo_print_f64(double val);
void xo_print_bool(uint8_t val);
void xo_print_bytes(const char *ptr, int64_t len);

/* Byte-wise equality for `{ ptr, i64 }` string slices (no NUL requirement). */
bool xo_str_eq(const char *a, int64_t alen, const char *b, int64_t blen);

/*
 * Per-scope bump arena (`xo_region_t`).
 *
 * ABI contract
 * ------------
 * The header is caller-owned storage (LLVM stack-allocates it in the function
 * entry block as an opaque byte array of `XO_REGION_ABI_SIZE` bytes aligned to
 * `alignof(max_align_t)`), so a region header needs no heap allocation and has
 * a stable address.
 *
 *   offset  field       description
 *   0       head        linked list head of heap-allocated chunks (NULL if none)
 *   8       cur         current bump pointer inside the active chunk (or NULL)
 *   16      end         one-past-end pointer of the active chunk (or NULL)
 *   24      next_size   size (including header) of the next default chunk
 *
 * Chunk strategy
 * --------------
 * - First default chunk is 4 KiB including its `xo_region_chunk_t` header.
 * - Subsequent default chunks double geometrically up to 1 MiB.
 * - An allocation that does not fit in a fresh default chunk receives a
 *   dedicated chunk inserted behind `head` so bumping continues inside the
 *   current chunk (or as `head` with `cur == end == NULL` if no default chunk
 *   exists yet).
 *
 * Edge cases
 * ----------
 * - `align` must be a power of two (`0` is treated as `1`). Supports 1, 8, 16,
 *   32, and larger powers of two.
 * - Zero-size allocations (`size == 0`) return NULL without allocating a chunk.
 * - Out of memory, integer overflow, or invalid alignment prints a short
 *   message to stderr and aborts with exit status 1.
 * - `xo_region_destroy` frees every chunk and zeroes the header; it is safe on
 *   an initialized region that never allocated. Re-use requires `xo_region_init`.
 * - Nested regions are independent; each owns its own chunks.
 */
typedef struct xo_region_chunk_t xo_region_chunk_t;

typedef struct xo_region_t {
    xo_region_chunk_t *head;
    uint8_t *cur;
    uint8_t *end;
    size_t next_size;
} xo_region_t;

static_assert(sizeof(xo_region_t) == 4 * sizeof(void *),
              "xo_region_t ABI layout changed; update llvmgen region type");

void xo_region_init(xo_region_t *r);
void *xo_region_alloc(xo_region_t *r, uint64_t size, uint64_t align);
void xo_region_destroy(xo_region_t *r);

/*
 * Refcount fallback heap for values that escape their creating region.
 *
 * A header (`count`, `drop_fn`, `raw_alloc`) sits immediately before the
 * returned payload pointer so over-aligned payloads can still be freed cleanly.
 * - `count` starts at 1.
 * - `xo_rc_retain` and `xo_rc_release` are no-ops on NULL.
 * - When `xo_rc_release` decrements `count` to 0, it calls `drop_fn(payload)`
 *   (if non-NULL) and then frees the underlying block.
 * - Refcount overflow, double-release, invalid alignment, or out of memory
 *   prints a short message to stderr and aborts with exit status 1.
 */
void *xo_rc_alloc(uint64_t size, uint64_t align, void (*drop_fn)(void *payload));
void xo_rc_retain(void *payload);
void xo_rc_release(void *payload);

#endif
