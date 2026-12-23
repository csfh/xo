/*
 * llvmgen/hotswap/slots.c - Signature keys, loaded-hash tracking, slot
 * registration, and watched-path collection for hot-swap sessions.
 */

#include "llvmgen/hotswap/internal.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/time.h"
#include "cache/cache.h"
#include "ir/lower.h"
#include "ir/region.h"
#include "types/check.h"
#include "xo_rt.h"

char *hs_dup_cstr(const char *s) {
    if (s == nullptr) {
        s = "";
    }
    size_t n = strlen(s);
    char *p = malloc(n + 1);
    if (p == nullptr) {
        return nullptr;
    }
    memcpy(p, s, n + 1);
    return p;
}

void hs_set_err(xo_hotswap_t *hs, const char *msg) {
    free(hs->last_error);
    hs->last_error = hs_dup_cstr(msg != nullptr ? msg : "hot-swap error");
}

void hs_set_err_buf(char *buf, size_t cap, const char *msg) {
    if (buf != nullptr && cap > 0) {
        snprintf(buf, cap, "%s", msg != nullptr ? msg : "hot-swap error");
    }
}

bool hs_read_file_into_arena(arena_t *arena, const char *path, str_t *out,
                                 char *err_buf, size_t err_cap) {
    FILE *fp = fopen(path, "rb");
    if (fp == nullptr) {
        snprintf(err_buf, err_cap, "cannot open '%s': %s", path, strerror(errno));
        return false;
    }
    size_t cap = 4096;
    size_t len = 0;
    char *buf = malloc(cap);
    if (buf == nullptr) {
        fclose(fp);
        hs_set_err_buf(err_buf, err_cap, "out of memory");
        return false;
    }
    for (;;) {
        if (len == cap) {
            if (len > LEX_SOURCE_MAX) {
                free(buf);
                fclose(fp);
                snprintf(err_buf, err_cap, "'%s' is too large", path);
                return false;
            }
            size_t next = cap > LEX_SOURCE_MAX / 2 + 1 ? LEX_SOURCE_MAX + 1 : cap * 2;
            char *grown = realloc(buf, next);
            if (grown == nullptr) {
                free(buf);
                fclose(fp);
                hs_set_err_buf(err_buf, err_cap, "out of memory");
                return false;
            }
            buf = grown;
            cap = next;
        }
        size_t nread = fread(buf + len, 1, cap - len, fp);
        len += nread;
        if (ferror(fp)) {
            free(buf);
            fclose(fp);
            snprintf(err_buf, err_cap, "cannot read '%s'", path);
            return false;
        }
        if (feof(fp)) {
            break;
        }
    }
    fclose(fp);
    if (len == 0) {
        free(buf);
        *out = (str_t){.ptr = "", .len = 0};
        return true;
    }
    char *copy = arena_alloc(arena, len);
    if (copy == nullptr) {
        free(buf);
        hs_set_err_buf(err_buf, err_cap, "out of memory");
        return false;
    }
    memcpy(copy, buf, len);
    free(buf);
    *out = (str_t){.ptr = copy, .len = len};
    return true;
}

/* ---- Structural signature key builder ---- */

void hs_sb_append(str_builder_t *sb, const char *s, size_t n) {
    if (sb->oom || n == 0) {
        return;
    }
    if (sb->len + n + 1 > sb->cap) {
        size_t next = sb->cap == 0 ? 128 : sb->cap * 2;
        while (next < sb->len + n + 1) {
            next *= 2;
        }
        char *grown = realloc(sb->buf, next);
        if (grown == nullptr) {
            sb->oom = true;
            return;
        }
        sb->buf = grown;
        sb->cap = next;
    }
    memcpy(sb->buf + sb->len, s, n);
    sb->len += n;
    sb->buf[sb->len] = '\0';
}

void hs_sb_cstr(str_builder_t *sb, const char *s) {
    if (s != nullptr) {
        hs_sb_append(sb, s, strlen(s));
    }
}

