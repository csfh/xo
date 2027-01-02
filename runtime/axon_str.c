/*
 * runtime/axon_str.c - String ordering, concatenation, slicing, case conversion,
 * repetition, joining, and numeric parsing helpers.
 *
 * All string allocations flow through `axon_region_alloc` or `axon_rc_alloc`,
 * inheriting the runtime memory limit and sanitizer/stats tracking.
 */

#define _GNU_SOURCE

#include "axon_internal.h"

#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#if defined(__SSE2__)
#include <emmintrin.h>
#endif

/*
 * Unsigned byte-wise lexicographic comparison, with the shorter string first
 * when one is a prefix of the other. Matches `axon_str_eq`.
 */
int32_t axon_str_cmp(const char *a, int64_t alen, const char *b, int64_t blen) {
    int64_t n = alen < blen ? alen : blen;
    if (n > 0) {
        int c = memcmp(a, b, (size_t)n);
        if (c != 0) {
            return c < 0 ? -1 : 1;
        }
    }
    if (alen < blen) {
        return -1;
    }
    if (alen > blen) {
        return 1;
    }
    return 0;
}

int64_t axon_find_escape(const char *ptr, int64_t i, int64_t len) {
    /* A byte is 0 in a word if taking 1 from it borrows from the bit above it. */
    static constexpr uint64_t ONES = UINT64_C(0x0101010101010101);
    for (; len - i >= 8; i += 8) {
        uint64_t word = 0;
        memcpy(&word, ptr + i, sizeof word);
        uint64_t quote = word ^ ONES * '"';
        uint64_t slash = word ^ ONES * '\\';
        if ((((quote - ONES) & ~quote) | ((slash - ONES) & ~slash)) & ONES << 7) {
            break;
        }
    }
    while (i < len && ptr[i] != '"' && ptr[i] != '\\') {
        i++;
    }
    return i;
}

static uint64_t checked_cat_len(int64_t alen, int64_t blen) {
    if (alen < 0 || blen < 0 || (uint64_t)alen > (uint64_t)INT64_MAX - (uint64_t)blen) {
        axon_rt_fatal("string concatenation length overflow");
    }
    return (uint64_t)alen + (uint64_t)blen;
}

char *axon_str_cat_region(axon_region_t *r, const char *a, int64_t alen, const char *b,
                          int64_t blen, int64_t *out_len) {
    if (out_len == nullptr) {
        axon_rt_fatal("axon_str_cat_region called with NULL out_len");
    }
    uint64_t total = checked_cat_len(alen, blen);
    *out_len = (int64_t)total;
    if (total == 0) {
        return nullptr;
    }
    char *out = axon_region_alloc(r, total, 1);
    if (alen > 0) {
        memcpy(out, a, (size_t)alen);
    }
    if (blen > 0) {
        memcpy(out + alen, b, (size_t)blen);
    }
    return out;
}

char *axon_str_cat_rc(const char *a, int64_t alen, const char *b, int64_t blen, int64_t *out_len) {
    if (out_len == nullptr) {
        axon_rt_fatal("axon_str_cat_rc called with NULL out_len");
    }
    uint64_t total = checked_cat_len(alen, blen);
    *out_len = (int64_t)total;
    if (total == 0) {
        return nullptr;
    }
    char *out = axon_rc_alloc(total, 1, nullptr);
    if (alen > 0) {
        memcpy(out, a, (size_t)alen);
    }
    if (blen > 0) {
        memcpy(out + alen, b, (size_t)blen);
    }
    return out;
}

static size_t total_len(const axon_text_t *parts, int64_t n) {
    int64_t total = 0;
    for (int64_t i = 0; i < n; i++) {
        total = (int64_t)checked_cat_len(total, parts[i].len);
    }
    return (size_t)total;
}

/* Writes the texts from `out` on. */
static void put_parts(char *out, const axon_text_t *parts, int64_t n) {
    for (int64_t i = 0; i < n; i++) {
        if (parts[i].len > 0) {
            memcpy(out, parts[i].ptr, (size_t)parts[i].len);
            out += parts[i].len;
        }
    }
}

char *axon_str_cat_parts(axon_region_t *r, const axon_text_t *parts, int64_t n, int64_t *out_len) {
    size_t total = total_len(parts, n);
    *out_len = (int64_t)total;
    if (total == 0) {
        return nullptr;
    }
    char *out = r != nullptr ? axon_region_alloc(r, total, 1) : axon_rc_alloc(total, 1, nullptr);
    put_parts(out, parts, n);
    return out;
}

