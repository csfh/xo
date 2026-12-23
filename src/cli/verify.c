/*
 * cli/verify.c - `xo verify`: contracts and runtime safety, proven.
 *
 * Every function instance of the user's own modules is encoded on its own
 * and each of its obligations put to the solver. A function is `ok` when all
 * are proven, `FAIL` when one has a counterexample, and `unknown` otherwise.
 * Only an `ok` is cached: its key covers the function's content hash, the
 * whole script, and the solver.
 */

#include "cli/internal.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cache/cache.h"
#include "smt/smt.h"

static constexpr uint32_t DEFAULT_TIMEOUT_MS = 2000;

typedef struct options_t {
    const char *path;
    uint32_t timeout_ms;
    bool emit_smt;
    bool use_cache;
} options_t;

typedef enum : uint8_t {
    VERDICT_OK,
    VERDICT_UNKNOWN,
    VERDICT_FAIL,
} verdict_t;

typedef array_t(const char *) lines_t;

typedef struct verify_t {
    arena_t *arena;
    const options_t *opt;
    const check_t *check;
    const ir_module_t *ir;
    smt_solver_t solver;
    uint32_t count[3]; /* per verdict */
    bool oom;
} verify_t;

[[gnu::format(printf, 2, 3)]] static const char *format(arena_t *arena, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    va_list copy;
    va_copy(copy, ap);
    int n = vsnprintf(nullptr, 0, fmt, copy);
    va_end(copy);
    char *buf = n < 0 ? nullptr : arena_alloc(arena, (size_t)n + 1);
    if (buf != nullptr) {
        (void)vsnprintf(buf, (size_t)n + 1, fmt, ap);
    }
    va_end(ap);
    return buf != nullptr ? buf : "";
}

/* ---- Names ---- */

/* "file:line" of `node`, the file without its directories. */
static const char *source_line(void *ctx, node_id_t node) {
    const verify_t *v = ctx;
    const ast_t *ast = v->check->ast;
    const ast_node_t *n = ast_get(ast, node);
    const token_t *tok = n != nullptr ? ast_token(ast, n->first_token) : nullptr;
    const char *path = module_path_for_node(v->check->names.mods, node, v->opt->path);
    const char *slash = strrchr(path, '/');
    return format(v->arena, "%s:%" PRIu32, slash != nullptr ? slash + 1 : path,
                  tok != nullptr ? tok->line : 0);
}

/* True when `node` is in a standard library module. */
static bool from_std(const verify_t *v, node_id_t node) {
    const module_graph_t *mods = v->check->names.mods;
    if (mods == nullptr || node == NODE_NONE) {
        return false;
    }
    for (size_t i = 0; i < mods->file_spans.len; i++) {
        const mod_src_span_t *span = &mods->file_spans.items[i];
        if (node >= span->node_lo && node < span->node_hi) {
            return span->mod_id < mods->modules.len &&
                   mods->modules.items[span->mod_id].is_std;
        }
    }
    return false;
}

