/*
 * tests/unit/llvmgen/emit/inst_map.c - Unit tests for src/llvmgen/emit/inst_map.c.
 */

#include "base/arena.h"
#include "ir/ir.h"
#include "ir/lower.h"
#include "ir/region.h"
#include "llvmgen/llvmgen.h"
#include "modules/loader.h"
#include "test.h"
#include "types/check.h"

static void test_emit_map_ops_and_keys(void) {
    arena_t *arena = arena_create(256 * 1024);
    REQUIRE(arena != nullptr);
    str_t src = STR(
        "/ std/io\n"
        "/ std/collections/map\n"
        "$ m = map.make()\n"
        "$ seeded = m.seed(11, 22)\n"
        "m.put(1, 'one').put('1', 'str_one')\n"
        "$ got = m.get(1)\n"
        "$ rem = m.remove('1')\n"
        "$ ks = m.keys()\n"
        "$ vs = m.values()\n"
        "$ es = m.entries()\n"
        "$ tm = map.make()\n"
        "tm.put((|, 'k'), 99)\n"
        "$ idx = map.from_indexed(['a', 'b'])\n"
        "io.print(\"{m} {tm} {idx} {got} {rem} {seeded} {ks.len} {vs.len} {es.len} {m == m}\")\n");
    module_graph_t graph = loader_load(arena, "unit_map.xo", src, "check");
    REQUIRE(graph.ok && !graph.oom && graph.diags.len == 0);
    diag_array_t diags = {0};
    check_t chk = check_modules(arena, &graph, &diags);
    REQUIRE(!chk.oom && !chk.has_errors && diags.len == 0);
    ir_module_t ir = ir_lower(arena, &chk);
    REQUIRE(ir.ok);
    CHECK(ir_infer_regions(&ir));
    CHECK(ir_verify(&ir, &diags));
    llvmgen_result_t res = llvmgen_emit(arena, &ir, "unit_inst_map");
    REQUIRE(res.ok);
    llvmgen_dispose(&res);
    arena_destroy(arena);
}

int main(void) {
    RUN(test_emit_map_ops_and_keys);
    return test_failures != 0;
}
