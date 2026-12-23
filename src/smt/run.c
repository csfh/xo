/*
 * smt/run.c - Running a function on a solver counterexample.
 *
 * When z3 returns `sat` with no encoder doubt, the function is evaluated on
 * the active model's concrete arguments in a bounded, side-effect-free IR
 * interpreter. Only a run that reaches and breaks the obligation under test
 * counts as `FAIL`; a counterexample that passes (or stops elsewhere because
 * a loop invariant or callee contract said too little) becomes `unknown`.
 */

#include "smt/internal.h"

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "xo_rt.h"

static constexpr uint32_t MAX_STEPS = 200000;
static constexpr uint32_t MAX_CALL_DEPTH = 128;
static constexpr uint32_t MAX_DECODE_DEPTH = 32;
static constexpr size_t SMALL_ENTRY_LIST_LEN = 64;
static constexpr size_t MAX_ENTRY_LIST_LEN = 4096;
static constexpr size_t MAX_LIST_CAP = 65536;

typedef struct run_val_t run_val_t;
typedef struct run_list_t run_list_t;
typedef struct run_map_entry_t run_map_entry_t;
typedef struct run_map_t run_map_t;

struct run_list_t {
    run_val_t *items;
    size_t len;
    size_t cap;
};

struct run_val_t {
    union {
        bool b;
        uint64_t u;
        double f;
        struct {
            const char *ptr;
            size_t len;
        } str;
        run_list_t *list;
        run_map_t *map;
        run_val_t *fields;
        struct {
            uint32_t tag;
            run_val_t *payload;
        } sum;
        struct {
            uint32_t target;
            run_val_t *captures;
            uint32_t ncaptures;
        } fn;
        run_val_t *cell;
    };
};

struct run_map_entry_t {
    run_val_t key;
    run_val_t val;
    bool alive;
};

struct run_map_t {
    run_map_entry_t *entries;
    size_t len;
    size_t used;
    size_t cap;
    uint64_t k0;
    uint64_t k1;
};

typedef struct entry_list_t {
    type_id_t type;
    const char *ref;
    run_list_t *list;
} entry_list_t;

typedef array_t(entry_list_t) entry_list_array_t;

typedef struct entry_map_t {
    type_id_t type;
    const char *ref;
    run_map_t *map;
} entry_map_t;

typedef array_t(entry_map_t) entry_map_array_t;

typedef struct run_ctx_t {
    arena_t *arena;
    const smt_program_t *prog;
    const ir_module_t *mod;
    const smt_script_t *script;
    smt_solver_t *z3;
    smt_site_t target;

    entry_list_array_t entry_lists;
    entry_map_array_t entry_maps;
    smt_sb_t overlong;
    uint32_t map_witness_groups;
    bool clamped_lists;
    bool map_witnesses_ready;
    uint32_t steps;
    uint32_t depth;
    uint32_t top_inst;
    bool in_top_invariant;
    bool checking_entry_invariants;

    bool stopped;
    smt_run_t outcome;
} run_ctx_t;

/* ---- Integer & type helpers ---- */

static uint32_t int_bits(type_id_t ty) {
    return type_is_int(ty) ? 8u << ((ty - TYPE_I8) % 4) : 64u;
}

static uint64_t int_mask(type_id_t ty) {
    uint32_t bits = int_bits(ty);
    return bits < 64 ? (UINT64_C(1) << bits) - 1 : UINT64_MAX;
}

static uint64_t mask_int(uint64_t u, type_id_t ty) {
    return u & int_mask(ty);
}

static int64_t sign_ext(uint64_t u, type_id_t ty) {
    uint32_t bits = int_bits(ty);
    u &= int_mask(ty);
    if (bits < 64 && (u & (UINT64_C(1) << (bits - 1))) != 0) {
        u |= ~int_mask(ty);
    }
    int64_t s = 0;
    memcpy(&s, &u, sizeof s);
    return s;
}

static bool list_index_ok(const run_list_t *list, run_val_t idx_val, type_id_t idx_ty,
                          size_t *out) {
    if (list == nullptr) {
        return false;
    }
    type_id_t ity = type_is_int(idx_ty) ? idx_ty : TYPE_I64;
    if (type_is_signed_int(ity)) {
        int64_t s = sign_ext(idx_val.u, ity);
        if (s < 0 || (uint64_t)s >= list->len) {
            return false;
        }
        *out = (size_t)s;
        return true;
    }
    uint64_t u = mask_int(idx_val.u, ity);
    if (u >= list->len) {
        return false;
    }
    *out = (size_t)u;
    return true;
}

static str_t shape_field_name(const ir_module_t *mod, shape_id_t sid, uint32_t field_index) {
    const shape_info_t *shape = &mod->shapes->items[sid];
    for (size_t i = 0; i < shape->members.len; i++) {
        const shape_member_t *m = &shape->members.items[i];
        if (m->kind == MEMBER_FIELD && m->field_index == field_index) {
            return m->name;
        }
    }
    return STR("?");
}

static void stop_run(run_ctx_t *ctx, smt_run_t outcome) {
    if (!ctx->stopped) {
        ctx->stopped = true;
        ctx->outcome = outcome;
    }
}

static void trap_site(run_ctx_t *ctx, bool active, smt_site_kind_t kind, uint32_t fn_id,
                      uint32_t inst, uint32_t clause) {
    if (ctx->checking_entry_invariants) {
        stop_run(ctx, SMT_RUN_INCONCLUSIVE);
        return;
    }
    bool match = active && ctx->target.kind == kind && ctx->target.top_inst == ctx->top_inst &&
                 ctx->target.fn_id == fn_id && ctx->target.inst == inst &&
                 (kind == SMT_SITE_DIV_ZERO || kind == SMT_SITE_DIV_OVERFLOW ||
                  kind == SMT_SITE_BOUNDS || ctx->target.clause == clause);
    stop_run(ctx, match ? SMT_RUN_FAILED : SMT_RUN_PASSED);
}

/* ---- Model value decoding ---- */

static bool parse_u64_digits(const char *s, uint64_t *out) {
    if (*s < '0' || *s > '9') {
        return false;
    }
    uint64_t v = 0;
    for (; *s != '\0'; s++) {
        if (*s < '0' || *s > '9') {
            return false;
        }
        uint64_t d = (uint64_t)(*s - '0');
        if (v > (UINT64_MAX - d) / 10) {
            return false;
        }
        v = v * 10 + d;
    }
    *out = v;
    return true;
}

static bool parse_smt_int(const char *s, type_id_t ty, uint64_t *out) {
    if (s == nullptr) {
        return false;
    }
    if (strncmp(s, "(- ", 3) == 0) {
        size_t len = strlen(s);
        if (len < 5 || s[len - 1] != ')') {
            return false;
        }
        char buf[32];
        size_t dlen = len - 4;
        if (dlen == 0 || dlen >= sizeof buf) {
            return false;
        }
        memcpy(buf, s + 3, dlen);
        buf[dlen] = '\0';
        uint64_t mag = 0;
        if (!parse_u64_digits(buf, &mag)) {
            return false;
        }
        *out = mask_int(UINT64_C(0) - mag, ty);
        return true;
    }
    uint64_t v = 0;
    if (!parse_u64_digits(s, &v)) {
        return false;
    }
    *out = mask_int(v, ty);
    return true;
}

/* Decodes a `\uXXXX` or `\u{X...}` escape at `p`; returns consumed length or 0. */
static size_t decode_escape(const char *p, size_t n, uint32_t *code) {
    if (n < 3 || p[0] != '\\' || p[1] != 'u') {
        return 0;
    }
    bool braced = p[2] == '{';
    size_t i = braced ? 3 : 2;
    size_t end = braced ? i + 6 : i + 4;
    size_t start = i;
    *code = 0;
    for (; i < n && i < end; i++) {
        char c = p[i];
        uint32_t d = c >= '0' && c <= '9'   ? (uint32_t)(c - '0')
                     : c >= 'a' && c <= 'f' ? (uint32_t)(c - 'a' + 10)
                     : c >= 'A' && c <= 'F' ? (uint32_t)(c - 'A' + 10)
                                            : UINT32_MAX;
        if (d == UINT32_MAX) {
            break;
        }
        *code = *code * 16 + d;
    }
    if (braced) {
        return i > start && i < n && p[i] == '}' ? i + 1 : 0;
    }
    return i == end ? i : 0;
}

static bool parse_smt_string(arena_t *arena, const char *lit, run_val_t *out) {
    if (lit == nullptr) {
        return false;
    }
    size_t n = strlen(lit);
    if (n < 2 || lit[0] != '"' || lit[n - 1] != '"') {
        return false;
    }
    char *bytes = arena_alloc(arena, n);
    if (bytes == nullptr) {
        return false;
    }
    size_t len = 0;
    for (size_t i = 1; i + 1 < n; i++) {
        uint32_t code = 0;
        size_t esc = decode_escape(lit + i, n - 1 - i, &code);
        if (esc > 0) {
            if (code > 0xFF) {
                return false;
            }
            bytes[len++] = (char)(unsigned char)code;
            i += esc - 1;
            continue;
        }
        if (lit[i] == '"' && i + 2 < n && lit[i + 1] == '"') {
            bytes[len++] = '"';
            i++;
            continue;
        }
        bytes[len++] = lit[i];
    }
    bytes[len] = '\0';
    out->str.ptr = len > 0 ? bytes : "";
    out->str.len = len;
    return true;
}

