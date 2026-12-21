/*
 * tests/unit/types/types/types.c - Unit tests for src/types/types/types.c.
 */

#include <string.h>

#include "base/arena.h"
#include "test.h"
#include "types/types.h"

static void test_type_table_interning_and_preds(void) {
    arena_t *arena = arena_create(16 * 1024);
    REQUIRE(arena != nullptr);
    type_table_t tt = {0};
    REQUIRE(type_table_init(&tt, arena));
    CHECK(type_is_int(TYPE_I64));
    CHECK(type_is_signed_int(TYPE_I64));
    CHECK(type_is_unsigned_int(TYPE_UI8));
    CHECK(type_is_float(TYPE_F64));
    CHECK(type_is_numeric(TYPE_I32));
    CHECK(!type_is_numeric(TYPE_BOOL));
    CHECK(type_is_primitive(TYPE_BOOL));
    CHECK(type_is_sentinel(TYPE_ERROR));
    type_id_t l1 = type_list(&tt, TYPE_I64);
    type_id_t l2 = type_list(&tt, TYPE_I64);
    CHECK(l1 == l2);
    CHECK(type_is_list(&tt, l1));
    CHECK(type_list_elem(&tt, l1) == TYPE_I64);
    char buf[32];
    CHECK(strcmp(type_name(&tt, l1, buf, sizeof buf), "[i64]") == 0);
    CHECK(type_from_width_name(STR("ui16")) == TYPE_UI16);
    arena_destroy(arena);
}

int main(void) {
    RUN(test_type_table_interning_and_preds);
    return test_failures != 0;
}