static const char *type_label(const verify_t *v, type_id_t type, uint32_t depth) {
    const type_table_t *types = v->ir->types;
    if (depth > 3) {
        return "...";
    }
    if (type_is_list(types, type)) {
        return format(v->arena, "[%s]",
                      type_label(v, type_list_elem(types, type), depth + 1));
    }
    if (type_is_map(types, type)) {
        const map_sig_t *ms = type_map_sig(types, type);
        return format(v->arena, "map(%s, %s)", type_label(v, ms->key, depth + 1),
                      type_label(v, ms->val, depth + 1));
    }
    if (type_is_option(types, type)) {
        return format(v->arena, "option(%s)",
                      type_label(v, type_option_elem(types, type), depth + 1));
    }
    if (type_is_tuple(types, type)) {
        const tuple_sig_t *ts = type_tuple_sig(types, type);
        const char *s = "(";
        for (uint32_t i = 0; ts != nullptr && i < ts->nelems; i++) {
            s = format(v->arena, "%s%s%s", s, i > 0 ? ", " : "",
                       type_label(v, ts->elems[i], depth + 1));
        }
        return format(v->arena, "%s)", s);
    }
    if (type_is_union(types, type)) {
        const union_sig_t *us = type_union_sig(types, type);
        const char *s = "union(";
        for (uint32_t i = 0; us != nullptr && i < us->nvariants; i++) {
            s = format(v->arena, "%s%s%s", s, i > 0 ? ", " : "",
                       type_label(v, us->variants[i], depth + 1));
        }
        return format(v->arena, "%s)", s);
    }
    if (type_is_shape(types, type)) {
        str_t name = v->ir->shapes->items[type_shape_id(types, type)].name;
        return format(v->arena, "%.*s", STR_ARG(name));
    }
    if (type_is_result(types, type)) {
        const result_sig_t *rs = type_result_sig(types, type);
        return format(v->arena, "result(%s, %s)", type_label(v, rs->ok, depth + 1),
                      type_label(v, rs->err, depth + 1));
    }
    if (type_is_task(types, type)) {
        const task_sig_t *ts = type_task_sig(types, type);
        return format(v->arena, "task(%s, %s)", type_label(v, ts->ok, depth + 1),
                      type_label(v, ts->err, depth + 1));
    }
    if (type == TYPE_NEVER) {
        return "never";
    }
    const type_t *t = type_get(types, type);
    if (t != nullptr && (t->kind == TYPE_KIND_FN || t->kind == TYPE_KIND_CLOSURE)) {
        return "fn";
    }
    char buf[32];
    return format(v->arena, "%s", type_name(types, type, buf, sizeof buf));
}

/* `name(types)`, a method's receiver left out. */
static const char *fn_label(const verify_t *v, const ir_fn_t *fn) {
    if (fn->id == 0) {
        return "main";
    }
    str_t name = fn->name.len > 0 ? fn->name : STR("fn");
    const char *label = format(v->arena, "%.*s(", STR_ARG(name));
    for (uint32_t i = fn->is_method ? 1 : 0; i < fn->nparams; i++) {
        label = format(v->arena, "%s%s%s", label, label[strlen(label) - 1] == '(' ? "" : ", ",
                       type_label(v, fn->slots.items[fn->params[i]].type, 0));
    }
    return format(v->arena, "%s)", label);
}

/* ---- Counterexamples ---- */

/*
 * The character written by the `\u` escape at `p`, "\uXXXX" or "\u{X...}"; the
 * escape's length, or 0 when there is none.
 */
static size_t read_escape(const char *p, size_t n, uint32_t *code) {
    if (n < 3 || p[0] != '\\' || p[1] != 'u') {
        return 0;
    }
    bool braced = p[2] == '{';
    size_t i = braced ? 3 : 2;
    size_t end = braced ? i + 5 : i + 4;
    size_t start = i;
    *code = 0;
    for (; i < n && i < end; i++) {
        const char *digits = "0123456789abcdef";
        const char *at = strchr(digits, p[i] >= 'A' && p[i] <= 'F' ? p[i] - 'A' + 'a' : p[i]);
        if (at == nullptr || *at == '\0') {
            break;
        }
        *code = *code * 16 + (uint32_t)(at - digits);
    }
    if (braced) {
        return i > start && i < n && p[i] == '}' ? i + 1 : 0;
    }
    return i == end ? i : 0;
}

/* True when `s` is well-formed enough UTF-8 to print as it is. */
static bool is_utf8(const unsigned char *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        uint32_t more = s[i] < 0x80             ? 0
                        : (s[i] & 0xE0) == 0xC0 ? 1
                        : (s[i] & 0xF0) == 0xE0 ? 2
                        : (s[i] & 0xF8) == 0xF0 ? 3
                                                : UINT32_MAX;
        if (more == UINT32_MAX || more >= n - i) {
            return false;
        }
        for (; more > 0; more--) {
            if ((s[++i] & 0xC0) != 0x80) {
                return false;
            }
        }
    }
    return true;
}