static bool default_val(run_ctx_t *ctx, type_id_t type, uint32_t depth, run_val_t *out) {
    const ir_module_t *mod = ctx->mod;
    if (depth > MAX_DECODE_DEPTH) {
        return false;
    }
    *out = (run_val_t){0};
    if (type == TYPE_UNIT || type == TYPE_BOOL || type_is_int(type) || type_is_float(type) ||
        type == TYPE_DURATION) {
        return true;
    }
    if (type_is_str_like(type)) {
        out->str.ptr = "";
        out->str.len = 0;
        return true;
    }
    if (type_is_list(mod->types, type)) {
        run_list_t *list = arena_new(ctx->arena, run_list_t);
        if (list == nullptr) {
            return false;
        }
        out->list = list;
        return true;
    }
    if (type_is_map(mod->types, type)) {
        run_map_t *m = arena_new(ctx->arena, run_map_t);
        if (m == nullptr) {
            return false;
        }
        m->k0 = UINT64_C(0x0706050403020100);
        m->k1 = UINT64_C(0x0f0e0d0c0b0a0908);
        out->map = m;
        return true;
    }
    if (type_is_tuple(mod->types, type)) {
        const tuple_sig_t *ts = type_tuple_sig(mod->types, type);
        if (ts == nullptr) {
            return false;
        }
        run_val_t *fields =
            arena_alloc_zeroed(ctx->arena, ((size_t)ts->nelems + 1) * sizeof *fields);
        if (fields == nullptr) {
            return false;
        }
        for (uint32_t i = 0; i < ts->nelems; i++) {
            if (!default_val(ctx, ts->elems[i], depth + 1, &fields[i])) {
                return false;
            }
        }
        out->fields = fields;
        return true;
    }
    if (type_is_shape(mod->types, type)) {
        shape_id_t sid = type_shape_id(mod->types, type);
        uint32_t nfields = mod->shapes->items[sid].nfields;
        run_val_t *fields = arena_alloc_zeroed(ctx->arena, ((size_t)nfields + 1) * sizeof *fields);
        if (fields == nullptr) {
            return false;
        }
        for (uint32_t f = 0; f < nfields; f++) {
            if (!default_val(ctx, ir_field_type(mod, sid, f), depth + 1, &fields[f])) {
                return false;
            }
        }
        out->fields = fields;
        return true;
    }
    if (type_is_sum(mod->types, type)) {
        run_val_t *pay = arena_new(ctx->arena, run_val_t);
        if (pay == nullptr) {
            return false;
        }
        type_id_t vty = type_sum_variant_type(mod->types, type, 0);
        if (vty != TYPE_UNIT && !default_val(ctx, vty, depth + 1, pay)) {
            return false;
        }
        out->sum.tag = 0;
        out->sum.payload = pay;
        return true;
    }
    out->fn.target = INSTANCE_NONE;
    return true;
}

static const char *run_key_sort(run_ctx_t *ctx, type_id_t type) {
    if (type == TYPE_BOOL || type == TYPE_UNIT) {
        return "Bool";
    }
    if (type_is_str_like(type)) {
        return "String";
    }
    if (type_is_int(type) || type == TYPE_DURATION) {
        return "Int";
    }
    return type < ctx->mod->types->types.len ? ctx->script->sorts[type] : nullptr;
}

static void emit_key_type_bounds(run_ctx_t *ctx, const char *term, type_id_t type,
                                 const char *guard, uint32_t depth) {
    const ir_module_t *mod = ctx->mod;
    if (depth > MAX_DECODE_DEPTH) {
        return;
    }
    if (type_is_int(type)) {
        const char *lo = nullptr;
        const char *hi = nullptr;
        const char *span = nullptr;
        smt_int_bounds(type, &lo, &hi, &span);
        if (strcmp(guard, "true") == 0) {
            smt_sb_printf(&ctx->overlong, "(assert (and (<= %s %s) (<= %s %s)))\n", lo, term, term,
                          hi);
        } else {
            smt_sb_printf(&ctx->overlong, "(assert (=> %s (and (<= %s %s) (<= %s %s))))\n", guard,
                          lo, term, term, hi);
        }
    } else if (type_is_tuple(mod->types, type)) {
        const tuple_sig_t *ts = type_tuple_sig(mod->types, type);
        const char *sort = run_key_sort(ctx, type);
        if (ts == nullptr || sort == nullptr) {
            return;
        }
        for (uint32_t i = 0; i < ts->nelems; i++) {
            const char *sub = smt_fmt(ctx->arena, "(f%" PRIu32 ".%s %s)", i, sort, term);
            emit_key_type_bounds(ctx, sub, ts->elems[i], guard, depth + 1);
        }
    } else if (type_is_sum(mod->types, type)) {
        const char *sort = run_key_sort(ctx, type);
        if (sort == nullptr) {
            return;
        }
        uint32_t nv = type_sum_variant_count(mod->types, type);
        for (uint32_t v = 0; v < nv; v++) {
            type_id_t vty = type_sum_variant_type(mod->types, type, v);
            if (vty == TYPE_UNIT) {
                continue;
            }
            const char *is = smt_fmt(ctx->arena, "((_ is c%" PRIu32 ".%s) %s)", v, sort, term);
            const char *g = strcmp(guard, "true") == 0
                                ? is
                                : smt_fmt(ctx->arena, "(and %s %s)", guard, is);
            const char *sub = smt_fmt(ctx->arena, "(v%" PRIu32 ".%s %s)", v, sort, term);
            emit_key_type_bounds(ctx, sub, vty, g, depth + 1);
        }
    }
}

