/*
 * runtime/regex/finder.c - Finds places that may match by a few bytes every
 * match must hold, much faster than running a program over all of the text.
 */

#include "regex.h"

#include <string.h>

#if defined(__x86_64__)
#include <immintrin.h>
#endif

/* ---- What a match must hold ---- */

static constexpr uint32_t MAX_LEN = 32;

/* What is known about the matches of a node. */
typedef struct info_t {
    rx_seqs_t prefix; /* they start with one of these, or are one when exact */
    rx_seqs_t suffix; /* they end with one of these */
    rx_seqs_t inner;  /* they hold one of these; none when not known */
} info_t;

/* The empty sequence alone: when exact, nothing is read, else nothing known. */
static rx_seqs_t blank(xo_region_t *mem, bool exact) {
    rx_seq_t *seq = RX_NEW(mem, rx_seq_t, 1);
    *seq = (rx_seq_t){0};
    return (rx_seqs_t){.items = seq, .len = 1, .exact = exact};
}

static uint32_t shortest(const rx_seqs_t *s) {
    uint32_t n = s->len == 0 ? 0 : UINT32_MAX;
    for (uint32_t i = 0; i < s->len; i++) {
        n = s->items[i].len < n ? s->items[i].len : n;
    }
    return n;
}

/* About how many of 1024 bytes of text or code are in a set. */
static uint32_t share_of(const rx_bytes_t *set) {
    static const char common[] = "bvkwyg0,.=/1x\"()_-fpmhcdluosirnat\ne ";
    uint32_t share = 0;
    for (uint32_t i = 0; i < 8; i++) {
        for (uint32_t bits = set->bits[i]; bits != 0; bits &= bits - 1) {
            const char *at = memchr(common, (int)i * 32 + __builtin_ctz(bits), sizeof common - 1);
            uint32_t rank = at != nullptr ? (uint32_t)(at - common) + 1 : 0;
            share += 1 + rank * rank / 13;
        }
    }
    return share < 1024 ? share : 1024;
}

/* What finding `width` bytes of each sequence from `at` on costs: the share of
 * places where they are found, in 1 / 2^30. */
static uint64_t cost_at(const rx_seqs_t *s, uint32_t at, uint32_t width) {
    uint64_t sum = 0;
    for (uint32_t i = 0; i < s->len; i++) {
        uint64_t cost = 1;
        for (uint32_t k = 0; k < 3; k++) {
            cost *= k < width ? share_of(&s->items[i].items[at + k]) : 1024;
        }
        sum += cost;
    }
    return sum;
}

/* The place of the rarest up to three bytes. */
static uint32_t rarest(const rx_seqs_t *s, uint64_t *cost) {
    uint32_t n = shortest(s);
    uint32_t width = n < 3 ? n : 3;
    uint32_t best = 0;
    *cost = UINT64_MAX;
    for (uint32_t at = 0; n > 0 && at + width <= n; at++) {
        uint64_t here = cost_at(s, at, width);
        if (here < *cost) {
            *cost = here;
            best = at;
        }
    }
    return best;
}

/* Keeps the sequences that are rarer. */
static void offer(rx_seqs_t *best, rx_seqs_t s) {
    uint64_t old;
    uint64_t new;
    (void)rarest(best, &old);
    (void)rarest(&s, &new);
    if (new < old) {
        *best = s;
    }
}

static rx_seqs_t join(xo_region_t *mem, const rx_seqs_t *a, const rx_seqs_t *b) {
    rx_seqs_t out = {.items = RX_NEW(mem, rx_seq_t, a->len + b->len),
                     .len = a->len + b->len,
                     .exact = a->exact && b->exact};
    memcpy(out.items, a->items, a->len * sizeof *out.items);
    memcpy(out.items + a->len, b->items, b->len * sizeof *out.items);
    return out;
}

/* Extends `a` to every sequence of `a` followed by every one of `b`; false when
 * that is not possible, or too many. */
