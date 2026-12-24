/*
 * runtime/regex/dfa.c - Runs a program as a DFA whose states are made when the
 * search first reaches them.
 *
 * A state is the list of instructions to try before the next byte, in order of
 * preference, with what looks need to know about the byte before. Following
 * splits and looks waits until the next byte is known, so MATCH_BIT in the name
 * of a state says that a match ended just before the byte that led to it.
 *
 * Whether a character beyond ASCII belongs to a word takes more than a byte to
 * tell, and so does whether a newline is the last one. Where a look asks for
 * that, it reads the text, and the step is not remembered.
 *
 * States live until their memory runs out; then all of them are dropped, and
 * the search goes on from the one it is in.
 */

#include "regex.h"

#include <stdlib.h>
#include <string.h>

/* What a state is named by: where its row starts in `next`, and two marks. The
 * second is on states where no match is under way, when there is a finder. */
static constexpr uint32_t MATCH_BIT = 1u << 31;
static constexpr uint32_t IDLE_BIT = 1u << 30;
static constexpr uint32_t ID_MASK = IDLE_BIT - 1;

/* The first rows are not states. */
enum : uint32_t { ROW_UNKNOWN, ROW_DEAD, ROW_FIRST };

static constexpr uint32_t MAX_CELLS = 1u << 21;

typedef struct state_t {
    uint32_t first; /* its instructions in `pool` */
    uint32_t len;
    int before; /* a byte like the one before, -1 at an edge, or 0 without looks */
} state_t;

typedef struct marks_t {
    uint32_t *seen; /* the round an instruction was last added in */
    uint32_t round;
} marks_t;

struct rx_dfa_t {
    const rx_prog_t *prog;
    const rx_finder_t *skip; /* finds what every match starts with, or null */
    uint32_t stride; /* cells in a row: one per class, and one for no byte */
    uint32_t *next;
    uint32_t cells;
    uint32_t cells_cap;
    state_t *states; /* by row */
    uint32_t states_cap;
    uint32_t *pool;
    uint32_t pool_len;
    uint32_t pool_cap;
    uint32_t *table; /* rows by the hash of their state */
    uint32_t table_cap;
    /* For making a state. */
    marks_t followed;
    marks_t added;
    uint32_t *stack;
    uint32_t *list;
    uint32_t list_len;
};

static void *checked(void *ptr) {
    if (ptr == nullptr) {
        xo_rt_fatal("out of memory");
    }
    return ptr;
}

static bool mark(marks_t *m, uint32_t pc) {
    if (m->seen[pc] == m->round) {
        return false;
    }
    m->seen[pc] = m->round;
    return true;
}

static void clear(rx_dfa_t *d) {
    d->cells = ROW_FIRST * d->stride;
    d->pool_len = 0;
    memset(d->table, 0, d->table_cap * sizeof *d->table);
}

rx_dfa_t *rx_dfa_new(const rx_prog_t *prog, const rx_finder_t *skip) {
    rx_dfa_t *d = checked(calloc(1, sizeof *d));
    d->prog = prog;
    d->skip = skip;
    d->stride = prog->nclasses + 1;
    d->cells_cap = d->stride * 32;
    d->next = checked(malloc(d->cells_cap * sizeof *d->next));
    d->states_cap = 32;
    d->states = checked(malloc(d->states_cap * sizeof *d->states));
    d->pool_cap = 256 + prog->ninsts;
    d->pool = checked(malloc(d->pool_cap * sizeof *d->pool));
    d->table_cap = 128;
    d->table = checked(malloc(d->table_cap * sizeof *d->table));
    d->followed.seen = checked(calloc((size_t)prog->ninsts * 2, sizeof(uint32_t)));
    d->added.seen = checked(calloc(prog->ninsts, sizeof(uint32_t)));
    d->stack = checked(malloc(((size_t)prog->ninsts * 2 + 1) * sizeof *d->stack));
    d->list = checked(malloc((prog->ninsts + 1) * sizeof *d->list));
    clear(d);
    return d;
}

void rx_dfa_free(rx_dfa_t *d) {
    if (d != nullptr) {
        free(d->next);
        free(d->states);
        free(d->pool);
        free(d->table);
        free(d->followed.seen);
        free(d->added.seen);
        free(d->stack);
        free(d->list);
        free(d);
    }
}

