/*
 * types/rtcall.c - The `runtime.<name>` call table (see types/rtcall.h).
 */

#include "types/rtcall.h"

#include <stddef.h>

static const rtcall_t rtcalls[] = {
    /* Ids are hashed into cached objects: append rows, never reorder them. */
    {"os_args", "xo_os_args", RTCALL_LIST, 0, {}},
    {"os_env", "xo_os_env", RTCALL_RES_STR, 1, {TYPE_STR}},
    {"fs_read", "xo_fs_read", RTCALL_RES_STR, 2, {TYPE_STR, TYPE_I64}},
    {"fs_list", "xo_fs_list", RTCALL_RES_LIST, 1, {TYPE_STR}},
    {"fs_kind", "xo_fs_kind", RTCALL_I64, 1, {TYPE_STR}},
    {"io_read", "xo_io_read", RTCALL_RES_STR, 0, {}},
    {"io_write", "xo_io_write", RTCALL_UNIT, 4, {TYPE_I64, TYPE_STR, TYPE_I64, TYPE_I64}},
    {"io_is_tty", "xo_io_is_tty", RTCALL_I64, 1, {TYPE_I64}},
    {"str_find", "xo_str_find", RTCALL_I64, 3, {TYPE_STR, TYPE_STR, TYPE_I64}},
    {"str_find_byte", "xo_str_find_byte", RTCALL_I64, 3, {TYPE_STR, TYPE_I64, TYPE_I64}},
    {"str_count_byte", "xo_str_count_byte", RTCALL_I64, 4,
     {TYPE_STR, TYPE_I64, TYPE_I64, TYPE_I64}},
    {"fs_real", "xo_fs_real", RTCALL_RES_STR, 1, {TYPE_STR}},
    {"regex_compile", "xo_regex_compile", RTCALL_RES_STR, 2, {TYPE_STR, TYPE_STR}},
    {"regex_names", "xo_regex_names", RTCALL_LIST, 1, {TYPE_STR}},
    {"regex_has", "xo_regex_has", RTCALL_I64, 3, {TYPE_STR, TYPE_STR, TYPE_I64}},
    {"regex_matches", "xo_regex_matches", RTCALL_INTS, 6,
     {TYPE_STR, TYPE_STR, TYPE_I64, TYPE_I64, TYPE_I64, TYPE_I64}},
    {"regex_lines", "xo_regex_lines", RTCALL_INTS, 5,
     {TYPE_STR, TYPE_STR, TYPE_I64, TYPE_I64, TYPE_I64}},
    {"os_run", "xo_os_run", RTCALL_RES_STR, 2, {TYPE_STR, TYPE_STR}},
    {"fs_stat", "xo_fs_stat", RTCALL_INTS, 1, {TYPE_STR}},
    {"str_cut", "xo_str_cut", RTCALL_RES_STR, 3, {TYPE_STR, TYPE_I64, TYPE_I64}},
    {"str_decode", "xo_str_decode", RTCALL_RES_STR, 2, {TYPE_STR, TYPE_STR}},
    {"now_ns", "xo_time_ns", RTCALL_I64, 0, {}},
    {"str_of_byte", "xo_str_of_byte", RTCALL_RES_STR, 1, {TYPE_I64}},
    {"fs_map", "xo_fs_map", RTCALL_RES_STR, 1, {TYPE_STR}},
    {"io_read_lines", "xo_io_read_lines", RTCALL_RES_STR, 0, {}},
    {"io_hold", "xo_io_hold", RTCALL_UNIT, 0, {}},
    {"io_held", "xo_io_held", RTCALL_LIST, 0, {}},
    {"str_find_last_byte", "xo_str_find_last_byte", RTCALL_I64, 3, {TYPE_STR, TYPE_I64, TYPE_I64}},
    {"os_limit_threads", "xo_os_limit_threads", RTCALL_UNIT, 1, {TYPE_I64}},
};

static constexpr uint32_t NRTCALLS = sizeof rtcalls / sizeof rtcalls[0];

uint32_t rtcall_find(str_t name) {
    for (uint32_t i = 0; i < NRTCALLS; i++) {
        if (str_eq_cstr(name, rtcalls[i].name)) {
            return i;
        }
    }
    return RTCALL_NONE;
}

const rtcall_t *rtcall_get(uint32_t id) {
    return id < NRTCALLS ? &rtcalls[id] : nullptr;
}

type_id_t rtcall_type(type_table_t *types, const rtcall_t *call) {
    type_id_t ok = TYPE_STR;
    switch (call->ret) {
    case RTCALL_UNIT:
        return TYPE_UNIT;
    case RTCALL_I64:
        return TYPE_I64;
    case RTCALL_LIST:
        return type_list(types, TYPE_STR);
    case RTCALL_INTS:
        return type_list(types, TYPE_I64);
    case RTCALL_RES_LIST:
        ok = type_list(types, TYPE_STR);
        break;
    case RTCALL_RES_STR:
        break;
    }
    return ok == TYPE_NONE ? TYPE_NONE : type_result(types, ok, TYPE_STR);
}

bool rtcall_returns(const type_table_t *types, const rtcall_t *call, type_id_t type) {
    if (call->ret == RTCALL_UNIT || call->ret == RTCALL_I64) {
        return type == (call->ret == RTCALL_UNIT ? TYPE_UNIT : TYPE_I64);
    }
    if (call->ret == RTCALL_INTS) {
        return type_is_list(types, type) && type_list_elem(types, type) == TYPE_I64;
    }
    if (call->ret != RTCALL_LIST) {
        const result_sig_t *rs = type_result_sig(types, type);
        if (rs == nullptr || rs->err != TYPE_STR) {
            return false;
        }
        type = rs->ok;
        if (call->ret == RTCALL_RES_STR) {
            return type == TYPE_STR;
        }
    }
    return type_is_list(types, type) && type_list_elem(types, type) == TYPE_STR;
}
