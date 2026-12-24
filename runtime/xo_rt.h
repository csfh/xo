/*
 * runtime/xo_rt.h - Standalone C23 runtime support for xo (zero LLVM dependency).
 *
 * Overview
 * --------
 * Holds the value-formatting helpers shared between `xo run` (in-process ORC
 * LLJIT) and AOT executables produced by `xo build`, so both modes print
 * identical output for every scalar and shape type:
 *   - signed integers:   decimal (PRId64)
 *   - unsigned integers: decimal (PRIu64)
 *   - f32:               %.*g with FLT_DECIMAL_DIG (round-trips IEEE-754 binary32)
 *   - f64:               %.*g with DBL_DECIMAL_DIG (round-trips IEEE-754 binary64)
 *   - bool:              `|` for true (low bit 1), `_` for false (low bit 0)
 *   - str:               raw UTF-8 bytes (`xo_print_bytes`); double-quoted with
 *                        `\"` and `\\` escaped inside shapes and lists
 *                        (`xo_write_str_quoted`). Represented in IR/LLVM as
 *                        `{ ptr, i64 len, ptr owner }` where `owner` is NULL
 *                        for static literals and region strings, or the RC
 *                        payload pointer (= `ptr`, no extra object or drop_fn)
 *                        for RC strings.
 *   - lists:             `[e1, e2, e3]` (or `[]` if empty). Heap header
 *                        `xo_list_t` holds `{ data, len, cap, owner, region }`.
 *   - shapes:            `name{ f1: v1, f2: v2 }` (or `name{}` if empty)
 *
 * The `xo_write_*` helpers emit without a trailing newline and are called by
 * IR-generated shape printers (`xo.print.<shape_id>`) in both `xo run` and
 * `xo build`. The `xo_print_*` helpers append a newline.
 */

#ifndef XO_RUNTIME_XO_RT_H
#define XO_RUNTIME_XO_RT_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* Stream-targeted formatting helpers (shared by `xo run`). */
void xo_fprint_i64(FILE *out, int64_t val);
void xo_fprint_ui64(FILE *out, uint64_t val);
void xo_fprint_f32(FILE *out, float val);
void xo_fprint_f64(FILE *out, double val);
void xo_fprint_bool(FILE *out, uint8_t val);

/* Field-level stdout helpers without trailing newline (for shape printing). */
void xo_write_str(const char *s);
void xo_write_bytes(const char *ptr, int64_t len);
void xo_write_str_quoted(const char *ptr, int64_t len);
void xo_write_bytes_lit(const char *ptr, int64_t len);
void xo_write_locator_lit(const char *ptr, int64_t len);
void xo_write_duration(int64_t ns);
void xo_write_i64(int64_t val);
void xo_write_ui64(uint64_t val);
void xo_write_f32(float val);
void xo_write_f64(double val);
void xo_write_bool(uint8_t val);
void xo_write_nl(void);

/* Stdout helpers with trailing newline linked into AOT executables. */
void xo_print_lock(void);
void xo_print_unlock(void);
void xo_print_i64(int64_t val);
void xo_print_ui64(uint64_t val);
void xo_print_f32(float val);
void xo_print_f64(double val);
void xo_print_bool(uint8_t val);
void xo_print_bytes(const char *ptr, int64_t len);
void xo_print_bytes_lit(const char *ptr, int64_t len);
void xo_print_locator_lit(const char *ptr, int64_t len);
void xo_print_duration(int64_t ns);

/* Fat string slice ABI matching LLVM `{ ptr, i64 len, ptr owner }`. */
typedef struct xo_str_t {
    const char *ptr;
    int64_t len;
    void *owner;
} xo_str_t;

static_assert(sizeof(xo_str_t) == 3 * sizeof(void *),
              "xo_str_t ABI layout changed; update llvmgen str type");

/* Byte-wise equality and ordering for `{ ptr, i64 }` string slices (no NUL requirement). */
bool xo_str_eq(const char *a, int64_t alen, const char *b, int64_t blen);
int32_t xo_str_cmp(const char *a, int64_t alen, const char *b, int64_t blen);
int32_t xo_str_slice_check(const char *ptr, int64_t len, int64_t start, int64_t end);
bool xo_str_parse_int(const char *ptr, int64_t len, int64_t *out);
bool xo_str_parse_float(const char *ptr, int64_t len, double *out);

