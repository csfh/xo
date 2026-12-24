/*
 * runtime/regex/vm.c - Matches a program at one position and records groups, by
 * trying one way after the other.
 *
 * Without look-around and backreferences a way that failed from some split and
 * position fails there again, so each is tried once and the time is linear in
 * the text. With them it can be exponential, and the search from a position is
 * given up after MAX_STEPS.
 */

#include "regex.h"

#include <stdlib.h>
#include <string.h>

static constexpr uint64_t MAX_STEPS = 10'000'000;

/* Something to do on the way back: go on at `index` from `pos`, or give slot
 * `index` its old value `pos`. */
typedef struct frame_t {
    size_t pos;
    uint32_t index;
    bool is_slot;
} frame_t;

struct rx_vm_t {
    const rx_prog_t *prog;
    size_t *slots;
    frame_t *frames;
    size_t nframes;
    size_t frames_cap;
    uint64_t *tried; /* a bit for each split and position */
    size_t tried_cap;
    size_t from;
    uint64_t steps;
};

static void *checked(void *ptr) {
    if (ptr == nullptr) {
        xo_rt_fatal("out of memory");
    }
    return ptr;
}

rx_vm_t *rx_vm_new(const rx_prog_t *prog) {
    rx_vm_t *vm = checked(calloc(1, sizeof *vm));
    vm->prog = prog;
    vm->slots = checked(malloc((prog->nslots + 1) * sizeof *vm->slots));
    return vm;
}

void rx_vm_free(rx_vm_t *vm) {
    if (vm != nullptr) {
        free(vm->slots);
        free(vm->frames);
        free(vm->tried);
        free(vm);
    }
}

static void push(rx_vm_t *vm, frame_t f) {
    if (vm->nframes == vm->frames_cap) {
        vm->frames_cap = vm->frames_cap == 0 ? 64 : vm->frames_cap * 2;
        vm->frames = checked(realloc(vm->frames, vm->frames_cap * sizeof *vm->frames));
    }
    vm->frames[vm->nframes++] = f;
}

/* ---- Looks ---- */

static bool is_word_byte(int c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || c == '_' || (c >= 'a' && c <= 'z');
}

/* Whether a look holds between characters that are of words or not. */
static bool look_words(rx_look_t look, bool before, bool after) {
    switch (look) {
    case RX_WORD: return before != after;
    case RX_NOT_WORD: return before == after;
    case RX_WORD_START_HALF: return !before;
    default: return !after;
    }
}

/* The same between two bytes, where -1 is an edge and a word an ASCII one. */
static bool look_bytes(rx_look_t look, int before, int after, uint8_t term) {
    switch (look) {
    case RX_TEXT_START: return before < 0;
    case RX_TEXT_END: return after < 0;
    /* There is no line after the last newline. */
    case RX_LINE_START: return before < 0 || (before == term && after >= 0);
    case RX_LINE_END: return after < 0 || after == term;
    case RX_CRLF_START:
        return before < 0 || (after >= 0 && (before == '\n' || (before == '\r' && after != '\n')));
    case RX_CRLF_END: return after < 0 || after == '\r' || (after == '\n' && before != '\r');
    default: return look_words(look, is_word_byte(before), is_word_byte(after));
    }
}

static bool is_tail(uint8_t b) {
    return (b & 0xC0) == 0x80;
}

/* The character that starts at text[pos], or UINT32_MAX when none does. */
static uint32_t char_at(const rx_input_t *in, size_t pos, size_t end) {
    const uint8_t *s = in->text + pos;
    if (pos >= end) {
        return UINT32_MAX;
    }
    if (s[0] < 0x80) {
        return s[0];
    }
    uint32_t n = s[0] >= 0xF0 ? 4 : s[0] >= 0xE0 ? 3 : 2;
    uint32_t cp = s[0] & (0x7Fu >> n);
    if (s[0] < 0xC2 || s[0] > 0xF4 || n > end - pos) {
        return UINT32_MAX;
    }
    for (uint32_t i = 1; i < n; i++) {
        if (!is_tail(s[i])) {
            return UINT32_MAX;
        }
        cp = cp << 6 | (s[i] & 0x3F);
    }
    return cp;
}

/* The character that holds the byte before text[pos], or UINT32_MAX, and where
 * it ends. */
static uint32_t char_before(const rx_input_t *in, size_t pos, size_t *end) {
    if (pos == 0) {
        *end = 0;
        return UINT32_MAX;
    }
    size_t start = pos - 1;
    while (start > 0 && pos - start < 4 && is_tail(in->text[start])) {
        start--;
    }
    uint32_t c = char_at(in, start, in->len);
    *end = start + (c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4);
    return *end < pos ? UINT32_MAX : c;
}

bool rx_look(const rx_prog_t *p, const rx_inst_t *in, const rx_input_t *input, size_t pos) {
    rx_look_t look = (rx_look_t)in->a;
    if (look == RX_FINAL_END) {
        return pos == input->len || (pos + 1 == input->len && input->text[pos] == '\n');
    }
    int before = pos > 0 ? input->text[pos - 1] : -1;
    int after = pos < input->len ? input->text[pos] : -1;
    if (look < RX_WORD || in->ascii || (before < 0x80 && after < 0x80)) {
        return look_bytes(look, before, after, p->term);
    }
    size_t end = 0;
    uint32_t left = char_before(input, pos, &end);
    uint32_t right = char_at(input, pos, input->len);
    if (left != UINT32_MAX && end > pos) {
        return false; /* inside a character */
    }
    return look_words(look, left != UINT32_MAX && rx_set_has(&p->words, left),
                      right != UINT32_MAX && rx_set_has(&p->words, right));
}

