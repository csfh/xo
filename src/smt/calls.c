/*
 * smt/calls.c - Calls, contract clauses, and what is known of a value.
 *
 * A call is modular. The callee's preconditions are obligations, so are the
 * invariants of the arguments it will assume, and the caller learns only
 * what the postconditions say: the result and the lists the callee may
 * write are otherwise unknown. A callee with no contract and no loop is
 * instead evaluated in place, which tells the caller exactly what it does.
 */

#include "smt/internal.h"

#include <inttypes.h>
#include <string.h>

static constexpr uint32_t MAX_INLINE = 6;

/* How far into a value facts go: a type can reach itself through a sum. */
static constexpr uint32_t MAX_FACT_DEPTH = 32;
static constexpr uint32_t MAX_FACT_PARTS = 4096;

static const char *either(const char *a, const char *b) {
    return a != nullptr ? a : b;
}

/* A value of `type` that the model knows nothing of, because of `why`. */
static smt_sym_t unknown(smt_enc_t *e, type_id_t type, const char *why) {
    return (smt_sym_t){.term = smt_declare(e, type), .doubt = why};
}

smt_sym_t smt_eval_clause(smt_enc_t *e, uint32_t id, const smt_state_t *st,
                          const smt_sym_t *args, const smt_sym_t *result) {
    const ir_module_t *mod = e->prog->mod;
    const ir_clause_t *c = &mod->clauses.items[id];
    bool shape = c->kind == IR_CLAUSE_SHAPE;
    const ir_fn_t *fn = shape ? &mod->fns.items[c->method] : c->pred;
    const char *why = "depends on a clause too deeply nested to evaluate";
    smt_state_t entry;
    if (!smt_state_init(e, &entry, (uint32_t)fn->slots.len)) {
        return (smt_sym_t){.term = "true", .doubt = why};
    }
    if (e->prog->nlists > 0) {
        memcpy(entry.len, st->len, e->prog->nlists * sizeof *entry.len);
        memcpy(entry.data, st->data, e->prog->nlists * sizeof *entry.data);
    }
    if (e->prog->nmaps > 0) {
        memcpy(entry.mlen, st->mlen, e->prog->nmaps * sizeof *entry.mlen);
        memcpy(entry.mhas, st->mhas, e->prog->nmaps * sizeof *entry.mhas);
        memcpy(entry.mval, st->mval, e->prog->nmaps * sizeof *entry.mval);
    }
    if (args == nullptr) {
        for (uint32_t s = 0; s < c->nshared && s < st->nslots; s++) {
            entry.slots[s] = st->slots[s];
        }
    } else {
        /* A postcondition's last parameter is `.`, set below. */
        uint32_t n = c->result_slot != UINT32_MAX ? fn->nparams - 1 : fn->nparams;
        for (uint32_t i = 0; i < n; i++) {
            entry.slots[fn->params[i]] = args[i];
        }
    }
    if (result != nullptr && c->result_slot != UINT32_MAX) {
        entry.slots[c->result_slot] = *result;
    }
    smt_returned_t out;
    if (!smt_walk(e, fn, SMT_WALK_PURE, &entry, "true", nullptr, &out) || !out.returns) {
        return unknown(e, TYPE_BOOL, why);
    }
    return (smt_sym_t){.term = out.ret.term, .doubt = either(out.ret.doubt, out.state.doubt)};
}

/* Calls `each` for every invariant of every shape inside `term`, a `type`. */
typedef void (*invariant_fn)(void *ctx, uint32_t clause, const char *term, const char *guard);

static void each_invariant(smt_enc_t *e, const char *term, type_id_t type, const char *guard,
                           uint32_t depth, uint32_t *parts, invariant_fn each, void *ctx) {
    const ir_module_t *mod = e->prog->mod;
    if (depth > MAX_FACT_DEPTH || *parts == 0) {
        return;
    }
    (*parts)--;
    if (type_is_shape(mod->types, type)) {
        shape_id_t sid = type_shape_id(mod->types, type);
        const shape_info_t *shape = &mod->shapes->items[sid];
        for (uint32_t f = 0; f < shape->nfields; f++) {
            each_invariant(e, smt_fmt(e->arena, "(%s %s)", smt_field_name(e, sid, f), term),
                           ir_field_type(mod, sid, f), guard, depth + 1, parts, each, ctx);
        }
        if (mod->shape_specs != nullptr) {
            const ir_clause_list_t *list = &mod->shape_specs[sid].invariants;
            for (size_t i = 0; i < list->len; i++) {
                each(ctx, list->items[i], term, guard);
            }
        }
        return;
    }
    if (type_is_tuple(mod->types, type)) {
        const tuple_sig_t *ts = type_tuple_sig(mod->types, type);
        for (uint32_t i = 0; ts != nullptr && i < ts->nelems; i++) {
            each_invariant(e, smt_fmt(e->arena, "(%s %s)", smt_tuple_field(e, type, i), term),
                           ts->elems[i], guard, depth + 1, parts, each, ctx);
        }
        return;
    }
    uint32_t n = type_sum_variant_count(mod->types, type);
    for (uint32_t v = 0; v < n; v++) {
        type_id_t payload = type_sum_variant_type(mod->types, type, v);
        const char *is = smt_fmt(e->arena, "((_ is %s) %s)", smt_variant_cons(e, type, v),
                                 term);
        each_invariant(e, smt_fmt(e->arena, "(%s %s)", smt_variant_field(e, type, v), term),
                       payload, smt_and(e, guard, is), depth + 1, parts, each, ctx);
    }
}

typedef struct assumed_t {
    smt_enc_t *e;
    const smt_state_t *st; /* clean */
    bool all;
    const char *lossy; /* why an assumed invariant says less than it should */
} assumed_t;

static bool invariant_reads_heap(const smt_enc_t *e, uint32_t clause) {
    return e->prog->fx[e->prog->mod->clauses.items[clause].method].reads_heap;
}

static void assume_invariant(void *ctx, uint32_t clause, const char *term, const char *guard) {
    assumed_t *a = ctx;
    if (!a->all && invariant_reads_heap(a->e, clause)) {
        return;
    }
    smt_sym_t subject = {.term = term};
    smt_sym_t v = smt_eval_clause(a->e, clause, a->st, &subject, nullptr);
    smt_assume(a->e, guard, v.term);
    a->lossy = either(a->lossy, v.doubt);
}

static void type_facts(smt_enc_t *e, const smt_state_t *st, const char *term, type_id_t type,
                       uint32_t flags, const char *guard, uint32_t depth, uint32_t *parts) {
    const ir_module_t *mod = e->prog->mod;
    if (depth > MAX_FACT_DEPTH || *parts == 0) {
        return;
    }
    (*parts)--;
    if (type == TYPE_UNIT) {
        smt_assume(e, guard, term);
    } else if (type == TYPE_STR) {
        const char *len = smt_fmt(e->arena, "(str.len %s)", term);
        smt_assume(e, guard,
                   smt_fmt(e->arena, "(and (<= 0 %s) (<= %s 4611686018427387903))", len, len));
    } else if (type_is_int(type)) {
        const char *lo;
        const char *hi;
        const char *span;
        smt_int_bounds(type, &lo, &hi, &span);
        smt_assume(e, guard,
                   smt_fmt(e->arena, "(and (<= %s %s) (<= %s %s))", lo, term, term, hi));
    } else if (type_is_list(mod->types, type)) {
        uint32_t list = smt_list_index(e->prog, type_list_elem(mod->types, type));
        /*
         * This code's n-th new list is the reference -n, so a list there is
         * now is not one of those still to be made. One from before the
         * function ran is none of them.
         */
        bool before = (flags & SMT_FACT_PARAM) != 0 || e->allocs == 0;
        smt_assume(e, guard,
                   before ? smt_fmt(e->arena, "(<= 0 %s)", term)
                          : smt_fmt(e->arena, "(<= (- %" PRIu32 ") %s)", e->allocs, term));
        if (list != UINT32_MAX) {
            const char *len = smt_fmt(e->arena, "(select %s %s)",
                                      smt_len_term(e, st, list), term);
            smt_assume(e, guard,
                       smt_fmt(e->arena, "(and (<= 0 %s) (<= %s 4611686018427387904))", len,
                               len));
        }
    } else if (type_is_map(mod->types, type)) {
        uint32_t mi = smt_map_index(e->prog, type);
        const map_sig_t *ms = type_map_sig(mod->types, type);
        bool before = (flags & SMT_FACT_PARAM) != 0 || e->allocs == 0;
        smt_assume(e, guard,
                   before ? smt_fmt(e->arena, "(<= 0 %s)", term)
                          : smt_fmt(e->arena, "(<= (- %" PRIu32 ") %s)", e->allocs, term));
        if (mi != UINT32_MAX && ms != nullptr) {
            const char *len =
                smt_fmt(e->arena, "(select %s %s)", smt_mlen_term(e, st, mi), term);
            const char *max_b = ms->key == TYPE_BOOL ? "2" : "4611686018427387904";
            smt_assume(e, guard,
                       smt_fmt(e->arena, "(and (<= 0 %s) (<= %s %s))", len, len, max_b));
        }
    } else if (type_is_tuple(mod->types, type)) {
        const tuple_sig_t *ts = type_tuple_sig(mod->types, type);
        (void)smt_sort(e, type);
        for (uint32_t i = 0; ts != nullptr && i < ts->nelems; i++) {
            type_facts(e, st, smt_fmt(e->arena, "(%s %s)", smt_tuple_field(e, type, i), term),
                       ts->elems[i], flags, guard, depth + 1, parts);
        }
    } else if (type_is_shape(mod->types, type)) {
        shape_id_t sid = type_shape_id(mod->types, type);
        const shape_info_t *shape = &mod->shapes->items[sid];
        (void)smt_sort(e, type);
        for (uint32_t f = 0; f < shape->nfields; f++) {
            type_facts(e, st, smt_fmt(e->arena, "(%s %s)", smt_field_name(e, sid, f), term),
                       ir_field_type(mod, sid, f), flags, guard, depth + 1, parts);
        }
    } else {
        uint32_t n = type_sum_variant_count(mod->types, type);
        for (uint32_t v = 0; v < n; v++) {
            const char *is = smt_fmt(e->arena, "((_ is %s) %s)",
                                     smt_variant_cons(e, type, v), term);
            type_facts(e, st,
                       smt_fmt(e->arena, "(%s %s)", smt_variant_field(e, type, v), term),
                       type_sum_variant_type(mod->types, type, v), flags,
                       smt_and(e, guard, is), depth + 1, parts);
        }
    }
}

