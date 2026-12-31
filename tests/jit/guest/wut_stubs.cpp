// The wut system functions the core calls, for guest builds against wut's own headers (JIT_GUEST_WUT=1)
// They behave like the stand-ins in shim/coreinit/all.h: threads fall back to std::thread, cache upkeep does nothing,
// and the codegen area is the fixed one host.cpp maps

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <coreinit/atomic.h>
#include <coreinit/cache.h>
#include <coreinit/codegen.h>
#include <coreinit/core.h>
#include <coreinit/debug.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include "layout.h"

extern "C" {

BOOL OSCompareAndSwapAtomicEx(volatile uint32_t *ptr, uint32_t compare, uint32_t value, uint32_t *old) {
    bool done = __atomic_compare_exchange_n(ptr, &compare, value, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    *old = compare;
    return done;
}

uint32_t OSSwapAtomic(volatile uint32_t *ptr, uint32_t value) {
    return __atomic_exchange_n(ptr, value, __ATOMIC_SEQ_CST);
}

OSTick OSGetSystemTick() {
    return (OSTick)std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

uint32_t OSGetCoreId() { return 1; }
OSThread *OSGetCurrentThread() { static OSThread thread; return &thread; }
#ifndef GUEST_GPU // The simulated GPU has its own, see tests/gpu3d/sim/guest.cpp
BOOL OSCreateThread(OSThread*, OSThreadEntryPointFn, int32_t, void*, void*, uint32_t, int32_t, OSThreadAttributes) {
    return FALSE;
}
BOOL OSJoinThread(OSThread*, int*) { return TRUE; }
#endif
OSThreadDeallocatorFn OSSetThreadDeallocator(OSThread*, OSThreadDeallocatorFn) { return nullptr; }
BOOL OSSetThreadRunQuantum(OSThread*, uint32_t) { return TRUE; }
int32_t OSResumeThread(OSThread*) { return 0; }
BOOL OSSetThreadPriority(OSThread*, int32_t) { return TRUE; }
void OSSetThreadName(OSThread*, const char*) {}

void DCFlushRange(void*, uint32_t) {}
void DCInvalidateRange(void*, uint32_t) {}
void ICInvalidateRange(void*, uint32_t) {}

uint32_t OSGetCodegenCore() { return 1; }
BOOL OSSwitchSecCodeGenMode(OSCodegenSecMode) { return TRUE; }
void OSGetCodegenVirtAddrRange(void **address, uint32_t *size) {
    *address = (void*)GUEST_CODEGEN;
    *size = GUEST_CODEGEN_SIZE;
}

void OSFatal(const char *message) {
    puts(message);
    abort();
}

int __os_snprintf(char *buffer, size_t size, const char *format, ...) {
    va_list args;
    va_start(args, format);
    int length = vsnprintf(buffer, size, format, args);
    va_end(args);
    return length;
}

}
