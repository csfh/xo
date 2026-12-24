/*
 * runtime/regex/compile.c - Turns a syntax tree into a program over bytes.
 *
 * Programs are built from the end: every step is given where to go next. A
 * program that reads the text backwards is built the same way with the parts
 * of each sequence, and the bytes of each character, in the opposite order.
 */

#include "regex.h"

#include <string.h>

/* 20 MiB. The program that reads backwards is made when a search needs it, and
 * is not that much larger. */
static constexpr uint32_t MAX_INSTS = 1u << 20;

typedef struct compiler_t {
    xo_region_t *mem; /* gone once the program is done */
    rx_prog_t *prog;
    bool groups; /* record them */
    bool back;
    bool overflow;
    uint32_t insts_cap;
    uint32_t ntrans;
    uint32_t trans_cap;
    uint32_t nslots;
    /* RX_I_BYTE instructions by what they do, so that equal ones are shared. */
    uint32_t *table;
    uint32_t table_cap;
    uint32_t table_len;
} compiler_t;

static uint32_t emit(compiler_t *c, rx_inst_t in) {
    rx_prog_t *p = c->prog;
    if (p->ninsts >= MAX_INSTS && c->groups) {
        c->overflow = true;
        return 0;
    }
    if (p->ninsts == c->insts_cap) {
        c->insts_cap *= 2;
        rx_inst_t *insts = RX_NEW(c->mem, rx_inst_t, c->insts_cap);
        memcpy(insts, p->insts, p->ninsts * sizeof *insts);
        p->insts = insts;
    }
    p->insts[p->ninsts] = in;
    return p->ninsts++;
}

static uint32_t split(compiler_t *c, uint32_t first, uint32_t second) {
    return emit(c, (rx_inst_t){
                       .op = RX_I_SPLIT, .next = first, .a = second, .b = c->prog->nsplits++});
}

/* ---- Bytes ---- */

static uint32_t hash_byte(const compiler_t *c, const rx_inst_t *in) {
    uint32_t h = in->b * 2 + in->back;
    for (uint32_t i = 0; i < in->b; i++) {
        const rx_trans_t *t = &c->prog->trans[in->a + i];
        h = (h ^ ((uint32_t)t->lo << 8 | t->hi)) * 0x9E3779B1u;
        h = (h ^ t->next) * 0x85EBCA6Bu;
        h ^= h >> 15;
    }
    return h;
}

static bool same_byte(const compiler_t *c, const rx_inst_t *x, const rx_inst_t *y) {
    if (x->b != y->b || x->back != y->back) {
        return false;
    }
    for (uint32_t i = 0; i < x->b; i++) {
        const rx_trans_t *s = &c->prog->trans[x->a + i];
        const rx_trans_t *t = &c->prog->trans[y->a + i];
        if (s->lo != t->lo || s->hi != t->hi || s->next != t->next) {
            return false;
        }
    }
    return true;
}

static void add_trans(compiler_t *c, rx_trans_t t) {
    if (c->ntrans == c->trans_cap) {
        c->trans_cap *= 2;
        rx_trans_t *trans = RX_NEW(c->mem, rx_trans_t, c->trans_cap);
        memcpy(trans, c->prog->trans, c->ntrans * sizeof *trans);
        c->prog->trans = trans;
    }
    c->prog->trans[c->ntrans++] = t;
}

/* The instruction with the transitions from `first` on, a new one or an equal
 * one there is already. */
static uint32_t byte_inst(compiler_t *c, uint32_t first) {
    rx_inst_t in = {.op = RX_I_BYTE, .back = c->back, .a = first, .b = c->ntrans - first};
    if (c->table_len * 2 >= c->table_cap) {
        uint32_t cap = c->table_cap == 0 ? 256 : c->table_cap * 2;
        uint32_t *table = RX_NEW(c->mem, uint32_t, cap);
        memset(table, 0xFF, cap * sizeof *table);
        for (uint32_t i = 0; i < c->table_cap; i++) {
            if (c->table[i] != UINT32_MAX) {
                uint32_t h = hash_byte(c, &c->prog->insts[c->table[i]]) & (cap - 1);
                while (table[h] != UINT32_MAX) {
                    h = (h + 1) & (cap - 1);
                }
                table[h] = c->table[i];
            }
        }
        c->table = table;
        c->table_cap = cap;
    }
    uint32_t h = hash_byte(c, &in) & (c->table_cap - 1);
    for (; c->table[h] != UINT32_MAX; h = (h + 1) & (c->table_cap - 1)) {
        if (same_byte(c, &c->prog->insts[c->table[h]], &in)) {
            c->ntrans = first;
            return c->table[h];
        }
    }
    uint32_t pc = emit(c, in);
    if (!c->overflow) {
        c->table[h] = pc;
        c->table_len++;
    }
    return pc;
}