/* ---- Running ---- */

/* Notes that a split is tried at a position; false when it was before. */
static bool first_try(rx_vm_t *vm, uint32_t split, size_t at) {
    size_t bit = (at - vm->from) * vm->prog->nsplits + split;
    uint64_t mask = 1ull << (bit & 63);
    bool first = (vm->tried[bit >> 6] & mask) == 0;
    vm->tried[bit >> 6] |= mask;
    return first;
}

static uint32_t to_lower(uint32_t c) {
    return c >= 'A' && c <= 'Z' ? c + 32 : c;
}

/* Takes back what was done since there were `base` frames, up to the last other
 * way to go on, which it gives; false when there is none. */
static bool go_back(rx_vm_t *vm, size_t base, bool any_way, uint32_t *pc, size_t *at) {
    while (vm->nframes > base) {
        frame_t f = vm->frames[--vm->nframes];
        if (f.is_slot) {
            vm->slots[f.index] = f.pos;
        } else if (any_way) {
            *pc = f.index;
            *at = f.pos;
            return true;
        }
    }
    return false;
}

/* Leaves no other way to try since then, but still how to undo the groups. */
static void commit(rx_vm_t *vm, size_t base) {
    size_t kept = base;
    for (size_t i = base; i < vm->nframes; i++) {
        if (vm->frames[i].is_slot) {
            vm->frames[kept++] = vm->frames[i];
        }
    }
    vm->nframes = kept;
}

/* Passes the text of a group at `*pos`. */
static bool match_backref(const rx_vm_t *vm, const rx_inst_t *in, const rx_input_t *input,
                          size_t *pos) {
    size_t start = vm->slots[in->a * 2];
    size_t end = vm->slots[in->a * 2 + 1];
    if (start == RX_NONE || end == RX_NONE) {
        return false;
    }
    size_t len = end - start;
    if (len > (in->back ? *pos : input->end - *pos)) {
        return false;
    }
    size_t at = in->back ? *pos - len : *pos;
    for (size_t i = 0; i < len; i++) {
        uint32_t a = input->text[start + i];
        uint32_t b = input->text[at + i];
        if (a != b && !(in->flag && to_lower(a) == to_lower(b))) {
            return false;
        }
    }
    *pos = in->back ? at : at + len;
    return true;
}

/* Matches from `pc` at `*pos`, which moves to the end of the match. */
static bool run(rx_vm_t *vm, const rx_input_t *input, uint32_t pc, size_t *pos) {
    const rx_prog_t *p = vm->prog;
    size_t base = vm->nframes;
    size_t at = *pos;
    while (true) {
        const rx_inst_t *in = &p->insts[pc];
        bool ok = !p->backtracks || vm->steps++ < MAX_STEPS;
        pc = in->next;
        switch (in->op) {
        case RX_I_BYTE:
            ok = ok && (in->back ? at > 0 : at < input->end);
            if (ok) {
                pc = rx_step(p, in, input->text[in->back ? at - 1 : at]);
                at = in->back ? at - 1 : at + 1;
                ok = pc != UINT32_MAX;
            }
            break;
        case RX_I_SPLIT:
            if (!p->backtracks && !first_try(vm, in->b, at)) {
                ok = false;
            } else {
                push(vm, (frame_t){.index = in->a, .pos = at});
            }
            break;
        case RX_I_SAVE:
            push(vm, (frame_t){.is_slot = true, .index = in->a, .pos = vm->slots[in->a]});
            vm->slots[in->a] = at;
            break;
        case RX_I_LOOK:
            ok = ok && rx_look(p, in, input, at);
            break;
        case RX_I_REPEAT:
            pc = vm->slots[vm->prog->insts[in->b].a] == at ? in->a : in->next;
            break;
        case RX_I_BACKREF:
            ok = ok && match_backref(vm, in, input, &at);
            break;
        case RX_I_AROUND:
        case RX_I_ATOMIC: {
            size_t inner = vm->nframes;
            size_t end = at;
            bool matched = run(vm, input, in->a, &end);
            if (in->op == RX_I_ATOMIC) {
                at = end;
            } else if (in->flag) {
                (void)go_back(vm, inner, false, &pc, &at);
            }
            ok = matched != in->flag;
            break;
        }
        case RX_I_MATCH:
            if (ok) {
                commit(vm, base);
                *pos = at;
                return true;
            }
            break;
        }
        if (!ok && !go_back(vm, base, true, &pc, &at)) {
            return false;
        }
    }
}

bool rx_vm_match(rx_vm_t *vm, const rx_input_t *in, size_t *slots, uint32_t nslots) {
    const rx_prog_t *p = vm->prog;
    for (uint32_t i = 0; i < p->nslots; i++) {
        vm->slots[i] = RX_NONE;
    }
    vm->slots[0] = in->from;
    vm->nframes = 0;
    vm->steps = 0;
    vm->from = in->from;
    if (!p->backtracks) {
        size_t words = (in->end - in->from + 1) * p->nsplits / 64 + 1;
        if (words > vm->tried_cap) {
            free(vm->tried);
            vm->tried_cap = words * 2;
            vm->tried = checked(malloc(vm->tried_cap * sizeof *vm->tried));
        }
        memset(vm->tried, 0, words * sizeof *vm->tried);
    }
    size_t end = in->from;
    if (!run(vm, in, p->start, &end)) {
        return false;
    }
    memcpy(slots, vm->slots, nslots * sizeof *slots);
    slots[1] = end;
    return true;
}
