/*
 * runtime/xo_rt.c - Standalone C23 runtime support for xo.
 */

#include "xo_rt.h"

#include <float.h>
#include <inttypes.h>

void xo_fprint_i64(FILE *out, int64_t val) {
    fprintf(out, "%" PRId64 "\n", val);
}

void xo_fprint_ui64(FILE *out, uint64_t val) {
    fprintf(out, "%" PRIu64 "\n", val);
}

void xo_fprint_f32(FILE *out, float val) {
    fprintf(out, "%.*g\n", FLT_DECIMAL_DIG, (double)val);
}

void xo_fprint_f64(FILE *out, double val) {
    fprintf(out, "%.*g\n", DBL_DECIMAL_DIG, val);
}

void xo_fprint_bool(FILE *out, uint8_t val) {
    fprintf(out, "%s\n", (val & 1u) != 0 ? "|" : "_");
}

void xo_print_i64(int64_t val) {
    xo_fprint_i64(stdout, val);
}

void xo_print_ui64(uint64_t val) {
    xo_fprint_ui64(stdout, val);
}

void xo_print_f32(float val) {
    xo_fprint_f32(stdout, val);
}

void xo_print_f64(double val) {
    xo_fprint_f64(stdout, val);
}

void xo_print_bool(uint8_t val) {
    xo_fprint_bool(stdout, val);
}