static void append_type_sig(str_builder_t *sb, const ir_module_t *ir, type_id_t tid, uint32_t depth) {
    if (depth > 64) {
        hs_sb_cstr(sb, "<?>");
        return;
    }
    switch (tid) {
    case TYPE_UNIT: hs_sb_cstr(sb, "unit"); return;
    case TYPE_BOOL: hs_sb_cstr(sb, "bool"); return;
    case TYPE_I8: hs_sb_cstr(sb, "i8"); return;
    case TYPE_I16: hs_sb_cstr(sb, "i16"); return;
    case TYPE_I32: hs_sb_cstr(sb, "i32"); return;
    case TYPE_I64: hs_sb_cstr(sb, "i64"); return;
    case TYPE_UI8: hs_sb_cstr(sb, "ui8"); return;
    case TYPE_UI16: hs_sb_cstr(sb, "ui16"); return;
    case TYPE_UI32: hs_sb_cstr(sb, "ui32"); return;
    case TYPE_UI64: hs_sb_cstr(sb, "ui64"); return;
    case TYPE_F32: hs_sb_cstr(sb, "f32"); return;
    case TYPE_F64: hs_sb_cstr(sb, "f64"); return;
    case TYPE_STR: hs_sb_cstr(sb, "str"); return;
    case TYPE_BYTES: hs_sb_cstr(sb, "bytes"); return;
    case TYPE_LOCATOR: hs_sb_cstr(sb, "locator"); return;
    case TYPE_DURATION: hs_sb_cstr(sb, "duration"); return;
    default: break;
    }
    if (type_is_list(ir->types, tid)) {
        hs_sb_cstr(sb, "[");
        append_type_sig(sb, ir, type_list_elem(ir->types, tid), depth + 1);
        hs_sb_cstr(sb, "]");
        return;
    }
    if (type_is_shape(ir->types, tid)) {
        shape_id_t sid = type_shape_id(ir->types, tid);
        if (ir->shapes != nullptr && sid < ir->shapes->len) {
            const shape_info_t *sh = &ir->shapes->items[sid];
            hs_sb_append(sb, sh->name.ptr, sh->name.len);
            hs_sb_cstr(sb, "{");
            for (uint32_t f = 0; f < sh->nfields; f++) {
                if (f > 0) hs_sb_cstr(sb, ",");
                const shape_member_t *mem = &sh->members.items[f];
                hs_sb_append(sb, mem->name.ptr, mem->name.len);
                hs_sb_cstr(sb, ":");
                append_type_sig(sb, ir, ir_field_type(ir, sid, f), depth + 1);
            }
            hs_sb_cstr(sb, "}");
        } else {
            char tmp[32];
            snprintf(tmp, sizeof tmp, "shape#%" PRIu32, sid);
            hs_sb_cstr(sb, tmp);
        }
        return;
    }
    const type_t *t = type_get(ir->types, tid);
    if (t != nullptr && t->kind == TYPE_KIND_TUPLE) {
        const tuple_sig_t *ts = type_tuple_sig(ir->types, tid);
        hs_sb_cstr(sb, "(");
        if (ts != nullptr) {
            for (uint32_t i = 0; i < ts->nelems; i++) {
                if (i > 0) hs_sb_cstr(sb, ",");
                append_type_sig(sb, ir, ts->elems[i], depth + 1);
            }
        }
        hs_sb_cstr(sb, ")");
        return;
    }
    if (t != nullptr && t->kind == TYPE_KIND_OPTION) {
        hs_sb_cstr(sb, "option(");
        append_type_sig(sb, ir, t->elem_type, depth + 1);
        hs_sb_cstr(sb, ")");
        return;
    }
    if (t != nullptr && t->kind == TYPE_KIND_MAP) {
        const map_sig_t *ms = type_map_sig(ir->types, tid);
        hs_sb_cstr(sb, "map(");
        if (ms != nullptr) {
            append_type_sig(sb, ir, ms->key, depth + 1);
            hs_sb_cstr(sb, ",");
            append_type_sig(sb, ir, ms->val, depth + 1);
        }
        hs_sb_cstr(sb, ")");
        return;
    }
    if (t != nullptr && t->kind == TYPE_KIND_RESULT) {
        const result_sig_t *rs = type_result_sig(ir->types, tid);
        hs_sb_cstr(sb, "result(");
        if (rs != nullptr) {
            append_type_sig(sb, ir, rs->ok, depth + 1);
            hs_sb_cstr(sb, ",");
            append_type_sig(sb, ir, rs->err, depth + 1);
        }
        hs_sb_cstr(sb, ")");
        return;
    }
    if (t != nullptr && t->kind == TYPE_KIND_TASK) {
        const task_sig_t *ts = type_task_sig(ir->types, tid);
        hs_sb_cstr(sb, "task(");
        if (ts != nullptr) {
            append_type_sig(sb, ir, ts->ok, depth + 1);
            hs_sb_cstr(sb, ",");
            append_type_sig(sb, ir, ts->err, depth + 1);
        }
        hs_sb_cstr(sb, ")");
        return;
    }
    if (t != nullptr && t->kind == TYPE_KIND_NEVER) {
        hs_sb_cstr(sb, "never");
        return;
    }
    if (t != nullptr && t->kind == TYPE_KIND_CLOSURE) {
        const closure_sig_t *cs = type_closure_sig(ir->types, tid);
        hs_sb_cstr(sb, "closure(");
        if (cs != nullptr) {
            for (uint32_t p = 0; p < cs->nparams; p++) {
                if (p > 0) hs_sb_cstr(sb, ",");
                append_type_sig(sb, ir, cs->params[p], depth + 1);
            }
            hs_sb_cstr(sb, ")->");
            append_type_sig(sb, ir, cs->ret, depth + 1);
        } else {
            hs_sb_cstr(sb, ")");
        }
        return;
    }
    if (t != nullptr && t->kind == TYPE_KIND_UNION) {
        const union_sig_t *us = type_union_sig(ir->types, tid);
        hs_sb_cstr(sb, "union(");
        if (us != nullptr) {
            for (uint32_t v = 0; v < us->nvariants; v++) {
                if (v > 0) hs_sb_cstr(sb, ",");
                append_type_sig(sb, ir, us->variants[v], depth + 1);
            }
        }
        hs_sb_cstr(sb, ")");
        return;
    }
    if (t != nullptr && t->kind == TYPE_KIND_FN) {
        hs_sb_cstr(sb, "fn");
        return;
    }
    char tmp[32];
    snprintf(tmp, sizeof tmp, "t#%" PRIu32, tid);
    hs_sb_cstr(sb, tmp);
}

