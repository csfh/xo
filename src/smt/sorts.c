/*
 * smt/sorts.c - Text building, sorts and literals.
 *
 * Symbols are named after the source (`S.Range`, `R<i64+str>`), so an
 * unrelated edit to a program does not change a function's script.
 */

#include "smt/internal.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* ---- Text ---- */

void smt_sb_addn(smt_sb_t *sb, const char *s, size_t n) {
    if (sb->oom) {
        return;
    }
    if (sb->len + n + 1 > sb->cap) {
        size_t cap = sb->cap < 256 ? 256 : sb->cap;
        while (cap < sb->len + n + 1) {
            cap *= 2;
        }
        char *data = arena_alloc(sb->arena, cap);
        if (data == nullptr) {
            sb->oom = true;
            return;
        }
        if (sb->len > 0) {
            memcpy(data, sb->data, sb->len);
        }
        sb->data = data;
        sb->cap = cap;
    }
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

void smt_sb_add(smt_sb_t *sb, const char *s) {
    smt_sb_addn(sb, s, strlen(s));
}

static const char *vfmt(arena_t *arena, const char *fmt, va_list ap) {
    va_list copy;
    va_copy(copy, ap);
    int n = vsnprintf(nullptr, 0, fmt, copy);
    va_end(copy);
    if (n < 0) {
        return nullptr;
    }
    char *buf = arena_alloc(arena, (size_t)n + 1);
    if (buf == nullptr) {
        return nullptr;
    }
    (void)vsnprintf(buf, (size_t)n + 1, fmt, ap);
    return buf;
}

const char *smt_fmt(arena_t *arena, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    const char *s = vfmt(arena, fmt, ap);
    va_end(ap);
    return s != nullptr ? s : "";
}

void smt_sb_printf(smt_sb_t *sb, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    const char *s = vfmt(sb->arena, fmt, ap);
    va_end(ap);
    if (s == nullptr) {
        sb->oom = true;
        return;
    }
    smt_sb_add(sb, s);
}

/* ---- Sorts ---- */

/* A structural name of `type`, for symbols. */
static const char *mangle(smt_enc_t *e, type_id_t type, uint32_t depth) {
    const type_table_t *types = e->prog->mod->types;
    const type_t *t = type_get(types, type);
    if (t == nullptr) {
        return "x";
    }
    if (depth > 16) {
        return smt_fmt(e->arena, "T%" PRIu32, type);
    }
    switch (t->kind) {
    case TYPE_KIND_LIST:
        return smt_fmt(e->arena, "L<%s>", mangle(e, t->elem_type, depth + 1));
    case TYPE_KIND_MAP: {
        const map_sig_t *ms = type_map_sig(types, type);
        return ms == nullptr ? "M"
                             : smt_fmt(e->arena, "M<%s*%s>", mangle(e, ms->key, depth + 1),
                                       mangle(e, ms->val, depth + 1));
    }
    case TYPE_KIND_SHAPE:
        return e->prog->shapes[t->shape_id];
    case TYPE_KIND_TUPLE: {
        const tuple_sig_t *ts = type_tuple_sig(types, type);
        const char *name = "T<";
        for (uint32_t i = 0; ts != nullptr && i < ts->nelems; i++) {
            name = smt_fmt(e->arena, "%s%s%s", name, i > 0 ? "*" : "",
                           mangle(e, ts->elems[i], depth + 1));
        }
        return smt_fmt(e->arena, "%s>", name);
    }
    case TYPE_KIND_OPTION:
        return smt_fmt(e->arena, "O<%s>", mangle(e, t->elem_type, depth + 1));
    case TYPE_KIND_RESULT: {
        const result_sig_t *rs = type_result_sig(types, type);
        return rs == nullptr ? "R"
                             : smt_fmt(e->arena, "R<%s+%s>", mangle(e, rs->ok, depth + 1),
                                       mangle(e, rs->err, depth + 1));
    }
    case TYPE_KIND_UNION: {
        const union_sig_t *us = type_union_sig(types, type);
        const char *name = "U<";
        for (uint32_t v = 0; us != nullptr && v < us->nvariants; v++) {
            name = smt_fmt(e->arena, "%s%s%s", name, v > 0 ? "+" : "",
                           mangle(e, us->variants[v], depth + 1));
        }
        return smt_fmt(e->arena, "%s>", name);
    }
    case TYPE_KIND_FN:
    case TYPE_KIND_CLOSURE:
        return "fn";
    case TYPE_KIND_TASK:
        return "task";
    case TYPE_KIND_NEVER:
        return "never";
    default: {
        char buf[32];
        return smt_fmt(e->arena, "%s", type_name(types, type, buf, sizeof buf));
    }
    }
}

/* The source name of field `field` of shape `sid`. */
static str_t field_source(const smt_enc_t *e, shape_id_t sid, uint32_t field) {
    const shape_info_t *shape = &e->prog->mod->shapes->items[sid];
    for (size_t i = 0; i < shape->members.len; i++) {
        const shape_member_t *m = &shape->members.items[i];
        if (m->kind == MEMBER_FIELD && m->field_index == field) {
            return m->name;
        }
    }
    return STR("?");
}

const char *smt_field_name(smt_enc_t *e, shape_id_t sid, uint32_t field) {
    str_t name = field_source(e, sid, field);
    return smt_fmt(e->arena, "%s.%.*s", e->prog->shapes[sid], STR_ARG(name));
}

const char *smt_shape_cons(smt_enc_t *e, shape_id_t sid) {
    return smt_fmt(e->arena, "mk.%s", e->prog->shapes[sid]);
}

const char *smt_tuple_cons(smt_enc_t *e, type_id_t tuple_ty) {
    return smt_fmt(e->arena, "mk.%s", smt_sort(e, tuple_ty));
}

const char *smt_tuple_field(smt_enc_t *e, type_id_t tuple_ty, uint32_t idx) {
    return smt_fmt(e->arena, "f%" PRIu32 ".%s", idx, smt_sort(e, tuple_ty));
}

const char *smt_variant_cons(smt_enc_t *e, type_id_t sum, uint32_t variant) {
    return smt_fmt(e->arena, "c%" PRIu32 ".%s", variant, smt_sort(e, sum));
}

const char *smt_variant_field(smt_enc_t *e, type_id_t sum, uint32_t variant) {
    return smt_fmt(e->arena, "v%" PRIu32 ".%s", variant, smt_sort(e, sum));
}

const char *smt_sort(smt_enc_t *e, type_id_t type) {
    const ir_module_t *mod = e->prog->mod;
    if (type == TYPE_BOOL || type == TYPE_UNIT) {
        return "Bool";
    }
    if (type_is_str_like(type)) {
        return "String";
    }
    if (type == TYPE_DURATION) {
        return "Int";
    }
    const type_t *t = type_get(mod->types, type);
    if (t == nullptr || (t->kind != TYPE_KIND_SHAPE && t->kind != TYPE_KIND_TUPLE &&
                         t->kind != TYPE_KIND_OPTION && t->kind != TYPE_KIND_RESULT &&
                         t->kind != TYPE_KIND_UNION)) {
        /* Integers; floats, function values, lists and maps as opaque integers. */
        return "Int";
    }
    if (e->sorts[type] != nullptr) {
        return e->sorts[type];
    }
    const char *name = mangle(e, type, 0);
    /* Shapes and tuples cannot contain themselves by value, so this ends. */
    e->sorts[type] = name;

    smt_sb_t ctors = {.arena = e->arena};
    if (t->kind == TYPE_KIND_SHAPE) {
        const shape_info_t *shape = &mod->shapes->items[t->shape_id];
        smt_sb_printf(&ctors, "(%s", smt_shape_cons(e, t->shape_id));
        for (uint32_t f = 0; f < shape->nfields; f++) {
            const char *sort = smt_sort(e, ir_field_type(mod, t->shape_id, f));
            smt_sb_printf(&ctors, " (%s %s)", smt_field_name(e, t->shape_id, f), sort);
        }
        smt_sb_add(&ctors, ")");
    } else if (t->kind == TYPE_KIND_TUPLE) {
        const tuple_sig_t *ts = type_tuple_sig(mod->types, type);
        smt_sb_printf(&ctors, "(mk.%s", name);
        for (uint32_t i = 0; ts != nullptr && i < ts->nelems; i++) {
            const char *sort = smt_sort(e, ts->elems[i]);
            smt_sb_printf(&ctors, " (f%" PRIu32 ".%s %s)", i, name, sort);
        }
        smt_sb_add(&ctors, ")");
    } else {
        uint32_t n = type_sum_variant_count(mod->types, type);
        for (uint32_t v = 0; v < n; v++) {
            const char *sort = smt_sort(e, type_sum_variant_type(mod->types, type, v));
            smt_sb_printf(&ctors, "%s(%s (%s %s))", v > 0 ? " " : "",
                          smt_variant_cons(e, type, v), smt_variant_field(e, type, v), sort);
        }
    }
    smt_sb_printf(&e->prelude, "(declare-datatypes ((%s 0)) ((%s)))\n", name,
                  ctors.len > 0 ? ctors.data : "");
    return name;
}

const char *smt_len0(smt_enc_t *e, uint32_t list) {
    if (e->len0[list] == nullptr) {
        const char *name =
            smt_fmt(e->arena, "len0.%s", mangle(e, e->prog->lists[list], 0));
        smt_sb_printf(&e->prelude, "(declare-const %s (Array Int Int))\n", name);
        e->len0[list] = name;
    }
    return e->len0[list];
}

const char *smt_data0(smt_enc_t *e, uint32_t list) {
    if (e->data0[list] == nullptr) {
        type_id_t elem = e->prog->lists[list];
        const char *sort = smt_sort(e, elem);
        const char *name = smt_fmt(e->arena, "data0.%s", mangle(e, elem, 0));
        smt_sb_printf(&e->prelude, "(declare-const %s (Array Int (Array Int %s)))\n", name,
                      sort);
        e->data0[list] = name;
    }
    return e->data0[list];
}

const char *smt_mlen0(smt_enc_t *e, uint32_t map_idx) {
    if (e->mlen0[map_idx] == nullptr) {
        type_id_t mty = e->prog->maps[map_idx];
        const char *name = smt_fmt(e->arena, "mlen0.%s", mangle(e, mty, 0));
        smt_sb_printf(&e->prelude, "(declare-const %s (Array Int Int))\n", name);
        e->mlen0[map_idx] = name;
    }
    return e->mlen0[map_idx];
}

const char *smt_mhas0(smt_enc_t *e, uint32_t map_idx) {
    if (e->mhas0[map_idx] == nullptr) {
        type_id_t mty = e->prog->maps[map_idx];
        const map_sig_t *ms = type_map_sig(e->prog->mod->types, mty);
        const char *ksort = smt_sort(e, ms->key);
        const char *name = smt_fmt(e->arena, "mhas0.%s", mangle(e, mty, 0));
        smt_sb_printf(&e->prelude, "(declare-const %s (Array Int (Array %s Bool)))\n", name,
                      ksort);
        e->mhas0[map_idx] = name;
    }
    return e->mhas0[map_idx];
}

const char *smt_mval0(smt_enc_t *e, uint32_t map_idx) {
    if (e->mval0[map_idx] == nullptr) {
        type_id_t mty = e->prog->maps[map_idx];
        const map_sig_t *ms = type_map_sig(e->prog->mod->types, mty);
        const char *ksort = smt_sort(e, ms->key);
        const char *vsort = smt_sort(e, ms->val);
        const char *name = smt_fmt(e->arena, "mval0.%s", mangle(e, mty, 0));
        smt_sb_printf(&e->prelude, "(declare-const %s (Array Int (Array %s %s)))\n", name,
                      ksort, vsort);
        e->mval0[map_idx] = name;
    }
    return e->mval0[map_idx];
}

/* ---- Literals ---- */

void smt_int_bounds(type_id_t type, const char **lo, const char **hi, const char **span) {
    static const struct {
        const char *lo;
        const char *hi;
        const char *span;
    } bounds[] = {
        {"(- 128)", "127", "256"},
        {"(- 32768)", "32767", "65536"},
        {"(- 2147483648)", "2147483647", "4294967296"},
        {"(- 9223372036854775808)", "9223372036854775807", "18446744073709551616"},
        {"0", "255", "256"},
        {"0", "65535", "65536"},
        {"0", "4294967295", "4294967296"},
        {"0", "18446744073709551615", "18446744073709551616"},
    };
    uint32_t i = type_is_int(type) ? type - TYPE_I8 : TYPE_I64 - TYPE_I8;
    *lo = bounds[i].lo;
    *hi = bounds[i].hi;
    *span = bounds[i].span;
}

const char *smt_int_literal(smt_enc_t *e, type_id_t type, uint64_t bits) {
    uint32_t width = 64;
    if (type_is_int(type)) {
        width = 8u << ((type - TYPE_I8) % 4);
    }
    if (width < 64) {
        bits &= (UINT64_C(1) << width) - 1;
    }
    if (type_is_signed_int(type) && (bits >> (width - 1)) != 0) {
        uint64_t mask = width < 64 ? (UINT64_C(1) << width) - 1 : UINT64_MAX;
        uint64_t magnitude = (~bits & mask) + 1;
        return smt_fmt(e->arena, "(- %" PRIu64 ")", magnitude);
    }
    return smt_fmt(e->arena, "%" PRIu64, bits);
}

/*
 * An xo string is bytes, so each byte is one character of the SMT string,
 * whatever it spells in UTF-8: equality and concatenation then agree with
 * the program's, and so would a length. Scalar values would not.
 */
const char *smt_str_literal(smt_enc_t *e, const char *s, size_t len) {
    smt_sb_t sb = {.arena = e->arena};
    smt_sb_add(&sb, "\"");
    for (size_t i = 0; i < len; i++) {
        unsigned char ch = (unsigned char)s[i];
        if (ch == '"') {
            smt_sb_add(&sb, "\"\"");
        } else if (ch >= 0x20 && ch < 0x7F && ch != '\\') {
            smt_sb_addn(&sb, &s[i], 1);
        } else {
            smt_sb_printf(&sb, "\\u{%x}", ch);
        }
    }
    smt_sb_add(&sb, "\"");
    return sb.oom ? "\"\"" : sb.data;
}
