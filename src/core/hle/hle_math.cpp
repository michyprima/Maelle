/*
    Copyright 2026 michyprima

    This file is part of Maelle.

    Maelle is free software: you can redistribute it and/or modify it
    under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    Maelle is distributed in the hope that it will be useful, but
    WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
    General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with Maelle. If not, see <https://www.gnu.org/licenses/>.
*/

#include <initializer_list>

#include "hle_math.h"
#include "../core.h"

// Math routines that many games have, from the SDK's library and its compiler's, recognized by the JIT when it compiles
// an exact copy, and the loop that moves Hero of Sparta's models, a vertex at a time. They're only used with fast timing,
// since each runs in one go, which an interrupt can't stop
// They're told apart by their length, first instruction and an FNV-1a hash of their words, where calls are hashed without
// where they go, since that differs between builds; the loop's calls are followed instead, to check what they call
struct Routine { uint32_t first, words; uint64_t hash; };
enum { MULTIPLY, ADD, SUBTRACT, TRANSFORM, SKIN, NATIVE_COUNT, VERTEX = NATIVE_COUNT, WIDEN, NARROW };
static const Routine routines[] = {
    { 0xE0202001, 31, 0x00E0DA2FF990337E }, // Single-precision multiply
    { 0xE0302001, 40, 0xE58B31D3873EFFB1 }, // Single-precision add
    { 0xE0302001, 74, 0x8E03CA0EF8D9B6CD }, // Single-precision subtract
    { 0xE92D47F0, 38, 0x7FCD7BA9CB59C895 }, // Fixed-point vector times a 4x3 matrix
    { 0xE5971008, 88, 0x32ADD38A58F6A27F }, // Hero of Sparta's loop: a vertex and its normal moved by a bone, times a weight
    { 0xE92D40F8, 24, 0xE32AF8F3E15E36F6 }, // What the loop calls: 16-bit coordinates times a matrix
    { 0xE1D130F0, 7, 0xA9C68BDE8F7CC003 }, // 16-bit coordinates to 32-bit ones
    { 0xE5913000, 7, 0x9696DF9EBBD0A6DB }, // And back
};

static bool matches(Memory &mem, uint32_t address, int id) {
    // Check if a routine is at an address in main RAM, going through the memory map since it can be anywhere there
    const Routine &routine = routines[id];
    if ((address >> 24) != 0x02 || (address & 3) || mem.read<uint32_t>(false, address) != routine.first) return false;
    uint64_t hash = 0xCBF29CE484222325;
    for (uint32_t i = 0; i < routine.words; i++) {
        uint32_t op = mem.read<uint32_t>(false, address + i * 4);
        if ((op & 0x0F000000) == 0x0B000000) op &= 0xFF000000; // BL
        hash = (hash ^ op) * 0x100000001B3;
    }
    return hash == routine.hash;
}

static bool callsMatch(Memory &mem, uint32_t address, int id, std::initializer_list<int> calls) {
    // Check that a routine's calls go to copies of these, in order
    auto call = calls.begin();
    for (uint32_t i = 0; i < routines[id].words; i++) {
        uint32_t op = mem.read<uint32_t>(false, address + i * 4);
        if ((op & 0x0F000000) != 0x0B000000) continue;
        uint32_t target = address + i * 4 + 8 + (int32_t(op << 8) >> 6);
        if (call == calls.end() || !matches(mem, target, *call)) return false;
        if (*call++ == VERTEX && !callsMatch(mem, target, VERTEX, { WIDEN, TRANSFORM, NARROW })) return false;
    }
    return call == calls.end();
}

int HleMath::find(Core *core, uint32_t address) {
    // Get the routine at an address, if it doesn't cross into the next page, or -1
    Memory &mem = core->memory;
    for (int i = 0; i < NATIVE_COUNT; i++) {
        if ((address & 0xFFF) + routines[i].words * 4 > 0x1000 || !matches(mem, address, i)) continue;
        if (i == SKIN && !callsMatch(mem, address, i, { VERTEX, WIDEN, NARROW, VERTEX, WIDEN, NARROW })) continue;
        return i;
    }
    return -1;
}

uint32_t HleMath::size(int id) {
    // Get how many bytes of code a routine's recognized by
    return routines[id].words * 4;
}

