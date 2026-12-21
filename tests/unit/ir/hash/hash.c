/*
 * tests/unit/ir/hash/hash.c - Unit tests for per-function BLAKE3 IR hashing and SCC
 * canonicalization.
 */

#include <string.h>

#include "base/arena.h"
#include "base/blake3.h"
#include "base/str.h"
#include "ir/hash.h"
#include "ir/ir.h"
#include "ir/lower.h"
#include "ir/region.h"
#include "modules/loader.h"
#include "types/check.h"
#include "test.h"

typedef struct hashed_prog_t {
    ir_module_t ir;
    uint8_t (*hashes)[XO_BLAKE3_OUT_LEN];
} hashed_prog_t;

static ir_hash_salt_t default_salt(void) {
    return (ir_hash_salt_t){
        .xo_version = "0.1.0",
        .llvm_version = "23.0.0",
        .target_triple = "x86_64-pc-linux-gnu",
        .cpu = "x86-64",
        .features = "",
        .opt_pipeline = "default<O2>",
        .ptr_bits = 64,
        .endianness = 0,
    };
}

static bool compile_and_hash(arena_t *arena, const char *path, const char *code,
                             const ir_hash_salt_t *salt, hashed_prog_t *out) {
    str_t src = str_from_cstr(code);
    module_graph_t mods = loader_load(arena, path, src, "test");
    if (!mods.ok || mods.diags.len > 0) {
        return false;
    }
    diag_array_t diags = {0};
    check_t chk = check_modules(arena, &mods, &diags);
    if (chk.oom || chk.has_errors || diags.len > 0) {
        return false;
    }
    ir_module_t ir = ir_lower(arena, &chk);
    if (!ir.ok || !ir_infer_regions(&ir)) {
        return false;
    }
    diag_array_t vdiags = {0};
    if (!ir_verify(&ir, &vdiags)) {
        return false;
    }
    uint8_t (*hashes)[XO_BLAKE3_OUT_LEN] = arena_alloc(arena, ir.fns.len * XO_BLAKE3_OUT_LEN);
    if (hashes == nullptr) {
        return false;
    }
    if (!ir_hash_functions(arena, &ir, salt, hashes)) {
        return false;
    }
    out->ir = ir;
    out->hashes = hashes;
    return true;
}

static uint32_t find_fn(const ir_module_t *ir, const char *name) {
    for (size_t i = 0; i < ir->fns.len; i++) {
        const ir_fn_t *fn = &ir->fns.items[i];
        if (fn->name.len == strlen(name) &&
            memcmp(fn->name.ptr, name, fn->name.len) == 0) {
            return (uint32_t)i;
        }
    }
    return UINT32_MAX;
}

static bool hash_eq(const uint8_t a[XO_BLAKE3_OUT_LEN], const uint8_t b[XO_BLAKE3_OUT_LEN]) {
    return memcmp(a, b, XO_BLAKE3_OUT_LEN) == 0;
}