const char *smt_facts(smt_enc_t *e, const smt_state_t *st, const char *term, type_id_t type,
                      uint32_t flags, const char *guard) {
    uint32_t parts = MAX_FACT_PARTS;
    type_facts(e, st, term, type, flags, guard, 0, &parts);
    if ((flags & (SMT_FACT_INVARIANTS | SMT_FACT_ALL_INVARIANTS)) == 0) {
        return nullptr;
    }
    smt_state_t clean;
    if (!smt_state_clean(e, &clean, st)) {
        return nullptr;
    }
    assumed_t a = {.e = e, .st = &clean, .all = (flags & SMT_FACT_ALL_INVARIANTS) != 0};
    parts = MAX_FACT_PARTS;
    each_invariant(e, term, type, guard, 0, &parts, assume_invariant, &a);
    return a.lossy;
}

/* ---- Calls ---- */

typedef struct proved_t {
    smt_frame_t *f;
    const char *note;
    const char *doubt;
} proved_t;

/*
 * The callee will assume this invariant of its argument. One that reads no
 * list holds of every value there is, except inside an invariant, which
 * runs before the value it reads has passed.
 */
static void prove_invariant(void *ctx, uint32_t clause, const char *term, const char *guard) {
    proved_t *p = ctx;
    smt_enc_t *e = p->f->e;
    bool unchecked = e->prog->is_invariant[p->f->fn->id];
    if (!unchecked && !invariant_reads_heap(e, clause)) {
        return;
    }
    smt_sym_t subject = {.term = term, .doubt = p->doubt};
    smt_sym_t v = smt_eval_clause(e, clause, &p->f->st, &subject, nullptr);
    const char *goal = strcmp(guard, "true") == 0
                           ? v.term
                           : smt_fmt(e->arena, "(=> %s %s)", guard, v.term);
    smt_oblige_clause(p->f, SMT_SITE_ARG_INV, clause, p->note, goal,
                      either(v.doubt, p->doubt));
}

/* Runs `fn` in place on `args`, and takes over the heap it leaves. */
static bool inline_call(smt_frame_t *f, const ir_fn_t *fn, smt_mode_t mode,
                        const smt_sym_t *args, uint32_t nargs, smt_sym_t *ret) {
    smt_enc_t *e = f->e;
    smt_state_t entry;
    if (!smt_state_init(e, &entry, (uint32_t)fn->slots.len)) {
        return false;
    }
    if (e->prog->nlists > 0) {
        memcpy(entry.len, f->st.len, e->prog->nlists * sizeof *entry.len);
        memcpy(entry.data, f->st.data, e->prog->nlists * sizeof *entry.data);
    }
    if (e->prog->nmaps > 0) {
        memcpy(entry.mlen, f->st.mlen, e->prog->nmaps * sizeof *entry.mlen);
        memcpy(entry.mhas, f->st.mhas, e->prog->nmaps * sizeof *entry.mhas);
        memcpy(entry.mval, f->st.mval, e->prog->nmaps * sizeof *entry.mval);
    }
    entry.join_frames = f->st.join_frames;
    entry.doubt = f->st.doubt;
    for (uint32_t i = 0; i < fn->nparams && i < nargs; i++) {
        entry.slots[fn->params[i]] = args[i];
    }
    for (uint32_t i = 0; i < fn->ncaptures; i++) {
        type_id_t type = fn->slots.items[fn->captures[i]].type;
        smt_sym_t cap = unknown(e, type, "depends on a captured value");
        const char *lossy =
            smt_facts(e, &entry, cap.term, type, SMT_FACT_INVARIANTS, f->pc);
        entry.doubt = either(entry.doubt, lossy);
        entry.slots[fn->captures[i]] = cap;
    }
    smt_returned_t out;
    if (!smt_walk(e, fn, mode, &entry, f->pc, f->pc_doubt, &out) || !out.returns) {
        return false;
    }
    f->st.doubt = either(f->st.doubt, out.state.doubt);
    /* A pure walk defines terms; it changes no list or map the caller can see. */
    if (mode != SMT_WALK_PURE && e->prog->nlists > 0) {
        memcpy(f->st.len, out.state.len, e->prog->nlists * sizeof *f->st.len);
        memcpy(f->st.data, out.state.data, e->prog->nlists * sizeof *f->st.data);
    }
    if (mode != SMT_WALK_PURE && e->prog->nmaps > 0) {
        memcpy(f->st.mlen, out.state.mlen, e->prog->nmaps * sizeof *f->st.mlen);
        memcpy(f->st.mhas, out.state.mhas, e->prog->nmaps * sizeof *f->st.mhas);
        memcpy(f->st.mval, out.state.mval, e->prog->nmaps * sizeof *f->st.mval);
    }
    *ret = fn->return_type == TYPE_UNIT ? (smt_sym_t){.term = "true"} : out.ret;
    return true;
}

static const char *project_path_term(smt_enc_t *e, const char *ref, type_id_t type,
                                     const uint32_t *path, uint32_t path_len) {
    const ir_module_t *mod = e->prog->mod;
    for (uint32_t p = 0; p < path_len; p++) {
        if (type_is_tuple(mod->types, type)) {
            const tuple_sig_t *ts = type_tuple_sig(mod->types, type);
            if (ts == nullptr || path[p] >= ts->nelems) {
                return nullptr;
            }
            ref = smt_fmt(e->arena, "(%s %s)", smt_tuple_field(e, type, path[p]), ref);
            type = ts->elems[path[p]];
            continue;
        }
        shape_id_t sid = type_shape_id(mod->types, type);
        if (sid == UINT32_MAX) {
            return nullptr;
        }
        ref = smt_fmt(e->arena, "(%s %s)", smt_field_name(e, sid, path[p]), ref);
        type = ir_field_type(mod, sid, path[p]);
    }
    return ref;
}

/* Registers any escaped background writers spawned by `fn` on `f->st`. */
static void register_callee_spawn_writers(smt_frame_t *f, const ir_fn_t *fn,
                                          const smt_sym_t *args, uint32_t nargs,
                                          const char *ret_term) {
    smt_enc_t *e = f->e;
    const smt_fx_t *fx = &e->prog->fx[fn->id];
    const smt_write_array_t *writes = &fx->spawn_writes;
    if (writes->len == 0) {
        return;
    }
    uint32_t frame_uid = f->st.join_frames != nullptr ? f->st.join_frames->uid : UINT32_MAX;
    uint32_t task_idx = UINT32_MAX;
    if (fx->returns_only_spawn && ret_term != nullptr) {
        task_idx = (uint32_t)e->tasks.len;
        smt_task_rec_t rec = {
            .handle_term = ret_term,
            .target_id = UINT32_MAX,
            .frame_id = frame_uid,
            .is_symbolic = true,
        };
        if (!array_push(e->arena, &e->tasks, rec)) {
            e->script->oom = true;
            task_idx = UINT32_MAX;
        }
    }
    const char *why = "depends on a list concurrently written by a task";
    const char *mwhy = "depends on a map concurrently written by a task";
    for (size_t k = 0; k < writes->len; k++) {
        const smt_write_t *w = &writes->items[k];
        const char *ref = nullptr;
        if (!w->any && w->param < nargs && w->param < fn->nparams) {
            ref = project_path_term(e, args[w->param].term,
                                    fn->slots.items[fn->params[w->param]].type, w->path,
                                    w->path_len);
        }
        if (w->is_map) {
            uint32_t mi = smt_map_index(e->prog, w->elem);
            if (mi == UINT32_MAX) {
                continue;
            }
            smt_add_writer(e, &f->st.mlen[mi], task_idx, frame_uid, ref, f->pc, mwhy);
            smt_add_writer(e, &f->st.mhas[mi], task_idx, frame_uid, ref, f->pc, mwhy);
            smt_add_writer(e, &f->st.mval[mi], task_idx, frame_uid, ref, f->pc, mwhy);
            continue;
        }
        uint32_t list = smt_list_index(e->prog, w->elem);
        if (list == UINT32_MAX) {
            continue;
        }
        if (w->len) {
            smt_add_writer(e, &f->st.len[list], task_idx, frame_uid, ref, f->pc, why);
        }
        smt_add_writer(e, &f->st.data[list], task_idx, frame_uid, ref, f->pc, why);
    }
}