// Flags and operations named like the instructions they stand for; the compiler drops the ones nothing uses
#define LOGIC(x) { uint32_t t = (x); n = t >> 31; z = !t; }
#define SUBS(d, a, b) { uint32_t a_ = (a), b_ = (b), t = a_ - b_; c = a_ >= b_; \
    v = ((a_ ^ b_) & (a_ ^ t)) >> 31; n = t >> 31; z = !t; d = t; }
#define ADDS(d, a, b) { uint32_t a_ = (a), b_ = (b), t = a_ + b_; c = t < a_; \
    v = (~(a_ ^ b_) & (a_ ^ t)) >> 31; n = t >> 31; z = !t; d = t; }
#define RET(cycles) { r[0] = r0; r[1] = r1; r[2] = r2; r[3] = r3; r[4] = ip; \
    flags = (n << 31) | (z << 30) | (c << 29) | (v << 28); return (cycles); }

// Each takes r0-r3 and ip, and returns the cycles, or 0 without changing anything for what's left to the original
static FORCE_INLINE int fmul(uint32_t *r, uint32_t &flags) {
    uint32_t r0 = r[0], r1 = r[1], r2, r3, ip, n, z, c = (flags >> 29) & 1, v = (flags >> 28) & 1;
    r2 = (r0 ^ r1) & 0x80000000;
    r3 = (r0 >> 23) & 0xFF;
    ip = (r1 >> 23) & 0xFF;
    if (r3 - 1 >= 254 || ip - 1 >= 254) return 0;
    r0 = (r0 << 8) | 0x80000000;
    r1 = (r1 << 8) | 0x80000000;
    ip += r3;
    uint64_t res = uint64_t(r0) * r1;
    r1 = res, r3 = res >> 32;
    r0 = r3;
    if (!(r0 >> 31)) r0 += r0, ip--;
    ip -= 127;
    if (int32_t(ip) < 0 || int32_t(ip) >= 254) return 0;
    { uint32_t t; SUBS(t, ip, 254); (void)t; }
    r3 = r0 & 0xFF;
    r0 = r2 | (r0 >> 8);
    r0 += ip << 23;
    LOGIC(r3 & 128);
    if (z) RET(31);
    c = (r3 >> 7) & 1;
    r1 |= r3 << 25;
    LOGIC(r1);
    if (z) { r3 = r0 & 1; LOGIC(r3); }
    if (!z) r0++;
    RET(35);
}

static FORCE_INLINE int roundSum(uint32_t *r, uint32_t &flags, uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3, uint32_t ip,
    uint32_t c, uint32_t v, int cycles) {
    uint32_t n, z;
    r1 = r0 & 0xFF;
    r0 += r0;
    r0 >>= 9;
    r0 |= r3 << 23;
    LOGIC(r1 & 128);
    if (z) RET(cycles + 8);
    r1 &= 127;
    LOGIC(r1);
    if (z) { r1 = r0 & 1; LOGIC(r1); }
    if (!z) r0++;
    RET(cycles + 12);
}