/* From this length on, a string that is added to gets room for more. */
static constexpr int64_t GROWS_FROM = 256;

char *axon_str_append_parts(void *owner, uint8_t takes, const axon_text_t *parts, int64_t n,
                            int64_t *out_len) {
    size_t total = total_len(parts, n);
    size_t len = (size_t)parts[0].len;
    *out_len = (int64_t)total;
    bool grows = owner != nullptr && parts[0].len >= GROWS_FROM;
    if (owner == parts[0].ptr && owner != nullptr && (takes || grows)) {
        char *out = axon_rc_grow(owner, len, total, takes);
        char *end = out != nullptr ? out + len : nullptr;
        for (int64_t i = 1; i < n && out != nullptr; i++) {
            /* In `x.f = x.f + x.f`, this is the first part again, which may have moved. */
            axon_text_t part = {.ptr = parts[i].ptr == parts[0].ptr ? out : parts[i].ptr,
                                .len = parts[i].len};
            put_parts(end, &part, 1);
            end += part.len;
        }
        if (out != nullptr) {
            return out;
        }
    }
    char *out = nullptr;
    if (grows && total - len <= len / 4) {
        /* What was added is small, so this is likely to happen again. */
        out = axon_rc_alloc_growing(total, total + total / 4);
        put_parts(out, parts, n);
    } else {
        out = axon_str_cat_parts(nullptr, parts, n, out_len);
    }
    if (takes) {
        axon_rc_release(owner);
    }
    return out;
}

char *axon_str_append(const char *a, int64_t alen, void *owner, uint8_t takes, const char *b,
                      int64_t blen, int64_t *out_len) {
    const axon_text_t parts[2] = {{.ptr = a, .len = alen}, {.ptr = b, .len = blen}};
    return axon_str_append_parts(owner, takes, parts, 2, out_len);
}

/*
 * Validates a half-open byte slice `[start, end)` on a UTF-8 string.
 * Returns:
 *   0 = ok
 *   1 = out of bounds (`start < 0 || end < start || end > len`)
 *   2 = not a utf-8 boundary (`start` or `end` lands on a 10xxxxxx continuation byte)
 */
int32_t axon_str_slice_check(const char *ptr, int64_t len, int64_t start, int64_t end) {
    if (start < 0 || end < start || end > len) {
        return 1;
    }
    if (start > 0 && start < len && (((uint8_t)ptr[start] & 0xC0u) == 0x80u)) {
        return 2;
    }
    if (end > 0 && end < len && (((uint8_t)ptr[end] & 0xC0u) == 0x80u)) {
        return 2;
    }
    return 0;
}

/* Bytes that are handled together. */
typedef uint8_t block_t [[gnu::vector_size(16)]];

static void fill_case(char *dst, const char *src, int64_t len, uint8_t to_upper) {
    /* Upper and lower case letters differ in one bit. */
    static constexpr uint8_t CASE_BIT = 'a' ^ 'A';
    uint8_t first = to_upper != 0 ? 'a' : 'A';
    int64_t i = 0;
    for (; len - i >= (int64_t)sizeof(block_t); i += (int64_t)sizeof(block_t)) {
        block_t c;
        memcpy(&c, src + i, sizeof c);
        c ^= (block_t)((block_t)(c - first) < 26) & CASE_BIT;
        memcpy(dst + i, &c, sizeof c);
    }
    for (; i < len; i++) {
        uint8_t c = (uint8_t)src[i];
        dst[i] = (char)((uint8_t)(c - first) < 26 ? c ^ CASE_BIT : c);
    }
}

#if defined(__SSE2__)
/* The 16 bytes at `at`, of which only the first `n` count if there are fewer. The others are read
 * too if they are on the same page, where that can do no harm. */
[[gnu::no_sanitize_address]] static inline __m128i load_block(const char *at, int64_t n) {
    static constexpr uintptr_t PAGE = 4096;
    if (n >= 16 || ((uintptr_t)at & (PAGE - 1)) <= PAGE - 16) {
        return _mm_loadu_si128((const __m128i *)(const void *)at);
    }
    char block[16] = {0};
    memcpy(block, at, (size_t)n);
    return _mm_loadu_si128((const __m128i *)(const void *)block);
}
#endif

