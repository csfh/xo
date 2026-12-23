/*
 * smt/encode.c - Walking a function's blocks into a script.
 *
 * Blocks are taken in reverse postorder with back edges removed, so every
 * predecessor comes first. A block's path condition is the disjunction of
 * its incoming edges, and its slots and heap merge theirs. A loop header
 * then forgets what the loop changes and assumes the loop's invariants;
 * the IR_CHECKs before the loop and at the end of an iteration prove them.
 *
 * Doubt follows values, and follows the path: a block that runs or not
 * depending on a branch on a doubtful value is doubtful itself (found by
 * post-dominators, so the code after the branch joins again is not).
 */

#include "smt/internal.h"

#include <inttypes.h>
#include <string.h>

static constexpr uint32_t MAX_DEPTH = 8;
static constexpr uint32_t MAX_WATCHES = 32;

/* ---- Names and assertions ---- */

const char *smt_fresh(smt_enc_t *e, const char *prefix) {
    return smt_fmt(e->arena, "%s%" PRIu32, prefix, e->next++);
}

const char *smt_declare(smt_enc_t *e, type_id_t type) {
    const char *sort = smt_sort(e, type);
    const char *name = smt_fresh(e, "u");
    smt_sb_printf(&e->body, "(declare-const %s %s)\n", name, sort);
    return name;
}

const char *smt_define(smt_enc_t *e, const char *sort, const char *expr) {
    const char *name = smt_fresh(e, "v");
    smt_sb_printf(&e->body, "(define-fun %s () %s %s)\n", name, sort, expr);
    return name;
}

void smt_assume(smt_enc_t *e, const char *pc, const char *fact) {
    if (strcmp(fact, "true") == 0) {
        return;
    }
    if (strcmp(pc, "true") == 0) {
        smt_sb_printf(&e->body, "(assert %s)\n", fact);
    } else {
        smt_sb_printf(&e->body, "(assert (=> %s %s))\n", pc, fact);
    }
}

const char *smt_and(smt_enc_t *e, const char *a, const char *b) {
    if (strcmp(a, "true") == 0) {
        return b;
    }
    if (strcmp(b, "true") == 0) {
        return a;
    }
    return smt_fmt(e->arena, "(and %s %s)", a, b);
}

/* ---- Heap and state ---- */

bool smt_state_init(smt_enc_t *e, smt_state_t *st, uint32_t nslots) {
    *st = (smt_state_t){.nslots = nslots};
    st->slots = arena_alloc_zeroed(e->arena, ((size_t)nslots + 1) * sizeof *st->slots);
    size_t n = (size_t)e->prog->nlists + 1;
    size_t nm = (size_t)e->prog->nmaps + 1;
    st->len = arena_alloc_zeroed(e->arena, n * sizeof *st->len);
    st->data = arena_alloc_zeroed(e->arena, n * sizeof *st->data);
    st->mlen = arena_alloc_zeroed(e->arena, nm * sizeof *st->mlen);
    st->mhas = arena_alloc_zeroed(e->arena, nm * sizeof *st->mhas);
    st->mval = arena_alloc_zeroed(e->arena, nm * sizeof *st->mval);
    if (st->slots == nullptr || st->len == nullptr || st->data == nullptr ||
        st->mlen == nullptr || st->mhas == nullptr || st->mval == nullptr) {
        e->script->oom = true;
        return false;
    }
    return true;
}

bool smt_state_copy(smt_enc_t *e, smt_state_t *dst, const smt_state_t *src, uint32_t nslots) {
    if (!smt_state_init(e, dst, nslots)) {
        return false;
    }
    uint32_t n = nslots < src->nslots ? nslots : src->nslots;
    if (n > 0) {
        memcpy(dst->slots, src->slots, n * sizeof *dst->slots);
    }
    if (e->prog->nlists > 0) {
        memcpy(dst->len, src->len, e->prog->nlists * sizeof *dst->len);
        memcpy(dst->data, src->data, e->prog->nlists * sizeof *dst->data);
    }
    if (e->prog->nmaps > 0) {
        memcpy(dst->mlen, src->mlen, e->prog->nmaps * sizeof *dst->mlen);
        memcpy(dst->mhas, src->mhas, e->prog->nmaps * sizeof *dst->mhas);
        memcpy(dst->mval, src->mval, e->prog->nmaps * sizeof *dst->mval);
    }
    dst->join_frames = src->join_frames;
    dst->doubt = src->doubt;
    return true;
}

bool smt_state_clean(smt_enc_t *e, smt_state_t *dst, const smt_state_t *src) {
    if (!smt_state_copy(e, dst, src, src->nslots)) {
        return false;
    }
    for (uint32_t s = 0; s < dst->nslots; s++) {
        dst->slots[s].doubt = nullptr;
    }
    for (uint32_t i = 0; i < e->prog->nlists; i++) {
        dst->len[i].taint = nullptr;
        dst->data[i].taint = nullptr;
    }
    for (uint32_t i = 0; i < e->prog->nmaps; i++) {
        dst->mlen[i].taint = nullptr;
        dst->mhas[i].taint = nullptr;
        dst->mval[i].taint = nullptr;
    }
    dst->doubt = nullptr;
    return true;
}

bool smt_is_entry(const smt_enc_t *e, const char *term) {
    size_t len = strlen(term);
    if (map_has(&e->entries, (str_t){.ptr = term, .len = len})) {
        return true;
    }
    /* A part of such a value is one too: "(accessor value)". */
    const char *space = strchr(term, ' ');
    if (term[0] != '(' || term[1] == '(' || space == nullptr || term[len - 1] != ')') {
        return false;
    }
    const char *arg = space + 1;
    size_t n = len - 1 - (size_t)(arg - term);
    if (arg[0] == '(') {
        /* The argument must be one whole term. */
        size_t open = 0;
        for (size_t i = 0; i < n; i++) {
            if (arg[i] == '(') {
                open++;
            } else if (arg[i] == ')' && --open == 0 && i + 1 != n) {
                return false;
            }
        }
        if (open != 0) {
            return false;
        }
    } else if (memchr(arg, ' ', n) != nullptr) {
        return false;
    }
    const char *part = smt_fmt(e->arena, "%.*s", (int)n, arg);
    return smt_is_entry(e, part);
}

/* True for the reference of a list this code allocated, "(- n)". */
static bool is_allocation(const char *term) {
    if (strncmp(term, "(- ", 3) != 0) {
        return false;
    }
    size_t digits = strspn(term + 3, "0123456789");
    return digits > 0 && strcmp(term + 3 + digits, ")") == 0;
}

bool smt_may_alias(const smt_enc_t *e, const char *a, const char *b) {
    if (strcmp(a, b) == 0) {
        return true;
    }
    bool new_a = is_allocation(a);
    bool new_b = is_allocation(b);
    if (new_a && new_b) {
        return false;
    }
    return !(new_a && smt_is_entry(e, b)) && !(new_b && smt_is_entry(e, a));
}

const char *smt_len_term(smt_enc_t *e, const smt_state_t *st, uint32_t list) {
    return st->len[list].term != nullptr ? st->len[list].term : smt_len0(e, list);
}

const char *smt_data_term(smt_enc_t *e, const smt_state_t *st, uint32_t list) {
    return st->data[list].term != nullptr ? st->data[list].term : smt_data0(e, list);
}

const char *smt_mlen_term(smt_enc_t *e, const smt_state_t *st, uint32_t map_idx) {
    return st->mlen[map_idx].term != nullptr ? st->mlen[map_idx].term : smt_mlen0(e, map_idx);
}

const char *smt_mhas_term(smt_enc_t *e, const smt_state_t *st, uint32_t map_idx) {
    return st->mhas[map_idx].term != nullptr ? st->mhas[map_idx].term : smt_mhas0(e, map_idx);
}

const char *smt_mval_term(smt_enc_t *e, const smt_state_t *st, uint32_t map_idx) {
    return st->mval[map_idx].term != nullptr ? st->mval[map_idx].term : smt_mval0(e, map_idx);
}

const char *smt_taint_of(const smt_enc_t *e, const smt_arr_t *arr, const char *ref) {
    for (const smt_taint_t *t = arr->taint; t != nullptr; t = t->next) {
        if (t->ref == nullptr || smt_may_alias(e, t->ref, ref)) {
            return t->why;
        }
    }
    return nullptr;
}

void smt_taint(smt_enc_t *e, smt_arr_t *arr, const char *ref, const char *why) {
    if (why == nullptr) {
        return;
    }
    for (const smt_taint_t *t = arr->taint; t != nullptr; t = t->next) {
        if (t->ref == nullptr || (ref != nullptr && strcmp(t->ref, ref) == 0)) {
            return;
        }
    }
    smt_taint_t *t = arena_new(e->arena, smt_taint_t);
    if (t == nullptr) {
        e->script->oom = true;
        return;
    }
    *t = (smt_taint_t){.ref = ref, .why = why, .next = arr->taint};
    arr->taint = t;
}

const char *smt_live_writer_cond(smt_enc_t *e, const smt_arr_t *arr, const char *ref,
                                 const char **out_why) {
    const char *acc = nullptr;
    for (const smt_writer_t *w = arr->writers; w != nullptr; w = w->next) {
        if (w->ref != nullptr && ref != nullptr && !smt_may_alias(e, w->ref, ref)) {
            continue;
        }
        const char *c = w->active != nullptr ? w->active : "true";
        if (strcmp(c, "false") == 0) {
            continue;
        }
        if (w->ref != nullptr && ref != nullptr && strcmp(w->ref, ref) != 0) {
            c = smt_and(e, c, smt_fmt(e->arena, "(= %s %s)", w->ref, ref));
        }
        if (out_why != nullptr && *out_why == nullptr) {
            *out_why = w->why;
        }
        if (strcmp(c, "true") == 0) {
            return "true";
        }
        if (acc == nullptr) {
            acc = c;
        } else if (strcmp(acc, c) != 0) {
            acc = smt_define(e, "Bool", smt_fmt(e->arena, "(or %s %s)", acc, c));
        }
    }
    return acc;
}

void smt_add_writer_owned(smt_enc_t *e, smt_arr_t *arr, uint32_t task_idx, uint32_t frame_uid,
                          uint32_t owner_list_idx, const char *owner_list, const char *ref,
                          const char *active, const char *why) {
    if (why == nullptr) {
        return;
    }
    if (active == nullptr) {
        active = "true";
    }
    if (strcmp(active, "false") == 0) {
        return;
    }
    for (const smt_writer_t *w = arr->writers; w != nullptr; w = w->next) {
        bool same_ref = (w->ref == nullptr && ref == nullptr) ||
                        (w->ref != nullptr && ref != nullptr && strcmp(w->ref, ref) == 0);
        bool same_owner =
            w->owner_list_idx == owner_list_idx &&
            ((w->owner_list == nullptr && owner_list == nullptr) ||
             (w->owner_list != nullptr && owner_list != nullptr &&
              strcmp(w->owner_list, owner_list) == 0));
        if (w->task_idx == task_idx && w->frame_uid == frame_uid && same_ref && same_owner &&
            (strcmp(w->active, "true") == 0 || strcmp(w->active, active) == 0)) {
            return;
        }
    }
    smt_writer_t *w = arena_new(e->arena, smt_writer_t);
    if (w == nullptr) {
        e->script->oom = true;
        return;
    }
    *w = (smt_writer_t){
        .task_idx = task_idx,
        .frame_uid = frame_uid,
        .owner_list_idx = owner_list_idx,
        .owner_list = owner_list,
        .ref = ref,
        .active = active,
        .why = why,
        .next = arr->writers,
    };
    arr->writers = w;
}

void smt_add_writer(smt_enc_t *e, smt_arr_t *arr, uint32_t task_idx, uint32_t frame_uid,
                    const char *ref, const char *active, const char *why) {
    smt_add_writer_owned(e, arr, task_idx, frame_uid, UINT32_MAX, nullptr, ref, active, why);
}

static const smt_writer_t *filter_writers(smt_enc_t *e, const smt_writer_t *list,
                                          uint32_t drop_task, uint32_t drop_frame) {
    const smt_writer_t *head = nullptr;
    for (const smt_writer_t *w = list; w != nullptr; w = w->next) {
        if ((drop_task != UINT32_MAX && w->task_idx == drop_task) ||
            (drop_frame != UINT32_MAX && w->frame_uid == drop_frame)) {
            continue;
        }
        smt_writer_t *copy = arena_new(e->arena, smt_writer_t);
        if (copy == nullptr) {
            e->script->oom = true;
            return head;
        }
        *copy = *w;
        copy->next = head;
        head = copy;
    }
    return head;
}

void smt_remove_task_writers(smt_enc_t *e, smt_state_t *st, uint32_t task_idx) {
    for (uint32_t i = 0; i < e->prog->nlists; i++) {
        if (st->len[i].writers != nullptr) {
            st->len[i].writers = filter_writers(e, st->len[i].writers, task_idx, UINT32_MAX);
        }
        if (st->data[i].writers != nullptr) {
            st->data[i].writers = filter_writers(e, st->data[i].writers, task_idx, UINT32_MAX);
        }
    }
    for (uint32_t i = 0; i < e->prog->nmaps; i++) {
        if (st->mlen[i].writers != nullptr) {
            st->mlen[i].writers = filter_writers(e, st->mlen[i].writers, task_idx, UINT32_MAX);
        }
        if (st->mhas[i].writers != nullptr) {
            st->mhas[i].writers = filter_writers(e, st->mhas[i].writers, task_idx, UINT32_MAX);
        }
        if (st->mval[i].writers != nullptr) {
            st->mval[i].writers = filter_writers(e, st->mval[i].writers, task_idx, UINT32_MAX);
        }
    }
}

void smt_remove_frame_writers(smt_enc_t *e, smt_state_t *st, uint32_t frame_uid) {
    for (uint32_t i = 0; i < e->prog->nlists; i++) {
        if (st->len[i].writers != nullptr) {
            st->len[i].writers = filter_writers(e, st->len[i].writers, UINT32_MAX, frame_uid);
        }
        if (st->data[i].writers != nullptr) {
            st->data[i].writers = filter_writers(e, st->data[i].writers, UINT32_MAX, frame_uid);
        }
    }
    for (uint32_t i = 0; i < e->prog->nmaps; i++) {
        if (st->mlen[i].writers != nullptr) {
            st->mlen[i].writers = filter_writers(e, st->mlen[i].writers, UINT32_MAX, frame_uid);
        }
        if (st->mhas[i].writers != nullptr) {
            st->mhas[i].writers = filter_writers(e, st->mhas[i].writers, UINT32_MAX, frame_uid);
        }
        if (st->mval[i].writers != nullptr) {
            st->mval[i].writers = filter_writers(e, st->mval[i].writers, UINT32_MAX, frame_uid);
        }
    }
}

static const smt_writer_t *narrow_writers(smt_enc_t *e, const smt_writer_t *list,
                                          const char *hterm, uint32_t skip_task) {
    const smt_writer_t *head = nullptr;
    for (const smt_writer_t *w = list; w != nullptr; w = w->next) {
        smt_writer_t *copy = arena_new(e->arena, smt_writer_t);
        if (copy == nullptr) {
            e->script->oom = true;
            return head;
        }
        *copy = *w;
        if (w->task_idx < e->tasks.len && w->task_idx != skip_task) {
            const char *handle = e->tasks.items[w->task_idx].handle_term;
            if (handle != nullptr) {
                copy->active = smt_and(e, w->active,
                                       smt_fmt(e->arena, "(distinct %s %s)", hterm, handle));
            }
        }
        copy->next = head;
        head = copy;
    }
    return head;
}

