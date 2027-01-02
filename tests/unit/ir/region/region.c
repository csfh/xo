/*
 * tests/unit/ir/region/region.c - Tests for runtime arenas/RC heap, region inference,
 * verifier region invariants, and end-to-end JIT + AOT execution.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "base/arena.h"
#include "base/str.h"
#include "ir/ir.h"
#include "ir/lower.h"
#include "ir/region.h"
#include "llvmgen/llvmgen.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "types/check.h"
#include "axon_rt.h"
#include "test.h"

/* ---- Runtime arena tests ---- */

static void test_runtime_region_basic_and_align(void) {
    axon_region_t r;
    axon_region_init(&r);
    /* Destroying a never-allocated region must be safe. */
    axon_region_destroy(&r);

    axon_region_init(&r);
    CHECK(axon_region_alloc(&r, 0, 8) == nullptr);

    static const uint64_t aligns[] = {1, 8, 16, 32};
    uint8_t *ptrs[4];
    for (size_t i = 0; i < 4; i++) {
        ptrs[i] = axon_region_alloc(&r, 17 + i, aligns[i]);
        REQUIRE(ptrs[i] != nullptr);
        CHECK(((uintptr_t)ptrs[i] % aligns[i]) == 0);
        memset(ptrs[i], (int)(0xA0 + i), 17 + i);
    }
    for (size_t i = 0; i < 4; i++) {
        for (size_t j = 0; j < 17 + i; j++) {
            CHECK(ptrs[i][j] == (uint8_t)(0xA0 + i));
        }
    }
    axon_region_destroy(&r);
}

static void test_runtime_region_growth_and_oversized(void) {
    axon_region_t r;
    axon_region_init(&r);

    /* Keep many allocations spanning multiple geometric chunks. */
    enum { N = 40 };
    uint8_t *ptrs[N];
    for (size_t i = 0; i < N; i++) {
        ptrs[i] = axon_region_alloc(&r, 1024, 16);
        REQUIRE(ptrs[i] != nullptr);
        CHECK(((uintptr_t)ptrs[i] % 16) == 0);
        memset(ptrs[i], (int)(i + 1), 1024);
    }

    /* Dedicated oversized chunk (> initial/default chunk size). */
    uint8_t *big = axon_region_alloc(&r, 2 * 1024 * 1024, 32);
    REQUIRE(big != nullptr);
    CHECK(((uintptr_t)big % 32) == 0);
    memset(big, 0x55, 2 * 1024 * 1024);

    /* Subsequent small allocation still works cleanly. */
    uint8_t *after = axon_region_alloc(&r, 64, 8);
    REQUIRE(after != nullptr);
    memset(after, 0x77, 64);

    for (size_t i = 0; i < N; i++) {
        CHECK(ptrs[i][0] == (uint8_t)(i + 1));
        CHECK(ptrs[i][1023] == (uint8_t)(i + 1));
    }
    CHECK(big[0] == 0x55 && big[2 * 1024 * 1024 - 1] == 0x55);
    CHECK(after[0] == 0x77 && after[63] == 0x77);
    axon_region_destroy(&r);

    /* Dedicated oversized chunk as the VERY first allocation in a region. */
    axon_region_init(&r);
    uint8_t *first_big = axon_region_alloc(&r, 16 * 1024, 32);
    REQUIRE(first_big != nullptr);
    CHECK(((uintptr_t)first_big % 32) == 0);
    uint8_t *small = axon_region_alloc(&r, 32, 8);
    REQUIRE(small != nullptr);
    memset(first_big, 0x11, 16 * 1024);
    memset(small, 0x22, 32);
    CHECK(first_big[0] == 0x11 && small[0] == 0x22);
    axon_region_destroy(&r);
}

static void test_runtime_region_nested_independent(void) {
    axon_region_t outer;
    axon_region_t inner;
    axon_region_init(&outer);
    axon_region_init(&inner);

    int64_t *a = axon_region_alloc(&outer, sizeof *a, alignof(int64_t));
    int64_t *b = axon_region_alloc(&inner, sizeof *b, alignof(int64_t));
    REQUIRE(a != nullptr && b != nullptr);
    *a = 123456;
    *b = 987654;
    axon_region_destroy(&inner);
    CHECK(*a == 123456);
    axon_region_destroy(&outer);
}

/* ---- Runtime refcount heap tests ---- */

typedef struct rc_node_t {
    int *drop_counter;
    void *child;
} rc_node_t;

static void drop_node(void *payload) {
    rc_node_t *n = payload;
    if (n->drop_counter != nullptr) {
        (*n->drop_counter)++;
    }
    if (n->child != nullptr) {
        axon_rc_release(n->child);
    }
}

static void test_runtime_rc_lifecycle_and_nested_drop(void) {
    axon_rc_retain(nullptr);
    axon_rc_release(nullptr);

    int drops = 0;
    rc_node_t *child = axon_rc_alloc(sizeof *child, 32, drop_node);
    REQUIRE(child != nullptr);
    CHECK(((uintptr_t)child % 32) == 0);
    child->drop_counter = &drops;
    child->child = nullptr;

    rc_node_t *parent = axon_rc_alloc(sizeof *parent, 16, drop_node);
    REQUIRE(parent != nullptr);
    CHECK(((uintptr_t)parent % 16) == 0);
    parent->drop_counter = &drops;
    parent->child = child;

    axon_rc_retain(parent);
    axon_rc_release(parent);
    CHECK(drops == 0);

    axon_rc_release(parent);
    CHECK(drops == 2);
}

/* ---- Synthetic IR construction helpers ---- */

typedef struct ir_builder_t {
    arena_t *arena;
    ir_fn_t *fn;
    uint32_t cur_bb;
    array_t(ir_inst_array_t) blk_insts;
} ir_builder_t;

static ir_module_t make_empty_module(arena_t *arena) {
    ir_module_t mod = {.arena = arena, .ok = true};
    type_table_t *types = arena_new(arena, type_table_t);
    shape_info_array_t *shapes = arena_new(arena, shape_info_array_t);
    if (types != nullptr && type_table_init(types, arena)) {
        mod.types = types;
    }
    mod.shapes = shapes;
    return mod;
}