/* Finds one text in another again and again. */
typedef struct {
    const char *ptr;
    int64_t len;
    const char *what; /* at least one byte */
    int64_t what_len;
    int64_t at;    /* where to look next */
    int64_t free;  /* where the last one that was found ends */
    uint32_t mask; /* where else in the 16 bytes before `at` its first and last byte are */
    int64_t wasted; /* how much was compared for nothing */
} finder_t;

/* Where the next one is that does not overlap the last one, or -1. */
static inline int64_t next_hit(finder_t *f) {
#if defined(__SSE2__)
    /* Places where the first and the last byte are right are nearly always right. */
    int64_t to_last = f->what_len - 1;
    const __m128i first = _mm_set1_epi8(f->what[0]);
    const __m128i last = _mm_set1_epi8(f->what[to_last]);
    for (;;) {
        while (f->mask == 0) {
            int64_t left = f->len - to_last - f->at;
            if (left <= 0) {
                return -1;
            }
            const char *at = f->ptr + f->at;
            __m128i is_first = _mm_cmpeq_epi8(load_block(at, left), first);
            __m128i is_last = _mm_cmpeq_epi8(load_block(at + to_last, left), last);
            uint32_t valid = left < 16 ? (1u << left) - 1 : 0xFFFF;
            f->mask = (uint32_t)_mm_movemask_epi8(_mm_and_si128(is_first, is_last)) & valid;
            f->at += 16;
        }
        int64_t hit = f->at - 16 + __builtin_ctz(f->mask);
        f->mask &= f->mask - 1;
        if (hit < f->free) {
            continue;
        }
        if (f->what_len <= 2 || memcmp(f->ptr + hit, f->what, (size_t)f->what_len) == 0) {
            f->free = hit + f->what_len;
            return hit;
        }
        f->wasted += f->what_len;
        if (f->wasted > 4 * hit + 4096) {
            break; /* memmem() is never this slow, whatever the texts are */
        }
    }
#endif
    const char *next = memmem(f->ptr + f->free, (size_t)(f->len - f->free), f->what,
                              (size_t)f->what_len);
    if (next == nullptr) {
        f->at = f->len;
        f->mask = 0;
        return -1;
    }
    f->free = next - f->ptr + f->what_len;
    /* The next search ends up here again. */
    f->at = f->free;
    f->mask = 0;
    return next - f->ptr;
}

/* Offset of the first `needle` at or after `from`, or -1. */
int64_t axon_str_find(const char *ptr, int64_t len, const char *needle, int64_t needle_len,
                      int64_t from) {
    from = from < 0 ? 0 : from;
    if (from > len || needle_len > len - from) {
        return -1;
    }
    if (needle_len == 0) {
        return from;
    }
    finder_t f = {.ptr = ptr, .len = len, .what = needle, .what_len = needle_len, .at = from,
                  .free = from};
    return next_hit(&f);
}

axon_list_t *axon_str_split(const char *ptr, int64_t len, void *owner, const char *sep,
                            int64_t sep_len, void (*drop_fn)(void *payload)) {
    axon_list_t *list = axon_list_new_rc(8, sizeof(axon_str_t), alignof(axon_str_t), drop_fn);
    bool copied = owner == nullptr && len > 0;
    if (copied) {
        /* The parts may be kept for longer than the text. */
        axon_str_t copy = axon_rc_str(ptr, (size_t)len);
        ptr = copy.ptr;
        owner = copy.owner;
    }
    size_t shared = 0;
    int64_t start = 0;
    finder_t f = {.ptr = ptr, .len = len, .what = sep, .what_len = sep_len};
    for (bool more = true; more;) {
        int64_t end = sep_len > 0 ? next_hit(&f) : -1;
        more = end >= 0;
        end = more ? end : len;
        if (list->len == list->cap) {
            axon_list_reserve(list, list->len + 1, sizeof(axon_str_t), alignof(axon_str_t));
        }
        axon_str_t part = {0};
        if (end > start) {
            part = (axon_str_t){.ptr = ptr + start, .len = end - start, .owner = owner};
            shared++;
        }
        ((axon_str_t *)list->data)[list->len++] = part;
        start = end + sep_len;
    }
    if (shared > 0) {
        axon_rc_retain_many(owner, shared);
    }
    if (copied) {
        axon_rc_release(owner);
    }
    return list;
}

