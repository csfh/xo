/*
 * runtime/regex/regex.c - The regexes of `std/regex`.
 *
 * To an xo program a compiled regex is a `str` whose bytes are a regex_t, so
 * it is counted and freed like any other. It can be used by many tasks at a
 * time: what a search changes is in a searcher_t, and each search takes one
 * that no other is using, most often the one its thread used before.
 */

#define _GNU_SOURCE

#include "regex.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

static constexpr uint32_t NSLOTS = 16;

typedef struct searcher_t {
    rx_dfa_t *find_end;
    rx_dfa_t *find_start;
    rx_vm_t *vm;
} searcher_t;

typedef struct regex_t {
    const struct regex_t *self; /* tells a regex from other strings */
    xo_region_t mem;
    rx_ast_t ast;
    uint32_t flags;
    uint8_t term;
    bool exact;      /* what `prefix` finds is a match */
    bool has_prefix;
    bool has_inner;
    rx_finder_t prefix;
    rx_finder_t inner;
    rx_prog_t forward;
    pthread_mutex_t lock; /* for what is below */
    rx_prog_t backward;   /* made when first needed */
    bool has_backward;
    struct {
        alignas(64) _Atomic(searcher_t *) searcher;
    } idle[NSLOTS]; /* apart, so that threads do not slow each other */
} regex_t;

/* ---- Compiling ---- */

static void free_searcher(searcher_t *s) {
    if (s != nullptr) {
        rx_dfa_free(s->find_end);
        rx_dfa_free(s->find_start);
        rx_vm_free(s->vm);
        free(s);
    }
}

static void drop_regex(void *payload) {
    regex_t *re = payload;
    for (uint32_t i = 0; i < NSLOTS; i++) {
        free_searcher(re->idle[i].searcher);
    }
    pthread_mutex_destroy(&re->lock);
    xo_region_destroy(&re->mem);
}

static void set_str(xo_str_t *out, const char *ptr, size_t len) {
    char *copy = xo_rc_alloc(len, 1, nullptr);
    memcpy(copy, ptr, len);
    *out = (xo_str_t){.ptr = copy, .len = (int64_t)len, .owner = copy};
}

uint8_t xo_regex_compile(const char *pattern, int64_t len, const char *flags, int64_t nflags,
                         xo_str_t *out) {
    static const char letters[] = "imsUxRl0u";
    rx_error_t err = {0};
    if (len > INT32_MAX) {
        xo_rt_fatal("the regex is too long");
    }
    regex_t *re = xo_rc_alloc(sizeof *re, alignof(regex_t), drop_regex);
    memset(re, 0, sizeof *re);
    re->self = re;
    xo_region_init(&re->mem);
    pthread_mutex_init(&re->lock, nullptr);
    /* The names of groups stay where they are in the pattern. */
    char *own = xo_region_alloc(&re->mem, (size_t)len + 1, 1);
    memcpy(own, pattern, (size_t)len);
    for (int64_t i = 0; i < nflags; i++) {
        const char *letter = memchr(letters, flags[i], sizeof letters - 1);
        if (letter == nullptr) {
            xo_rt_fatal("no such regex flag");
        } else {
            re->flags |= 1u << (letter - letters);
        }
    }
    re->flags ^= RX_UNICODE; /* on unless said otherwise */
    re->term = (re->flags & RX_NUL) != 0 ? '\0' : '\n';
    if (rx_parse(&re->mem, own, (uint32_t)len, re->flags, &re->ast, &err) &&
        !rx_compile(&re->mem, &re->ast, false, re->term, &re->forward)) {
        err = (rx_error_t){.msg = "regular expression is too large", .at = (uint32_t)len};
    }
    if (err.msg != nullptr) {
        char text[128];
        int n = snprintf(text, sizeof text, "error compiling pattern at offset %u: %s", err.at,
                         err.msg);
        set_str(out, text, (size_t)n);
        xo_rc_release(re);
        return 0;
    }
    rx_seqs_t prefix;
    rx_seqs_t inner;
    rx_examine(&re->mem, &re->ast, &prefix, &inner);
    re->has_prefix = rx_finder_init(&re->prefix, prefix);
    /* What a match starts with is where a search can go on at once: other text
     * has to be much rarer to be of more use. */
    re->has_inner = rx_finder_init(&re->inner, inner) &&
                    (!re->has_prefix || re->inner.cost < re->prefix.cost / 8);
    re->exact = re->has_prefix && prefix.exact && !re->ast.backtracks && !re->forward.looks;
    *out = (xo_str_t){.ptr = (const char *)re, .len = sizeof *re, .owner = re};
    return 1;
}