static bool decode_term(run_ctx_t *ctx, const char *term, type_id_t type, uint32_t depth,
                        run_val_t *out) {
    const ir_module_t *mod = ctx->mod;
    if (depth > MAX_DECODE_DEPTH || term == nullptr) {
        return false;
    }
    *out = (run_val_t){0};
    if (type == TYPE_UNIT) {
        return true;
    }
    if (type == TYPE_BOOL) {
        const char *ans = smt_eval(ctx->arena, ctx->z3, term);
        if (ans == nullptr) {
            return false;
        }
        if (strcmp(ans, "true") == 0) {
            out->b = true;
            return true;
        }
        if (strcmp(ans, "false") == 0) {
            out->b = false;
            return true;
        }
        return false;
    }
    if (type_is_int(type)) {
        return parse_smt_int(smt_eval(ctx->arena, ctx->z3, term), type, &out->u);
    }
    if (type_is_float(type)) {
        out->f = 0.0;
        return true;
    }
    if (type_is_str_like(type)) {
        return parse_smt_string(ctx->arena, smt_eval(ctx->arena, ctx->z3, term), out);
    }
    if (type_is_shape(mod->types, type)) {
        shape_id_t sid = type_shape_id(mod->types, type);
        uint32_t nfields = mod->shapes->items[sid].nfields;
        run_val_t *fields = arena_alloc_zeroed(ctx->arena, ((size_t)nfields + 1) * sizeof *fields);
        if (fields == nullptr) {
            return false;
        }
        for (uint32_t f = 0; f < nfields; f++) {
            str_t fname = shape_field_name(mod, sid, f);
            const char *sub =
                smt_fmt(ctx->arena, "(%s.%.*s %s)", ctx->prog->shapes[sid], STR_ARG(fname), term);
            if (!decode_term(ctx, sub, ir_field_type(mod, sid, f), depth + 1, &fields[f])) {
                return false;
            }
        }
        out->fields = fields;
        return true;
    }
    if (type_is_tuple(mod->types, type)) {
        const tuple_sig_t *ts = type_tuple_sig(mod->types, type);
        const char *sort =
            type < mod->types->types.len ? ctx->script->sorts[type] : nullptr;
        if (ts == nullptr) {
            return false;
        }
        if (sort == nullptr) {
            return default_val(ctx, type, depth + 1, out);
        }
        run_val_t *fields =
            arena_alloc_zeroed(ctx->arena, ((size_t)ts->nelems + 1) * sizeof *fields);
        if (fields == nullptr) {
            return false;
        }
        for (uint32_t i = 0; i < ts->nelems; i++) {
            const char *sub = smt_fmt(ctx->arena, "(f%" PRIu32 ".%s %s)", i, sort, term);
            if (!decode_term(ctx, sub, ts->elems[i], depth + 1, &fields[i])) {
                return false;
            }
        }
        out->fields = fields;
        return true;
    }
    if (type_is_sum(mod->types, type)) {
        const char *sort =
            type < mod->types->types.len ? ctx->script->sorts[type] : nullptr;
        if (sort == nullptr) {
            return default_val(ctx, type, depth + 1, out);
        }
        uint32_t nv = type_sum_variant_count(mod->types, type);
        uint32_t chosen = UINT32_MAX;
        for (uint32_t v = 0; v < nv; v++) {
            const char *is =
                smt_fmt(ctx->arena, "((_ is c%" PRIu32 ".%s) %s)", v, sort, term);
            const char *ans = smt_eval(ctx->arena, ctx->z3, is);
            if (ans == nullptr) {
                return false;
            }
            if (strcmp(ans, "true") == 0) {
                chosen = v;
                break;
            }
        }
        if (chosen == UINT32_MAX) {
            return false;
        }
        run_val_t *pay = arena_new(ctx->arena, run_val_t);
        if (pay == nullptr) {
            return false;
        }
        type_id_t vty = type_sum_variant_type(mod->types, type, chosen);
        if (vty != TYPE_UNIT) {
            const char *sub =
                smt_fmt(ctx->arena, "(v%" PRIu32 ".%s %s)", chosen, sort, term);
            if (!decode_term(ctx, sub, vty, depth + 1, pay)) {
                return false;
            }
        }
        out->sum.tag = chosen;
        out->sum.payload = pay;
        return true;
    }
    if (type_is_list(mod->types, type)) {
        const char *ref = smt_eval(ctx->arena, ctx->z3, term);
        if (ref == nullptr || *ref == '\0') {
            return false;
        }
        for (size_t i = 0; i < ctx->entry_lists.len; i++) {
            const entry_list_t *el = &ctx->entry_lists.items[i];
            if (el->type == type && strcmp(el->ref, ref) == 0) {
                out->list = el->list;
                return true;
            }
        }
        type_id_t elem = type_list_elem(mod->types, type);
        uint32_t list_idx = smt_list_index(ctx->prog, elem);
        uint64_t len = 0;
        if (list_idx != UINT32_MAX && ctx->script->len0[list_idx] != nullptr) {
            const char *len_expr =
                smt_fmt(ctx->arena, "(select %s %s)", ctx->script->len0[list_idx], term);
            const char *len_ans = smt_eval(ctx->arena, ctx->z3, len_expr);
            if (len_ans == nullptr) {
                return false;
            }
            bool parsed = parse_u64_digits(len_ans, &len);
            if (!ctx->clamped_lists && (!parsed || len > SMALL_ENTRY_LIST_LEN)) {
                smt_sb_printf(&ctx->overlong, "(assert (<= %s 16))\n", len_expr);
                return false;
            }
            if (!parsed || len > MAX_ENTRY_LIST_LEN) {
                return false;
            }
        }
        run_list_t *list = arena_new(ctx->arena, run_list_t);
        run_val_t *items =
            len > 0 ? arena_alloc_zeroed(ctx->arena, (size_t)len * sizeof *items) : nullptr;
        if (list == nullptr || (len > 0 && items == nullptr)) {
            return false;
        }
        *list = (run_list_t){.items = items, .len = (size_t)len, .cap = (size_t)len};
        entry_list_t entry = {.type = type, .ref = ref, .list = list};
        if (!array_push(ctx->arena, &ctx->entry_lists, entry)) {
            return false;
        }
        const char *data0 =
            list_idx != UINT32_MAX ? ctx->script->data0[list_idx] : nullptr;
        for (uint64_t k = 0; k < len; k++) {
            bool ok = false;
            if (data0 != nullptr) {
                const char *elem_expr =
                    smt_fmt(ctx->arena, "(select (select %s %s) %" PRIu64 ")", data0, term, k);
                ok = decode_term(ctx, elem_expr, elem, depth + 1, &items[k]);
            } else {
                ok = default_val(ctx, elem, depth + 1, &items[k]);
            }
            if (!ok) {
                return false;
            }
        }
        out->list = list;
        return true;
    }
    if (type_is_map(mod->types, type)) {
        const char *ref = smt_eval(ctx->arena, ctx->z3, term);
        if (ref == nullptr || *ref == '\0') {
            return false;
        }
        for (size_t i = 0; i < ctx->entry_maps.len; i++) {
            const entry_map_t *em = &ctx->entry_maps.items[i];
            if (em->type == type && strcmp(em->ref, ref) == 0) {
                out->map = em->map;
                return true;
            }
        }
        const map_sig_t *ms = type_map_sig(mod->types, type);
        uint32_t mi = smt_map_index(ctx->prog, type);
        if (ms == nullptr) {
            return false;
        }
        uint64_t len = 0;
        const char *len_expr = nullptr;
        if (mi != UINT32_MAX && ctx->script->mlen0[mi] != nullptr) {
            len_expr = smt_fmt(ctx->arena, "(select %s %s)", ctx->script->mlen0[mi], term);
            const char *len_ans = smt_eval(ctx->arena, ctx->z3, len_expr);
            if (len_ans == nullptr) {
                return false;
            }
            bool parsed = parse_u64_digits(len_ans, &len);
            if (!parsed && !ctx->clamped_lists) {
                len = 16;
            } else if (!parsed) {
                return false;
            }
        }
        uint32_t max_w = ms->key == TYPE_BOOL ? 2u : 16u;
        uint32_t gid = ctx->map_witness_groups++;
        if (len > 0 && !ctx->clamped_lists) {
            const char *ksort = run_key_sort(ctx, ms->key);
            if (ksort == nullptr || len_expr == nullptr) {
                return false;
            }
            smt_sb_printf(&ctx->overlong, "(assert (<= %s %" PRIu32 "))\n", len_expr, max_w);
            for (uint32_t j = 0; j < max_w; j++) {
                const char *kname =
                    smt_fmt(ctx->arena, "mkey.%" PRIu32 ".%" PRIu32, gid, j);
                smt_sb_printf(&ctx->overlong, "(declare-const %s %s)\n", kname, ksort);
                emit_key_type_bounds(ctx, kname, ms->key, "true", 0);
                for (uint32_t p = 0; p < j; p++) {
                    smt_sb_printf(&ctx->overlong,
                                  "(assert (=> (> %s %" PRIu32 ") (distinct mkey.%" PRIu32
                                  ".%" PRIu32 " %s)))\n",
                                  len_expr, j, gid, p, kname);
                }
            }
            if (ctx->script->mhas0[mi] != nullptr) {
                const char *has_expr =
                    smt_fmt(ctx->arena, "((as const (Array %s Bool)) false)", ksort);
                for (uint32_t j = 0; j < max_w; j++) {
                    has_expr = smt_fmt(ctx->arena,
                                       "(ite (> %s %" PRIu32
                                       ") (store %s mkey.%" PRIu32 ".%" PRIu32 " true) %s)",
                                       len_expr, j, has_expr, gid, j, has_expr);
                }
                smt_sb_printf(&ctx->overlong, "(assert (= (select %s %s) %s))\n",
                              ctx->script->mhas0[mi], term, has_expr);
            }
            return false;
        }
        if (len > 0 && (!ctx->map_witnesses_ready || len > max_w)) {
            return false;
        }
        run_map_t *m = arena_new(ctx->arena, run_map_t);
        run_map_entry_t *entries =
            len > 0 ? arena_alloc_zeroed(ctx->arena, (size_t)len * sizeof *entries) : nullptr;
        if (m == nullptr || (len > 0 && entries == nullptr)) {
            return false;
        }
        *m = (run_map_t){
            .entries = entries,
            .len = (size_t)len,
            .used = (size_t)len,
            .cap = (size_t)len,
            .k0 = UINT64_C(0x0706050403020100),
            .k1 = UINT64_C(0x0f0e0d0c0b0a0908),
        };
        entry_map_t entry = {.type = type, .ref = ref, .map = m};
        if (!array_push(ctx->arena, &ctx->entry_maps, entry)) {
            return false;
        }
        const char *mval0 =
            (mi != UINT32_MAX && ctx->script->mval0 != nullptr) ? ctx->script->mval0[mi] : nullptr;
        for (uint64_t j = 0; j < len; j++) {
            const char *kname =
                smt_fmt(ctx->arena, "mkey.%" PRIu32 ".%" PRIu64, gid, j);
            if (!decode_term(ctx, kname, ms->key, depth + 1, &entries[j].key)) {
                return false;
            }
            bool ok = false;
            if (mval0 != nullptr) {
                const char *vexpr =
                    smt_fmt(ctx->arena, "(select (select %s %s) %s)", mval0, term, kname);
                ok = decode_term(ctx, vexpr, ms->val, depth + 1, &entries[j].val);
            } else {
                ok = default_val(ctx, ms->val, depth + 1, &entries[j].val);
            }
            if (!ok) {
                return false;
            }
            entries[j].alive = true;
        }
        out->map = m;
        return true;
    }
    out->fn.target = INSTANCE_NONE;
    return true;
}

/* ---- IR evaluation helpers ---- */

static bool values_equal(const ir_module_t *mod, type_id_t ty, run_val_t a, run_val_t b) {
    if (ty == TYPE_UNIT) {
        return true;
    }
    if (ty == TYPE_BOOL) {
        return a.b == b.b;
    }
    if (type_is_int(ty)) {
        return mask_int(a.u, ty) == mask_int(b.u, ty);
    }
    if (ty == TYPE_F32) {
        return (float)a.f == (float)b.f;
    }
    if (ty == TYPE_F64) {
        return a.f == b.f;
    }
    if (type_is_str_like(ty)) {
        return a.str.len == b.str.len &&
               (a.str.len == 0 || memcmp(a.str.ptr, b.str.ptr, a.str.len) == 0);
    }
    if (type_is_list(mod->types, ty)) {
        if (a.list == nullptr && b.list == nullptr) {
            return true;
        }
        if (a.list == b.list && !smt_type_has_float(mod, ty)) {
            return true;
        }
        if (a.list == nullptr || b.list == nullptr || a.list->len != b.list->len) {
            return false;
        }
        type_id_t elem = type_list_elem(mod->types, ty);
        for (size_t i = 0; i < a.list->len; i++) {
            if (!values_equal(mod, elem, a.list->items[i], b.list->items[i])) {
                return false;
            }
        }
        return true;
    }
    if (type_is_map(mod->types, ty)) {
        if (a.map == nullptr && b.map == nullptr) {
            return true;
        }
        if (a.map == b.map && !smt_type_has_float(mod, ty)) {
            return true;
        }
        if (a.map == nullptr || b.map == nullptr || a.map->len != b.map->len) {
            return false;
        }
        const map_sig_t *ms = type_map_sig(mod->types, ty);
        if (ms == nullptr) {
            return false;
        }
        for (size_t i = 0; i < a.map->used; i++) {
            if (!a.map->entries[i].alive) {
                continue;
            }
            bool found = false;
            for (size_t j = 0; j < b.map->used; j++) {
                if (!b.map->entries[j].alive) {
                    continue;
                }
                if (values_equal(mod, ms->key, a.map->entries[i].key, b.map->entries[j].key)) {
                    if (!values_equal(mod, ms->val, a.map->entries[i].val,
                                      b.map->entries[j].val)) {
                        return false;
                    }
                    found = true;
                    break;
                }
            }
            if (!found) {
                return false;
            }
        }
        return true;
    }
    if (type_is_tuple(mod->types, ty)) {
        const tuple_sig_t *ts = type_tuple_sig(mod->types, ty);
        if (ts == nullptr || a.fields == nullptr || b.fields == nullptr) {
            return false;
        }
        for (uint32_t i = 0; i < ts->nelems; i++) {
            if (!values_equal(mod, ts->elems[i], a.fields[i], b.fields[i])) {
                return false;
            }
        }
        return true;
    }
    if (type_is_shape(mod->types, ty)) {
        shape_id_t sid = type_shape_id(mod->types, ty);
        uint32_t nfields = mod->shapes->items[sid].nfields;
        for (uint32_t f = 0; f < nfields; f++) {
            if (!values_equal(mod, ir_field_type(mod, sid, f), a.fields[f], b.fields[f])) {
                return false;
            }
        }
        return true;
    }
    if (type_is_sum(mod->types, ty)) {
        if (a.sum.tag != b.sum.tag) {
            return false;
        }
        type_id_t vty = type_sum_variant_type(mod->types, ty, a.sum.tag);
        return vty == TYPE_UNIT || values_equal(mod, vty, *a.sum.payload, *b.sum.payload);
    }
    return false;
}