void axon_str_replace(const char *ptr, int64_t len, const char *from, int64_t from_len,
                      const char *to, int64_t to_len, axon_str_t *out) {
    finder_t f = {.ptr = ptr, .len = len, .what = from, .what_len = from_len};
    int64_t hit = from_len > 0 ? next_hit(&f) : -1;
    if (hit < 0) {
        *out = axon_rc_str(ptr, (size_t)len);
        return;
    }
    if (from_len == to_len) {
        *out = axon_rc_str(ptr, (size_t)len);
        for (char *at = out->owner; hit >= 0; hit = next_hit(&f)) {
            memcpy(at + hit, to, (size_t)to_len);
        }
        return;
    }
    axon_strbuf_t sb;
    axon_strbuf_init(&sb);
    (void)axon_strbuf_room(&sb, (size_t)len);
    int64_t start = 0;
    for (; hit >= 0; hit = next_hit(&f)) {
        axon_strbuf_bytes(&sb, ptr + start, hit - start);
        axon_strbuf_bytes(&sb, to, to_len);
        start = hit + from_len;
    }
    axon_strbuf_bytes(&sb, ptr + start, len - start);
    int64_t n = 0;
    char *own = axon_strbuf_finish_rc(&sb, &n);
    *out = (axon_str_t){.ptr = own, .len = n, .owner = own};
}

char *axon_str_case_region(axon_region_t *r, const char *ptr, int64_t len, uint8_t to_upper) {
    if (len <= 0) {
        return nullptr;
    }
    char *out = axon_region_alloc(r, (uint64_t)len, 1);
    fill_case(out, ptr, len, to_upper);
    return out;
}

char *axon_str_case_rc(const char *ptr, int64_t len, uint8_t to_upper) {
    if (len <= 0) {
        return nullptr;
    }
    char *out = axon_rc_alloc((uint64_t)len, 1, nullptr);
    fill_case(out, ptr, len, to_upper);
    return out;
}

static void fill_repeat(char *out, const char *ptr, uint64_t len, uint64_t total) {
    memcpy(out, ptr, (size_t)len);
    uint64_t filled = len;
    while (filled < total) {
        uint64_t chunk = total - filled;
        if (chunk > filled) {
            chunk = filled;
        }
        memcpy(out + filled, out, (size_t)chunk);
        filled += chunk;
    }
}

char *axon_str_repeat_region(axon_region_t *r, const char *ptr, int64_t len, int64_t n,
                             int64_t *out_len) {
    if (out_len == nullptr) {
        axon_rt_fatal("axon_str_repeat_region called with NULL out_len");
    }
    if (n <= 0 || len <= 0) {
        *out_len = 0;
        return nullptr;
    }
    if ((uint64_t)len > (uint64_t)INT64_MAX / (uint64_t)n) {
        axon_rt_fatal("string repeat length overflow");
    }
    uint64_t total = (uint64_t)len * (uint64_t)n;
    char *out = axon_region_alloc(r, total, 1);
    fill_repeat(out, ptr, (uint64_t)len, total);
    *out_len = (int64_t)total;
    return out;
}

char *axon_str_repeat_rc(const char *ptr, int64_t len, int64_t n, int64_t *out_len) {
    if (out_len == nullptr) {
        axon_rt_fatal("axon_str_repeat_rc called with NULL out_len");
    }
    if (n <= 0 || len <= 0) {
        *out_len = 0;
        return nullptr;
    }
    if ((uint64_t)len > (uint64_t)INT64_MAX / (uint64_t)n) {
        axon_rt_fatal("string repeat length overflow");
    }
    uint64_t total = (uint64_t)len * (uint64_t)n;
    char *out = axon_rc_alloc(total, 1, nullptr);
    fill_repeat(out, ptr, (uint64_t)len, total);
    *out_len = (int64_t)total;
    return out;
}

static uint64_t join_total_len(const axon_list_t *parts, int64_t sep_len) {
    if (parts == nullptr || parts->len <= 0) {
        return 0;
    }
    const axon_str_t *items = (const axon_str_t *)parts->data;
    uint64_t total = 0;
    for (int64_t i = 0; i < parts->len; i++) {
        int64_t plen = items[i].len;
        if (plen < 0 || (uint64_t)plen > (uint64_t)INT64_MAX - total) {
            axon_rt_fatal("string join length overflow");
        }
        total += (uint64_t)plen;
        if (i + 1 < parts->len && sep_len > 0) {
            if ((uint64_t)sep_len > (uint64_t)INT64_MAX - total) {
                axon_rt_fatal("string join length overflow");
            }
            total += (uint64_t)sep_len;
        }
    }
    return total;
}