/* The regex a program passed. */
static regex_t *checked(const char *ptr, int64_t len) {
    regex_t *re = (regex_t *)(uintptr_t)ptr;
    if (len != sizeof *re || re->self != re) {
        xo_rt_fatal("not a compiled regex");
    }
    return re;
}

xo_list_t *xo_regex_names(const char *re_ptr, int64_t re_len, void (*drop_fn)(void *payload)) {
    const regex_t *re = checked(re_ptr, re_len);
    int64_t n = re->ast.ngroups;
    xo_list_t *list = xo_list_new_rc(n, sizeof(xo_str_t), alignof(xo_str_t), drop_fn);
    xo_str_t *items = list->data;
    for (int64_t i = 0; i < n; i++) {
        items[i] = (xo_str_t){0};
        if (re->ast.names[i].ptr != nullptr) {
            set_str(&items[i], re->ast.names[i].ptr, re->ast.names[i].len);
        }
    }
    list->len = n;
    return list;
}

/* ---- Searching ---- */

/* The slot that the calling thread looks in for a searcher. */
static _Atomic(searcher_t *) *slot_of(regex_t *re) {
    static atomic_uint nthreads;
    static _Thread_local uint32_t mine = 0;
    if (mine == 0) {
        mine = atomic_fetch_add_explicit(&nthreads, 1, memory_order_relaxed) % NSLOTS + 1;
    }
    return &re->idle[mine - 1].searcher;
}

static searcher_t *take_searcher(regex_t *re) {
    searcher_t *s = atomic_exchange_explicit(slot_of(re), nullptr, memory_order_acquire);
    if (s == nullptr) {
        s = calloc(1, sizeof *s);
        if (s == nullptr) {
            xo_rt_fatal("out of memory");
        }
        if (!re->ast.backtracks && !re->exact) {
            s->find_end = rx_dfa_new(&re->forward, re->has_prefix ? &re->prefix : nullptr);
        }
    }
    return s;
}

static void give_back(regex_t *re, searcher_t *s) {
    free_searcher(atomic_exchange_explicit(slot_of(re), s, memory_order_acq_rel));
}

static size_t find_start(regex_t *re, searcher_t *s, const rx_input_t *in) {
    if (s->find_start == nullptr) {
        pthread_mutex_lock(&re->lock);
        if (!re->has_backward) {
            (void)rx_compile(&re->mem, &re->ast, true, re->term, &re->backward);
            re->has_backward = true;
        }
        pthread_mutex_unlock(&re->lock);
        s->find_start = rx_dfa_new(&re->backward, nullptr);
    }
    size_t at = in->from;
    (void)rx_dfa_find_start(s->find_start, in, &at);
    return at;
}

/* Matches at `in->from`. */
static bool match(regex_t *re, searcher_t *s, const rx_input_t *in, size_t *slots,
                  uint32_t nslots) {
    if (s->vm == nullptr) {
        s->vm = rx_vm_new(&re->forward);
    }
    return rx_vm_match(s->vm, in, slots, nslots);
}

static bool is_tail(uint8_t byte) {
    return (byte & 0xC0) == 0x80;
}

static bool find_by_backtracking(regex_t *re, searcher_t *s, const rx_input_t *in, size_t *slots,
                                 uint32_t nslots) {
    for (rx_input_t rest = *in; rest.from <= rest.end; rest.from++) {
        if (re->has_prefix) {
            uint32_t which;
            rest.from = rx_finder_next(&re->prefix, rest.text, rest.from, rest.end, &which);
            if (rest.from == RX_NONE) {
                return false;
            }
        }
        bool inside = rest.from < rest.end && is_tail(rest.text[rest.from]);
        if (!(inside && (re->flags & RX_UNICODE) != 0) && match(re, s, &rest, slots, nslots)) {
            return true;
        }
    }
    return false;
}

/* Finds the leftmost match and fills the first `nslots` slots, an even number
 * from 2 on. */