/*
 * Per-scope bump arena (`xo_region_t`).
 *
 * ABI contract
 * ------------
 * The header is caller-owned storage (LLVM stack-allocates it in the function
 * entry block as an opaque byte array of `XO_REGION_ABI_SIZE` bytes aligned to
 * `alignof(max_align_t)`), so a region header needs no heap allocation and has
 * a stable address.
 *
 *   offset  field       description
 *   0       head        linked list head of heap-allocated chunks (NULL if none)
 *   8       cur         current bump pointer inside the active chunk (or NULL)
 *   16      end         one-past-end pointer of the active chunk (or NULL)
 *   24      next_size   size (including header) of the next default chunk
 *
 * Chunk strategy
 * --------------
 * - First default chunk is 4 KiB including its `xo_region_chunk_t` header.
 * - Subsequent default chunks double geometrically up to 1 MiB.
 * - An allocation that does not fit in a fresh default chunk receives a
 *   dedicated chunk inserted behind `head` so bumping continues inside the
 *   current chunk (or as `head` with `cur == end == NULL` if no default chunk
 *   exists yet).
 *
 * Edge cases
 * ----------
 * - `align` must be a power of two (`0` is treated as `1`). Supports 1, 8, 16,
 *   32, and larger powers of two.
 * - Zero-size allocations (`size == 0`) return NULL without allocating a chunk.
 * - Out of memory, integer overflow, or invalid alignment prints a short
 *   message to stderr and aborts with exit status 1.
 * - `xo_region_destroy` frees every chunk and zeroes the header; it is safe on
 *   an initialized region that never allocated. Re-use requires `xo_region_init`.
 * - Nested regions are independent; each owns its own chunks.
 */
typedef struct xo_region_chunk_t xo_region_chunk_t;

/* Inline stack buffer size inside each xo_region_t (avoids malloc for small regions). */
static constexpr size_t XO_REGION_INLINE_CAP = 256;

typedef struct xo_region_t {
    xo_region_chunk_t *head;
    uint8_t *cur;
    uint8_t *end;
    size_t next_size;
    alignas(max_align_t) uint8_t inline_buf[XO_REGION_INLINE_CAP];
} xo_region_t;

static_assert(offsetof(xo_region_t, head) == 0 &&
                  offsetof(xo_region_t, cur) == sizeof(void *) &&
                  offsetof(xo_region_t, end) == 2 * sizeof(void *) &&
                  offsetof(xo_region_t, next_size) == 3 * sizeof(void *) &&
                  sizeof(xo_region_t) >= 4 * sizeof(void *) + XO_REGION_INLINE_CAP,
              "xo_region_t ABI layout changed; update llvmgen region type");

void xo_region_init(xo_region_t *r);
void *xo_region_alloc(xo_region_t *r, uint64_t size, uint64_t align);
void xo_region_destroy(xo_region_t *r);

/*
 * Refcount fallback heap for values that escape their creating region.
 *
 * A header (`count`, `drop_fn`, `raw_alloc`) sits immediately before the
 * returned payload pointer so over-aligned payloads can still be freed cleanly.
 * - `count` starts at 1.
 * - `xo_rc_retain` and `xo_rc_release` are no-ops on NULL.
 * - When `xo_rc_release` decrements `count` to 0, it calls `drop_fn(payload)`
 *   (if non-NULL) and then frees the underlying block.
 * - Refcount overflow, double-release, invalid alignment, or out of memory
 *   prints a short message to stderr and aborts with exit status 1.
 */
typedef struct xo_rc_header_t {
    _Atomic(size_t) count;
    void (*drop_fn)(void *payload);
    void *raw_alloc;
    size_t alloc_size;
} xo_rc_header_t;

static_assert(offsetof(xo_rc_header_t, count) == 0 &&
                  sizeof(xo_rc_header_t) == 4 * sizeof(void *),
              "xo_rc_header_t ABI layout changed; update llvmgen inline_rc");
void *xo_rc_alloc(uint64_t size, uint64_t align, void (*drop_fn)(void *payload));
void xo_rc_retain(void *payload);
void xo_rc_release(void *payload);
void xo_rc_release_zero(void *payload);
[[noreturn]] void xo_rc_bad_retain(void);
[[noreturn]] void xo_rc_bad_overflow(void);
[[noreturn]] void xo_rc_bad_release(void);

