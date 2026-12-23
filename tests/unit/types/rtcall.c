/*
 * tests/unit/types/rtcall.c - Unit tests for src/types/rtcall.c.
 */

#include "types/rtcall.h"

#include <string.h>

#include "base/arena.h"
#include "test.h"

static void test_rows(void) {
    CHECK(rtcall_find(STR("no_such_call")) == RTCALL_NONE);
    CHECK(rtcall_get(RTCALL_NONE) == nullptr);
    uint32_t n = 0;
    while (rtcall_get(n) != nullptr) {
        const rtcall_t *call = rtcall_get(n);
        /* Names are unique, and every argument is a type the ABI knows. */
        CHECK(rtcall_find((str_t){.ptr = call->name, .len = strlen(call->name)}) == n);
        for (uint32_t i = 0; i < call->nargs; i++) {
            CHECK(call->args[i] == TYPE_STR || call->args[i] == TYPE_I64);
        }
        n++;
    }
    CHECK(n > 0);
}

static void test_types_agree(void) {
    arena_t *arena = arena_create(16 * 1024);
    REQUIRE(arena != nullptr);
    type_table_t types;
    REQUIRE(type_table_init(&types, arena));
    for (uint32_t i = 0; rtcall_get(i) != nullptr; i++) {
        const rtcall_t *call = rtcall_get(i);
        type_id_t ty = rtcall_type(&types, call);
        CHECK(ty != TYPE_NONE);
        CHECK(rtcall_returns(&types, call, ty));
        CHECK(!rtcall_returns(&types, call, TYPE_BOOL));
    }
    arena_destroy(arena);
}

int main(void) {
    RUN(test_rows);
    RUN(test_types_agree);
    return test_failures != 0;
}