static void add_encoded(xo_region_t *mem, rx_encodings_t *out, uint32_t lo, uint32_t hi) {
    if (out->len == out->cap) {
        out->cap = out->cap == 0 ? 16 : out->cap * 2;
        rx_encoded_t *items = RX_NEW(mem, rx_encoded_t, out->cap);
        if (out->len > 0) {
            memcpy(items, out->items, out->len * sizeof *items);
        }
        out->items = items;
    }
    uint8_t from[4];
    uint8_t to[4];
    rx_encoded_t *e = &out->items[out->len++];
    e->len = rx_encode(lo, from);
    (void)rx_encode(hi, to);
    for (uint32_t i = 0; i < e->len; i++) {
        e->bytes[i] = (rx_range_t){from[i], to[i]};
    }
}

/* Cuts each range where the encoding changes in length, and where a byte would
 * not run over all its values while one before it changes. */
rx_encodings_t rx_encodings(xo_region_t *mem, const rx_set_t *set) {
    static const rx_range_t lengths[] = {
        {0, 0x7F}, {0x80, 0x7FF}, {0x800, 0xD7FF}, {0xE000, 0xFFFF}, {0x10000, RX_MAX_CODE_POINT}};
    rx_encodings_t out = {0};
    for (uint32_t i = 0; i < set->len * 5; i++) {
        rx_range_t r = set->items[i / 5];
        rx_range_t within = lengths[i % 5];
        uint32_t lo = r.lo > within.lo ? r.lo : within.lo;
        uint32_t end = r.hi < within.hi ? r.hi : within.hi;
        while (lo <= end) {
            uint32_t stop = end;
            for (uint32_t bits = 6; bits <= 18 && lo > 0x7F; bits += 6) {
                uint32_t mask = (1u << bits) - 1;
                if ((lo & ~mask) == (stop & ~mask)) {
                    break;
                }
                if ((lo & mask) != 0) {
                    stop = lo | mask;
                    break;
                }
                if ((stop & mask) != mask) {
                    stop = (stop & ~mask) - 1;
                }
            }
            add_encoded(mem, &out, lo, stop);
            lo = stop + 1;
        }
    }
    return out;
}

/* An instruction that reads one of the encodings, `at` bytes of which are read
 * already. */
static uint32_t emit_encodings(compiler_t *c, const rx_encoded_t *const *all, uint32_t n,
                               uint32_t at, uint32_t next) {
    const rx_encoded_t **live = RX_NEW(c->mem, const rx_encoded_t *, n);
    rx_range_t *ranges = RX_NEW(c->mem, rx_range_t, n);
    bool cuts[257] = {false};
    for (uint32_t i = 0; i < n; i++) {
        ranges[i] = all[i]->bytes[c->back ? all[i]->len - 1 - at : at];
        cuts[ranges[i].lo] = true;
        cuts[ranges[i].hi + 1] = true;
    }
    /* Between two cuts the same encodings go on, whatever the byte is. */
    rx_trans_t found[256];
    uint32_t nfound = 0;
    for (uint32_t lo = 0; lo < 256;) {
        uint32_t hi = lo;
        while (hi < 255 && !cuts[hi + 1]) {
            hi++;
        }
        uint32_t nlive = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (ranges[i].lo <= lo && ranges[i].hi >= hi) {
                live[nlive++] = all[i];
            }
        }
        if (nlive > 0) {
            uint32_t to =
                live[0]->len == at + 1 ? next : emit_encodings(c, live, nlive, at + 1, next);
            if (nfound > 0 && found[nfound - 1].next == to && found[nfound - 1].hi + 1u == lo) {
                found[nfound - 1].hi = (uint8_t)hi;
            } else {
                found[nfound++] = (rx_trans_t){.lo = (uint8_t)lo, .hi = (uint8_t)hi, .next = to};
            }
        }
        lo = hi + 1;
    }
    uint32_t first = c->ntrans;
    for (uint32_t i = 0; i < nfound; i++) {
        add_trans(c, found[i]);
    }
    return byte_inst(c, first);
}

static uint32_t emit_set(compiler_t *c, const rx_node_t *n, uint32_t next) {
    if (n->bytes || n->set.len == 0 || n->set.items[n->set.len - 1].hi < 0x80) {
        uint32_t first = c->ntrans;
        for (uint32_t i = 0; i < n->set.len; i++) {
            add_trans(c, (rx_trans_t){.lo = (uint8_t)n->set.items[i].lo,
                                      .hi = (uint8_t)n->set.items[i].hi,
                                      .next = next});
        }
        return byte_inst(c, first);
    }
    rx_encodings_t encodings = rx_encodings(c->mem, &n->set);
    const rx_encoded_t **all = RX_NEW(c->mem, const rx_encoded_t *, encodings.len);
    for (uint32_t i = 0; i < encodings.len; i++) {
        all[i] = &encodings.items[i];
    }
    return emit_encodings(c, all, encodings.len, 0, next);
}