char *hs_build_fn_sig_key(const ir_module_t *ir, const ir_fn_t *fn, char **display_out) {
    str_builder_t sb = {0};
    const char *dname = nullptr;
    if (fn->id == 0) {
        hs_sb_cstr(&sb, "<main>");
        dname = "<main>";
    } else if (fn->name.len > 0 && fn->name.ptr != nullptr) {
        hs_sb_append(&sb, fn->name.ptr, fn->name.len);
    } else if (fn->is_task) {
        char tmp[32];
        snprintf(tmp, sizeof tmp, "<task#%" PRIu32 ">", fn->id);
        hs_sb_cstr(&sb, tmp);
    } else {
        char tmp[32];
        snprintf(tmp, sizeof tmp, "<fn#%" PRIu32 ">", fn->id);
        hs_sb_cstr(&sb, tmp);
    }
    if (display_out != nullptr) {
        *display_out = hs_dup_cstr(dname != nullptr ? dname : (sb.buf != nullptr ? sb.buf : "<fn>"));
    }
    if (fn->ncaptures > 0) {
        hs_sb_cstr(&sb, "[");
        for (uint32_t c = 0; c < fn->ncaptures; c++) {
            if (c > 0) hs_sb_cstr(&sb, ",");
            ir_slot_id_t cs = fn->captures[c];
            type_id_t ct = cs < fn->slots.len ? fn->slots.items[cs].type : TYPE_NONE;
            append_type_sig(&sb, ir, ct, 0);
        }
        hs_sb_cstr(&sb, "]");
    }
    hs_sb_cstr(&sb, "(");
    for (uint32_t p = 0; p < fn->nparams; p++) {
        if (p > 0) hs_sb_cstr(&sb, ",");
        ir_slot_id_t ps = fn->params[p];
        type_id_t pt = ps < fn->slots.len ? fn->slots.items[ps].type : TYPE_NONE;
        append_type_sig(&sb, ir, pt, 0);
    }
    hs_sb_cstr(&sb, ")->");
    append_type_sig(&sb, ir, fn->return_type, 0);
    if (sb.oom) {
        free(sb.buf);
        return nullptr;
    }
    return sb.buf;
}

bool hs_build_salt(arena_t *arena, ir_hash_salt_t *out) {
    unsigned major = 0, minor = 0, patch = 0;
    LLVMGetVersion(&major, &minor, &patch);
    char llvm_ver[48];
    snprintf(llvm_ver, sizeof llvm_ver, "%u.%u.%u", major, minor, patch);
    const char *triple = nullptr, *cpu = nullptr, *features = nullptr;
    if (!llvmgen_host_info(arena, &triple, &cpu, &features)) {
        return false;
    }
    const char *llvm_copy = arena_strndup(arena, llvm_ver, strlen(llvm_ver));
    if (llvm_copy == nullptr) {
        return false;
    }
    uint16_t endian_probe = 1;
    uint8_t is_big = (*(const uint8_t *)&endian_probe == 0) ? 1u : 0u;
    *out = (ir_hash_salt_t){
        .xo_version = XO_VERSION,
        .llvm_version = llvm_copy,
        .target_triple = triple,
        .cpu = cpu,
        .features = features,
        .opt_pipeline = "default<O2>",
        .ptr_bits = (uint32_t)(sizeof(void *) * 8u),
        .endianness = is_big,
    };
    return true;
}