/* Forgets the lists and maps that `fn` may write when called with `args`. */
static void forget_writes(smt_frame_t *f, const ir_fn_t *fn, const smt_sym_t *args,
                          uint32_t nargs, const char *why) {
    smt_enc_t *e = f->e;
    const smt_write_array_t *writes = &e->prog->fx[fn->id].writes;
    for (size_t k = 0; k < writes->len; k++) {
        const smt_write_t *w = &writes->items[k];
        const char *ref = nullptr;
        if (!w->any && w->param < nargs && w->param < fn->nparams) {
            ref = project_path_term(e, args[w->param].term,
                                    fn->slots.items[fn->params[w->param]].type, w->path,
                                    w->path_len);
        }
        if (w->is_map) {
            uint32_t mi = smt_map_index(e->prog, w->elem);
            if (mi == UINT32_MAX) {
                continue;
            }
            smt_forget_map_ref(f, mi, ref, why);
            smt_invalidate_map_tasks(f, mi, ref,
                                     "depends on a map concurrently written while a task runs");
            continue;
        }
        uint32_t list = smt_list_index(e->prog, w->elem);
        if (list == UINT32_MAX) {
            continue;
        }
        const char *sort = smt_sort(e, w->elem);
        if (w->len) {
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
                    smt_fmt(e->arena, "(store %s %s %s)", smt_len_term(e, &f->st, list), ref,
                            n));
            }
            smt_taint(e, &f->st.len[list], ref, why);
        }
        const char *fresh = smt_fresh(e, "heap");
        if (ref == nullptr) {
            smt_sb_printf(&e->body, "(declare-const %s (Array Int (Array Int %s)))\n", fresh,
                          sort);
            f->st.data[list].term = fresh;
        } else {
            smt_sb_printf(&e->body, "(declare-const %s (Array Int %s))\n", fresh, sort);
            f->st.data[list].term = smt_define(
                e, smt_fmt(e->arena, "(Array Int (Array Int %s))", sort),
                smt_fmt(e->arena, "(store %s %s %s)", smt_data_term(e, &f->st, list), ref,
                        fresh));
        }
        smt_taint(e, &f->st.data[list], ref, why);
        smt_detach_owner_list(e, &f->st, list, ref);
        smt_invalidate_tasks(f, list, ref,
                             "depends on a list concurrently written while a task runs");
    }
}

/* True when calls of `fn` with equal arguments return equal values. */
static bool is_function(const smt_enc_t *e, const ir_fn_t *fn) {
    const ir_module_t *mod = e->prog->mod;
    const smt_fx_t *fx = &e->prog->fx[fn->id];
    if (fx->nondet || fx->reads_heap || fn->ncaptures > 0 ||
        smt_type_has_heap(mod, fn->return_type)) {
        return false;
    }
    for (uint32_t i = 0; i < fn->nparams; i++) {
        if (smt_type_has_heap(mod, fn->slots.items[fn->params[i]].type)) {
            return false;
        }
    }
    return true;
}

/* `(f args)` for an uninterpreted function standing for `fn`. */
static const char *apply(smt_enc_t *e, const ir_fn_t *fn, const smt_sym_t *args,
                         uint32_t nargs) {
    const char *key = smt_fmt(e->arena, "%" PRIu32, fn->id);
    const char *name = map_get(&e->ufuns, (str_t){.ptr = key, .len = strlen(key)});
    if (name == nullptr) {
        smt_sb_t sorts = {.arena = e->arena};
        for (uint32_t i = 0; i < fn->nparams; i++) {
            const char *sort = smt_sort(e, fn->slots.items[fn->params[i]].type);
            smt_sb_printf(&sorts, "%s%s", i > 0 ? " " : "", sort);
        }
        const char *ret = smt_sort(e, fn->return_type);
        name = smt_fresh(e, "fun.");
        smt_sb_printf(&e->prelude, "(declare-fun %s (%s) %s)\n", name,
                      sorts.len > 0 ? sorts.data : "", ret);
        if (!map_put(&e->ufuns, (str_t){.ptr = key, .len = strlen(key)}, (void *)name)) {
            e->script->oom = true;
        }
    }
    if (nargs == 0) {
        return name;
    }
    smt_sb_t call = {.arena = e->arena};
    smt_sb_printf(&call, "(%s", name);
    for (uint32_t i = 0; i < nargs; i++) {
        smt_sb_printf(&call, " %s", args[i].term);
    }
    smt_sb_add(&call, ")");
    return call.oom ? name : call.data;
}

/* Assumes `fn`'s postconditions of the result `ret` of a call. */
static void assume_posts(smt_frame_t *f, const ir_fn_t *fn, const smt_sym_t *args,
                         uint32_t nargs, smt_sym_t ret) {
    smt_enc_t *e = f->e;
    const ir_module_t *mod = e->prog->mod;
    smt_state_t clean;
    smt_sym_t *plain = arena_alloc_zeroed(e->arena, ((size_t)nargs + 1) * sizeof *plain);
    if (plain == nullptr || !smt_state_clean(e, &clean, &f->st)) {
        e->script->oom = true;
        return;
    }
    for (uint32_t i = 0; i < nargs; i++) {
        plain[i].term = args[i].term;
    }
    bool result = fn->has_err_return && type_is_result(mod->types, fn->return_type);
    for (uint32_t side = 0; side < 2; side++) {
        const ir_clause_list_t *posts = side == 0 ? &fn->ok_posts : &fn->err_posts;
        if (posts->len == 0 || (side == 1 && !result)) {
            continue;
        }
        const char *guard = f->pc;
        smt_sym_t subject = {.term = ret.term};
        if (result) {
            const char *is = smt_fmt(e->arena, "((_ is %s) %s)",
                                     smt_variant_cons(e, fn->return_type, side), ret.term);
            guard = smt_and(e, f->pc, is);
            subject.term = smt_fmt(e->arena, "(%s %s)",
                                   smt_variant_field(e, fn->return_type, side), ret.term);
        }
        for (size_t i = 0; i < posts->len; i++) {
            smt_sym_t v = smt_eval_clause(e, posts->items[i], &clean, plain,
                                          fn->return_type == TYPE_UNIT ? nullptr : &subject);
            smt_assume(e, guard, v.term);
            f->st.doubt = either(f->st.doubt, v.doubt);
        }
    }
}

/* Adds to `out`, where `guard` holds, that no container of `own_type` in `term` is `own_term`. */
static void differs_one(smt_enc_t *e, const char *term, type_id_t type, const char *guard,
                        const char *own_term, type_id_t own_type, uint32_t depth,
                        uint32_t *parts, smt_sb_t *out) {
    const ir_module_t *mod = e->prog->mod;
    if (depth > MAX_FACT_DEPTH || *parts == 0 || !smt_type_has_list_of(mod, type, own_type)) {
        return;
    }
    (*parts)--;
    if (type == own_type) {
        smt_sb_printf(out, " (=> %s (not (= %s %s)))", guard, term, own_term);
    } else if (type_is_shape(mod->types, type)) {
        shape_id_t sid = type_shape_id(mod->types, type);
        for (uint32_t i = 0; i < mod->shapes->items[sid].nfields; i++) {
            differs_one(e, smt_fmt(e->arena, "(%s %s)", smt_field_name(e, sid, i), term),
                        ir_field_type(mod, sid, i), guard, own_term, own_type, depth + 1,
                        parts, out);
        }
    } else if (type_is_tuple(mod->types, type)) {
        const tuple_sig_t *ts = type_tuple_sig(mod->types, type);
        for (uint32_t i = 0; ts != nullptr && i < ts->nelems; i++) {
            differs_one(e, smt_fmt(e->arena, "(%s %s)", smt_tuple_field(e, type, i), term),
                        ts->elems[i], guard, own_term, own_type, depth + 1, parts, out);
        }
    } else if (!type_is_list(mod->types, type) && !type_is_map(mod->types, type)) {
        uint32_t n = type_sum_variant_count(mod->types, type);
        for (uint32_t v = 0; v < n; v++) {
            const char *is = smt_fmt(e->arena, "((_ is %s) %s)",
                                     smt_variant_cons(e, type, v), term);
            differs_one(e, smt_fmt(e->arena, "(%s %s)", smt_variant_field(e, type, v), term),
                        type_sum_variant_type(mod->types, type, v), smt_and(e, guard, is),
                        own_term, own_type, depth + 1, parts, out);
        }
    }
}

/* Walks every list or map inside `own_term` (`own_type`) and keeps `ret` off it. */
static void differs_owned(smt_frame_t *f, uint32_t call, const char *ret, type_id_t ret_type,
                          smt_own_kind_t kind, const char *own_term, type_id_t own_type,
                          const char *own_guard, uint32_t depth, uint32_t *parts,
                          smt_sb_t *out) {
    smt_enc_t *e = f->e;
    const ir_module_t *mod = e->prog->mod;
    if (depth > MAX_FACT_DEPTH || *parts == 0 || !smt_type_has_heap(mod, own_type)) {
        return;
    }
    (*parts)--;
    if (type_is_list(mod->types, own_type) || type_is_map(mod->types, own_type)) {
        if (kind == SMT_OWN_PARAM &&
            !smt_params_private(e->arena, mod, f->fn, own_type, call)) {
            return;
        }
        differs_one(e, ret, ret_type, smt_and(e, f->pc, own_guard), own_term, own_type, 0,
                    parts, out);
    } else if (type_is_shape(mod->types, own_type)) {
        shape_id_t sid = type_shape_id(mod->types, own_type);
        for (uint32_t i = 0; i < mod->shapes->items[sid].nfields; i++) {
            differs_owned(f, call, ret, ret_type, kind,
                          smt_fmt(e->arena, "(%s %s)", smt_field_name(e, sid, i), own_term),
                          ir_field_type(mod, sid, i), own_guard, depth + 1, parts, out);
        }
    } else if (type_is_tuple(mod->types, own_type)) {
        const tuple_sig_t *ts = type_tuple_sig(mod->types, own_type);
        for (uint32_t i = 0; ts != nullptr && i < ts->nelems; i++) {
            differs_owned(f, call, ret, ret_type, kind,
                          smt_fmt(e->arena, "(%s %s)", smt_tuple_field(e, own_type, i),
                                  own_term),
                          ts->elems[i], own_guard, depth + 1, parts, out);
        }
    } else {
        uint32_t n = type_sum_variant_count(mod->types, own_type);
        for (uint32_t v = 0; v < n; v++) {
            const char *is = smt_fmt(e->arena, "((_ is %s) %s)",
                                     smt_variant_cons(e, own_type, v), own_term);
            differs_owned(f, call, ret, ret_type, kind,
                          smt_fmt(e->arena, "(%s %s)", smt_variant_field(e, own_type, v),
                                  own_term),
                          type_sum_variant_type(mod->types, own_type, v),
                          smt_and(e, own_guard, is), depth + 1, parts, out);
        }
    }
}