static uint32_t add_fn(ir_module_t *mod, const char *name, type_id_t ret_ty) {
    uint32_t id = (uint32_t)mod->fns.len;
    ir_fn_t fn = {
        .id = id,
        .name = str_from_cstr(name),
        .return_type = ret_ty,
        .shape = SHAPE_NONE,
        .recv_slot = UINT32_MAX,
    };
    (void)array_push(mod->arena, &mod->fns, fn);
    return id;
}

static ir_slot_id_t add_slot(ir_module_t *mod, ir_fn_t *fn, uint32_t scope_id, type_id_t ty,
                             bind_kind_t kind, const char *name) {
    ir_slot_id_t id = (ir_slot_id_t)fn->slots.len;
    ir_slot_t sl = {
        .type = ty,
        .scope_id = scope_id,
        .name = str_from_cstr(name),
        .kind = kind,
        .alloc_kind = IR_ALLOC_NONE,
        .alloc_scope = UINT32_MAX,
    };
    (void)array_push(mod->arena, &fn->slots, sl);
    return id;
}

static ir_block_id_t add_block(ir_builder_t *b, const char *label) {
    ir_block_id_t id = (ir_block_id_t)b->fn->blocks.len;
    ir_block_t blk = {.label = label};
    ir_inst_array_t arr = {0};
    (void)array_push(b->arena, &b->fn->blocks, blk);
    (void)array_push(b->arena, &b->blk_insts, arr);
    return id;
}

static ir_val_t emit_i(ir_builder_t *b, ir_inst_t in, bool yields) {
    in.result = yields ? b->fn->nvalues++ : IR_VAL_NONE;
    (void)array_push(b->arena, &b->blk_insts.items[b->cur_bb], in);
    return in.result;
}

static void emit_scope_enter(ir_builder_t *b, uint32_t sid) {
    (void)emit_i(b, (ir_inst_t){.op = IR_SCOPE_ENTER, .type = TYPE_UNIT, .aux_type = TYPE_NONE,
                                .scope_id = sid}, false);
}

static void emit_scope_exit(ir_builder_t *b, uint32_t sid) {
    (void)emit_i(b, (ir_inst_t){.op = IR_SCOPE_EXIT, .type = TYPE_UNIT, .aux_type = TYPE_NONE,
                                .scope_id = sid}, false);
}

static ir_val_t emit_alloc(ir_builder_t *b, type_id_t ty) {
    return emit_i(b, (ir_inst_t){.op = IR_ALLOC, .type = ty, .aux_type = TYPE_NONE,
                                 .alloc = {.kind = IR_ALLOC_NONE, .scope_id = UINT32_MAX}}, true);
}

static ir_val_t emit_const_i64(ir_builder_t *b, int64_t v) {
    return emit_i(b, (ir_inst_t){.op = IR_CONST_INT, .type = TYPE_I64, .aux_type = TYPE_NONE,
                                 .ival = (uint64_t)v}, true);
}

static ir_val_t emit_const_bool(ir_builder_t *b, bool v) {
    return emit_i(b, (ir_inst_t){.op = IR_CONST_BOOL, .type = TYPE_BOOL, .aux_type = TYPE_NONE,
                                 .bval = v}, true);
}

static ir_val_t emit_load(ir_builder_t *b, ir_slot_id_t s, type_id_t ty) {
    return emit_i(b, (ir_inst_t){.op = IR_LOAD_SLOT, .type = ty, .aux_type = TYPE_NONE,
                                 .slot_op = {.slot = s, .val = IR_VAL_NONE}}, true);
}

static void emit_store(ir_builder_t *b, ir_slot_id_t s, ir_val_t v) {
    (void)emit_i(b, (ir_inst_t){.op = IR_STORE_SLOT, .type = TYPE_UNIT, .aux_type = TYPE_NONE,
                                .slot_op = {.slot = s, .val = v}}, false);
}

static ir_val_t emit_ptr_load(ir_builder_t *b, ir_val_t p, type_id_t ty) {
    return emit_i(b, (ir_inst_t){.op = IR_PTR_LOAD, .type = ty, .aux_type = TYPE_NONE,
                                 .unop = {.operand = p}}, true);
}

static void emit_ptr_store(ir_builder_t *b, ir_val_t p, ir_val_t v, type_id_t ty) {
    (void)emit_i(b, (ir_inst_t){.op = IR_PTR_STORE, .type = TYPE_UNIT, .aux_type = ty,
                                .binop = {.lhs = p, .rhs = v}}, false);
}

static ir_val_t emit_binop(ir_builder_t *b, token_kind_t op, type_id_t opty, type_id_t rty,
                           ir_val_t l, ir_val_t r) {
    return emit_i(b, (ir_inst_t){.op = IR_BINOP, .tok_op = op, .type = rty, .aux_type = opty,
                                 .binop = {.lhs = l, .rhs = r}}, true);
}

static ir_val_t emit_call(ir_builder_t *b, uint32_t target, type_id_t rty,
                          const ir_val_t *args, uint32_t nargs) {
    uint32_t start = (uint32_t)b->fn->args.len;
    for (uint32_t i = 0; i < nargs; i++) {
        (void)array_push(b->arena, &b->fn->args, args[i]);
    }
    return emit_i(b, (ir_inst_t){.op = IR_CALL, .type = rty, .aux_type = TYPE_NONE,
                                 .call = {.target = target, .arg_start = start,
                                          .arg_count = nargs, .env = IR_VAL_NONE}}, true);
}

static void set_br(ir_builder_t *b, ir_block_id_t bb, ir_block_id_t target) {
    b->fn->blocks.items[bb].term = (ir_term_t){.kind = IR_TERM_BR, .cond = IR_VAL_NONE,
                                               .ret_val = IR_VAL_NONE, .target = target};
    b->fn->blocks.items[bb].has_term = true;
}

