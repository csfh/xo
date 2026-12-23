/*
 * tests/unit/ir/region/summary.c - Unit tests for src/ir/region/summary.c.
 */

#include <stdio.h>
#include <string.h>

#include "base/arena.h"
#include "ir/borrow.h"
#include "ir/bounds.h"
#include "ir/hash.h"
#include "ir/inline.h"
#include "ir/ir.h"
#include "ir/lower.h"
#include "ir/presize.h"
#include "ir/rc.h"
#include "ir/region.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "test.h"
#include "types/check.h"

static void run_case(void) {
    arena_t *arena = arena_create(128 * 1024);
    REQUIRE(arena != nullptr);
    str_t src = STR("$ id = (xs) {\n  ^ xs\n}\n$ a = [1, 2]\n$ b = id(a)\n^ b.len\n");
    diag_array_t diags = {0};
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    check_t chk = check_file(arena, &ast, &diags);
    REQUIRE(!chk.oom && diags.len == 0);
    ir_module_t ir = ir_lower(arena, &chk);
    REQUIRE(ir.ok);
    CHECK(ir_infer_regions(&ir));
    CHECK(ir_verify(&ir, &diags));

    arena_destroy(arena);
}

static void test_union_wrap_param_escapes(void) {
    arena_t *arena = arena_create(256 * 1024);
    REQUIRE(arena != nullptr);
    str_t src = STR("$ wrap = (s, flag) {\n"
                    "  ? flag {\n"
                    "    ! 'err'\n"
                    "  }\n"
                    "  ^ s\n"
                    "}\n"
                    "$ run = () {\n"
                    "  ~ out = ''\n"
                    "  ? | {\n"
                    "    $ s = 'hello' + ' world'\n"
                    "    | wrap(s, _) {\n"
                    "      $ okv {\n"
                    "        ~ out = okv\n"
                    "      }\n"
                    "      ! e {\n"
                    "        ~ out = e\n"
                    "      }\n"
                    "    }\n"
                    "  }\n"
                    "  ^ out\n"
                    "}\n"
                    "$ r = run()\n");
    diag_array_t diags = {0};
    token_array_t toks = lex_file(arena, src, &diags);
    ast_t ast = parse_tokens(arena, src, &toks, &diags);
    check_t chk = check_file(arena, &ast, &diags);
    REQUIRE(!chk.oom && diags.len == 0);
    ir_module_t ir = ir_lower(arena, &chk);
    REQUIRE(ir.ok);
    REQUIRE(ir_infer_regions(&ir));
    CHECK(ir_verify(&ir, &diags));

    /* The `IR_STR_BUILD` inside `run()` escapes through `wrap(s, _)` and must be RC. */
    bool found_build = false;
    bool build_is_rc = false;
    for (size_t f = 0; f < ir.fns.len; f++) {
        const ir_fn_t *fn = &ir.fns.items[f];
        for (size_t i = 0; i < fn->insts.len; i++) {
            const ir_inst_t *in = &fn->insts.items[i];
            if (in->op == IR_STR_BUILD) {
                found_build = true;
                build_is_rc = (in->str_build.kind == IR_ALLOC_RC);
            }
        }
    }
    CHECK(found_build);
    CHECK(build_is_rc);

    arena_destroy(arena);
}

int main(void) {
    /* call-graph parameter escape summaries */
    RUN(run_case);
    RUN(test_union_wrap_param_escapes);
    return test_failures != 0;
}
