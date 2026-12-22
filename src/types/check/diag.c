/*
 * types/check/diag.c - Instantiation signatures, call-stack notes, and
 * diagnostic merging.
 */

#include "types/check/internal.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "modules/loader.h"

/*
 * The name and argument types of `inst` for a note, `add(i64, f64)`, in
 * the check arena; "this function" stands in for a missing name. NULL on
 * OOM.
 */
static char *inst_signature(checker_t *k, const fn_instance_t *inst) {
    const fn_info_t *info = ck_inst_info(k, inst);
    char unnamed[32];
    const char *name = info->name.ptr;
    size_t name_len = info->name.len;
    if (name_len == 0) {
        int wrote = snprintf(unnamed, sizeof unnamed, "<fn#%" PRIu32 ">", info->node);
        name = unnamed;
        name_len = wrote > 0 ? (size_t)wrote : 0;
    }
    char buf[32];
    size_t len = name_len + 2;
    for (uint32_t i = 0; i < inst->key.nargs; i++) {
        len += strlen(ck_tname(k, inst->key.args[i], buf)) + (i > 0 ? 2 : 0);
    }
    char *out = arena_alloc(k->c->arena, len + 1);
    if (out == nullptr) {
        return nullptr;
    }
    size_t at = name_len;
    memcpy(out, name, name_len);
    out[at++] = '(';
    for (uint32_t i = 0; i < inst->key.nargs; i++) {
        if (i > 0) {
            out[at++] = ',';
            out[at++] = ' ';
        }
        const char *type = ck_tname(k, inst->key.args[i], buf);
        size_t type_len = strlen(type);
        memcpy(out + at, type, type_len);
        at += type_len;
    }
    out[at++] = ')';
    out[at] = '\0';
    return out;
}

/* The instance that created `inst`, or NULL for `<main>`. */
static const fn_instance_t *caller_of(const checker_t *k, const fn_instance_t *inst) {
    return inst->caller == INSTANCE_NONE ? nullptr : k->c->instances.items[inst->caller];
}

/*
 * Appends to check_t.notes the note under entry `diag` of the caller's
 * list for the call that created `at`: "in add(i64, f64), called here",
 * and with `skipped` > 0 how many calls of the chain it leaves out.
 */
static void add_note(checker_t *k, const fn_instance_t *at, size_t diag, uint32_t skipped) {
    /* Nothing calls a shape invariant: the diagnostic is already at it. */
    if (ck_is_invariant(k, at->key.fn.node)) {
        return;
    }
    char *signature = inst_signature(k, at);
    diag_array_t one = {0};
    bool ok = signature != nullptr &&
              (skipped == 0
                   ? types_report(k->c->arena, &one, k->c->ast, at->called_at,
                                  "in %s, called here", signature)
                   : types_report(k->c->arena, &one, k->c->ast, at->called_at,
                                  "in %s, called here; %" PRIu32 " call%s in between %s not shown",
                                  signature, skipped, skipped == 1 ? "" : "s",
                                  skipped == 1 ? "is" : "are"));
    if (!ok || !array_push(k->c->arena, &k->c->notes,
                           ((check_note_t){.diag = diag, .note = one.items[0]}))) {
        ck_set_oom(k);
    }
}

/*
 * Appends the notes under entry `diag` of the caller's list, a diagnostic
 * of `inst`: one per call on the chain that created `inst`, innermost
 * first, at most CHECK_MAX_NOTES (see "Notes" in types/check.h). None for
 * `<main>` or NULL. The chain is walked only as far as it is shown, and
 * its outermost call is found through fn_instance_t.outer.
 */
void ck_add_notes(checker_t *k, const fn_instance_t *inst, size_t diag) {
    if (inst == nullptr || ck_is_main(inst)) {
        return;
    }
    uint32_t shown = inst->chain <= CHECK_MAX_NOTES ? inst->chain : CHECK_MAX_NOTES - 1;
    const fn_instance_t *at = inst;
    for (uint32_t i = 0; i < shown && at != nullptr && !k->c->oom; i++) {
        add_note(k, at, diag, 0);
        at = caller_of(k, at);
    }
    if (shown < inst->chain && !k->c->oom) {
        add_note(k, k->c->instances.items[inst->outer], diag, inst->chain - shown - 1);
    }
}

/*
 * Appends `list` to `out`, skipping a diagnostic whose offset and message
 * were already appended. A function specialized twice can report the same
 * type error from both instances; it is shown once, with the notes of the
 * instance it came from first. Each appended diagnostic's notes name the
 * instance `from_each` gives for it (an instance id per entry of `list`),
 * or else `from`.
 */
void ck_merge_diags(checker_t *k, map_t *seen, const diag_array_t *list,
                        const instance_id_array_t *from_each, const fn_instance_t *from,
                        diag_array_t *out) {
    for (size_t i = 0; i < list->len && !k->c->oom; i++) {
        const diag_t *diag = &list->items[i];
        size_t len = strlen(diag->message);
        size_t key_len = sizeof diag->offset + len;
        char small[256];
        char *key = key_len <= sizeof small ? small : arena_alloc(k->c->arena, key_len);
        if (key == nullptr) {
            ck_set_oom(k);
            return;
        }
        memcpy(key, &diag->offset, sizeof diag->offset);
        memcpy(key + sizeof diag->offset, diag->message, len);
        str_t slice = {.ptr = key, .len = key_len};
        if (map_has(seen, slice)) {
            continue;
        }
        if (!map_put(seen, slice, nullptr) || !array_push(k->c->arena, out, *diag)) {
            ck_set_oom(k);
            return;
        }
        const fn_instance_t *origin = from;
        if (from_each != nullptr && i < from_each->len && from_each->items[i] != INSTANCE_NONE) {
            origin = k->c->instances.items[from_each->items[i]];
        }
        ck_add_notes(k, origin, out->len - 1);
    }
}