static void set_cond_br(ir_builder_t *b, ir_block_id_t bb, ir_val_t cond,
                        ir_block_id_t then_bb, ir_block_id_t else_bb) {
    b->fn->blocks.items[bb].term = (ir_term_t){.kind = IR_TERM_COND_BR, .cond = cond,
                                               .ret_val = IR_VAL_NONE, .target = then_bb,
                                               .else_bb = else_bb};
    b->fn->blocks.items[bb].has_term = true;
}

static void set_ret(ir_builder_t *b, ir_block_id_t bb, ir_val_t val) {
    b->fn->blocks.items[bb].term = (ir_term_t){.kind = IR_TERM_RET, .cond = IR_VAL_NONE,
                                               .ret_val = val};
    b->fn->blocks.items[bb].has_term = true;
}

static void finish_fn(ir_builder_t *b) {
    for (size_t i = 0; i < b->fn->blocks.len; i++) {
        uint32_t first = (uint32_t)b->fn->insts.len;
        ir_inst_array_t *arr = &b->blk_insts.items[i];
        for (size_t k = 0; k < arr->len; k++) {
            (void)array_push(b->arena, &b->fn->insts, arr->items[k]);
        }
        b->fn->blocks.items[i].first_inst = first;
        b->fn->blocks.items[i].inst_count = (uint32_t)arr->len;
    }
}

static uint32_t count_op(const ir_fn_t *fn, ir_op_t op, uint32_t scope_id) {
    uint32_t c = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const ir_inst_t *in = &fn->insts.items[i];
        if (in->op == op && (scope_id == UINT32_MAX || in->scope_id == scope_id)) {
            c++;
        }
    }
    return c;
}

/* ---- Region inference tests ---- */

static void test_infer_inner_stays_in_inner_and_unused_scope_has_no_region(void) {
    arena_t *arena = arena_create(64 * 1024);
    ir_module_t mod = make_empty_module(arena);
    uint32_t fid = add_fn(&mod, "<main>", TYPE_I64);
    ir_builder_t b = {.arena = arena, .fn = &mod.fns.items[fid]};

    ir_block_id_t entry = add_block(&b, "entry");
    b.cur_bb = entry;
    emit_scope_enter(&b, 0); /* no alloc directly here */
    emit_scope_enter(&b, 1); /* local alloc stays here */
    ir_val_t p = emit_alloc(&b, TYPE_I64);
    ir_val_t c = emit_const_i64(&b, 42);
    emit_ptr_store(&b, p, c, TYPE_I64);
    ir_val_t r = emit_ptr_load(&b, p, TYPE_I64);
    emit_scope_exit(&b, 1);
    emit_scope_exit(&b, 0);
    set_ret(&b, entry, r);
    finish_fn(&b);

    REQUIRE(ir_infer_regions(&mod));
    diag_array_t diags = {0};
    CHECK(ir_verify(&mod, &diags));
    CHECK(diags.len == 0);

    const ir_fn_t *fn = &mod.fns.items[0];
    CHECK(count_op(fn, IR_REGION_ENTER, 0) == 0);
    CHECK(count_op(fn, IR_REGION_ENTER, 1) == 1);
    CHECK(count_op(fn, IR_REGION_EXIT, 1) == 1);
    for (size_t i = 0; i < fn->insts.len; i++) {
        if (fn->insts.items[i].op == IR_ALLOC) {
            CHECK(fn->insts.items[i].alloc.kind == IR_ALLOC_REGION);
            CHECK(fn->insts.items[i].alloc.scope_id == 1);
        }
    }
    arena_destroy(arena);
}

static void test_infer_outer_store_promotes(void) {
    arena_t *arena = arena_create(64 * 1024);
    ir_module_t mod = make_empty_module(arena);
    uint32_t fid = add_fn(&mod, "<main>", TYPE_I64);
    ir_builder_t b = {.arena = arena, .fn = &mod.fns.items[fid]};
    ir_slot_id_t outer_s = add_slot(&mod, b.fn, 0, TYPE_I64, BIND_TILDE, "outer");

    ir_block_id_t entry = add_block(&b, "entry");
    b.cur_bb = entry;
    emit_scope_enter(&b, 0);
    emit_scope_enter(&b, 1);
    ir_val_t p = emit_alloc(&b, TYPE_I64);
    emit_store(&b, outer_s, p);
    emit_scope_exit(&b, 1);
    ir_val_t lp = emit_load(&b, outer_s, TYPE_I64);
    ir_val_t v = emit_ptr_load(&b, lp, TYPE_I64);
    emit_scope_exit(&b, 0);
    set_ret(&b, entry, v);
    finish_fn(&b);

    REQUIRE(ir_infer_regions(&mod));
    diag_array_t diags = {0};
    CHECK(ir_verify(&mod, &diags));

    const ir_fn_t *fn = &mod.fns.items[0];
    CHECK(count_op(fn, IR_REGION_ENTER, 0) == 1);
    CHECK(count_op(fn, IR_REGION_ENTER, 1) == 0);
    CHECK(fn->slots.items[outer_s].alloc_kind == IR_ALLOC_REGION);
    CHECK(fn->slots.items[outer_s].alloc_scope == 0);
    arena_destroy(arena);
}