/*
 * The SMT-LIB string literal `lit`, `n` long, as an xo literal: '...' when
 * that can say it, else "..." with escapes. A character is one byte, as
 * smt_str_literal() writes it; a larger one stays an escape.
 */
static const char *show_string(const verify_t *v, const char *lit, size_t n) {
    unsigned char *bytes = arena_alloc(v->arena, n + 1);
    char *out = arena_alloc(v->arena, 4 * n + 3);
    if (bytes == nullptr || out == nullptr) {
        return lit;
    }
    size_t len = 0;
    for (size_t i = 1; i + 1 < n; i++) {
        uint32_t code = 0;
        size_t escape = read_escape(lit + i, n - 1 - i, &code);
        if (escape > 0 && code <= 0xFF) {
            bytes[len++] = (unsigned char)code;
            i += escape - 1;
            continue;
        }
        bytes[len++] = (unsigned char)lit[i];
        /* "" is one quote. */
        i += lit[i] == '"' && i + 2 < n && lit[i + 1] == '"' ? 1 : 0;
    }

    bool utf8 = is_utf8(bytes, len);
    bool plain = utf8;
    for (size_t i = 0; i < len; i++) {
        plain = plain && bytes[i] >= 0x20 && bytes[i] != 0x7F && bytes[i] != '\'';
    }
    size_t at = 0;
    out[at++] = plain ? '\'' : '"';
    for (size_t i = 0; i < len; i++) {
        unsigned char ch = bytes[i];
        char name = ch == '\n' ? 'n' : ch == '\t' ? 't' : ch == '\r' ? 'r' : '\0';
        if (!plain && (name != '\0' || ch == '"' || ch == '\\' || ch == '{' || ch == '}')) {
            out[at++] = '\\';
            out[at++] = (char)(name != '\0' ? name : ch);
        } else if (!plain && (ch < 0x20 || ch == 0x7F || (ch >= 0x80 && !utf8))) {
            at += (size_t)snprintf(out + at, 5, "\\x%02x", ch);
        } else {
            out[at++] = (char)ch;
        }
    }
    out[at++] = plain ? '\'' : '"';
    out[at] = '\0';
    return out;
}

/* A model value as xo writes it. */
static const char *show_value(const verify_t *v, smt_show_t show, const char *value) {
    if (show == SMT_SHOW_BOOL) {
        return strcmp(value, "true") == 0 ? "|" : "_";
    }
    if (show == SMT_SHOW_STR) {
        /* Anything but a literal is the solver's own expression: as it is. */
        size_t n = strlen(value);
        bool literal = n >= 2 && value[0] == '"' && value[n - 1] == '"';
        return literal ? show_string(v, value, n) : value;
    }
    if (strncmp(value, "(- ", 3) == 0) {
        return format(v->arena, "-%.*s", (int)strcspn(value + 3, ")"), value + 3);
    }
    return value;
}

static const char *counterexample(const verify_t *v, const smt_obligation_t *ob,
                                  const char *model) {
    const char *text = nullptr;
    for (size_t i = 0; i < ob->watch.len; i++) {
        const smt_watch_t *w = &ob->watch.items[i];
        const char *value =
            smt_model_value(v->arena, model, format(v->arena, "cex.%zu", i));
        if (value == nullptr) {
            continue;
        }
        if (w->len_at != UINT32_MAX) {
            const char *len = smt_model_value(v->arena, model,
                                              format(v->arena, "cex.%" PRIu32, w->len_at));
            if (len == nullptr || strtoull(len, nullptr, 10) <= w->index) {
                continue;
            }
        }
        text = format(v->arena, "%s%s%s = %s", text != nullptr ? text : "",
                      text != nullptr ? ", " : "", w->label, show_value(v, w->show, value));
    }
    return text;
}

/* ---- One function ---- */

