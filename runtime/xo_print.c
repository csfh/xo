/*
 * runtime/xo_print.c - Value printing helpers and byte-wise string equality.
 */

#include "xo_internal.h"

#include <float.h>
#include <inttypes.h>
#include <pthread.h>
#include <string.h>

/* Serializes concurrent `print` lines across tasks so output lines never interleave. */
static pthread_mutex_t xo_print_mu = PTHREAD_MUTEX_INITIALIZER;

void xo_print_lock(void) {
    pthread_mutex_lock(&xo_print_mu);
}

void xo_print_unlock(void) {
    pthread_mutex_unlock(&xo_print_mu);
}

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

void xo_write_str(const char *s) {
    if (s != nullptr) {
        fputs(s, xo_out());
    }
}

void xo_write_bytes(const char *ptr, int64_t len) {
    if (ptr != nullptr && len > 0) {
        fwrite(ptr, 1, (size_t)len, xo_out());
    }
}

void xo_write_str_quoted(const char *ptr, int64_t len) {
    fputc('"', xo_out());
    if (ptr != nullptr && len > 0) {
        for (int64_t i = 0; i < len; i++) {
            unsigned char c = (unsigned char)ptr[i];
            if (c == '"' || c == '\\') {
                fputc('\\', xo_out());
            }
            fputc((int)c, xo_out());
        }
    }
    fputc('"', xo_out());
}

static void write_prefixed_escaped(char prefix, const char *ptr, int64_t len) {
    fputc(prefix, xo_out());
    fputc('"', xo_out());
    if (ptr != nullptr && len > 0) {
        for (int64_t i = 0; i < len; i++) {
            unsigned char c = (unsigned char)ptr[i];
            if (c == '"' || c == '\\') {
                fputc('\\', xo_out());
                fputc((int)c, xo_out());
            } else if (c < 0x20 || c > 0x7e) {
                fprintf(xo_out(), "\\x%02x", (unsigned int)c);
            } else {
                fputc((int)c, xo_out());
            }
        }
    }
    fputc('"', xo_out());
}

void xo_write_bytes_lit(const char *ptr, int64_t len) {
    write_prefixed_escaped('b', ptr, len);
}

void xo_write_locator_lit(const char *ptr, int64_t len) {
    write_prefixed_escaped('p', ptr, len);
}

void xo_write_duration(int64_t ns) {
    if (ns == 0) {
        fputs("0s", xo_out());
        return;
    }
    uint64_t mag = 0;
    if (ns < 0) {
        fputc('-', xo_out());
        mag = (uint64_t)(-(ns + 1)) + 1u;
    } else {
        mag = (uint64_t)ns;
    }
    if (mag % UINT64_C(3600000000000) == 0) {
        printf("%" PRIu64 "h", mag / UINT64_C(3600000000000));
    } else if (mag % UINT64_C(60000000000) == 0) {
        printf("%" PRIu64 "m", mag / UINT64_C(60000000000));
    } else if (mag % UINT64_C(1000000000) == 0) {
        printf("%" PRIu64 "s", mag / UINT64_C(1000000000));
    } else if (mag % UINT64_C(1000000) == 0) {
        printf("%" PRIu64 "ms", mag / UINT64_C(1000000));
    } else if (mag % UINT64_C(1000) == 0) {
        printf("%" PRIu64 "us", mag / UINT64_C(1000));
    } else {
        printf("%" PRIu64 "ns", mag);
    }
}

void xo_write_i64(int64_t val) {
    printf("%" PRId64, val);
}

void xo_write_ui64(uint64_t val) {
    printf("%" PRIu64, val);
}

void xo_write_f32(float val) {
    printf("%.*g", FLT_DECIMAL_DIG, (double)val);
}

void xo_write_f64(double val) {
    printf("%.*g", DBL_DECIMAL_DIG, val);
}

void xo_write_bool(uint8_t val) {
    fputs((val & 1u) != 0 ? "|" : "_", xo_out());
}

void xo_write_nl(void) {
    fputc('\n', xo_out());
}

void xo_print_i64(int64_t val) {
    xo_print_lock();
    xo_fprint_i64(xo_out(), val);
    xo_print_unlock();
}

void xo_print_ui64(uint64_t val) {
    xo_print_lock();
    xo_fprint_ui64(xo_out(), val);
    xo_print_unlock();
}

void xo_print_f32(float val) {
    xo_print_lock();
    xo_fprint_f32(xo_out(), val);
    xo_print_unlock();
}

void xo_print_f64(double val) {
    xo_print_lock();
    xo_fprint_f64(xo_out(), val);
    xo_print_unlock();
}

void xo_print_bool(uint8_t val) {
    xo_print_lock();
    xo_fprint_bool(xo_out(), val);
    xo_print_unlock();
}

void xo_print_bytes(const char *ptr, int64_t len) {
    xo_print_lock();
    xo_write_bytes(ptr, len);
    xo_write_nl();
    xo_print_unlock();
}

void xo_print_bytes_lit(const char *ptr, int64_t len) {
    xo_print_lock();
    xo_write_bytes_lit(ptr, len);
    xo_write_nl();
    xo_print_unlock();
}

void xo_print_locator_lit(const char *ptr, int64_t len) {
    xo_print_lock();
    xo_write_locator_lit(ptr, len);
    xo_write_nl();
    xo_print_unlock();
}

void xo_print_duration(int64_t ns) {
    xo_print_lock();
    xo_write_duration(ns);
    xo_write_nl();
    xo_print_unlock();
}

bool xo_str_eq(const char *a, int64_t alen, const char *b, int64_t blen) {
    if (alen != blen) {
        return false;
    }
    if (alen <= 0) {
        return true;
    }
    if (a == nullptr || b == nullptr) {
        return false;
    }
    return memcmp(a, b, (size_t)alen) == 0;
}

