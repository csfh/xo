/*
 * report.h - Human-readable and JSON printers for `xo run -p`, `xo build -p`,
 * and `xo bench`.
 */

#ifndef XO_REPORT_H
#define XO_REPORT_H

#include <stdio.h>

#include "base/time.h"
#include "llvmgen/llvmgen.h"
#include "xo_rt.h"

void print_profile_report(FILE *out, const char *path, const xo_profile_t *p,
                          const xo_rt_stats_t *st, bool is_build, bool json);

void print_bench_report(FILE *out, const char *path, const llvmgen_bench_t *b,
                        const xo_profile_t *p, bool json);

#endif