static FORCE_INLINE int addsub(uint32_t *r, uint32_t &flags, bool sub) {
    uint32_t r0 = r[0], r1 = r[1], r2, r3, ip, n, z, c = (flags >> 29) & 1, v = (flags >> 28) & 1;
    int cycles = 2;
    bool differ = (r0 ^ r1) >> 31;
    if (differ) r1 ^= 0x80000000, cycles += 2;
    if (differ != sub) {
        // Magnitudes subtract
        SUBS(ip, r0, r1);
        if (!c) ip ^= 0x80000000, r0 -= ip, r1 += ip;
        r2 = 0x80000000;
        r3 = r0 >> 23;
        r0 = r2 | (r0 << 8);
        ip = r3 & 0xFF;
        if (ip - 1 >= 254) return 0;
        ip = r1 >> 23;
        r1 = r2 | (r1 << 8);
        r2 = ip & 0xFF;
        if (!r2) return 0;
        cycles += 16; // Up to the subtraction of the exponents
        ip = r3 - ip;
        bool large = false;
        if (ip) {
            uint32_t s = (32 - ip) & 0xFF; // LSLS by a register, which sets the carry that the subtraction replaces
            r2 = s < 32 ? (r1 << s) : 0;
            r1 = ip < 32 ? (r1 >> ip) : 0;
            if (r2) r1 |= 1;
            SUBS(r0, r0, r1);
            large = !n;
            if (!large) return roundSum(r, flags, r0, r1, r2, r3, ip, c, v, cycles + 9);
            cycles += 11;
        }
        else {
            SUBS(r0, r0, r1);
            if (z) return 0;
            cycles += 5;
        }
        r2 = (r3 << 23) & 0x80000000;
        r3 &= ~0x100;
        ip = __builtin_clz(r0);
        if (ip) c = (r0 >> (32 - ip)) & 1;
        r0 <<= ip;
        r3 -= ip;
        if (int32_t(r3) <= 0) return 0;
        { uint32_t t; SUBS(t, r3, 0); (void)t; }
        cycles += 11;
        if (!large) {
            r0 += r0;
            r0 = r2 | (r0 >> 9);
            r0 |= r3 << 23;
            RET(cycles + 6);
        }
        r1 = r0 & 0xFF;
        LOGIC(r1);
        r0 += r0;
        r0 = r2 | (r0 >> 9);
        r0 |= r3 << 23;
        if (z) RET(cycles + 7);
        LOGIC(r1 & 128);
        if (z) RET(cycles + 9);
        r1 &= 127;
        LOGIC(r1);
        if (z) { r1 = r0 & 1; LOGIC(r1); }
        if (!z) r0++;
        RET(cycles + 13);
    }

    // Magnitudes add
    SUBS(ip, r0, r1);
    if (!c) r0 -= ip, r1 += ip;
    r2 = 0x80000000;
    r3 = r0 >> 23;
    r0 = r2 | (r0 << 8);
    ip = r3 & 0xFF;
    if (ip - 1 >= 254) return 0;
    ip = r1 >> 23;
    r1 = r2 | (r1 << 8);
    r2 = ip & 0xFF;
    if (!r2) return 0;
    cycles += 15;
    ip = r3 - ip;
    if (ip) {
        uint32_t s = (32 - ip) & 0xFF;
        r2 = s < 32 ? (r1 << s) : 0;
        r1 = ip < 32 ? (r1 >> ip) : 0;
        if (r2) r1 |= 1;
        cycles += 7;
    }
    else cycles += 3;
    ADDS(r0, r0, r1);
    cycles += 2;
    if (c) {
        r1 = r0 & 1;
        r0 = r1 | (r0 >> 1) | 0x80000000;
        r3++;
        r2 = r3 & 0xFF;
        if (r2 == 255) return 0;
        uint32_t t; SUBS(t, r2, 255); (void)t;
        cycles += 6;
    }
    else cycles += 2;
    return roundSum(r, flags, r0, r1, r2, r3, ip, c, v, cycles);
}

static FORCE_INLINE void transform(const uint8_t *m, const uint8_t *v, int32_t *out, int64_t *acc) {
    // A vertex of 16-bit coordinates times a 4x3 matrix, as the vector routine does it, cut to 16 bits
    auto r32 = [](const uint8_t *q) { return int64_t(int32_t(readLsb<uint32_t>(q))); };
    int32_t x = int16_t(readLsb<uint16_t>(v)), y = int16_t(readLsb<uint16_t>(v + 2)), z = int16_t(readLsb<uint16_t>(v + 4));
    int64_t a = y * r32(m + 12) + x * r32(m) + z * r32(m + 24);
    int64_t b = y * r32(m + 16) + x * r32(m + 4) + z * r32(m + 28);
    int64_t c = y * r32(m + 20) + x * r32(m + 8) + z * r32(m + 32);
    out[0] = int16_t(uint32_t(a >> 12) + uint32_t(r32(m + 36)));
    out[1] = int16_t(uint32_t(b >> 12) + uint32_t(r32(m + 40)));
    out[2] = int16_t(uint32_t(c >> 12) + uint32_t(r32(m + 44)));
    *acc = a;
}