static bool append(xo_region_t *mem, rx_seqs_t *a, const rx_seqs_t *b) {
    if (!a->exact || a->len * b->len > RX_MAX_SEQS) {
        return false;
    }
    for (uint32_t i = 0; i < a->len; i++) {
        if (a->items[i].len > MAX_LEN) {
            return false;
        }
    }
    rx_seqs_t out = {.items = RX_NEW(mem, rx_seq_t, a->len * b->len), .exact = b->exact};
    for (uint32_t i = 0; i < a->len * b->len; i++) {
        rx_seq_t x = a->items[i / b->len];
        rx_seq_t y = b->items[i % b->len];
        rx_bytes_t *items = RX_NEW(mem, rx_bytes_t, x.len + y.len + 1);
        if (x.len > 0) {
            memcpy(items, x.items, x.len * sizeof *items);
        }
        if (y.len > 0) {
            memcpy(items + x.len, y.items, y.len * sizeof *items);
        }
        out.items[out.len++] = (rx_seq_t){.items = items, .len = x.len + y.len};
    }
    *a = out;
    return true;
}

static void add_range(rx_bytes_t *set, rx_range_t r) {
    for (uint32_t b = r.lo; b <= r.hi; b++) {
        set->bits[b >> 5] |= 1u << (b & 31);
    }
}

/* A sequence for each length and leading bytes that a set's characters have. */
static rx_seqs_t of_set(xo_region_t *mem, const rx_node_t *n) {
    static constexpr uint32_t MAX_KINDS = 8;
    if (n->set.len == 0) {
        return blank(mem, false);
    }
    rx_encodings_t all = {.len = n->set.len};
    if (!n->bytes) {
        all = rx_encodings(mem, &n->set);
    }
    rx_seqs_t out = {.items = RX_NEW(mem, rx_seq_t, MAX_KINDS), .exact = true};
    const rx_encoded_t *last = nullptr;
    rx_bytes_t *items = nullptr;
    for (uint32_t i = 0; i < all.len; i++) {
        rx_encoded_t byte = {.len = 1, .bytes = {n->set.items[n->bytes ? i : 0]}};
        const rx_encoded_t *e = n->bytes ? &byte : &all.items[i];
        bool same = last != nullptr && last->len == e->len &&
                    memcmp(last->bytes, e->bytes, (e->len - 1) * sizeof *e->bytes) == 0;
        if (!same && !(n->bytes && i > 0)) {
            if (out.len == MAX_KINDS) {
                return blank(mem, false);
            }
            items = RX_NEW(mem, rx_bytes_t, e->len);
            memset(items, 0, e->len * sizeof *items);
            out.items[out.len++] = (rx_seq_t){.items = items, .len = e->len};
        }
        for (uint32_t k = 0; k < e->len; k++) {
            add_range(&items[k], e->bytes[k]);
        }
        last = n->bytes ? nullptr : e;
    }
    return out;
}

static info_t examine(xo_region_t *mem, const rx_node_t *n);

static info_t examine_cat(xo_region_t *mem, const rx_node_t *n) {
    info_t out = {0};
    /* Goes on from node to node until one is not known in full. */
    rx_seqs_t run = blank(mem, true);
    bool at_start = true;
    for (uint32_t i = 0; i < n->nkids; i++) {
        info_t kid = examine(mem, n->kids[i]);
        offer(&out.inner, kid.inner);
        bool appended = append(mem, &run, &kid.prefix);
        if (appended && run.exact) {
            continue;
        }
        offer(&out.inner, run);
        if (at_start) {
            out.prefix = run;
            out.prefix.exact = false;
            at_start = false;
        }
        if (!appended) {
            offer(&out.inner, kid.prefix);
        }
        /* What comes next follows the end of this one. */
        run = !appended && kid.prefix.exact ? kid.prefix : kid.suffix;
    }
    offer(&out.inner, run);
    if (at_start) {
        out.prefix = run;
    }
    out.suffix = run;
    return out;
}