static void add_line(verify_t *v, lines_t *lines, const char *line) {
    if (!array_push(v->arena, lines, line)) {
        v->oom = true;
    }
}

/* What the solver makes of obligation `i`; anything not proven is told. */
static verdict_t check_obligation(verify_t *v, const smt_program_t *prog,
                                  const smt_script_t *script, size_t i, lines_t *lines) {
    const smt_obligation_t *ob = &script->obligations.items[i];
    const char *note = ob->note != nullptr ? format(v->arena, ", %s", ob->note) : "";
    const char *where = format(v->arena, "%s%s", ob->what, note);
    if (ob->unsupported != nullptr) {
        add_line(v, lines, format(v->arena, "  %s: %s", where, ob->unsupported));
        return VERDICT_UNKNOWN;
    }
    size_t len = 0;
    const char *text = smt_obligation_script(v->arena, script, i, false, &len);
    if (text == nullptr) {
        v->oom = true;
        return VERDICT_UNKNOWN;
    }
    const char *output = "";
    smt_verdict_t answer = smt_solve(&v->solver, text, len, &output);
    const char *doubt = ob->doubt;
    if (answer == SMT_SAT && doubt == nullptr && ob->apart != nullptr) {
        /* A counterexample that needs a call to return a list it never got
         * is not one: only what is left without that is a failure. */
        text = smt_obligation_script(v->arena, script, i, true, &len);
        if (text == nullptr) {
            v->oom = true;
            return VERDICT_UNKNOWN;
        }
        smt_verdict_t again = smt_solve(&v->solver, text, len, &output);
        if (again == SMT_UNSAT) {
            doubt = "depends on a call returning a list it was never given";
        } else if (again != SMT_SAT) {
            doubt = "may depend on a call returning a list it was never given, which the "
                    "solver could not decide";
        }
    }
    switch (answer) {
    case SMT_UNSAT:
        return VERDICT_OK;
    case SMT_SAT: {
        if (doubt != nullptr) {
            add_line(v, lines, format(v->arena, "  %s: cannot be proven; it %s", where,
                                      doubt));
            return VERDICT_UNKNOWN;
        }
        size_t model_len = strlen(output);
        char *saved_model = arena_alloc(v->arena, model_len + 1);
        arena_t *run_arena = arena_create(64 * 1024);
        if (saved_model == nullptr || run_arena == nullptr) {
            if (run_arena != nullptr) {
                arena_destroy(run_arena);
            }
            v->oom = true;
            return VERDICT_UNKNOWN;
        }
        memcpy(saved_model, output, model_len + 1);
        const char *model = saved_model;
        smt_run_t ran =
            smt_run_counterexample(run_arena, prog, script, i, &v->solver, v->arena, &model);
        arena_destroy(run_arena);
        if (ran == SMT_RUN_PASSED) {
            add_line(v, lines,
                     format(v->arena,
                            "  %s: cannot be proven; the counterexample did not fail when run",
                            where));
            return VERDICT_UNKNOWN;
        }
        if (ran == SMT_RUN_INCONCLUSIVE) {
            add_line(v, lines,
                     format(v->arena,
                            "  %s: cannot be proven; the counterexample could not be run",
                            where));
            return VERDICT_UNKNOWN;
        }
        add_line(v, lines, format(v->arena, "  %s%s", ob->broken, note));
        const char *values = counterexample(v, ob, model);
        if (values != nullptr) {
            add_line(v, lines, format(v->arena, "    counterexample: %s", values));
        }
        return VERDICT_FAIL;
    }
    case SMT_TIMEOUT:
        add_line(v, lines, format(v->arena, "  %s: the solver timed out (%" PRIu32 " ms)",
                                  where, v->opt->timeout_ms));
        return VERDICT_UNKNOWN;
    case SMT_UNKNOWN:
        add_line(v, lines, format(v->arena, "  %s: the solver could not decide", where));
        return VERDICT_UNKNOWN;
    case SMT_FAILED:
        add_line(v, lines, format(v->arena, "  %s: the solver failed%s%s", where,
                                  *output != '\0' ? ": " : "", output));
        return VERDICT_UNKNOWN;
    }
    return VERDICT_UNKNOWN;
}