static void test_invariance(void) {
    arena_t *arena = arena_create(128 * 1024);
    REQUIRE(arena != nullptr);
    ir_hash_salt_t salt = default_salt();

    const char *src_a =
        "$ add_one = (n) {\n"
        "  $ r = n + 1\n"
        "  ^ r\n"
        "}\n"
        "$ main_v = add_one(41)\n"
        "^ main_v\n";

    /* Renames, comments, formatting, different path, and unrelated helper added. */
    const char *src_b =
        "; leading comment\n"
        "$ unrelated = (k) {\n"
        "  ^ k * 99\n"
        "}\n"
        "$ bump = (value) { ; rename fn & param\n"
        "  $ result = value + 1\n"
        "  ^ result\n"
        "}\n"
        "\n"
        "$ answer = bump(41)\n"
        "^ answer\n";

    hashed_prog_t a = {0}, b = {0};
    REQUIRE(compile_and_hash(arena, "dir1/a.xo", src_a, &salt, &a));
    REQUIRE(compile_and_hash(arena, "other/deep/b.xo", src_b, &salt, &b));

    uint32_t fa = find_fn(&a.ir, "add_one");
    uint32_t fb = find_fn(&b.ir, "bump");
    REQUIRE(fa != UINT32_MAX && fb != UINT32_MAX);
    CHECK(hash_eq(a.hashes[fa], b.hashes[fb]));
    CHECK(hash_eq(a.hashes[0], b.hashes[0]));

    /* Reordering unrelated functions leaves hashes unchanged. */
    const char *src_c =
        "$ bump = (value) {\n"
        "  $ result = value + 1\n"
        "  ^ result\n"
        "}\n"
        "$ answer = bump(41)\n"
        "$ unrelated = (k) {\n"
        "  ^ k * 99\n"
        "}\n"
        "^ answer\n";
    hashed_prog_t c = {0};
    REQUIRE(compile_and_hash(arena, "c.xo", src_c, &salt, &c));
    uint32_t fc = find_fn(&c.ir, "bump");
    REQUIRE(fc != UINT32_MAX);
    CHECK(hash_eq(b.hashes[fb], c.hashes[fc]));
    CHECK(hash_eq(b.hashes[0], c.hashes[0]));

    /* Adding a second called unrelated function leaves bump's hash unchanged. */
    const char *src_d =
        "$ unrelated = (k) {\n"
        "  ^ k * 99\n"
        "}\n"
        "$ bump = (value) {\n"
        "  $ result = value + 1\n"
        "  ^ result\n"
        "}\n"
        "^ bump(41) + unrelated(1)\n";
    hashed_prog_t d = {0};
    REQUIRE(compile_and_hash(arena, "d.xo", src_d, &salt, &d));
    uint32_t fd = find_fn(&d.ir, "bump");
    uint32_t ud = find_fn(&d.ir, "unrelated");
    REQUIRE(fd != UINT32_MAX && ud != UINT32_MAX);
    CHECK(hash_eq(b.hashes[fb], d.hashes[fd]));
    CHECK(!hash_eq(d.hashes[fd], d.hashes[ud]));
    CHECK(!hash_eq(b.hashes[0], d.hashes[0]));

    arena_destroy(arena);
}

static void test_sensitivity(void) {
    arena_t *arena = arena_create(256 * 1024);
    REQUIRE(arena != nullptr);
    ir_hash_salt_t salt = default_salt();

    const char *base =
        "$ helper = (n) {\n"
        "  ^ n + 1\n"
        "}\n"
        "^ helper(10)\n";
    const char *lit =
        "$ helper = (n) {\n"
        "  ^ n + 2\n"
        "}\n"
        "^ helper(10)\n";
    const char *op =
        "$ helper = (n) {\n"
        "  ^ n - 1\n"
        "}\n"
        "^ helper(10)\n";
    const char *ctrl =
        "$ helper = (n) {\n"
        "  ? n > 0 {\n"
        "    ^ n + 1\n"
        "  }\n"
        "  ^ n + 1\n"
        "}\n"
        "^ helper(10)\n";
    const char *spec =
        "$ helper = (n) {\n"
        "  ^ n + 1\n"
        "}\n"
        "^ helper(<i32> 10)\n";

    hashed_prog_t pb = {0}, pl = {0}, po = {0}, pc = {0}, ps = {0};
    REQUIRE(compile_and_hash(arena, "b.xo", base, &salt, &pb));
    REQUIRE(compile_and_hash(arena, "l.xo", lit, &salt, &pl));
    REQUIRE(compile_and_hash(arena, "o.xo", op, &salt, &po));
    REQUIRE(compile_and_hash(arena, "c.xo", ctrl, &salt, &pc));
    REQUIRE(compile_and_hash(arena, "s.xo", spec, &salt, &ps));

    uint32_t hb = find_fn(&pb.ir, "helper");
    uint32_t hl = find_fn(&pl.ir, "helper");
    uint32_t ho = find_fn(&po.ir, "helper");
    uint32_t hc = find_fn(&pc.ir, "helper");
    uint32_t hs = find_fn(&ps.ir, "helper");
    REQUIRE(hb != UINT32_MAX && hl != UINT32_MAX && ho != UINT32_MAX &&
            hc != UINT32_MAX && hs != UINT32_MAX);

    /* Callee body change propagates to caller (<main>). */
    CHECK(!hash_eq(pb.hashes[hb], pl.hashes[hl]));
    CHECK(!hash_eq(pb.hashes[0], pl.hashes[0]));
    CHECK(!hash_eq(pb.hashes[hb], po.hashes[ho]));
    CHECK(!hash_eq(pb.hashes[0], po.hashes[0]));
    CHECK(!hash_eq(pb.hashes[hb], pc.hashes[hc]));
    CHECK(!hash_eq(pb.hashes[hb], ps.hashes[hs]));

    /* Shape field rename sensitivity. */
    const char *sh1 = "% pt {\n  ~ x = 1\n}\n$ f = (p) {\n  ^ p.x\n}\n^ f(pt{})\n";
    const char *sh2 = "% pt {\n  ~ y = 1\n}\n$ f = (p) {\n  ^ p.y\n}\n^ f(pt{})\n";
    hashed_prog_t psh1 = {0}, psh2 = {0};
    REQUIRE(compile_and_hash(arena, "s1.xo", sh1, &salt, &psh1));
    REQUIRE(compile_and_hash(arena, "s2.xo", sh2, &salt, &psh2));
    CHECK(!hash_eq(psh1.hashes[find_fn(&psh1.ir, "f")], psh2.hashes[find_fn(&psh2.ir, "f")]));
    CHECK(!hash_eq(psh1.hashes[0], psh2.hashes[0]));

    /* String literal change sensitivity. */
    const char *st1 = "^ 'abc'\n";
    const char *st2 = "^ 'abd'\n";
    hashed_prog_t pst1 = {0}, pst2 = {0};
    REQUIRE(compile_and_hash(arena, "st1.xo", st1, &salt, &pst1));
    REQUIRE(compile_and_hash(arena, "st2.xo", st2, &salt, &pst2));
    CHECK(!hash_eq(pst1.hashes[0], pst2.hashes[0]));

    /* Salt change sensitivity. */
    ir_hash_salt_t salt2 = salt;
    salt2.cpu = "znver4";
    uint8_t (*h2)[XO_BLAKE3_OUT_LEN] = arena_alloc(arena, pb.ir.fns.len * XO_BLAKE3_OUT_LEN);
    REQUIRE(h2 != nullptr);
    REQUIRE(ir_hash_functions(arena, &pb.ir, &salt2, h2));
    CHECK(!hash_eq(pb.hashes[0], h2[0]));
    CHECK(!hash_eq(pb.hashes[hb], h2[hb]));

    arena_destroy(arena);
}