void smt_narrow_joined_writers(smt_frame_t *f, const char *hterm, uint32_t skip_task) {
    smt_enc_t *e = f->e;
    if (hterm == nullptr) {
        return;
    }
    const char *why = "depends on a list written by a joined task";
    for (uint32_t list = 0; list < e->prog->nlists; list++) {
        if (f->st.len[list].writers != nullptr) {
            for (const smt_writer_t *w = f->st.len[list].writers; w != nullptr; w = w->next) {
                if (w->task_idx < e->tasks.len && w->task_idx != skip_task &&
                    e->tasks.items[w->task_idx].handle_term != nullptr) {
                    const char *matched = smt_and(
                        e, w->active,
                        smt_fmt(e->arena, "(= %s %s)", hterm,
                                e->tasks.items[w->task_idx].handle_term));
                    smt_forget_arr_ref_if(f, list, true, w->ref, matched, why);
                }
            }
            f->st.len[list].writers = narrow_writers(e, f->st.len[list].writers, hterm, skip_task);
        }
        if (f->st.data[list].writers != nullptr) {
            for (const smt_writer_t *w = f->st.data[list].writers; w != nullptr; w = w->next) {
                if (w->task_idx < e->tasks.len && w->task_idx != skip_task &&
                    e->tasks.items[w->task_idx].handle_term != nullptr) {
                    const char *matched = smt_and(
                        e, w->active,
                        smt_fmt(e->arena, "(= %s %s)", hterm,
                                e->tasks.items[w->task_idx].handle_term));
                    smt_forget_arr_ref_if(f, list, false, w->ref, matched, why);
                }
            }
            f->st.data[list].writers =
                narrow_writers(e, f->st.data[list].writers, hterm, skip_task);
        }
    }
    const char *mwhy = "depends on a map written by a joined task";
    for (uint32_t mi = 0; mi < e->prog->nmaps; mi++) {
        if (f->st.mlen[mi].writers != nullptr) {
            for (const smt_writer_t *w = f->st.mlen[mi].writers; w != nullptr; w = w->next) {
                if (w->task_idx < e->tasks.len && w->task_idx != skip_task &&
                    e->tasks.items[w->task_idx].handle_term != nullptr) {
                    const char *matched = smt_and(
                        e, w->active,
                        smt_fmt(e->arena, "(= %s %s)", hterm,
                                e->tasks.items[w->task_idx].handle_term));
                    smt_forget_map_ref_if(f, mi, w->ref, matched, mwhy);
                }
            }
            f->st.mlen[mi].writers =
                narrow_writers(e, f->st.mlen[mi].writers, hterm, skip_task);
        }
        if (f->st.mhas[mi].writers != nullptr) {
            f->st.mhas[mi].writers =
                narrow_writers(e, f->st.mhas[mi].writers, hterm, skip_task);
        }
        if (f->st.mval[mi].writers != nullptr) {
            f->st.mval[mi].writers =
                narrow_writers(e, f->st.mval[mi].writers, hterm, skip_task);
        }
    }
}

static const smt_writer_t *detach_owner_in(smt_enc_t *e, const smt_writer_t *list,
                                           uint32_t list_idx, const char *ref) {
    const smt_writer_t *head = nullptr;
    for (const smt_writer_t *w = list; w != nullptr; w = w->next) {
        smt_writer_t *copy = arena_new(e->arena, smt_writer_t);
        if (copy == nullptr) {
            e->script->oom = true;
            return head;
        }
        *copy = *w;
        if (w->owner_list != nullptr && w->owner_list_idx == list_idx &&
            (ref == nullptr || smt_may_alias(e, w->owner_list, ref))) {
            copy->owner_list = nullptr;
            copy->owner_list_idx = UINT32_MAX;
        }
        copy->next = head;
        head = copy;
    }
    return head;
}

/*
 * Detaches list-handle ownership from any live writer whose `owner_list` in
 * partition `list_idx` may alias `ref`, because overwriting elements of that
 * handle list can drop a live task handle before a subsequent join-all loop.
 */
void smt_detach_owner_list(smt_enc_t *e, smt_state_t *st, uint32_t list_idx, const char *ref) {
    for (uint32_t i = 0; i < e->prog->nlists; i++) {
        if (st->len[i].writers != nullptr) {
            st->len[i].writers = detach_owner_in(e, st->len[i].writers, list_idx, ref);
        }
        if (st->data[i].writers != nullptr) {
            st->data[i].writers = detach_owner_in(e, st->data[i].writers, list_idx, ref);
        }
    }
    for (uint32_t i = 0; i < e->prog->nmaps; i++) {
        if (st->mlen[i].writers != nullptr) {
            st->mlen[i].writers = detach_owner_in(e, st->mlen[i].writers, list_idx, ref);
        }
        if (st->mhas[i].writers != nullptr) {
            st->mhas[i].writers = detach_owner_in(e, st->mhas[i].writers, list_idx, ref);
        }
        if (st->mval[i].writers != nullptr) {
            st->mval[i].writers = detach_owner_in(e, st->mval[i].writers, list_idx, ref);
        }
    }
}

/*
 * Narrows existing known-task writers whose handle could equal `h_before`: if a
 * loop with a join-before-overwrite handle slot overwrote `h` (`overwritten`),
 * the previous handle in `h_before` was already joined inside the loop.
 */
static const smt_writer_t *narrow_overwritten_in(smt_enc_t *e, const smt_writer_t *list,
                                                 const char *h_before, const char *overwritten) {
    const smt_writer_t *head = nullptr;
    for (const smt_writer_t *w = list; w != nullptr; w = w->next) {
        smt_writer_t *copy = arena_new(e->arena, smt_writer_t);
        if (copy == nullptr) {
            e->script->oom = true;
            return head;
        }
        *copy = *w;
        if (w->task_idx < e->tasks.len) {
            const char *handle = e->tasks.items[w->task_idx].handle_term;
            if (handle != nullptr) {
                const char *cond =
                    strcmp(h_before, handle) == 0
                        ? smt_fmt(e->arena, "(not %s)", overwritten)
                        : smt_fmt(e->arena, "(or (not %s) (distinct %s %s))", overwritten,
                                  h_before, handle);
                copy->active = smt_and(e, w->active, cond);
            }
        }
        copy->next = head;
        head = copy;
    }
    return head;
}

static void narrow_overwritten_writers(smt_enc_t *e, smt_state_t *st, const char *h_before,
                                       const char *overwritten) {
    if (h_before == nullptr) {
        return;
    }
    for (uint32_t i = 0; i < e->prog->nlists; i++) {
        if (st->len[i].writers != nullptr) {
            st->len[i].writers = narrow_overwritten_in(e, st->len[i].writers, h_before, overwritten);
        }
        if (st->data[i].writers != nullptr) {
            st->data[i].writers =
                narrow_overwritten_in(e, st->data[i].writers, h_before, overwritten);
        }
    }
    for (uint32_t i = 0; i < e->prog->nmaps; i++) {
        if (st->mlen[i].writers != nullptr) {
            st->mlen[i].writers =
                narrow_overwritten_in(e, st->mlen[i].writers, h_before, overwritten);
        }
        if (st->mhas[i].writers != nullptr) {
            st->mhas[i].writers =
                narrow_overwritten_in(e, st->mhas[i].writers, h_before, overwritten);
        }
        if (st->mval[i].writers != nullptr) {
            st->mval[i].writers =
                narrow_overwritten_in(e, st->mval[i].writers, h_before, overwritten);
        }
    }
}

static const smt_writer_t *clear_list_owned_in(smt_enc_t *e, const smt_writer_t *list,
                                               uint32_t list_idx, const char *list_ref) {
    const smt_writer_t *head = nullptr;
    for (const smt_writer_t *w = list; w != nullptr; w = w->next) {
        if (w->owner_list != nullptr && w->owner_list_idx == list_idx &&
            strcmp(w->owner_list, list_ref) == 0) {
            continue;
        }
        smt_writer_t *copy = arena_new(e->arena, smt_writer_t);
        if (copy == nullptr) {
            e->script->oom = true;
            return head;
        }
        *copy = *w;
        if (w->owner_list != nullptr && w->owner_list_idx == list_idx &&
            smt_may_alias(e, w->owner_list, list_ref)) {
            copy->active = smt_and(e, w->active,
                                   smt_fmt(e->arena, "(distinct %s %s)", w->owner_list, list_ref));
        }
        copy->next = head;
        head = copy;
    }
    return head;
}

/*
 * Applies the completion of a join-all loop over `(list_idx, list_ref)` to `f->st`:
 * conditionally re-forgets every list or map written by writers owned by `list_ref`
 * and removes (or narrows) those writers.
 */
static void clear_list_owned_writers(smt_frame_t *f, uint32_t list_idx, const char *list_ref) {
    smt_enc_t *e = f->e;
    const char *why = "depends on a list written by a joined task";
    for (uint32_t list = 0; list < e->prog->nlists; list++) {
        if (f->st.len[list].writers != nullptr) {
            for (const smt_writer_t *w = f->st.len[list].writers; w != nullptr; w = w->next) {
                if (w->owner_list != nullptr && w->owner_list_idx == list_idx &&
                    smt_may_alias(e, w->owner_list, list_ref)) {
                    const char *same =
                        strcmp(w->owner_list, list_ref) == 0
                            ? "true"
                            : smt_fmt(e->arena, "(= %s %s)", w->owner_list, list_ref);
                    smt_forget_arr_ref_if(f, list, true, w->ref, smt_and(e, w->active, same), why);
                }
            }
            f->st.len[list].writers =
                clear_list_owned_in(e, f->st.len[list].writers, list_idx, list_ref);
        }
        if (f->st.data[list].writers != nullptr) {
            for (const smt_writer_t *w = f->st.data[list].writers; w != nullptr; w = w->next) {
                if (w->owner_list != nullptr && w->owner_list_idx == list_idx &&
                    smt_may_alias(e, w->owner_list, list_ref)) {
                    const char *same =
                        strcmp(w->owner_list, list_ref) == 0
                            ? "true"
                            : smt_fmt(e->arena, "(= %s %s)", w->owner_list, list_ref);
                    smt_forget_arr_ref_if(f, list, false, w->ref, smt_and(e, w->active, same), why);
                }
            }
            f->st.data[list].writers =
                clear_list_owned_in(e, f->st.data[list].writers, list_idx, list_ref);
        }
    }
    const char *mwhy = "depends on a map written by a joined task";
    for (uint32_t mi = 0; mi < e->prog->nmaps; mi++) {
        if (f->st.mlen[mi].writers != nullptr) {
            for (const smt_writer_t *w = f->st.mlen[mi].writers; w != nullptr; w = w->next) {
                if (w->owner_list != nullptr && w->owner_list_idx == list_idx &&
                    smt_may_alias(e, w->owner_list, list_ref)) {
                    const char *same =
                        strcmp(w->owner_list, list_ref) == 0
                            ? "true"
                            : smt_fmt(e->arena, "(= %s %s)", w->owner_list, list_ref);
                    smt_forget_map_ref_if(f, mi, w->ref, smt_and(e, w->active, same), mwhy);
                }
            }
            f->st.mlen[mi].writers =
                clear_list_owned_in(e, f->st.mlen[mi].writers, list_idx, list_ref);
        }
        if (f->st.mhas[mi].writers != nullptr) {
            f->st.mhas[mi].writers =
                clear_list_owned_in(e, f->st.mhas[mi].writers, list_idx, list_ref);
        }
        if (f->st.mval[mi].writers != nullptr) {
            f->st.mval[mi].writers =
                clear_list_owned_in(e, f->st.mval[mi].writers, list_idx, list_ref);
        }
    }
}

void smt_forget_arr_ref_if(smt_frame_t *f, uint32_t list, bool is_len, const char *ref,
                           const char *cond, const char *why) {
    smt_enc_t *e = f->e;
    if (list >= e->prog->nlists || cond == nullptr || strcmp(cond, "false") == 0) {
        return;
    }
    bool always = strcmp(cond, "true") == 0;
    if (is_len) {
        const char *old = always ? nullptr : smt_len_term(e, &f->st, list);
        const char *updated = nullptr;
        if (ref == nullptr) {
            const char *fresh = smt_fresh(e, "heap");
            smt_sb_printf(&e->body, "(declare-const %s (Array Int Int))\n", fresh);
            updated = fresh;
        } else {
            const char *n = smt_declare(e, TYPE_I64);
            smt_assume(e, f->pc,
                       smt_fmt(e->arena, "(and (<= 0 %s) (<= %s 4611686018427387904))", n, n));
            updated = smt_fmt(e->arena, "(store %s %s %s)", smt_len_term(e, &f->st, list), ref, n);
        }
        if (always) {
            f->st.len[list].term =
                ref == nullptr ? updated : smt_define(e, "(Array Int Int)", updated);
        } else {
            f->st.len[list].term = smt_define(
                e, "(Array Int Int)", smt_fmt(e->arena, "(ite %s %s %s)", cond, updated, old));
        }
        smt_taint(e, &f->st.len[list], ref, why);
    } else {
        const char *sort = smt_sort(e, e->prog->lists[list]);
        const char *arr_sort = smt_fmt(e->arena, "(Array Int (Array Int %s))", sort);
        const char *old = always ? nullptr : smt_data_term(e, &f->st, list);
        const char *fresh = smt_fresh(e, "heap");
        const char *updated = nullptr;
        if (ref == nullptr) {
            smt_sb_printf(&e->body, "(declare-const %s %s)\n", fresh, arr_sort);
            updated = fresh;
        } else {
            smt_sb_printf(&e->body, "(declare-const %s (Array Int %s))\n", fresh, sort);
            updated = smt_fmt(e->arena, "(store %s %s %s)", smt_data_term(e, &f->st, list), ref,
                              fresh);
        }
        if (always) {
            f->st.data[list].term = ref == nullptr ? updated : smt_define(e, arr_sort, updated);
        } else {
            f->st.data[list].term =
                smt_define(e, arr_sort, smt_fmt(e->arena, "(ite %s %s %s)", cond, updated, old));
        }
        smt_taint(e, &f->st.data[list], ref, why);
    }
}

void smt_forget_arr_ref(smt_frame_t *f, uint32_t list, bool is_len, const char *ref,
                        const char *why) {
    smt_forget_arr_ref_if(f, list, is_len, ref, "true", why);
}