static info_t examine(xo_region_t *mem, const rx_node_t *n) {
    info_t out = {.prefix = blank(mem, false), .suffix = blank(mem, true)};
    switch (n->kind) {
    case RX_SET:
        out.prefix = of_set(mem, n);
        if (out.prefix.exact) {
            out.suffix = out.prefix;
        }
        break;
    case RX_CAT:
        return examine_cat(mem, n);
    case RX_ALT:
        out = examine(mem, n->kids[0]);
        for (uint32_t i = 1; i < n->nkids; i++) {
            info_t kid = examine(mem, n->kids[i]);
            bool fits = out.prefix.len + kid.prefix.len <= RX_MAX_SEQS;
            out.prefix = fits ? join(mem, &out.prefix, &kid.prefix) : blank(mem, false);
            fits = out.inner.len > 0 && kid.inner.len > 0 &&
                   out.inner.len + kid.inner.len <= RX_MAX_SEQS;
            out.inner = fits ? join(mem, &out.inner, &kid.inner) : (rx_seqs_t){0};
        }
        out.suffix = out.prefix.exact ? out.prefix : blank(mem, true);
        break;
    case RX_REPEAT: {
        info_t once = examine(mem, n->kids[0]);
        if (n->min == 0) {
            rx_seqs_t none = blank(mem, true);
            if (n->max == 1 && once.prefix.exact && once.prefix.len < RX_MAX_SEQS) {
                out.prefix = n->greedy ? join(mem, &once.prefix, &none)
                                       : join(mem, &none, &once.prefix);
            }
            return out;
        }
        out = once;
        uint32_t copies = 1;
        while (copies < n->min && append(mem, &out.prefix, &once.prefix)) {
            copies++;
        }
        out.prefix.exact = out.prefix.exact && copies == n->max;
        out.suffix = out.prefix.exact ? out.prefix : once.suffix;
        break;
    }
    case RX_GROUP:
        return examine(mem, n->kids[0]);
    case RX_ATOMIC:
        out = examine(mem, n->kids[0]);
        out.prefix.exact = false;
        break;
    case RX_EMPTY:
    case RX_LOOK:
    case RX_AROUND:
    case RX_KEEP:
        out.prefix = blank(mem, true);
        break;
    case RX_BACKREF:
        break;
    }
    offer(&out.inner, out.prefix);
    return out;
}

void rx_examine(xo_region_t *mem, const rx_ast_t *ast, rx_seqs_t *prefix, rx_seqs_t *inner) {
    info_t info = examine(mem, ast->root);
    *prefix = info.prefix;
    *inner = info.inner;
}

/* ---- Finding it ---- */

/*
 * The bytes at up to three neighbouring places of the text are looked up in
 * tables that tell which buckets of sequences have such a byte there. A bucket
 * left after all lookups has its sequences compared. This is the Teddy
 * algorithm of Hyperscan; with AVX2 it does 32 places at a time.
 */

bool rx_finder_init(rx_finder_t *f, rx_seqs_t seqs) {
    static constexpr uint64_t MAX_COST = (1u << 30) / 24;
    *f = (rx_finder_t){.seqs = seqs};
    f->at = rarest(&seqs, &f->cost);
    if (f->cost > MAX_COST) {
        return false;
    }
    uint32_t n = shortest(&seqs);
    f->width = n < 3 ? n : 3;
    uint8_t bucket[RX_MAX_SEQS];
    for (uint32_t i = 0; i < seqs.len; i++) {
        bucket[i] = (uint8_t)(i * 8 / (seqs.len < 8 ? 8 : seqs.len));
        for (uint32_t k = 0; k < f->width; k++) {
            uint8_t bit = (uint8_t)(1u << bucket[i]);
            for (uint32_t b = 0; b < 256; b++) {
                if (rx_bytes_has(&seqs.items[i].items[f->at + k], (uint8_t)b)) {
                    f->bytes[k][b] |= bit;
                    f->low[k][b & 15] |= bit;
                    f->high[k][b >> 4] |= bit;
                }
            }
        }
    }
    f->single = seqs.len == 1;
    for (uint32_t k = 0; k < f->width; k++) {
        const rx_bytes_t *set = &seqs.items[0].items[f->at + k];
        uint32_t count = 0;
        for (uint32_t b = 0; b < 256; b++) {
            if (rx_bytes_has(set, (uint8_t)b)) {
                f->want[k] = (uint8_t)b;
                count++;
            }
        }
        f->single = f->single && count == 1;
    }
    for (uint32_t b = 0, i = 0; b < 8; b++) {
        f->first[b] = (uint8_t)i;
        while (i < seqs.len && bucket[i] == b) {
            i++;
        }
        f->first[b + 1] = (uint8_t)i;
    }
    return true;
}

static bool holds(const rx_seq_t *seq, const uint8_t *text, size_t len) {
    if (seq->len > len) {
        return false;
    }
    for (uint32_t i = 0; i < seq->len; i++) {
        if (!rx_bytes_has(&seq->items[i], text[i])) {
            return false;
        }
    }
    return true;
}

