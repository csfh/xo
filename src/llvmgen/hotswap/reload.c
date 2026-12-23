/*
 * llvmgen/hotswap/reload.c - Per-generation compilation, caching, and
 * atomic slot-table commit for hot-swap reloads.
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

bool hs_load_generation(xo_hotswap_t *hs, str_t entry_src, bool is_initial,
                            xo_hotswap_stats_t *stats_out, char *err_buf, size_t err_cap) {
    uint64_t t0 = xo_now_ns();
    xo_hotswap_stats_t st = {0};

    arena_t *arena = arena_create(64 * 1024);
    if (arena == nullptr) {
        hs_set_err_buf(err_buf, err_cap, "out of memory");
        return false;
    }

    str_t src = entry_src;
    if (src.ptr == nullptr) {
        if (!hs_read_file_into_arena(arena, hs->entry_path, &src, err_buf, err_cap)) {
            arena_destroy(arena);
            return false;
        }
    }

    module_graph_t mods = loader_load(arena, hs->entry_path, src, "watch");
    if (mods.oom) {
        hs_set_err_buf(err_buf, err_cap, "out of memory loading modules");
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
            hs_set_err_buf(err_buf, err_cap, mods.error != nullptr ? mods.error : "module load error");
        }
        arena_destroy(arena);
        return false;
    }

    diag_array_t diags = {0};
    check_t check = check_modules(arena, &mods, &diags);
    if (check.oom) {
        hs_set_err_buf(err_buf, err_cap, "out of memory checking program");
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
            hs_set_err_buf(err_buf, err_cap, "type check error");
        }
        arena_destroy(arena);
        return false;
    }

    ir_module_t ir = ir_lower(arena, &check);
    if (!ir.ok) {
        hs_set_err_buf(err_buf, err_cap, ir.oom ? "out of memory lowering IR"
                                             : (ir.error != nullptr ? ir.error : "IR lowering error"));
        arena_destroy(arena);
        return false;
    }
    /* Disable IR leaf inlining in hot-swap mode so every call crosses a slot. */
    if (!ir_infer_regions_ex(&ir, /*allow_inline=*/false)) {
        hs_set_err_buf(err_buf, err_cap, ir.oom ? "out of memory in region inference"
                                             : (ir.error != nullptr ? ir.error : "region inference error"));
        arena_destroy(arena);
        return false;
    }
    diag_array_t ir_diags = {0};
    if (!ir_verify(&ir, &ir_diags)) {
        hs_set_err_buf(err_buf, err_cap, ir_diags.len > 0 ? ir_diags.items[0].message : "IR verification failed");
        arena_destroy(arena);
        return false;
    }

    size_t nfns = ir.fns.len;
    if (nfns == 0) {
        hs_set_err_buf(err_buf, err_cap, "module contains no functions");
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
        hs_set_err_buf(err_buf, err_cap, "out of memory");
        arena_destroy(arena);
        return false;
    }

    bool ok = true;
    for (size_t f = 0; f < nfns; f++) {
        sig_keys[f] = hs_build_fn_sig_key(&ir, &ir.fns.items[f], &disp_names[f]);
        if (sig_keys[f] == nullptr || disp_names[f] == nullptr) {
            hs_set_err_buf(err_buf, err_cap, "out of memory building signature keys");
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
            hs_slot_entry_t *existing = hs_find_entry(hs, sig_keys[f]);
            if (existing != nullptr) {
                fn_slots[f] = existing->slot_id;
            } else {
                uint32_t slot_id = xo_fn_slot_alloc(nullptr);
                if (!hs_register_slot_symbol(hs, slot_id, err_buf, err_cap)) {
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
        if (hashes == nullptr || !hs_build_salt(arena, &salt) ||
            !ir_hash_functions_hotswap(arena, &ir, &salt, fn_slots, hashes)) {
            hs_set_err_buf(err_buf, err_cap, "failed to compute hot-swap function hashes");
            ok = false;
        }
    }

    /* Determine reachable functions from <main> (fn 0). */
    bool *reachable = arena_alloc_zeroed(arena, nfns * sizeof(bool));
    uint32_t *queue = arena_alloc(arena, nfns * sizeof(uint32_t));
    size_t qlen = 0;
    if (ok) {
        if (reachable == nullptr || queue == nullptr) {
            hs_set_err_buf(err_buf, err_cap, "out of memory");
            ok = false;
        } else {
            reachable[0] = true;
            queue[qlen++] = 0;
            for (size_t qi = 0; qi < qlen; qi++) {
                const ir_fn_t *fn = &ir.fns.items[queue[qi]];
                for (size_t i = 0; i < fn->insts.len; i++) {
                    const ir_inst_t *in = &fn->insts.items[i];
                    uint32_t tgt = UINT32_MAX;
                    if (in->op == IR_CALL) {
                        tgt = in->call.target;
                    } else if (in->op == IR_CONST_FN && in->fn_ref.target != INSTANCE_NONE) {
                        tgt = in->fn_ref.target;
                    } else if (in->op == IR_CLOSURE_NEW) {
                        tgt = in->closure_new.target;
                    } else if (in->op == IR_SPAWN) {
                        tgt = in->spawn.target;
                    }
                    if (tgt < nfns && !reachable[tgt]) {
                        reachable[tgt] = true;
                        queue[qlen++] = tgt;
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
                hs_slot_entry_t *existing = hs_find_entry(hs, sig_keys[f]);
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
        hs_set_err_buf(err_buf, err_cap, "out of memory");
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
            if (hs_hash_is_loaded(hs, hashes[f])) {
                st.cache_hits++;
                continue;
            }
            st.cache_misses++;
            const char *cerr = nullptr;
            if (!llvmgen_emit_fn_object_hotswap(arena, &ir, (uint32_t)f, hashes, fn_slots,
                                                &obj_bytes[f], &obj_sizes[f], &cerr, nullptr)) {
                hs_set_err_buf(err_buf, err_cap, cerr != nullptr ? cerr : "hot-swap codegen failed");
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
            hs_set_err_buf(err_buf, err_cap, "out of memory");
            ok = false;
        } else {
            gen_rt = LLVMOrcJITDylibCreateResourceTracker(hs->main_jd);
            for (size_t f = 0; f < nfns && ok; f++) {
                if (!need_compile[f]) {
                    continue;
                }
                if (hs_hash_is_loaded(hs, hashes[f])) {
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
                        hs_set_err_buf(err_buf, err_cap, cerr != nullptr ? cerr : "recompile failed");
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
                         type_is_str_like(ir.fns.items[0].return_type) ||
                         type_is_list(ir.types, ir.fns.items[0].return_type) ||
                         type_is_closure(ir.types, ir.fns.items[0].return_type) ||
                         type_is_sum(ir.types, ir.fns.items[0].return_type) ||
                         type_is_task(ir.types, ir.fns.items[0].return_type);
        if (need_wrap) {
            const uint8_t *glue_bytes = nullptr;
            size_t glue_size = 0;
            const char *gerr = nullptr;
            bool uses_w = false;
            if (!llvmgen_emit_glue_object(arena, &ir, hashes[0], true, false,
                                          &glue_bytes, &glue_size, &uses_w, &gerr, nullptr)) {
                hs_set_err_buf(err_buf, err_cap, gerr != nullptr ? gerr : "glue emit failed");
                ok = false;
            } else if (uses_w && glue_bytes != nullptr && glue_size > 0) {
                LLVMMemoryBufferRef gmb = LLVMCreateMemoryBufferWithMemoryRangeCopy(
                    (const char *)glue_bytes, glue_size, "xo.glue");
                LLVMErrorRef gerr_ref = LLVMOrcLLJITAddObjectFileWithRT(hs->jit, gen_rt, gmb);
                if (gerr_ref != nullptr) {
                    char *raw = LLVMGetErrorMessage(gerr_ref);
                    hs_set_err_buf(err_buf, err_cap, raw != nullptr ? raw : "glue load failed");
                    if (raw != nullptr) LLVMDisposeErrorMessage(raw);
                    ok = false;
                } else {
                    gerr_ref = LLVMOrcLLJITLookup(hs->jit, &main_wrapper_addr, "xo.main_print");
                    if (gerr_ref != nullptr) {
                        char *raw = LLVMGetErrorMessage(gerr_ref);
                        hs_set_err_buf(err_buf, err_cap, raw != nullptr ? raw : "glue lookup failed");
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
            if (!hs_hash_is_loaded(hs, hashes[f])) n_new_loaded++;
        }
        if (hs->entries_len + n_new_entries > hs->entries_cap) {
            size_t next = hs->entries_cap == 0 ? 16 : hs->entries_cap;
            while (next < hs->entries_len + n_new_entries) next *= 2;
            hs_slot_entry_t *grown = realloc(hs->entries, next * sizeof *grown);
            if (grown == nullptr) {
                hs_set_err_buf(err_buf, err_cap, "out of memory growing hot-swap slot table");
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
                hs_set_err_buf(err_buf, err_cap, "out of memory growing loaded hash table");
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
                hs_set_err_buf(err_buf, err_cap, "out of memory growing generation tracker list");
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
        if (swapped_sb.len > 0) hs_sb_cstr(&swapped_sb, ", ");
        hs_sb_cstr(&swapped_sb, disp_names[f]);
    }

    /* Update persistent session metadata. */
    for (size_t f = 0; f < nfns; f++) {
        if (!need_compile[f]) {
            continue;
        }
        (void)hs_record_loaded_hash(hs, hashes[f]);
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
            hs_slot_entry_t *existing = hs_find_entry(hs, sig_keys[f]);
            if (existing != nullptr) {
                memcpy(existing->hash, hashes[f], XO_BLAKE3_OUT_LEN);
            }
        }
    }

    if (is_initial) {
        hs->main_slot_id = fn_slots[0];
        hs->main_sig_key = hs_dup_cstr(sig_keys[0] != nullptr ? sig_keys[0] : hs->entries[0].sig_key);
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

    hs_collect_watch_paths(hs, &mods);

    for (size_t f = 0; f < nfns; f++) {
        free(sig_keys[f]);
        free(disp_names[f]);
    }
    arena_destroy(arena);

    free(hs->last_swapped);
    hs->last_swapped = swapped_sb.buf != nullptr ? swapped_sb.buf : hs_dup_cstr("");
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