/* ---- Nodes ---- */

static bool can_be_empty(const rx_node_t *n) {
    switch (n->kind) {
    case RX_SET:
        return false;
    case RX_CAT:
        for (uint32_t i = 0; i < n->nkids; i++) {
            if (!can_be_empty(n->kids[i])) {
                return false;
            }
        }
        return true;
    case RX_ALT:
        for (uint32_t i = 0; i < n->nkids; i++) {
            if (can_be_empty(n->kids[i])) {
                return true;
            }
        }
        return false;
    case RX_REPEAT:
        return n->min == 0 || can_be_empty(n->kids[0]);
    case RX_GROUP:
    case RX_ATOMIC:
        return can_be_empty(n->kids[0]);
    case RX_EMPTY:
    case RX_LOOK:
    case RX_AROUND:
    case RX_BACKREF:
    case RX_KEEP:
        break;
    }
    return true;
}

static uint32_t emit_node(compiler_t *c, const rx_node_t *n, uint32_t next);

static uint32_t choice(compiler_t *c, bool greedy, uint32_t body, uint32_t next) {
    return greedy ? split(c, body, next) : split(c, next, body);
}

/* The body once or more. A round that matches nothing is the last. */
static uint32_t emit_plus(compiler_t *c, const rx_node_t *body, bool greedy, uint32_t next) {
    uint32_t again = split(c, 0, 0);
    uint32_t start = 0;
    if (can_be_empty(body)) {
        uint32_t end = emit(c, (rx_inst_t){.op = RX_I_REPEAT, .next = again, .a = next});
        uint32_t slot = c->nslots++;
        start = emit_node(c, body, end);
        start = emit(c, (rx_inst_t){.op = RX_I_SAVE, .next = start, .a = slot, .flag = true});
        c->prog->insts[end].b = start;
    } else {
        start = emit_node(c, body, again);
    }
    rx_inst_t *in = &c->prog->insts[again];
    in->next = greedy ? start : next;
    in->a = greedy ? next : start;
    return start;
}

static uint32_t emit_repeat(compiler_t *c, const rx_node_t *n, uint32_t next) {
    const rx_node_t *body = n->kids[0];
    uint32_t copies = n->min;
    if (n->max == UINT32_MAX) {
        if (n->min == 0 && !can_be_empty(body)) {
            uint32_t again = split(c, 0, 0);
            uint32_t start = emit_node(c, body, again);
            rx_inst_t *in = &c->prog->insts[again];
            in->next = n->greedy ? start : next;
            in->a = n->greedy ? next : start;
            return again;
        }
        uint32_t start = emit_plus(c, body, n->greedy, next);
        next = n->min == 0 ? choice(c, n->greedy, start, next) : start;
        copies = n->min == 0 ? 0 : n->min - 1;
    } else {
        /* x{0,2} is (x(x)?)? */
        uint32_t out = next;
        for (uint32_t i = n->min; i < n->max && !c->overflow; i++) {
            next = choice(c, n->greedy, emit_node(c, body, next), out);
        }
    }
    for (uint32_t i = 0; i < copies && !c->overflow; i++) {
        next = emit_node(c, body, next);
    }
    return next;
}

/* A program of its own for a look-around or an atomic group. */
static uint32_t emit_inner(compiler_t *c, const rx_node_t *body, bool back) {
    bool saved = c->back;
    c->back = back;
    uint32_t start = emit_node(c, body, emit(c, (rx_inst_t){.op = RX_I_MATCH}));
    c->back = saved;
    return start;
}