bool hs_hash_is_loaded(const xo_hotswap_t *hs, const uint8_t hash[XO_BLAKE3_OUT_LEN]) {
    for (size_t i = 0; i < hs->loaded_len; i++) {
        if (memcmp(hs->loaded[i].hash, hash, XO_BLAKE3_OUT_LEN) == 0) {
            return true;
        }
    }
    return false;
}

bool hs_record_loaded_hash(xo_hotswap_t *hs, const uint8_t hash[XO_BLAKE3_OUT_LEN]) {
    if (hs_hash_is_loaded(hs, hash)) {
        return true;
    }
    if (hs->loaded_len == hs->loaded_cap) {
        size_t next = hs->loaded_cap == 0 ? 16 : hs->loaded_cap * 2;
        hs_loaded_hash_t *grown = realloc(hs->loaded, next * sizeof *grown);
        if (grown == nullptr) {
            return false;
        }
        hs->loaded = grown;
        hs->loaded_cap = next;
    }
    memcpy(hs->loaded[hs->loaded_len++].hash, hash, XO_BLAKE3_OUT_LEN);
    return true;
}

hs_slot_entry_t *hs_find_entry(xo_hotswap_t *hs, const char *sig_key) {
    for (size_t i = 0; i < hs->entries_len; i++) {
        if (strcmp(hs->entries[i].sig_key, sig_key) == 0) {
            return &hs->entries[i];
        }
    }
    return nullptr;
}

bool hs_register_slot_symbol(xo_hotswap_t *hs, uint32_t slot_id, char *err_buf, size_t err_cap) {
    _Atomic(void *) *addr = xo_fn_slot_addr(slot_id);
    if (addr == nullptr) {
        hs_set_err_buf(err_buf, err_cap, "invalid dispatch slot address");
        return false;
    }
    char sym_name[32];
    snprintf(sym_name, sizeof sym_name, "xo.slot.%" PRIu32, slot_id);
    LLVMOrcCSymbolMapPair pair = {
        .Name = LLVMOrcLLJITMangleAndIntern(hs->jit, sym_name),
        .Sym = {
            .Address = (LLVMOrcExecutorAddress)(uintptr_t)addr,
            .Flags = {
                .GenericFlags = LLVMJITSymbolGenericFlagsExported,
                .TargetFlags = 0,
            },
        },
    };
    LLVMOrcMaterializationUnitRef mu = LLVMOrcAbsoluteSymbols(&pair, 1);
    LLVMErrorRef err = LLVMOrcJITDylibDefine(hs->main_jd, mu);
    if (err != nullptr) {
        char *raw = LLVMGetErrorMessage(err);
        snprintf(err_buf, err_cap, "failed to define %s: %s", sym_name,
                 raw != nullptr ? raw : "unknown error");
        if (raw != nullptr) LLVMDisposeErrorMessage(raw);
        return false;
    }
    return true;
}

void hs_collect_watch_paths(xo_hotswap_t *hs, const module_graph_t *mods) {
    char **paths = nullptr;
    size_t len = 0;
    size_t cap = 0;
    for (size_t mi = 0; mi < mods->modules.len; mi++) {
        const xo_module_t *m = &mods->modules.items[mi];
        if (m->is_std || m->is_virtual_runtime) {
            continue;
        }
        for (size_t fi = 0; fi < m->files.len; fi++) {
            const char *p = m->files.items[fi].path;
            if (p == nullptr || p[0] == '\0') {
                continue;
            }
            char *rp = realpath(p, nullptr);
            const char *use = rp != nullptr ? rp : p;
            bool dup = false;
            for (size_t k = 0; k < len; k++) {
                if (strcmp(paths[k], use) == 0) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                if (len == cap) {
                    size_t next = cap == 0 ? 8 : cap * 2;
                    char **grown = realloc(paths, next * sizeof *grown);
                    if (grown == nullptr) {
                        free(rp);
                        break;
                    }
                    paths = grown;
                    cap = next;
                }
                paths[len++] = rp != nullptr ? rp : hs_dup_cstr(p);
            } else {
                free(rp);
            }
        }
    }
    if (len > 0) {
        for (size_t i = 0; i < hs->watch_len; i++) {
            free(hs->watch_paths[i]);
        }
        free(hs->watch_paths);
        hs->watch_paths = paths;
        hs->watch_len = len;
    } else {
        free(paths);
    }
}

