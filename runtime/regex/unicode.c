/*
 * runtime/regex/unicode.c - Sets of code points, the properties of `\p{..}`,
 * and case folding.
 */

#include "regex.h"

#include <stdlib.h>
#include <string.h>

#include "tables.h"

void rx_set_add(xo_region_t *mem, rx_set_t *set, uint32_t lo, uint32_t hi) {
    if (set->len == set->cap) {
        uint32_t cap = set->cap == 0 ? 4 : set->cap * 2;
        rx_range_t *items = RX_NEW(mem, rx_range_t, cap);
        if (set->len > 0) {
            memcpy(items, set->items, set->len * sizeof *items);
        }
        set->items = items;
        set->cap = cap;
    }
    set->items[set->len++] = (rx_range_t){lo, hi};
}

void rx_set_join(xo_region_t *mem, rx_set_t *set, const rx_set_t *other) {
    for (uint32_t i = 0; i < other->len; i++) {
        rx_set_add(mem, set, other->items[i].lo, other->items[i].hi);
    }
}

static int cmp_range(const void *a, const void *b) {
    const rx_range_t *x = a;
    const rx_range_t *y = b;
    return (x->lo > y->lo) - (x->lo < y->lo);
}

void rx_set_normalize(rx_set_t *set) {
    if (set->len < 2) {
        return;
    }
    qsort(set->items, set->len, sizeof *set->items, cmp_range);
    uint32_t n = 1;
    for (uint32_t i = 1; i < set->len; i++) {
        rx_range_t *last = &set->items[n - 1];
        rx_range_t r = set->items[i];
        if (r.lo <= last->hi + 1) {
            last->hi = r.hi > last->hi ? r.hi : last->hi;
        } else {
            set->items[n++] = r;
        }
    }
    set->len = n;
}

void rx_set_negate(xo_region_t *mem, rx_set_t *set, uint32_t max) {
    rx_set_normalize(set);
    rx_set_t out = {0};
    uint32_t from = 0;
    for (uint32_t i = 0; i < set->len; i++) {
        if (set->items[i].lo > from) {
            rx_set_add(mem, &out, from, set->items[i].lo - 1);
        }
        from = set->items[i].hi + 1;
    }
    if (from <= max) {
        rx_set_add(mem, &out, from, max);
    }
    *set = out;
}

void rx_set_fold(xo_region_t *mem, rx_set_t *set, bool unicode) {
    uint32_t n = set->len;
    for (uint32_t i = 0; i < n; i++) {
        rx_range_t r = set->items[i];
        if (!unicode) {
            uint32_t lo = r.lo > 'A' ? r.lo : 'A';
            uint32_t hi = r.hi < 'Z' ? r.hi : 'Z';
            if (lo <= hi) {
                rx_set_add(mem, set, lo + 32, hi + 32);
            }
            lo = r.lo > 'a' ? r.lo : 'a';
            hi = r.hi < 'z' ? r.hi : 'z';
            if (lo <= hi) {
                rx_set_add(mem, set, lo - 32, hi - 32);
            }
            continue;
        }
        for (size_t k = 0; k < sizeof case_runs / sizeof *case_runs && case_runs[k].lo <= r.hi;
             k++) {
            uint32_t stride = case_runs[k].stride;
            uint32_t lo = case_runs[k].lo;
            uint32_t hi = case_runs[k].hi < r.hi ? case_runs[k].hi : r.hi;
            if (lo < r.lo) {
                lo += (r.lo - lo + stride - 1) / stride * stride;
            }
            if (lo > hi) {
                continue;
            }
            if (stride == 1) {
                rx_set_add(mem, set, lo + (uint32_t)case_runs[k].delta,
                           hi + (uint32_t)case_runs[k].delta);
                continue;
            }
            for (uint32_t c = lo; c <= hi; c += stride) {
                uint32_t other = c + (uint32_t)case_runs[k].delta;
                rx_set_add(mem, set, other, other);
            }
        }
    }
    rx_set_normalize(set);
}

