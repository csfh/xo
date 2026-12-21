/*
 * llvmgen/hotswap.c - Per-function ORC LLJIT hot-swap session.
 */

#include "llvmgen/hotswap.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <llvm-c/Core.h>
#include <llvm-c/Error.h>
#include <llvm-c/LLJIT.h>
#include <llvm-c/Orc.h>

#include "base/arena.h"
#include "base/blake3.h"
#include "base/time.h"
#include "cache/cache.h"
#include "ir/hash.h"
#include "ir/ir.h"
#include "ir/lower.h"
#include "ir/region.h"
#include "llvmgen/internal.h"
#include "modules/loader.h"
#include "types/check.h"
#include "xo_rt.h"

#ifndef XO_VERSION
#define XO_VERSION "0.1.0"
#endif

typedef struct hs_slot_entry_t {
    char *sig_key;
    char *display_name;
    uint32_t slot_id;
    uint8_t hash[XO_BLAKE3_OUT_LEN];
} hs_slot_entry_t;

typedef struct hs_loaded_hash_t {
    uint8_t hash[XO_BLAKE3_OUT_LEN];
} hs_loaded_hash_t;

struct xo_hotswap_t {
    char *entry_path;
    bool use_cache;

    LLVMOrcLLJITRef jit;
    LLVMOrcJITDylibRef main_jd;

    uint32_t gen;
    uint32_t main_slot_id;
    char *main_sig_key;
    type_id_t main_return_type;
    bool main_uses_wrapper;

    hs_slot_entry_t *entries;
    size_t entries_len;
    size_t entries_cap;

    /* Content-addressed hashes already materialized in `main_jd`. */
    hs_loaded_hash_t *loaded;
    size_t loaded_len;
    size_t loaded_cap;

    /* One ResourceTracker per committed generation (kept alive until destroy). */
    LLVMOrcResourceTrackerRef *gen_rts;
    size_t gen_rts_len;
    size_t gen_rts_cap;

    /* Local user `.xo` files from the most recent successful load. */
    char **watch_paths;
    size_t watch_len;

    /* Heap-owned status strings returned in `xo_hotswap_stats_t`. */
    char *last_swapped;
    char *last_error;
};

static char *dup_cstr(const char *s) {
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

static void set_err(xo_hotswap_t *hs, const char *msg) {
    free(hs->last_error);
    hs->last_error = dup_cstr(msg != nullptr ? msg : "hot-swap error");
}

static void set_err_buf(char *buf, size_t cap, const char *msg) {
    if (buf != nullptr && cap > 0) {
        snprintf(buf, cap, "%s", msg != nullptr ? msg : "hot-swap error");
    }
}

static bool read_file_into_arena(arena_t *arena, const char *path, str_t *out,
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
        set_err_buf(err_buf, err_cap, "out of memory");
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
                set_err_buf(err_buf, err_cap, "out of memory");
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
        set_err_buf(err_buf, err_cap, "out of memory");
        return false;
    }
    memcpy(copy, buf, len);
    free(buf);
    *out = (str_t){.ptr = copy, .len = len};
    return true;
}

/* ---- Structural signature key builder ---- */

typedef struct str_builder_t {
    char *buf;
    size_t len;
    size_t cap;
    bool oom;
} str_builder_t;

