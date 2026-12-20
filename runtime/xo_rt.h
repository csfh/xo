/*
 * runtime/xo_rt.h - Standalone C23 runtime support for xo (zero LLVM dependency).
 *
 * Overview
 * --------
 * Holds the value-formatting helpers shared between `xo run` (in-process ORC
 * LLJIT) and AOT executables produced by `xo build`, so both modes print
 * identical output for every scalar type:
 *   - signed integers:   decimal (PRId64)
 *   - unsigned integers: decimal (PRIu64)
 *   - f32:               %.*g with FLT_DECIMAL_DIG (round-trips IEEE-754 binary32)
 *   - f64:               %.*g with DBL_DECIMAL_DIG (round-trips IEEE-754 binary64)
 *   - bool:              `|` for true (low bit 1), `_` for false (low bit 0)
 *
 * The `xo_print_*` functions write to stdout and are called directly from the
 * generated C `main(void) -> i32` wrapper in AOT object files. The
 * `xo_fprint_*` variants take an explicit `FILE *` for the JIT driver.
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

/* Stdout helpers linked into AOT executables emitted by `xo build`. */
void xo_print_i64(int64_t val);
void xo_print_ui64(uint64_t val);
void xo_print_f32(float val);
void xo_print_f64(double val);
void xo_print_bool(uint8_t val);

#endif