static uint32_t emit_node(compiler_t *c, const rx_node_t *n, uint32_t next) {
    if (c->overflow) {
        return 0;
    }
    switch (n->kind) {
    case RX_EMPTY:
        return next;
    case RX_SET:
        return emit_set(c, n, next);
    case RX_LOOK:
        c->prog->looks = true;
        c->prog->unicode_word |= !n->bytes && n->look >= RX_WORD && n->look <= RX_WORD_END_HALF;
        c->prog->final_end |= n->look == RX_FINAL_END;
        return emit(c, (rx_inst_t){.op = RX_I_LOOK, .next = next, .a = n->look, .ascii = n->bytes});
    case RX_CAT:
        for (uint32_t i = 0; i < n->nkids; i++) {
            next = emit_node(c, n->kids[c->back ? i : n->nkids - 1 - i], next);
        }
        return next;
    case RX_ALT: {
        uint32_t start = emit_node(c, n->kids[n->nkids - 1], next);
        for (uint32_t i = n->nkids - 1; i > 0; i--) {
            start = split(c, emit_node(c, n->kids[i - 1], next), start);
        }
        return start;
    }
    case RX_REPEAT:
        return emit_repeat(c, n, next);
    case RX_GROUP: {
        if (!c->groups) {
            return emit_node(c, n->kids[0], next);
        }
        uint32_t slot = n->index * 2;
        next = emit(c, (rx_inst_t){.op = RX_I_SAVE, .next = next, .a = slot + !c->back});
        next = emit_node(c, n->kids[0], next);
        return emit(c, (rx_inst_t){.op = RX_I_SAVE, .next = next, .a = slot + c->back});
    }
    case RX_AROUND: {
        uint32_t body = emit_inner(c, n->kids[0], n->behind);
        return emit(c, (rx_inst_t){
                           .op = RX_I_AROUND, .next = next, .a = body, .flag = n->negated});
    }
    case RX_ATOMIC: {
        uint32_t body = emit_inner(c, n->kids[0], c->back);
        return emit(c, (rx_inst_t){.op = RX_I_ATOMIC, .next = next, .a = body});
    }
    case RX_BACKREF:
        return emit(c, (rx_inst_t){.op = RX_I_BACKREF,
                                   .next = next,
                                   .a = n->index,
                                   .flag = n->fold,
                                   .back = c->back});
    case RX_KEEP:
        return emit(c, (rx_inst_t){.op = RX_I_SAVE, .next = next, .a = 0});
    }
    return next;
}

/* ---- Byte classes ---- */

static void number_classes(rx_prog_t *p, uint32_t ntrans) {
    bool ends[256] = {false}; /* bytes that end a class */
    ends[255] = true;
    for (uint32_t i = 0; i < ntrans; i++) {
        ends[p->trans[i].hi] = true;
        if (p->trans[i].lo > 0) {
            ends[p->trans[i].lo - 1] = true;
        }
    }
    if (p->looks) {
        /* Looks tell line terminators and the bytes of words from others. */
        static const uint8_t cuts[] = {'\n' - 1, '\n',    '\r' - 1, '\r',    '0' - 1, '9', 'A' - 1,
                                       'Z',      '_' - 1, '_',      'a' - 1, 'z',     0,   0x7F};
        for (size_t i = 0; i < sizeof cuts; i++) {
            ends[cuts[i]] = true;
        }
    }
    for (uint32_t b = 0; b < 256; b++) {
        p->classes[b] = (uint8_t)p->nclasses;
        if (ends[b]) {
            p->samples[p->nclasses++] = (uint8_t)b;
        }
    }
}

bool rx_compile(xo_region_t *mem, const rx_ast_t *ast, bool back, uint8_t term, rx_prog_t *out) {
    *out = (rx_prog_t){.back = back, .backtracks = ast->backtracks, .term = term};
    xo_region_t scratch;
    xo_region_init(&scratch);
    compiler_t c = {.mem = &scratch,
                    .prog = out,
                    .groups = !back,
                    .back = back,
                    .insts_cap = 64,
                    .trans_cap = 64,
                    .nslots = ast->ngroups * 2};
    out->insts = RX_NEW(c.mem, rx_inst_t, c.insts_cap);
    out->trans = RX_NEW(c.mem, rx_trans_t, c.trans_cap);
    out->start = emit_node(&c, ast->root, emit(&c, (rx_inst_t){.op = RX_I_MATCH}));
    /* Try here, or else one byte further on. */
    out->scan = split(&c, out->start, 0);
    uint32_t first = c.ntrans;
    add_trans(&c, (rx_trans_t){.lo = 0, .hi = 255, .next = out->scan});
    uint32_t further = byte_inst(&c, first);
    out->insts[out->scan].a = further;
    out->nslots = c.nslots;
    if (out->unicode_word) {
        (void)rx_set_class(mem, &out->words, "word", 4, true);
    }
    number_classes(out, c.ntrans);
    rx_inst_t *insts = RX_NEW(mem, rx_inst_t, out->ninsts);
    memcpy(insts, out->insts, out->ninsts * sizeof *insts);
    out->insts = insts;
    rx_trans_t *trans = RX_NEW(mem, rx_trans_t, c.ntrans);
    memcpy(trans, out->trans, c.ntrans * sizeof *trans);
    out->trans = trans;
    xo_region_destroy(&scratch);
    return !c.overflow;
}
