/*
 * runtime/xo_rt.c - Standalone C23 runtime support for xo.
 */

#include "xo_rt.h"

#include <float.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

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
        fputs(s, stdout);
    }
}

void xo_write_bytes(const char *ptr, int64_t len) {
    if (ptr != nullptr && len > 0) {
        fwrite(ptr, 1, (size_t)len, stdout);
    }
}

void xo_write_str_quoted(const char *ptr, int64_t len) {
    fputc('"', stdout);
    if (ptr != nullptr && len > 0) {
        for (int64_t i = 0; i < len; i++) {
            unsigned char c = (unsigned char)ptr[i];
            if (c == '"' || c == '\\') {
                fputc('\\', stdout);
            }
            fputc((int)c, stdout);
        }
    }
    fputc('"', stdout);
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
    fputs((val & 1u) != 0 ? "|" : "_", stdout);
}

void xo_write_nl(void) {
    fputc('\n', stdout);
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

void xo_print_bytes(const char *ptr, int64_t len) {
    xo_write_bytes(ptr, len);
    xo_write_nl();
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

/* First default region chunk size (including chunk header): 4 KiB. */
static constexpr size_t XO_REGION_INITIAL_CHUNK = 4096;
/* Maximum geometric growth cap for default region chunks: 1 MiB. */
static constexpr size_t XO_REGION_MAX_CHUNK = 1024 * 1024;

struct xo_region_chunk_t {
    xo_region_chunk_t *next;
};

/* Header stored immediately before every refcounted payload. */
typedef struct xo_rc_header_t {
    size_t count;
    void (*drop_fn)(void *payload);
    void *raw_alloc;
} xo_rc_header_t;

[[noreturn]]
static void xo_rt_fatal(const char *msg) {
    fprintf(stderr, "xo runtime: %s\n", msg);
    exit(1);
}

static size_t xo_normalize_align(uint64_t align) {
    if (align == 0) {
        return 1;
    }
    if ((align & (align - 1)) != 0 || align > SIZE_MAX) {
        xo_rt_fatal("allocation alignment must be a power of two");
    }
    return (size_t)align;
}

static uintptr_t xo_align_up(uintptr_t val, size_t align) {
    size_t mask = align - 1;
    if (val > UINTPTR_MAX - mask) {
        xo_rt_fatal("allocation address overflow");
    }
    return (val + mask) & ~mask;
}

static size_t xo_next_chunk_size(size_t current) {
    if (current < XO_REGION_INITIAL_CHUNK) {
        return XO_REGION_INITIAL_CHUNK;
    }
    if (current >= XO_REGION_MAX_CHUNK || current > XO_REGION_MAX_CHUNK / 2) {
        return XO_REGION_MAX_CHUNK;
    }
    return current * 2;
}

void xo_region_init(xo_region_t *r) {
    if (r == nullptr) {
        xo_rt_fatal("xo_region_init called with NULL region");
    }
    r->head = nullptr;
    r->cur = nullptr;
    r->end = nullptr;
    r->next_size = XO_REGION_INITIAL_CHUNK;
}

void *xo_region_alloc(xo_region_t *r, uint64_t size, uint64_t align) {
    if (r == nullptr) {
        xo_rt_fatal("xo_region_alloc called with NULL region");
    }
    size_t a = xo_normalize_align(align);
    if (size == 0) {
        return nullptr;
    }
    if (size > SIZE_MAX) {
        xo_rt_fatal("region allocation size overflow");
    }
    size_t sz = (size_t)size;

    /* Fast path: bump inside the active chunk. */
    if (r->cur != nullptr) {
        uintptr_t p = xo_align_up((uintptr_t)r->cur, a);
        uintptr_t end = (uintptr_t)r->end;
        if (p <= end && sz <= end - p) {
            r->cur = (uint8_t *)(p + sz);
            return (void *)p;
        }
    }

    size_t hdr_size = sizeof(xo_region_chunk_t);
    size_t next_sz = r->next_size >= XO_REGION_INITIAL_CHUNK ? r->next_size
                                                             : XO_REGION_INITIAL_CHUNK;

    /*
     * Check whether the allocation fits in a fresh default chunk even in the
     * worst-case alignment padding scenario.
     */
    size_t usable_default = next_sz > hdr_size ? next_sz - hdr_size : 0;
    bool needs_dedicated = (sz > usable_default) || ((a - 1) > usable_default - sz);

    if (needs_dedicated) {
        if (sz > SIZE_MAX - hdr_size || (a - 1) > SIZE_MAX - hdr_size - sz) {
            xo_rt_fatal("region allocation size overflow");
        }
        size_t total = hdr_size + (a - 1) + sz;
        xo_region_chunk_t *chunk = malloc(total);
        if (chunk == nullptr) {
            xo_rt_fatal("out of memory in region allocation");
        }
        /*
         * Insert dedicated chunks behind the active chunk so bumping keeps
         * using any free space remaining in `r->head`.
         */
        if (r->head != nullptr) {
            chunk->next = r->head->next;
            r->head->next = chunk;
        } else {
            chunk->next = nullptr;
            r->head = chunk;
        }
        uintptr_t base = (uintptr_t)chunk + hdr_size;
        uintptr_t aligned = xo_align_up(base, a);
        return (void *)aligned;
    }

    xo_region_chunk_t *chunk = malloc(next_sz);
    if (chunk == nullptr) {
        xo_rt_fatal("out of memory in region allocation");
    }
    chunk->next = r->head;
    r->head = chunk;
    r->next_size = xo_next_chunk_size(next_sz);

    uint8_t *raw_start = (uint8_t *)chunk + hdr_size;
    uint8_t *raw_end = (uint8_t *)chunk + next_sz;
    uintptr_t aligned = xo_align_up((uintptr_t)raw_start, a);
    r->cur = (uint8_t *)(aligned + sz);
    r->end = raw_end;
    return (void *)aligned;
}

void xo_region_destroy(xo_region_t *r) {
    if (r == nullptr) {
        return;
    }
    xo_region_chunk_t *chunk = r->head;
    while (chunk != nullptr) {
        xo_region_chunk_t *next = chunk->next;
        free(chunk);
        chunk = next;
    }
    r->head = nullptr;
    r->cur = nullptr;
    r->end = nullptr;
    r->next_size = 0;
}

void *xo_rc_alloc(uint64_t size, uint64_t align, void (*drop_fn)(void *payload)) {
    size_t req_align = xo_normalize_align(align);
    size_t hdr_align = alignof(xo_rc_header_t);
    size_t eff_align = req_align > hdr_align ? req_align : hdr_align;
    if (size > SIZE_MAX) {
        xo_rt_fatal("refcount allocation size overflow");
    }
    size_t sz = (size_t)size;
    size_t hdr_size = sizeof(xo_rc_header_t);
    if (sz > SIZE_MAX - hdr_size || (eff_align - 1) > SIZE_MAX - hdr_size - sz) {
        xo_rt_fatal("refcount allocation size overflow");
    }
    size_t total = hdr_size + (eff_align - 1) + sz;
    void *raw = malloc(total);
    if (raw == nullptr) {
        xo_rt_fatal("out of memory in refcount allocation");
    }
    uintptr_t base = (uintptr_t)raw + hdr_size;
    uintptr_t payload = xo_align_up(base, eff_align);
    xo_rc_header_t *hdr = ((xo_rc_header_t *)payload) - 1;
    hdr->count = 1;
    hdr->drop_fn = drop_fn;
    hdr->raw_alloc = raw;
    return (void *)payload;
}

void xo_rc_retain(void *payload) {
    if (payload == nullptr) {
        return;
    }
    xo_rc_header_t *hdr = ((xo_rc_header_t *)payload) - 1;
    if (hdr->count == 0) {
        xo_rt_fatal("xo_rc_retain on released object");
    }
    if (hdr->count == SIZE_MAX) {
        xo_rt_fatal("refcount overflow");
    }
    hdr->count++;
}

void xo_rc_release(void *payload) {
    if (payload == nullptr) {
        return;
    }
    xo_rc_header_t *hdr = ((xo_rc_header_t *)payload) - 1;
    if (hdr->count == 0) {
        xo_rt_fatal("xo_rc_release on already-released object");
    }
    hdr->count--;
    if (hdr->count == 0) {
        void (*drop_fn)(void *) = hdr->drop_fn;
        void *raw = hdr->raw_alloc;
        if (drop_fn != nullptr) {
            drop_fn(payload);
        }
        free(raw);
    }
}