/*
 * Heap list header (`xo_list_t`).
 *
 * A list value is a pointer to `xo_list_t`. Element storage (`data`) is
 * allocated separately so growth can replace it without invalidating list
 * aliases.
 *   - `owner`:  NULL for region lists; `self` (the RC payload pointer) for RC
 *               lists. Retain/release operate on `owner`.
 *   - `region`: owning `xo_region_t *` for region lists (still alive whenever
 *               the list grows by region placement); NULL for RC lists.
 *
 * Region list growth allocates the new buffer from `list->region` and leaves
 * the old buffer to be freed with the region. RC list growth uses `realloc`
 * (or aligned alloc/copy/free for alignments > `alignof(max_align_t)`).
 */
typedef struct xo_list_t {
    void *data;
    int64_t len;
    int64_t cap;
    void *owner;
    xo_region_t *region;
} xo_list_t;

static_assert(sizeof(xo_list_t) == 5 * sizeof(void *),
              "xo_list_t ABI layout changed; update llvmgen list type");

xo_list_t *xo_list_new_region(xo_region_t *r, int64_t cap, uint64_t elem_size,
                              uint64_t elem_align);
xo_list_t *xo_list_new_rc(int64_t cap, uint64_t elem_size, uint64_t elem_align,
                          void (*drop_fn)(void *payload));
void xo_list_reserve(xo_list_t *list, int64_t need, uint64_t elem_size, uint64_t elem_align);
void xo_list_drop_plain(void *payload);
void xo_list_free_data(void *data);

/*
 * Heap map header (`xo_map_t`).
 *
 * Reference-semantic hash map with compact insertion-ordered entries and a
 * power-of-two open-addressed index table (`-1` empty, `-2` tombstone, `>= 0`
 * entry index). Each entry begins with `{ uint64_t hash; uint8_t alive; ... }`.
 */
typedef struct xo_map_t {
    void *entries;
    int32_t *buckets;
    int64_t len;
    int64_t used;
    int64_t entry_cap;
    int64_t bucket_cap;
    uint64_t k0;
    uint64_t k1;
    void *owner;
    xo_region_t *region;
} xo_map_t;

static_assert(sizeof(xo_map_t) == 10 * sizeof(void *),
              "xo_map_t ABI layout changed; update llvmgen map type");

uint64_t xo_map_siphash24(uint64_t k0, uint64_t k1, uint8_t tag, const void *data,
                          uint64_t len);
xo_map_t *xo_map_new_region(xo_region_t *r, uint64_t entry_size, uint64_t entry_align);
xo_map_t *xo_map_new_rc(uint64_t entry_size, uint64_t entry_align,
                        void (*drop_fn)(void *payload));
void xo_map_rehash(xo_map_t *m, int64_t new_bucket_cap, uint64_t entry_size);
void xo_map_grow_entries(xo_map_t *m, uint64_t entry_size, uint64_t entry_align);
void xo_map_free_buffers(xo_map_t *m);
void xo_map_drop_plain(void *payload);
int64_t xo_map_len(const xo_map_t *m);
int64_t xo_map_bucket_index(const xo_map_t *m, uint64_t hash);
uint8_t xo_map_seed(xo_map_t *m, uint64_t k0, uint64_t k1);
int32_t xo_map_find(const xo_map_t *m, uint64_t hash, uint64_t entry_size,
                    uint64_t key_off, const void *key_ptr,
                    bool (*eq_fn)(const void *a, const void *b));
int32_t xo_map_insert_entry(xo_map_t *m, uint64_t hash, uint64_t entry_size,
                            uint64_t entry_align, uint64_t key_off, void *key_ptr,
                            uint64_t key_size, uint64_t val_off, const void *val_ptr,
                            uint64_t val_size,
                            bool (*eq_fn)(const void *a, const void *b),
                            void (*key_drop_fn)(void *p),
                            void (*val_drop_fn)(void *p));
int32_t xo_map_remove_entry(xo_map_t *m, uint64_t hash, uint64_t entry_size,
                            uint64_t key_off, const void *key_ptr,
                            uint64_t val_off, void *out_val, uint64_t val_size,
                            bool (*eq_fn)(const void *a, const void *b),
                            void (*key_drop_fn)(void *p));
xo_list_t *xo_map_keys(const xo_map_t *m, uint64_t entry_size, uint64_t key_off,
                       uint64_t key_size, uint64_t key_align,
                       void (*elem_retain_fn)(void *p),
                       void (*drop_fn)(void *payload));
xo_list_t *xo_map_values(const xo_map_t *m, uint64_t entry_size, uint64_t val_off,
                         uint64_t val_size, uint64_t val_align,
                         void (*elem_retain_fn)(void *p),
                         void (*drop_fn)(void *payload));