static void sb_append(str_builder_t *sb, const char *s, size_t n) {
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

static void sb_cstr(str_builder_t *sb, const char *s) {
    if (s != nullptr) {
        sb_append(sb, s, strlen(s));
    }
}

static void append_type_sig(str_builder_t *sb, const ir_module_t *ir, type_id_t tid, uint32_t depth) {
    if (depth > 64) {
        sb_cstr(sb, "<?>");
        return;
    }
    switch (tid) {
    case TYPE_UNIT: sb_cstr(sb, "unit"); return;
    case TYPE_BOOL: sb_cstr(sb, "bool"); return;
    case TYPE_I8: sb_cstr(sb, "i8"); return;
    case TYPE_I16: sb_cstr(sb, "i16"); return;
    case TYPE_I32: sb_cstr(sb, "i32"); return;
    case TYPE_I64: sb_cstr(sb, "i64"); return;
    case TYPE_UI8: sb_cstr(sb, "ui8"); return;
    case TYPE_UI16: sb_cstr(sb, "ui16"); return;
    case TYPE_UI32: sb_cstr(sb, "ui32"); return;
    case TYPE_UI64: sb_cstr(sb, "ui64"); return;
    case TYPE_F32: sb_cstr(sb, "f32"); return;
    case TYPE_F64: sb_cstr(sb, "f64"); return;
    case TYPE_STR: sb_cstr(sb, "str"); return;
    default: break;
    }
    if (type_is_list(ir->types, tid)) {
        sb_cstr(sb, "[");
        append_type_sig(sb, ir, type_list_elem(ir->types, tid), depth + 1);
        sb_cstr(sb, "]");
        return;
    }
    if (type_is_shape(ir->types, tid)) {
        shape_id_t sid = type_shape_id(ir->types, tid);
        if (ir->shapes != nullptr && sid < ir->shapes->len) {
            const shape_info_t *sh = &ir->shapes->items[sid];
            sb_append(sb, sh->name.ptr, sh->name.len);
            sb_cstr(sb, "{");
            for (uint32_t f = 0; f < sh->nfields; f++) {
                if (f > 0) sb_cstr(sb, ",");
                const shape_member_t *mem = &sh->members.items[f];
                sb_append(sb, mem->name.ptr, mem->name.len);
                sb_cstr(sb, ":");
                append_type_sig(sb, ir, ir_field_type(ir, sid, f), depth + 1);
            }
            sb_cstr(sb, "}");
        } else {
            char tmp[32];
            snprintf(tmp, sizeof tmp, "shape#%" PRIu32, sid);
            sb_cstr(sb, tmp);
        }
        return;
    }
    const type_t *t = type_get(ir->types, tid);
    if (t != nullptr && t->kind == TYPE_KIND_FN) {
        sb_cstr(sb, "fn");
        return;
    }
    char tmp[32];
    snprintf(tmp, sizeof tmp, "t#%" PRIu32, tid);
    sb_cstr(sb, tmp);
}

static char *build_fn_sig_key(const ir_module_t *ir, const ir_fn_t *fn, char **display_out) {
    str_builder_t sb = {0};
    const char *dname = nullptr;
    if (fn->id == 0) {
        sb_cstr(&sb, "<main>");
        dname = "<main>";
    } else if (fn->name.len > 0 && fn->name.ptr != nullptr) {
        sb_append(&sb, fn->name.ptr, fn->name.len);
    } else {
        sb_cstr(&sb, "<fn>");
    }
    if (display_out != nullptr) {
        *display_out = dup_cstr(dname != nullptr ? dname : (sb.buf != nullptr ? sb.buf : "<fn>"));
    }
    sb_cstr(&sb, "(");
    for (uint32_t p = 0; p < fn->nparams; p++) {
        if (p > 0) sb_cstr(&sb, ",");
        ir_slot_id_t ps = fn->params[p];
        type_id_t pt = ps < fn->slots.len ? fn->slots.items[ps].type : TYPE_NONE;
        append_type_sig(&sb, ir, pt, 0);
    }
    sb_cstr(&sb, ")->");
    append_type_sig(&sb, ir, fn->return_type, 0);
    if (sb.oom) {
        free(sb.buf);
        return nullptr;
    }
    return sb.buf;
}

static bool build_salt(arena_t *arena, ir_hash_salt_t *out) {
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

static bool hash_is_loaded(const xo_hotswap_t *hs, const uint8_t hash[XO_BLAKE3_OUT_LEN]) {
    for (size_t i = 0; i < hs->loaded_len; i++) {
        if (memcmp(hs->loaded[i].hash, hash, XO_BLAKE3_OUT_LEN) == 0) {
            return true;
        }
    }
    return false;
}

static bool record_loaded_hash(xo_hotswap_t *hs, const uint8_t hash[XO_BLAKE3_OUT_LEN]) {
    if (hash_is_loaded(hs, hash)) {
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

static hs_slot_entry_t *find_entry(xo_hotswap_t *hs, const char *sig_key) {
    for (size_t i = 0; i < hs->entries_len; i++) {
        if (strcmp(hs->entries[i].sig_key, sig_key) == 0) {
            return &hs->entries[i];
        }
    }
    return nullptr;
}

static bool register_slot_symbol(xo_hotswap_t *hs, uint32_t slot_id, char *err_buf, size_t err_cap) {
    _Atomic(void *) *addr = xo_fn_slot_addr(slot_id);
    if (addr == nullptr) {
        set_err_buf(err_buf, err_cap, "invalid dispatch slot address");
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

static void collect_watch_paths(xo_hotswap_t *hs, const module_graph_t *mods) {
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
                paths[len++] = rp != nullptr ? rp : dup_cstr(p);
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

static bool load_generation(xo_hotswap_t *hs, str_t entry_src, bool is_initial,
                            xo_hotswap_stats_t *stats_out, char *err_buf, size_t err_cap) {
    uint64_t t0 = xo_now_ns();
    xo_hotswap_stats_t st = {0};

    arena_t *arena = arena_create(64 * 1024);
    if (arena == nullptr) {
        set_err_buf(err_buf, err_cap, "out of memory");
        return false;
    }

    str_t src = entry_src;
    if (src.ptr == nullptr) {
        if (!read_file_into_arena(arena, hs->entry_path, &src, err_buf, err_cap)) {
            arena_destroy(arena);
            return false;
        }
    }

    module_graph_t mods = loader_load(arena, hs->entry_path, src, "watch");
    if (mods.oom) {
        set_err_buf(err_buf, err_cap, "out of memory loading modules");
        arena_destroy(arena);
        return false;
    }
    if (mods.diags.len > 0 || !mods.ok) {
        const diag_t *d = mods.diags.len > 0 ? &mods.diags.items[0] : nullptr;
        const char *dp = (mods.diag_paths != nullptr && mods.diags.len > 0 &&
                          mods.diag_paths[0] != nullptr)
                             ? mods.diag_paths[0]
                             : hs->entry_path;
        if (d != nullptr) {
            snprintf(err_buf, err_cap, "%s:%" PRIu32 ":%" PRIu32 ": %s",
                     dp, d->line, d->col, d->message);
        } else {
            set_err_buf(err_buf, err_cap, mods.error != nullptr ? mods.error : "module load error");
        }
        arena_destroy(arena);
        return false;
    }

    diag_array_t diags = {0};
    check_t check = check_modules(arena, &mods, &diags);
    if (check.oom) {
        set_err_buf(err_buf, err_cap, "out of memory checking program");
        arena_destroy(arena);
        return false;
    }
    if (diags.len > 0 || check.has_errors) {
        if (diags.len > 0) {
            const diag_t *d = &diags.items[0];
            const char *dp = module_path_for_diag(&mods, d, hs->entry_path);
            snprintf(err_buf, err_cap, "%s:%" PRIu32 ":%" PRIu32 ": %s",
                     dp, d->line, d->col, d->message);
        } else {
            set_err_buf(err_buf, err_cap, "type check error");
        }
        arena_destroy(arena);
        return false;
    }

    ir_module_t ir = ir_lower(arena, &check);
    if (!ir.ok) {
        set_err_buf(err_buf, err_cap, ir.oom ? "out of memory lowering IR"
                                             : (ir.error != nullptr ? ir.error : "IR lowering error"));
        arena_destroy(arena);
        return false;
    }
    /* Disable IR leaf inlining in hot-swap mode so every call crosses a slot. */
    if (!ir_infer_regions_ex(&ir, /*allow_inline=*/false)) {
        set_err_buf(err_buf, err_cap, ir.oom ? "out of memory in region inference"
                                             : (ir.error != nullptr ? ir.error : "region inference error"));
        arena_destroy(arena);
        return false;
    }
    diag_array_t ir_diags = {0};
    if (!ir_verify(&ir, &ir_diags)) {
        set_err_buf(err_buf, err_cap, ir_diags.len > 0 ? ir_diags.items[0].message : "IR verification failed");
        arena_destroy(arena);
        return false;
    }

    size_t nfns = ir.fns.len;
    if (nfns == 0) {
        set_err_buf(err_buf, err_cap, "module contains no functions");
        arena_destroy(arena);
        return false;
    }

    char **sig_keys = arena_alloc_zeroed(arena, nfns * sizeof *sig_keys);
    char **disp_names = arena_alloc_zeroed(arena, nfns * sizeof *disp_names);
    uint32_t *fn_slots = arena_alloc(arena, nfns * sizeof(uint32_t));
    bool *is_new_fn = arena_alloc_zeroed(arena, nfns * sizeof(bool));
    bool *need_swap = arena_alloc_zeroed(arena, nfns * sizeof(bool));
    bool *need_compile = arena_alloc_zeroed(arena, nfns * sizeof(bool));
    if (sig_keys == nullptr || disp_names == nullptr || fn_slots == nullptr ||
        is_new_fn == nullptr || need_swap == nullptr || need_compile == nullptr) {
        set_err_buf(err_buf, err_cap, "out of memory");
        arena_destroy(arena);
        return false;
    }

    bool ok = true;
    for (size_t f = 0; f < nfns; f++) {
        sig_keys[f] = build_fn_sig_key(&ir, &ir.fns.items[f], &disp_names[f]);
        if (sig_keys[f] == nullptr || disp_names[f] == nullptr) {
            set_err_buf(err_buf, err_cap, "out of memory building signature keys");
            ok = false;
            break;
        }
    }

    /* Reject incompatible <main> signature change on reload before allocating any slots. */
    if (ok && !is_initial && hs->main_sig_key != nullptr &&
        strcmp(sig_keys[0], hs->main_sig_key) != 0) {
        snprintf(err_buf, err_cap,
                 "<main> signature changed (%s -> %s); restart required",
                 hs->main_sig_key, sig_keys[0]);
        ok = false;
    }

    /* Assign existing slots or allocate new dispatch slots (unreferenced until commit). */
    if (ok) {
        for (size_t f = 0; f < nfns; f++) {
            hs_slot_entry_t *existing = find_entry(hs, sig_keys[f]);
            if (existing != nullptr) {
                fn_slots[f] = existing->slot_id;
            } else {
                uint32_t slot_id = xo_fn_slot_alloc(nullptr);
                if (!register_slot_symbol(hs, slot_id, err_buf, err_cap)) {
                    ok = false;
                    break;
                }
                fn_slots[f] = slot_id;
                is_new_fn[f] = true;
            }
        }
    }

    ir_hash_salt_t salt = {0};
    uint8_t (*hashes)[XO_BLAKE3_OUT_LEN] = nullptr;
    if (ok) {
        hashes = arena_alloc(arena, nfns * XO_BLAKE3_OUT_LEN);
        if (hashes == nullptr || !build_salt(arena, &salt) ||
            !ir_hash_functions_hotswap(arena, &ir, &salt, fn_slots, hashes)) {
            set_err_buf(err_buf, err_cap, "failed to compute hot-swap function hashes");
            ok = false;
        }
    }

    /* Determine reachable functions from <main> (fn 0). */
    bool *reachable = arena_alloc_zeroed(arena, nfns * sizeof(bool));
    uint32_t *queue = arena_alloc(arena, nfns * sizeof(uint32_t));
    size_t qlen = 0;
    if (ok) {
        if (reachable == nullptr || queue == nullptr) {
            set_err_buf(err_buf, err_cap, "out of memory");
            ok = false;
        } else {
            reachable[0] = true;
            queue[qlen++] = 0;
            for (size_t qi = 0; qi < qlen; qi++) {
                const ir_fn_t *fn = &ir.fns.items[queue[qi]];
                for (size_t i = 0; i < fn->insts.len; i++) {
                    const ir_inst_t *in = &fn->insts.items[i];
                    if (in->op == IR_CALL && in->call.target < nfns && !reachable[in->call.target]) {
                        reachable[in->call.target] = true;
                        queue[qlen++] = in->call.target;
                    }
                }
            }
        }
    }

    /* Classify reachable functions into unchanged / swapped / added. */
    size_t n_compile = 0;
    if (ok) {
        for (size_t f = 0; f < nfns; f++) {
            if (!reachable[f]) {
                continue;
            }
            if (is_new_fn[f]) {
                need_compile[f] = true;
                n_compile++;
                st.added++;
            } else {
                hs_slot_entry_t *existing = find_entry(hs, sig_keys[f]);
                if (memcmp(existing->hash, hashes[f], XO_BLAKE3_OUT_LEN) == 0) {
                    st.unchanged++;
                } else {
                    need_compile[f] = true;
                    need_swap[f] = true;
                    n_compile++;
                    st.swapped++;
                }
            }
        }
    }

    const uint8_t **obj_bytes = arena_alloc_zeroed(arena, nfns * sizeof *obj_bytes);
    size_t *obj_sizes = arena_alloc_zeroed(arena, nfns * sizeof *obj_sizes);
    bool *obj_from_cache = arena_alloc_zeroed(arena, nfns * sizeof(bool));
    bool cache_enabled = hs->use_cache && xo_cache_dir(arena) != nullptr;
    if (ok && (obj_bytes == nullptr || obj_sizes == nullptr || obj_from_cache == nullptr)) {
        set_err_buf(err_buf, err_cap, "out of memory");
        ok = false;
    }

    /* Compile or load from v8/hs/ cache before creating/mutating any ORC state. */
    if (ok && n_compile > 0) {
        for (size_t f = 0; f < nfns && ok; f++) {
            if (!need_compile[f]) {
                continue;
            }
            if (cache_enabled) {
                const uint8_t *cb = nullptr;
                size_t cs = 0;
                if (xo_cache_get_hs(arena, hashes[f], nullptr, &cb, &cs) &&
                    llvmgen_validate_object(cb, cs)) {
                    obj_bytes[f] = cb;
                    obj_sizes[f] = cs;
                    obj_from_cache[f] = true;
                    st.cache_hits++;
                    continue;
                }
            }
            /* If already materialized in main_jd (e.g. rollback to v1 without cache), skip emit. */
            if (hash_is_loaded(hs, hashes[f])) {
                st.cache_hits++;
                continue;
            }
            st.cache_misses++;
            const char *cerr = nullptr;
            if (!llvmgen_emit_fn_object_hotswap(arena, &ir, (uint32_t)f, hashes, fn_slots,
                                                &obj_bytes[f], &obj_sizes[f], &cerr, nullptr)) {
                set_err_buf(err_buf, err_cap, cerr != nullptr ? cerr : "hot-swap codegen failed");
                ok = false;
                break;
            }
            if (cache_enabled) {
                (void)xo_cache_put_hs(arena, hashes[f], obj_bytes[f], obj_sizes[f]);
            }
        }
    }

    /* Add unseen objects to a fresh ResourceTracker and resolve every symbol. */
    LLVMOrcExecutorAddress *resolved_addrs = arena_alloc_zeroed(arena, nfns * sizeof *resolved_addrs);
    LLVMOrcResourceTrackerRef gen_rt = nullptr;
    if (ok && n_compile > 0) {
        if (resolved_addrs == nullptr) {
            set_err_buf(err_buf, err_cap, "out of memory");
            ok = false;
        } else {
            gen_rt = LLVMOrcJITDylibCreateResourceTracker(hs->main_jd);
            for (size_t f = 0; f < nfns && ok; f++) {
                if (!need_compile[f]) {
                    continue;
                }
                if (hash_is_loaded(hs, hashes[f])) {
                    continue;
                }
                /* Deduplicate identical hashes inside the same generation. */
                bool dup_in_gen = false;
                for (size_t prev = 0; prev < f; prev++) {
                    if (need_compile[prev] &&
                        memcmp(hashes[prev], hashes[f], XO_BLAKE3_OUT_LEN) == 0) {
                        dup_in_gen = true;
                        break;
                    }
                }
                if (dup_in_gen) {
                    continue;
                }

                char sym_name[70];
                llvmgen_fn_symbol(hashes[f], sym_name);
                LLVMMemoryBufferRef mb = LLVMCreateMemoryBufferWithMemoryRangeCopy(
                    (const char *)obj_bytes[f], obj_sizes[f], sym_name);
                LLVMErrorRef err = LLVMOrcLLJITAddObjectFileWithRT(hs->jit, gen_rt, mb);
                if (err != nullptr && obj_from_cache[f]) {
                    LLVMConsumeError(err);
                    const char *cerr = nullptr;
                    if (!llvmgen_emit_fn_object_hotswap(arena, &ir, (uint32_t)f, hashes, fn_slots,
                                                        &obj_bytes[f], &obj_sizes[f], &cerr, nullptr)) {
                        set_err_buf(err_buf, err_cap, cerr != nullptr ? cerr : "recompile failed");
                        ok = false;
                        break;
                    }
                    if (st.cache_hits > 0) st.cache_hits--;
                    st.cache_misses++;
                    if (cache_enabled) {
                        (void)xo_cache_put_hs(arena, hashes[f], obj_bytes[f], obj_sizes[f]);
                    }
                    mb = LLVMCreateMemoryBufferWithMemoryRangeCopy(
                        (const char *)obj_bytes[f], obj_sizes[f], sym_name);
                    err = LLVMOrcLLJITAddObjectFileWithRT(hs->jit, gen_rt, mb);
                }
                if (err != nullptr) {
                    char *raw = LLVMGetErrorMessage(err);
                    snprintf(err_buf, err_cap, "failed to load %s: %s", sym_name,
                             raw != nullptr ? raw : "unknown error");
                    if (raw != nullptr) LLVMDisposeErrorMessage(raw);
                    ok = false;
                    break;
                }
            }

            /* Verify every symbol lookup succeeds before flipping ANY slot. */
            for (size_t f = 0; f < nfns && ok; f++) {
                if (!need_compile[f]) {
                    continue;
                }
                char sym_name[70];
                llvmgen_fn_symbol(hashes[f], sym_name);
                LLVMOrcExecutorAddress addr = 0;
                LLVMErrorRef err = LLVMOrcLLJITLookup(hs->jit, &addr, sym_name);
                if (err != nullptr) {
                    char *raw = LLVMGetErrorMessage(err);
                    snprintf(err_buf, err_cap, "failed to resolve %s: %s", sym_name,
                             raw != nullptr ? raw : "unknown error");
                    if (raw != nullptr) LLVMDisposeErrorMessage(raw);
                    ok = false;
                    break;
                }
                resolved_addrs[f] = addr;
            }
        }
    }

    /* Emit a glue wrapper for str/list/shape <main> so RC return values are released cleanly. */
    LLVMOrcExecutorAddress main_wrapper_addr = 0;
    if (ok && is_initial) {
        bool need_wrap = type_is_shape(ir.types, ir.fns.items[0].return_type) ||
                         ir.fns.items[0].return_type == TYPE_STR ||
                         type_is_list(ir.types, ir.fns.items[0].return_type);
        if (need_wrap) {
            const uint8_t *glue_bytes = nullptr;
            size_t glue_size = 0;
            const char *gerr = nullptr;
            bool uses_w = false;
            if (!llvmgen_emit_glue_object(arena, &ir, hashes[0], true, false,
                                          &glue_bytes, &glue_size, &uses_w, &gerr, nullptr)) {
                set_err_buf(err_buf, err_cap, gerr != nullptr ? gerr : "glue emit failed");
                ok = false;
            } else if (uses_w && glue_bytes != nullptr && glue_size > 0) {
                LLVMMemoryBufferRef gmb = LLVMCreateMemoryBufferWithMemoryRangeCopy(
                    (const char *)glue_bytes, glue_size, "xo.glue");
                LLVMErrorRef gerr_ref = LLVMOrcLLJITAddObjectFileWithRT(hs->jit, gen_rt, gmb);
                if (gerr_ref != nullptr) {
                    char *raw = LLVMGetErrorMessage(gerr_ref);
                    set_err_buf(err_buf, err_cap, raw != nullptr ? raw : "glue load failed");
                    if (raw != nullptr) LLVMDisposeErrorMessage(raw);
                    ok = false;
                } else {
                    gerr_ref = LLVMOrcLLJITLookup(hs->jit, &main_wrapper_addr, "xo.main_print");
                    if (gerr_ref != nullptr) {
                        char *raw = LLVMGetErrorMessage(gerr_ref);
                        set_err_buf(err_buf, err_cap, raw != nullptr ? raw : "glue lookup failed");
                        if (raw != nullptr) LLVMDisposeErrorMessage(raw);
                        ok = false;
                    }
                }
            }
        }
    }

    /* Pre-grow persistent metadata arrays BEFORE committing any slot flips so
     * OOM cannot silently drop a new entry or desync live slots from metadata. */
    size_t n_new_entries = 0;
    size_t n_new_loaded = 0;
    if (ok) {
        for (size_t f = 0; f < nfns; f++) {
            if (!need_compile[f]) continue;
            if (is_new_fn[f]) n_new_entries++;
            if (!hash_is_loaded(hs, hashes[f])) n_new_loaded++;
        }
        if (hs->entries_len + n_new_entries > hs->entries_cap) {
            size_t next = hs->entries_cap == 0 ? 16 : hs->entries_cap;
            while (next < hs->entries_len + n_new_entries) next *= 2;
            hs_slot_entry_t *grown = realloc(hs->entries, next * sizeof *grown);
            if (grown == nullptr) {
                set_err_buf(err_buf, err_cap, "out of memory growing hot-swap slot table");
                ok = false;
            } else {
                hs->entries = grown;
                hs->entries_cap = next;
            }
        }
        if (ok && hs->loaded_len + n_new_loaded > hs->loaded_cap) {
            size_t next = hs->loaded_cap == 0 ? 16 : hs->loaded_cap;
            while (next < hs->loaded_len + n_new_loaded) next *= 2;
            hs_loaded_hash_t *grown = realloc(hs->loaded, next * sizeof *grown);
            if (grown == nullptr) {
                set_err_buf(err_buf, err_cap, "out of memory growing loaded hash table");
                ok = false;
            } else {
                hs->loaded = grown;
                hs->loaded_cap = next;
            }
        }
        if (ok && gen_rt != nullptr && hs->gen_rts_len == hs->gen_rts_cap) {
            size_t next = hs->gen_rts_cap == 0 ? 16 : hs->gen_rts_cap * 2;
            LLVMOrcResourceTrackerRef *grown = realloc(hs->gen_rts, next * sizeof *grown);
            if (grown == nullptr) {
                set_err_buf(err_buf, err_cap, "out of memory growing generation tracker list");
                ok = false;
            } else {
                hs->gen_rts = grown;
                hs->gen_rts_cap = next;
            }
        }
    }

    if (!ok) {
        /* Note: any `xo.slot.N` allocated for a brand-new function in this
         * aborted reload remains unreferenced until `xo_fn_table_reset()`. */
        if (gen_rt != nullptr) {
            LLVMErrorRef rerr = LLVMOrcResourceTrackerRemove(gen_rt);
            if (rerr != nullptr) LLVMConsumeError(rerr);
            LLVMOrcReleaseResourceTracker(gen_rt);
        }
        for (size_t f = 0; f < nfns; f++) {
            free(sig_keys[f]);
            free(disp_names[f]);
        }
        arena_destroy(arena);
        return false;
    }

    /* Commit generation:
     * 1. Store newly created helper slots FIRST so callers never see NULL.
     * 2. Flip updated existing slots atomically with memory_order_release. */
    str_builder_t swapped_sb = {0};
    for (size_t f = 0; f < nfns; f++) {
        if (!need_compile[f] || !is_new_fn[f]) {
            continue;
        }
        xo_fn_slot_store(fn_slots[f], (void *)(uintptr_t)resolved_addrs[f]);
    }
    for (size_t f = 0; f < nfns; f++) {
        if (!need_compile[f] || !need_swap[f]) {
            continue;
        }
        xo_fn_slot_store(fn_slots[f], (void *)(uintptr_t)resolved_addrs[f]);
        if (swapped_sb.len > 0) sb_cstr(&swapped_sb, ", ");
        sb_cstr(&swapped_sb, disp_names[f]);
    }

    /* Update persistent session metadata. */
    for (size_t f = 0; f < nfns; f++) {
        if (!need_compile[f]) {
            continue;
        }
        (void)record_loaded_hash(hs, hashes[f]);
        if (is_new_fn[f]) {
            if (hs->entries_len == hs->entries_cap) {
                size_t next = hs->entries_cap == 0 ? 16 : hs->entries_cap * 2;
                hs_slot_entry_t *grown = realloc(hs->entries, next * sizeof *grown);
                if (grown != nullptr) {
                    hs->entries = grown;
                    hs->entries_cap = next;
                }
            }
            if (hs->entries_len < hs->entries_cap) {
                hs->entries[hs->entries_len++] = (hs_slot_entry_t){
                    .sig_key = sig_keys[f],
                    .display_name = disp_names[f],
                    .slot_id = fn_slots[f],
                };
                memcpy(hs->entries[hs->entries_len - 1].hash, hashes[f], XO_BLAKE3_OUT_LEN);
                sig_keys[f] = nullptr;
                disp_names[f] = nullptr;
            }
        } else {
            hs_slot_entry_t *existing = find_entry(hs, sig_keys[f]);
            if (existing != nullptr) {
                memcpy(existing->hash, hashes[f], XO_BLAKE3_OUT_LEN);
            }
        }
    }

    if (is_initial) {
        hs->main_slot_id = fn_slots[0];
        hs->main_sig_key = dup_cstr(sig_keys[0] != nullptr ? sig_keys[0] : hs->entries[0].sig_key);
        hs->main_return_type = ir.fns.items[0].return_type;
        hs->main_uses_wrapper = main_wrapper_addr != 0;
        if (main_wrapper_addr != 0) {
            hs->main_slot_id = xo_fn_slot_alloc((void *)(uintptr_t)main_wrapper_addr);
        }
        hs->gen = 0;
    } else if (n_compile > 0) {
        hs->gen++;
    }

    if (gen_rt != nullptr) {
        if (hs->gen_rts_len == hs->gen_rts_cap) {
            size_t next = hs->gen_rts_cap == 0 ? 16 : hs->gen_rts_cap * 2;
            LLVMOrcResourceTrackerRef *grown = realloc(hs->gen_rts, next * sizeof *grown);
            if (grown != nullptr) {
                hs->gen_rts = grown;
                hs->gen_rts_cap = next;
            }
        }
        if (hs->gen_rts_len < hs->gen_rts_cap) {
            hs->gen_rts[hs->gen_rts_len++] = gen_rt;
        } else {
            LLVMOrcReleaseResourceTracker(gen_rt);
        }
    }

    collect_watch_paths(hs, &mods);

    for (size_t f = 0; f < nfns; f++) {
        free(sig_keys[f]);
        free(disp_names[f]);
    }
    arena_destroy(arena);

    free(hs->last_swapped);
    hs->last_swapped = swapped_sb.buf != nullptr ? swapped_sb.buf : dup_cstr("");
    free(hs->last_error);
    hs->last_error = nullptr;

    st.gen = hs->gen;
    st.swapped_names = hs->last_swapped;
    st.elapsed_ms = (double)(xo_now_ns() - t0) / 1e6;
    if (stats_out != nullptr) {
        *stats_out = st;
    }
    return true;
}

xo_hotswap_t *xo_hotswap_create(const char *entry_path, str_t entry_src,
                                bool use_cache, xo_hotswap_stats_t *stats_out,
                                char *err_buf, size_t err_cap) {
    if (entry_path == nullptr || entry_path[0] == '\0') {
        set_err_buf(err_buf, err_cap, "empty entry path");
        return nullptr;
    }
    xo_hotswap_t *hs = calloc(1, sizeof *hs);
    if (hs == nullptr) {
        set_err_buf(err_buf, err_cap, "out of memory");
        return nullptr;
    }
    hs->entry_path = dup_cstr(entry_path);
    hs->use_cache = use_cache;
    hs->main_slot_id = XO_FN_SLOT_NONE;

    arena_t *tmp = arena_create(4096);
    if (tmp == nullptr || hs->entry_path == nullptr) {
        if (tmp != nullptr) arena_destroy(tmp);
        xo_hotswap_destroy(hs);
        set_err_buf(err_buf, err_cap, "out of memory");
        return nullptr;
    }
    const char *jerr = nullptr;
    if (!lg_create_jit_with_rt(tmp, &hs->jit, &hs->main_jd, &jerr)) {
        set_err_buf(err_buf, err_cap, jerr != nullptr ? jerr : "failed to create ORC LLJIT");
        arena_destroy(tmp);
        xo_hotswap_destroy(hs);
        return nullptr;
    }
    arena_destroy(tmp);

    char local_err[512] = {0};
    if (!load_generation(hs, entry_src, true, stats_out, local_err, sizeof local_err)) {
        set_err_buf(err_buf, err_cap, local_err);
        xo_hotswap_destroy(hs);
        return nullptr;
    }
    return hs;
}

bool xo_hotswap_reload(xo_hotswap_t *hs, str_t entry_src,
                       xo_hotswap_stats_t *stats_out) {
    if (hs == nullptr) {
        return false;
    }
    char local_err[512] = {0};
    if (!load_generation(hs, entry_src, false, stats_out, local_err, sizeof local_err)) {
        set_err(hs, local_err);
        if (stats_out != nullptr) {
            *stats_out = (xo_hotswap_stats_t){
                .gen = hs->gen,
                .error = hs->last_error,
            };
        }
        return false;
    }
    return true;
}

uint32_t xo_hotswap_find_slot(const xo_hotswap_t *hs, const char *name) {
    if (hs == nullptr || name == nullptr) {
        return XO_FN_SLOT_NONE;
    }
    for (size_t i = 0; i < hs->entries_len; i++) {
        if (strcmp(hs->entries[i].display_name, name) == 0) {
            return hs->entries[i].slot_id;
        }
    }
    return XO_FN_SLOT_NONE;
}

bool xo_hotswap_run_main(xo_hotswap_t *hs, int *exit_code_out,
                         char *err_buf, size_t err_cap) {
    if (hs == nullptr || hs->main_slot_id == XO_FN_SLOT_NONE) {
        set_err_buf(err_buf, err_cap, "hot-swap session has no <main> slot");
        return false;
    }
    void *fn_ptr = xo_fn_slot_load(hs->main_slot_id);
    if (fn_ptr == nullptr) {
        set_err_buf(err_buf, err_cap, "hot-swap <main> slot is null");
        return false;
    }
    int code = 0;
    type_id_t ty = hs->main_return_type;
    if (hs->main_uses_wrapper) {
        void (*fn)(void) = (void (*)(void))(uintptr_t)fn_ptr;
        fn();
        fflush(stdout);
        code = ty == TYPE_UNIT ? 0 : 1;
        if (exit_code_out != nullptr) *exit_code_out = code;
        return true;
    }
    switch (ty) {
    case TYPE_UNIT: {
        void (*fn)(void) = (void (*)(void))(uintptr_t)fn_ptr;
        fn();
        code = 0;
        break;
    }
    case TYPE_I8: {
        int8_t (*fn)(void) = (int8_t (*)(void))(uintptr_t)fn_ptr;
        code = (int)((uint64_t)(int64_t)fn() & 0xFFu);
        break;
    }
    case TYPE_I16: {
        int16_t (*fn)(void) = (int16_t (*)(void))(uintptr_t)fn_ptr;
        code = (int)((uint64_t)(int64_t)fn() & 0xFFu);
        break;
    }
    case TYPE_I32: {
        int32_t (*fn)(void) = (int32_t (*)(void))(uintptr_t)fn_ptr;
        code = (int)((uint64_t)(int64_t)fn() & 0xFFu);
        break;
    }
    case TYPE_I64: {
        int64_t (*fn)(void) = (int64_t (*)(void))(uintptr_t)fn_ptr;
        code = (int)((uint64_t)fn() & 0xFFu);
        break;
    }
    case TYPE_UI8: {
        uint8_t (*fn)(void) = (uint8_t (*)(void))(uintptr_t)fn_ptr;
        code = (int)(fn() & 0xFFu);
        break;
    }
    case TYPE_UI16: {
        uint16_t (*fn)(void) = (uint16_t (*)(void))(uintptr_t)fn_ptr;
        code = (int)(fn() & 0xFFu);
        break;
    }
    case TYPE_UI32: {
        uint32_t (*fn)(void) = (uint32_t (*)(void))(uintptr_t)fn_ptr;
        code = (int)(fn() & 0xFFu);
        break;
    }
    case TYPE_UI64: {
        uint64_t (*fn)(void) = (uint64_t (*)(void))(uintptr_t)fn_ptr;
        code = (int)(fn() & 0xFFu);
        break;
    }
    case TYPE_BOOL: {
        uint8_t (*fn)(void) = (uint8_t (*)(void))(uintptr_t)fn_ptr;
        (void)fn();
        code = 1;
        break;
    }
    case TYPE_F32: {
        float (*fn)(void) = (float (*)(void))(uintptr_t)fn_ptr;
        (void)fn();
        code = 1;
        break;
    }
    case TYPE_F64: {
        double (*fn)(void) = (double (*)(void))(uintptr_t)fn_ptr;
        (void)fn();
        code = 1;
        break;
    }
    default: {
        /* For str/list/shape return types, release any RC-owned return value via glue or skip. */
        if (ty == TYPE_STR) {
            typedef struct xo_str_abi_t { const char *ptr; int64_t len; void *owner; } xo_str_abi_t;
            xo_str_abi_t (*fn)(void) = (xo_str_abi_t (*)(void))(uintptr_t)fn_ptr;
            xo_str_abi_t s = fn();
            xo_rc_release(s.owner);
        } else {
            void *(*fn)(void) = (void *(*)(void))(uintptr_t)fn_ptr;
            (void)fn();
        }
        code = 1;
        break;
    }
    }
    fflush(stdout);
    if (exit_code_out != nullptr) {
        *exit_code_out = code;
    }
    return true;
}

const char *const *xo_hotswap_watch_paths(const xo_hotswap_t *hs, size_t *count_out) {
    if (hs == nullptr) {
        if (count_out != nullptr) *count_out = 0;
        return nullptr;
    }
    if (count_out != nullptr) *count_out = hs->watch_len;
    return (const char *const *)hs->watch_paths;
}

void xo_hotswap_destroy(xo_hotswap_t *hs) {
    if (hs == nullptr) {
        return;
    }
    for (size_t i = 0; i < hs->gen_rts_len; i++) {
        if (hs->gen_rts[i] != nullptr) {
            LLVMOrcReleaseResourceTracker(hs->gen_rts[i]);
        }
    }
    free(hs->gen_rts);
    if (hs->jit != nullptr) {
        LLVMErrorRef err = LLVMOrcDisposeLLJIT(hs->jit);
        if (err != nullptr) {
            LLVMConsumeError(err);
        }
    }
    for (size_t i = 0; i < hs->entries_len; i++) {
        free(hs->entries[i].sig_key);
        free(hs->entries[i].display_name);
    }
    free(hs->entries);
    free(hs->loaded);
    for (size_t i = 0; i < hs->watch_len; i++) {
        free(hs->watch_paths[i]);
    }
    free(hs->watch_paths);
    free(hs->entry_path);
    free(hs->main_sig_key);
    free(hs->last_swapped);
    free(hs->last_error);
    free(hs);
}