static bool eval_binop(run_ctx_t *ctx, bool active, uint32_t fn_id, uint32_t inst,
                       const ir_inst_t *in, run_val_t lhs, run_val_t rhs, run_val_t *out) {
    type_id_t ty = in->aux_type;
    token_kind_t op = in->tok_op;
    *out = (run_val_t){0};

    if (op == TOK_EQ_EQ || op == TOK_EQ_EQ_EQ) {
        out->b = values_equal(ctx->mod, ty, lhs, rhs);
        return true;
    }
    if (op == TOK_BANG_EQ || op == TOK_BANG_EQ_EQ) {
        out->b = !values_equal(ctx->mod, ty, lhs, rhs);
        return true;
    }
    if (type_is_str_like(ty)) {
        int32_t cmp = xo_str_cmp(lhs.str.ptr, (int64_t)lhs.str.len, rhs.str.ptr,
                                 (int64_t)rhs.str.len);
        switch (op) {
        case TOK_LT:
            out->b = cmp < 0;
            return true;
        case TOK_LT_EQ:
            out->b = cmp <= 0;
            return true;
        case TOK_GT:
            out->b = cmp > 0;
            return true;
        case TOK_GT_EQ:
            out->b = cmp >= 0;
            return true;
        default:
            return false;
        }
    }
    if (type_is_float(ty)) {
        double a = ty == TYPE_F32 ? (double)(float)lhs.f : lhs.f;
        double b = ty == TYPE_F32 ? (double)(float)rhs.f : rhs.f;
        switch (op) {
        case TOK_PLUS:
            out->f = ty == TYPE_F32 ? (double)(float)(a + b) : a + b;
            return true;
        case TOK_MINUS:
            out->f = ty == TYPE_F32 ? (double)(float)(a - b) : a - b;
            return true;
        case TOK_STAR:
            out->f = ty == TYPE_F32 ? (double)(float)(a * b) : a * b;
            return true;
        case TOK_SLASH:
            out->f = ty == TYPE_F32 ? (double)(float)(a / b) : a / b;
            return true;
        case TOK_LT:
            out->b = a < b;
            return true;
        case TOK_LT_EQ:
            out->b = a <= b;
            return true;
        case TOK_GT:
            out->b = a > b;
            return true;
        case TOK_GT_EQ:
            out->b = a >= b;
            return true;
        default:
            return false;
        }
    }

    uint64_t ua = mask_int(lhs.u, ty);
    uint64_t ub = mask_int(rhs.u, ty);
    bool sig = type_is_signed_int(ty);
    int64_t sa = sig ? sign_ext(ua, ty) : 0;
    int64_t sb = sig ? sign_ext(ub, ty) : 0;
    uint32_t bits = int_bits(ty);

    switch (op) {
    case TOK_PLUS:
        out->u = mask_int(ua + ub, ty);
        return true;
    case TOK_MINUS:
        out->u = mask_int(ua - ub, ty);
        return true;
    case TOK_STAR:
        out->u = mask_int(ua * ub, ty);
        return true;
    case TOK_SLASH:
    case TOK_PERCENT: {
        if (ub == 0) {
            trap_site(ctx, active, SMT_SITE_DIV_ZERO, fn_id, inst, UINT32_MAX);
            return false;
        }
        if (sig) {
            int64_t lo = bits == 64 ? INT64_MIN : -(INT64_C(1) << (bits - 1));
            if (sa == lo && sb == -1) {
                trap_site(ctx, active, SMT_SITE_DIV_OVERFLOW, fn_id, inst, UINT32_MAX);
                return false;
            }
            int64_t r = op == TOK_PERCENT ? (sa % sb) : (sa / sb);
            uint64_t ur = 0;
            memcpy(&ur, &r, sizeof ur);
            out->u = mask_int(ur, ty);
        } else {
            out->u = mask_int(op == TOK_PERCENT ? (ua % ub) : (ua / ub), ty);
        }
        return true;
    }
    case TOK_AMP:
        out->u = mask_int(ua & ub, ty);
        return true;
    case TOK_PIPE:
        out->u = mask_int(ua | ub, ty);
        return true;
    case TOK_CARET:
        out->u = mask_int(ua ^ ub, ty);
        return true;
    case TOK_LT_LT: {
        uint32_t sh = (uint32_t)(ub & (bits - 1));
        out->u = mask_int(ua << sh, ty);
        return true;
    }
    case TOK_GT_GT: {
        uint32_t sh = (uint32_t)(ub & (bits - 1));
        if (!sig) {
            out->u = mask_int(ua >> sh, ty);
        } else {
            uint64_t ext = 0;
            memcpy(&ext, &sa, sizeof ext);
            uint64_t shifted = sh == 0 ? ext
                               : sa >= 0 ? (ext >> sh)
                                         : ((ext >> sh) | (~UINT64_C(0) << (64 - sh)));
            out->u = mask_int(shifted, ty);
        }
        return true;
    }
    case TOK_LT:
        out->b = sig ? (sa < sb) : (ua < ub);
        return true;
    case TOK_LT_EQ:
        out->b = sig ? (sa <= sb) : (ua <= ub);
        return true;
    case TOK_GT:
        out->b = sig ? (sa > sb) : (ua > ub);
        return true;
    case TOK_GT_EQ:
        out->b = sig ? (sa >= sb) : (ua >= ub);
        return true;
    default:
        return false;
    }
}

static run_val_t eval_cast(run_val_t v, type_id_t src, type_id_t dst) {
    if (src == dst) {
        return v;
    }
    run_val_t out = {0};
    if (type_is_int(src) && type_is_int(dst)) {
        if (type_is_signed_int(src)) {
            int64_t s = sign_ext(v.u, src);
            uint64_t u = 0;
            memcpy(&u, &s, sizeof u);
            out.u = mask_int(u, dst);
        } else {
            out.u = mask_int(v.u, dst);
        }
        return out;
    }
    if (type_is_int(src) && type_is_float(dst)) {
        double d = type_is_signed_int(src) ? (double)sign_ext(v.u, src) : (double)mask_int(v.u, src);
        out.f = dst == TYPE_F32 ? (double)(float)d : d;
        return out;
    }
    if (type_is_float(src) && type_is_float(dst)) {
        out.f = dst == TYPE_F32 ? (double)(float)v.f : v.f;
        return out;
    }
    if (type_is_float(src) && type_is_int(dst)) {
        double x = src == TYPE_F32 ? (double)(float)v.f : v.f;
        if (isnan(x)) {
            out.u = 0;
            return out;
        }
        uint32_t bits = int_bits(dst);
        if (type_is_signed_int(dst)) {
            double lo = bits == 64 ? -9223372036854775808.0 : -(double)(INT64_C(1) << (bits - 1));
            double hi_excl = bits == 64 ? 9223372036854775808.0 : (double)(INT64_C(1) << (bits - 1));
            int64_t s = x <= lo ? (bits == 64 ? INT64_MIN : -(INT64_C(1) << (bits - 1)))
                        : x >= hi_excl
                            ? (bits == 64 ? INT64_MAX : ((INT64_C(1) << (bits - 1)) - 1))
                            : (int64_t)x;
            uint64_t u = 0;
            memcpy(&u, &s, sizeof u);
            out.u = mask_int(u, dst);
        } else {
            double hi_excl = bits == 64 ? 18446744073709551616.0 : (double)(UINT64_C(1) << bits);
            uint64_t u = x <= 0.0 ? 0 : x >= hi_excl ? int_mask(dst) : (uint64_t)x;
            out.u = mask_int(u, dst);
        }
        return out;
    }
    return v;
}

static bool update_shape_field(arena_t *arena, const ir_module_t *mod, run_val_t base,
                               type_id_t ty, const uint32_t *path, uint32_t len, run_val_t val,
                               run_val_t *out) {
    if (len == 0) {
        *out = val;
        return true;
    }
    shape_id_t sid = type_shape_id(mod->types, ty);
    uint32_t nfields = mod->shapes->items[sid].nfields;
    run_val_t *copy = arena_alloc(arena, ((size_t)nfields + 1) * sizeof *copy);
    if (copy == nullptr || base.fields == nullptr || path[0] >= nfields) {
        return false;
    }
    memcpy(copy, base.fields, nfields * sizeof *copy);
    if (!update_shape_field(arena, mod, copy[path[0]], ir_field_type(mod, sid, path[0]), path + 1,
                            len - 1, val, &copy[path[0]])) {
        return false;
    }
    out->fields = copy;
    return true;
}