xo_list_t *xo_map_entries(const xo_map_t *m, uint64_t entry_size, uint64_t key_off,
                          uint64_t key_size, uint64_t val_off, uint64_t val_size,
                          uint64_t pair_val_off, uint64_t pair_size, uint64_t pair_align,
                          void (*key_retain_fn)(void *p),
                          void (*val_retain_fn)(void *p),
                          void (*drop_fn)(void *payload));

char *xo_str_cat_region(xo_region_t *r, const char *a, int64_t alen, const char *b, int64_t blen,
                        int64_t *out_len);
char *xo_str_cat_rc(const char *a, int64_t alen, const char *b, int64_t blen, int64_t *out_len);
char *xo_str_case_region(xo_region_t *r, const char *ptr, int64_t len, uint8_t to_upper);
char *xo_str_case_rc(const char *ptr, int64_t len, uint8_t to_upper);
char *xo_str_repeat_region(xo_region_t *r, const char *ptr, int64_t len, int64_t n,
                           int64_t *out_len);
char *xo_str_repeat_rc(const char *ptr, int64_t len, int64_t n, int64_t *out_len);
char *xo_str_join_region(xo_region_t *r, const xo_list_t *parts, const char *sep, int64_t sep_len,
                         int64_t *out_len);
char *xo_str_join_rc(const xo_list_t *parts, const char *sep, int64_t sep_len, int64_t *out_len);

/*
 * Caller-owned growable scratch string builder used by interpolated strings
 * (`str.build`). Shares exact number/bool/quoted-str formatting with
 * `xo_write_*`.
 *
 * `finish_region` copies the finished bytes into `r` (owner = NULL);
 * `finish_rc` copies them into `xo_rc_alloc(len, 1, NULL)` (owner = ptr).
 * Both free the scratch buffer and return NULL with `*out_len = 0` for empty
 * strings.
 */
typedef struct xo_strbuf_t {
    char *data;
    size_t len;
    size_t cap;
} xo_strbuf_t;

static_assert(sizeof(xo_strbuf_t) == 3 * sizeof(void *),
              "xo_strbuf_t ABI layout changed; update llvmgen strbuf type");

void xo_strbuf_init(xo_strbuf_t *sb);
void xo_strbuf_str(xo_strbuf_t *sb, const char *s);
void xo_strbuf_bytes(xo_strbuf_t *sb, const char *ptr, int64_t len);
void xo_strbuf_str_quoted(xo_strbuf_t *sb, const char *ptr, int64_t len);
void xo_strbuf_bytes_lit(xo_strbuf_t *sb, const char *ptr, int64_t len);
void xo_strbuf_locator_lit(xo_strbuf_t *sb, const char *ptr, int64_t len);
void xo_strbuf_duration(xo_strbuf_t *sb, int64_t ns);
void xo_strbuf_i64(xo_strbuf_t *sb, int64_t val);
void xo_strbuf_ui64(xo_strbuf_t *sb, uint64_t val);
void xo_strbuf_f32(xo_strbuf_t *sb, float val);
void xo_strbuf_f64(xo_strbuf_t *sb, double val);
void xo_strbuf_bool(xo_strbuf_t *sb, uint8_t val);
char *xo_strbuf_finish_region(xo_strbuf_t *sb, xo_region_t *r, int64_t *out_len);
char *xo_strbuf_finish_rc(xo_strbuf_t *sb, int64_t *out_len);
void xo_strbuf_eprint_destroy(xo_strbuf_t *sb);
void xo_strbuf_destroy(xo_strbuf_t *sb);

/*
 * Disabled-by-default runtime allocation counters for `xo run -p` and
 * `xo bench`. Guarded by a single static flag in `xo_rt.c` so normal runs
 * pay only one predicted-not-taken branch per runtime allocation op.
 */
typedef struct xo_rt_stats_t {
    uint64_t region_inits;
    uint64_t region_allocs;
    uint64_t region_bytes;
    uint64_t region_chunks;
    uint64_t rc_allocs;
    uint64_t rc_bytes;
    uint64_t rc_retains;
    uint64_t rc_releases;
    uint64_t rc_frees;
    uint64_t peak_bytes;
} xo_rt_stats_t;

/* Exported so inline LLVM IR RC fast paths can keep stats exact when enabled. */
extern uint8_t xo_rt_stats_enabled;

void xo_rt_stats_reset(bool enable);
xo_rt_stats_t xo_rt_stats_get(void);