/* True when every list or map inside `callee`'s return value must be newly allocated. */
static bool returns_fresh_lists(const smt_enc_t *e, const ir_fn_t *callee) {
    const ir_module_t *mod = e->prog->mod;
    const smt_fx_t *fx = &e->prog->fx[callee->id];
    if (callee->ncaptures > 0 || fx->indirect ||
        !smt_type_has_heap(mod, callee->return_type) ||
        smt_type_has_fn(mod, callee->return_type)) {
        return false;
    }
    for (uint32_t i = 0; i < callee->nparams; i++) {
        type_id_t pt = callee->slots.items[callee->params[i]].type;
        if (smt_type_has_heap(mod, pt) || smt_type_has_fn(mod, pt)) {
            return false;
        }
    }
    return true;
}

/*
 * A contract cannot say that a list or map it returns is new, so the solver may
 * take it for one of the caller's. Call `in` cannot return those it never got.
 */
static void keep_apart(smt_frame_t *f, const ir_inst_t *in, const ir_fn_t *callee,
                       const char *ret, type_id_t type) {
    smt_enc_t *e = f->e;
    const ir_module_t *mod = e->prog->mod;
    if (f != e->top || !smt_type_has_heap(mod, type)) {
        return;
    }
    smt_sb_t facts = {.arena = e->arena};
    uint32_t call = (uint32_t)(in - f->fn->insts.items);
    bool no_outer_lists = callee->ncaptures == 0 && !e->prog->fx[callee->id].indirect;
    for (size_t i = 0; i < e->own.len; i++) {
        const smt_own_t *own = &e->own.items[i];
        bool ok = false;
        switch (own->kind) {
        case SMT_OWN_ALLOC:
            ok = smt_is_private(e->arena, mod, f->fn, own->inst, call);
            break;
        case SMT_OWN_PARAM:
            ok = no_outer_lists;
            break;
        case SMT_OWN_CALL:
            ok = own->inst != call && smt_is_private(e->arena, mod, f->fn, own->inst, call);
            break;
        }
        if (ok) {
            uint32_t parts = MAX_FACT_PARTS;
            differs_owned(f, call, ret, type, own->kind, own->term, own->type, "true", 0,
                          &parts, &facts);
        }
    }
    if (facts.oom) {
        e->script->oom = true;
    } else if (facts.len > 0) {
        e->apart = smt_fmt(e->arena, "(and %s%s)", e->apart != nullptr ? e->apart : "true",
                           facts.data);
    }
}

/* True when `type` is or contains a list with element type `elem`. */
static bool type_holds_elem_list(const ir_module_t *mod, type_id_t type, type_id_t elem,
                                 uint32_t depth);

static void add_cond(smt_enc_t *e, const char **acc, const char *c) {
    if (c == nullptr || strcmp(c, "false") == 0) {
        return;
    }
    if (*acc == nullptr || strcmp(c, "true") == 0) {
        *acc = c;
        return;
    }
    if (strcmp(*acc, "true") == 0 || strcmp(*acc, c) == 0) {
        return;
    }
    *acc = smt_define(e, "Bool", smt_fmt(e->arena, "(or %s %s)", *acc, c));
}

/*
 * Returns the combined SMT Bool condition under which any live concurrent list
 * writer in `f->st` may alias a list reachable by `fn` (via its arguments,
 * captures, or indirect calls) and `fn` reads that heap partition; sets
 * `*out_why` to the first matching writer's reason. Returns NULL if none.
 */
static const char *call_live_writer(smt_frame_t *f, const ir_fn_t *fn,
                                    const smt_sym_t *args, uint32_t nargs,
                                    const char **out_why) {
    smt_enc_t *e = f->e;
    const ir_module_t *mod = e->prog->mod;
    const smt_fx_t *fx = &e->prog->fx[fn->id];
    if ((!fx->reads_heap && !fx->indirect) ||
        (e->prog->nlists == 0 && e->prog->nmaps == 0)) {
        return nullptr;
    }
    const char *acc = nullptr;
    if (fn->ncaptures > 0 || fx->indirect) {
        bool rd = fx->reads_data || fx->indirect;
        bool rl = fx->reads_len || fx->indirect;
        for (uint32_t list = 0; list < e->prog->nlists; list++) {
            if (rd) {
                add_cond(e, &acc,
                         smt_live_writer_cond(e, &f->st.data[list], nullptr, out_why));
            }
            if (rl) {
                add_cond(e, &acc,
                         smt_live_writer_cond(e, &f->st.len[list], nullptr, out_why));
            }
            if (acc != nullptr && strcmp(acc, "true") == 0) {
                return "true";
            }
        }
        for (uint32_t mi = 0; mi < e->prog->nmaps; mi++) {
            if (rd) {
                add_cond(e, &acc,
                         smt_live_writer_cond(e, &f->st.mhas[mi], nullptr, out_why));
                add_cond(e, &acc,
                         smt_live_writer_cond(e, &f->st.mval[mi], nullptr, out_why));
            }
            if (rl) {
                add_cond(e, &acc,
                         smt_live_writer_cond(e, &f->st.mlen[mi], nullptr, out_why));
            }
            if (acc != nullptr && strcmp(acc, "true") == 0) {
                return "true";
            }
        }
        return acc;
    }
    for (uint32_t i = 0; i < nargs && i < fn->nparams; i++) {
        type_id_t pt = fn->slots.items[fn->params[i]].type;
        for (uint32_t list = 0; list < e->prog->nlists; list++) {
            type_id_t elem = e->prog->lists[list];
            const char *ref = nullptr;
            if (type_is_list(mod->types, pt) && type_list_elem(mod->types, pt) == elem) {
                ref = args[i].term;
            } else if (!type_holds_elem_list(mod, pt, elem, 0) && !smt_type_has_fn(mod, pt)) {
                continue;
            }
            if (fx->reads_data) {
                add_cond(e, &acc, smt_live_writer_cond(e, &f->st.data[list], ref, out_why));
            }
            if (fx->reads_len) {
                add_cond(e, &acc, smt_live_writer_cond(e, &f->st.len[list], ref, out_why));
            }
            if (acc != nullptr && strcmp(acc, "true") == 0) {
                return "true";
            }
        }
        for (uint32_t mi = 0; mi < e->prog->nmaps; mi++) {
            type_id_t mty = e->prog->maps[mi];
            const char *ref = nullptr;
            if (pt == mty) {
                ref = args[i].term;
            } else if (!smt_type_has_list_of(mod, pt, mty) && !smt_type_has_fn(mod, pt)) {
                continue;
            }
            if (fx->reads_data) {
                add_cond(e, &acc, smt_live_writer_cond(e, &f->st.mhas[mi], ref, out_why));
                add_cond(e, &acc, smt_live_writer_cond(e, &f->st.mval[mi], ref, out_why));
            }
            if (fx->reads_len) {
                add_cond(e, &acc, smt_live_writer_cond(e, &f->st.mlen[mi], ref, out_why));
            }
            if (acc != nullptr && strcmp(acc, "true") == 0) {
                return "true";
            }
        }
    }
    return acc;
}