static void fmt_value(const ir_module_t *mod, xo_strbuf_t *sb, type_id_t ty, run_val_t v,
                      bool quote_str) {
    if (type_is_signed_int(ty)) {
        xo_strbuf_i64(sb, sign_ext(v.u, ty));
    } else if (type_is_unsigned_int(ty)) {
        xo_strbuf_ui64(sb, mask_int(v.u, ty));
    } else if (ty == TYPE_BOOL) {
        xo_strbuf_bool(sb, v.b ? 1 : 0);
    } else if (ty == TYPE_F32) {
        xo_strbuf_f32(sb, (float)v.f);
    } else if (ty == TYPE_F64) {
        xo_strbuf_f64(sb, v.f);
    } else if (type_is_str_like(ty)) {
        if (ty == TYPE_BYTES) {
            xo_strbuf_bytes_lit(sb, v.str.ptr, (int64_t)v.str.len);
        } else if (ty == TYPE_LOCATOR) {
            xo_strbuf_locator_lit(sb, v.str.ptr, (int64_t)v.str.len);
        } else if (quote_str) {
            xo_strbuf_str_quoted(sb, v.str.ptr, (int64_t)v.str.len);
        } else if (v.str.len > 0) {
            xo_strbuf_bytes(sb, v.str.ptr, (int64_t)v.str.len);
        }
    } else if (ty == TYPE_DURATION) {
        xo_strbuf_duration(sb, (int64_t)v.u);
    } else if (type_is_shape(mod->types, ty)) {
        shape_id_t sid = type_shape_id(mod->types, ty);
        const shape_info_t *sh = &mod->shapes->items[sid];
        xo_strbuf_bytes(sb, sh->name.ptr, (int64_t)sh->name.len);
        if (sh->nfields == 0) {
            xo_strbuf_str(sb, "{}");
            return;
        }
        xo_strbuf_str(sb, "{ ");
        for (uint32_t f = 0; f < sh->nfields; f++) {
            if (f > 0) {
                xo_strbuf_str(sb, ", ");
            }
            str_t fname = shape_field_name(mod, sid, f);
            xo_strbuf_bytes(sb, fname.ptr, (int64_t)fname.len);
            xo_strbuf_str(sb, ": ");
            fmt_value(mod, sb, ir_field_type(mod, sid, f), v.fields[f], true);
        }
        xo_strbuf_str(sb, " }");
    } else if (type_is_list(mod->types, ty)) {
        type_id_t elem = type_list_elem(mod->types, ty);
        xo_strbuf_str(sb, "[");
        for (size_t i = 0; v.list != nullptr && i < v.list->len; i++) {
            if (i > 0) {
                xo_strbuf_str(sb, ", ");
            }
            fmt_value(mod, sb, elem, v.list->items[i], true);
        }
        xo_strbuf_str(sb, "]");
    } else if (type_is_tuple(mod->types, ty)) {
        const tuple_sig_t *ts = type_tuple_sig(mod->types, ty);
        xo_strbuf_str(sb, "(");
        for (uint32_t i = 0; ts != nullptr && v.fields != nullptr && i < ts->nelems; i++) {
            if (i > 0) {
                xo_strbuf_str(sb, ", ");
            }
            fmt_value(mod, sb, ts->elems[i], v.fields[i], true);
        }
        xo_strbuf_str(sb, ")");
    } else if (type_is_map(mod->types, ty)) {
        const map_sig_t *ms = type_map_sig(mod->types, ty);
        if (ms == nullptr || v.map == nullptr || v.map->len == 0) {
            xo_strbuf_str(sb, "map{}");
            return;
        }
        xo_strbuf_str(sb, "map{ ");
        bool first = true;
        for (size_t i = 0; i < v.map->used; i++) {
            if (!v.map->entries[i].alive) {
                continue;
            }
            if (!first) {
                xo_strbuf_str(sb, ", ");
            }
            first = false;
            fmt_value(mod, sb, ms->key, v.map->entries[i].key, true);
            xo_strbuf_str(sb, ": ");
            fmt_value(mod, sb, ms->val, v.map->entries[i].val, true);
        }
        xo_strbuf_str(sb, " }");
    } else if (type_is_sum(mod->types, ty)) {
        bool is_res = type_is_result(mod->types, ty);
        bool is_opt = type_is_option(mod->types, ty);
        if (is_opt) {
            if (v.sum.tag == 1) {
                xo_strbuf_str(sb, "none");
            } else {
                xo_strbuf_str(sb, "some(");
                type_id_t vty = type_sum_variant_type(mod->types, ty, 0);
                if (v.sum.payload != nullptr) {
                    fmt_value(mod, sb, vty, *v.sum.payload, true);
                }
                xo_strbuf_str(sb, ")");
            }
            return;
        }
        if (is_res) {
            xo_strbuf_str(sb, v.sum.tag == 0 ? "ok(" : "err(");
        }
        type_id_t vty = type_sum_variant_type(mod->types, ty, v.sum.tag);
        if (vty == TYPE_UNIT) {
            xo_strbuf_str(sb, "unit");
        } else {
            fmt_value(mod, sb, vty, *v.sum.payload, true);
        }
        if (is_res) {
            xo_strbuf_str(sb, ")");
        }
    }
}

/* ---- Function execution & shape-invariant checking ---- */

typedef struct call_origin_t {
    bool check_preconds;
    uint32_t caller_fn_id;
    uint32_t caller_inst;
    uint32_t preconds_left;
    const run_val_t *args;
    uint32_t nargs;
} call_origin_t;

static bool exec_fn(run_ctx_t *ctx, const ir_fn_t *fn, const run_val_t *args, uint32_t nargs,
                    const run_val_t *caps, uint32_t ncaps, call_origin_t *origin,
                    run_val_t *ret_out);

/* Checks shape invariants on `val` (`type`) for a call argument (`prove_invariant`). */
static bool check_arg_invariants(run_ctx_t *ctx, uint32_t caller_fn_id, uint32_t caller_inst,
                                 bool caller_is_invariant, run_val_t val, type_id_t type,
                                 uint32_t depth) {
    const ir_module_t *mod = ctx->mod;
    if (ctx->stopped || depth > MAX_DECODE_DEPTH) {
        return !ctx->stopped;
    }
    if (type_is_shape(mod->types, type)) {
        shape_id_t sid = type_shape_id(mod->types, type);
        uint32_t nfields = mod->shapes->items[sid].nfields;
        for (uint32_t f = 0; f < nfields; f++) {
            if (!check_arg_invariants(ctx, caller_fn_id, caller_inst, caller_is_invariant,
                                      val.fields[f], ir_field_type(mod, sid, f), depth + 1)) {
                return false;
            }
        }
        if (mod->shape_specs != nullptr) {
            const ir_clause_list_t *list = &mod->shape_specs[sid].invariants;
            for (size_t i = 0; i < list->len; i++) {
                uint32_t clause = list->items[i];
                uint32_t method_id = mod->clauses.items[clause].method;
                if (!caller_is_invariant && !ctx->prog->fx[method_id].reads_heap) {
                    continue;
                }
                bool saved_inv = ctx->in_top_invariant;
                ctx->in_top_invariant = true;
                run_val_t ok = {0};
                bool ran = exec_fn(ctx, &mod->fns.items[method_id], &val, 1, nullptr, 0, nullptr,
                                   &ok);
                ctx->in_top_invariant = saved_inv;
                if (!ran || ctx->stopped) {
                    return false;
                }
                if (!ok.b) {
                    trap_site(ctx, true, SMT_SITE_ARG_INV, caller_fn_id, caller_inst, clause);
                    return false;
                }
            }
        }
        return true;
    }
    if (type_is_tuple(mod->types, type)) {
        const tuple_sig_t *ts = type_tuple_sig(mod->types, type);
        for (uint32_t i = 0; ts != nullptr && val.fields != nullptr && i < ts->nelems; i++) {
            if (!check_arg_invariants(ctx, caller_fn_id, caller_inst, caller_is_invariant,
                                      val.fields[i], ts->elems[i], depth + 1)) {
                return false;
            }
        }
        return true;
    }
    if (type_is_map(mod->types, type)) {
        const map_sig_t *ms = type_map_sig(mod->types, type);
        for (size_t i = 0; ms != nullptr && val.map != nullptr && i < val.map->used; i++) {
            if (!val.map->entries[i].alive) {
                continue;
            }
            if (!check_arg_invariants(ctx, caller_fn_id, caller_inst, caller_is_invariant,
                                      val.map->entries[i].key, ms->key, depth + 1) ||
                !check_arg_invariants(ctx, caller_fn_id, caller_inst, caller_is_invariant,
                                      val.map->entries[i].val, ms->val, depth + 1)) {
                return false;
            }
        }
        return true;
    }
    if (type_is_sum(mod->types, type)) {
        type_id_t vty = type_sum_variant_type(mod->types, type, val.sum.tag);
        if (vty != TYPE_UNIT) {
            return check_arg_invariants(ctx, caller_fn_id, caller_inst, caller_is_invariant,
                                        *val.sum.payload, vty, depth + 1);
        }
    }
    return true;
}

static bool check_call_args(run_ctx_t *ctx, const ir_fn_t *callee, call_origin_t *origin) {
    bool caller_is_inv = ctx->prog->is_invariant[origin->caller_fn_id];
    for (uint32_t i = 0; i < origin->nargs && i < callee->nparams; i++) {
        type_id_t pt = callee->slots.items[callee->params[i]].type;
        if (!check_arg_invariants(ctx, origin->caller_fn_id, origin->caller_inst, caller_is_inv,
                                  origin->args[i], pt, 0)) {
            return false;
        }
    }
    return true;
}

