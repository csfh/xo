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

#endif
