/*
 * runtime/regex/regex.h - Private interfaces between the parts of the regex
 * engine. What xo programs reach through `std/regex` is declared in xo_rt.h.
 *
 *   parse.c     pattern -> syntax tree
 *   unicode.c   sets of code points, `\p{..}`, case folding (tables.h)
 *   compile.c   syntax tree -> program, an NFA over bytes
 *   finder.c    what a match must hold, and a fast search for that
 *   dfa.c       runs a program as a DFA built while searching
 *   vm.c        runs a program at one place, for groups and for what a DFA
 *               cannot do: look-around, atomic groups, and backreferences
 *   regex.c     ties them together
 *
 * Without those all of it takes time linear in the text. Memory for a
 * regex comes from one region; running out of it ends the program.
 */

#ifndef XO_RUNTIME_REGEX_H
#define XO_RUNTIME_REGEX_H

#include <stddef.h>
#include <stdint.h>

#include "xo_internal.h"

#define RX_NEW(mem, type, n) ((type *)xo_region_alloc((mem), (n) * sizeof(type), alignof(type)))

/* No position: no match, or a group that took no part in one. */
static constexpr size_t RX_NONE = SIZE_MAX;

static constexpr uint32_t RX_MAX_CODE_POINT = 0x10FFFF;

/* ---- Sets of code points, or of bytes ---- */

typedef struct rx_range_t {
    uint32_t lo;
    uint32_t hi;
} rx_range_t;

typedef struct rx_set_t {
    rx_range_t *items;
    uint32_t len;
    uint32_t cap;
} rx_set_t;

void rx_set_add(xo_region_t *mem, rx_set_t *set, uint32_t lo, uint32_t hi);
void rx_set_join(xo_region_t *mem, rx_set_t *set, const rx_set_t *other);

/* Sorts the ranges and joins those that touch. */
void rx_set_normalize(rx_set_t *set);

/* Turns a set into everything up to `max` that it leaves out. */
void rx_set_negate(xo_region_t *mem, rx_set_t *set, uint32_t max);

/* Adds the other cases of every character, or only those within ASCII. */
void rx_set_fold(xo_region_t *mem, rx_set_t *set, bool unicode);

/* Adds what `\p{name}` stands for; false when there is no such property. */
bool rx_set_property(xo_region_t *mem, rx_set_t *set, const char *name, size_t len);

/* Adds what the POSIX class `name` holds, or only what is ASCII of that; false
 * when there is no such class. */
bool rx_set_class(xo_region_t *mem, rx_set_t *set, const char *name, size_t len, bool unicode);

/* Whether a normalized set holds a code point. */
bool rx_set_has(const rx_set_t *set, uint32_t cp);

/* Writes a code point as UTF-8 and returns its length. */
uint32_t rx_encode(uint32_t cp, uint8_t out[4]);

/* ---- Syntax ---- */

/* The flags of a pattern, the first five also as in `(?imsUx)`. */
enum : uint32_t {
    RX_FOLD = 1 << 0,       /* i: ignore case */
    RX_MULTILINE = 1 << 1,  /* m: ^ and $ also match at the ends of lines */
    RX_DOTALL = 1 << 2,     /* s: . matches a line terminator */
    RX_SWAP_GREED = 1 << 3, /* U: x* is lazy and x*? greedy */
    RX_VERBOSE = 1 << 4,    /* x: blanks and comments do not count */
    RX_CRLF = 1 << 5,       /* R: lines end with \r\n too */
    RX_LINES = 1 << 6,      /* l: no match crosses a line */
    RX_NUL = 1 << 7,        /* 0: lines end with NUL instead of \n */
    RX_UNICODE = 1 << 8,    /* not u: match code points, not bytes */
};

typedef enum : uint8_t {
    RX_TEXT_START,
    RX_TEXT_END,
    RX_LINE_START,
    RX_LINE_END,
    RX_CRLF_START,
    RX_CRLF_END,
    RX_WORD,
    RX_NOT_WORD,
    RX_WORD_START_HALF, /* no word before */
    RX_WORD_END_HALF,   /* no word after */
    RX_FINAL_END,       /* the end, or before a last newline */
} rx_look_t;

