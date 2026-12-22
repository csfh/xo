/*
 * report.c - Human-readable and JSON printers for profiling and benchmarking.
 */

#include "report.h"

#include <inttypes.h>

static void print_json_str(FILE *out, const char *s) {
    fputc('"', out);
    for (const unsigned char *p = (const unsigned char *)s; p != nullptr && *p != '\0'; p++) {
        switch (*p) {
        case '"': fputs("\\\"", out); break;
        case '\\': fputs("\\\\", out); break;
        case '\b': fputs("\\b", out); break;
        case '\f': fputs("\\f", out); break;
        case '\n': fputs("\\n", out); break;
        case '\r': fputs("\\r", out); break;
        case '\t': fputs("\\t", out); break;
        default:
            if (*p < 0x20) {
                fprintf(out, "\\u%04x", *p);
            } else {
                fputc((int)*p, out);
            }
            break;
        }
    }
    fputc('"', out);
}

static void print_json_compile_ns(FILE *out, const xo_profile_t *p, bool is_build) {
    uint64_t total = xo_profile_compile_ns(p);
    fprintf(out,
            "{\"read\":%" PRIu64 ",\"lex\":%" PRIu64 ",\"parse\":%" PRIu64
            ",\"check\":%" PRIu64 ",\"ir_lower\":%" PRIu64 ",\"ir_region\":%" PRIu64
            ",\"ir_verify\":%" PRIu64 ",\"hash\":%" PRIu64 ",\"llvm_emit\":%" PRIu64
            ",\"llvm_opt\":%" PRIu64,
            p->read_ns, p->lex_ns, p->parse_ns, p->check_ns, p->ir_lower_ns, p->ir_region_ns,
            p->ir_verify_ns, p->hash_ns, p->llvm_emit_ns, p->llvm_opt_ns);
    if (is_build) {
        fprintf(out, ",\"llvm_codegen\":%" PRIu64 ",\"link\":%" PRIu64 ",\"total\":%" PRIu64 "}",
                p->llvm_codegen_ns, p->link_ns, total + p->link_ns);
    } else {
        fprintf(out, ",\"llvm_jit\":%" PRIu64 ",\"total\":%" PRIu64 "}",
                p->llvm_jit_ns, total);
    }
}

static void print_json_alloc(FILE *out, const xo_rt_stats_t *st) {
    fprintf(out,
            "{\"region_inits\":%" PRIu64 ",\"region_allocs\":%" PRIu64
            ",\"region_bytes\":%" PRIu64 ",\"region_chunks\":%" PRIu64
            ",\"rc_allocs\":%" PRIu64 ",\"rc_bytes\":%" PRIu64
            ",\"rc_retains\":%" PRIu64 ",\"rc_releases\":%" PRIu64
            ",\"rc_frees\":%" PRIu64 ",\"peak_bytes\":%" PRIu64 "}",
            st->region_inits, st->region_allocs, st->region_bytes, st->region_chunks,
            st->rc_allocs, st->rc_bytes, st->rc_retains, st->rc_releases, st->rc_frees,
            st->peak_bytes);
}

static void print_alloc_lines(FILE *out, const char *header, const xo_rt_stats_t *st) {
    fprintf(out, "  %s:\n", header);
    fprintf(out, "    region   %" PRIu64 " %s, %" PRIu64 " %s (%" PRIu64 " B), %" PRIu64 " %s\n",
            st->region_inits, st->region_inits == 1 ? "init" : "inits",
            st->region_allocs, st->region_allocs == 1 ? "alloc" : "allocs",
            st->region_bytes,
            st->region_chunks, st->region_chunks == 1 ? "chunk" : "chunks");
    fprintf(out,
            "    rc       %" PRIu64 " %s (%" PRIu64 " B), %" PRIu64 " %s, %" PRIu64 " %s, %" PRIu64 " %s\n",
            st->rc_allocs, st->rc_allocs == 1 ? "alloc" : "allocs",
            st->rc_bytes,
            st->rc_retains, st->rc_retains == 1 ? "retain" : "retains",
            st->rc_releases, st->rc_releases == 1 ? "release" : "releases",
            st->rc_frees, st->rc_frees == 1 ? "free" : "frees");
    fprintf(out, "    peak     %" PRIu64 " B\n", st->peak_bytes);
}

