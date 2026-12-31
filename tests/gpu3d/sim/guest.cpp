// What the GPU 3D renderer needs from the system around it in the harness: a jump to the host for each GX2 function,
// which latte.cpp stands in for, and the few functions of the app and the OS it calls
// Copyright 2026 michyprima

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <malloc.h>
#include <thread>
#include <unordered_map>
#include <coreinit/memdefaultheap.h>
#include <coreinit/systeminfo.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include "layout.h"

// The host watches the instruction at each call's address, with the arguments as the caller left them; r12 is free to use
__asm__(
    ".set gx2Call, " GUEST_STR(GUEST_GX2_CALLS) "\n"
#define GX2_CALL(name) \
    ".section .text." #name ",\"ax\",@progbits\n" \
    ".global " #name "\n" \
    ".type " #name ", @function\n" \
    #name ":\n" \
    "    lis 12, gx2Call@h\n" \
    "    ori 12, 12, gx2Call@l\n" \
    "    mtctr 12\n" \
    "    bctr\n" \
    ".size " #name ", . - " #name "\n" \
    ".previous\n" \
    ".set gx2Call, gx2Call + 4\n"
#include "gx2_calls.h"
#undef GX2_CALL
);

extern "C" {
OSSystemInfo *OSGetSystemInfo() {
    // The renderer turns times into units with the bus clock; a tick is a microsecond here
    static OSSystemInfo info;
    info.busClockSpeed = 4000000;
    return &info;
}
OSTime OSGetSystemTime() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
OSTime OSGetTime() { return OSGetSystemTime(); }
void OSSleepTicks(OSTime ticks) { std::this_thread::sleep_for(std::chrono::nanoseconds(OSTicksToNanoseconds(ticks))); }
int32_t OSGetThreadPriority(OSThread*) { return 16; }

// The renderer only starts with a thread of the OS's own, so they're real ones here, unlike in wut_stubs.cpp
static std::unordered_map<OSThread*, std::thread*> threads;
BOOL OSCreateThread(OSThread *thread, OSThreadEntryPointFn entry, int32_t argc, void *argv, void*, uint32_t, int32_t,
        OSThreadAttributes) {
    // Threads only switch when the running one waits, so this one starts after the creator's done with it
    threads[thread] = new std::thread([=] { entry(argc, (const char**)argv); });
    return TRUE;
}
BOOL OSJoinThread(OSThread *thread, int*) {
    auto it = threads.find(thread);
    if (it == threads.end()) return FALSE;
    it->second->join();
    delete it->second;
    threads.erase(it);
    return TRUE;
}

// MEM1, the GPU's own memory, is just more of the heap
void *GfxHeapAllocMEM1(uint32_t size, uint32_t alignment) { return memalign(std::abs(int32_t(alignment)), size); }
void *GfxHeapAllocMEM2(uint32_t size, uint32_t alignment) { return memalign(alignment, size); }
void GfxHeapFreeMEM1(void *block) { free(block); }
void GfxHeapFreeMEM2(void *block) { free(block); }
static void *defaultAlloc(uint32_t size, int32_t alignment) { return memalign(std::abs(alignment), size); }
static void defaultFree(void *block) { free(block); }
MEMAllocFromDefaultHeapExFn MEMAllocFromDefaultHeapEx = defaultAlloc;
MEMFreeToDefaultHeapFn MEMFreeToDefaultHeap = defaultFree;

BOOL WHBLogPrintf(const char *format, ...) {
    va_list args;
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
    fputc('\n', stderr);
    return TRUE;
}
}

#ifndef GUEST_UI // The app has its own
FILE *openHangReport(const char *reason) {
    fprintf(stderr, "%s\n", reason);
    return nullptr;
}
#endif
size_t freeHeapBytes() { return 512 << 20; }