static void test_infer_returned_and_call_summaries(void) {
    arena_t *arena = arena_create(64 * 1024);
    ir_module_t mod = make_empty_module(arena);

    /* fn 0: caller allocating 3 objects: returned -> RC, esc_call -> RC, read_only -> region 0. */
    uint32_t f_main = add_fn(&mod, "<main>", TYPE_I64);
    uint32_t f_read = add_fn(&mod, "read_only", TYPE_I64);
    uint32_t f_esc = add_fn(&mod, "esc_ret", TYPE_I64);

    /* fn 1: read_only(p) -> ptr.load p (non-escaping). */
    {
        ir_builder_t b = {.arena = arena, .fn = &mod.fns.items[f_read]};
        ir_slot_id_t ps = add_slot(&mod, b.fn, 10, TYPE_I64, BIND_PARAM, "p");
        b.fn->params = arena_alloc(arena, sizeof(ir_slot_id_t));
        b.fn->params[0] = ps;
        b.fn->nparams = 1;
        ir_block_id_t bb = add_block(&b, "entry");
        b.cur_bb = bb;
        emit_scope_enter(&b, 10);
        ir_val_t p = emit_load(&b, ps, TYPE_I64);
        ir_val_t v = emit_ptr_load(&b, p, TYPE_I64);
        emit_scope_exit(&b, 10);
        set_ret(&b, bb, v);
        finish_fn(&b);
    }

    /* fn 2: esc_ret(p) -> returns p (escaping). */
    {
        ir_builder_t b = {.arena = arena, .fn = &mod.fns.items[f_esc]};
        ir_slot_id_t ps = add_slot(&mod, b.fn, 20, TYPE_I64, BIND_PARAM, "p");
        b.fn->params = arena_alloc(arena, sizeof(ir_slot_id_t));
        b.fn->params[0] = ps;
        b.fn->nparams = 1;
        ir_block_id_t bb = add_block(&b, "entry");
        b.cur_bb = bb;
        emit_scope_enter(&b, 20);
        ir_val_t p = emit_load(&b, ps, TYPE_I64);
        emit_scope_exit(&b, 20);
        set_ret(&b, bb, p);
        finish_fn(&b);
    }

    /* fn 0: main */
    {
        ir_builder_t b = {.arena = arena, .fn = &mod.fns.items[f_main]};
        ir_block_id_t bb = add_block(&b, "entry");
        b.cur_bb = bb;
        emit_scope_enter(&b, 0);
        ir_val_t a_read = emit_alloc(&b, TYPE_I64);
        ir_val_t a_esc = emit_alloc(&b, TYPE_I64);
        ir_val_t a_ret = emit_alloc(&b, TYPE_I64);
        (void)emit_call(&b, f_read, TYPE_I64, &a_read, 1);
        (void)emit_call(&b, f_esc, TYPE_I64, &a_esc, 1);
        emit_scope_exit(&b, 0);
        set_ret(&b, bb, a_ret);
        finish_fn(&b);
    }

    REQUIRE(ir_infer_regions(&mod));
    diag_array_t diags = {0};
    CHECK(ir_verify(&mod, &diags));

    const ir_fn_t *fn = &mod.fns.items[f_main];
    uint32_t seen = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const ir_inst_t *in = &fn->insts.items[i];
        if (in->op != IR_ALLOC) {
            continue;
        }
        if (seen == 0) {
            /* Passed only to proven non-escaping read_only: stays in region 0! */
            CHECK(in->alloc.kind == IR_ALLOC_REGION);
            CHECK(in->alloc.scope_id == 0);
        } else {
            /* Passed to esc_ret or returned directly: RC! */
            CHECK(in->alloc.kind == IR_ALLOC_RC);
            CHECK(in->alloc.scope_id == UINT32_MAX);
        }
        seen++;
    }
    CHECK(seen == 3);
    arena_destroy(arena);
}

static void test_infer_loop_promotes_and_early_exits_destroy_region(void) {
    arena_t *arena = arena_create(64 * 1024);
    ir_module_t mod = make_empty_module(arena);
    uint32_t fid = add_fn(&mod, "<main>", TYPE_I64);
    ir_builder_t b = {.arena = arena, .fn = &mod.fns.items[fid]};

    ir_slot_id_t i_slot = add_slot(&mod, b.fn, 0, TYPE_I64, BIND_TILDE, "i");
    ir_slot_id_t saved = add_slot(&mod, b.fn, 0, TYPE_I64, BIND_TILDE, "saved");

    ir_block_id_t entry = add_block(&b, "entry");
    ir_block_id_t cond = add_block(&b, "loop.cond");
    ir_block_id_t body = add_block(&b, "loop.body");
    ir_block_id_t brk_bb = add_block(&b, "if.break");
    ir_block_id_t cont_bb = add_block(&b, "if.cont");
    ir_block_id_t ret_bb = add_block(&b, "if.ret");
    ir_block_id_t end = add_block(&b, "loop.end");

    b.cur_bb = entry;
    emit_scope_enter(&b, 0);
    emit_store(&b, i_slot, emit_const_i64(&b, 0));
    set_br(&b, entry, cond);

    b.cur_bb = cond;
    ir_val_t iv = emit_load(&b, i_slot, TYPE_I64);
    ir_val_t lt = emit_binop(&b, TOK_LT, TYPE_I64, TYPE_BOOL, iv, emit_const_i64(&b, 3));
    set_cond_br(&b, cond, lt, body, end);

    b.cur_bb = body;
    emit_scope_enter(&b, 1);
    /* Replaced each round by the next one, so it is counted and not kept in scope 0. */
    ir_val_t p_out = emit_alloc(&b, TYPE_I64);
    emit_store(&b, saved, p_out);
    /* Inner-scope allocation in scope 2 with early exit paths (^, <, >). */
    emit_scope_enter(&b, 2);
    (void)emit_alloc(&b, TYPE_I64);
    ir_val_t c1 = emit_const_bool(&b, false);
    set_cond_br(&b, body, c1, brk_bb, cont_bb);

    b.cur_bb = brk_bb;
    emit_scope_exit(&b, 2);
    emit_scope_exit(&b, 1);
    set_br(&b, brk_bb, end);

    b.cur_bb = cont_bb;
    ir_val_t c2 = emit_const_bool(&b, false);
    emit_scope_exit(&b, 2);
    emit_scope_exit(&b, 1);
    set_cond_br(&b, cont_bb, c2, ret_bb, cond);

    b.cur_bb = ret_bb;
    emit_scope_exit(&b, 0);
    set_ret(&b, ret_bb, emit_const_i64(&b, 99));

    b.cur_bb = end;
    ir_val_t rv = emit_const_i64(&b, 7);
    emit_scope_exit(&b, 0);
    set_ret(&b, end, rv);
    finish_fn(&b);

    REQUIRE(ir_infer_regions(&mod));
    diag_array_t diags = {0};
    CHECK(ir_verify(&mod, &diags));

    const ir_fn_t *fn = &mod.fns.items[0];
    /* Neither the loop body nor the scope around it has a region: p_out is counted. */
    CHECK(count_op(fn, IR_REGION_ENTER, 1) == 0);
    CHECK(count_op(fn, IR_REGION_ENTER, 0) == 0);
    /* Scope 2 exits on BOTH brk_bb (<) and cont_bb (> / loop back). */
    CHECK(count_op(fn, IR_REGION_ENTER, 2) == 1);
    CHECK(count_op(fn, IR_REGION_EXIT, 2) == 2);
    CHECK(fn->slots.items[saved].alloc_kind == IR_ALLOC_RC);
    arena_destroy(arena);
}