void print_profile_report(FILE *out, const char *path, const xo_profile_t *p,
                                 const xo_rt_stats_t *st, bool is_build, bool json) {
    uint64_t compile_total = xo_profile_compile_ns(p);
    uint64_t total = is_build ? (compile_total + p->link_ns) : (compile_total + p->exec_ns);
    if (json) {
        fprintf(out, "{\"mode\":\"%s\",\"file\":", is_build ? "build-profile" : "run-profile");
        print_json_str(out, path);
        if (p->main_hash[0] != '\0') {
            fputs(",\"hash\":", out);
            print_json_str(out, p->main_hash);
        }
        fputs(",\"compile_ns\":", out);
        print_json_compile_ns(out, p, is_build);
        if (is_build) {
            fprintf(out, ",\"cache_hit\":%s,\"cache_hits\":%" PRIu64
                         ",\"cache_misses\":%" PRIu64
                         ",\"codegen_ns\":%" PRIu64 ",\"link_ns\":%" PRIu64
                         ",\"total_ns\":%" PRIu64 "}\n",
                    p->cache_hit ? "true" : "false", p->cache_hits, p->cache_misses,
                    p->llvm_codegen_ns, p->link_ns, total);
        } else {
            fprintf(out, ",\"cache_hit\":%s,\"cache_hits\":%" PRIu64
                         ",\"cache_misses\":%" PRIu64
                         ",\"exec_ns\":%" PRIu64 ",\"total_ns\":%" PRIu64
                         ",\"alloc\":",
                    p->cache_hit ? "true" : "false", p->cache_hits, p->cache_misses,
                    p->exec_ns, total);
            print_json_alloc(out, st);
            fputs("}\n", out);
        }
        return;
    }

    char b_read[32], b_lex[32], b_parse[32], b_check[32];
    char b_ir[32], b_low[32], b_reg[32], b_ver[32];
    char b_llvm[32], b_opt[32], b_tail[32], b_link[32], b_exec[32], b_tot[32];
    xo_fmt_duration(p->read_ns, b_read, sizeof b_read);
    xo_fmt_duration(p->lex_ns, b_lex, sizeof b_lex);
    xo_fmt_duration(p->parse_ns, b_parse, sizeof b_parse);
    xo_fmt_duration(p->check_ns, b_check, sizeof b_check);
    xo_fmt_duration(p->ir_lower_ns + p->ir_region_ns + p->ir_verify_ns, b_ir, sizeof b_ir);
    xo_fmt_duration(p->ir_lower_ns, b_low, sizeof b_low);
    xo_fmt_duration(p->ir_region_ns, b_reg, sizeof b_reg);
    xo_fmt_duration(p->ir_verify_ns, b_ver, sizeof b_ver);
    xo_fmt_duration(p->llvm_emit_ns, b_llvm, sizeof b_llvm);
    xo_fmt_duration(p->llvm_opt_ns, b_opt, sizeof b_opt);
    xo_fmt_duration(is_build ? p->llvm_codegen_ns : p->llvm_jit_ns, b_tail, sizeof b_tail);
    xo_fmt_duration(p->link_ns, b_link, sizeof b_link);
    xo_fmt_duration(p->exec_ns, b_exec, sizeof b_exec);
    xo_fmt_duration(total, b_tot, sizeof b_tot);

    fprintf(out, "profile: %s\n", path);
    if (p->cache_used) {
        char b_hash[32];
        xo_fmt_duration(p->hash_ns, b_hash, sizeof b_hash);
        fprintf(out, "  cache      %" PRIu64 " hit, %" PRIu64 " miss (%s)\n",
                p->cache_hits, p->cache_misses, b_hash);
    }
    fputs("  compile:\n", out);
    fprintf(out, "    read     %10s\n", b_read);
    fprintf(out, "    lex      %10s\n", b_lex);
    fprintf(out, "    parse    %10s\n", b_parse);
    fprintf(out, "    check    %10s\n", b_check);
    fprintf(out, "    ir       %10s  (lower %s, region %s, verify %s)\n",
            b_ir, b_low, b_reg, b_ver);
    fprintf(out, "    llvm     %10s\n", b_llvm);
    fprintf(out, "    opt      %10s\n", b_opt);
    if (is_build) {
        fprintf(out, "    codegen  %10s\n", b_tail);
        fprintf(out, "  link       %10s\n", b_link);
    } else {
        fprintf(out, "    jit      %10s\n", b_tail);
        fprintf(out, "  exec       %10s\n", b_exec);
    }
    fprintf(out, "  total      %10s\n", b_tot);
    if (!is_build && st != nullptr) {
        print_alloc_lines(out, "alloc", st);
    }
}