int Interpreter::hleSkin() {
    // One pass of the loop: a vertex's position and normal moved by a bone, times its weight, added to the result
    // Everything has to be in plain memory, or the original runs; what the calls leave on the stack below the loop's frame
    // isn't written, since nothing reads it
    Memory &mem = core->memory;
    auto at = [&](uint8_t **map, uint32_t a, uint32_t size) -> uint8_t* {
        return (!(a & 1) && (a & 0xFFF) + size <= 0x1000 && map[a >> 12]) ? &map[a >> 12][a & 0xFFF] : nullptr;
    };
    uint32_t sp = *registers[13], list = *registers[7], index = *registers[6];
    if ((sp | list) & 3) return 0;
    uint8_t *ps = at(mem.writeMap9A, sp, 92), *pl = at(mem.readMap9A, list, 12);
    if (!ps || !pl || ps != at(mem.readMap9A, sp, 92)) return 0;
    auto r32 = [](const uint8_t *q) { return readLsb<uint32_t>(q); };
    uint32_t entries = r32(pl + 8), object = r32(ps);
    if (*registers[4] != sp + 24 || *registers[11] != sp + 80 || ((entries | object) & 3)) return 0;
    uint8_t *pe = at(mem.readMap9A, entries + (index << 2), 4), *po = at(mem.readMap9A, object + 8, 4);
    if (!pe || !po) return 0;
    uint32_t vertex = readLsb<uint16_t>(pe) << 4, normals = r32(ps + 20);
    uint32_t matrix = r32(po) + r32(ps + 12), source = r32(ps + 4) + vertex, dest = *registers[10] + vertex;
    if ((matrix | normals) & 3) return 0;
    uint8_t *pm = at(mem.readMap9A, matrix, 48), *pn = at(mem.readMap9A, normals, 48);
    uint8_t *pv = at(mem.readMap9A, source, 12), *pd = at(mem.writeMap9A, dest, 12);
    if (!pm || !pn || !pv || !pd || pd != at(mem.readMap9A, dest, 12)) return 0;

    int32_t out[3], sum[3], weight = readLsb<uint16_t>(pe + 2), first = 0, last = 0;
    int64_t acc;
    for (int half = 0; half < 2; half++) {
        transform(half ? pn : pm, &pv[half * 6], out, &acc);
        for (int i = 0; i < 3; i++) {
            sum[i] = int32_t(uint32_t(out[i]) * uint32_t(weight)) >> 10;
            writeLsb<uint32_t>(&ps[80 + i * 4], sum[i]);
            writeLsb<uint16_t>(&ps[24 + i * 2], sum[i]);
        }
        for (int i = 0; i < 3; i++) {
            uint8_t *d = &pd[half * 6 + i * 2];
            last = int16_t(readLsb<uint16_t>(d));
            if (!half && !i) first = last;
            writeLsb<uint16_t>(d, last + int16_t(sum[i]));
        }
    }

    uint32_t start = *registers[15] - 8, count = r32(pl + 4);
    *registers[0] = count, *registers[1] = last, *registers[2] = sum[1], *registers[3] = sum[0];
    *registers[5] = weight, *registers[6] = ++index, *registers[8] = first, *registers[9] = dest;
    *registers[12] = acc >> 32, *registers[14] = start + 0x120;
    uint32_t diff = index - count;
    bool v = ((index ^ count) & (index ^ diff)) >> 31, n = diff >> 31;
    cpsr = (cpsr & 0x0FFFFFFF) | (n << 31) | (!diff << 30) | ((index >= count) << 29) | (v << 28);
    *registers[15] = (n != v) ? start : (start + 88 * 4);
    flushPipeline();

    // The original takes 413 cycles and the branch, but it's mostly multiplies in cached code, which a DSi runs faster than
    // they're counted. Its boss fights are in slow motion with that; at 340 they're close to full speed, and much less
    // makes scenes with one character update twice as often as they should
    return 340 + ((n != v) ? 3 : 1);
}