static uint32_t hash_list(const uint32_t *list, uint32_t len, int before) {
    uint32_t h = (uint32_t)before;
    for (uint32_t i = 0; i < len; i++) {
        h = (h ^ list[i]) * 0x9E3779B1u;
        h ^= h >> 15;
    }
    return h;
}

/* The row of the state for `d->list`, a new one if need be. */
static uint32_t intern(rx_dfa_t *d, int before) {
    uint32_t h = hash_list(d->list, d->list_len, before);
    uint32_t at = h & (d->table_cap - 1);
    for (; d->table[at] != 0; at = (at + 1) & (d->table_cap - 1)) {
        const state_t *s = &d->states[d->table[at]];
        if (s->len == d->list_len && s->before == before &&
            memcmp(&d->pool[s->first], d->list, d->list_len * sizeof *d->list) == 0) {
            return d->table[at];
        }
    }
    if (d->cells + d->stride > MAX_CELLS || d->pool_len > MAX_CELLS) {
        clear(d);
        at = h & (d->table_cap - 1);
    }
    uint32_t row = d->cells / d->stride;
    if (d->cells + d->stride > d->cells_cap) {
        d->cells_cap *= 2;
        d->next = checked(realloc(d->next, d->cells_cap * sizeof *d->next));
    }
    if (row >= d->states_cap) {
        d->states_cap *= 2;
        d->states = checked(realloc(d->states, d->states_cap * sizeof *d->states));
    }
    while (d->pool_len + d->list_len > d->pool_cap) {
        d->pool_cap *= 2;
        d->pool = checked(realloc(d->pool, d->pool_cap * sizeof *d->pool));
    }
    memcpy(&d->pool[d->pool_len], d->list, d->list_len * sizeof *d->list);
    d->states[row] = (state_t){.first = d->pool_len, .len = d->list_len, .before = before};
    d->pool_len += d->list_len;
    memset(&d->next[d->cells], 0, d->stride * sizeof *d->next);
    d->cells += d->stride;
    d->table[at] = row;
    if ((row + 1) * 2 > d->table_cap) {
        d->table_cap *= 2;
        free(d->table);
        d->table = checked(calloc(d->table_cap, sizeof *d->table));
        for (uint32_t r = ROW_FIRST; r <= row; r++) {
            const state_t *s = &d->states[r];
            uint32_t k = hash_list(&d->pool[s->first], s->len, s->before);
            for (k &= d->table_cap - 1; d->table[k] != 0; k = (k + 1) & (d->table_cap - 1)) {
            }
            d->table[k] = r;
        }
    }
    return row;
}

/* The name of the state for `d->list` after a byte, or after an edge (-1). */
static uint32_t state_after(rx_dfa_t *d, int byte) {
    const rx_prog_t *p = d->prog;
    if (d->list_len == 0) {
        return ROW_DEAD * d->stride;
    }
    bool is_idle = d->skip != nullptr && d->list_len == 1 && d->list[0] == p->scan;
    int before = !p->looks ? 0 : byte < 0 ? -1 : p->samples[p->classes[byte]];
    return intern(d, before) * d->stride | (is_idle ? IDLE_BIT : 0);
}

static uint32_t first_state(rx_dfa_t *d, uint32_t pc, int before) {
    d->list[0] = pc;
    d->list_len = 1;
    return state_after(d, before);
}

/* Follows a state over a byte, or over an edge of the text (-1), given where in
 * the text the state is. */
