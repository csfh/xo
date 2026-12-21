/*
 * base/time.h - Monotonic clock and profiling record shared by the CLI driver
 * and LLVM codegen/JIT runner.
 */

#ifndef XO_BASE_TIME_H
#define XO_BASE_TIME_H

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

/* Returns a monotonic timestamp in nanoseconds (0 if clock_gettime fails). */
static inline uint64_t xo_now_ns(void) {
    struct timespec ts = {0};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* Formats a duration in nanoseconds as ns, us, ms, or s into `buf`. */
static inline void xo_fmt_duration(uint64_t ns, char *buf, size_t cap) {
    if (ns < 1000ULL) {
        snprintf(buf, cap, "%" PRIu64 " ns", ns);
    } else if (ns < 1000000ULL) {
        snprintf(buf, cap, "%.2f us", (double)ns / 1000.0);
    } else if (ns < 1000000000ULL) {
        snprintf(buf, cap, "%.2f ms", (double)ns / 1000000.0);
    } else {
        snprintf(buf, cap, "%.2f s", (double)ns / 1000000000.0);
    }
}

/* Compile and execution timing breakdown across pipeline stages. */
typedef struct xo_profile_t {
    uint64_t read_ns;
    uint64_t lex_ns;
    uint64_t parse_ns;
    uint64_t check_ns;
    uint64_t ir_lower_ns;
    uint64_t ir_region_ns;
    uint64_t ir_verify_ns;
    uint64_t hash_ns;         /* BLAKE3 canonical IR hashing + cache lookup */
    uint64_t llvm_emit_ns;
    uint64_t llvm_opt_ns;
    uint64_t llvm_jit_ns;     /* LLJIT create + symbols + add + lookup */
    uint64_t llvm_codegen_ns; /* AOT target machine emit */
    uint64_t link_ns;         /* AOT linker invocation */
    uint64_t exec_ns;         /* single run execution time */
    uint64_t cache_hits;      /* per-function `.o` cache hits */
    uint64_t cache_misses;    /* per-function `.o` cache misses */
    char main_hash[65];       /* 64-hex BLAKE3 digest of `<main>`, or "" */
    bool cache_used;
    bool cache_hit;           /* true iff cache_used && cache_misses == 0 */
} xo_profile_t;

/* Sum of compiler front/middle/back-end durations (excludes exec and link). */
static inline uint64_t xo_profile_compile_ns(const xo_profile_t *p) {
    return p->read_ns + p->lex_ns + p->parse_ns + p->check_ns + p->ir_lower_ns +
           p->ir_region_ns + p->ir_verify_ns + p->hash_ns + p->llvm_emit_ns +
           p->llvm_opt_ns + p->llvm_jit_ns + p->llvm_codegen_ns;
}

#endif