/*
 * Live-byte heap accounting, memory-limit enforcement, and stack-overflow guard.
 * `limit == 0` disables enforcement while keeping live/peak tracking active.
 * `xo_rt_mem_reset()` zeroes live and peak counters while preserving `limit`.
 */
void xo_rt_mem_set_limit(size_t bytes);
size_t xo_rt_mem_limit(void);
size_t xo_rt_mem_live(void);
size_t xo_rt_mem_peak(void);
void xo_rt_mem_reset(void);

bool xo_rt_parse_mem_limit(const char *spec, uint64_t avail_bytes, size_t *out_bytes,
                           char *err_buf, size_t err_cap);
uint64_t xo_rt_detect_avail_mem(void);
size_t xo_rt_default_run_mem_limit(void);

void xo_rt_install_stack_guard(void);
void xo_rt_aot_init(void);

/*
 * Thread-safe, address-stable indirect function-pointer dispatch table for
 * Erlang-style hot code swapping (`xo run --watch` and `xo_hotswap_t`).
 *
 * Slots are allocated in fixed-size heap chunks (`XO_FN_SLOT_CHUNK` entries
 * per chunk) that never move or realloc, so `&slot` pointers returned by
 * `xo_fn_slot_addr()` remain valid for the lifetime of the table (until
 * `xo_fn_table_reset()`).
 *
 * Zero overhead on normal `xo run` / `xo bench` / `xo build`, which call
 * `xo.h.<hex>` directly and never reference the dispatch table.
 */
static constexpr uint32_t XO_FN_SLOT_CHUNK = 1024;
static constexpr uint32_t XO_FN_SLOT_NONE = UINT32_MAX;

uint32_t xo_fn_slot_alloc(void *initial_fn);
_Atomic(void *) *xo_fn_slot_addr(uint32_t slot_id);
void xo_fn_slot_store(uint32_t slot_id, void *fn);
void *xo_fn_slot_load(uint32_t slot_id);
void xo_fn_table_reset(void);

/*
 * Shutdown coordination and monotonic time helpers backing `std/time`.
 * `xo_sleep_ms()` sleeps up to `ms` milliseconds, returning early when a
 * shutdown signal requests stop (`xo_rt_request_stop()`).
 */
void xo_rt_request_stop(void);
void xo_rt_clear_stop(void);
int xo_rt_stop_requested(void);
void xo_rt_set_stop_hook(void (*hook)(void));
void xo_sleep_ms(int64_t ms);
int64_t xo_now_ms(void);

/*
 * Program arguments (without the program's name), environment, files,
 * standard streams, and byte search (runtime/xo_sys.c). The calling
 * convention of everything but `xo_rt_set_*` is in src/types/rtcall.h.
 */
void xo_rt_set_args(int argc, char **argv);
void xo_rt_set_main_args(int argc, char **argv);
xo_list_t *xo_os_args(void (*drop_fn)(void *payload));
uint8_t xo_os_env(const char *name, int64_t name_len, xo_str_t *out);
uint8_t xo_fs_read(const char *path, int64_t path_len, int64_t max, xo_str_t *out);
uint8_t xo_fs_map(const char *path, int64_t path_len, xo_str_t *out);
uint8_t xo_fs_list(const char *path, int64_t path_len, void (*drop_fn)(void *payload),
                   xo_list_t **out, xo_str_t *err_out);
int64_t xo_fs_kind(const char *path, int64_t path_len);
xo_list_t *xo_fs_stat(const char *path, int64_t path_len, void (*drop_fn)(void *payload));
uint8_t xo_os_run(const char *args, int64_t args_len, const char *input, int64_t input_len,
                  xo_str_t *out);
int64_t xo_time_ns(void);
uint8_t xo_str_cut(const char *ptr, int64_t len, int64_t start, int64_t end, xo_str_t *out);
uint8_t xo_str_of_byte(int64_t byte, xo_str_t *out);
uint8_t xo_str_decode(const char *ptr, int64_t len, const char *from, int64_t from_len,
                      xo_str_t *out);
uint8_t xo_fs_real(const char *path, int64_t path_len, xo_str_t *out);
uint8_t xo_io_read(xo_str_t *out);
uint8_t xo_io_read_lines(xo_str_t *out);
void xo_io_hold(void);
void xo_os_limit_threads(int64_t n);
xo_list_t *xo_io_held(void (*drop_fn)(void *payload));
void xo_io_write(int64_t fd, const char *ptr, int64_t len, void *owner, int64_t start, int64_t end);
int64_t xo_io_is_tty(int64_t fd);
int64_t xo_str_find(const char *ptr, int64_t len, const char *needle, int64_t needle_len,
                    int64_t from);