static uint32_t follow(rx_dfa_t *d, state_t s, int byte, const rx_input_t *input, size_t pos) {
    const rx_prog_t *p = d->prog;
    bool matched = false;
    d->followed.round++;
    d->added.round++;
    d->list_len = 0;
    for (uint32_t i = 0; i < s.len && !(matched && !p->back); i++) {
        uint32_t n = 0;
        d->stack[n++] = d->pool[s.first + i] * 2;
        while (n > 0) {
            uint32_t pc = d->stack[--n];
            uint32_t entered = pc & 1; /* a loop, since the byte before */
            pc /= 2;
            while (true) {
                const rx_inst_t *in = &p->insts[pc];
                if (in->op == RX_I_REPEAT) {
                    /* Where this loop was entered, the round read nothing. */
                    pc = d->followed.seen[in->b * 2] == d->followed.round ? in->a : in->next;
                    continue;
                }
                bool enters = in->op == RX_I_SAVE && in->flag;
                if (!mark(&d->followed, pc * 2 + (enters ? 0 : entered))) {
                    break;
                }
                entered |= enters;
                if (in->op == RX_I_SPLIT) {
                    if (d->followed.seen[in->a * 2 + entered] != d->followed.round) {
                        d->stack[n++] = in->a * 2 + entered;
                    }
                } else if (in->op == RX_I_LOOK) {
                    if (!rx_look(p, in, input, pos)) {
                        break;
                    }
                } else if (in->op == RX_I_BYTE) {
                    uint32_t to = byte < 0 ? UINT32_MAX : rx_step(p, in, (uint8_t)byte);
                    while (to != UINT32_MAX && p->insts[to].op == RX_I_SAVE && !p->insts[to].flag) {
                        to = p->insts[to].next;
                    }
                    if (to != UINT32_MAX && mark(&d->added, to)) {
                        d->list[d->list_len++] = to;
                    }
                    break;
                } else if (in->op == RX_I_MATCH) {
                    /* What comes after a match is not preferred over it. When
                     * looking for a start, a longer match is a better one. */
                    matched = true;
                    n = p->back ? n : 0;
                    break;
                }
                pc = in->next;
            }
        }
    }
    return state_after(d, byte) | (matched ? MATCH_BIT : 0);
}

/* Where a state goes from `pos`: known, or worked out and remembered. */
static uint32_t step(rx_dfa_t *d, uint32_t state, const rx_input_t *in, size_t pos) {
    const rx_prog_t *p = d->prog;
    int before = pos > 0 ? in->text[pos - 1] : -1;
    int after = pos < in->len ? in->text[pos] : -1;
    int byte = p->back ? before : after;
    uint32_t id = state & ID_MASK;
    uint32_t cell = id + (byte < 0 ? d->stride - 1 : p->classes[byte]);
    if (d->next[cell] != 0) {
        return d->next[cell];
    }
    uint32_t used = d->cells;
    uint32_t to = follow(d, d->states[id / d->stride], byte, in, pos);
    bool looked_further = (p->unicode_word && (before >= 0x80 || after >= 0x80)) ||
                          (p->final_end && after == '\n');
    /* If the states were dropped, this one was too. */
    if (d->cells >= used && !looked_further) {
        d->next[cell] = to;
    }
    return to;
}

bool rx_dfa_find_end(rx_dfa_t *d, const rx_input_t *in, bool any, size_t *at) {
    const uint8_t *text = in->text;
    const uint8_t *classes = d->prog->classes;
    /* Names of states without a mark lie between these two. */
    const uint32_t first = ROW_FIRST * d->stride;
    const uint32_t marked = IDLE_BIT - first;
    size_t end = in->end;
    size_t pos = in->from;
    bool found = false;
    uint32_t state = first_state(d, d->prog->scan, pos > 0 ? text[pos - 1] : -1);
    while (true) {
        if ((state & IDLE_BIT) != 0 && !found) {
            uint32_t which;
            size_t start = rx_finder_next(d->skip, text, pos, end, &which);
            if (start == RX_NONE) {
                return false;
            }
            if (start > pos && d->prog->looks) {
                state = first_state(d, d->prog->scan, text[start - 1]);
            }
            pos = start;
        }
        const uint32_t *next = d->next;
        uint32_t id = state & ID_MASK;
        while (pos < end) {
            uint32_t to = next[id + classes[text[pos]]];
            if (to - first >= marked) {
                break;
            }
            id = to;
            pos++;
        }
        state = step(d, id, in, pos);
        if ((state & MATCH_BIT) != 0) {
            *at = pos;
            found = true;
        }
        if (pos == end || (found && any) || (state & ID_MASK) == ROW_DEAD * d->stride) {
            return found;
        }
        pos++;
    }
}

bool rx_dfa_find_start(rx_dfa_t *d, const rx_input_t *in, size_t *at) {
    const uint8_t *text = in->text;
    const uint8_t *classes = d->prog->classes;
    bool found = false;
    size_t pos = in->end;
    uint32_t state = first_state(d, d->prog->start, pos < in->len ? text[pos] : -1);
    while (true) {
        uint32_t to = pos > 0 ? d->next[(state & ID_MASK) + classes[text[pos - 1]]] : 0;
        state = to != 0 ? to : step(d, state, in, pos);
        if ((state & MATCH_BIT) != 0) {
            *at = pos;
            found = true;
        }
        if (pos == in->from || (state & ID_MASK) == ROW_DEAD * d->stride) {
            return found;
        }
        pos--;
    }
}