static void test_infer_shape_field_follows_container(void) {
    arena_t *arena = arena_create(64 * 1024);
    ir_module_t mod = make_empty_module(arena);
    shape_info_t sh = {.name = str_from_cstr("box"), .nfields = 1};
    shape_member_t mem = {.name = str_from_cstr("p"), .field_index = 0,
                          .kind = MEMBER_FIELD, .bind_kind = BIND_TILDE};
    (void)array_push(arena, &sh.members, mem);
    (void)array_push(arena, (shape_info_array_t *)mod.shapes, sh);
    type_id_t *ftys = arena_alloc(arena, sizeof(type_id_t));
    ftys[0] = TYPE_I64;
    type_id_t **all_ftys = arena_alloc(arena, sizeof(type_id_t *));
    all_ftys[0] = ftys;
    mod.shape_field_types = all_ftys;
    type_id_t box_ty = type_shape((type_table_t *)mod.types, 0);

    uint32_t fid = add_fn(&mod, "<main>", TYPE_I64);
    ir_builder_t b = {.arena = arena, .fn = &mod.fns.items[fid]};
    ir_slot_id_t bs = add_slot(&mod, b.fn, 0, box_ty, BIND_TILDE, "b");

    ir_block_id_t bb = add_block(&b, "entry");
    b.cur_bb = bb;
    emit_scope_enter(&b, 0);
    emit_scope_enter(&b, 1);
    ir_val_t p = emit_alloc(&b, TYPE_I64);
    uint32_t pstart = (uint32_t)b.fn->field_paths.len;
    (void)array_push(arena, &b.fn->field_paths, 0u);
    (void)emit_i(&b, (ir_inst_t){.op = IR_FIELD_SET, .type = TYPE_UNIT, .aux_type = TYPE_NONE,
                                 .field_set = {.slot = bs, .path_start = pstart,
                                               .path_len = 1, .val = p}}, false);
    emit_scope_exit(&b, 1);
    emit_scope_exit(&b, 0);
    set_ret(&b, bb, emit_const_i64(&b, 0));
    finish_fn(&b);

    REQUIRE(ir_infer_regions(&mod));
    diag_array_t diags = {0};
    CHECK(ir_verify(&mod, &diags));

    const ir_fn_t *fn = &mod.fns.items[0];
    CHECK(count_op(fn, IR_REGION_ENTER, 0) == 1);
    CHECK(count_op(fn, IR_REGION_ENTER, 1) == 0);
    CHECK(fn->slots.items[bs].alloc_kind == IR_ALLOC_REGION);
    CHECK(fn->slots.items[bs].alloc_scope == 0);
    arena_destroy(arena);
}

/* ---- Negative verifier tests ---- */

static void test_verify_region_errors(void) {
    /* 1. region.exit without enter. */
    {
        arena_t *arena = arena_create(32 * 1024);
        ir_module_t mod = make_empty_module(arena);
        uint32_t fid = add_fn(&mod, "<main>", TYPE_UNIT);
        ir_builder_t b = {.arena = arena, .fn = &mod.fns.items[fid]};
        ir_block_id_t bb = add_block(&b, "entry");
        b.cur_bb = bb;
        emit_scope_enter(&b, 0);
        (void)emit_i(&b, (ir_inst_t){.op = IR_REGION_EXIT, .type = TYPE_UNIT,
                                     .aux_type = TYPE_NONE, .scope_id = 0}, false);
        emit_scope_exit(&b, 0);
        set_ret(&b, bb, IR_VAL_NONE);
        finish_fn(&b);
        diag_array_t diags = {0};
        CHECK(!ir_verify(&mod, &diags));
        CHECK(diags.len > 0);
        arena_destroy(arena);
    }

    /* 2. missing region.exit on one branch. */
    {
        arena_t *arena = arena_create(32 * 1024);
        ir_module_t mod = make_empty_module(arena);
        uint32_t fid = add_fn(&mod, "<main>", TYPE_UNIT);
        ir_builder_t b = {.arena = arena, .fn = &mod.fns.items[fid]};
        ir_block_id_t entry = add_block(&b, "entry");
        ir_block_id_t tbb = add_block(&b, "then");
        ir_block_id_t ebb = add_block(&b, "else");
        b.cur_bb = entry;
        emit_scope_enter(&b, 0);
        (void)emit_i(&b, (ir_inst_t){.op = IR_REGION_ENTER, .type = TYPE_UNIT,
                                     .aux_type = TYPE_NONE, .scope_id = 0}, false);
        set_cond_br(&b, entry, emit_const_bool(&b, true), tbb, ebb);
        b.cur_bb = tbb;
        (void)emit_i(&b, (ir_inst_t){.op = IR_REGION_EXIT, .type = TYPE_UNIT,
                                     .aux_type = TYPE_NONE, .scope_id = 0}, false);
        emit_scope_exit(&b, 0);
        set_ret(&b, tbb, IR_VAL_NONE);
        b.cur_bb = ebb;
        emit_scope_exit(&b, 0);
        set_ret(&b, ebb, IR_VAL_NONE);
        finish_fn(&b);
        diag_array_t diags = {0};
        CHECK(!ir_verify(&mod, &diags));
        CHECK(diags.len > 0);
        arena_destroy(arena);
    }

    /* 3. IR_ALLOC_REGION naming an inactive region. */
    {
        arena_t *arena = arena_create(32 * 1024);
        ir_module_t mod = make_empty_module(arena);
        uint32_t fid = add_fn(&mod, "<main>", TYPE_UNIT);
        ir_builder_t b = {.arena = arena, .fn = &mod.fns.items[fid]};
        ir_block_id_t bb = add_block(&b, "entry");
        b.cur_bb = bb;
        emit_scope_enter(&b, 0);
        (void)emit_i(&b, (ir_inst_t){.op = IR_ALLOC, .type = TYPE_I64, .aux_type = TYPE_NONE,
                                     .alloc = {.kind = IR_ALLOC_REGION, .scope_id = 0}}, true);
        emit_scope_exit(&b, 0);
        set_ret(&b, bb, IR_VAL_NONE);
        finish_fn(&b);
        diag_array_t diags = {0};
        CHECK(!ir_verify(&mod, &diags));
        CHECK(diags.len > 0);
        arena_destroy(arena);
    }

    /* 4. region still active at RET. */
    {
        arena_t *arena = arena_create(32 * 1024);
        ir_module_t mod = make_empty_module(arena);
        uint32_t fid = add_fn(&mod, "<main>", TYPE_UNIT);
        ir_builder_t b = {.arena = arena, .fn = &mod.fns.items[fid]};
        ir_block_id_t bb = add_block(&b, "entry");
        b.cur_bb = bb;
        emit_scope_enter(&b, 0);
        (void)emit_i(&b, (ir_inst_t){.op = IR_REGION_ENTER, .type = TYPE_UNIT,
                                     .aux_type = TYPE_NONE, .scope_id = 0}, false);
        set_ret(&b, bb, IR_VAL_NONE);
        finish_fn(&b);
        diag_array_t diags = {0};
        CHECK(!ir_verify(&mod, &diags));
        CHECK(diags.len > 0);
        arena_destroy(arena);
    }
}

