/*
 * tests/smt_fixture.h - Compiles a source string as `xo verify` does, for
 * the tests of src/smt/.
 */

#ifndef XO_TESTS_SMT_FIXTURE_H
#define XO_TESTS_SMT_FIXTURE_H

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "base/arena.h"
#include "ir/ir.h"
#include "ir/lower.h"
#include "smt/smt.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "test.h"
#include "types/check.h"

typedef struct smt_fixture_t {
    arena_t *arena;
    ast_t ast;
    check_t check;
    ir_module_t ir;
    smt_program_t *prog;
    bool ok;
} smt_fixture_t;

[[maybe_unused]] static const char *fixture_line(void *ctx, node_id_t node) {
    smt_fixture_t *f = ctx;
    const ast_node_t *n = ast_get(&f->ast, node);
    const token_t *tok = n != nullptr ? ast_token(&f->ast, n->first_token) : nullptr;
    char *buf = arena_alloc(f->arena, 32);
    if (buf == nullptr) {
        return "t.xo";
    }
    snprintf(buf, 32, "t.xo:%" PRIu32, tok != nullptr ? tok->line : 0);
    return buf;
}

/* `f` must outlive its program, which points into it. */
[[maybe_unused]] static void fixture_compile(smt_fixture_t *f, const char *text) {
    *f = (smt_fixture_t){.arena = arena_create(512 * 1024)};
    if (f->arena == nullptr) {
        return;
    }
    str_t src = {.ptr = text, .len = strlen(text)};
    diag_array_t diags = {0};
    token_array_t toks = lex_file(f->arena, src, &diags);
    f->ast = parse_tokens(f->arena, src, &toks, &diags);
    f->check = check_file(f->arena, &f->ast, &diags);
    if (f->check.oom || diags.len != 0) {
        for (size_t i = 0; i < diags.len; i++) {
            fprintf(stderr, "t.xo:%" PRIu32 ": %s\n", diags.items[i].line,
                    diags.items[i].message);
        }
        return;
    }
    f->ir = ir_lower(f->arena, &f->check);
    if (!f->ir.ok || !ir_verify(&f->ir, &diags)) {
        return;
    }
    f->prog = smt_program_new(f->arena, &f->ir, fixture_line, f);
    f->ok = f->prog != nullptr;
}

/* The id of the first function named `name`, or UINT32_MAX. */
[[maybe_unused]] static uint32_t fixture_fn(const smt_fixture_t *f, const char *name) {
    size_t n = strlen(name);
    for (uint32_t i = 0; i < f->ir.fns.len; i++) {
        str_t have = f->ir.fns.items[i].name;
        if (have.len == n && memcmp(have.ptr, name, n) == 0) {
            return i;
        }
    }
    return UINT32_MAX;
}

/* The script of function `name`, or NULL. */
[[maybe_unused]] static smt_script_t *fixture_encode(smt_fixture_t *f, const char *name) {
    uint32_t id = fixture_fn(f, name);
    return f->ok && id != UINT32_MAX ? smt_encode_function(f->prog, id) : nullptr;
}

/* How many obligations of `script` have `part` in what must hold. */
[[maybe_unused]] static size_t fixture_count(const smt_script_t *script, const char *part) {
    size_t n = 0;
    for (size_t i = 0; i < script->obligations.len; i++) {
        n += strstr(script->obligations.items[i].what, part) != nullptr ? 1 : 0;
    }
    return n;
}

/* The whole text of `script`, or "". */
[[maybe_unused]] static const char *fixture_text(smt_fixture_t *f, const smt_script_t *script) {
    size_t len = 0;
    const char *text = script != nullptr ? smt_full_script(f->arena, script, &len) : nullptr;
    return text != nullptr ? text : "";
}

#endif