static void test_float_bit_sensitivity(void) {
    arena_t *arena = arena_create(64 * 1024);
    REQUIRE(arena != nullptr);
    ir_hash_salt_t salt = default_salt();

    hashed_prog_t p = {0};
    REQUIRE(compile_and_hash(arena, "f.xo", "^ 0.0\n", &salt, &p));

    /* Find IR_CONST_FLOAT in <main> and compare +0.0 vs -0.0 and distinct NaN payloads. */
    ir_fn_t *fn = &p.ir.fns.items[0];
    ir_inst_t *fl = nullptr;
    for (size_t i = 0; i < fn->insts.len; i++) {
        if (fn->insts.items[i].op == IR_CONST_FLOAT) {
            fl = &fn->insts.items[i];
            break;
        }
    }
    REQUIRE(fl != nullptr);

    uint8_t h_pos0[XO_BLAKE3_OUT_LEN], h_neg0[XO_BLAKE3_OUT_LEN];
    uint8_t h_nan1[XO_BLAKE3_OUT_LEN], h_nan2[XO_BLAKE3_OUT_LEN];
    memcpy(h_pos0, p.hashes[0], XO_BLAKE3_OUT_LEN);

    uint64_t bits = UINT64_C(0x8000000000000000); /* -0.0 */
    memcpy(&fl->fval, &bits, sizeof bits);
    REQUIRE(ir_hash_functions(arena, &p.ir, &salt, p.hashes));
    memcpy(h_neg0, p.hashes[0], XO_BLAKE3_OUT_LEN);

    bits = UINT64_C(0x7ff8000000000001); /* NaN payload 1 */
    memcpy(&fl->fval, &bits, sizeof bits);
    REQUIRE(ir_hash_functions(arena, &p.ir, &salt, p.hashes));
    memcpy(h_nan1, p.hashes[0], XO_BLAKE3_OUT_LEN);

    bits = UINT64_C(0x7ff8000000000002); /* NaN payload 2 */
    memcpy(&fl->fval, &bits, sizeof bits);
    REQUIRE(ir_hash_functions(arena, &p.ir, &salt, p.hashes));
    memcpy(h_nan2, p.hashes[0], XO_BLAKE3_OUT_LEN);

    CHECK(!hash_eq(h_pos0, h_neg0));
    CHECK(!hash_eq(h_nan1, h_nan2));
    arena_destroy(arena);
}

