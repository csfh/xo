/*
 * runtime/xo_strbuf.c - Growable scratch string builder for interpolation.
 */

#include "xo_internal.h"

#include <float.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

static void xo_strbuf_reserve(xo_strbuf_t *sb, size_t extra) {
    if (extra > SIZE_MAX - sb->len) {
        xo_rt_fatal("string buffer size overflow");
    }
    size_t need = sb->len + extra;
    if (need <= sb->cap) {
        return;
    }
    size_t new_cap = sb->cap > 0 ? sb->cap : 64;
    while (new_cap < need) {
        if (new_cap > SIZE_MAX / 2) {
            new_cap = need;
            break;
        }
        new_cap *= 2;
    }
    size_t old_cap = sb->cap;
    xo_rt_mem_resize(old_cap, new_cap);
    char *grown = xo_heap_resize(sb->data, old_cap, new_cap);
    if (grown == nullptr) {
        xo_rt_mem_resize(new_cap, old_cap);
        xo_rt_fatal("out of memory growing string buffer");
    }
    sb->data = grown;
    sb->cap = new_cap;
}

static void strbuf_release_buf(xo_strbuf_t *sb) {
    size_t old_cap = sb->cap;
    xo_heap_free(sb->data, old_cap);
    sb->data = nullptr;
    sb->len = 0;
    sb->cap = 0;
    if (old_cap > 0) {
        xo_rt_mem_release(old_cap);
    }
}

void xo_strbuf_init(xo_strbuf_t *sb) {
    if (sb == nullptr) {
        xo_rt_fatal("xo_strbuf_init called with NULL buffer");
    }
    sb->data = nullptr;
    sb->len = 0;
    sb->cap = 0;
}

void xo_strbuf_bytes(xo_strbuf_t *sb, const char *ptr, int64_t len) {
    if (sb == nullptr || ptr == nullptr || len <= 0) {
        return;
    }
    size_t n = (size_t)len;
    xo_strbuf_reserve(sb, n);
    memcpy(sb->data + sb->len, ptr, n);
    sb->len += n;
}

void xo_strbuf_str(xo_strbuf_t *sb, const char *s) {
    if (sb == nullptr || s == nullptr) {
        return;
    }
    size_t n = strlen(s);
    if (n > 0) {
        xo_strbuf_reserve(sb, n);
        memcpy(sb->data + sb->len, s, n);
        sb->len += n;
    }
}

void xo_strbuf_str_quoted(xo_strbuf_t *sb, const char *ptr, int64_t len) {
    if (sb == nullptr) {
        return;
    }
    xo_strbuf_bytes(sb, "\"", 1);
    if (ptr != nullptr && len > 0) {
        for (int64_t i = 0; i < len; i++) {
            unsigned char c = (unsigned char)ptr[i];
            if (c == '"' || c == '\\') {
                xo_strbuf_bytes(sb, "\\", 1);
            }
            char ch = (char)c;
            xo_strbuf_bytes(sb, &ch, 1);
        }
    }
    xo_strbuf_bytes(sb, "\"", 1);
}

static void strbuf_prefixed_escaped(xo_strbuf_t *sb, char prefix, const char *ptr, int64_t len) {
    if (sb == nullptr) {
        return;
    }
    char head[2] = {prefix, '"'};
    xo_strbuf_bytes(sb, head, 2);
    if (ptr != nullptr && len > 0) {
        for (int64_t i = 0; i < len; i++) {
            unsigned char c = (unsigned char)ptr[i];
            if (c == '"' || c == '\\') {
                char esc[2] = {'\\', (char)c};
                xo_strbuf_bytes(sb, esc, 2);
            } else if (c < 0x20 || c > 0x7e) {
                char hex[5];
                snprintf(hex, sizeof hex, "\\x%02x", (unsigned int)c);
                xo_strbuf_bytes(sb, hex, 4);
            } else {
                char ch = (char)c;
                xo_strbuf_bytes(sb, &ch, 1);
            }
        }
    }
    xo_strbuf_bytes(sb, "\"", 1);
}

void xo_strbuf_bytes_lit(xo_strbuf_t *sb, const char *ptr, int64_t len) {
    strbuf_prefixed_escaped(sb, 'b', ptr, len);
}

void xo_strbuf_locator_lit(xo_strbuf_t *sb, const char *ptr, int64_t len) {
    strbuf_prefixed_escaped(sb, 'p', ptr, len);
}