/* ---- End-to-end JIT + AOT test with regions and multi-chunk allocs ---- */

static ir_module_t build_e2e_region_module(arena_t *arena) {
    ir_module_t mod = make_empty_module(arena);
    /* Create a 64-i64 shape (512 bytes) so 10 iterations exceed 4 KiB and force a new chunk. */
    shape_info_t big = {.name = str_from_cstr("big"), .nfields = 64};
    type_id_t *ftys = arena_alloc(arena, 64 * sizeof(type_id_t));
    for (uint32_t i = 0; i < 64; i++) {
        shape_member_t m = {.name = str_from_cstr("f"), .field_index = i,
                            .kind = MEMBER_FIELD, .bind_kind = BIND_TILDE};
        (void)array_push(arena, &big.members, m);
        ftys[i] = TYPE_I64;
    }
    (void)array_push(arena, (shape_info_array_t *)mod.shapes, big);
    type_id_t **all_ftys = arena_alloc(arena, sizeof(type_id_t *));
    all_ftys[0] = ftys;
    mod.shape_field_types = all_ftys;
    type_id_t big_ty = type_shape((type_table_t *)mod.types, 0);

    uint32_t fid = add_fn(&mod, "<main>", TYPE_I64);
    ir_builder_t b = {.arena = arena, .fn = &mod.fns.items[fid]};
    ir_slot_id_t acc = add_slot(&mod, b.fn, 0, TYPE_I64, BIND_TILDE, "acc");
    ir_slot_id_t i_slot = add_slot(&mod, b.fn, 0, TYPE_I64, BIND_TILDE, "i");

    ir_block_id_t entry = add_block(&b, "entry");
    ir_block_id_t cond = add_block(&b, "loop.cond");
    ir_block_id_t body = add_block(&b, "loop.body");
    ir_block_id_t exit_early = add_block(&b, "early");
    ir_block_id_t done = add_block(&b, "done");

    b.cur_bb = entry;
    emit_scope_enter(&b, 0);
    emit_store(&b, acc, emit_const_i64(&b, 0));
    emit_store(&b, i_slot, emit_const_i64(&b, 0));
    set_br(&b, entry, cond);

    /* Run 40 iterations allocating 128-byte objects in scope 0 (> 4 KiB -> forces new chunk). */
    b.cur_bb = cond;
    ir_val_t iv = emit_load(&b, i_slot, TYPE_I64);
    ir_val_t lt = emit_binop(&b, TOK_LT, TYPE_I64, TYPE_BOOL, iv, emit_const_i64(&b, 40));
    set_cond_br(&b, cond, lt, body, done);

    b.cur_bb = body;
    ir_val_t p = emit_alloc(&b, TYPE_I64);
    (void)emit_alloc(&b, big_ty); /* 128 bytes per iter -> > 5 KiB across 40 iters */
    ir_val_t cur_i = emit_load(&b, i_slot, TYPE_I64);
    emit_ptr_store(&b, p, cur_i, TYPE_I64);
    ir_val_t loaded = emit_ptr_load(&b, p, TYPE_I64);
    ir_val_t cur_acc = emit_load(&b, acc, TYPE_I64);
    emit_store(&b, acc, emit_binop(&b, TOK_PLUS, TYPE_I64, TYPE_I64, cur_acc, loaded));
    ir_val_t next_i = emit_binop(&b, TOK_PLUS, TYPE_I64, TYPE_I64, cur_i, emit_const_i64(&b, 1));
    emit_store(&b, i_slot, next_i);
    ir_val_t is_early = emit_binop(&b, TOK_EQ_EQ, TYPE_I64, TYPE_BOOL, next_i,
                                   emit_const_i64(&b, 10));
    set_cond_br(&b, body, is_early, exit_early, cond);

    /* Early exit path destroys region 0 before returning sum(0..9) = 45. */
    b.cur_bb = exit_early;
    ir_val_t er = emit_load(&b, acc, TYPE_I64);
    emit_scope_exit(&b, 0);
    set_ret(&b, exit_early, er);

    b.cur_bb = done;
    ir_val_t dr = emit_load(&b, acc, TYPE_I64);
    emit_scope_exit(&b, 0);
    set_ret(&b, done, dr);

    finish_fn(&b);
    return mod;
}