int64_t xo_str_find_byte(const char *ptr, int64_t len, int64_t byte, int64_t from);
int64_t xo_str_find_last_byte(const char *ptr, int64_t len, int64_t byte, int64_t end);
int64_t xo_str_count_byte(const char *ptr, int64_t len, int64_t byte, int64_t start,
                          int64_t end);

/*
 * Regular expressions (runtime/regex/), in the same calling convention. A
 * compiled regex is a string only this module can read.
 */
uint8_t xo_regex_compile(const char *pattern, int64_t len, const char *flags, int64_t nflags,
                         xo_str_t *out);
xo_list_t *xo_regex_names(const char *re, int64_t re_len, void (*drop_fn)(void *payload));
int64_t xo_regex_has(const char *re, int64_t re_len, const char *text, int64_t len, int64_t from);
xo_list_t *xo_regex_matches(const char *re, int64_t re_len, const char *text, int64_t len,
                            int64_t from, int64_t end, int64_t nslots, int64_t max,
                            void (*drop_fn)(void *payload));
xo_list_t *xo_regex_lines(const char *re, int64_t re_len, const char *text, int64_t len,
                          int64_t from, int64_t end, int64_t max, void (*drop_fn)(void *payload));

/*
 * A failed contract check: flushes stdout, writes `msg` (`len` bytes: file,
 * line and clause) to stderr and exits with status 1.
 */
[[noreturn]] void xo_rt_contract_fail(const char *msg, int64_t len);

/* Flags an unhandled `!` error return from `<main>` (exits with status 1). */
void xo_set_err_exit(void);
int xo_take_err_exit(void);

/*
 * Concurrent task pool, task handles, and per-thread join-block frames
 * (`+` spawn and `-` join).
 *
 * A spawned task allocates two objects:
 *   1. An internal refcounted `xo_task_t` holding the worker state, outcome,
 *      stored result/error bytes, and completion condition variable.
 *   2. A user-visible RC handle (`xo_task_handle_t`) whose drop function marks
 *      the task detached and drops the handle's reference to `xo_task_t`.
 *
 * `XO_TYPE_HASH_STR` is the pinned 64-bit structural type hash for `str`,
 * shared between LLVM codegen and `xo_task_frame_exit_task()` when synthesizing
 * `"task failed: <child error>"`.
 */
static constexpr uint64_t XO_TYPE_HASH_STR = 0x7374725f786f3031ULL;
static constexpr uint8_t XO_TASK_OK = 0;
static constexpr uint8_t XO_TASK_ERR = 1;

typedef struct xo_task_t xo_task_t;
typedef void (*xo_task_runner_fn)(xo_task_t *task, void *env);

/*
 * Caller-owned stack frame pushed for each running `- { ... }` join block and
 * for each task's own implicit child-ownership frame.
 */
typedef struct xo_join_frame_t {
    struct xo_join_frame_t *prev;
    xo_task_t **tasks;
    size_t len;
    size_t cap;
    xo_task_t *inline_tasks[8];
} xo_join_frame_t;

static_assert(sizeof(xo_join_frame_t) == 12 * sizeof(void *),
              "xo_join_frame_t ABI layout changed; update llvmgen join frame type");

void *xo_task_spawn(xo_task_runner_fn runner, void *env);
void xo_task_complete_ok(xo_task_t *task, const void *val, size_t val_size,
                         void (*drop_fn)(void *val_ptr));
void xo_task_complete_err(xo_task_t *task, const void *val, size_t val_size,
                          uint64_t err_hash, void (*drop_fn)(void *val_ptr),
                          xo_strbuf_t *fmt_sb, uint8_t is_str);
uint8_t xo_task_join(void *handle_payload, void *out_buf, size_t out_cap,
                     uint64_t *out_err_hash);
void xo_task_frame_enter(xo_join_frame_t *frame);
uint8_t xo_task_frame_exit(xo_join_frame_t *frame, void *out_buf, size_t out_cap,
                           uint64_t *out_err_hash);
void xo_task_frame_exit_discard(xo_join_frame_t *frame);
uint8_t xo_task_frame_exit_task(xo_join_frame_t *frame, xo_task_t *parent_task);
int xo_task_shutdown(int exit_code);

#endif