void smt_call(smt_frame_t *f, const ir_inst_t *in) {
    smt_enc_t *e = f->e;
    const ir_module_t *mod = e->prog->mod;
    const ir_fn_t *fn = &mod->fns.items[in->call.target];
    uint32_t nargs = in->call.arg_count;
    smt_sym_t *args = arena_alloc_zeroed(e->arena, ((size_t)nargs + 1) * sizeof *args);
    if (args == nullptr) {
        e->script->oom = true;
        return;
    }
    const char *doubt = nullptr;
    for (uint32_t i = 0; i < nargs; i++) {
        ir_val_t v = f->fn->args.items[in->call.arg_start + i];
        args[i] = v < f->fn->nvalues && f->vals[v].term != nullptr
                      ? f->vals[v]
                      : (smt_sym_t){.term = "true"};
        doubt = either(doubt, args[i].doubt);
    }
    const smt_fx_t *fx = &e->prog->fx[fn->id];
    smt_sym_t ret = {.term = "true"};
    bool invariant = e->prog->is_invariant[fn->id];
    bool bare = fn->preconds.len == 0 && fn->ok_posts.len == 0 && fn->err_posts.len == 0;
    bool small = fn->loops.len == 0 && !fx->recursive && !fx->indirect &&
                 e->depth < MAX_INLINE;
    bool checking = f->mode == SMT_WALK_CHECK || f->mode == SMT_WALK_OBLIGE;

    if (invariant || f->mode == SMT_WALK_PURE) {
        smt_mode_t mode = invariant && checking ? SMT_WALK_OBLIGE : f->mode;
        if ((invariant || small) && inline_call(f, fn, mode, args, nargs, &ret)) {
            /* Done. */
        } else if (fn->return_type != TYPE_UNIT && is_function(e, fn)) {
            /* Equal arguments give equal results; which, is not known. */
            const char *why = smt_fmt(e->arena, "depends on what '%.*s' computes",
                                      STR_ARG(fn->name));
            ret = (smt_sym_t){.term = apply(e, fn, args, nargs), .doubt = either(doubt, why)};
        } else {
            ret = unknown(e, fn->return_type, "depends on a call that cannot be evaluated");
        }
        if (in->result != IR_VAL_NONE) {
            f->vals[in->result] = ret;
        }
        return;
    }

    const char *note = smt_fmt(e->arena, "called at %s", smt_line(e, in->node));
    for (size_t i = 0; i < fn->preconds.len; i++) {
        uint32_t id = fn->preconds.items[i];
        smt_sym_t v = smt_eval_clause(e, id, &f->st, args, nullptr);
        if (checking) {
            smt_oblige_clause(f, SMT_SITE_PRECOND, id, note, v.term, either(v.doubt, doubt));
        } else {
            smt_assume(e, f->pc, v.term);
        }
    }
    for (uint32_t i = 0; checking && i < nargs && i < fn->nparams; i++) {
        proved_t p = {.f = f, .note = note, .doubt = args[i].doubt};
        uint32_t parts = MAX_FACT_PARTS;
        each_invariant(e, args[i].term, fn->slots.items[fn->params[i]].type, "true", 0, &parts,
                       prove_invariant, &p);
    }

    const char *live_why = nullptr;
    const char *live_cond = call_live_writer(f, fn, args, nargs, &live_why);
    bool live_always = live_cond != nullptr && strcmp(live_cond, "true") == 0;
    if (live_cond != nullptr && checking) {
        const char *call = smt_fmt(e->arena, "%s: a call of '%.*s'",
                                   smt_line(e, in->node), STR_ARG(fn->name));
        bool is_map_race = live_why != nullptr && strstr(live_why, "map") != nullptr;
        if (live_always) {
            smt_oblige(
                f, SMT_SITE_NONE, UINT32_MAX, call, call, nullptr, "false", nullptr,
                is_map_race ? "it calls a function that reads a map concurrently written by a task"
                            : "it calls a function that reads a list concurrently written by a task");
        } else {
            smt_oblige(
                f, SMT_SITE_NONE, UINT32_MAX, call, call, nullptr,
                smt_fmt(e->arena, "(not %s)", live_cond),
                is_map_race ? "calls a function that reads a map concurrently written by a task"
                            : "calls a function that reads a list concurrently written by a task",
                nullptr);
        }
    }
    if (!(!live_always && bare && small &&
          inline_call(f, fn, SMT_WALK_ASSUME, args, nargs, &ret))) {
        bool specified = !live_always &&
                         (fn->ok_posts.len > 0 || fn->err_posts.len > 0);
        str_t name = fn->name;
        const char *why =
            live_cond != nullptr ? live_why
            : specified          ? nullptr
                                 : smt_fmt(e->arena, "depends on what '%.*s' does, which no "
                                                     "postcondition states", STR_ARG(name));
        forget_writes(f, fn, args, nargs, why);
        if (fn->return_type != TYPE_UNIT) {
            if (live_cond == nullptr && is_function(e, fn)) {
                ret.term = smt_define(e, smt_sort(e, fn->return_type),
                                      apply(e, fn, args, nargs));
            } else {
                ret.term = smt_declare(e, fn->return_type);
                if (!live_always && is_function(e, fn)) {
                    const char *safe_pc =
                        smt_and(e, f->pc, smt_fmt(e->arena, "(not %s)", live_cond));
                    smt_assume(e, safe_pc,
                               smt_fmt(e->arena, "(= %s %s)", ret.term,
                                       apply(e, fn, args, nargs)));
                }
            }
            ret.doubt = (live_cond == nullptr && specified) ? doubt : why;
            keep_apart(f, in, fn, ret.term, fn->return_type);
            if (f == e->top && in->result != IR_VAL_NONE && returns_fresh_lists(e, fn)) {
                smt_own_t own = {
                    .kind = SMT_OWN_CALL,
                    .inst = (uint32_t)(in - f->fn->insts.items),
                    .term = ret.term,
                    .type = fn->return_type,
                };
                if (!array_push(e->arena, &e->own, own)) {
                    e->script->oom = true;
                }
            }
            const char *lossy =
                smt_facts(e, &f->st, ret.term, fn->return_type, SMT_FACT_INVARIANTS, f->pc);
            f->st.doubt = either(f->st.doubt, lossy);
        }
        register_callee_spawn_writers(f, fn, args, nargs,
                                      in->result != IR_VAL_NONE ? ret.term : nullptr);
        if (live_cond == nullptr) {
            assume_posts(f, fn, args, nargs, ret);
        } else if (!live_always) {
            const char *saved_pc = f->pc;
            f->pc = smt_and(e, f->pc, smt_fmt(e->arena, "(not %s)", live_cond));
            assume_posts(f, fn, args, nargs, ret);
            f->pc = saved_pc;
        }
    }
    if (in->result != IR_VAL_NONE) {
        f->vals[in->result] = ret;
    }
}

/* True when `type` is or contains a list with element type `elem`. */
static bool type_holds_elem_list(const ir_module_t *mod, type_id_t type, type_id_t elem,
                                 uint32_t depth) {
    if (depth > 16) {
        return true;
    }
    const type_t *t = type_get(mod->types, type);
    if (t == nullptr) {
        return false;
    }
    if (t->kind == TYPE_KIND_LIST) {
        return t->elem_type == elem || type_holds_elem_list(mod, t->elem_type, elem, depth + 1);
    }
    if (t->kind == TYPE_KIND_MAP) {
        const map_sig_t *ms = type_map_sig(mod->types, type);
        return ms != nullptr &&
               (type_holds_elem_list(mod, ms->key, elem, depth + 1) ||
                type_holds_elem_list(mod, ms->val, elem, depth + 1));
    }
    if (t->kind == TYPE_KIND_TUPLE) {
        const tuple_sig_t *ts = type_tuple_sig(mod->types, type);
        for (uint32_t i = 0; ts != nullptr && i < ts->nelems; i++) {
            if (type_holds_elem_list(mod, ts->elems[i], elem, depth + 1)) {
                return true;
            }
        }
        return false;
    }
    if (t->kind == TYPE_KIND_SHAPE) {
        const shape_info_t *shape = &mod->shapes->items[t->shape_id];
        for (uint32_t f = 0; f < shape->nfields; f++) {
            if (type_holds_elem_list(mod, ir_field_type(mod, t->shape_id, f), elem, depth + 1)) {
                return true;
            }
        }
        return false;
    }
    uint32_t n = type_sum_variant_count(mod->types, type);
    for (uint32_t v = 0; v < n; v++) {
        if (type_holds_elem_list(mod, type_sum_variant_type(mod->types, type, v), elem,
                                 depth + 1)) {
            return true;
        }
    }
    return false;
}

/*
 * True when task `target` (spawned with `caps[0..ncaps-1]`) may read a list of
 * element type `elem` that could alias `write_ref` (`NULL` = any list of `elem`).
 */
static bool task_may_hold_list(const smt_enc_t *e, const ir_fn_t *target, const smt_sym_t *caps,
                               uint32_t ncaps, type_id_t elem, const char *write_ref) {
    const ir_module_t *mod = e->prog->mod;
    if (!e->prog->fx[target->id].reads_heap) {
        return false;
    }
    for (uint32_t i = 0; i < target->ncaptures; i++) {
        type_id_t cty = target->slots.items[target->captures[i]].type;
        if (type_is_list(mod->types, cty) && type_list_elem(mod->types, cty) == elem) {
            if (write_ref == nullptr || i >= ncaps || caps[i].term == nullptr ||
                smt_may_alias(e, write_ref, caps[i].term)) {
                return true;
            }
            continue;
        }
        if (type_holds_elem_list(mod, cty, elem, 0) || smt_type_has_fn(mod, cty)) {
            return true;
        }
    }
    return false;
}

void smt_invalidate_tasks(smt_frame_t *f, uint32_t list, const char *ref, const char *why) {
    smt_enc_t *e = f->e;
    const ir_module_t *mod = e->prog->mod;
    if (list >= e->prog->nlists) {
        return;
    }
    type_id_t elem = e->prog->lists[list];
    for (size_t i = 0; i < e->tasks.len; i++) {
        smt_task_rec_t *rec = &e->tasks.items[i];
        if (!rec->has_outcome || rec->target_id >= mod->fns.len) {
            continue;
        }
        const ir_fn_t *target = &mod->fns.items[rec->target_id];
        if (task_may_hold_list(e, target, rec->caps, rec->ncaps, elem, ref)) {
            rec->has_outcome = false;
            rec->invalidated_why = why;
        }
    }
}

static bool task_may_hold_map(const smt_enc_t *e, const ir_fn_t *target, const smt_sym_t *caps,
                              uint32_t ncaps, type_id_t mty, const char *write_ref) {
    const ir_module_t *mod = e->prog->mod;
    if (!e->prog->fx[target->id].reads_heap) {
        return false;
    }
    for (uint32_t i = 0; i < target->ncaptures; i++) {
        type_id_t cty = target->slots.items[target->captures[i]].type;
        if (cty == mty) {
            if (write_ref == nullptr || i >= ncaps || caps[i].term == nullptr ||
                smt_may_alias(e, write_ref, caps[i].term)) {
                return true;
            }
            continue;
        }
        if (smt_type_has_list_of(mod, cty, mty) || smt_type_has_fn(mod, cty)) {
            return true;
        }
    }
    return false;
}

void smt_invalidate_map_tasks(smt_frame_t *f, uint32_t map_idx, const char *ref,
                              const char *why) {
    smt_enc_t *e = f->e;
    const ir_module_t *mod = e->prog->mod;
    if (map_idx >= e->prog->nmaps) {
        return;
    }
    type_id_t mty = e->prog->maps[map_idx];
    for (size_t i = 0; i < e->tasks.len; i++) {
        smt_task_rec_t *rec = &e->tasks.items[i];
        if (!rec->has_outcome || rec->target_id >= mod->fns.len) {
            continue;
        }
        const ir_fn_t *target = &mod->fns.items[rec->target_id];
        if (task_may_hold_map(e, target, rec->caps, rec->ncaps, mty, ref)) {
            rec->has_outcome = false;
            rec->invalidated_why = why;
        }
    }
}

/*
 * Records in `write_data` / `write_len` / `write_map` every list or map
 * partition written on any CFG path in `fn` reachable after
 * `(start_block, start_inst)` before `spawn_val` is definitely joined.
 */