static uint32_t read_varint(const uint8_t **at) {
    uint32_t n = 0;
    for (uint32_t shift = 0;; shift += 7) {
        uint8_t b = *(*at)++;
        n |= (uint32_t)(b & 127) << shift;
        if (b < 128) {
            return n;
        }
    }
}

/* The stored set of that name, or null. */
static const uint8_t *find_set(const char *name) {
    size_t lo = 0;
    size_t hi = sizeof set_names / sizeof *set_names;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        int order = strcmp(set_names[mid].name, name);
        if (order == 0) {
            return &set_data[set_names[mid].offset];
        }
        if (order < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return nullptr;
}

/* Adds what a stored set holds up to `max`. */
static void read_set(xo_region_t *mem, rx_set_t *set, const uint8_t *at, uint32_t max) {
    uint32_t cp = 0;
    for (uint32_t left = read_varint(&at); left > 0; left--) {
        uint32_t lo = cp + read_varint(&at);
        uint32_t hi = lo + read_varint(&at);
        if (lo > max) {
            return;
        }
        rx_set_add(mem, set, lo, hi < max ? hi : max);
        cp = hi + 1;
    }
}

bool rx_set_property(xo_region_t *mem, rx_set_t *set, const char *name, size_t len) {
    /* Case, blanks, `_`, `-`, and a leading "is" do not count. */
    static const struct {
        const char *name;
        const char *prefix;
    } kinds[] = {
        {"generalcategory", ""},      {"gc", ""},
        {"script", "sc="},            {"sc", "sc="},
        {"scriptextensions", "scx="}, {"scx", "scx="},
    };
    char key[72] = "scx="; /* where a script without its kind is looked up last */
    char *word = key + 4;
    size_t n = 0;
    for (size_t i = 0; i < len; i++) {
        char c = name[i];
        if (c == ' ' || c == '_' || c == '-') {
            continue;
        }
        if (n + 1 >= sizeof key - 8) {
            return false;
        }
        word[n++] = (char)(c >= 'A' && c <= 'Z' ? c + 32 : c == ':' ? '=' : c);
    }
    word[n] = '\0';
    const uint8_t *at = nullptr;
    char *value = strchr(word, '=');
    if (value != nullptr) {
        *value++ = '\0';
        for (size_t i = 0; i < sizeof kinds / sizeof *kinds; i++) {
            if (strcmp(kinds[i].name, word) == 0) {
                char full[80];
                snprintf(full, sizeof full, "%s%s", kinds[i].prefix, value);
                at = find_set(full);
            }
        }
    } else {
        if (strncmp(word, "is", 2) == 0 && find_set(word) == nullptr) {
            memmove(word, word + 2, n - 1);
        }
        at = find_set(word);
        at = at != nullptr ? at : find_set(key);
    }
    if (at == nullptr) {
        return false;
    }
    read_set(mem, set, at, RX_MAX_CODE_POINT);
    return true;
}

bool rx_set_class(xo_region_t *mem, rx_set_t *set, const char *name, size_t len, bool unicode) {
    char key[16];
    (void)snprintf(key, sizeof key, "=%.*s", len < 12 ? (int)len : 0, name);
    const uint8_t *at = find_set(key);
    if (at != nullptr) {
        read_set(mem, set, at, unicode ? RX_MAX_CODE_POINT : 0x7F);
    }
    return at != nullptr;
}

bool rx_set_has(const rx_set_t *set, uint32_t cp) {
    uint32_t lo = 0;
    uint32_t hi = set->len;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (cp > set->items[mid].hi) {
            lo = mid + 1;
        } else if (cp < set->items[mid].lo) {
            hi = mid;
        } else {
            return true;
        }
    }
    return false;
}

uint32_t rx_encode(uint32_t cp, uint8_t out[4]) {
    if (cp < 0x80) {
        out[0] = (uint8_t)cp;
        return 1;
    }
    uint32_t n = cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
    for (uint32_t i = n - 1; i > 0; i--) {
        out[i] = (uint8_t)(0x80 | (cp & 0x3F));
        cp >>= 6;
    }
    static const uint8_t lead[] = {0, 0, 0xC0, 0xE0, 0xF0};
    out[0] = (uint8_t)(lead[n] | cp);
    return n;
}