typedef enum : uint8_t {
    RX_EMPTY,
    RX_SET,    /* one character of `set`, or one byte when `bytes` */
    RX_LOOK,   /* `look`, by Unicode's idea of words unless `bytes` */
    RX_CAT,    /* kids, one after the other */
    RX_ALT,    /* one of the kids, the first that works */
    RX_REPEAT, /* the kid, `min` to `max` times */
    RX_GROUP,  /* the kid, recorded as group `index` */
    /* Only for the backtracker: */
    RX_AROUND,  /* whether the kid matches here, without moving */
    RX_ATOMIC,  /* the kid, never tried a second way */
    RX_BACKREF, /* what group `index` matched */
    RX_KEEP,    /* the match starts here */
} rx_kind_t;

typedef struct rx_node_t {
    rx_kind_t kind;
    rx_look_t look;
    bool bytes;
    bool greedy;
    bool fold;    /* RX_BACKREF: ignore case */
    bool behind;  /* RX_AROUND: look back */
    bool negated; /* RX_AROUND */
    uint32_t min;
    uint32_t max; /* or UINT32_MAX */
    uint32_t index;
    rx_set_t set;
    struct rx_node_t **kids;
    uint32_t nkids;
} rx_node_t;

typedef struct rx_name_t {
    const char *ptr; /* or null for a group without a name */
    uint32_t len;
} rx_name_t;

typedef struct rx_ast_t {
    const rx_node_t *root;
    rx_name_t *names; /* of each group; group 0 is the whole match */
    uint32_t ngroups;
    bool backtracks; /* holds what only the backtracker can match */
} rx_ast_t;

typedef struct rx_error_t {
    const char *msg; /* or null */
    uint32_t at;     /* how much of the pattern was read */
} rx_error_t;

bool rx_parse(xo_region_t *mem, const char *src, uint32_t len, uint32_t flags, rx_ast_t *ast,
              rx_error_t *err);

/* ---- Programs ---- */

typedef enum : uint8_t {
    RX_I_BYTE,  /* one byte: goes on where the transitions a..a+b say */
    RX_I_SPLIT, /* to `next`, or else to `a`; `b`: its number among splits */
    RX_I_SAVE,  /* records the position in slot `a`; `flag`: for a RX_I_REPEAT */
    RX_I_LOOK,  /* only where look `a` holds */
    RX_I_MATCH,
    /* Only for the backtracker: */
    RX_I_AROUND,  /* only where the program at `a` matches (or not: `flag`) */
    RX_I_ATOMIC,  /* past what the program at `a` matches */
    RX_I_BACKREF, /* past the text of group `a`; `flag`: ignore case */
    RX_I_REPEAT,  /* to `a` when nothing was matched since the save at `b`, or to `next` */
} rx_op_t;

typedef struct rx_inst_t {
    rx_op_t op;
    bool flag;
    bool back;  /* reads the text backwards */
    bool ascii; /* RX_I_LOOK: ASCII words */
    uint32_t a;
    uint32_t b;
    uint32_t next;
} rx_inst_t;

typedef struct rx_trans_t {
    uint8_t lo;
    uint8_t hi;
    uint32_t next;
} rx_trans_t;

typedef struct rx_prog_t {
    rx_inst_t *insts;
    uint32_t ninsts;
    rx_trans_t *trans;
    uint32_t start;    /* matches right here */
    uint32_t scan;     /* matches here or further on */
    uint32_t nslots;   /* two per group, then those of RX_I_REPEAT */
    uint32_t nsplits;
    bool back;         /* reads the text backwards, and records no groups */
    bool backtracks;   /* as in rx_ast_t */
    bool looks;        /* has RX_I_LOOK */
    bool unicode_word; /* has one that takes any script's letters for words */
    bool final_end;    /* has an RX_FINAL_END */
    rx_set_t words;    /* `\w`, when a look needs it */
    uint8_t term;      /* what ends a line */
    /* Bytes of one class are never told apart. */
    uint8_t classes[256];
    uint8_t samples[256];
    uint32_t nclasses;
} rx_prog_t;

/* False when the program would be too large. One that reads `back` finds where a
 * match starts, given where it ends. */
bool rx_compile(xo_region_t *mem, const rx_ast_t *ast, bool back, uint8_t term, rx_prog_t *out);

