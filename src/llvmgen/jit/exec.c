/*
 * llvmgen/jit/exec.c - Entry-point ABI shims, stdout muting, and
 * benchmark timing helpers for ORC LLJIT.
 */

#include "llvmgen/jit/internal.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>

#include "base/time.h"
#include "xo_rt.h"

int lg_jit_run_exit_code(type_id_t ty, LLVMOrcExecutorAddress addr) {
    switch (ty) {
    case TYPE_UNIT: {
        void (*fn)(void) = (void (*)(void))(uintptr_t)addr;
        fn();
        return 0;
    }
    case TYPE_I8: {
        int8_t (*fn)(void) = (int8_t (*)(void))(uintptr_t)addr;
        return (int)((uint64_t)(int64_t)fn() & 0xFFu);
    }
    case TYPE_I16: {
        int16_t (*fn)(void) = (int16_t (*)(void))(uintptr_t)addr;
        return (int)((uint64_t)(int64_t)fn() & 0xFFu);
    }
    case TYPE_I32: {
        int32_t (*fn)(void) = (int32_t (*)(void))(uintptr_t)addr;
        return (int)((uint64_t)(int64_t)fn() & 0xFFu);
    }
    case TYPE_I64: {
        int64_t (*fn)(void) = (int64_t (*)(void))(uintptr_t)addr;
        return (int)((uint64_t)fn() & 0xFFu);
    }
    case TYPE_UI8: {
        uint8_t (*fn)(void) = (uint8_t (*)(void))(uintptr_t)addr;
        return (int)(fn() & 0xFFu);
    }
    case TYPE_UI16: {
        uint16_t (*fn)(void) = (uint16_t (*)(void))(uintptr_t)addr;
        return (int)(fn() & 0xFFu);
    }
    case TYPE_UI32: {
        uint32_t (*fn)(void) = (uint32_t (*)(void))(uintptr_t)addr;
        return (int)(fn() & 0xFFu);
    }
    case TYPE_UI64: {
        uint64_t (*fn)(void) = (uint64_t (*)(void))(uintptr_t)addr;
        return (int)(fn() & 0xFFu);
    }
    case TYPE_BOOL: {
        uint8_t (*fn)(void) = (uint8_t (*)(void))(uintptr_t)addr;
        (void)fn();
        return 1;
    }
    case TYPE_F32: {
        float (*fn)(void) = (float (*)(void))(uintptr_t)addr;
        (void)fn();
        return 1;
    }
    case TYPE_F64: {
        double (*fn)(void) = (double (*)(void))(uintptr_t)addr;
        (void)fn();
        return 1;
    }
    default: {
        void *(*fn)(void) = (void *(*)(void))(uintptr_t)addr;
        (void)fn();
        return 1;
    }
    }
}


int lg_jit_cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a;
    uint64_t y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

/* Redirects fd 1 to /dev/null and returns the saved stdout fd (or -1 on error). */
int lg_jit_mute_stdout_begin(void) {
    fflush(stdout);
    int devnull = open("/dev/null", O_WRONLY);
    if (devnull < 0) {
        return -1;
    }
    int saved = dup(STDOUT_FILENO);
    if (saved < 0) {
        close(devnull);
        return -1;
    }
    if (dup2(devnull, STDOUT_FILENO) < 0) {
        close(saved);
        close(devnull);
        return -1;
    }
    close(devnull);
    return saved;
}

void lg_jit_mute_stdout_end(int saved) {
    if (saved < 0) {
        return;
    }
    fflush(stdout);
    (void)dup2(saved, STDOUT_FILENO);
    close(saved);
}

/* Invokes the entry function once, discarding scalar return values cleanly. */
void lg_jit_call_entry_discard(type_id_t ty, bool is_wrapper, LLVMOrcExecutorAddress addr) {
    if (is_wrapper || ty == TYPE_UNIT) {
        void (*fn)(void) = (void (*)(void))(uintptr_t)addr;
        fn();
        return;
    }
    switch (ty) {
    case TYPE_BOOL: {
        uint8_t (*fn)(void) = (uint8_t (*)(void))(uintptr_t)addr;
        volatile uint8_t sink = fn();
        (void)sink;
        break;
    }
    case TYPE_I8: {
        int8_t (*fn)(void) = (int8_t (*)(void))(uintptr_t)addr;
        volatile int8_t sink = fn();
        (void)sink;
        break;
    }
    case TYPE_I16: {
        int16_t (*fn)(void) = (int16_t (*)(void))(uintptr_t)addr;
        volatile int16_t sink = fn();
        (void)sink;
        break;
    }
    case TYPE_I32: {
        int32_t (*fn)(void) = (int32_t (*)(void))(uintptr_t)addr;
        volatile int32_t sink = fn();
        (void)sink;
        break;
    }
    case TYPE_I64: {
        int64_t (*fn)(void) = (int64_t (*)(void))(uintptr_t)addr;
        volatile int64_t sink = fn();
        (void)sink;
        break;
    }
    case TYPE_UI8: {
        uint8_t (*fn)(void) = (uint8_t (*)(void))(uintptr_t)addr;
        volatile uint8_t sink = fn();
        (void)sink;
        break;
    }
    case TYPE_UI16: {
        uint16_t (*fn)(void) = (uint16_t (*)(void))(uintptr_t)addr;
        volatile uint16_t sink = fn();
        (void)sink;
        break;
    }
    case TYPE_UI32: {
        uint32_t (*fn)(void) = (uint32_t (*)(void))(uintptr_t)addr;
        volatile uint32_t sink = fn();
        (void)sink;
        break;
    }
    case TYPE_UI64: {
        uint64_t (*fn)(void) = (uint64_t (*)(void))(uintptr_t)addr;
        volatile uint64_t sink = fn();
        (void)sink;
        break;
    }
    case TYPE_F32: {
        float (*fn)(void) = (float (*)(void))(uintptr_t)addr;
        volatile float sink = fn();
        (void)sink;
        break;
    }
    case TYPE_F64: {
        double (*fn)(void) = (double (*)(void))(uintptr_t)addr;
        volatile double sink = fn();
        (void)sink;
        break;
    }
    default: {
        void *(*fn)(void) = (void *(*)(void))(uintptr_t)addr;
        void *volatile sink = fn();
        (void)sink;
        break;
    }
    }
}