static void fill_join(char *out, const axon_list_t *parts, const char *sep, int64_t sep_len) {
    const axon_str_t *items = (const axon_str_t *)parts->data;
    size_t pos = 0;
    for (int64_t i = 0; i < parts->len; i++) {
        if (items[i].len > 0) {
            memcpy(out + pos, items[i].ptr, (size_t)items[i].len);
            pos += (size_t)items[i].len;
        }
        if (i + 1 < parts->len && sep_len > 0) {
            memcpy(out + pos, sep, (size_t)sep_len);
            pos += (size_t)sep_len;
        }
    }
}

char *axon_str_join_region(axon_region_t *r, const axon_list_t *parts, const char *sep,
                           int64_t sep_len, int64_t *out_len) {
    if (out_len == nullptr) {
        axon_rt_fatal("axon_str_join_region called with NULL out_len");
    }
    uint64_t total = join_total_len(parts, sep_len);
    *out_len = (int64_t)total;
    if (total == 0) {
        return nullptr;
    }
    char *out = axon_region_alloc(r, total, 1);
    fill_join(out, parts, sep, sep_len);
    return out;
}

char *axon_str_join_rc(const axon_list_t *parts, const char *sep, int64_t sep_len,
                       int64_t *out_len) {
    if (out_len == nullptr) {
        axon_rt_fatal("axon_str_join_rc called with NULL out_len");
    }
    uint64_t total = join_total_len(parts, sep_len);
    *out_len = (int64_t)total;
    if (total == 0) {
        return nullptr;
    }
    char *out = axon_rc_alloc(total, 1, nullptr);
    fill_join(out, parts, sep, sep_len);
    return out;
}

static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "digits_of() needs little endian");

/* Eight bytes at any address. A plain load, where a call of memcpy would be checked by ASan. */
typedef uint64_t unaligned_u64_t [[gnu::aligned(1), gnu::may_alias]];

/* The `n` bytes at `at`, 1 to 8, behind as many zeros as it takes for eight digits. Bytes after them
 * are read too if they are on the same page, where that can do no harm. */
[[gnu::no_sanitize_address]] static inline uint64_t load_digits(const char *at, int64_t n) {
    static constexpr uintptr_t PAGE = 4096;
    static constexpr uint64_t ZEROS = UINT64_C(0x3030303030303030);
    uint64_t text = 0;
    if (n == 8) {
        return *(const unaligned_u64_t *)at;
    }
    if (((uintptr_t)at & (PAGE - 1)) <= PAGE - 8) {
        text = *(const unaligned_u64_t *)at;
    } else {
        memcpy(&text, at, (size_t)n);
    }
    return text << (64 - 8 * n) | ZEROS >> (8 * n);
}

/* The number that eight digits make. Clears `ok` when they are not all digits. */
static inline uint64_t digits_of(uint64_t text, bool *ok) {
    static constexpr uint64_t HIGH = UINT64_C(0xF0F0F0F0F0F0F0F0);
    uint64_t above = (text + UINT64_C(0x0606060606060606)) & HIGH;
    *ok = *ok && ((text & HIGH) | above >> 4) == UINT64_C(0x3333333333333333);
    text = (text & ~HIGH) * 2561 >> 8;                                /* pairs */
    text = (text & UINT64_C(0x00FF00FF00FF00FF)) * 6553601 >> 16;     /* fours */
    return (text & UINT64_C(0x0000FFFF0000FFFF)) * 42949672960001 >> 32;
}

/*
 * Strict whole-string base-10 signed 64-bit integer parser.
 * Rejects empty strings, whitespace, non-digits, and signed 64-bit overflow.
 */