void xo_strbuf_duration(xo_strbuf_t *sb, int64_t ns) {
    if (sb == nullptr) {
        return;
    }
    if (ns == 0) {
        xo_strbuf_bytes(sb, "0s", 2);
        return;
    }
    char buf[48];
    uint64_t mag = 0;
    const char *sign = "";
    if (ns < 0) {
        sign = "-";
        mag = (uint64_t)(-(ns + 1)) + 1u;
    } else {
        mag = (uint64_t)ns;
    }
    int n = 0;
    if (mag % UINT64_C(3600000000000) == 0) {
        n = snprintf(buf, sizeof buf, "%s%" PRIu64 "h", sign, mag / UINT64_C(3600000000000));
    } else if (mag % UINT64_C(60000000000) == 0) {
        n = snprintf(buf, sizeof buf, "%s%" PRIu64 "m", sign, mag / UINT64_C(60000000000));
    } else if (mag % UINT64_C(1000000000) == 0) {
        n = snprintf(buf, sizeof buf, "%s%" PRIu64 "s", sign, mag / UINT64_C(1000000000));
    } else if (mag % UINT64_C(1000000) == 0) {
        n = snprintf(buf, sizeof buf, "%s%" PRIu64 "ms", sign, mag / UINT64_C(1000000));
    } else if (mag % UINT64_C(1000) == 0) {
        n = snprintf(buf, sizeof buf, "%s%" PRIu64 "us", sign, mag / UINT64_C(1000));
    } else {
        n = snprintf(buf, sizeof buf, "%s%" PRIu64 "ns", sign, mag);
    }
    if (n > 0) {
        xo_strbuf_bytes(sb, buf, n);
    }
}

void xo_strbuf_i64(xo_strbuf_t *sb, int64_t val) {
    if (val < 0) {
        xo_strbuf_bytes(sb, "-", 1);
    }
    xo_strbuf_ui64(sb, val < 0 ? -(uint64_t)val : (uint64_t)val);
}

void xo_strbuf_ui64(xo_strbuf_t *sb, uint64_t val) {
    char buf[20];
    char *at = buf + sizeof buf;
    do {
        *--at = (char)('0' + val % 10);
        val /= 10;
    } while (val > 0);
    xo_strbuf_bytes(sb, at, buf + sizeof buf - at);
}

void xo_strbuf_f32(xo_strbuf_t *sb, float val) {
    char buf[64];
    int n = snprintf(buf, sizeof buf, "%.*g", FLT_DECIMAL_DIG, (double)val);
    if (n > 0) {
        xo_strbuf_bytes(sb, buf, n);
    }
}

void xo_strbuf_f64(xo_strbuf_t *sb, double val) {
    char buf[64];
    int n = snprintf(buf, sizeof buf, "%.*g", DBL_DECIMAL_DIG, val);
    if (n > 0) {
        xo_strbuf_bytes(sb, buf, n);
    }
}

void xo_strbuf_bool(xo_strbuf_t *sb, uint8_t val) {
    xo_strbuf_bytes(sb, (val & 1u) != 0 ? "|" : "_", 1);
}

char *xo_strbuf_finish_region(xo_strbuf_t *sb, xo_region_t *r, int64_t *out_len) {
    if (sb == nullptr || out_len == nullptr) {
        xo_rt_fatal("invalid arguments to xo_strbuf_finish_region");
    }
    if (sb->len == 0) {
        strbuf_release_buf(sb);
        *out_len = 0;
        return nullptr;
    }
    size_t len = sb->len;
    char *out = xo_region_alloc(r, len, 1);
    memcpy(out, sb->data, len);
    strbuf_release_buf(sb);
    *out_len = (int64_t)len;
    return out;
}

char *xo_strbuf_finish_rc(xo_strbuf_t *sb, int64_t *out_len) {
    if (sb == nullptr || out_len == nullptr) {
        xo_rt_fatal("invalid arguments to xo_strbuf_finish_rc");
    }
    if (sb->len == 0) {
        strbuf_release_buf(sb);
        *out_len = 0;
        return nullptr;
    }
    size_t len = sb->len;
    char *out = xo_rc_alloc(len, 1, nullptr);
    memcpy(out, sb->data, len);
    strbuf_release_buf(sb);
    *out_len = (int64_t)len;
    return out;
}

void xo_strbuf_eprint_destroy(xo_strbuf_t *sb) {
    if (sb == nullptr) {
        return;
    }
    xo_print_lock();
    fflush(stdout);
    fputs("xo runtime: unhandled error: ", stderr);
    if (sb->data != nullptr && sb->len > 0) {
        (void)fwrite(sb->data, 1, sb->len, stderr);
    }
    fputc('\n', stderr);
    fflush(stderr);
    xo_print_unlock();
    strbuf_release_buf(sb);
}

void xo_strbuf_destroy(xo_strbuf_t *sb) {
    if (sb == nullptr) {
        return;
    }
    strbuf_release_buf(sb);
}