void smt_forget_map_ref_if(smt_frame_t *f, uint32_t map_idx, const char *ref,
                           const char *cond, const char *why) {
    smt_enc_t *e = f->e;
    if (map_idx >= e->prog->nmaps || cond == nullptr || strcmp(cond, "false") == 0) {
        return;
    }
    const map_sig_t *ms = type_map_sig(e->prog->mod->types, e->prog->maps[map_idx]);
    if (ms == nullptr) {
        return;
    }
    bool always = strcmp(cond, "true") == 0;
    const char *ksort = smt_sort(e, ms->key);
    const char *vsort = smt_sort(e, ms->val);
    const char *has_arr_sort = smt_fmt(e->arena, "(Array Int (Array %s Bool))", ksort);
    const char *val_arr_sort = smt_fmt(e->arena, "(Array Int (Array %s %s))", ksort, vsort);

    /* Forget map length. */
    {
        const char *old = always ? nullptr : smt_mlen_term(e, &f->st, map_idx);
        const char *updated = nullptr;
        if (ref == nullptr) {
            const char *fresh = smt_fresh(e, "heap");
            smt_sb_printf(&e->body, "(declare-const %s (Array Int Int))\n", fresh);
            updated = fresh;
        } else {
            const char *n = smt_declare(e, TYPE_I64);
            const char *max_b = ms->key == TYPE_BOOL ? "2" : "4611686018427387904";
            smt_assume(e, f->pc, smt_fmt(e->arena, "(and (<= 0 %s) (<= %s %s))", n, n, max_b));
            updated =
                smt_fmt(e->arena, "(store %s %s %s)", smt_mlen_term(e, &f->st, map_idx), ref, n);
        }
        f->st.mlen[map_idx].term =
            always ? (ref == nullptr ? updated : smt_define(e, "(Array Int Int)", updated))
                   : smt_define(e, "(Array Int Int)",
                                smt_fmt(e->arena, "(ite %s %s %s)", cond, updated, old));
        smt_taint(e, &f->st.mlen[map_idx], ref, why);
    }
    /* Forget map membership. */
    {
        const char *old = always ? nullptr : smt_mhas_term(e, &f->st, map_idx);
        const char *fresh = smt_fresh(e, "heap");
        const char *updated = nullptr;
        if (ref == nullptr) {
            smt_sb_printf(&e->body, "(declare-const %s %s)\n", fresh, has_arr_sort);
            updated = fresh;
        } else {
            smt_sb_printf(&e->body, "(declare-const %s (Array %s Bool))\n", fresh, ksort);
            updated = smt_fmt(e->arena, "(store %s %s %s)", smt_mhas_term(e, &f->st, map_idx), ref,
                              fresh);
        }
        f->st.mhas[map_idx].term =
            always ? (ref == nullptr ? updated : smt_define(e, has_arr_sort, updated))
                   : smt_define(e, has_arr_sort,
                                smt_fmt(e->arena, "(ite %s %s %s)", cond, updated, old));
        smt_taint(e, &f->st.mhas[map_idx], ref, why);
    }
    /* Forget map values. */
    {
        const char *old = always ? nullptr : smt_mval_term(e, &f->st, map_idx);
        const char *fresh = smt_fresh(e, "heap");
        const char *updated = nullptr;
        if (ref == nullptr) {
            smt_sb_printf(&e->body, "(declare-const %s %s)\n", fresh, val_arr_sort);
            updated = fresh;
        } else {
            smt_sb_printf(&e->body, "(declare-const %s (Array %s %s))\n", fresh, ksort, vsort);
            updated = smt_fmt(e->arena, "(store %s %s %s)", smt_mval_term(e, &f->st, map_idx), ref,
                              fresh);
        }
        f->st.mval[map_idx].term =
            always ? (ref == nullptr ? updated : smt_define(e, val_arr_sort, updated))
                   : smt_define(e, val_arr_sort,
                                smt_fmt(e->arena, "(ite %s %s %s)", cond, updated, old));
        smt_taint(e, &f->st.mval[map_idx], ref, why);
    }
}

void smt_forget_map_ref(smt_frame_t *f, uint32_t map_idx, const char *ref, const char *why) {
    smt_forget_map_ref_if(f, map_idx, ref, "true", why);
}

void smt_oblige_clause(smt_frame_t *f, smt_site_kind_t site_kind, uint32_t clause,
                       const char *note, const char *goal, const char *doubt) {
    smt_enc_t *e = f->e;
    const ir_module_t *mod = e->prog->mod;
    ir_str_t msg = mod->strings.items[mod->clauses.items[clause].msg];
    const char *broken = smt_fmt(e->arena, "%.*s", (int)msg.len, msg.ptr);
    /* The run-time message, "file:line: <kind> failed: <clause>". */
    const char *failed = strstr(broken, " failed: ");
    const char *what = broken;
    if (failed != nullptr) {
        what = smt_fmt(e->arena, "%.*s%s", (int)(failed - broken), broken,
                       failed + strlen(" failed"));
    }
    smt_oblige(f, site_kind, clause, what, broken, note, goal, doubt, nullptr);
}

/* ---- Merging where paths join ---- */

/* One way into a join: when it is taken, and what it brings. */
typedef struct edge_t {
    const char *cond;
    const char *doubt;
    const smt_state_t *st;
} edge_t;

/*
 * The value chosen by which edge was taken: `terms[i]` under `edges[i]`,
 * where NULL terms (never set on that path) are left out.
 */
static const char *choose(smt_enc_t *e, const char *sort, const edge_t *edges, uint32_t n,
                          const char **terms) {
    const char *last = nullptr;
    bool same = true;
    for (uint32_t i = 0; i < n; i++) {
        if (terms[i] == nullptr) {
            continue;
        }
        same = same && (last == nullptr || strcmp(last, terms[i]) == 0);
        last = terms[i];
    }
    if (same) {
        return last;
    }
    smt_sb_t expr = {.arena = e->arena};
    uint32_t open = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (terms[i] == nullptr) {
            continue;
        }
        if (terms[i] == last) {
            continue;
        }
        smt_sb_printf(&expr, "(ite %s %s ", edges[i].cond, terms[i]);
        open++;
    }
    smt_sb_add(&expr, last);
    for (uint32_t i = 0; i < open; i++) {
        smt_sb_add(&expr, ")");
    }
    return smt_define(e, sort, expr.data);
}

static bool merge_states(smt_enc_t *e, const ir_fn_t *fn, const edge_t *edges, uint32_t n,
                         uint32_t nslots, smt_state_t *out) {
    if (n == 1) {
        return smt_state_copy(e, out, edges[0].st, nslots);
    }
    if (!smt_state_init(e, out, nslots)) {
        return false;
    }
    out->join_frames = edges[0].st->join_frames;
    for (uint32_t i = 0; i < n && out->doubt == nullptr; i++) {
        out->doubt = edges[i].st->doubt;
    }
    const char **terms = arena_alloc(e->arena, n * sizeof *terms);
    if (terms == nullptr) {
        e->script->oom = true;
        return false;
    }
    for (uint32_t s = 0; s < nslots; s++) {
        const char *doubt = nullptr;
        const char *first = nullptr;
        bool differ = false;
        for (uint32_t i = 0; i < n; i++) {
            const smt_sym_t *sym = &edges[i].st->slots[s];
            terms[i] = sym->term;
            if (sym->term == nullptr) {
                continue;
            }
            doubt = doubt != nullptr ? doubt : sym->doubt;
            differ = differ || (first != nullptr && strcmp(first, sym->term) != 0);
            first = first != nullptr ? first : sym->term;
        }
        if (first == nullptr) {
            continue;
        }
        for (uint32_t i = 0; differ && i < n && doubt == nullptr; i++) {
            doubt = edges[i].doubt;
        }
        out->slots[s] = (smt_sym_t){
            .term = choose(e, smt_sort(e, fn->slots.items[s].type), edges, n, terms),
            .doubt = doubt,
        };
    }
    for (uint32_t k = 0; k < 2 * e->prog->nlists; k++) {
        uint32_t list = k / 2;
        bool is_len = k % 2 == 0;
        bool touched = false;
        for (uint32_t i = 0; i < n; i++) {
            const smt_arr_t *arr = is_len ? &edges[i].st->len[list] : &edges[i].st->data[list];
            touched = touched || arr->term != nullptr;
        }
        smt_arr_t *dst = is_len ? &out->len[list] : &out->data[list];
        bool differ = false;
        const char *first = nullptr;
        for (uint32_t i = 0; i < n; i++) {
            const smt_arr_t *arr = is_len ? &edges[i].st->len[list] : &edges[i].st->data[list];
            for (const smt_taint_t *t = arr->taint; t != nullptr; t = t->next) {
                smt_taint(e, dst, t->ref, t->why);
            }
            for (const smt_writer_t *w = arr->writers; w != nullptr; w = w->next) {
                const char *active = smt_and(e, edges[i].cond, w->active);
                smt_add_writer_owned(e, dst, w->task_idx, w->frame_uid, w->owner_list_idx,
                                     w->owner_list, w->ref, active, w->why);
            }
            terms[i] = nullptr;
            if (touched) {
                terms[i] = is_len ? smt_len_term(e, edges[i].st, list)
                                  : smt_data_term(e, edges[i].st, list);
                differ = differ || (first != nullptr && strcmp(first, terms[i]) != 0);
                first = first != nullptr ? first : terms[i];
            }
        }
        if (!touched) {
            continue;
        }
        const char *sort = is_len ? "(Array Int Int)"
                                  : smt_fmt(e->arena, "(Array Int (Array Int %s))",
                                            smt_sort(e, e->prog->lists[list]));
        dst->term = choose(e, sort, edges, n, terms);
        for (uint32_t i = 0; differ && i < n; i++) {
            smt_taint(e, dst, nullptr, edges[i].doubt);
        }
    }
    for (uint32_t k = 0; k < 3 * e->prog->nmaps; k++) {
        uint32_t mi = k / 3;
        uint32_t part = k % 3; /* 0 = mlen, 1 = mhas, 2 = mval */
        bool touched = false;
        for (uint32_t i = 0; i < n; i++) {
            const smt_arr_t *arr = part == 0   ? &edges[i].st->mlen[mi]
                                   : part == 1 ? &edges[i].st->mhas[mi]
                                               : &edges[i].st->mval[mi];
            touched = touched || arr->term != nullptr;
        }
        smt_arr_t *dst = part == 0 ? &out->mlen[mi] : part == 1 ? &out->mhas[mi] : &out->mval[mi];
        bool differ = false;
        const char *first = nullptr;
        for (uint32_t i = 0; i < n; i++) {
            const smt_arr_t *arr = part == 0   ? &edges[i].st->mlen[mi]
                                   : part == 1 ? &edges[i].st->mhas[mi]
                                               : &edges[i].st->mval[mi];
            for (const smt_taint_t *t = arr->taint; t != nullptr; t = t->next) {
                smt_taint(e, dst, t->ref, t->why);
            }
            for (const smt_writer_t *w = arr->writers; w != nullptr; w = w->next) {
                const char *active = smt_and(e, edges[i].cond, w->active);
                smt_add_writer_owned(e, dst, w->task_idx, w->frame_uid, w->owner_list_idx,
                                     w->owner_list, w->ref, active, w->why);
            }
            terms[i] = nullptr;
            if (touched) {
                terms[i] = part == 0   ? smt_mlen_term(e, edges[i].st, mi)
                           : part == 1 ? smt_mhas_term(e, edges[i].st, mi)
                                       : smt_mval_term(e, edges[i].st, mi);
                differ = differ || (first != nullptr && strcmp(first, terms[i]) != 0);
                first = first != nullptr ? first : terms[i];
            }
        }
        if (!touched) {
            continue;
        }
        const map_sig_t *ms = type_map_sig(e->prog->mod->types, e->prog->maps[mi]);
        const char *sort =
            part == 0 ? "(Array Int Int)"
            : part == 1
                ? smt_fmt(e->arena, "(Array Int (Array %s Bool))", smt_sort(e, ms->key))
                : smt_fmt(e->arena, "(Array Int (Array %s %s))", smt_sort(e, ms->key),
                          smt_sort(e, ms->val));
        dst->term = choose(e, sort, edges, n, terms);
        for (uint32_t i = 0; differ && i < n; i++) {
            smt_taint(e, dst, nullptr, edges[i].doubt);
        }
    }
    return true;
}

/* ---- The control-flow graph ---- */

typedef struct cfg_t {
    uint32_t n;
    uint32_t *succ; /* two per block, UINT32_MAX for none */
    bool *back;     /* two per block: the edge returns to a loop header */
    uint32_t *rpo;
    uint32_t nrpo;
    uint32_t words; /* per block set */
    uint64_t *pdom;  /* per block: the blocks on every way out from it */
    uint64_t *bodies; /* per loop of the function: its blocks */
    bool *repeats;    /* per loop: it has a back edge */
} cfg_t;

static bool in_set(const uint64_t *set, uint32_t b) {
    return (set[b / 64] >> (b % 64) & 1) != 0;
}

static void add_to_set(uint64_t *set, uint32_t b) {
    set[b / 64] |= UINT64_C(1) << (b % 64);
}

static void depth_first(cfg_t *cfg, uint32_t b, uint8_t *color, uint32_t *order,
                        uint32_t *count) {
    color[b] = 1;
    for (uint32_t i = 0; i < 2; i++) {
        uint32_t s = cfg->succ[2 * b + i];
        if (s == UINT32_MAX) {
            continue;
        }
        if (color[s] == 1) {
            cfg->back[2 * b + i] = true;
        } else if (color[s] == 0) {
            depth_first(cfg, s, color, order, count);
        }
    }
    color[b] = 2;
    order[(*count)++] = b;
}

/* False on allocation failure, or a cycle that no `*` loop of `fn` explains. */
static bool build_cfg(smt_enc_t *e, const ir_fn_t *fn, cfg_t *cfg) {
    uint32_t n = (uint32_t)fn->blocks.len;
    uint32_t nloops = (uint32_t)fn->loops.len;
    *cfg = (cfg_t){.n = n, .words = n / 64 + 1};
    cfg->succ = arena_alloc(e->arena, (2 * (size_t)n + 1) * sizeof *cfg->succ);
    cfg->back = arena_alloc_zeroed(e->arena, (2 * (size_t)n + 1) * sizeof *cfg->back);
    cfg->rpo = arena_alloc(e->arena, ((size_t)n + 1) * sizeof *cfg->rpo);
    cfg->pdom = arena_alloc_zeroed(e->arena,
                                   ((size_t)n * cfg->words + 1) * sizeof *cfg->pdom);
    cfg->bodies = arena_alloc_zeroed(
        e->arena, ((size_t)nloops * cfg->words + 1) * sizeof *cfg->bodies);
    cfg->repeats = arena_alloc_zeroed(e->arena, ((size_t)nloops + 1) * sizeof *cfg->repeats);
    uint8_t *color = arena_alloc_zeroed(e->arena, (size_t)n + 1);
    uint32_t *order = arena_alloc(e->arena, ((size_t)n + 1) * sizeof *order);
    uint32_t *stack = arena_alloc(e->arena, (2 * (size_t)n + 2) * sizeof *stack);
    if (cfg->succ == nullptr || cfg->back == nullptr || cfg->rpo == nullptr ||
        cfg->pdom == nullptr || cfg->bodies == nullptr || cfg->repeats == nullptr ||
        color == nullptr || order == nullptr || stack == nullptr) {
        e->script->oom = true;
        return false;
    }
    for (uint32_t b = 0; b < n; b++) {
        const ir_term_t *term = &fn->blocks.items[b].term;
        cfg->succ[2 * b] = term->kind == IR_TERM_BR || term->kind == IR_TERM_COND_BR
                               ? term->target
                               : UINT32_MAX;
        cfg->succ[2 * b + 1] = term->kind == IR_TERM_COND_BR && term->else_bb != term->target
                                   ? term->else_bb
                                   : UINT32_MAX;
    }
    uint32_t count = 0;
    if (n > 0) {
        depth_first(cfg, 0, color, order, &count);
    }
    cfg->nrpo = count;
    for (uint32_t i = 0; i < count; i++) {
        cfg->rpo[i] = order[count - 1 - i];
    }

    for (uint32_t u = 0; u < n; u++) {
        for (uint32_t i = 0; i < 2; i++) {
            if (!cfg->back[2 * u + i]) {
                continue;
            }
            uint32_t header = cfg->succ[2 * u + i];
            uint32_t li = 0;
            while (li < nloops && fn->loops.items[li].header != header) {
                li++;
            }
            if (li == nloops) {
                return false;
            }
            /* The blocks that reach `u` without passing the header. */
            uint64_t *body = &cfg->bodies[(size_t)li * cfg->words];
            cfg->repeats[li] = true;
            add_to_set(body, header);
            uint32_t top = 0;
            stack[top++] = u;
            while (top > 0) {
                uint32_t x = stack[--top];
                if (in_set(body, x)) {
                    continue;
                }
                add_to_set(body, x);
                for (uint32_t p = 0; p < n; p++) {
                    if (color[p] != 0 &&
                        (cfg->succ[2 * p] == x || cfg->succ[2 * p + 1] == x) &&
                        !in_set(body, p) && top < 2 * n) {
                        stack[top++] = p;
                    }
                }
            }
        }
    }

    for (uint32_t k = count; k-- > 0;) {
        uint32_t b = cfg->rpo[k];
        uint64_t *pd = &cfg->pdom[(size_t)b * cfg->words];
        bool first = true;
        for (uint32_t i = 0; i < 2; i++) {
            uint32_t s = cfg->succ[2 * b + i];
            if (s == UINT32_MAX || cfg->back[2 * b + i]) {
                continue;
            }
            const uint64_t *sd = &cfg->pdom[(size_t)s * cfg->words];
            for (uint32_t w = 0; w < cfg->words; w++) {
                pd[w] = first ? sd[w] : pd[w] & sd[w];
            }
            first = false;
        }
        add_to_set(pd, b);
    }
    return true;
}