bool axon_str_parse_int(const char *ptr, int64_t len, int64_t *out) {
    if (out == nullptr || ptr == nullptr || len <= 0) {
        return false;
    }
    int64_t i = 0;
    bool neg = false;
    if (ptr[0] == '-') {
        neg = true;
        i = 1;
    } else if (ptr[0] == '+') {
        i = 1;
    }
    if (i >= len) {
        return false;
    }
    int64_t n = len - i;
    if (n <= 16) {
        bool ok = true;
        uint64_t val = digits_of(load_digits(ptr + len - (n < 8 ? n : 8), n < 8 ? n : 8), &ok);
        if (n > 8) {
            val += digits_of(load_digits(ptr + i, n - 8), &ok) * 100'000'000;
        }
        *out = neg ? -(int64_t)val : (int64_t)val;
        return ok;
    }
    uint64_t limit = neg ? ((uint64_t)INT64_MAX + 1u) : (uint64_t)INT64_MAX;
    uint64_t acc = 0;
    /* As many digits as always fit. */
    for (int64_t safe = len - i < 18 ? len : i + 18; i < safe; i++) {
        uint32_t d = (uint32_t)(unsigned char)ptr[i] - '0';
        if (d > 9) {
            return false;
        }
        acc = acc * 10u + d;
    }
    for (; i < len; i++) {
        unsigned char c = (unsigned char)ptr[i];
        if (c < '0' || c > '9') {
            return false;
        }
        uint64_t d = (uint64_t)(c - '0');
        if (acc > (limit - d) / 10u) {
            return false;
        }
        acc = acc * 10u + d;
    }
    if (neg) {
        if (acc == (uint64_t)INT64_MAX + 1u) {
            *out = INT64_MIN;
        } else {
            *out = -(int64_t)acc;
        }
    } else {
        *out = (int64_t)acc;
    }
    return true;
}

/*
 * Strict whole-string decimal floating-point parser.
 * Rejects empty strings, leading/trailing whitespace, hex floats, and non-finite
 * literals ("inf", "nan") or overflow to infinity.
 */
bool axon_str_parse_float(const char *ptr, int64_t len, double *out) {
    if (out == nullptr || ptr == nullptr || len <= 0) {
        return false;
    }
    int64_t i = 0;
    if (ptr[i] == '+' || ptr[i] == '-') {
        i++;
    }
    /* The digits as one number, if they fit, and how many of them are behind the point. */
    uint64_t digits = 0;
    int64_t behind = 0;
    int64_t start = i;
    for (; i < len && ptr[i] >= '0' && ptr[i] <= '9'; i++) {
        digits = digits * 10 + (uint64_t)(ptr[i] - '0');
    }
    int64_t count = i - start;
    if (i < len && ptr[i] == '.') {
        start = ++i;
        for (; i < len && ptr[i] >= '0' && ptr[i] <= '9'; i++) {
            digits = digits * 10 + (uint64_t)(ptr[i] - '0');
        }
        behind = i - start;
        count += behind;
    }
    if (count == 0) {
        return false;
    }
    if (count > 19) {
        /* Zeros in front do not count. */
        for (const char *at = ptr; (*at < '1' || *at > '9') && at < ptr + i; at++) {
            count -= *at == '0';
        }
    }
    bool has_power = i < len && (ptr[i] == 'e' || ptr[i] == 'E');
    int64_t power = 0;
    if (has_power) {
        i++;
        bool down = i < len && ptr[i] == '-';
        if (i < len && (ptr[i] == '+' || ptr[i] == '-')) {
            i++;
        }
        start = i;
        for (; i < len && ptr[i] >= '0' && ptr[i] <= '9'; i++) {
            power = power < 100000 ? power * 10 + (ptr[i] - '0') : power;
        }
        if (i == start) {
            return false;
        }
        power = down ? -power : power;
    }
    if (i != len) {
        return false;
    }
    power -= behind;
    if (count <= 19 && power > -400 && power < 400 && axon_num_read(digits, (int)power, out)) {
        *out = ptr[0] == '-' ? -*out : *out;
        return true;
    }
    char stack_buf[128];
    char *buf = stack_buf;
    if ((size_t)len >= sizeof stack_buf) {
        buf = malloc((size_t)len + 1);
        if (buf == nullptr) {
            return false;
        }
    }
    memcpy(buf, ptr, (size_t)len);
    buf[len] = '\0';
    errno = 0;
    char *end = nullptr;
    double val = strtod(buf, &end);
    bool ok = (end == buf + len) && isfinite(val) && !(errno == ERANGE && fabs(val) >= HUGE_VAL);
    if (buf != stack_buf) {
        free(buf);
    }
    if (!ok) {
        return false;
    }
    *out = val;
    return true;
}