static void scan_future_writes_in_fn(smt_enc_t *e, const ir_fn_t *fn, uint32_t start_block,
                                     uint32_t start_inst, ir_val_t spawn_val,
                                     uint32_t stop_frame_id, bool *write_data, bool *write_len,
                                     bool *write_map) {
    uint32_t nb = (uint32_t)fn->blocks.len;
    if (start_block >= nb) {
        return;
    }
    uint32_t h_slot = UINT32_MAX;
    const ir_block_t *sb = &fn->blocks.items[start_block];
    if (spawn_val != IR_VAL_NONE && start_inst + 1 < sb->first_inst + sb->inst_count) {
        const ir_inst_t *nxt = &fn->insts.items[start_inst + 1];
        if (nxt->op == IR_STORE_SLOT && nxt->slot_op.val == spawn_val) {
            uint32_t cand = nxt->slot_op.slot;
            bool unique = true;
            for (size_t i = 0; i < fn->insts.len; i++) {
                if (i == start_inst + 1) {
                    continue;
                }
                const ir_inst_t *in = &fn->insts.items[i];
                if ((in->op == IR_STORE_SLOT && in->slot_op.slot == cand) ||
                    (in->op == IR_FIELD_SET && in->field_set.slot == cand)) {
                    unique = false;
                    break;
                }
            }
            if (unique) {
                h_slot = cand;
            }
        }
    }

    uint32_t *defs = (spawn_val != IR_VAL_NONE || h_slot != UINT32_MAX)
                         ? smt_defs(e->arena, fn)
                         : nullptr;
    bool *vis = arena_alloc_zeroed(e->arena, (size_t)nb + 1);
    uint32_t *work = arena_alloc(e->arena, ((size_t)nb + 1) * sizeof *work);
    if (vis == nullptr || work == nullptr) {
        e->script->oom = true;
        return;
    }
    uint32_t nlists = e->prog->nlists;
    uint32_t nmaps = e->prog->nmaps;
    uint32_t top = 0;
    bool first_pass = true;
    uint32_t cur_b = start_block;
    for (;;) {
        const ir_block_t *blk = &fn->blocks.items[cur_b];
        uint32_t from = first_pass ? start_inst + 1 : blk->first_inst;
        uint32_t end = blk->first_inst + blk->inst_count;
        first_pass = false;
        bool stopped = false;
        for (uint32_t idx = from; idx < end; idx++) {
            const ir_inst_t *in = &fn->insts.items[idx];
            if (in->op == IR_JOIN && defs != nullptr) {
                ir_val_t hv = in->unop.operand;
                bool is_same = hv == spawn_val;
                if (!is_same && h_slot != UINT32_MAX && hv < fn->nvalues &&
                    defs[hv] != UINT32_MAX) {
                    const ir_inst_t *d = &fn->insts.items[defs[hv]];
                    is_same = d->op == IR_LOAD_SLOT && d->slot_op.slot == h_slot;
                }
                if (is_same) {
                    stopped = true;
                    break;
                }
            } else if (in->op == IR_JOIN_FRAME_EXIT && stop_frame_id != UINT32_MAX &&
                       in->scope_id == stop_frame_id) {
                stopped = true;
                break;
            } else if (in->op == IR_LIST_SET) {
                uint32_t list = smt_list_index(e->prog, in->aux_type);
                if (list < nlists) {
                    write_data[list] = true;
                }
            } else if (in->op == IR_LIST_PUSH) {
                uint32_t list = smt_list_index(e->prog, in->aux_type);
                if (list < nlists) {
                    write_data[list] = true;
                    write_len[list] = true;
                }
            } else if (in->op == IR_MAP_PUT || in->op == IR_MAP_REMOVE ||
                       in->op == IR_MAP_SEED) {
                uint32_t mi = smt_map_index(e->prog, in->aux_type);
                if (mi < nmaps) {
                    write_map[mi] = true;
                }
            } else if (in->op == IR_CALL && in->call.target < e->prog->mod->fns.len) {
                const smt_write_array_t *ws = &e->prog->fx[in->call.target].writes;
                for (size_t k = 0; k < ws->len; k++) {
                    if (ws->items[k].is_map) {
                        uint32_t mi = smt_map_index(e->prog, ws->items[k].elem);
                        if (mi < nmaps) {
                            write_map[mi] = true;
                        }
                        continue;
                    }
                    uint32_t list = smt_list_index(e->prog, ws->items[k].elem);
                    if (list < nlists) {
                        write_data[list] = true;
                        if (ws->items[k].len) {
                            write_len[list] = true;
                        }
                    }
                }
            } else if (in->op == IR_SPAWN && in->spawn.target < e->prog->mod->fns.len) {
                const smt_write_array_t *ws = &e->prog->fx[in->spawn.target].writes;
                for (size_t k = 0; k < ws->len; k++) {
                    if (ws->items[k].is_map) {
                        uint32_t mi = smt_map_index(e->prog, ws->items[k].elem);
                        if (mi < nmaps) {
                            write_map[mi] = true;
                        }
                        continue;
                    }
                    uint32_t list = smt_list_index(e->prog, ws->items[k].elem);
                    if (list < nlists) {
                        write_data[list] = true;
                        if (ws->items[k].len) {
                            write_len[list] = true;
                        }
                    }
                }
            } else if (in->op == IR_CALL_INDIRECT) {
                for (uint32_t l = 0; l < nlists; l++) {
                    write_data[l] = true;
                    write_len[l] = true;
                }
                for (uint32_t m = 0; m < nmaps; m++) {
                    write_map[m] = true;
                }
            }
        }
        if (!stopped) {
            const ir_term_t *t = &blk->term;
            if ((t->kind == IR_TERM_BR || t->kind == IR_TERM_COND_BR) && t->target < nb &&
                !vis[t->target]) {
                vis[t->target] = true;
                work[top++] = t->target;
            }
            if (t->kind == IR_TERM_COND_BR && t->else_bb < nb && !vis[t->else_bb]) {
                vis[t->else_bb] = true;
                work[top++] = t->else_bb;
            }
        }
        if (top == 0) {
            break;
        }
        cur_b = work[--top];
    }
}

/*
 * Forgets in `entry` any list or map partition that `target` may read and that
 * the spawner (or a sibling task / callee) may write before `target` is joined.
 */
static void forget_future_concurrent_writes(smt_frame_t *f, const ir_inst_t *spawn_in,
                                            const ir_fn_t *target, const smt_sym_t *caps,
                                            uint32_t ncaps, uint32_t frame_id,
                                            smt_state_t *entry) {
    smt_enc_t *e = f->e;
    uint32_t nlists = e->prog->nlists;
    uint32_t nmaps = e->prog->nmaps;
    if ((nlists == 0 && nmaps == 0) || !e->prog->fx[target->id].reads_heap) {
        return;
    }
    bool *write_data = arena_alloc_zeroed(e->arena, (size_t)nlists + 1);
    bool *write_len = arena_alloc_zeroed(e->arena, (size_t)nlists + 1);
    bool *write_map = arena_alloc_zeroed(e->arena, (size_t)nmaps + 1);
    if (write_data == nullptr || write_len == nullptr || write_map == nullptr) {
        e->script->oom = true;
        return;
    }
    scan_future_writes_in_fn(e, f->fn, f->block, f->cur_inst, spawn_in->result, frame_id,
                             write_data, write_len, write_map);
    if (f != e->top && e->top != nullptr) {
        scan_future_writes_in_fn(e, e->top->fn, e->top->block, e->top->cur_inst, IR_VAL_NONE,
                                 UINT32_MAX, write_data, write_len, write_map);
    }
    const char *why = "depends on a list concurrently written while a task runs";
    for (uint32_t list = 0; list < nlists; list++) {
        if (!write_data[list] && !write_len[list]) {
            continue;
        }
        type_id_t elem = e->prog->lists[list];
        if (!task_may_hold_list(e, target, caps, ncaps, elem, nullptr)) {
            continue;
        }
        if (write_len[list]) {
            const char *fresh = smt_fresh(e, "heap");
            smt_sb_printf(&e->body, "(declare-const %s (Array Int Int))\n", fresh);
            entry->len[list].term = fresh;
            smt_taint(e, &entry->len[list], nullptr, why);
            smt_add_writer(e, &entry->len[list], UINT32_MAX, UINT32_MAX, nullptr, f->pc, why);
        }
        if (write_data[list]) {
            const char *sort = smt_sort(e, elem);
            const char *fresh = smt_fresh(e, "heap");
            smt_sb_printf(&e->body, "(declare-const %s (Array Int (Array Int %s)))\n", fresh,
                          sort);
            entry->data[list].term = fresh;
            smt_taint(e, &entry->data[list], nullptr, why);
            smt_add_writer(e, &entry->data[list], UINT32_MAX, UINT32_MAX, nullptr, f->pc, why);
        }
    }
    const char *mwhy = "depends on a map concurrently written while a task runs";
    for (uint32_t mi = 0; mi < nmaps; mi++) {
        if (!write_map[mi]) {
            continue;
        }
        type_id_t mty = e->prog->maps[mi];
        const map_sig_t *ms = type_map_sig(e->prog->mod->types, mty);
        if (ms == nullptr || !task_may_hold_map(e, target, caps, ncaps, mty, nullptr)) {
            continue;
        }
        const char *ksort = smt_sort(e, ms->key);
        const char *vsort = smt_sort(e, ms->val);
        const char *fl = smt_fresh(e, "heap");
        const char *fh = smt_fresh(e, "heap");
        const char *fv = smt_fresh(e, "heap");
        smt_sb_printf(&e->body,
                      "(declare-const %s (Array Int Int))\n"
                      "(declare-const %s (Array Int (Array %s Bool)))\n"
                      "(declare-const %s (Array Int (Array %s %s)))\n",
                      fl, fh, ksort, fv, ksort, vsort);
        entry->mlen[mi].term = fl;
        entry->mhas[mi].term = fh;
        entry->mval[mi].term = fv;
        smt_taint(e, &entry->mlen[mi], nullptr, mwhy);
        smt_taint(e, &entry->mhas[mi], nullptr, mwhy);
        smt_taint(e, &entry->mval[mi], nullptr, mwhy);
        smt_add_writer(e, &entry->mlen[mi], UINT32_MAX, UINT32_MAX, nullptr, f->pc, mwhy);
        smt_add_writer(e, &entry->mhas[mi], UINT32_MAX, UINT32_MAX, nullptr, f->pc, mwhy);
        smt_add_writer(e, &entry->mval[mi], UINT32_MAX, UINT32_MAX, nullptr, f->pc, mwhy);
    }
}