int Interpreter::hleMath(uint32_t opcode) {
    // Run a whole routine in place of its first instruction, which the program counter is as for, and return its cycles
    // Registers, flags, memory and cycles end up as the original leaves them
    int id = opcode & 0xF, cycles;
    if (id == SKIN) {
        if ((cycles = hleSkin())) return cycles;
        goto original;
    }
    if (id == TRANSFORM) {
        // Fixed-point vector times 4x3 matrix
        Memory &mem = core->memory;
        auto rd = [&](uint32_t a) { return int32_t(mem.read<uint32_t>(false, a)); };
        uint32_t vec = *registers[0], mtx = *registers[1], dst = *registers[2], sp = *registers[13];
        if ((vec | mtx | dst | sp) & 3) goto original;
        // With everything in plain memory and within a page each, look each page up once; the pointers can be to the same memory
        {
            auto at = [&](uint8_t **map, uint32_t a, uint32_t size) { return ((a & 0xFFF) + size <= 0x1000 && map[a >> 12]) ? &map[a >> 12][a & 0xFFF] : nullptr; };
            uint8_t *pv = at(mem.readMap9A, vec, 12), *pm = at(mem.readMap9A, mtx, 48);
            uint8_t *pd = at(mem.writeMap9A, dst, 12), *ps = at(mem.writeMap9A, sp - 32, 32);
            if (pv && pm && pd && ps && ps == at(mem.readMap9A, sp - 32, 32)) {
                auto r32 = [](const uint8_t *q) { return int32_t(readLsb<uint32_t>(q)); };
                static const uint8_t saved[8] = { 4, 5, 6, 7, 8, 9, 10, 14 };
                for (int i = 0; i < 8; i++) writeLsb<uint32_t>(ps + i * 4, *registers[saved[i]]);
                int64_t x = r32(pv), y = r32(pv + 4), w = r32(pv + 8);
                int64_t a = y * r32(pm + 12) + x * r32(pm) + w * r32(pm + 24);
                int64_t b = y * r32(pm + 16) + x * r32(pm + 4) + w * r32(pm + 28);
                int64_t d = y * r32(pm + 20) + x * r32(pm + 8) + w * r32(pm + 32);
                uint32_t ox = uint32_t(a >> 12) + r32(pm + 36), oy = uint32_t(b >> 12) + r32(pm + 40), oz = uint32_t(d >> 12) + r32(pm + 44);
                writeLsb<uint32_t>(pd, ox), writeLsb<uint32_t>(pd + 4, oy), writeLsb<uint32_t>(pd + 8, oz);
                *registers[0] = oz, *registers[3] = oy, *registers[12] = a >> 32, *registers[14] = a;
                // Only an output over the stack changes what's popped
                if (pd + 12 > ps && pd < ps + 32) for (int i = 0; i < 7; i++) *registers[saved[i]] = r32(ps + i * 4);
                uint32_t ret = r32(ps + 28);
                cpsr |= (ret & 1) << 5;
                *registers[15] = ret;
                flushPipeline();
                return 74;
            }
        }
        static const uint8_t pushed[8] = { 4, 5, 6, 7, 8, 9, 10, 14 };
        for (int i = 0; i < 8; i++) mem.write<uint32_t>(false, sp - 32 + i * 4, *registers[pushed[i]]);
        int64_t y = rd(vec + 4);
        int64_t a = y * rd(mtx + 12), b = y * rd(mtx + 16), d = y * rd(mtx + 20);
        int64_t x = rd(vec);
        a += x * rd(mtx), b += x * rd(mtx + 4), d += x * rd(mtx + 8);
        int64_t w = rd(vec + 8);
        a += w * rd(mtx + 24), b += w * rd(mtx + 28), d += w * rd(mtx + 32);
        uint32_t ox = uint32_t(a >> 12) + rd(mtx + 36), oy = uint32_t(b >> 12) + rd(mtx + 40), oz = uint32_t(d >> 12) + rd(mtx + 44);
        mem.write<uint32_t>(false, dst, ox), mem.write<uint32_t>(false, dst + 4, oy), mem.write<uint32_t>(false, dst + 8, oz);
        *registers[0] = oz, *registers[3] = oy, *registers[12] = a >> 32, *registers[14] = a;
        // The output can be over what was pushed, so it's popped from memory
        for (int i = 0; i < 7; i++) *registers[pushed[i]] = rd(sp - 32 + i * 4);
        uint32_t ret = rd(sp - 4);
        cpsr |= (ret & 1) << 5;
        *registers[15] = ret;
        flushPipeline();
        return 74;
    }
    {
        uint32_t r[5] = { *registers[0], *registers[1], 0, 0, 0 }, flags = cpsr & 0xF0000000;
        cycles = (id == MULTIPLY) ? fmul(r, flags) : addsub(r, flags, id == SUBTRACT);
        if (cycles) {
            *registers[0] = r[0], *registers[1] = r[1], *registers[2] = r[2], *registers[3] = r[3], *registers[12] = r[4];
            cpsr = (cpsr & 0x0FFFFFFF) | flags;
            uint32_t ret = *registers[14];
            cpsr |= (ret & 1) << 5;
            *registers[15] = ret;
            flushPipeline();
            return cycles;
        }
    }
original:
    // Run only the routine's first instruction, and the rest of it as usual
    uint32_t op = core->memory.read<uint32_t>(false, *registers[15] - 8);
    return (this->*armInstrs[((op >> 16) & 0xFF0) | ((op >> 4) & 0xF)])(op);
}