static void hash_text(xo_blake3_t *h, const char *text, size_t len) {
    uint64_t n = len;
    xo_blake3_update(h, &n, sizeof n);
    xo_blake3_update(h, text, len);
}

static void proof_key(const verify_t *v, const uint8_t fn_hash[XO_BLAKE3_OUT_LEN],
                      const smt_script_t *script, uint8_t key[XO_BLAKE3_OUT_LEN]) {
    xo_blake3_t h;
    xo_blake3_init(&h);
    uint32_t version = XO_SMT_ENCODER_VERSION;
    xo_blake3_update(&h, &version, sizeof version);
    xo_blake3_update(&h, fn_hash, XO_BLAKE3_OUT_LEN);
    hash_text(&h, script->prelude, script->prelude_len);
    hash_text(&h, script->body, script->body_len);
    for (size_t i = 0; i < script->obligations.len; i++) {
        const smt_obligation_t *ob = &script->obligations.items[i];
        uint64_t pos = ob->pos;
        xo_blake3_update(&h, &pos, sizeof pos);
        hash_text(&h, ob->pc, strlen(ob->pc));
        hash_text(&h, ob->goal, strlen(ob->goal));
    }
    hash_text(&h, v->solver.version, strlen(v->solver.version));
    xo_blake3_final(&h, key);
}

static void report(verify_t *v, verdict_t verdict, const char *label, const char *tail,
                   const lines_t *lines) {
    static const char *const words[] = {"ok", "unknown", "FAIL"};
    v->count[verdict]++;
    printf("%-7s %s%s\n", words[verdict], label, tail);
    for (size_t i = 0; lines != nullptr && i < lines->len; i++) {
        printf("%s\n", lines->items[i]);
    }
}

static void verify_function(verify_t *v, smt_program_t *prog, uint32_t id,
                            const uint8_t fn_hash[XO_BLAKE3_OUT_LEN]) {
    const ir_fn_t *fn = &v->ir->fns.items[id];
    smt_script_t *script = smt_encode_function(prog, id);
    if (script == nullptr) {
        v->oom = true;
        return;
    }
    size_t n = script->obligations.len;
    /* The file's own statements are only worth a line when they can go wrong. */
    if (id == 0 && n == 0) {
        return;
    }
    const char *label = fn_label(v, fn);
    if (v->opt->emit_smt) {
        size_t len = 0;
        const char *text = smt_full_script(v->arena, script, &len);
        if (text == nullptr) {
            v->oom = true;
            return;
        }
        printf("; ==== %s ====\n", label);
        fwrite(text, 1, len, stdout);
        printf("(reset)\n");
        return;
    }
    uint8_t key[XO_BLAKE3_OUT_LEN];
    proof_key(v, fn_hash, script, key);
    const char *count = format(v->arena, ": %zu obligation%s", n, n == 1 ? "" : "s");
    if (n > 0 && v->opt->use_cache && xo_cache_has_proof(v->arena, key)) {
        report(v, VERDICT_OK, label, format(v->arena, "%s (cached)", count), nullptr);
        return;
    }
    verdict_t verdict = VERDICT_OK;
    lines_t lines = {0};
    for (size_t i = 0; i < n && !v->oom; i++) {
        verdict_t one = check_obligation(v, prog, script, i, &lines);
        verdict = one > verdict ? one : verdict;
    }
    if (verdict == VERDICT_OK && n > 0 && v->opt->use_cache && !v->oom) {
        (void)xo_cache_put_proof(v->arena, key);
    }
    report(v, verdict, label, verdict == VERDICT_OK ? count : "", &lines);
}

/*
 * A function no call reaches is never type-checked, so its contracts and
 * loop invariants were not looked at: say so instead of passing them over.
 */