/*
 * Forgets and taints every list or map that task `fn` may write through its captures.
 * When `register_task != UINT32_MAX`, also registers `register_task` as a live
 * concurrent writer on `f->st` until it is joined or `frame_uid` exits.
 */
static void forget_task_writes(smt_frame_t *f, const ir_fn_t *fn, const smt_sym_t *caps,
                               uint32_t ncaps, uint32_t register_task, uint32_t frame_uid,
                               const char *why) {
    smt_enc_t *e = f->e;
    const smt_write_array_t *writes = &e->prog->fx[fn->id].writes;
    const char *mwhy = strstr(why, "joined") != nullptr
                           ? "depends on a map written by a joined task"
                       : strstr(why, "join block") != nullptr
                           ? "depends on a map written by a task in this join block"
                           : "depends on a map concurrently written by a task";
    for (size_t k = 0; k < writes->len; k++) {
        const smt_write_t *w = &writes->items[k];
        const char *ref = nullptr;
        if (!w->any && w->param < ncaps && w->param < fn->ncaptures) {
            ref = project_path_term(e, caps[w->param].term,
                                    fn->slots.items[fn->captures[w->param]].type, w->path,
                                    w->path_len);
        }
        if (w->is_map) {
            uint32_t mi = smt_map_index(e->prog, w->elem);
            if (mi == UINT32_MAX) {
                continue;
            }
            smt_forget_map_ref(f, mi, ref, mwhy);
            if (register_task != UINT32_MAX) {
                smt_add_writer(e, &f->st.mlen[mi], register_task, frame_uid, ref, f->pc, mwhy);
                smt_add_writer(e, &f->st.mhas[mi], register_task, frame_uid, ref, f->pc, mwhy);
                smt_add_writer(e, &f->st.mval[mi], register_task, frame_uid, ref, f->pc, mwhy);
            }
            smt_invalidate_map_tasks(f, mi, ref,
                                     "depends on a map concurrently written by a sibling task");
            continue;
        }
        uint32_t list = smt_list_index(e->prog, w->elem);
        if (list == UINT32_MAX) {
            continue;
        }
        if (w->len) {
            smt_forget_arr_ref(f, list, true, ref, why);
            if (register_task != UINT32_MAX) {
                smt_add_writer(e, &f->st.len[list], register_task, frame_uid, ref, f->pc, why);
            }
        }
        smt_forget_arr_ref(f, list, false, ref, why);
        if (register_task != UINT32_MAX) {
            smt_add_writer(e, &f->st.data[list], register_task, frame_uid, ref, f->pc, why);
        }
        smt_detach_owner_list(e, &f->st, list, ref);
        smt_invalidate_tasks(f, list, ref,
                             "depends on a list concurrently written by a sibling task");
    }
}

/*
 * Returns true if `fn` (or any function it calls) can spawn a task that may
 * fail, outside an inner join block that catches it. Used to prevent `smt_spawn`
 * from falsely assuming the task body's `ok` return when the runtime runner
 * could override it with `"task failed: <child error>"`.
 */
static bool fn_may_spawn_fallible_dfs(const ir_module_t *mod, uint32_t fn_id,
                                      uint8_t *visited, uint32_t depth) {
    if (fn_id >= mod->fns.len || visited[fn_id] || depth > 32) {
        return false;
    }
    visited[fn_id] = 1;
    const ir_fn_t *fn = &mod->fns.items[fn_id];
    uint32_t frame_depth = 0;
    for (size_t b = 0; b < fn->blocks.len; b++) {
        const ir_block_t *blk = &fn->blocks.items[b];
        for (uint32_t i = 0; i < blk->inst_count; i++) {
            const ir_inst_t *in = &fn->insts.items[blk->first_inst + i];
            if (in->op == IR_JOIN_FRAME_ENTER) {
                frame_depth++;
            } else if (in->op == IR_JOIN_FRAME_EXIT && frame_depth > 0) {
                frame_depth--;
            } else if (in->op == IR_SPAWN && frame_depth == 0) {
                if (in->spawn.target < mod->fns.len &&
                    mod->fns.items[in->spawn.target].task_err_type != TYPE_NEVER) {
                    return true;
                }
            } else if (in->op == IR_CALL && frame_depth == 0) {
                if (fn_may_spawn_fallible_dfs(mod, in->call.target, visited, depth + 1)) {
                    return true;
                }
            }
        }
    }
    return false;
}

static bool fn_may_spawn_fallible(arena_t *arena, const ir_module_t *mod, uint32_t fn_id) {
    if (mod->fns.len == 0) {
        return false;
    }
    uint8_t *visited = arena_alloc_zeroed(arena, mod->fns.len * sizeof *visited);
    if (visited == nullptr) {
        return true; /* conservative on OOM */
    }
    return fn_may_spawn_fallible_dfs(mod, fn_id, visited, 0);
}

void smt_spawn(smt_frame_t *f, const ir_inst_t *in) {
    smt_enc_t *e = f->e;
    const ir_module_t *mod = e->prog->mod;
    const ir_fn_t *target = &mod->fns.items[in->spawn.target];
    uint32_t ncaps = in->spawn.arg_count;
    smt_sym_t *caps = arena_alloc_zeroed(e->arena, ((size_t)ncaps + 1) * sizeof *caps);
    if (caps == nullptr) {
        e->script->oom = true;
        return;
    }
    for (uint32_t i = 0; i < ncaps; i++) {
        ir_val_t v = f->fn->args.items[in->spawn.arg_start + i];
        caps[i] = v < f->fn->nvalues && f->vals[v].term != nullptr
                      ? f->vals[v]
                      : (smt_sym_t){.term = "true"};
    }

    const char *handle_term = smt_fmt(e->arena, "%" PRIu32, ++e->task_ids);
    if (in->result != IR_VAL_NONE) {
        f->vals[in->result] = (smt_sym_t){.term = handle_term};
    }

    uint32_t frame_scope = f->st.join_frames != nullptr ? f->st.join_frames->scope_id : UINT32_MAX;
    uint32_t frame_uid = f->st.join_frames != nullptr ? f->st.join_frames->uid : UINT32_MAX;

    /*
     * Prove the task body under its spawn-site captures and heap snapshot,
     * forgetting any list the spawner or sibling tasks may write before the
     * task is joined, without applying its heap writes back to the spawner.
     */
    smt_sym_t outcome = {.term = "true"};
    bool has_outcome = false;
    bool checking = f->mode == SMT_WALK_CHECK || f->mode == SMT_WALK_OBLIGE;
    smt_mode_t walk_mode = checking ? SMT_WALK_OBLIGE : f->mode;
    if (e->depth < MAX_INLINE) {
        smt_state_t entry;
        if (smt_state_init(e, &entry, (uint32_t)target->slots.len)) {
            if (e->prog->nlists > 0) {
                memcpy(entry.len, f->st.len, e->prog->nlists * sizeof *entry.len);
                memcpy(entry.data, f->st.data, e->prog->nlists * sizeof *entry.data);
            }
            if (e->prog->nmaps > 0) {
                memcpy(entry.mlen, f->st.mlen, e->prog->nmaps * sizeof *entry.mlen);
                memcpy(entry.mhas, f->st.mhas, e->prog->nmaps * sizeof *entry.mhas);
                memcpy(entry.mval, f->st.mval, e->prog->nmaps * sizeof *entry.mval);
            }
            entry.join_frames = nullptr;
            entry.doubt = f->st.doubt;
            for (uint32_t i = 0; i < target->ncaptures && i < ncaps; i++) {
                entry.slots[target->captures[i]] = caps[i];
            }
            forget_future_concurrent_writes(f, in, target, caps, ncaps, frame_scope, &entry);
            size_t tasks_before = e->tasks.len;
            smt_returned_t out;
            if (smt_walk(e, target, walk_mode, &entry, f->pc, f->pc_doubt, &out) && out.returns) {
                /*
                 * If the task body spawned any unjoined fallible child task (or
                 * called a helper that may spawn one), the runtime runner waits
                 * for those children and replaces a successful body return with
                 * `"task failed: ..."`. Leave the join outcome unconstrained so
                 * `xo verify` never proves a false `ok`.
                 */
                bool child_can_fail = fn_may_spawn_fallible(e->arena, mod, target->id);
                for (size_t ti = tasks_before; !child_can_fail && ti < e->tasks.len; ti++) {
                    const smt_task_rec_t *child = &e->tasks.items[ti];
                    if (!child->joined && child->target_id < mod->fns.len &&
                        mod->fns.items[child->target_id].task_err_type != TYPE_NEVER) {
                        child_can_fail = true;
                    }
                }
                if (!child_can_fail) {
                    outcome =
                        target->return_type == TYPE_UNIT ? (smt_sym_t){.term = "true"} : out.ret;
                    has_outcome = true;
                }
            }
        }
    }

    /*
     * Any list the task may write concurrently becomes unknown to the spawner
     * and to any sibling task spawned before the join, and stays marked with
     * this task as a live writer until the task is joined or its frame exits.
     */
    uint32_t task_idx = (uint32_t)e->tasks.len;
    forget_task_writes(f, target, caps, ncaps, task_idx, frame_uid,
                       "depends on a list concurrently written by a task");

    smt_task_rec_t rec = {
        .handle_term = handle_term,
        .target_id = target->id,
        .frame_id = frame_uid,
        .caps = caps,
        .ncaps = ncaps,
        .outcome = outcome,
        .invalidated_why = nullptr,
        .has_outcome = has_outcome,
        .joined = false,
    };
    if (!array_push(e->arena, &e->tasks, rec)) {
        e->script->oom = true;
    }
}