/* Whether one of the sequences is at text[0..len), given that the bytes to look
 * for lie within it. */
static bool check(const rx_finder_t *f, const uint8_t *text, size_t len, uint32_t *which) {
    uint32_t buckets = 0xFF;
    for (uint32_t k = 0; k < f->width; k++) {
        buckets &= f->bytes[k][text[f->at + k]];
    }
    for (; buckets != 0; buckets &= buckets - 1) {
        uint32_t b = (uint32_t)__builtin_ctz(buckets);
        for (uint32_t i = f->first[b]; i < f->first[b + 1]; i++) {
            if (holds(&f->seqs.items[i], text, len)) {
                *which = i;
                return true;
            }
        }
    }
    return false;
}

/*
 * Skips blocks of text without the byte that a single sequence has at each
 * place. The loops are plain so that they are compiled to the widest registers
 * of the processor that runs them.
 */
static constexpr size_t BLOCK = 256;

#if defined(__x86_64__)
__attribute__((target_clones("arch=x86-64-v4", "arch=x86-64-v3", "default")))
#endif
static size_t skip_blocks(const uint8_t *text, size_t from, size_t end, const uint8_t *want,
                          uint32_t width) {
    const uint8_t a = want[0];
    const uint8_t b = want[width > 1];
    const uint8_t c = want[width - 1];
    const size_t to_b = width > 1;
    const size_t to_c = width - 1;
    for (; from + BLOCK + width <= end; from += BLOCK) {
        const uint8_t *at = text + from;
        uint8_t any = 0;
        for (size_t i = 0; i < BLOCK; i++) {
            any |= (uint8_t)((at[i] == a) & (at[i + to_b] == b) & (at[i + to_c] == c));
        }
        if (any != 0) {
            break;
        }
    }
    return from;
}

#if defined(__x86_64__)
/* Looks while there are 32 places left; `*pos` moves to where it stopped, which
 * is a sequence when it returns true. */
__attribute__((target("avx2"))) static bool scan_wide(const rx_finder_t *f, const uint8_t *text,
                                                      size_t *pos, size_t end, uint32_t *which) {
    const __m256i nibble = _mm256_set1_epi8(15);
    __m256i low[3];
    __m256i high[3];
    for (uint32_t k = 0; k < f->width; k++) {
        low[k] = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)f->low[k]));
        high[k] = _mm256_broadcastsi128_si256(_mm_loadu_si128((const __m128i *)f->high[k]));
    }
    size_t at = *pos;
    size_t next = at + BLOCK; /* where to try to skip blocks */
    for (; at + f->at + f->width + 31 <= end; at += 32) {
        if (f->single && at >= next) {
            at = skip_blocks(text + f->at, at, end - f->at, f->want, f->width);
            next = at + BLOCK;
            if (at + f->at + f->width + 31 > end) {
                break;
            }
        }
        __m256i buckets = _mm256_set1_epi8(-1);
        for (uint32_t k = 0; k < f->width; k++) {
            __m256i bytes = _mm256_loadu_si256((const __m256i *)(text + at + f->at + k));
            __m256i upper = _mm256_and_si256(_mm256_srli_epi16(bytes, 4), nibble);
            buckets = _mm256_and_si256(
                buckets,
                _mm256_and_si256(_mm256_shuffle_epi8(low[k], _mm256_and_si256(bytes, nibble)),
                                 _mm256_shuffle_epi8(high[k], upper)));
        }
        __m256i none = _mm256_cmpeq_epi8(buckets, _mm256_setzero_si256());
        for (uint32_t hits = ~(uint32_t)_mm256_movemask_epi8(none); hits != 0; hits &= hits - 1) {
            size_t hit = at + (uint32_t)__builtin_ctz(hits);
            if (check(f, text + hit, end - hit, which)) {
                *pos = hit;
                return true;
            }
        }
    }
    *pos = at;
    return false;
}
#endif

size_t rx_finder_next(const rx_finder_t *f, const uint8_t *text, size_t from, size_t end,
                      uint32_t *which) {
#if defined(__x86_64__)
    if (__builtin_cpu_supports("avx2") && scan_wide(f, text, &from, end, which)) {
        return from;
    }
#endif
    for (; from + f->at + f->width <= end; from++) {
        if (check(f, text + from, end - from, which)) {
            return from;
        }
    }
    return RX_NONE;
}