/* Why block `b` may run on a path the model made up, or NULL. */
static const char *path_doubt(const cfg_t *cfg, uint32_t b, const char *const *cond_doubt,
                              const char *const *block_doubt) {
    for (uint32_t k = 0; k < cfg->nrpo && cfg->rpo[k] != b; k++) {
        uint32_t a = cfg->rpo[k];
        uint32_t s1 = cfg->succ[2 * a];
        uint32_t s2 = cfg->succ[2 * a + 1];
        if (s1 == UINT32_MAX || s2 == UINT32_MAX) {
            continue;
        }
        const char *why = cond_doubt[a] != nullptr ? cond_doubt[a] : block_doubt[a];
        if (why == nullptr) {
            continue;
        }
        /* `b` depends on `a`'s branch: every way from one side runs it. */
        bool one = (!cfg->back[2 * a] && in_set(&cfg->pdom[(size_t)s1 * cfg->words], b)) ||
                   (!cfg->back[2 * a + 1] &&
                    in_set(&cfg->pdom[(size_t)s2 * cfg->words], b));
        if (one && !in_set(&cfg->pdom[(size_t)a * cfg->words], b)) {
            return why;
        }
    }
    return nullptr;
}

bool smt_in_loop(const smt_frame_t *f, uint32_t loop) {
    return in_set(&f->bodies[(size_t)loop * f->words], f->block);
}

/* ---- Loops ---- */

/* The list at `path` from the value of `slot`, or NULL. */
static const char *ref_at(smt_frame_t *f, const smt_write_t *w) {
    if (w->param >= f->st.nslots || f->st.slots[w->param].term == nullptr) {
        return nullptr;
    }
    const char *term = f->st.slots[w->param].term;
    type_id_t type = f->fn->slots.items[w->param].type;
    for (uint32_t p = 0; p < w->path_len; p++) {
        if (type_is_tuple(f->e->prog->mod->types, type)) {
            const tuple_sig_t *ts = type_tuple_sig(f->e->prog->mod->types, type);
            if (ts == nullptr || w->path[p] >= ts->nelems) {
                return nullptr;
            }
            term = smt_fmt(f->e->arena, "(%s %s)", smt_tuple_field(f->e, type, w->path[p]), term);
            type = ts->elems[w->path[p]];
            continue;
        }
        shape_id_t sid = type_shape_id(f->e->prog->mod->types, type);
        if (sid == UINT32_MAX) {
            return nullptr;
        }
        term = smt_fmt(f->e->arena, "(%s %s)", smt_field_name(f->e, sid, w->path[p]), term);
        type = ir_field_type(f->e->prog->mod, sid, w->path[p]);
    }
    return term;
}

/* Which slots hold what, from inside the loop `body`. */
static smt_origin_t *loop_origins(smt_frame_t *f, const uint32_t *defs, const uint64_t *body,
                                  const bool *written) {
    const ir_fn_t *fn = f->fn;
    size_t nslots = fn->slots.len;
    smt_origin_t *org = arena_alloc_zeroed(f->e->arena, (nslots + 1) * sizeof *org);
    bool *outside = arena_alloc_zeroed(f->e->arena, nslots + 1);
    if (org == nullptr || outside == nullptr) {
        return nullptr;
    }
    /* What the caller passed or the closure captured is held outside too. */
    for (uint32_t i = 0; i < fn->nparams; i++) {
        outside[fn->params[i]] = true;
    }
    for (uint32_t i = 0; i < fn->ncaptures; i++) {
        outside[fn->captures[i]] = true;
    }
    for (uint32_t b = 0; b < fn->blocks.len; b++) {
        if (in_set(body, b)) {
            continue;
        }
        const ir_block_t *blk = &fn->blocks.items[b];
        for (uint32_t i = 0; i < blk->inst_count; i++) {
            const ir_inst_t *in = &fn->insts.items[blk->first_inst + i];
            if (in->op == IR_LOAD_SLOT || in->op == IR_STORE_SLOT) {
                outside[in->slot_op.slot] = true;
            } else if (in->op == IR_FIELD_SET) {
                outside[in->field_set.slot] = true;
            }
        }
    }
    for (uint32_t s = 0; s < nslots; s++) {
        if (!written[s]) {
            org[s] = (smt_origin_t){.kind = SMT_ORG_ROOT, .root = s};
        } else {
            /* A variable of the body holding only new lists is no one else's. */
            org[s].kind = outside[s] ? SMT_ORG_ANY : SMT_ORG_LOCAL;
        }
    }
    for (bool changed = true; changed;) {
        changed = false;
        for (uint32_t b = 0; b < fn->blocks.len; b++) {
            const ir_block_t *blk = &fn->blocks.items[b];
            for (uint32_t i = 0; i < blk->inst_count && in_set(body, b); i++) {
                const ir_inst_t *in = &fn->insts.items[blk->first_inst + i];
                if (in->op == IR_STORE_SLOT && org[in->slot_op.slot].kind == SMT_ORG_LOCAL &&
                    smt_origin(fn, defs, org, in->slot_op.val).kind != SMT_ORG_LOCAL) {
                    org[in->slot_op.slot].kind = SMT_ORG_ANY;
                    changed = true;
                }
            }
        }
    }
    return org;
}

/* What an invariant reads of a list under a slot. */
typedef struct read_t {
    smt_origin_t at; /* SMT_ORG_ROOT: the slot, then fields */
    bool len;
    bool elems;
    bool under; /* every list below `at` too */
} read_t;

typedef array_t(read_t) read_array_t;

static bool add_read(arena_t *arena, read_array_t *reads, read_t read) {
    return read.at.kind != SMT_ORG_ROOT || array_push(arena, reads, read);
}

/*
 * Adds what predicate `pred` reads of lists: a length by `.len`, elements by
 * indexing, and everything by comparing a value or passing it to a call.
 */
static bool add_reads(arena_t *arena, const ir_fn_t *pred, read_array_t *reads) {
    uint32_t *defs = smt_defs(arena, pred);
    smt_origin_t *org = arena_alloc_zeroed(arena, (pred->slots.len + 1) * sizeof *org);
    if (defs == nullptr || org == nullptr) {
        return false;
    }
    for (uint32_t s = 0; s < pred->slots.len; s++) {
        org[s] = (smt_origin_t){.kind = SMT_ORG_ROOT, .root = s};
    }
    bool ok = true;
    for (size_t i = 0; ok && i < pred->insts.len; i++) {
        const ir_inst_t *in = &pred->insts.items[i];
        read_t whole = {.len = true, .elems = true, .under = true};
        switch (in->op) {
        case IR_LIST_LEN:
            ok = add_read(arena, reads, (read_t){
                .at = smt_origin(pred, defs, org, in->unop.operand), .len = true});
            break;
        case IR_LIST_GET:
            ok = add_read(arena, reads, (read_t){
                .at = smt_origin(pred, defs, org, in->binop.lhs), .elems = true});
            break;
        case IR_MAP_LEN:
            ok = add_read(arena, reads, (read_t){
                .at = smt_origin(pred, defs, org, in->map_op.map), .len = true});
            break;
        case IR_MAP_GET:
        case IR_MAP_HAS:
            ok = add_read(arena, reads, (read_t){
                .at = smt_origin(pred, defs, org, in->map_op.map), .elems = true});
            break;
        case IR_BINOP:
            whole.at = smt_origin(pred, defs, org, in->binop.lhs);
            ok = add_read(arena, reads, whole);
            whole.at = smt_origin(pred, defs, org, in->binop.rhs);
            ok = ok && add_read(arena, reads, whole);
            break;
        case IR_CALL:
            for (uint32_t a = 0; ok && a < in->call.arg_count; a++) {
                whole.at = smt_origin(pred, defs, org,
                                      pred->args.items[in->call.arg_start + a]);
                ok = add_read(arena, reads, whole);
            }
            break;
        default:
            break;
        }
    }
    return ok;
}

/* Whether `reads` covers the length, or elements, of the list `w` changes. */
static bool is_read(const read_array_t *reads, const smt_write_t *w, bool elems) {
    for (size_t i = 0; i < reads->len; i++) {
        const read_t *r = &reads->items[i];
        bool there = r->at.root == w->param && r->at.path_len <= w->path_len &&
                     (r->under || r->at.path_len == w->path_len) &&
                     memcmp(r->at.path, w->path, r->at.path_len * sizeof r->at.path[0]) == 0;
        if (there && (elems ? r->elems : r->len)) {
            return true;
        }
    }
    return false;
}

/*
 * Computes a necessary Bool SMT condition for the loop body to execute at least
 * once, evaluated in the pre-loop state `f` (before `enter_loop` havocs any
 * loop-written slots or lists). Returns "true" whenever the header is not a
 * pure single-block branch separating the loop body from its exit.
 */
static const char *loop_entry_cond(smt_frame_t *f, const ir_loop_t *loop,
                                   const uint64_t *body) {
    smt_enc_t *e = f->e;
    const ir_fn_t *fn = f->fn;
    if (loop->header >= fn->blocks.len) {
        return "true";
    }
    const ir_block_t *hdr = &fn->blocks.items[loop->header];
    if (hdr->term.kind != IR_TERM_COND_BR || hdr->term.cond >= fn->nvalues) {
        return "true";
    }
    bool t_in = in_set(body, hdr->term.target);
    bool e_in = in_set(body, hdr->term.else_bb);
    if (t_in == e_in) {
        return "true";
    }
    bool any_len_writer = false;
    bool any_data_writer = false;
    bool any_map_writer = false;
    for (uint32_t l = 0; l < e->prog->nlists; l++) {
        any_len_writer = any_len_writer || f->st.len[l].writers != nullptr;
        any_data_writer = any_data_writer || f->st.data[l].writers != nullptr;
    }
    for (uint32_t m = 0; m < e->prog->nmaps; m++) {
        any_map_writer = any_map_writer || f->st.mlen[m].writers != nullptr ||
                         f->st.mhas[m].writers != nullptr || f->st.mval[m].writers != nullptr;
    }
    for (uint32_t i = 0; i < hdr->inst_count; i++) {
        const ir_inst_t *in = &fn->insts.items[hdr->first_inst + i];
        switch (in->op) {
        case IR_CONST_INT:
        case IR_CONST_FLOAT:
        case IR_CONST_BOOL:
        case IR_CONST_STR:
        case IR_CONST_UNIT:
        case IR_CONST_FN:
        case IR_LOAD_SLOT:
        case IR_UNOP:
        case IR_CAST:
        case IR_FIELD_GET:
        case IR_TUPLE_GET:
        case IR_TUPLE_INIT:
        case IR_UNION_WRAP:
        case IR_UNION_TAG:
        case IR_UNION_UNWRAP:
        case IR_STR_LEN:
        case IR_STR_GET:
        case IR_STR_SLICE:
        case IR_STR_CASE:
        case IR_STR_REPEAT:
        case IR_STR_PARSE_INT:
        case IR_STR_PARSE_FLOAT:
        case IR_SCOPE_ENTER:
        case IR_SCOPE_EXIT:
        case IR_REGION_ENTER:
        case IR_REGION_EXIT:
        case IR_RETAIN:
        case IR_RELEASE:
        case IR_RELEASE_SLOT:
            break;
        case IR_BINOP:
            if ((any_data_writer && smt_type_has_list(e->prog->mod, in->aux_type)) ||
                (any_map_writer && smt_type_has_map(e->prog->mod, in->aux_type))) {
                return "true";
            }
            break;
        case IR_LIST_LEN:
            if (any_len_writer) {
                return "true";
            }
            break;
        case IR_LIST_GET:
            if (any_len_writer || any_data_writer) {
                return "true";
            }
            break;
        case IR_MAP_LEN:
        case IR_MAP_HAS:
        case IR_MAP_GET:
            if (any_map_writer) {
                return "true";
            }
            break;
        default:
            return "true";
        }
    }
    smt_frame_t tmp = *f;
    tmp.mode = SMT_WALK_PURE;
    tmp.vals = arena_alloc(e->arena, ((size_t)fn->nvalues + 1) * sizeof *tmp.vals);
    if (tmp.vals == nullptr || !smt_state_copy(e, &tmp.st, &f->st, (uint32_t)fn->slots.len)) {
        e->script->oom = true;
        return "true";
    }
    memcpy(tmp.vals, f->vals, ((size_t)fn->nvalues + 1) * sizeof *tmp.vals);
    for (uint32_t i = 0; i < hdr->inst_count && !e->script->oom; i++) {
        tmp.cur_inst = hdr->first_inst + i;
        smt_exec(&tmp, &fn->insts.items[tmp.cur_inst]);
    }
    const char *cond = tmp.vals[hdr->term.cond].term;
    if (cond == nullptr) {
        return "true";
    }
    return t_in ? cond : smt_fmt(e->arena, "(not %s)", cond);
}

