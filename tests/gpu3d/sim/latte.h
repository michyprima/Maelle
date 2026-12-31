// The Wii U's GPU in software, as far as the GPU 3D renderer uses it, see README.md
// Copyright 2026 michyprima
#pragma once

#include <cstdint>

// The arguments of a call, as the PowerPC ABI passes them, and its result in r3 and r4
struct GuestArgs {
    uint32_t r[8]; // r3 to r10
    double f[8]; // f1 to f8
    uint32_t stack; // Where the arguments that don't fit in registers start
    uint32_t result[2];
};

enum Gx2Call {
#define GX2_CALL(name) CALL_##name,
#include "gx2_calls.h"
#undef GX2_CALL
    GX2_CALL_COUNT
};

// Guest memory starts at base, big-endian
void latteInit(uint8_t *base);
void latteCall(uint32_t call, GuestArgs &args);