static void test_e2e_jit_and_aot_regions(void) {
    /* 1. JIT path */
    {
        arena_t *arena = arena_create(64 * 1024);
        ir_module_t mod = build_e2e_region_module(arena);
        REQUIRE(ir_infer_regions(&mod));
        diag_array_t diags = {0};
        REQUIRE(ir_verify(&mod, &diags));

        llvmgen_result_t gen = llvmgen_emit(arena, &mod, "region_e2e.xo");
        REQUIRE(gen.ok);
        FILE *tmp = tmpfile();
        REQUIRE(tmp != nullptr);
        int exit_code = -1;
        llvmgen_run_opts_t opts = { .exit_code_out = &exit_code };
        const char *err = nullptr;
        CHECK(llvmgen_jit_run_ex(arena, &gen, tmp, &opts, nullptr, &err));
        rewind(tmp);
        char buf[64] = {0};
        size_t n = fread(buf, 1, sizeof buf - 1, tmp);
        fclose(tmp);
        buf[n] = '\0';
        CHECK(exit_code == 45);
        CHECK(buf[0] == '\0');
        arena_destroy(arena);
    }

    /* 2. AOT path */
    {
        arena_t *arena = arena_create(64 * 1024);
        ir_module_t mod = build_e2e_region_module(arena);
        REQUIRE(ir_infer_regions(&mod));
        diag_array_t diags = {0};
        REQUIRE(ir_verify(&mod, &diags));

        llvmgen_result_t gen = llvmgen_emit(arena, &mod, "region_e2e.xo");
        REQUIRE(gen.ok);

        char obj_path[] = "/tmp/axon_region_e2e_XXXXXX.o";
        int ofd = mkstemps(obj_path, 2);
        REQUIRE(ofd >= 0);
        close(ofd);
        char bin_path[] = "/tmp/axon_region_e2e_XXXXXX";
        int bfd = mkstemp(bin_path);
        REQUIRE(bfd >= 0);
        close(bfd);

        CHECK(llvmgen_emit_object(arena, &gen, obj_path));
        llvmgen_dispose(&gen);

        pid_t pid = fork();
        REQUIRE(pid >= 0);
        if (pid == 0) {
            const char *cc = getenv("CC");
            if (cc == nullptr || cc[0] == '\0') {
                cc = "cc";
            }
            char *args[] = {(char *)cc, "-o", bin_path, obj_path, (char *)AXON_RUNTIME_OBJ, nullptr};
            execvp(cc, args);
            _exit(127);
        }
        int ws = 0;
        REQUIRE(waitpid(pid, &ws, 0) > 0);
        CHECK(WIFEXITED(ws) && WEXITSTATUS(ws) == 0);

        FILE *p = popen(bin_path, "r");
        REQUIRE(p != nullptr);
        char buf[64] = {0};
        size_t n = fread(buf, 1, sizeof buf - 1, p);
        int prc = pclose(p);
        buf[n] = '\0';
        CHECK(WIFEXITED(prc) && WEXITSTATUS(prc) == 45);
        CHECK(buf[0] == '\0');

        remove(obj_path);
        remove(bin_path);
        arena_destroy(arena);
    }
}

static void drop_rc_ptr_list(void *payload) {
    axon_list_t *list = payload;
    void **elems = list->data;
    for (int64_t i = 0; i < list->len; i++) {
        axon_rc_release(elems[i]);
    }
    axon_list_free_data(list->data);
}

static void drop_count_only(void *payload) {
    int **cnt = payload;
    (**cnt)++;
}

static void test_runtime_list_growth_and_drop(void) {
    /* Region list growth across multiple doublings (0 -> 4 -> 8 -> ... -> 256). */
    axon_region_t r;
    axon_region_init(&r);
    axon_list_t *rl = axon_list_new_region(&r, 0, sizeof(int64_t), alignof(int64_t));
    REQUIRE(rl != nullptr);
    CHECK(rl->owner == nullptr);
    CHECK(rl->region == &r);
    for (int64_t i = 0; i < 200; i++) {
        axon_list_reserve(rl, rl->len + 1, sizeof(int64_t), alignof(int64_t));
        ((int64_t *)rl->data)[rl->len++] = i * 7 - 3;
    }
    CHECK(rl->len == 200);
    CHECK(rl->cap >= 200);
    for (int64_t i = 0; i < 200; i++) {
        CHECK(((int64_t *)rl->data)[i] == i * 7 - 3);
    }
    axon_region_destroy(&r);

    /* RC list holding RC elements releases every element once when dropped. */
    int drops = 0;
    axon_list_t *rcl = axon_list_new_rc(0, sizeof(void *), alignof(void *), drop_rc_ptr_list);
    REQUIRE(rcl != nullptr);
    CHECK(rcl->owner == rcl);
    CHECK(rcl->region == nullptr);
    for (int i = 0; i < 12; i++) {
        int **elem = axon_rc_alloc(sizeof *elem, alignof(int *), drop_count_only);
        REQUIRE(elem != nullptr);
        *elem = &drops;
        axon_list_reserve(rcl, rcl->len + 1, sizeof(void *), alignof(void *));
        ((void **)rcl->data)[rcl->len++] = elem;
    }
    axon_rc_retain(rcl->owner);
    axon_rc_release(rcl->owner);
    CHECK(drops == 0);
    axon_rc_release(rcl->owner);
    CHECK(drops == 12);

    /* Plain RC list frees its buffer with axon_list_drop_plain. */
    axon_list_t *pl = axon_list_new_rc(1, sizeof(int64_t), alignof(int64_t), axon_list_drop_plain);
    REQUIRE(pl != nullptr);
    for (int64_t i = 0; i < 50; i++) {
        axon_list_reserve(pl, pl->len + 1, sizeof(int64_t), alignof(int64_t));
        ((int64_t *)pl->data)[pl->len++] = i;
    }
    axon_rc_release(pl->owner);
}