static bool exec_fn(run_ctx_t *ctx, const ir_fn_t *fn, const run_val_t *args, uint32_t nargs,
                    const run_val_t *caps, uint32_t ncaps, call_origin_t *origin,
                    run_val_t *ret_out) {
    const ir_module_t *mod = ctx->mod;
    if (ctx->depth >= MAX_CALL_DEPTH || fn->blocks.len == 0) {
        stop_run(ctx, SMT_RUN_INCONCLUSIVE);
        return false;
    }
    run_val_t *slots = arena_alloc_zeroed(ctx->arena, (fn->slots.len + 1) * sizeof *slots);
    run_val_t *vals = arena_alloc_zeroed(ctx->arena, ((size_t)fn->nvalues + 1) * sizeof *vals);
    if (slots == nullptr || vals == nullptr) {
        stop_run(ctx, SMT_RUN_INCONCLUSIVE);
        return false;
    }
    for (uint32_t i = 0; i < fn->nparams && i < nargs; i++) {
        slots[fn->params[i]] = args[i];
    }
    for (uint32_t i = 0; i < fn->ncaptures && i < ncaps; i++) {
        slots[fn->captures[i]] = caps[i];
    }

    bool active = !ctx->checking_entry_invariants && (ctx->depth == 0 || ctx->in_top_invariant);
    if (origin != nullptr && origin->check_preconds && origin->preconds_left == 0) {
        if (!check_call_args(ctx, fn, origin)) {
            return false;
        }
        origin->check_preconds = false;
    }

    ctx->depth++;
    uint32_t bb = 0;
    while (!ctx->stopped) {
        if (bb >= fn->blocks.len) {
            stop_run(ctx, SMT_RUN_INCONCLUSIVE);
            break;
        }
        const ir_block_t *blk = &fn->blocks.items[bb];
        for (uint32_t k = 0; k < blk->inst_count && !ctx->stopped; k++) {
            if (++ctx->steps > MAX_STEPS) {
                stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                break;
            }
            uint32_t inst_idx = blk->first_inst + k;
            if (ctx->depth == 1 && !ctx->checking_entry_invariants) {
                ctx->top_inst = inst_idx;
            }
            const ir_inst_t *in = &fn->insts.items[inst_idx];
            run_val_t out = {0};

            switch (in->op) {
            case IR_CONST_INT:
                out.u = mask_int(in->ival, in->type);
                break;
            case IR_CONST_FLOAT:
                out.f = in->type == TYPE_F32 ? (double)(float)in->fval : in->fval;
                break;
            case IR_CONST_BOOL:
                out.b = in->bval;
                break;
            case IR_CONST_STR: {
                ir_str_t s = mod->strings.items[in->str_id];
                out.str.ptr = s.len > 0 ? s.ptr : "";
                out.str.len = (size_t)s.len;
                break;
            }
            case IR_CONST_UNIT:
                break;
            case IR_MAP_NEW: {
                run_map_t *m = arena_new(ctx->arena, run_map_t);
                if (m == nullptr) {
                    stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                    break;
                }
                m->k0 = UINT64_C(0x0706050403020100);
                m->k1 = UINT64_C(0x0f0e0d0c0b0a0908);
                out.map = m;
                break;
            }
            case IR_MAP_LEN:
                out.u = vals[in->map_op.map].map != nullptr
                            ? (uint64_t)vals[in->map_op.map].map->len
                            : 0;
                break;
            case IR_MAP_HAS: {
                run_map_t *m = vals[in->map_op.map].map;
                const map_sig_t *ms = type_map_sig(mod->types, in->aux_type);
                if (m == nullptr || ms == nullptr) {
                    stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                    break;
                }
                run_val_t key = vals[in->map_op.key];
                bool found = false;
                for (size_t i = 0; i < m->used; i++) {
                    if (m->entries[i].alive &&
                        values_equal(mod, ms->key, m->entries[i].key, key)) {
                        found = true;
                        break;
                    }
                }
                out.b = found;
                break;
            }
            case IR_MAP_GET:
            case IR_MAP_REMOVE: {
                run_map_t *m = vals[in->map_op.map].map;
                const map_sig_t *ms = type_map_sig(mod->types, in->aux_type);
                run_val_t *pay = arena_new(ctx->arena, run_val_t);
                if (m == nullptr || ms == nullptr || pay == nullptr) {
                    stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                    break;
                }
                run_val_t key = vals[in->map_op.key];
                bool found = false;
                for (size_t i = 0; i < m->used; i++) {
                    if (m->entries[i].alive &&
                        values_equal(mod, ms->key, m->entries[i].key, key)) {
                        *pay = m->entries[i].val;
                        if (in->op == IR_MAP_REMOVE) {
                            m->entries[i].alive = false;
                            m->len--;
                        }
                        found = true;
                        break;
                    }
                }
                out.sum.tag = found ? 0u : 1u;
                out.sum.payload = pay;
                break;
            }
            case IR_MAP_PUT: {
                run_map_t *m = vals[in->map_op.map].map;
                const map_sig_t *ms = type_map_sig(mod->types, in->aux_type);
                if (m == nullptr || ms == nullptr) {
                    stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                    break;
                }
                run_val_t key = vals[in->map_op.key];
                run_val_t val = vals[in->map_op.val];
                bool found = false;
                for (size_t i = 0; i < m->used; i++) {
                    if (m->entries[i].alive &&
                        values_equal(mod, ms->key, m->entries[i].key, key)) {
                        m->entries[i].val = val;
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    if (m->used >= MAX_LIST_CAP) {
                        stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                        break;
                    }
                    if (m->used == m->cap) {
                        size_t next_cap = m->cap < 4 ? 4 : m->cap * 2;
                        if (next_cap > MAX_LIST_CAP) {
                            next_cap = MAX_LIST_CAP;
                        }
                        run_map_entry_t *entries =
                            arena_alloc_zeroed(ctx->arena, next_cap * sizeof *entries);
                        if (entries == nullptr) {
                            stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                            break;
                        }
                        if (m->used > 0) {
                            memcpy(entries, m->entries, m->used * sizeof *entries);
                        }
                        m->entries = entries;
                        m->cap = next_cap;
                    }
                    m->entries[m->used++] =
                        (run_map_entry_t){.key = key, .val = val, .alive = true};
                    m->len++;
                }
                out.map = m;
                break;
            }
            case IR_MAP_SEED: {
                run_map_t *m = vals[in->map_op.map].map;
                run_val_t *pay = arena_new(ctx->arena, run_val_t);
                if (m == nullptr || pay == nullptr) {
                    stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                    break;
                }
                if (m->len == 0) {
                    m->k0 = vals[in->map_op.key].u;
                    m->k1 = vals[in->map_op.val].u;
                    pay->map = m;
                    out.sum.tag = 0u;
                    out.sum.payload = pay;
                } else {
                    pay->str.ptr = "cannot reseed non-empty map";
                    pay->str.len = 27;
                    out.sum.tag = 1u;
                    out.sum.payload = pay;
                }
                break;
            }
            case IR_MAP_KEYS:
            case IR_MAP_VALUES:
            case IR_MAP_ENTRIES: {
                run_map_t *m = vals[in->map_op.map].map;
                if (m == nullptr) {
                    stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                    break;
                }
                run_list_t *list = arena_new(ctx->arena, run_list_t);
                run_val_t *items =
                    m->len > 0 ? arena_alloc_zeroed(ctx->arena, m->len * sizeof *items) : nullptr;
                if (list == nullptr || (m->len > 0 && items == nullptr)) {
                    stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                    break;
                }
                size_t w = 0;
                for (size_t i = 0; i < m->used && w < m->len; i++) {
                    if (!m->entries[i].alive) {
                        continue;
                    }
                    if (in->op == IR_MAP_KEYS) {
                        items[w++] = m->entries[i].key;
                    } else if (in->op == IR_MAP_VALUES) {
                        items[w++] = m->entries[i].val;
                    } else {
                        run_val_t *pair = arena_alloc_zeroed(ctx->arena, 2 * sizeof *pair);
                        if (pair == nullptr) {
                            stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                            break;
                        }
                        pair[0] = m->entries[i].key;
                        pair[1] = m->entries[i].val;
                        items[w++].fields = pair;
                    }
                }
                *list = (run_list_t){.items = items, .len = w, .cap = m->len};
                out.list = list;
                break;
            }
            case IR_MAP_HASH_KEY:
            case IR_MAP_BUCKET_INDEX:
                stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                break;
            case IR_CONST_FN:
                out.fn.target = in->fn_ref.target;
                break;
            case IR_CLOSURE_NEW: {
                uint32_t cnt = in->closure_new.arg_count;
                run_val_t *env =
                    cnt > 0 ? arena_alloc(ctx->arena, cnt * sizeof *env) : nullptr;
                if (cnt > 0 && env == nullptr) {
                    stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                    break;
                }
                for (uint32_t i = 0; i < cnt; i++) {
                    env[i] = vals[fn->args.items[in->closure_new.arg_start + i]];
                }
                out.fn.target = in->closure_new.target;
                out.fn.captures = env;
                out.fn.ncaptures = cnt;
                break;
            }
            case IR_ALLOC:
                out.cell = arena_new(ctx->arena, run_val_t);
                if (out.cell == nullptr) {
                    stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                }
                break;
            case IR_PTR_LOAD:
                if (vals[in->unop.operand].cell == nullptr) {
                    stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                } else {
                    out = *vals[in->unop.operand].cell;
                }
                break;
            case IR_PTR_STORE:
                if (vals[in->binop.lhs].cell == nullptr) {
                    stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                } else {
                    *vals[in->binop.lhs].cell = vals[in->binop.rhs];
                }
                break;
            case IR_LOAD_SLOT:
                out = slots[in->slot_op.slot];
                break;
            case IR_STORE_SLOT:
                slots[in->slot_op.slot] = vals[in->slot_op.val];
                break;
            case IR_TUPLE_INIT: {
                uint32_t cnt = in->struct_init.arg_count;
                run_val_t *fields =
                    arena_alloc_zeroed(ctx->arena, ((size_t)cnt + 1) * sizeof *fields);
                if (fields == nullptr) {
                    stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                    break;
                }
                for (uint32_t i = 0; i < cnt; i++) {
                    fields[i] = vals[fn->args.items[in->struct_init.arg_start + i]];
                }
                out.fields = fields;
                break;
            }
            case IR_TUPLE_GET: {
                run_val_t base = vals[in->field_get.base];
                if (base.fields == nullptr) {
                    stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                    break;
                }
                out = base.fields[in->field_get.field_index];
                break;
            }
        case IR_STRUCT_INIT: {
                uint32_t cnt = in->struct_init.arg_count;
                run_val_t *fields = arena_alloc_zeroed(ctx->arena, ((size_t)cnt + 1) * sizeof *fields);
                if (fields == nullptr) {
                    stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                    break;
                }
                for (uint32_t i = 0; i < cnt; i++) {
                    fields[i] = vals[fn->args.items[in->struct_init.arg_start + i]];
                }
                out.fields = fields;
                break;
            }
            case IR_FIELD_GET:
                out = vals[in->field_get.base].fields[in->field_get.field_index];
                break;
            case IR_FIELD_SET: {
                uint32_t slot = in->field_set.slot;
                run_val_t updated = {0};
                if (!update_shape_field(ctx->arena, mod, slots[slot], fn->slots.items[slot].type,
                                        fn->field_paths.items + in->field_set.path_start,
                                        in->field_set.path_len, vals[in->field_set.val],
                                        &updated)) {
                    stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                    break;
                }
                slots[slot] = updated;
                break;
            }
            case IR_BINOP:
                if (!eval_binop(ctx, active, fn->id, inst_idx, in, vals[in->binop.lhs],
                                vals[in->binop.rhs], &out) &&
                    !ctx->stopped) {
                    stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                }
                break;
            case IR_UNOP:
                if (in->tok_op == TOK_BANG) {
                    out.b = !vals[in->unop.operand].b;
                } else if (in->tok_op == TOK_MINUS) {
                    if (type_is_float(in->type)) {
                        double neg = -vals[in->unop.operand].f;
                        out.f = in->type == TYPE_F32 ? (double)(float)neg : neg;
                    } else {
                        out.u = mask_int(UINT64_C(0) - vals[in->unop.operand].u, in->type);
                    }
                } else if (in->tok_op == TOK_TILDE) {
                    out.u = mask_int(~vals[in->unop.operand].u, in->type);
                } else {
                    stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                }
                break;
            case IR_CAST:
                out = eval_cast(vals[in->unop.operand], in->aux_type, in->type);
                break;
            case IR_UNION_WRAP: {
                if (in->union_op.variant_idx == UINT32_MAX) {
                    run_val_t src = vals[in->union_op.operand];
                    type_id_t vty =
                        type_sum_variant_type(ctx->mod->types, in->aux_type, src.sum.tag);
                    uint32_t didx = type_union_variant_index(ctx->mod->types, in->type, vty);
                    if (didx == UINT32_MAX) {
                        stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                        break;
                    }
                    out.sum.tag = (uint8_t)didx;
                    out.sum.payload = src.sum.payload;
                    break;
                }
                run_val_t *pay = arena_new(ctx->arena, run_val_t);
                if (pay == nullptr) {
                    stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                    break;
                }
                if (in->aux_type != TYPE_UNIT) {
                    *pay = vals[in->union_op.operand];
                }
                out.sum.tag = in->union_op.variant_idx;
                out.sum.payload = pay;
                break;
            }
            case IR_UNION_TAG:
                out.u = vals[in->unop.operand].sum.tag;
                break;
            case IR_UNION_UNWRAP:
                out = *vals[in->union_op.operand].sum.payload;
                break;
            case IR_LIST_NEW: {
                uint32_t cnt = in->list_new.arg_count;
                run_list_t *list = arena_new(ctx->arena, run_list_t);
                run_val_t *items =
                    cnt > 0 ? arena_alloc(ctx->arena, cnt * sizeof *items) : nullptr;
                if (list == nullptr || (cnt > 0 && items == nullptr)) {
                    stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                    break;
                }
                for (uint32_t i = 0; i < cnt; i++) {
                    items[i] = vals[fn->args.items[in->list_new.arg_start + i]];
                }
                *list = (run_list_t){.items = items, .len = cnt, .cap = cnt};
                out.list = list;
                break;
            }
            case IR_LIST_LEN:
                out.u = vals[in->unop.operand].list != nullptr
                            ? (uint64_t)vals[in->unop.operand].list->len
                            : 0;
                break;
            case IR_LIST_GET: {
                run_list_t *list = vals[in->binop.lhs].list;
                size_t idx = 0;
                if (!list_index_ok(list, vals[in->binop.rhs], in->aux_type, &idx)) {
                    trap_site(ctx, active, SMT_SITE_BOUNDS, fn->id, inst_idx, UINT32_MAX);
                    break;
                }
                out = list->items[idx];
                break;
            }
            case IR_LIST_SET: {
                run_list_t *list = vals[in->list_set.list].list;
                size_t idx = 0;
                if (!list_index_ok(list, vals[in->list_set.index], in->list_set.index_type,
                                   &idx)) {
                    trap_site(ctx, active, SMT_SITE_BOUNDS, fn->id, inst_idx, UINT32_MAX);
                    break;
                }
                list->items[idx] = vals[in->list_set.val];
                break;
            }
            case IR_LIST_PUSH: {
                run_list_t *list = vals[in->binop.lhs].list;
                if (list == nullptr || list->len >= MAX_LIST_CAP) {
                    stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                    break;
                }
                if (list->len == list->cap) {
                    size_t next_cap = list->cap < 4 ? 4 : list->cap * 2;
                    if (next_cap > MAX_LIST_CAP) {
                        next_cap = MAX_LIST_CAP;
                    }
                    run_val_t *items = arena_alloc(ctx->arena, next_cap * sizeof *items);
                    if (items == nullptr) {
                        stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                        break;
                    }
                    if (list->len > 0) {
                        memcpy(items, list->items, list->len * sizeof *items);
                    }
                    list->items = items;
                    list->cap = next_cap;
                }
                list->items[list->len++] = vals[in->binop.rhs];
                break;
            }
            case IR_STR_BUILD: {
                xo_strbuf_t sb;
                xo_strbuf_init(&sb);
                for (uint32_t i = 0; i < in->str_build.part_count; i++) {
                    ir_str_part_t part = fn->str_parts.items[in->str_build.part_start + i];
                    if (!part.is_hole) {
                        ir_str_t s = mod->strings.items[part.str_id];
                        if (s.len > 0) {
                            xo_strbuf_bytes(&sb, s.ptr, (int64_t)s.len);
                        }
                    } else {
                        fmt_value(mod, &sb, part.type, vals[part.val], false);
                    }
                }
                size_t len = sb.len;
                char *copy = arena_alloc(ctx->arena, len + 1);
                if (copy == nullptr) {
                    xo_strbuf_destroy(&sb);
                    stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                    break;
                }
                if (len > 0) {
                    memcpy(copy, sb.data, len);
                }
                copy[len] = '\0';
                xo_strbuf_destroy(&sb);
                out.str.ptr = len > 0 ? copy : "";
                out.str.len = len;
                break;
            }
            case IR_STR_LEN:
                out.u = (uint64_t)vals[in->unop.operand].str.len;
                break;
            case IR_STR_GET: {
                run_val_t sv = vals[in->binop.lhs];
                run_val_t iv = vals[in->binop.rhs];
                type_id_t ity = type_is_int(in->aux_type) ? in->aux_type : TYPE_I64;
                bool ok = false;
                size_t pos = 0;
                if (type_is_signed_int(ity)) {
                    int64_t s = sign_ext(iv.u, ity);
                    if (s >= 0 && (uint64_t)s < sv.str.len) {
                        ok = true;
                        pos = (size_t)s;
                    }
                } else {
                    uint64_t u = mask_int(iv.u, ity);
                    if (u < sv.str.len) {
                        ok = true;
                        pos = (size_t)u;
                    }
                }
                if (!ok) {
                    trap_site(ctx, active, SMT_SITE_BOUNDS, fn->id, inst_idx, UINT32_MAX);
                    break;
                }
                out.u = (uint8_t)sv.str.ptr[pos];
                break;
            }
            case IR_STR_SLICE:
            case IR_STR_CASE:
            case IR_STR_REPEAT:
            case IR_STR_JOIN:
            case IR_STR_PARSE_INT:
            case IR_STR_PARSE_FLOAT:
                stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                break;
            case IR_CALL: {
                if (in->call.target >= mod->fns.len) {
                    stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                    break;
                }
                const ir_fn_t *callee = &mod->fns.items[in->call.target];
                uint32_t argc = in->call.arg_count;
                run_val_t *cargs =
                    argc > 0 ? arena_alloc(ctx->arena, argc * sizeof *cargs) : nullptr;
                if (argc > 0 && cargs == nullptr) {
                    stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                    break;
                }
                for (uint32_t i = 0; i < argc; i++) {
                    cargs[i] = vals[fn->args.items[in->call.arg_start + i]];
                }
                const run_val_t *ccaps = nullptr;
                uint32_t cncaps = 0;
                if (in->call.env != IR_VAL_NONE) {
                    ccaps = vals[in->call.env].fn.captures;
                    cncaps = vals[in->call.env].fn.ncaptures;
                }
                bool is_inv = ctx->prog->is_invariant[callee->id];
                bool saved_inv = ctx->in_top_invariant;
                if (active && is_inv) {
                    ctx->in_top_invariant = true;
                }
                call_origin_t sub_origin = {
                    .check_preconds = active && !is_inv,
                    .caller_fn_id = fn->id,
                    .caller_inst = inst_idx,
                    .preconds_left = (uint32_t)callee->preconds.len,
                    .args = cargs,
                    .nargs = argc,
                };
                (void)exec_fn(ctx, callee, cargs, argc, ccaps, cncaps, &sub_origin, &out);
                ctx->in_top_invariant = saved_inv;
                break;
            }
            case IR_CALL_INDIRECT: {
                run_val_t callee_val = vals[in->call_indirect.callee];
                if (callee_val.fn.target == INSTANCE_NONE ||
                    callee_val.fn.target >= mod->fns.len) {
                    stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                    break;
                }
                const ir_fn_t *callee = &mod->fns.items[callee_val.fn.target];
                uint32_t argc = in->call_indirect.arg_count;
                run_val_t *cargs =
                    argc > 0 ? arena_alloc(ctx->arena, argc * sizeof *cargs) : nullptr;
                if (argc > 0 && cargs == nullptr) {
                    stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                    break;
                }
                for (uint32_t i = 0; i < argc; i++) {
                    cargs[i] = vals[fn->args.items[in->call_indirect.arg_start + i]];
                }
                (void)exec_fn(ctx, callee, cargs, argc, callee_val.fn.captures,
                              callee_val.fn.ncaptures, nullptr, &out);
                break;
            }
            case IR_SPAWN: {
                if (in->spawn.target >= mod->fns.len) {
                    stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                    break;
                }
                const ir_fn_t *callee = &mod->fns.items[in->spawn.target];
                /*
                 * If a spawned task itself spawns a nested task (or can fail via
                 * child tasks), replay does not emulate the runtime runner's
                 * `"task failed: ..."` child-frame wrapper; treat as inconclusive
                 * so replay never disagrees with runtime.
                 */
                if (ctx->depth > 1 && callee->task_err_type != TYPE_NEVER) {
                    stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                    break;
                }
                uint32_t cnt = in->spawn.arg_count;
                run_val_t *ccaps = cnt > 0 ? arena_alloc(ctx->arena, cnt * sizeof *ccaps) : nullptr;
                run_val_t *cell = arena_new(ctx->arena, run_val_t);
                if ((cnt > 0 && ccaps == nullptr) || cell == nullptr) {
                    stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                    break;
                }
                for (uint32_t i = 0; i < cnt; i++) {
                    ccaps[i] = vals[fn->args.items[in->spawn.arg_start + i]];
                }
                (void)exec_fn(ctx, callee, nullptr, 0, ccaps, cnt, nullptr, cell);
                out.cell = cell;
                break;
            }
            case IR_JOIN:
                if (vals[in->unop.operand].cell == nullptr) {
                    stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                } else {
                    out = *vals[in->unop.operand].cell;
                }
                break;
            case IR_JOIN_FRAME_ENTER:
                break;
            case IR_JOIN_FRAME_EXIT:
                if (in->type != TYPE_UNIT) {
                    stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                }
                break;
            case IR_NOW_MS:
            case IR_RTCALL:
                stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                break;
            case IR_CHECK: {
                uint32_t clause = in->check.clause;
                const ir_clause_t *c = &mod->clauses.items[clause];
                bool ok = vals[in->check.operand].b;
                if (c->kind == IR_CLAUSE_REQUIRES) {
                    if (!ok) {
                        if (ctx->checking_entry_invariants || ctx->depth == 1) {
                            stop_run(ctx, SMT_RUN_INCONCLUSIVE);
                        } else if (origin != nullptr && origin->check_preconds) {
                            trap_site(ctx, true, SMT_SITE_PRECOND, origin->caller_fn_id,
                                      origin->caller_inst, clause);
                        } else {
                            stop_run(ctx, SMT_RUN_PASSED);
                        }
                        break;
                    }
                    if (origin != nullptr && origin->check_preconds &&
                        origin->preconds_left > 0 && --origin->preconds_left == 0) {
                        (void)check_call_args(ctx, fn, origin);
                        origin->check_preconds = false;
                    }
                    break;
                }
                if (!ok) {
                    trap_site(ctx, active, SMT_SITE_CHECK, fn->id, inst_idx, clause);
                }
                break;
            }
            case IR_PRINT:
            case IR_SLEEP_MS:
            case IR_LIST_RESERVE:
            case IR_RETAIN:
            case IR_RELEASE:
            case IR_RELEASE_SLOT:
            case IR_SCOPE_ENTER:
            case IR_SCOPE_EXIT:
            case IR_REGION_ENTER:
            case IR_REGION_EXIT:
                break;
            }

            if (in->result < fn->nvalues) {
                vals[in->result] = out;
            }
        }
        if (ctx->stopped) {
            break;
        }
        switch (blk->term.kind) {
        case IR_TERM_BR:
            bb = blk->term.target;
            break;
        case IR_TERM_COND_BR:
            bb = vals[blk->term.cond].b ? blk->term.target : blk->term.else_bb;
            break;
        case IR_TERM_RET:
            if (ret_out != nullptr) {
                *ret_out =
                    blk->term.ret_val < fn->nvalues ? vals[blk->term.ret_val] : (run_val_t){0};
            }
            ctx->depth--;
            return true;
        case IR_TERM_NONE:
        case IR_TERM_UNREACHABLE:
            stop_run(ctx, SMT_RUN_INCONCLUSIVE);
            break;
        }
    }
    ctx->depth--;
    return false;
}

/* Ensures every reconstructed shape (including inside lists/sums) satisfies its invariants. */
static bool valid_entry_value(run_ctx_t *ctx, run_val_t val, type_id_t type, uint32_t depth) {
    const ir_module_t *mod = ctx->mod;
    if (depth > MAX_DECODE_DEPTH) {
        return false;
    }
    if (type_is_shape(mod->types, type)) {
        shape_id_t sid = type_shape_id(mod->types, type);
        uint32_t nfields = mod->shapes->items[sid].nfields;
        for (uint32_t f = 0; f < nfields; f++) {
            if (!valid_entry_value(ctx, val.fields[f], ir_field_type(mod, sid, f), depth + 1)) {
                return false;
            }
        }
        if (mod->shape_specs != nullptr) {
            const ir_clause_list_t *list = &mod->shape_specs[sid].invariants;
            for (size_t i = 0; i < list->len; i++) {
                uint32_t method_id = mod->clauses.items[list->items[i]].method;
                run_val_t ok = {0};
                if (!exec_fn(ctx, &mod->fns.items[method_id], &val, 1, nullptr, 0, nullptr, &ok) ||
                    ctx->stopped || !ok.b) {
                    return false;
                }
            }
        }
        return true;
    }
    if (type_is_tuple(mod->types, type)) {
        const tuple_sig_t *ts = type_tuple_sig(mod->types, type);
        for (uint32_t i = 0; ts != nullptr && val.fields != nullptr && i < ts->nelems; i++) {
            if (!valid_entry_value(ctx, val.fields[i], ts->elems[i], depth + 1)) {
                return false;
            }
        }
        return true;
    }
    if (type_is_map(mod->types, type) && val.map != nullptr) {
        const map_sig_t *ms = type_map_sig(mod->types, type);
        for (size_t i = 0; ms != nullptr && i < val.map->used; i++) {
            if (!val.map->entries[i].alive) {
                continue;
            }
            if (!valid_entry_value(ctx, val.map->entries[i].key, ms->key, depth + 1) ||
                !valid_entry_value(ctx, val.map->entries[i].val, ms->val, depth + 1)) {
                return false;
            }
        }
        return true;
    }
    if (type_is_sum(mod->types, type)) {
        type_id_t vty = type_sum_variant_type(mod->types, type, val.sum.tag);
        return vty == TYPE_UNIT || valid_entry_value(ctx, *val.sum.payload, vty, depth + 1);
    }
    if (type_is_list(mod->types, type) && val.list != nullptr) {
        type_id_t elem = type_list_elem(mod->types, type);
        if (!smt_type_has_heap(mod, elem) && !type_is_shape(mod->types, elem) &&
            !type_is_tuple(mod->types, elem) && !type_is_sum(mod->types, elem)) {
            return true;
        }
        for (size_t i = 0; i < val.list->len; i++) {
            if (!valid_entry_value(ctx, val.list->items[i], elem, depth + 1)) {
                return false;
            }
        }
    }
    return true;
}

static bool decode_entry(run_ctx_t *ctx, const ir_fn_t *fn, run_val_t *args, run_val_t *caps) {
    ctx->entry_lists.len = 0;
    ctx->entry_maps.len = 0;
    ctx->map_witness_groups = 0;
    for (uint32_t i = 0; i < fn->nparams; i++) {
        type_id_t pt = fn->slots.items[fn->params[i]].type;
        if (!decode_term(ctx, ctx->script->params[i], pt, 0, &args[i])) {
            return false;
        }
    }
    for (uint32_t i = 0; i < fn->ncaptures; i++) {
        type_id_t ct = fn->slots.items[fn->captures[i]].type;
        if (!decode_term(ctx, ctx->script->captures[i], ct, 0, &caps[i])) {
            return false;
        }
    }
    return true;
}

smt_run_t smt_run_counterexample(arena_t *arena, const smt_program_t *prog,
                                 const smt_script_t *script, size_t index, smt_solver_t *z3,
                                 arena_t *model_arena, const char **model) {
    if (arena == nullptr || prog == nullptr || script == nullptr || z3 == nullptr ||
        index >= script->obligations.len || script->fn_id >= prog->mod->fns.len) {
        return SMT_RUN_INCONCLUSIVE;
    }
    const smt_obligation_t *ob = &script->obligations.items[index];
    if (ob->site.kind == SMT_SITE_NONE) {
        return SMT_RUN_INCONCLUSIVE;
    }
    const ir_module_t *mod = prog->mod;
    const ir_fn_t *fn = &mod->fns.items[script->fn_id];
    run_ctx_t ctx = {
        .arena = arena,
        .prog = prog,
        .mod = mod,
        .script = script,
        .z3 = z3,
        .target = ob->site,
        .overlong = {.arena = arena},
        .outcome = SMT_RUN_PASSED,
    };

    run_val_t *args =
        fn->nparams > 0 ? arena_alloc_zeroed(arena, fn->nparams * sizeof *args) : nullptr;
    run_val_t *caps =
        fn->ncaptures > 0 ? arena_alloc_zeroed(arena, fn->ncaptures * sizeof *caps) : nullptr;
    if ((fn->nparams > 0 && args == nullptr) || (fn->ncaptures > 0 && caps == nullptr)) {
        return SMT_RUN_INCONCLUSIVE;
    }
    if (!decode_entry(&ctx, fn, args, caps)) {
        if (ctx.overlong.oom || ctx.overlong.len == 0) {
            return SMT_RUN_INCONCLUSIVE;
        }
        /* Retry with under-constrained entry lists bounded to small lengths. */
        smt_sb_t clamp = {.arena = arena};
        smt_sb_printf(&clamp, "(push 1)\n%s(check-sat)\n(get-model)\n", ctx.overlong.data);
        if (clamp.oom) {
            return SMT_RUN_INCONCLUSIVE;
        }
        const char *refined = "";
        smt_verdict_t v = smt_solve(z3, clamp.data, clamp.len, &refined);
        if (v == SMT_SAT) {
            ctx.map_witnesses_ready = true;
        } else if (v == SMT_UNSAT) {
            static const char pop[] = "(pop 1)\n(check-sat)\n(get-model)\n";
            v = smt_solve(z3, pop, sizeof pop - 1, &refined);
        }
        if (v == SMT_SAT && model != nullptr && model_arena != nullptr && *refined != '\0') {
            size_t rlen = strlen(refined);
            char *copy = arena_alloc(model_arena, rlen + 1);
            if (copy != nullptr) {
                memcpy(copy, refined, rlen + 1);
                *model = copy;
            }
        }
        ctx.clamped_lists = true;
        if (v != SMT_SAT || !decode_entry(&ctx, fn, args, caps)) {
            return SMT_RUN_INCONCLUSIVE;
        }
    }

    ctx.checking_entry_invariants = true;
    for (uint32_t i = 0; i < fn->nparams; i++) {
        type_id_t pt = fn->slots.items[fn->params[i]].type;
        if (!valid_entry_value(&ctx, args[i], pt, 0)) {
            return SMT_RUN_INCONCLUSIVE;
        }
    }
    for (uint32_t i = 0; i < fn->ncaptures; i++) {
        type_id_t ct = fn->slots.items[fn->captures[i]].type;
        if (!valid_entry_value(&ctx, caps[i], ct, 0)) {
            return SMT_RUN_INCONCLUSIVE;
        }
    }
    ctx.checking_entry_invariants = false;
    ctx.steps = 0;

    run_val_t ret = {0};
    (void)exec_fn(&ctx, fn, args, fn->nparams, caps, fn->ncaptures, nullptr, &ret);
    return ctx.stopped ? ctx.outcome : SMT_RUN_PASSED;
}