/* True when any instruction in `body` may overwrite elements of list type `elem`. */
static bool loop_overwrites_list_elem(const smt_program_t *prog, const ir_fn_t *fn,
                                      const uint64_t *body, type_id_t elem) {
    size_t nfns = prog->mod->fns.len;
    for (uint32_t b = 0; b < fn->blocks.len; b++) {
        if (!in_set(body, b)) {
            continue;
        }
        const ir_block_t *blk = &fn->blocks.items[b];
        for (uint32_t i = 0; i < blk->inst_count; i++) {
            const ir_inst_t *in = &fn->insts.items[blk->first_inst + i];
            if (in->op == IR_LIST_SET && in->aux_type == elem) {
                return true;
            }
            if (in->op == IR_CALL_INDIRECT) {
                return true;
            }
            if (in->op == IR_CALL && in->call.target < nfns) {
                const smt_write_array_t *ws = &prog->fx[in->call.target].writes;
                for (size_t k = 0; k < ws->len; k++) {
                    if (!ws->items[k].is_map && ws->items[k].elem == elem) {
                        return true;
                    }
                }
            } else if (in->op == IR_SPAWN && in->spawn.target < nfns) {
                const smt_write_array_t *ws = &prog->fx[in->spawn.target].writes;
                for (size_t k = 0; k < ws->len; k++) {
                    if (!ws->items[k].is_map && ws->items[k].elem == elem) {
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

/*
 * True when every store to handle slot `slot` inside `body` is strictly
 * preceded on all paths (from `loop_header` or any previous store to `slot`)
 * by an `IR_JOIN` on a load of `slot` with no intervening write to `slot`.
 *
 * This 2-state forward dataflow (DIRTY = slot holds an unjoined handle,
 * CLEAN = slot's handle has been joined) starts DIRTY at `loop_header` so
 * iteration k+1 must join iteration k's handle before overwriting `slot`.
 */
static bool loop_slot_joins_before_overwrite(arena_t *arena, const ir_fn_t *fn,
                                             const uint32_t *defs, const uint64_t *body,
                                             uint32_t loop_header, uint32_t slot) {
    uint32_t nb = (uint32_t)fn->blocks.len;
    bool *in_dirty = arena_alloc_zeroed(arena, (size_t)nb + 1);
    bool *seen = arena_alloc_zeroed(arena, (size_t)nb + 1);
    if (in_dirty == nullptr || seen == nullptr || loop_header >= nb) {
        return false;
    }
    in_dirty[loop_header] = true;
    seen[loop_header] = true;
    for (bool changed = true; changed;) {
        changed = false;
        for (uint32_t b = 0; b < nb; b++) {
            if (!in_set(body, b) || !seen[b]) {
                continue;
            }
            const ir_block_t *blk = &fn->blocks.items[b];
            bool dirty = in_dirty[b];
            uint32_t last_store = UINT32_MAX;
            for (uint32_t i = 0; i < blk->inst_count; i++) {
                uint32_t idx = blk->first_inst + i;
                const ir_inst_t *in = &fn->insts.items[idx];
                if (in->op == IR_FIELD_SET && in->field_set.slot == slot) {
                    return false;
                }
                if (in->op == IR_STORE_SLOT && in->slot_op.slot == slot) {
                    if (dirty) {
                        return false;
                    }
                    dirty = true;
                    last_store = idx;
                } else if (in->op == IR_JOIN) {
                    ir_val_t hv = in->unop.operand;
                    if (hv < fn->nvalues && defs[hv] != UINT32_MAX) {
                        uint32_t def_idx = defs[hv];
                        const ir_inst_t *d = &fn->insts.items[def_idx];
                        /* Require the load of `slot` to be in this block after any store. */
                        if (d->op == IR_LOAD_SLOT && d->slot_op.slot == slot &&
                            def_idx >= blk->first_inst && def_idx < idx &&
                            (last_store == UINT32_MAX || def_idx > last_store)) {
                            dirty = false;
                        }
                    }
                }
            }
            const ir_term_t *t = &blk->term;
            uint32_t succs[2] = {
                (t->kind == IR_TERM_BR || t->kind == IR_TERM_COND_BR) ? t->target : UINT32_MAX,
                t->kind == IR_TERM_COND_BR ? t->else_bb : UINT32_MAX,
            };
            for (int si = 0; si < 2; si++) {
                uint32_t s = succs[si];
                if (s >= nb || !in_set(body, s)) {
                    continue;
                }
                if (!seen[s]) {
                    seen[s] = true;
                    in_dirty[s] = dirty;
                    changed = true;
                } else if (dirty && !in_dirty[s]) {
                    in_dirty[s] = true;
                    changed = true;
                }
            }
        }
    }
    return true;
}

typedef enum : uint8_t {
    LOOP_OWNER_NONE, /* unowned / anonymous (cleared only by join frame) */
    LOOP_OWNER_SLOT, /* stored in a loop-carried slot with join-before-overwrite */
    LOOP_OWNER_LIST, /* pushed onto an unmutated handle list */
} loop_owner_kind_t;

typedef struct loop_spawn_entry_t {
    smt_write_array_t writes;
    loop_owner_kind_t kind;
    uint32_t slot;
} loop_spawn_entry_t;

typedef array_t(loop_spawn_entry_t) loop_spawn_array_t;

/*
 * Determines whether every non-joined path from handle-producing instruction
 * `(start_block, start_inst)` inside `body` hands ownership of its handle to a
 * single loop-carried slot (with join-before-overwrite) or pushes it onto a
 * single unmutated handle list.
 */
static loop_owner_kind_t loop_handle_owner(const smt_frame_t *f, const uint32_t *defs,
                                           const bool *written, const uint64_t *body,
                                           uint32_t loop_header, uint32_t start_block,
                                           uint32_t start_inst, uint32_t *out_slot) {
    smt_enc_t *e = f->e;
    const ir_fn_t *fn = f->fn;
    const ir_module_t *mod = e->prog->mod;
    ir_val_t val = fn->insts.items[start_inst].result;
    if (val == IR_VAL_NONE) {
        return LOOP_OWNER_NONE;
    }
    uint32_t h_slot = smt_single_def_slot(fn, start_block, start_inst, val);
    uint32_t nb = (uint32_t)fn->blocks.len;
    bool *vis = arena_alloc_zeroed(e->arena, (size_t)nb + 1);
    uint32_t *work = arena_alloc(e->arena, ((size_t)nb + 1) * sizeof *work);
    if (vis == nullptr || work == nullptr) {
        return LOOP_OWNER_NONE;
    }
    loop_owner_kind_t found_kind = LOOP_OWNER_NONE;
    uint32_t found_slot = UINT32_MAX;
    uint32_t top = 0;
    bool first = true;
    uint32_t cur_b = start_block;
    for (;;) {
        const ir_block_t *blk = &fn->blocks.items[cur_b];
        uint32_t from = first ? start_inst + 1 : blk->first_inst;
        uint32_t end = blk->first_inst + blk->inst_count;
        first = false;
        bool handled = false;
        for (uint32_t idx = from; idx < end; idx++) {
            const ir_inst_t *in = &fn->insts.items[idx];
            if (in->op == IR_JOIN && smt_val_is_handle(fn, defs, in->unop.operand, val, h_slot)) {
                handled = true;
                break;
            }
            if (in->op == IR_STORE_SLOT && in->slot_op.slot != h_slot &&
                smt_val_is_handle(fn, defs, in->slot_op.val, val, h_slot)) {
                if (found_kind != LOOP_OWNER_NONE &&
                    (found_kind != LOOP_OWNER_SLOT || found_slot != in->slot_op.slot)) {
                    return LOOP_OWNER_NONE;
                }
                found_kind = LOOP_OWNER_SLOT;
                found_slot = in->slot_op.slot;
                handled = true;
                break;
            }
            if (in->op == IR_LIST_PUSH &&
                smt_val_is_handle(fn, defs, in->binop.rhs, val, h_slot)) {
                ir_val_t lv = in->binop.lhs;
                if (lv >= fn->nvalues || defs[lv] == UINT32_MAX ||
                    fn->insts.items[defs[lv]].op != IR_LOAD_SLOT) {
                    return LOOP_OWNER_NONE;
                }
                uint32_t lslot = fn->insts.items[defs[lv]].slot_op.slot;
                if (found_kind != LOOP_OWNER_NONE &&
                    (found_kind != LOOP_OWNER_LIST || found_slot != lslot)) {
                    return LOOP_OWNER_NONE;
                }
                found_kind = LOOP_OWNER_LIST;
                found_slot = lslot;
                handled = true;
                break;
            }
        }
        if (!handled) {
            const ir_term_t *t = &blk->term;
            if (t->kind == IR_TERM_RET) {
                return LOOP_OWNER_NONE;
            }
            uint32_t succs[2] = {
                (t->kind == IR_TERM_BR || t->kind == IR_TERM_COND_BR) ? t->target : UINT32_MAX,
                t->kind == IR_TERM_COND_BR ? t->else_bb : UINT32_MAX,
            };
            for (int si = 0; si < 2; si++) {
                uint32_t s = succs[si];
                if (s >= nb) {
                    continue;
                }
                if (s == loop_header || !in_set(body, s)) {
                    return LOOP_OWNER_NONE;
                }
                if (!vis[s]) {
                    vis[s] = true;
                    work[top++] = s;
                }
            }
        }
        if (top == 0) {
            break;
        }
        cur_b = work[--top];
    }
    if (found_kind == LOOP_OWNER_SLOT) {
        if (found_slot >= fn->slots.len ||
            !type_is_task(mod->types, fn->slots.items[found_slot].type) ||
            !loop_slot_joins_before_overwrite(e->arena, fn, defs, body, loop_header, found_slot)) {
            return LOOP_OWNER_NONE;
        }
        *out_slot = found_slot;
        return LOOP_OWNER_SLOT;
    }
    if (found_kind == LOOP_OWNER_LIST) {
        if (found_slot >= fn->slots.len || written[found_slot] ||
            f->st.slots[found_slot].term == nullptr) {
            return LOOP_OWNER_NONE;
        }
        type_id_t lty = fn->slots.items[found_slot].type;
        if (!type_is_list(mod->types, lty)) {
            return LOOP_OWNER_NONE;
        }
        type_id_t elem = type_list_elem(mod->types, lty);
        uint32_t list_idx = smt_list_index(e->prog, elem);
        if (!type_is_task(mod->types, elem) || list_idx == UINT32_MAX ||
            f->st.len[list_idx].writers != nullptr || f->st.data[list_idx].writers != nullptr ||
            loop_overwrites_list_elem(e->prog, fn, body, elem)) {
            return LOOP_OWNER_NONE;
        }
        *out_slot = found_slot;
        return LOOP_OWNER_LIST;
    }
    return LOOP_OWNER_NONE;
}

/*
 * True when loop `li` iterates every index `0 .. list.len - 1` of a task-handle
 * list `list_ref` (e.g. `* t: hs { - t }` or `~ k = 0; * k < hs.len { - hs[k]; ~ k = k + 1 }`),
 * joins `list[idx]` unconditionally on every iteration before incrementing `idx`
 * by 1, has no `break` exits, and does not mutate elements of `list`.
 *
 * Evaluated in the pre-loop state `f` before `enter_loop` havocs the counter.
 */
static bool loop_joins_all_list(const smt_frame_t *f, const cfg_t *cfg, uint32_t li,
                                uint32_t *out_list_idx, const char **out_list_ref,
                                uint32_t *out_exit_bb) {
    smt_enc_t *e = f->e;
    const ir_fn_t *fn = f->fn;
    const ir_module_t *mod = e->prog->mod;
    const ir_loop_t *loop = &fn->loops.items[li];
    const uint64_t *body = &cfg->bodies[(size_t)li * cfg->words];
    uint32_t nb = (uint32_t)fn->blocks.len;
    if (loop->header >= nb) {
        return false;
    }
    const ir_block_t *hdr = &fn->blocks.items[loop->header];
    if (hdr->term.kind != IR_TERM_COND_BR || hdr->term.cond >= fn->nvalues) {
        return false;
    }
    bool t_in = in_set(body, hdr->term.target);
    bool e_in = in_set(body, hdr->term.else_bb);
    if (!t_in || e_in) {
        return false;
    }
    uint32_t body_bb = hdr->term.target;
    uint32_t exit_bb = hdr->term.else_bb;

    /* No `break` edges may leave `body` from any block other than `loop->header`. */
    for (uint32_t b = 0; b < nb; b++) {
        if (!in_set(body, b) || b == loop->header) {
            continue;
        }
        const ir_term_t *t = &fn->blocks.items[b].term;
        if ((t->kind == IR_TERM_BR || t->kind == IR_TERM_COND_BR) && t->target < nb &&
            !in_set(body, t->target)) {
            return false;
        }
        if (t->kind == IR_TERM_COND_BR && t->else_bb < nb && !in_set(body, t->else_bb)) {
            return false;
        }
    }

    uint32_t *defs = smt_defs(e->arena, fn);
    if (defs == nullptr) {
        return false;
    }
    /* Header condition must be `idx < list.len` (or `list.len > idx`). */
    uint32_t cond_def = defs[hdr->term.cond];
    if (cond_def == UINT32_MAX || cond_def < hdr->first_inst ||
        cond_def >= hdr->first_inst + hdr->inst_count) {
        return false;
    }
    const ir_inst_t *cmp = &fn->insts.items[cond_def];
    if (cmp->op != IR_BINOP) {
        return false;
    }
    ir_val_t idx_v = IR_VAL_NONE;
    ir_val_t len_v = IR_VAL_NONE;
    if (cmp->tok_op == TOK_LT) {
        idx_v = cmp->binop.lhs;
        len_v = cmp->binop.rhs;
    } else if (cmp->tok_op == TOK_GT) {
        idx_v = cmp->binop.rhs;
        len_v = cmp->binop.lhs;
    } else {
        return false;
    }
    if (idx_v >= fn->nvalues || len_v >= fn->nvalues || defs[idx_v] == UINT32_MAX ||
        defs[len_v] == UINT32_MAX) {
        return false;
    }
    const ir_inst_t *idx_ld = &fn->insts.items[defs[idx_v]];
    const ir_inst_t *len_in = &fn->insts.items[defs[len_v]];
    if (idx_ld->op != IR_LOAD_SLOT || len_in->op != IR_LIST_LEN) {
        return false;
    }
    ir_val_t lref_v = len_in->unop.operand;
    if (lref_v >= fn->nvalues || defs[lref_v] == UINT32_MAX ||
        fn->insts.items[defs[lref_v]].op != IR_LOAD_SLOT) {
        return false;
    }
    uint32_t idx_slot = idx_ld->slot_op.slot;
    uint32_t list_slot = fn->insts.items[defs[lref_v]].slot_op.slot;
    if (idx_slot >= fn->slots.len || list_slot >= fn->slots.len) {
        return false;
    }
    /* Index must start at 0 on entry; list must be a known unmutated task-handle list. */
    if (f->st.slots[idx_slot].term == nullptr || strcmp(f->st.slots[idx_slot].term, "0") != 0 ||
        f->st.slots[list_slot].term == nullptr) {
        return false;
    }
    type_id_t lty = fn->slots.items[list_slot].type;
    if (!type_is_list(mod->types, lty)) {
        return false;
    }
    type_id_t elem = type_list_elem(mod->types, lty);
    uint32_t list_idx = smt_list_index(e->prog, elem);
    if (!type_is_task(mod->types, elem) || list_idx == UINT32_MAX ||
        f->st.len[list_idx].writers != nullptr || f->st.data[list_idx].writers != nullptr ||
        loop_overwrites_list_elem(e->prog, fn, body, elem)) {
        return false;
    }

    /* Check `list_slot` is never reassigned and `idx_slot` has one `+ 1` store in `body`. */
    uint32_t inc_block = UINT32_MAX;
    uint32_t inc_inst = UINT32_MAX;
    for (uint32_t b = 0; b < nb; b++) {
        if (!in_set(body, b)) {
            continue;
        }
        const ir_block_t *blk = &fn->blocks.items[b];
        for (uint32_t i = 0; i < blk->inst_count; i++) {
            uint32_t idx = blk->first_inst + i;
            const ir_inst_t *in = &fn->insts.items[idx];
            if ((in->op == IR_STORE_SLOT && in->slot_op.slot == list_slot) ||
                (in->op == IR_FIELD_SET && in->field_set.slot == list_slot) ||
                (in->op == IR_FIELD_SET && in->field_set.slot == idx_slot)) {
                return false;
            }
            if (in->op == IR_STORE_SLOT && in->slot_op.slot == idx_slot) {
                if (inc_inst != UINT32_MAX) {
                    return false;
                }
                ir_val_t nv = in->slot_op.val;
                if (nv >= fn->nvalues || defs[nv] == UINT32_MAX) {
                    return false;
                }
                const ir_inst_t *add = &fn->insts.items[defs[nv]];
                if (add->op != IR_BINOP || add->tok_op != TOK_PLUS) {
                    return false;
                }
                ir_val_t a = add->binop.lhs;
                ir_val_t c = add->binop.rhs;
                bool ok_add = false;
                for (int swap = 0; swap < 2 && !ok_add; swap++) {
                    ir_val_t lv = swap == 0 ? a : c;
                    ir_val_t rv = swap == 0 ? c : a;
                    if (lv < fn->nvalues && rv < fn->nvalues && defs[lv] != UINT32_MAX &&
                        defs[rv] != UINT32_MAX) {
                        const ir_inst_t *ld = &fn->insts.items[defs[lv]];
                        const ir_inst_t *ci = &fn->insts.items[defs[rv]];
                        if (ld->op == IR_LOAD_SLOT && ld->slot_op.slot == idx_slot &&
                            ci->op == IR_CONST_INT && ci->ival == 1) {
                            ok_add = true;
                        }
                    }
                }
                if (!ok_add) {
                    return false;
                }
                inc_block = b;
                inc_inst = idx;
            }
        }
    }
    if (inc_inst == UINT32_MAX) {
        return false;
    }
    /* `inc_block` must not be able to repeat within a single iteration (no inner loop). */
    bool *inc_vis = arena_alloc_zeroed(e->arena, (size_t)nb + 1);
    uint32_t *work = arena_alloc(e->arena, ((size_t)nb + 1) * sizeof *work);
    if (inc_vis == nullptr || work == nullptr) {
        return false;
    }
    uint32_t top = 0;
    {
        const ir_term_t *t = &fn->blocks.items[inc_block].term;
        uint32_t succs[2] = {
            (t->kind == IR_TERM_BR || t->kind == IR_TERM_COND_BR) ? t->target : UINT32_MAX,
            t->kind == IR_TERM_COND_BR ? t->else_bb : UINT32_MAX,
        };
        for (int si = 0; si < 2; si++) {
            uint32_t s = succs[si];
            if (s < nb && s != loop->header && in_set(body, s) && !inc_vis[s]) {
                inc_vis[s] = true;
                work[top++] = s;
            }
        }
    }
    while (top > 0) {
        uint32_t b = work[--top];
        if (b == inc_block) {
            return false;
        }
        const ir_term_t *t = &fn->blocks.items[b].term;
        uint32_t succs[2] = {
            (t->kind == IR_TERM_BR || t->kind == IR_TERM_COND_BR) ? t->target : UINT32_MAX,
            t->kind == IR_TERM_COND_BR ? t->else_bb : UINT32_MAX,
        };
        for (int si = 0; si < 2; si++) {
            uint32_t s = succs[si];
            if (s < nb && s != loop->header && in_set(body, s) && !inc_vis[s]) {
                inc_vis[s] = true;
                work[top++] = s;
            }
        }
    }

    /* Find `list.get(list_slot, idx_slot)` in `body_bb` before `inc_inst`. */
    const ir_block_t *bb = &fn->blocks.items[body_bb];
    uint32_t get_inst = UINT32_MAX;
    ir_val_t get_val = IR_VAL_NONE;
    for (uint32_t i = 0; i < bb->inst_count; i++) {
        uint32_t idx = bb->first_inst + i;
        if (idx == inc_inst) {
            break;
        }
        const ir_inst_t *in = &fn->insts.items[idx];
        if (in->op == IR_LIST_GET && in->binop.lhs < fn->nvalues && in->binop.rhs < fn->nvalues &&
            defs[in->binop.lhs] != UINT32_MAX && defs[in->binop.rhs] != UINT32_MAX) {
            const ir_inst_t *ld_l = &fn->insts.items[defs[in->binop.lhs]];
            const ir_inst_t *ld_i = &fn->insts.items[defs[in->binop.rhs]];
            if (ld_l->op == IR_LOAD_SLOT && ld_l->slot_op.slot == list_slot &&
                ld_i->op == IR_LOAD_SLOT && ld_i->slot_op.slot == idx_slot) {
                get_inst = idx;
                get_val = in->result;
                break;
            }
        }
    }
    if (get_inst == UINT32_MAX || get_val == IR_VAL_NONE) {
        return false;
    }
    uint32_t elem_slot = smt_single_def_slot(fn, body_bb, get_inst, get_val);

    /* Every path from `get_inst` to `loop->header` must join `get_val` / `elem_slot`. */
    memset(inc_vis, 0, (size_t)nb + 1);
    top = 0;
    bool first = true;
    uint32_t cur_b = body_bb;
    for (;;) {
        const ir_block_t *blk = &fn->blocks.items[cur_b];
        uint32_t from = first ? get_inst + 1 : blk->first_inst;
        uint32_t end = blk->first_inst + blk->inst_count;
        first = false;
        bool joined = false;
        for (uint32_t idx = from; idx < end; idx++) {
            const ir_inst_t *in = &fn->insts.items[idx];
            if (in->op == IR_JOIN &&
                smt_val_is_handle(fn, defs, in->unop.operand, get_val, elem_slot)) {
                joined = true;
                break;
            }
        }
        if (!joined) {
            const ir_term_t *t = &blk->term;
            uint32_t succs[2] = {
                (t->kind == IR_TERM_BR || t->kind == IR_TERM_COND_BR) ? t->target : UINT32_MAX,
                t->kind == IR_TERM_COND_BR ? t->else_bb : UINT32_MAX,
            };
            for (int si = 0; si < 2; si++) {
                uint32_t s = succs[si];
                if (s >= nb) {
                    continue;
                }
                if (s == loop->header) {
                    return false;
                }
                if (in_set(body, s) && !inc_vis[s]) {
                    inc_vis[s] = true;
                    work[top++] = s;
                }
            }
        }
        if (top == 0) {
            break;
        }
        cur_b = work[--top];
    }

    *out_list_idx = list_idx;
    *out_list_ref = f->st.slots[list_slot].term;
    *out_exit_bb = exit_bb;
    return true;
}

/* Forgets what loop `li` changes, then assumes its invariants. */
static void enter_loop(smt_frame_t *f, const cfg_t *cfg, uint32_t li) {
    smt_enc_t *e = f->e;
    const ir_fn_t *fn = f->fn;
    const ir_module_t *mod = e->prog->mod;
    const ir_loop_t *loop = &fn->loops.items[li];
    const uint64_t *body = &cfg->bodies[(size_t)li * cfg->words];
    size_t nslots = fn->slots.len;
    bool *named = arena_alloc_zeroed(e->arena, nslots + 1);
    bool *written = arena_alloc_zeroed(e->arena, nslots + 1);
    uint32_t *defs = smt_defs(e->arena, fn);
    if (named == nullptr || written == nullptr || defs == nullptr) {
        e->script->oom = true;
        return;
    }
    read_array_t reads = {0};
    for (size_t i = 0; i < loop->invariants.len; i++) {
        const ir_fn_t *pred = mod->clauses.items[loop->invariants.items[i]].pred;
        for (size_t k = 0; pred != nullptr && k < pred->insts.len; k++) {
            const ir_inst_t *in = &pred->insts.items[k];
            if (in->op == IR_LOAD_SLOT && in->slot_op.slot < nslots) {
                named[in->slot_op.slot] = true;
            }
        }
        if (pred != nullptr && !add_reads(e->arena, pred, &reads)) {
            e->script->oom = true;
            return;
        }
    }
    for (uint32_t b = 0; b < fn->blocks.len; b++) {
        const ir_block_t *blk = &fn->blocks.items[b];
        for (uint32_t i = 0; i < blk->inst_count && in_set(body, b); i++) {
            const ir_inst_t *in = &fn->insts.items[blk->first_inst + i];
            if (in->op == IR_STORE_SLOT) {
                written[in->slot_op.slot] = true;
            } else if (in->op == IR_FIELD_SET) {
                written[in->field_set.slot] = true;
            }
        }
    }

    smt_origin_t *org = loop_origins(f, defs, body, written);
    uint32_t *fdepths = smt_block_frame_depths(e->arena, fn);
    smt_write_array_t writes = {0};
    loop_spawn_array_t spawn_entries = {0};
    if (org == nullptr || fdepths == nullptr) {
        e->script->oom = true;
        return;
    }
    uint32_t header_fdepth = loop->header < fn->blocks.len ? fdepths[loop->header] : 0;
    size_t nfns = mod->fns.len;
    for (uint32_t b = 0; b < fn->blocks.len; b++) {
        if (!in_set(body, b)) {
            continue;
        }
        const ir_block_t *blk = &fn->blocks.items[b];
        uint32_t fd = fdepths[b];
        for (uint32_t i = 0; i < blk->inst_count; i++) {
            uint32_t idx = blk->first_inst + i;
            const ir_inst_t *in = &fn->insts.items[idx];
            if (in->op == IR_JOIN_FRAME_ENTER) {
                fd++;
            } else if (in->op == IR_JOIN_FRAME_EXIT && fd > 0) {
                fd--;
            }
            if (!smt_inst_writes(e->prog, fn, defs, org, in, &writes)) {
                e->script->oom = true;
                return;
            }
            if (fd <= header_fdepth) {
                loop_spawn_entry_t ent = {.kind = LOOP_OWNER_NONE, .slot = UINT32_MAX};
                if (in->op == IR_SPAWN && in->spawn.target < nfns &&
                    smt_spawn_escapes(e->arena, fn, defs, body, loop->header, b, idx)) {
                    if (!smt_map_writes_through_args(e->arena, fn, defs, org, in->spawn.arg_start,
                                                     in->spawn.arg_count,
                                                     &e->prog->fx[in->spawn.target].writes,
                                                     &ent.writes)) {
                        e->script->oom = true;
                        return;
                    }
                    if (ent.writes.len > 0) {
                        ent.kind = loop_handle_owner(f, defs, written, body, loop->header, b, idx,
                                                     &ent.slot);
                    }
                } else if (in->op == IR_CALL && in->call.target < nfns) {
                    if (!smt_map_writes_through_args(e->arena, fn, defs, org, in->call.arg_start,
                                                     in->call.arg_count,
                                                     &e->prog->fx[in->call.target].spawn_writes,
                                                     &ent.writes)) {
                        e->script->oom = true;
                        return;
                    }
                    if (ent.writes.len > 0 && e->prog->fx[in->call.target].returns_only_spawn &&
                        in->result != IR_VAL_NONE) {
                        ent.kind = loop_handle_owner(f, defs, written, body, loop->header, b, idx,
                                                     &ent.slot);
                    }
                } else if (in->op == IR_CALL_INDIRECT) {
                    for (uint32_t l = 0; l < e->prog->nlists; l++) {
                        smt_write_t w = {.elem = e->prog->lists[l], .len = true, .any = true};
                        if (!smt_add_write(e->arena, &ent.writes, w)) {
                            e->script->oom = true;
                            return;
                        }
                    }
                    for (uint32_t m = 0; m < e->prog->nmaps; m++) {
                        smt_write_t w = {
                            .elem = e->prog->maps[m], .is_map = true, .len = true, .any = true};
                        if (!smt_add_write(e->arena, &ent.writes, w)) {
                            e->script->oom = true;
                            return;
                        }
                    }
                }
                if (ent.writes.len > 0 && !array_push(e->arena, &spawn_entries, ent)) {
                    e->script->oom = true;
                    return;
                }
            }
        }
    }

    const char *entered = spawn_entries.len > 0 ? loop_entry_cond(f, loop, body) : "true";
    for (uint32_t l = 0; l < e->prog->nlists; l++) {
        if (loop_overwrites_list_elem(e->prog, fn, body, e->prog->lists[l])) {
            smt_detach_owner_list(e, &f->st, l, nullptr);
        }
    }
    const char *why = "depends on a value a loop changes, which no invariant describes";
    for (size_t k = 0; k < writes.len; k++) {
        const smt_write_t *w = &writes.items[k];
        if (w->is_map) {
            uint32_t mi = smt_map_index(e->prog, w->elem);
            if (mi == UINT32_MAX) {
                continue;
            }
            const char *ref = w->any ? nullptr : ref_at(f, w);
            bool len_known = ref != nullptr && is_read(&reads, w, false);
            bool elems_known = ref != nullptr && is_read(&reads, w, true);
            smt_forget_map_ref(f, mi, ref, nullptr);
            if (!len_known) {
                smt_taint(e, &f->st.mlen[mi], ref, why);
            }
            if (!elems_known) {
                smt_taint(e, &f->st.mhas[mi], ref, why);
                smt_taint(e, &f->st.mval[mi], ref, why);
            }
            smt_invalidate_map_tasks(f, mi, ref,
                                     "depends on a map concurrently written while a task runs");
            continue;
        }
        uint32_t list = smt_list_index(e->prog, w->elem);
        if (list == UINT32_MAX) {
            continue;
        }
        const char *ref = w->any ? nullptr : ref_at(f, w);
        /* An invariant says of a list only what it reads of it. */
        bool len_known = ref != nullptr && is_read(&reads, w, false);
        bool elems_known = ref != nullptr && is_read(&reads, w, true);
        const char *sort = smt_sort(e, w->elem);
        if (w->len) {
            const char *old = smt_len_term(e, &f->st, list);
            if (ref == nullptr) {
                const char *fresh = smt_fresh(e, "heap");
                smt_sb_printf(&e->body, "(declare-const %s (Array Int Int))\n", fresh);
                f->st.len[list].term = fresh;
            } else {
                const char *n = smt_declare(e, TYPE_I64);
                smt_assume(e, f->pc,
                           smt_fmt(e->arena, "(and (<= 0 %s) (<= %s 4611686018427387904))",
                                   n, n));
                f->st.len[list].term = smt_define(
                    e, "(Array Int Int)",
                    smt_fmt(e->arena, "(store %s %s %s)", old, ref, n));
            }
            smt_taint(e, &f->st.len[list], ref, len_known ? nullptr : why);
        }
        const char *old = smt_data_term(e, &f->st, list);
        const char *fresh = smt_fresh(e, "heap");
        if (ref == nullptr) {
            smt_sb_printf(&e->body, "(declare-const %s (Array Int (Array Int %s)))\n", fresh,
                          sort);
            f->st.data[list].term = fresh;
        } else {
            smt_sb_printf(&e->body, "(declare-const %s (Array Int %s))\n", fresh, sort);
            f->st.data[list].term = smt_define(
                e, smt_fmt(e->arena, "(Array Int (Array Int %s))", sort),
                smt_fmt(e->arena, "(store %s %s %s)", old, ref, fresh));
        }
        smt_taint(e, &f->st.data[list], ref, elems_known ? nullptr : why);
        smt_invalidate_tasks(f, list, ref,
                             "depends on a list concurrently written while a task runs");
    }

    const char **pre_slots = arena_alloc_zeroed(e->arena, (nslots + 1) * sizeof *pre_slots);
    if (pre_slots == nullptr) {
        e->script->oom = true;
        return;
    }
    for (uint32_t s = 0; s < nslots; s++) {
        pre_slots[s] = f->st.slots[s].term;
    }

    smt_sym_t entry = {0};
    if (loop->counter < nslots) {
        entry = f->st.slots[loop->counter];
    }
    for (uint32_t s = 0; s < nslots; s++) {
        type_id_t type = fn->slots.items[s].type;
        if (!written[s] || type == TYPE_NONE) {
            continue;
        }
        const char *term = smt_declare(e, type);
        const char *lossy = smt_facts(e, &f->st, term, type, SMT_FACT_INVARIANTS, f->pc);
        f->st.doubt = f->st.doubt != nullptr ? f->st.doubt : lossy;
        /* A variable that holds lists may now hold others: naming it is not
         * enough, an invariant must say what is in them. */
        bool described = named[s];
        if (smt_type_has_heap(mod, type)) {
            described = false;
            for (size_t i = 0; i < reads.len; i++) {
                described = described || (reads.items[i].at.root == s && reads.items[i].elems);
            }
        }
        f->st.slots[s] = (smt_sym_t){
            .term = term,
            .doubt = described || s == loop->counter ? nullptr : why,
        };
    }

    /*
     * Tasks spawned inside the loop that outlive an iteration stay live writers
     * after it. Slot-owned writers tie to the post-loop slot handle (guarded by
     * `overwritten`), list-owned writers record their owning handle list ref,
     * and unowned writers remain anonymous until the enclosing join frame exits.
     */
    uint32_t loop_frame_uid =
        f->st.join_frames != nullptr ? f->st.join_frames->uid : UINT32_MAX;
    const char *sw_active = smt_and(e, f->pc, entered);
    const char *sw_why = "depends on a list concurrently written by a task";
    uint32_t *slot_task_idx = arena_alloc(e->arena, (nslots + 1) * sizeof *slot_task_idx);
    const char **slot_active = arena_alloc_zeroed(e->arena, (nslots + 1) * sizeof *slot_active);
    if (slot_task_idx == nullptr || slot_active == nullptr) {
        e->script->oom = true;
        return;
    }
    for (uint32_t s = 0; s < nslots; s++) {
        slot_task_idx[s] = UINT32_MAX;
    }
    for (size_t ei = 0; ei < spawn_entries.len; ei++) {
        const loop_spawn_entry_t *ent = &spawn_entries.items[ei];
        uint32_t task_idx = UINT32_MAX;
        uint32_t owner_list_idx = UINT32_MAX;
        const char *owner_list = nullptr;
        const char *active = sw_active;
        if (ent->kind == LOOP_OWNER_SLOT && ent->slot < nslots &&
            f->st.slots[ent->slot].term != nullptr) {
            uint32_t s = ent->slot;
            if (slot_task_idx[s] == UINT32_MAX) {
                const char *h_loop = f->st.slots[s].term;
                const char *h_before = pre_slots[s];
                const char *overwritten = smt_declare(e, TYPE_BOOL);
                if (strcmp(entered, "true") != 0) {
                    smt_assume(e, f->pc,
                               smt_fmt(e->arena, "(=> (not %s) (not %s))", entered, overwritten));
                }
                if (h_before != nullptr) {
                    smt_assume(e, f->pc,
                               smt_fmt(e->arena, "(=> (not %s) (= %s %s))", overwritten, h_loop,
                                       h_before));
                    narrow_overwritten_writers(e, &f->st, h_before, overwritten);
                }
                uint32_t tidx = (uint32_t)e->tasks.len;
                smt_task_rec_t rec = {
                    .handle_term = h_loop,
                    .target_id = UINT32_MAX,
                    .frame_id = loop_frame_uid,
                    .is_symbolic = true,
                };
                if (!array_push(e->arena, &e->tasks, rec)) {
                    e->script->oom = true;
                    return;
                }
                slot_task_idx[s] = tidx;
                slot_active[s] = smt_and(e, f->pc, overwritten);
            }
            task_idx = slot_task_idx[s];
            active = slot_active[s];
        } else if (ent->kind == LOOP_OWNER_LIST && ent->slot < nslots &&
                   f->st.slots[ent->slot].term != nullptr) {
            type_id_t elem = type_list_elem(mod->types, fn->slots.items[ent->slot].type);
            owner_list_idx = smt_list_index(e->prog, elem);
            owner_list = f->st.slots[ent->slot].term;
        }
        for (size_t k = 0; k < ent->writes.len; k++) {
            const smt_write_t *w = &ent->writes.items[k];
            const char *ref = w->any ? nullptr : ref_at(f, w);
            if (w->is_map) {
                uint32_t mi = smt_map_index(e->prog, w->elem);
                if (mi == UINT32_MAX) {
                    continue;
                }
                const char *mwhy = "depends on a map concurrently written by a task";
                smt_add_writer_owned(e, &f->st.mlen[mi], task_idx, loop_frame_uid, owner_list_idx,
                                     owner_list, ref, active, mwhy);
                smt_add_writer_owned(e, &f->st.mhas[mi], task_idx, loop_frame_uid, owner_list_idx,
                                     owner_list, ref, active, mwhy);
                smt_add_writer_owned(e, &f->st.mval[mi], task_idx, loop_frame_uid, owner_list_idx,
                                     owner_list, ref, active, mwhy);
                continue;
            }
            uint32_t list = smt_list_index(e->prog, w->elem);
            if (list == UINT32_MAX) {
                continue;
            }
            if (w->len) {
                smt_add_writer_owned(e, &f->st.len[list], task_idx, loop_frame_uid, owner_list_idx,
                                     owner_list, ref, active, sw_why);
            }
            smt_add_writer_owned(e, &f->st.data[list], task_idx, loop_frame_uid, owner_list_idx,
                                 owner_list, ref, active, sw_why);
        }
    }
    /* A for-in counter only counts up, to the range's end. */
    if (loop->counter < nslots && entry.term != nullptr) {
        const char *c = f->st.slots[loop->counter].term;
        smt_assume(e, f->pc, smt_fmt(e->arena, "(>= %s %s)", c, entry.term));
        if (loop->end < nslots && f->st.slots[loop->end].term != nullptr) {
            smt_assume(e, f->pc, smt_fmt(e->arena, "(<= %s %s)", c,
                                         f->st.slots[loop->end].term));
        }
        f->st.slots[loop->counter].doubt = entry.doubt;
    }
    smt_state_t clean;
    if (!smt_state_clean(e, &clean, &f->st)) {
        return;
    }
    for (size_t i = 0; i < loop->invariants.len; i++) {
        smt_sym_t v =
            smt_eval_clause(e, loop->invariants.items[i], &clean, nullptr, nullptr);
        smt_assume(e, f->pc, v.term);
        f->st.doubt = f->st.doubt != nullptr ? f->st.doubt : v.doubt;
    }
}

/* ---- Obligations ---- */

static void push_watch(smt_enc_t *e, smt_watch_array_t *out, smt_watch_t w) {
    if (!array_push(e->arena, out, w)) {
        e->script->oom = true;
    }
}

/* The parts of the value `term` worth reporting, as `label`. */
static void watch_value(smt_enc_t *e, const smt_state_t *st, const char *label,
                        const char *term, type_id_t type, uint32_t depth,
                        smt_watch_array_t *out) {
    const ir_module_t *mod = e->prog->mod;
    if (out->len >= MAX_WATCHES) {
        return;
    }
    smt_watch_t w = {.label = label, .term = term, .len_at = UINT32_MAX};
    if (type_is_int(type)) {
        w.show = SMT_SHOW_INT;
        push_watch(e, out, w);
    } else if (type == TYPE_BOOL) {
        w.show = SMT_SHOW_BOOL;
        push_watch(e, out, w);
    } else if (type == TYPE_STR) {
        w.show = SMT_SHOW_STR;
        push_watch(e, out, w);
    } else if (type_is_tuple(mod->types, type) && depth < 2) {
        const tuple_sig_t *ts = type_tuple_sig(mod->types, type);
        for (uint32_t i = 0; ts != nullptr && i < ts->nelems; i++) {
            watch_value(e, st, smt_fmt(e->arena, "%s.%" PRIu32, label, i),
                        smt_fmt(e->arena, "(%s %s)", smt_tuple_field(e, type, i), term),
                        ts->elems[i], depth + 1, out);
        }
    } else if (type_is_map(mod->types, type) && depth < 2) {
        uint32_t mi = smt_map_index(e->prog, type);
        if (mi == UINT32_MAX) {
            return;
        }
        w.label = smt_fmt(e->arena, "%s.len", label);
        w.term = smt_fmt(e->arena, "(select %s %s)", smt_mlen_term(e, st, mi), term);
        w.show = SMT_SHOW_LEN;
        push_watch(e, out, w);
    } else if (type_is_shape(mod->types, type) && depth < 2) {
        shape_id_t sid = type_shape_id(mod->types, type);
        const shape_info_t *shape = &mod->shapes->items[sid];
        for (size_t i = 0; i < shape->members.len; i++) {
            const shape_member_t *m = &shape->members.items[i];
            if (m->kind != MEMBER_FIELD) {
                continue;
            }
            watch_value(e, st,
                        smt_fmt(e->arena, "%s.%.*s", label, STR_ARG(m->name)),
                        smt_fmt(e->arena, "(%s %s)",
                                smt_field_name(e, sid, m->field_index), term),
                        ir_field_type(mod, sid, m->field_index), depth + 1, out);
        }
    } else if (type_is_list(mod->types, type) && depth < 2) {
        type_id_t elem = type_list_elem(mod->types, type);
        uint32_t list = smt_list_index(e->prog, elem);
        if (list == UINT32_MAX) {
            return;
        }
        uint32_t len_at = (uint32_t)out->len;
        w.label = smt_fmt(e->arena, "%s.len", label);
        w.term = smt_fmt(e->arena, "(select %s %s)", smt_len_term(e, st, list), term);
        w.show = SMT_SHOW_LEN;
        push_watch(e, out, w);
        for (uint32_t k = 0; k < 3; k++) {
            size_t before = out->len;
            if (!type_is_int(elem) && elem != TYPE_BOOL && elem != TYPE_STR) {
                break;
            }
            watch_value(e, st, smt_fmt(e->arena, "%s[%" PRIu32 "]", label, k),
                        smt_fmt(e->arena, "(select (select %s %s) %" PRIu32 ")",
                                smt_data_term(e, st, list), term, k),
                        elem, depth + 1, out);
            if (out->len > before) {
                out->items[before].len_at = len_at;
                out->items[before].index = k;
            }
        }
    }
}

void smt_oblige(smt_frame_t *f, smt_site_kind_t site_kind, uint32_t clause, const char *what,
                const char *broken, const char *note, const char *goal, const char *doubt,
                const char *unsupported) {
    smt_enc_t *e = f->e;
    const smt_frame_t *top = e->top;
    smt_obligation_t ob = {
        .what = what,
        .broken = broken,
        .note = note,
        .pos = e->body.len,
        .pc = f->pc,
        .goal = goal,
        .doubt = doubt != nullptr        ? doubt
                 : f->pc_doubt != nullptr ? f->pc_doubt
                                          : f->st.doubt,
        .apart = e->apart,
        .unsupported = unsupported,
        .site =
            {
                .kind = site_kind,
                .top_inst = top != nullptr ? top->cur_inst : f->cur_inst,
                .fn_id = f->fn->id,
                .inst = f->cur_inst,
                .clause = clause,
            },
    };
    for (uint32_t s = 0; top != nullptr && unsupported == nullptr && s < top->st.nslots; s++) {
        const ir_slot_t *slot = &top->fn->slots.items[s];
        if (top->st.slots[s].term == nullptr || (slot->name.len == 0 && !slot->is_receiver)) {
            continue;
        }
        const char *label = slot->is_receiver
                                ? ""
                                : smt_fmt(e->arena, "%.*s", STR_ARG(slot->name));
        watch_value(e, &f->st, label, top->st.slots[s].term, slot->type, 0, &ob.watch);
    }
    if (!array_push(e->arena, &e->script->obligations, ob)) {
        e->script->oom = true;
    }
    if (unsupported == nullptr && site_kind != SMT_SITE_NONE) {
        smt_assume(e, f->pc, goal);
    }
}

/* ---- The walk ---- */

bool smt_walk(smt_enc_t *e, const ir_fn_t *fn, smt_mode_t mode, const smt_state_t *entry,
              const char *pc, const char *pc_doubt, smt_returned_t *out) {
    if (e->depth >= MAX_DEPTH) {
        return false;
    }
    cfg_t cfg;
    if (!build_cfg(e, fn, &cfg)) {
        return false;
    }
    uint32_t n = cfg.n;
    uint32_t nslots = (uint32_t)fn->slots.len;
    smt_frame_t f = {
        .e = e,
        .fn = fn,
        .mode = mode,
        .vals = arena_alloc_zeroed(e->arena, ((size_t)fn->nvalues + 1) * sizeof(smt_sym_t)),
        .bodies = cfg.bodies,
        .words = cfg.words,
    };
    smt_state_t *exits = arena_alloc_zeroed(e->arena, ((size_t)n + 1) * sizeof *exits);
    smt_state_t *join_exits = arena_alloc_zeroed(e->arena, ((size_t)n + 1) * sizeof *join_exits);
    uint32_t *join_exit_bb = arena_alloc(e->arena, ((size_t)n + 1) * sizeof *join_exit_bb);
    const char **pcs = arena_alloc_zeroed(e->arena, ((size_t)n + 1) * sizeof *pcs);
    const char **doubts = arena_alloc_zeroed(e->arena, ((size_t)n + 1) * sizeof *doubts);
    const char **conds = arena_alloc_zeroed(e->arena, ((size_t)n + 1) * sizeof *conds);
    const char **cond_doubts =
        arena_alloc_zeroed(e->arena, ((size_t)n + 1) * sizeof *cond_doubts);
    edge_t *edges = arena_alloc(e->arena, (2 * (size_t)n + 2) * sizeof *edges);
    edge_t *returns = arena_alloc(e->arena, ((size_t)n + 1) * sizeof *returns);
    const char **rets = arena_alloc(e->arena, ((size_t)n + 1) * sizeof *rets);
    if (f.vals == nullptr || exits == nullptr || join_exits == nullptr ||
        join_exit_bb == nullptr || pcs == nullptr || doubts == nullptr || conds == nullptr ||
        cond_doubts == nullptr || edges == nullptr || returns == nullptr || rets == nullptr) {
        e->script->oom = true;
        return false;
    }
    for (uint32_t i = 0; i < n; i++) {
        join_exit_bb[i] = UINT32_MAX;
    }
    uint32_t nreturns = 0;
    const char *ret_doubt = nullptr;
    const smt_frame_t *outer_top = e->top;
    if (mode == SMT_WALK_CHECK) {
        e->top = &f;
    }
    e->depth++;

    for (uint32_t k = 0; k < cfg.nrpo && !e->script->oom; k++) {
        uint32_t b = cfg.rpo[k];
        uint32_t nedges = 0;
        for (uint32_t p = 0; p < n; p++) {
            for (uint32_t i = 0; i < 2; i++) {
                if (cfg.succ[2 * p + i] != b || cfg.back[2 * p + i] || pcs[p] == nullptr) {
                    continue;
                }
                const ir_term_t *term = &fn->blocks.items[p].term;
                const char *cond = pcs[p];
                const char *why = doubts[p];
                if (term->kind == IR_TERM_COND_BR && term->target != term->else_bb) {
                    const char *taken = i == 0
                                            ? conds[p]
                                            : smt_fmt(e->arena, "(not %s)", conds[p]);
                    cond = smt_define(e, "Bool", smt_and(e, pcs[p], taken));
                    why = why != nullptr ? why : cond_doubts[p];
                }
                const smt_state_t *edge_st = join_exit_bb[p] == b ? &join_exits[p] : &exits[p];
                edges[nedges++] = (edge_t){.cond = cond, .doubt = why, .st = edge_st};
            }
        }
        if (b == 0) {
            if (!smt_state_copy(e, &f.st, entry, nslots)) {
                break;
            }
            f.pc = pc;
            f.pc_doubt = pc_doubt;
        } else if (nedges == 0) {
            continue;
        } else {
            f.pc = edges[0].cond;
            if (nedges > 1) {
                smt_sb_t any = {.arena = e->arena};
                smt_sb_add(&any, "(or");
                for (uint32_t i = 0; i < nedges; i++) {
                    smt_sb_printf(&any, " %s", edges[i].cond);
                }
                smt_sb_add(&any, ")");
                f.pc = smt_define(e, "Bool", any.data);
            }
            if (!merge_states(e, fn, edges, nedges, nslots, &f.st)) {
                break;
            }
            const char *why = path_doubt(&cfg, b, cond_doubts, doubts);
            f.pc_doubt = why != nullptr ? why : pc_doubt;
        }
        f.block = b;
        uint32_t jlist_idx = UINT32_MAX;
        const char *jlist_ref = nullptr;
        uint32_t jexit_bb = UINT32_MAX;
        for (uint32_t li = 0; li < fn->loops.len; li++) {
            if (fn->loops.items[li].header == b && cfg.repeats[li]) {
                if (jlist_ref == nullptr) {
                    loop_joins_all_list(&f, &cfg, li, &jlist_idx, &jlist_ref, &jexit_bb);
                }
                enter_loop(&f, &cfg, li);
            }
        }

        const ir_block_t *blk = &fn->blocks.items[b];
        for (uint32_t i = 0; i < blk->inst_count && !e->script->oom; i++) {
            f.cur_inst = blk->first_inst + i;
            smt_exec(&f, &fn->insts.items[f.cur_inst]);
        }
        pcs[b] = f.pc;
        doubts[b] = f.pc_doubt;
        exits[b] = f.st;
        if (jlist_ref != nullptr && jexit_bb < n && !e->script->oom) {
            smt_frame_t exit_f = f;
            if (smt_state_copy(e, &exit_f.st, &f.st, nslots)) {
                clear_list_owned_writers(&exit_f, jlist_idx, jlist_ref);
                join_exits[b] = exit_f.st;
                join_exit_bb[b] = jexit_bb;
            }
        }
        if (blk->term.kind == IR_TERM_COND_BR && blk->term.cond < fn->nvalues) {
            conds[b] = f.vals[blk->term.cond].term;
            cond_doubts[b] = f.vals[blk->term.cond].doubt;
        } else if (blk->term.kind == IR_TERM_RET) {
            smt_sym_t ret = {0};
            if (blk->term.ret_val < fn->nvalues) {
                ret = f.vals[blk->term.ret_val];
            }
            rets[nreturns] = ret.term;
            ret_doubt = ret_doubt != nullptr ? ret_doubt
                        : ret.doubt != nullptr ? ret.doubt
                                               : f.pc_doubt;
            returns[nreturns++] = (edge_t){.cond = f.pc, .doubt = f.pc_doubt,
                                           .st = &exits[b]};
        }
    }

    *out = (smt_returned_t){.returns = nreturns > 0};
    bool ok = !e->script->oom;
    if (ok && nreturns > 0) {
        /* Only the heap outlives the call. */
        ok = merge_states(e, fn, returns, nreturns, 0, &out->state);
        if (ok && fn->return_type != TYPE_UNIT) {
            out->ret.term =
                choose(e, smt_sort(e, fn->return_type), returns, nreturns, rets);
            out->ret.doubt = ret_doubt;
        }
    }
    e->depth--;
    e->top = outer_top;
    return ok;
}

/* ---- Programs and scripts ---- */

/* `name` as part of a symbol. */
static const char *symbol_of(arena_t *arena, str_t name) {
    char *buf = arena_alloc(arena, name.len + 1);
    if (buf == nullptr) {
        return "";
    }
    for (size_t i = 0; i < name.len; i++) {
        char ch = name.ptr[i];
        bool plain = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                     (ch >= '0' && ch <= '9') || ch == '_';
        buf[i] = plain ? ch : '_';
    }
    buf[name.len] = '\0';
    return buf;
}

smt_program_t *smt_program_new(arena_t *arena, const ir_module_t *mod,
                               const char *(*source_line)(void *ctx, node_id_t node),
                               void *ctx) {
    smt_program_t *prog = arena_new(arena, smt_program_t);
    if (prog == nullptr) {
        return nullptr;
    }
    prog->arena = arena;
    prog->mod = mod;
    prog->source_line = source_line;
    prog->source_ctx = ctx;
    size_t nfns = mod->fns.len;
    size_t nshapes = mod->shapes != nullptr ? mod->shapes->len : 0;
    size_t ntypes = mod->types->types.len;
    prog->fx = arena_alloc_zeroed(arena, (nfns + 1) * sizeof *prog->fx);
    prog->is_invariant = arena_alloc_zeroed(arena, nfns + 1);
    prog->shapes = arena_alloc_zeroed(arena, (nshapes + 1) * sizeof *prog->shapes);
    prog->lists = arena_alloc_zeroed(arena, (ntypes + 1) * sizeof *prog->lists);
    prog->maps = arena_alloc_zeroed(arena, (ntypes + 1) * sizeof *prog->maps);
    if (prog->fx == nullptr || prog->is_invariant == nullptr || prog->shapes == nullptr ||
        prog->lists == nullptr || prog->maps == nullptr) {
        return nullptr;
    }
    for (size_t i = 0; i < mod->clauses.len; i++) {
        const ir_clause_t *c = &mod->clauses.items[i];
        if (c->kind == IR_CLAUSE_SHAPE && c->method < nfns) {
            prog->is_invariant[c->method] = true;
        }
    }
    for (size_t s = 0; s < nshapes; s++) {
        const char *name =
            smt_fmt(arena, "S.%s", symbol_of(arena, mod->shapes->items[s].name));
        for (size_t p = 0; p < s; p++) {
            if (strcmp(prog->shapes[p], name) == 0) {
                name = smt_fmt(arena, "%s.%zu", name, s);
                break;
            }
        }
        prog->shapes[s] = name;
    }
    for (type_id_t t = 0; t < ntypes; t++) {
        if (type_is_list(mod->types, t)) {
            prog->lists[prog->nlists++] = type_list_elem(mod->types, t);
        } else if (type_is_map(mod->types, t)) {
            prog->maps[prog->nmaps++] = t;
        }
    }
    return smt_analyze_effects(prog) ? prog : nullptr;
}

/* The constant for parameter or capture slot `slot`. */
static const char *entry_constant(smt_enc_t *e, const ir_fn_t *fn, uint32_t slot,
                                  const char *prefix) {
    const ir_slot_t *s = &fn->slots.items[slot];
    const char *sort = smt_sort(e, s->type);
    const char *name =
        s->is_receiver || s->name.len == 0
            ? smt_fmt(e->arena, "%s%" PRIu32 ".self", prefix, slot)
            : smt_fmt(e->arena, "%s.%s", prefix, symbol_of(e->arena, s->name));
    smt_sb_printf(&e->body, "(declare-const %s %s)\n", name, sort);
    return name;
}

smt_script_t *smt_encode_function(smt_program_t *prog, uint32_t id) {
    arena_t *arena = prog->arena;
    const ir_module_t *mod = prog->mod;
    smt_script_t *script = arena_new(arena, smt_script_t);
    smt_enc_t *e = arena_new(arena, smt_enc_t);
    if (script == nullptr || e == nullptr || id >= mod->fns.len) {
        return nullptr;
    }
    e->prog = prog;
    e->arena = arena;
    e->prelude.arena = arena;
    e->body.arena = arena;
    e->script = script;
    size_t ntypes = mod->types->types.len;
    e->sorts = arena_alloc_zeroed(arena, (ntypes + 1) * sizeof *e->sorts);
    e->len0 = arena_alloc_zeroed(arena, ((size_t)prog->nlists + 1) * sizeof *e->len0);
    e->data0 = arena_alloc_zeroed(arena, ((size_t)prog->nlists + 1) * sizeof *e->data0);
    e->mlen0 = arena_alloc_zeroed(arena, ((size_t)prog->nmaps + 1) * sizeof *e->mlen0);
    e->mhas0 = arena_alloc_zeroed(arena, ((size_t)prog->nmaps + 1) * sizeof *e->mhas0);
    e->mval0 = arena_alloc_zeroed(arena, ((size_t)prog->nmaps + 1) * sizeof *e->mval0);
    const ir_fn_t *fn = &mod->fns.items[id];
    script->fn_id = id;
    script->params = arena_alloc_zeroed(arena, ((size_t)fn->nparams + 1) * sizeof *script->params);
    script->captures =
        arena_alloc_zeroed(arena, ((size_t)fn->ncaptures + 1) * sizeof *script->captures);
    script->len0 = e->len0;
    script->data0 = e->data0;
    script->mlen0 = e->mlen0;
    script->mhas0 = e->mhas0;
    script->mval0 = e->mval0;
    script->sorts = e->sorts;
    smt_state_t entry;
    map_init(&e->ufuns, arena);
    map_init(&e->entries, arena);
    if (e->sorts == nullptr || e->len0 == nullptr || e->data0 == nullptr ||
        e->mlen0 == nullptr || e->mhas0 == nullptr || e->mval0 == nullptr ||
        script->params == nullptr || script->captures == nullptr ||
        !smt_state_init(e, &entry, (uint32_t)fn->slots.len)) {
        return nullptr;
    }
    /* What the caller passed, then what the closure captured. */
    for (uint32_t i = 0; i < fn->nparams + fn->ncaptures; i++) {
        bool param = i < fn->nparams;
        uint32_t slot = param ? fn->params[i] : fn->captures[i - fn->nparams];
        const char *name = entry_constant(e, fn, slot, param ? "arg" : "cap");
        if (param) {
            script->params[i] = name;
        } else {
            script->captures[i - fn->nparams] = name;
        }
        entry.slots[slot].term = name;
        /* No clause may name a capture, so none says what it holds. */
        entry.slots[slot].doubt =
            param ? nullptr : "depends on a captured value, which no contract can describe";
        if (!map_put(&e->entries, (str_t){.ptr = name, .len = strlen(name)}, e)) {
            return nullptr;
        }
        type_id_t slot_type = fn->slots.items[slot].type;
        if (param && smt_type_has_heap(mod, slot_type)) {
            smt_own_t own = {.kind = SMT_OWN_PARAM, .term = name, .type = slot_type};
            if (!array_push(arena, &e->own, own)) {
                return nullptr;
            }
        }
        uint32_t flags =
            SMT_FACT_PARAM | (param ? SMT_FACT_ALL_INVARIANTS : SMT_FACT_INVARIANTS);
        const char *lossy =
            smt_facts(e, &entry, name, slot_type, flags, "true");
        entry.doubt = entry.doubt != nullptr ? entry.doubt : lossy;
    }

    smt_returned_t result;
    bool walked = smt_walk(e, fn, SMT_WALK_CHECK, &entry, "true", nullptr, &result);
    bool bare = fn->preconds.len == 0 && fn->ok_posts.len == 0 && fn->err_posts.len == 0;
    const char *unsupported = nullptr;
    if (!walked) {
        unsupported = "its control flow is not supported";
    } else if (prog->fx[id].recursive && bare) {
        unsupported = "recursion without a contract is not supported";
    }
    if (unsupported != nullptr) {
        const char *what = fn->node != NODE_NONE ? prog->source_line(prog->source_ctx, fn->node)
                                                 : "the file";
        smt_obligation_t ob = {.what = what, .broken = what, .pos = e->body.len, .pc = "true",
                               .goal = "false", .unsupported = unsupported};
        if (!array_push(arena, &script->obligations, ob)) {
            return nullptr;
        }
    }
    script->prelude = e->prelude.len > 0 ? e->prelude.data : "";
    script->prelude_len = e->prelude.len;
    script->body = e->body.len > 0 ? e->body.data : "";
    script->body_len = e->body.len;
    script->oom = script->oom || e->prelude.oom || e->body.oom;
    return script->oom ? nullptr : script;
}

static const char *const SCRIPT_HEAD = "(set-option :produce-models true)\n"
                                       "(set-logic ALL)\n";

const char *smt_obligation_script(arena_t *arena, const smt_script_t *script, size_t index,
                                  bool apart, size_t *len) {
    const smt_obligation_t *ob = &script->obligations.items[index];
    smt_sb_t sb = {.arena = arena};
    smt_sb_add(&sb, "(reset)\n");
    smt_sb_add(&sb, SCRIPT_HEAD);
    smt_sb_addn(&sb, script->prelude, script->prelude_len);
    smt_sb_addn(&sb, script->body, ob->pos);
    if (apart && ob->apart != nullptr) {
        smt_sb_printf(&sb, "(assert %s)\n", ob->apart);
    }
    for (size_t i = 0; i < ob->watch.len; i++) {
        const smt_watch_t *w = &ob->watch.items[i];
        const char *sort = w->show == SMT_SHOW_BOOL  ? "Bool"
                           : w->show == SMT_SHOW_STR ? "String"
                                                     : "Int";
        smt_sb_printf(&sb, "(declare-const cex.%zu %s)\n(assert (= cex.%zu %s))\n", i, sort,
                      i, w->term);
    }
    smt_sb_printf(&sb, "(assert %s)\n(assert (not %s))\n(check-sat)\n(get-model)\n", ob->pc,
                  ob->goal);
    *len = sb.len;
    return sb.oom ? nullptr : sb.data;
}

const char *smt_full_script(arena_t *arena, const smt_script_t *script, size_t *len) {
    smt_sb_t sb = {.arena = arena};
    smt_sb_add(&sb, SCRIPT_HEAD);
    smt_sb_addn(&sb, script->prelude, script->prelude_len);
    size_t at = 0;
    for (size_t i = 0; i < script->obligations.len; i++) {
        const smt_obligation_t *ob = &script->obligations.items[i];
        smt_sb_addn(&sb, script->body + at, ob->pos - at);
        at = ob->pos;
        smt_sb_printf(&sb, "; %s%s%s\n", ob->what, ob->note != nullptr ? ", " : "",
                      ob->note != nullptr ? ob->note : "");
        if (ob->unsupported != nullptr) {
            smt_sb_printf(&sb, "; unsupported: %s\n", ob->unsupported);
            continue;
        }
        if (ob->apart != nullptr) {
            smt_sb_printf(&sb, "; if sat, asked again with (assert %s)\n", ob->apart);
        }
        smt_sb_printf(&sb,
                      "(push 1)\n(assert %s)\n(assert (not %s))\n(check-sat)\n(pop 1)\n",
                      ob->pc, ob->goal);
    }
    smt_sb_addn(&sb, script->body + at, script->body_len - at);
    *len = sb.len;
    return sb.oom ? nullptr : sb.data;
}