void print_bench_report(FILE *out, const char *path, const llvmgen_bench_t *b,
                               const xo_profile_t *p, bool json) {
    double rate = b->total_ns > 0 ? ((double)b->iters * 1e9) / (double)b->total_ns : 0.0;
    if (json) {
        fputs("{\"mode\":\"bench\",\"file\":", out);
        print_json_str(out, path);
        if (p->main_hash[0] != '\0') {
            fputs(",\"hash\":", out);
            print_json_str(out, p->main_hash);
        }
        fprintf(out,
                ",\"iters\":%" PRIu64 ",\"batch\":%" PRIu64 ",\"warmup\":%" PRIu64
                ",\"cache_hit\":%s,\"cache_hits\":%" PRIu64 ",\"cache_misses\":%" PRIu64
                ",\"min_ns\":%" PRIu64 ",\"median_ns\":%" PRIu64 ",\"mean_ns\":%" PRIu64
                ",\"p95_ns\":%" PRIu64 ",\"max_ns\":%" PRIu64 ",\"total_ns\":%" PRIu64
                ",\"runs_per_sec\":%.1f,\"compile_ns\":",
                b->iters, b->batch, b->warmup, p->cache_hit ? "true" : "false",
                p->cache_hits, p->cache_misses,
                b->min_ns, b->p50_ns, b->mean_ns,
                b->p95_ns, b->max_ns, b->total_ns, rate);
        print_json_compile_ns(out, p, false);
        fputs(",\"alloc\":", out);
        print_json_alloc(out, &b->rt_stats);
        fputs("}\n", out);
        return;
    }

    char b_min[32], b_p50[32], b_mean[32], b_p95[32], b_max[32], b_comp[32];
    xo_fmt_duration(b->min_ns, b_min, sizeof b_min);
    xo_fmt_duration(b->p50_ns, b_p50, sizeof b_p50);
    xo_fmt_duration(b->mean_ns, b_mean, sizeof b_mean);
    xo_fmt_duration(b->p95_ns, b_p95, sizeof b_p95);
    xo_fmt_duration(b->max_ns, b_max, sizeof b_max);
    xo_fmt_duration(xo_profile_compile_ns(p), b_comp, sizeof b_comp);

    fprintf(out, "bench: %s (%" PRIu64 " iters, batch %" PRIu64 ", warmup %" PRIu64 ")\n",
            path, b->iters, b->batch, b->warmup);
    fprintf(out, "  min        %10s\n", b_min);
    fprintf(out, "  median     %10s\n", b_p50);
    fprintf(out, "  mean       %10s\n", b_mean);
    fprintf(out, "  p95        %10s\n", b_p95);
    fprintf(out, "  max        %10s\n", b_max);
    if (rate >= 1e6) {
        fprintf(out, "  rate       %9.2fM runs/s\n", rate / 1e6);
    } else if (rate >= 1e3) {
        fprintf(out, "  rate       %9.2fK runs/s\n", rate / 1e3);
    } else {
        fprintf(out, "  rate       %10.1f runs/s\n", rate);
    }
    if (p->cache_used) {
        fprintf(out, "  compile    %10s (total, %" PRIu64 " hit, %" PRIu64 " miss)\n",
                b_comp, p->cache_hits, p->cache_misses);
    } else {
        fprintf(out, "  compile    %10s (total)\n", b_comp);
    }
    print_alloc_lines(out, "alloc (per run)", &b->rt_stats);
}