static void report_uncalled(verify_t *v) {
    const ast_t *ast = v->check->ast;
    const resolve_t *names = &v->check->names;
    bool *told = arena_alloc_zeroed(v->arena, names->fns.len + 1);
    bool *invariant = arena_alloc_zeroed(v->arena, ast->nodes.len + 1);
    if (told == nullptr || invariant == nullptr) {
        v->oom = true;
        return;
    }
    for (size_t i = 0; i < v->ir->clauses.len; i++) {
        const ir_clause_t *c = &v->ir->clauses.items[i];
        if (c->kind == IR_CLAUSE_SHAPE) {
            invariant[c->node] = true;
        }
    }
    for (node_id_t id = 0; id < ast->nodes.len; id++) {
        if (ast_get(ast, id)->kind != AST_CONTRACT || invariant[id] || from_std(v, id)) {
            continue;
        }
        /* The innermost function holding the clause. */
        size_t found = SIZE_MAX;
        for (size_t i = 0; i < names->fns.len; i++) {
            const fn_info_t *info = &names->fns.items[i];
            const ast_node_t *node = ast_get(ast, info->node);
            if (node == nullptr || node->kind != AST_FUNCTION || id < info->lo ||
                id > info->hi) {
                continue;
            }
            if (found == SIZE_MAX ||
                info->hi - info->lo < names->fns.items[found].hi - names->fns.items[found].lo) {
                found = i;
            }
        }
        if (found == SIZE_MAX || told[found]) {
            continue;
        }
        told[found] = true;
        const fn_info_t *info = &names->fns.items[found];
        bool instantiated = false;
        for (size_t i = 0; i < v->ir->fns.len; i++) {
            instantiated = instantiated || v->ir->fns.items[i].node == info->node;
        }
        if (instantiated) {
            continue;
        }
        const char *label = info->name.len > 0 ? format(v->arena, "%.*s", STR_ARG(info->name))
                                               : "a function";
        const char *why = format(v->arena,
                                 "%s: never called, so it is not type-checked or verified",
                                 source_line(v, info->node));
        if (v->opt->emit_smt) {
            printf("; %s: %s\n", label, why);
            continue;
        }
        lines_t lines = {0};
        add_line(v, &lines, format(v->arena, "  %s", why));
        report(v, VERDICT_UNKNOWN, label, "", &lines);
    }
}

/*
 * A shape invariant is proven where values are built, so one of a shape that
 * no code builds was not looked at.
 */
static void report_unbuilt(verify_t *v) {
    const resolve_t *names = &v->check->names;
    bool *checked = arena_alloc_zeroed(v->arena, v->check->ast->nodes.len + 1);
    if (checked == nullptr) {
        v->oom = true;
        return;
    }
    for (size_t f = 0; f < v->ir->fns.len; f++) {
        const ir_fn_t *fn = &v->ir->fns.items[f];
        for (size_t i = 0; i < fn->insts.len; i++) {
            const ir_inst_t *in = &fn->insts.items[i];
            if (in->op == IR_CHECK) {
                checked[v->ir->clauses.items[in->check.clause].node] = true;
            }
        }
    }
    for (size_t s = 0; s < names->shapes.len; s++) {
        const shape_info_t *shape = &names->shapes.items[s];
        node_list_t clauses = resolve_shape_invariants(names, (shape_id_t)s);
        if (clauses.len == 0 || checked[clauses.items[0]] || from_std(v, shape->decl)) {
            continue;
        }
        const char *label = format(v->arena, "%.*s", STR_ARG(shape->name));
        const char *why = format(v->arena, "%s: never built, so its invariant is not verified",
                                 source_line(v, shape->decl));
        if (v->opt->emit_smt) {
            printf("; %s: %s\n", label, why);
            continue;
        }
        lines_t lines = {0};
        add_line(v, &lines, format(v->arena, "  %s", why));
        report(v, VERDICT_UNKNOWN, label, "", &lines);
    }
}