static void test_recursion_and_scc(void) {
    arena_t *arena = arena_create(256 * 1024);
    REQUIRE(arena != nullptr);
    ir_hash_salt_t salt = default_salt();

    /* Direct recursion determinism. */
    const char *fact_src =
        "$ fact = (n) {\n"
        "  ? n <= 1 {\n"
        "    ^ 1\n"
        "  }\n"
        "  ^ n * fact(n - 1)\n"
        "}\n"
        "^ fact(5)\n";
    hashed_prog_t f1 = {0}, f2 = {0};
    REQUIRE(compile_and_hash(arena, "f1.xo", fact_src, &salt, &f1));
    REQUIRE(compile_and_hash(arena, "f2.xo", fact_src, &salt, &f2));
    CHECK(hash_eq(f1.hashes[find_fn(&f1.ir, "fact")], f2.hashes[find_fn(&f2.ir, "fact")]));

    /* Mutual recursion: swapping order keeps each function's exact hash. */
    const char *mut_ab =
        "$ ext_only_odd = (x) {\n"
        "  ^ x - 1\n"
        "}\n"
        "$ is_even = (n) {\n"
        "  ? n == 0 {\n"
        "    ^ 1\n"
        "  }\n"
        "  ^ is_odd(n - 1)\n"
        "}\n"
        "$ is_odd = (n) {\n"
        "  ? n == 0 {\n"
        "    ^ 0\n"
        "  }\n"
        "  ^ is_even(ext_only_odd(n))\n"
        "}\n"
        "^ is_even(6)\n";

    const char *mut_ba =
        "$ ext_only_odd = (x) {\n"
        "  ^ x - 1\n"
        "}\n"
        "$ is_odd = (n) {\n"
        "  ? n == 0 {\n"
        "    ^ 0\n"
        "  }\n"
        "  ^ is_even(ext_only_odd(n))\n"
        "}\n"
        "$ is_even = (n) {\n"
        "  ? n == 0 {\n"
        "    ^ 1\n"
        "  }\n"
        "  ^ is_odd(n - 1)\n"
        "}\n"
        "^ is_even(6)\n";

    hashed_prog_t ab = {0}, ba = {0};
    REQUIRE(compile_and_hash(arena, "ab.xo", mut_ab, &salt, &ab));
    REQUIRE(compile_and_hash(arena, "ba.xo", mut_ba, &salt, &ba));
    uint32_t ab_e = find_fn(&ab.ir, "is_even");
    uint32_t ab_o = find_fn(&ab.ir, "is_odd");
    uint32_t ba_e = find_fn(&ba.ir, "is_even");
    uint32_t ba_o = find_fn(&ba.ir, "is_odd");
    REQUIRE(ab_e != UINT32_MAX && ab_o != UINT32_MAX &&
            ba_e != UINT32_MAX && ba_o != UINT32_MAX);
    CHECK(hash_eq(ab.hashes[ab_e], ba.hashes[ba_e]));
    CHECK(hash_eq(ab.hashes[ab_o], ba.hashes[ba_o]));
    CHECK(hash_eq(ab.hashes[0], ba.hashes[0]));

    /* Editing one SCC member changes BOTH members and their caller. */
    const char *mut_edit_odd =
        "$ ext_only_odd = (x) {\n"
        "  ^ x - 1\n"
        "}\n"
        "$ is_even = (n) {\n"
        "  ? n == 0 {\n"
        "    ^ 1\n"
        "  }\n"
        "  ^ is_odd(n - 1)\n"
        "}\n"
        "$ is_odd = (n) {\n"
        "  ? n == 0 {\n"
        "    ^ 2\n"
        "  }\n"
        "  ^ is_even(ext_only_odd(n))\n"
        "}\n"
        "^ is_even(6)\n";
    hashed_prog_t eo = {0};
    REQUIRE(compile_and_hash(arena, "eo.xo", mut_edit_odd, &salt, &eo));
    CHECK(!hash_eq(ab.hashes[ab_e], eo.hashes[find_fn(&eo.ir, "is_even")]));
    CHECK(!hash_eq(ab.hashes[ab_o], eo.hashes[find_fn(&eo.ir, "is_odd")]));
    CHECK(!hash_eq(ab.hashes[0], eo.hashes[0]));

    /* Editing an external callee called ONLY by is_odd changes BOTH SCC members. */
    const char *mut_edit_ext =
        "$ ext_only_odd = (x) {\n"
        "  ? x < 0 {\n"
        "    ^ 0\n"
        "  }\n"
        "  ^ x - 1\n"
        "}\n"
        "$ is_even = (n) {\n"
        "  ? n == 0 {\n"
        "    ^ 1\n"
        "  }\n"
        "  ^ is_odd(n - 1)\n"
        "}\n"
        "$ is_odd = (n) {\n"
        "  ? n == 0 {\n"
        "    ^ 0\n"
        "  }\n"
        "  ^ is_even(ext_only_odd(n))\n"
        "}\n"
        "^ is_even(6)\n";
    hashed_prog_t ee = {0};
    REQUIRE(compile_and_hash(arena, "ee.xo", mut_edit_ext, &salt, &ee));
    CHECK(!hash_eq(ab.hashes[ab_e], ee.hashes[find_fn(&ee.ir, "is_even")]));
    CHECK(!hash_eq(ab.hashes[ab_o], ee.hashes[find_fn(&ee.ir, "is_odd")]));
    CHECK(!hash_eq(ab.hashes[0], ee.hashes[0]));

    arena_destroy(arena);
}