static bool find(regex_t *re, searcher_t *s, const rx_input_t *in, size_t *slots,
                 uint32_t nslots) {
    if (re->ast.backtracks) {
        return find_by_backtracking(re, s, in, slots, nslots);
    }
    rx_input_t part = *in;
    if (re->exact) {
        uint32_t which;
        part.from = rx_finder_next(&re->prefix, in->text, in->from, in->end, &which);
        if (part.from == RX_NONE) {
            return false;
        }
        part.end = part.from + re->prefix.seqs.items[which].len;
    } else {
        if (!rx_dfa_find_end(s->find_end, in, false, &part.end)) {
            return false;
        }
        part.from = find_start(re, s, &part);
    }
    if (nslots > 2 && re->ast.ngroups > 1) {
        return match(re, s, &part, slots, nslots);
    }
    slots[0] = part.from;
    slots[1] = part.end;
    for (uint32_t i = 2; i < nslots; i++) {
        slots[i] = RX_NONE;
    }
    return true;
}

/* Whether there is a match. */
static bool has(regex_t *re, searcher_t *s, const rx_input_t *in) {
    size_t slots[2];
    return s->find_end != nullptr ? rx_dfa_find_end(s->find_end, in, true, slots)
                                  : find(re, s, in, slots, 2);
}

static void add_i64(xo_list_t *list, size_t n) {
    if (list->len == list->cap) {
        xo_list_reserve(list, list->len + 1, sizeof(int64_t), alignof(int64_t));
    }
    ((int64_t *)list->data)[list->len++] = n == RX_NONE ? -1 : (int64_t)n;
}

static xo_list_t *new_i64s(void (*drop_fn)(void *payload)) {
    return xo_list_new_rc(0, sizeof(int64_t), alignof(int64_t), drop_fn);
}

/* Clamps from..end to the text. */
static rx_input_t input_of(const char *text, int64_t len, int64_t from, int64_t end) {
    end = end > len ? len : end < 0 ? 0 : end;
    from = from < 0 ? 0 : from > end ? end : from;
    return (rx_input_t){.text = (const uint8_t *)text,
                        .len = (size_t)len,
                        .from = (size_t)from,
                        .end = (size_t)end};
}

/* The part asked for as a text of its own: all that a look may see. */
static rx_input_t rest_of(const rx_input_t *in) {
    size_t len = in->end - in->from;
    return (rx_input_t){.text = in->text + in->from, .len = len, .end = len};
}

int64_t xo_regex_has(const char *re_ptr, int64_t re_len, const char *text, int64_t len,
                     int64_t from) {
    regex_t *re = checked(re_ptr, re_len);
    rx_input_t in = input_of(text, len, from, len);
    if ((re->flags & RX_LINES) != 0) {
        in = rest_of(&in);
    }
    searcher_t *s = take_searcher(re);
    bool found = has(re, s, &in);
    give_back(re, s);
    return found;
}

/*
 * The matches in text[from..end), at most `max` unless that is negative, as
 * `nslots` numbers each: where the match and then each group starts and ends,
 * or -1 for a group that took no part. In lines an empty match has to be in
 * one: none starts after the last.
 */
xo_list_t *xo_regex_matches(const char *re_ptr, int64_t re_len, const char *text, int64_t len,
                            int64_t from, int64_t end, int64_t nslots, int64_t max,
                            void (*drop_fn)(void *payload)) {
    regex_t *re = checked(re_ptr, re_len);
    xo_list_t *list = new_i64s(drop_fn);
    rx_input_t in = input_of(text, len, from, end);
    if (nslots < 2 || nslots > re->ast.ngroups * 2) {
        xo_rt_fatal("no such regex group");
    }
    size_t base = 0;
    size_t stop = RX_NONE;
    if ((re->flags & RX_LINES) != 0) {
        base = in.from;
        in = rest_of(&in);
        stop = in.end;
    }
    size_t *slots = malloc((size_t)nslots * sizeof *slots);
    if (slots == nullptr) {
        xo_rt_fatal("out of memory");
    }
    searcher_t *s = take_searcher(re);
    bool by_char = (re->flags & RX_UNICODE) != 0; /* not between the bytes of one */
    size_t last = RX_NONE;
    while (max != 0 && in.from <= in.end && find(re, s, &in, slots, (uint32_t)nslots)) {
        /* An empty match does not count right after another match. */
        bool empty = slots[0] >= slots[1];
        if (slots[0] == stop) {
            break;
        }
        if (!(empty && slots[1] == last)) {
            for (int64_t i = 0; i < nslots; i++) {
                add_i64(list, slots[i] == RX_NONE ? RX_NONE : base + slots[i]);
            }
            max--;
        }
        last = slots[1];
        in.from = slots[1] + empty;
        while (by_char && empty && in.from < in.end && is_tail(in.text[in.from])) {
            in.from++;
        }
    }
    give_back(re, s);
    free(slots);
    return list;
}