/* Where the instruction goes on after `byte`, or UINT32_MAX. */
static inline uint32_t rx_step(const rx_prog_t *prog, const rx_inst_t *in, uint8_t byte) {
    const rx_trans_t *t = &prog->trans[in->a];
    for (uint32_t i = 0; i < in->b && t[i].lo <= byte; i++) {
        if (byte <= t[i].hi) {
            return t[i].next;
        }
    }
    return UINT32_MAX;
}

/* ---- Byte sequences ---- */

/* A range of encoded characters: a range for each byte. */
typedef struct rx_encoded_t {
    uint32_t len;
    rx_range_t bytes[4];
} rx_encoded_t;

typedef struct rx_encodings_t {
    rx_encoded_t *items;
    uint32_t len;
    uint32_t cap;
} rx_encodings_t;

/* Lists how the characters of a normalized set are encoded. */
rx_encodings_t rx_encodings(xo_region_t *mem, const rx_set_t *set);

/* A set of bytes. */
typedef struct rx_bytes_t {
    uint32_t bits[8];
} rx_bytes_t;

static inline bool rx_bytes_has(const rx_bytes_t *set, uint8_t byte) {
    return (set->bits[byte >> 5] >> (byte & 31) & 1) != 0;
}

/* Text of a fixed length: one byte of each set, in order. */
typedef struct rx_seq_t {
    const rx_bytes_t *items;
    uint32_t len;
} rx_seq_t;

/* Alternatives, of which the first that fits counts. */
typedef struct rx_seqs_t {
    rx_seq_t *items;
    uint32_t len;
    bool exact;
} rx_seqs_t;

/* What every match starts with (`exact`: and is), and what every match holds.
 * Either may be empty. */
void rx_examine(xo_region_t *mem, const rx_ast_t *ast, rx_seqs_t *prefix, rx_seqs_t *inner);

static constexpr uint32_t RX_MAX_SEQS = 64;

/* Finds the first of some sequences. */
typedef struct rx_finder_t {
    rx_seqs_t seqs;
    uint64_t cost;  /* how common they seem to be */
    uint32_t at;    /* where in each of them the bytes to look for are, */
    uint32_t width; /* and how many: up to 3 */
    bool single;      /* there is one, of just these bytes at these places */
    uint8_t want[3];
    uint8_t first[9]; /* the first sequence of each bucket: they hold neighbours */
    /* The buckets with a sequence that has a byte at each place: by the byte
     * itself, and by its low and high four bits. */
    uint8_t bytes[3][256];
    uint8_t low[3][16];
    uint8_t high[3][16];
} rx_finder_t;

/* False when the sequences are too common to be worth finding. */
bool rx_finder_init(rx_finder_t *f, rx_seqs_t seqs);

/* The position of the first one in text[from..end), or RX_NONE. */
size_t rx_finder_next(const rx_finder_t *f, const uint8_t *text, size_t from, size_t end,
                      uint32_t *which);

/* ---- Searching ---- */

/* The text up to `len` is there to look at; a match lies in from..end. */
typedef struct rx_input_t {
    const uint8_t *text;
    size_t len;
    size_t from;
    size_t end;
} rx_input_t;

/* Whether the look of an instruction holds at a position. */
bool rx_look(const rx_prog_t *prog, const rx_inst_t *in, const rx_input_t *input, size_t pos);

/* `skip`, when not null, finds what every match starts with. */
typedef struct rx_dfa_t rx_dfa_t;
rx_dfa_t *rx_dfa_new(const rx_prog_t *prog, const rx_finder_t *skip);
void rx_dfa_free(rx_dfa_t *dfa);

/* Finds where the leftmost match ends, or with `any` where some match in the
 * line of the leftmost one does. */
bool rx_dfa_find_end(rx_dfa_t *dfa, const rx_input_t *in, bool any, size_t *at);

/* Finds where the match that ends at `in->end` starts. */
bool rx_dfa_find_start(rx_dfa_t *dfa, const rx_input_t *in, size_t *at);

typedef struct rx_vm_t rx_vm_t;
rx_vm_t *rx_vm_new(const rx_prog_t *prog);
void rx_vm_free(rx_vm_t *vm);

/* Matches at `in->from` and fills the first `nslots` slots with where the match
 * and its groups start and end. */
bool rx_vm_match(rx_vm_t *vm, const rx_input_t *in, size_t *slots, uint32_t nslots);

#endif