static void test_unreachable_fn_hashed(void) {
    arena_t *arena = arena_create(64 * 1024);
    REQUIRE(arena != nullptr);
    ir_hash_salt_t salt = default_salt();

    const char *src =
        "$ used = (x) {\n"
        "  ^ x + 1\n"
        "}\n"
        "^ used(3)\n";
    hashed_prog_t p = {0};
    REQUIRE(compile_and_hash(arena, "u.xo", src, &salt, &p));
    uint32_t used_id = find_fn(&p.ir, "used");
    REQUIRE(used_id != UINT32_MAX);
    uint8_t orig_main[XO_BLAKE3_OUT_LEN];
    uint8_t orig_used[XO_BLAKE3_OUT_LEN];
    memcpy(orig_main, p.hashes[0], XO_BLAKE3_OUT_LEN);
    memcpy(orig_used, p.hashes[used_id], XO_BLAKE3_OUT_LEN);

    /* Append an unreachable duplicate ir_fn_t; it must get a digest without altering callers. */
    ir_fn_t dead = p.ir.fns.items[used_id];
    dead.id = (instance_id_t)p.ir.fns.len;
    dead.name = str_from_cstr("dead");
    REQUIRE(array_push(arena, &p.ir.fns, dead));
    uint8_t (*h2)[XO_BLAKE3_OUT_LEN] = arena_alloc(arena, p.ir.fns.len * XO_BLAKE3_OUT_LEN);
    REQUIRE(h2 != nullptr);
    REQUIRE(ir_hash_functions(arena, &p.ir, &salt, h2));
    CHECK(hash_eq(orig_main, h2[0]));
    CHECK(hash_eq(orig_used, h2[used_id]));
    CHECK(hash_eq(orig_used, h2[dead.id]));
    arena_destroy(arena);
}

static void test_closure_and_fn_ref_hashing(void) {
    arena_t *arena = arena_create(64 * 1024);
    REQUIRE(arena != nullptr);
    ir_hash_salt_t salt = default_salt();

    /* Changing a function passed via IR_CONST_FN invalidates the caller hash. */
    const char *ref_a =
        "$ inc = (x) {\n"
        "  ^ x + 1\n"
        "}\n"
        "$ ops = [inc]\n"
        "^ ops[0](5)\n";
    const char *ref_b =
        "$ inc = (x) {\n"
        "  ^ x + 2\n"
        "}\n"
        "$ ops = [inc]\n"
        "^ ops[0](5)\n";
    hashed_prog_t pa = {0}, pb = {0};
    REQUIRE(compile_and_hash(arena, "ra.xo", ref_a, &salt, &pa));
    REQUIRE(compile_and_hash(arena, "rb.xo", ref_b, &salt, &pb));
    CHECK(!hash_eq(pa.hashes[0], pb.hashes[0]));

    /* Changing a capturing closure target (IR_CLOSURE_NEW) invalidates the creator hash. */
    const char *cl_a =
        "$ mk = (n) {\n"
        "  ^ (x) {\n"
        "    ^ x + n\n"
        "  }\n"
        "}\n"
        "$ f = mk(5)\n"
        "^ f(3)\n";
    const char *cl_b =
        "$ mk = (n) {\n"
        "  ^ (x) {\n"
        "    ^ x * n\n"
        "  }\n"
        "}\n"
        "$ f = mk(5)\n"
        "^ f(3)\n";
    hashed_prog_t ca = {0}, cb = {0};
    REQUIRE(compile_and_hash(arena, "ca.xo", cl_a, &salt, &ca));
    REQUIRE(compile_and_hash(arena, "cb.xo", cl_b, &salt, &cb));
    uint32_t mka = find_fn(&ca.ir, "mk");
    uint32_t mkb = find_fn(&cb.ir, "mk");
    REQUIRE(mka != UINT32_MAX && mkb != UINT32_MAX);
    CHECK(!hash_eq(ca.hashes[mka], cb.hashes[mkb]));
    CHECK(!hash_eq(ca.hashes[0], cb.hashes[0]));

    arena_destroy(arena);
}