/* Every function of `v`, then the totals; the exit status. */
static int verify_module(verify_t *v) {
    arena_t *arena = v->arena;
    const options_t *opt = v->opt;
    const ir_module_t *ir = v->ir;
    uint8_t (*hashes)[XO_BLAKE3_OUT_LEN] = nullptr;
    smt_program_t *prog = smt_program_new(arena, ir, source_line, v);
    if (prog == nullptr || !xo_cli_compute_fn_hashes(arena, ir, &hashes)) {
        fprintf(stderr, "xo verify: out of memory\n");
        return 1;
    }
    for (uint32_t id = 0; id < ir->fns.len && !v->oom; id++) {
        const ir_fn_t *fn = &ir->fns.items[id];
        const ast_node_t *node = ast_get(v->check->ast, fn->node);
        /* Shape invariants are proven where values are built; tasks where spawned. */
        if (fn->is_task || (node != nullptr && node->kind == AST_CONTRACT) ||
            from_std(v, fn->node)) {
            continue;
        }
        verify_function(v, prog, id, hashes[id]);
        fflush(stdout);
    }
    report_uncalled(v);
    report_unbuilt(v);
    if (v->oom) {
        fprintf(stderr, "xo verify: out of memory\n");
        return 1;
    }
    if (opt->emit_smt) {
        return 0;
    }
    uint32_t failed = v->count[VERDICT_FAIL];
    uint32_t unknown = v->count[VERDICT_UNKNOWN];
    printf("%" PRIu32 " ok, %" PRIu32 " failed, %" PRIu32 " unknown\n", v->count[VERDICT_OK],
           failed, unknown);
    return failed > 0 || unknown > 0 ? 1 : 0;
}

static int verify_file(arena_t *arena, const options_t *opt) {
    check_t *check = nullptr;
    ir_module_t ir = {0};
    if (xo_cli_compile_to_checked_ir(arena, "verify", opt->path, &check, &ir) != 0) {
        return 1;
    }
    verify_t v = {.arena = arena, .opt = opt, .check = check, .ir = &ir};
    const char *error = nullptr;
    if (!opt->emit_smt && !smt_solver_start(arena, opt->timeout_ms, &v.solver, &error)) {
        fprintf(stderr, "xo verify: %s\n", error);
        return 1;
    }
    int status = verify_module(&v);
    smt_solver_stop(&v.solver);
    return status;
}

int xo_cli_cmd_verify(int argc, char **argv) {
    options_t opt = {.timeout_ms = DEFAULT_TIMEOUT_MS, .use_cache = true};
    const char *problem = nullptr;
    for (int i = 0; i < argc && problem == nullptr; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "--emit-smt") == 0) {
            opt.emit_smt = true;
        } else if (strcmp(arg, "--no-cache") == 0) {
            opt.use_cache = false;
        } else if (strcmp(arg, "--timeout") == 0) {
            uint64_t ms = 0;
            if (i + 1 >= argc || !xo_cli_parse_u64_arg(argv[i + 1], false, &ms) ||
                ms > 3600000) {
                problem = "--timeout takes milliseconds, from 1 to 3600000";
            } else {
                opt.timeout_ms = (uint32_t)ms;
                i++;
            }
        } else if (arg[0] == '-' && arg[1] != '\0') {
            problem = "unknown option";
        } else if (opt.path != nullptr) {
            problem = "expected exactly one <file>";
        } else {
            opt.path = arg;
        }
    }
    if (problem == nullptr && opt.path == nullptr) {
        problem = "expected exactly one <file>";
    }
    if (problem != nullptr) {
        fprintf(stderr, "xo verify: %s\n\n", problem);
        xo_cli_print_usage(stderr);
        return 2;
    }
    arena_t *arena = arena_create(1024 * 1024);
    if (arena == nullptr) {
        fprintf(stderr, "xo verify: out of memory\n");
        return 1;
    }
    int status = verify_file(arena, &opt);
    arena_destroy(arena);
    return status;
}