void smt_join(smt_frame_t *f, const ir_inst_t *in) {
    smt_enc_t *e = f->e;
    const ir_module_t *mod = e->prog->mod;
    ir_val_t hv = in->unop.operand;
    const char *hterm = hv < f->fn->nvalues ? f->vals[hv].term : nullptr;

    smt_task_rec_t *rec = nullptr;
    if (hterm != nullptr) {
        for (size_t i = e->tasks.len; i-- > 0;) {
            if (strcmp(e->tasks.items[i].handle_term, hterm) == 0) {
                rec = &e->tasks.items[i];
                break;
            }
        }
    }

    if (rec != nullptr) {
        rec->joined = true;
        uint32_t task_idx = (uint32_t)(rec - e->tasks.items);
        bool has_outcome = rec->has_outcome && rec->outcome.term != nullptr;
        smt_sym_t outcome = rec->outcome;
        const char *inv_why = rec->invalidated_why;
        bool is_symbolic = rec->is_symbolic;
        uint32_t target_id = rec->target_id;
        if (target_id < mod->fns.len) {
            const ir_fn_t *target = &mod->fns.items[target_id];
            smt_remove_task_writers(e, &f->st, task_idx);
            /* Re-forget any lists the task may have written so post-join reads stay sound. */
            forget_task_writes(f, target, rec->caps, rec->ncaps, UINT32_MAX, UINT32_MAX,
                               "depends on a list written by a joined task");
        } else {
            const char *jwhy = "depends on a list written by a joined task";
            for (uint32_t list = 0; list < e->prog->nlists; list++) {
                for (const smt_writer_t *w = f->st.len[list].writers; w != nullptr; w = w->next) {
                    if (w->task_idx == task_idx) {
                        smt_forget_arr_ref_if(f, list, true, w->ref, w->active, jwhy);
                    }
                }
                for (const smt_writer_t *w = f->st.data[list].writers; w != nullptr;
                     w = w->next) {
                    if (w->task_idx == task_idx) {
                        smt_forget_arr_ref_if(f, list, false, w->ref, w->active, jwhy);
                    }
                }
            }
            const char *mjwhy = "depends on a map written by a joined task";
            for (uint32_t mi = 0; mi < e->prog->nmaps; mi++) {
                for (const smt_writer_t *w = f->st.mlen[mi].writers; w != nullptr; w = w->next) {
                    if (w->task_idx == task_idx) {
                        smt_forget_map_ref_if(f, mi, w->ref, w->active, mjwhy);
                    }
                }
            }
            smt_remove_task_writers(e, &f->st, task_idx);
        }
        if (is_symbolic && hterm != nullptr) {
            smt_narrow_joined_writers(f, hterm, task_idx);
        }
        if (in->result != IR_VAL_NONE) {
            if (has_outcome) {
                f->vals[in->result] = outcome;
            } else {
                smt_sym_t res = unknown(e, in->type,
                                        inv_why != nullptr ? inv_why
                                                           : "depends on the result of a task");
                const char *lossy =
                    smt_facts(e, &f->st, res.term, in->type, SMT_FACT_INVARIANTS, f->pc);
                f->st.doubt = either(f->st.doubt, lossy);
                f->vals[in->result] = res;
            }
        }
        return;
    }

    if (hterm != nullptr) {
        smt_narrow_joined_writers(f, hterm, UINT32_MAX);
    }

    if (in->result != IR_VAL_NONE) {
        smt_sym_t res = unknown(e, in->type, "depends on the result of an unknown task handle");
        const char *lossy = smt_facts(e, &f->st, res.term, in->type, SMT_FACT_INVARIANTS, f->pc);
        f->st.doubt = either(f->st.doubt, lossy);
        f->vals[in->result] = res;
    }
}

void smt_join_frame_enter(smt_frame_t *f, const ir_inst_t *in) {
    smt_enc_t *e = f->e;
    smt_jframe_t *jf = arena_new(e->arena, smt_jframe_t);
    if (jf == nullptr) {
        e->script->oom = true;
        return;
    }
    *jf = (smt_jframe_t){
        .scope_id = in->scope_id,
        .uid = ++e->frame_uids,
        .prev = f->st.join_frames,
    };
    f->st.join_frames = jf;
}

void smt_join_frame_exit(smt_frame_t *f, const ir_inst_t *in) {
    smt_enc_t *e = f->e;
    const ir_module_t *mod = e->prog->mod;
    uint32_t frame_uid = UINT32_MAX;
    if (f->st.join_frames != nullptr && f->st.join_frames->scope_id == in->scope_id) {
        frame_uid = f->st.join_frames->uid;
        f->st.join_frames = f->st.join_frames->prev;
    }

    /* Re-forget lists written by opaque/synthetic writers owned by this join frame. */
    if (frame_uid != UINT32_MAX) {
        for (uint32_t list = 0; list < e->prog->nlists; list++) {
            for (const smt_writer_t *w = f->st.len[list].writers; w != nullptr; w = w->next) {
                bool synthetic =
                    w->task_idx == UINT32_MAX ||
                    (w->task_idx < e->tasks.len && e->tasks.items[w->task_idx].target_id >= mod->fns.len);
                if (synthetic && w->frame_uid == frame_uid) {
                    smt_forget_arr_ref_if(f, list, true, w->ref, w->active,
                                          "depends on a list written by a task in this join block");
                    smt_invalidate_tasks(f, list, w->ref,
                                         "depends on a list written by a task in this join block");
                }
            }
            for (const smt_writer_t *w = f->st.data[list].writers; w != nullptr; w = w->next) {
                bool synthetic =
                    w->task_idx == UINT32_MAX ||
                    (w->task_idx < e->tasks.len && e->tasks.items[w->task_idx].target_id >= mod->fns.len);
                if (synthetic && w->frame_uid == frame_uid) {
                    smt_forget_arr_ref_if(f, list, false, w->ref, w->active,
                                          "depends on a list written by a task in this join block");
                    smt_invalidate_tasks(f, list, w->ref,
                                         "depends on a list written by a task in this join block");
                }
            }
        }
        for (uint32_t mi = 0; mi < e->prog->nmaps; mi++) {
            for (const smt_writer_t *w = f->st.mlen[mi].writers; w != nullptr; w = w->next) {
                bool synthetic =
                    w->task_idx == UINT32_MAX ||
                    (w->task_idx < e->tasks.len &&
                     e->tasks.items[w->task_idx].target_id >= mod->fns.len);
                if (synthetic && w->frame_uid == frame_uid) {
                    smt_forget_map_ref_if(f, mi, w->ref, w->active,
                                          "depends on a map written by a task in this join block");
                    smt_invalidate_map_tasks(
                        f, mi, w->ref, "depends on a map written by a task in this join block");
                }
            }
        }
        smt_remove_frame_writers(e, &f->st, frame_uid);
    }

    /* Re-forget any lists written by unjoined tasks owned by this join frame. */
    uint32_t nfallible = 0;
    smt_task_rec_t *only_fallible = nullptr;
    for (size_t i = 0; i < e->tasks.len; i++) {
        smt_task_rec_t *rec = &e->tasks.items[i];
        if (frame_uid == UINT32_MAX || rec->frame_id != frame_uid || rec->joined) {
            continue;
        }
        rec->joined = true;
        if (rec->target_id >= mod->fns.len) {
            continue;
        }
        const ir_fn_t *target = &mod->fns.items[rec->target_id];
        forget_task_writes(f, target, rec->caps, rec->ncaps, UINT32_MAX, UINT32_MAX,
                           "depends on a list written by a task in this join block");
        if (target->task_err_type != TYPE_NEVER) {
            nfallible++;
            only_fallible = rec;
        }
    }

    if (in->result == IR_VAL_NONE || in->type == TYPE_UNIT) {
        return;
    }

    smt_sym_t res = {.term = smt_declare(e, in->type),
                     .doubt = "depends on whether a spawned task failed"};
    const char *lossy = smt_facts(e, &f->st, res.term, in->type, SMT_FACT_INVARIANTS, f->pc);
    f->st.doubt = either(f->st.doubt, lossy);

    /*
     * When exactly one unjoined fallible task belongs to this join block and
     * its outcome was modeled, tie the join-frame exit result directly to it
     * so its error postcondition (or proven success) flows past the join block.
     */
    const result_sig_t *rs = type_result_sig(mod->types, in->type);
    if (nfallible == 1 && only_fallible != nullptr && only_fallible->has_outcome &&
        only_fallible->outcome.term != nullptr && rs != nullptr) {
        const ir_fn_t *t = &mod->fns.items[only_fallible->target_id];
        if (t->task_err_type == rs->err) {
            const char *res_is_err = smt_fmt(e->arena, "((_ is %s) %s)",
                                             smt_variant_cons(e, in->type, 1), res.term);
            const char *res_err_v = smt_fmt(e->arena, "(%s %s)",
                                            smt_variant_field(e, in->type, 1), res.term);
            if (t->task_ok_type == TYPE_NEVER) {
                smt_assume(e, f->pc, res_is_err);
                smt_assume(e, f->pc, smt_fmt(e->arena, "(= %s %s)", res_err_v,
                                             only_fallible->outcome.term));
                res.doubt = only_fallible->outcome.doubt;
            } else if (type_is_result(mod->types, t->return_type)) {
                const char *t_is_err = smt_fmt(e->arena, "((_ is %s) %s)",
                                               smt_variant_cons(e, t->return_type, 1),
                                               only_fallible->outcome.term);
                const char *t_err_v = smt_fmt(e->arena, "(%s %s)",
                                              smt_variant_field(e, t->return_type, 1),
                                              only_fallible->outcome.term);
                smt_assume(e, f->pc, smt_fmt(e->arena, "(= %s %s)", res_is_err, t_is_err));
                smt_assume(e, smt_and(e, f->pc, res_is_err),
                           smt_fmt(e->arena, "(= %s %s)", res_err_v, t_err_v));
                res.doubt = only_fallible->outcome.doubt;
            }
        }
    }
    f->vals[in->result] = res;
}