static void test_result_and_union_hashing(void) {
    arena_t *arena = arena_create(256 * 1024);
    REQUIRE(arena != nullptr);
    ir_hash_salt_t salt = default_salt();

    /* Result variant/payload change invalidates hash. */
    const char *r_a = "$ f = (x) {\n  ? x == 0 {\n    ! 'a'\n  }\n  ^ x\n}\n^ f(1)\n";
    const char *r_b = "$ f = (x) {\n  ? x == 0 {\n    ! 'b'\n  }\n  ^ x\n}\n^ f(1)\n";
    const char *r_c = "$ f = (x) {\n  ? x == 0 {\n    ! 0\n  }\n  ^ x\n}\n^ f(1)\n";
    hashed_prog_t pa = {0}, pb = {0}, pc = {0};
    REQUIRE(compile_and_hash(arena, "ra.xo", r_a, &salt, &pa));
    REQUIRE(compile_and_hash(arena, "rb.xo", r_b, &salt, &pb));
    REQUIRE(compile_and_hash(arena, "rc.xo", r_c, &salt, &pc));
    CHECK(!hash_eq(pa.hashes[find_fn(&pa.ir, "f")], pb.hashes[find_fn(&pb.ir, "f")]));
    CHECK(!hash_eq(pa.hashes[find_fn(&pa.ir, "f")], pc.hashes[find_fn(&pc.ir, "f")]));

    /* Union type canonicalization: union(A, B) == union(B, A). */
    const char *u_ab =
        "% a {\n  ~ x = 0\n}\n"
        "% b {\n  ~ y = 0\n}\n"
        "$ pick = (f) {\n  ? f {\n    ^ a{ x: 1 }\n  }\n  ^ b{ y: 2 }\n}\n"
        "$ area = (s) {\n  | s {\n    % a {\n      ^ .x\n    }\n    % b {\n      ^ .y\n    }\n  }\n}\n"
        "^ area(pick(|))\n";
    const char *u_ba =
        "% a {\n  ~ x = 0\n}\n"
        "% b {\n  ~ y = 0\n}\n"
        "$ pick = (f) {\n  ? f {\n    ^ a{ x: 1 }\n  }\n  ^ b{ y: 2 }\n}\n"
        "$ area = (s) {\n  | s {\n    % b {\n      ^ .y\n    }\n    % a {\n      ^ .x\n    }\n  }\n}\n"
        "^ area(pick(|))\n";
    hashed_prog_t ua = {0}, ub = {0};
    REQUIRE(compile_and_hash(arena, "ua.xo", u_ab, &salt, &ua));
    REQUIRE(compile_and_hash(arena, "ub.xo", u_ba, &salt, &ub));
    CHECK(hash_eq(ua.hashes[find_fn(&ua.ir, "pick")], ub.hashes[find_fn(&ub.ir, "pick")]));
    CHECK(!hash_eq(ua.hashes[find_fn(&ua.ir, "area")], ub.hashes[find_fn(&ub.ir, "area")]));

    type_table_t tt = {0};
    REQUIRE(type_table_init(&tt, arena));
    type_id_t ta = type_shape(&tt, 0);
    type_id_t tb = type_shape(&tt, 1);
    type_id_t p1[2] = {ta, tb};
    type_id_t p2[2] = {tb, ta};
    CHECK(type_union(&tt, p1, 2) == type_union(&tt, p2, 2));

    arena_destroy(arena);
}

int main(void) {
    RUN(test_invariance);
    RUN(test_sensitivity);
    RUN(test_float_bit_sensitivity);
    RUN(test_recursion_and_scc);
    RUN(test_unreachable_fn_hashed);
    RUN(test_closure_and_fn_ref_hashing);
    RUN(test_result_and_union_hashing);
    return test_failures == 0 ? 0 : 1;
}