static size_t line_start(const rx_input_t *in, uint8_t term, size_t at) {
    const uint8_t *nl = at > 0 ? memrchr(in->text, term, at) : nullptr;
    return nl != nullptr ? (size_t)(nl - in->text) + 1 : 0;
}

static size_t line_end(const rx_input_t *in, uint8_t term, size_t at) {
    const uint8_t *nl = at < in->end ? memchr(in->text + at, term, in->end - at) : nullptr;
    return nl != nullptr ? (size_t)(nl - in->text) : in->end;
}

/* Finds the next line that matches, for a regex whose matches lie in one. */
static bool next_line(regex_t *re, searcher_t *s, rx_input_t *in, size_t *start, size_t *end) {
    const rx_finder_t *finder = re->exact ? &re->prefix : re->has_inner ? &re->inner : nullptr;
    while (in->from < in->end) {
        size_t at = in->from;
        bool sure = false;
        if (finder != nullptr) {
            /* Look for the text every match holds, then only at its line. */
            uint32_t which;
            at = rx_finder_next(finder, in->text, in->from, in->end, &which);
            sure = re->exact;
            if (at == RX_NONE) {
                return false;
            }
        } else if (s->find_end != nullptr) {
            sure = rx_dfa_find_end(s->find_end, in, true, &at);
            if (!sure || (at == in->end && in->text[at - 1] == re->term)) {
                return false;
            }
        }
        *start = line_start(in, re->term, at);
        *end = line_end(in, re->term, at);
        in->from = *end + 1;
        /* The line is all that a look may see. */
        rx_input_t line = {.text = in->text + *start, .len = *end - *start, .end = *end - *start};
        if (sure || has(re, s, &line)) {
            return true;
        }
    }
    return false;
}

/* Finds the next lines that hold a match, which may run over several. */
static bool next_block(regex_t *re, searcher_t *s, rx_input_t *in, size_t *start, size_t *end) {
    size_t slots[2];
    if (in->from > in->end || !find(re, s, in, slots, 2)) {
        return false;
    }
    *start = line_start(in, re->term, slots[0]);
    if (*start == in->end) {
        return false; /* an empty match after the last line */
    }
    bool ends_line = slots[1] > *start && in->text[slots[1] - 1] == re->term;
    *end = ends_line ? slots[1] - 1 : line_end(in, re->term, slots[1]);
    in->from = slots[1] > slots[0] ? slots[1] : slots[0] + 1;
    return true;
}

/*
 * The lines of text[..end) from `from` on that hold a match, at most `max`
 * unless that is negative, as the start and end of each. Lines that share a
 * match are given as one.
 */
xo_list_t *xo_regex_lines(const char *re_ptr, int64_t re_len, const char *text, int64_t len,
                          int64_t from, int64_t end, int64_t max, void (*drop_fn)(void *payload)) {
    regex_t *re = checked(re_ptr, re_len);
    xo_list_t *list = new_i64s(drop_fn);
    rx_input_t in = input_of(text, len, from, end);
    in.len = in.end;
    bool by_line = (re->flags & RX_LINES) != 0;
    searcher_t *s = take_searcher(re);
    size_t start = 0;
    size_t stop = 0;
    while (max != 0 && (by_line ? next_line : next_block)(re, s, &in, &start, &stop)) {
        int64_t *items = list->data;
        if (!by_line && list->len > 0 && start <= (size_t)items[list->len - 1]) {
            items[list->len - 1] = (int64_t)stop;
            continue;
        }
        if (!by_line && max == list->len / 2) {
            break;
        }
        add_i64(list, start);
        add_i64(list, stop);
        max -= by_line;
    }
    give_back(re, s);
    return list;
}