static void test_runtime_strbuf_region_and_rc(void) {
    axon_region_t r;
    axon_region_init(&r);
    axon_strbuf_t sb;

    /* Empty string in region and RC. */
    int64_t len = -1;
    axon_strbuf_init(&sb);
    char *empty_r = axon_strbuf_finish_region(&sb, &r, &len);
    CHECK(empty_r == nullptr && len == 0);

    axon_strbuf_init(&sb);
    char *empty_rc = axon_strbuf_finish_rc(&sb, &len);
    CHECK(empty_rc == nullptr && len == 0);
    axon_rc_release(empty_rc); /* no-op on NULL */

    /* Formatted region string. */
    axon_strbuf_init(&sb);
    axon_strbuf_str(&sb, "n=");
    axon_strbuf_i64(&sb, -42);
    axon_strbuf_str(&sb, " u=");
    axon_strbuf_ui64(&sb, 7);
    axon_strbuf_str(&sb, " b=");
    axon_strbuf_bool(&sb, 1);
    axon_strbuf_str(&sb, " q=");
    axon_strbuf_str_quoted(&sb, "a\"b\\c", 5);
    char *sr = axon_strbuf_finish_region(&sb, &r, &len);
    REQUIRE(sr != nullptr);
    CHECK(len == 25);
    CHECK(memcmp(sr, "n=-42 u=7 b=| q=\"a\\\"b\\\\c\"", 25) == 0);

    /* RC string carries its own owner pointer (ptr == owner). */
    axon_strbuf_init(&sb);
    axon_strbuf_bytes(&sb, "hi\0!", 4);
    char *src = axon_strbuf_finish_rc(&sb, &len);
    REQUIRE(src != nullptr);
    CHECK(len == 4);
    CHECK(memcmp(src, "hi\0!", 4) == 0);
    axon_rc_retain(src);
    axon_rc_release(src);
    axon_rc_release(src);

    axon_region_destroy(&r);
}

/* A text starts in the free part of its region, and stays there if it fits. */
static void test_runtime_strbuf_in_region(void) {
    char text[600];
    for (size_t i = 0; i < sizeof text; i++) {
        text[i] = (char)('a' + i % 26);
    }
    /* What is taken of the region before, and how long the text is. */
    for (size_t used = 0; used <= AXON_REGION_INLINE_CAP; used++) {
        for (size_t n = 1; n <= sizeof text; n += n < 270 ? 1 : 97) {
            axon_region_t r;
            axon_region_init(&r);
            (void)axon_region_alloc(&r, used, 1);
            axon_strbuf_room_t sb;
            axon_strbuf_open_region(&sb, &r);
            axon_strbuf_bytes(&sb.sb, text, (int64_t)(n / 2));
            axon_strbuf_bytes(&sb.sb, text + n / 2, (int64_t)(n - n / 2));
            int64_t len = 0;
            char *out = axon_strbuf_finish_region(&sb.sb, &r, &len);
            char *next = axon_region_alloc(&r, 8, 1);
            memset(next, '-', 8);
            REQUIRE(len == (int64_t)n && memcmp(out, text, n) == 0);
            axon_region_destroy(&r);
        }
    }

    /* The region is full, and the text happens to be in the memory right behind it. */
    axon_region_t r;
    axon_region_init(&r);
    axon_strbuf_t sb;
    axon_strbuf_init(&sb);
    axon_strbuf_bytes(&sb, text, 300);
    r.cur = r.end = (uint8_t *)sb.data;
    int64_t len = 0;
    char *out = axon_strbuf_finish_region(&sb, &r, &len);
    CHECK(len == 300 && memcmp(out, text, 300) == 0);
    axon_region_destroy(&r);
}

static void test_runtime_region_inline_buffer(void) {
    axon_region_t r;
    axon_rt_stats_reset(true);
    axon_region_init(&r);
    /* Small allocations fit inside the 256 B inline buffer with zero heap chunks. */
    uint8_t *a = axon_region_alloc(&r, 64, 16);
    uint8_t *b = axon_region_alloc(&r, 64, 8);
    REQUIRE(a != nullptr && b != nullptr);
    memset(a, 0x3A, 64);
    memset(b, 0xC5, 64);
    axon_rt_stats_t st = axon_rt_stats_get();
    CHECK(st.region_inits == 1);
    CHECK(st.region_chunks == 0);
    CHECK(st.region_allocs == 2);
    CHECK(st.region_bytes == 128);

    /* Overflowing the inline buffer seamlessly allocates a heap chunk. */
    uint8_t *c = axon_region_alloc(&r, 256, 16);
    REQUIRE(c != nullptr);
    memset(c, 0x55, 256);
    st = axon_rt_stats_get();
    CHECK(st.region_chunks == 1);
    CHECK(a[0] == 0x3A && b[63] == 0xC5 && c[255] == 0x55);
    axon_region_destroy(&r);
    axon_rt_stats_reset(false);
}

int main(void) {
    RUN(test_runtime_region_basic_and_align);
    RUN(test_runtime_region_growth_and_oversized);
    RUN(test_runtime_region_nested_independent);
    RUN(test_runtime_region_inline_buffer);
    RUN(test_runtime_rc_lifecycle_and_nested_drop);
    RUN(test_runtime_list_growth_and_drop);
    RUN(test_runtime_strbuf_region_and_rc);
    RUN(test_runtime_strbuf_in_region);
    RUN(test_infer_inner_stays_in_inner_and_unused_scope_has_no_region);
    RUN(test_infer_outer_store_promotes);
    RUN(test_infer_returned_and_call_summaries);
    RUN(test_infer_loop_promotes_and_early_exits_destroy_region);
    RUN(test_infer_shape_field_follows_container);
    RUN(test_verify_region_errors);
    RUN(test_e2e_jit_and_aot_regions);
    return test_failures == 0 ? 0 : 1;
}
