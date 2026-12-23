/*
    Copyright 2019-2026 Hydr8gon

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

#include <cmath>
#include "../core.h"
#include "hle_bios_guest.h"

// HLE ARM9 BIOS SWI lookup table
int (HleBios::*HleBios::swiTable9[])(uint32_t**) = {
    &HleBios::swiUnknown, &HleBios::swiUnknown, &HleBios::swiUnknown, &HleBios::swiWaitByLoop, // 0x00-0x03
    &HleBios::swiInterruptWait, &HleBios::swiVBlankIntrWait, &HleBios::swiHalt, &HleBios::swiUnknown, // 0x04-0x07
    &HleBios::swiUnknown, &HleBios::swiDivide, &HleBios::swiUnknown, &HleBios::swiCpuSet, // 0x08-0x0B
    &HleBios::swiCpuFastSet, &HleBios::swiSquareRoot, &HleBios::swiGetCrc16, &HleBios::swiIsDebugger, // 0x0C-0x0F
    &HleBios::swiBitUnpack, &HleBios::swiLz77Uncomp, &HleBios::swiLz77Uncomp, &HleBios::swiHuffUncomp, // 0x10-0x13
    &HleBios::swiRunlenUncomp, &HleBios::swiRunlenUncomp, &HleBios::swiDiffUnfilt8, &HleBios::swiUnknown, // 0x14-0x17
    &HleBios::swiDiffUnfilt16, &HleBios::swiUnknown, &HleBios::swiUnknown, &HleBios::swiUnknown, // 0x18-0x1B
    &HleBios::swiUnknown, &HleBios::swiUnknown, &HleBios::swiUnknown, &HleBios::swiCustomPost, // 0x1C-0x1F
    &HleBios::swiUnknown // 0x20 and up
};

// HLE ARM7 BIOS SWI lookup table
int (HleBios::*HleBios::swiTable7[])(uint32_t**) = {
    &HleBios::swiUnknown, &HleBios::swiUnknown, &HleBios::swiUnknown, &HleBios::swiWaitByLoop, // 0x00-0x03
    &HleBios::swiInterruptWait, &HleBios::swiVBlankIntrWait, &HleBios::swiHalt, &HleBios::swiSleep, // 0x04-0x07
    &HleBios::swiSoundBias, &HleBios::swiDivide, &HleBios::swiUnknown, &HleBios::swiCpuSet, // 0x08-0x0B
    &HleBios::swiCpuFastSet, &HleBios::swiSquareRoot, &HleBios::swiGetCrc16, &HleBios::swiIsDebugger, // 0x0C-0x0F
    &HleBios::swiBitUnpack, &HleBios::swiLz77Uncomp, &HleBios::swiLz77Uncomp, &HleBios::swiHuffUncomp, // 0x10-0x13
    &HleBios::swiRunlenUncomp, &HleBios::swiRunlenUncomp, &HleBios::swiUnknown, &HleBios::swiUnknown, // 0x14-0x17
    &HleBios::swiUnknown, &HleBios::swiUnknown, &HleBios::swiGetSineTable, &HleBios::swiGetPitchTable, // 0x18-0x1B
    &HleBios::swiGetVolumeTable, &HleBios::swiGetBootProcs, &HleBios::swiUnknown, &HleBios::swiCustomHalt, // 0x1C-0x1F
    &HleBios::swiUnknown // 0x20 and up
};

// HLE GBA BIOS SWI lookup table
int (HleBios::*HleBios::swiTableGba[])(uint32_t**) = {
    &HleBios::swiSoftReset, &HleBios::swiRegRamReset, &HleBios::swiHalt, &HleBios::swiSleep, // 0x00-0x03
    &HleBios::swiInterruptWait, &HleBios::swiVBlankIntrWait, &HleBios::swiDivide, &HleBios::swiDivArm, // 0x04-0x07
    &HleBios::swiSquareRoot, &HleBios::swiArcTan, &HleBios::swiArcTan2, &HleBios::swiCpuSetGba, // 0x08-0x0B
    &HleBios::swiCpuFastSetGba, &HleBios::swiGetBiosChecksum, &HleBios::swiBgAffineSet, &HleBios::swiObjAffineSet, // 0x0C-0x0F
    &HleBios::swiBitUnpackGba, &HleBios::swiLz77Gba, &HleBios::swiLz77VramGba, &HleBios::swiHuffGba, // 0x10-0x13
    &HleBios::swiRunlenGba, &HleBios::swiRunlenGba, &HleBios::swiDiff8Gba, &HleBios::swiDiff8Gba, // 0x14-0x17
    &HleBios::swiDiff16Gba, &HleBios::swiSoundBias, &HleBios::swiUnknown, &HleBios::swiUnknown, // 0x18-0x1B
    &HleBios::swiUnknown, &HleBios::swiUnknown, &HleBios::swiUnknown, &HleBios::swiMidiKey2Freq, // 0x1C-0x1F
    &HleBios::swiUnknown, &HleBios::swiUnknown, &HleBios::swiUnknown, &HleBios::swiUnknown, // 0x20-0x23
    &HleBios::swiUnknown, &HleBios::swiMultiBoot, &HleBios::swiHardReset, &HleBios::swiCustomHalt, // 0x24-0x27
    &HleBios::swiUnknown, &HleBios::swiUnknown, &HleBios::swiUnknown, // 0x28-0x2A
    &HleBios::swiUnknown // 0x2B and up
};

HleBios::HleBios(Core *core, bool arm7, int (HleBios::**swiTable)(uint32_t**)):
        core(core), arm7(arm7), swiTable(swiTable) {
    // Each BIOS area gets the code that runs the functions done as guest code, see guest/build.sh
    guest = (swiTable == swiTableGba) ? &hleGuestGBA : (arm7 ? &hleGuestArm7 : &hleGuestArm9);
}

void HleBios::saveState(FILE *file) {
    // Write state data to the file
    fwrite(&waitFlags, sizeof(waitFlags), 1, file);
}

void HleBios::loadState(FILE *file, uint32_t) {
    // Read state data from the file
    fread(&waitFlags, sizeof(waitFlags), 1, file);
}

// How long the GBA BIOS's functions take, since games can depend on it: Mario & Luigi Superstar Saga's star only grows
// when a frame's work, much of it CpuSet copies, runs past a V-blank. Each function counts the steps of its loops and
// the wait states of its data accesses, which depend on the memory it uses (see gbaWait); its time is those wait
// states plus a base and a cost per step, in 256ths of a cycle, fitted by least squares to the real BIOS's times in
// Maelle (tests/hlebios' timing group, within 2% for each call timed there). RegisterRamReset, the waits and the
// sound driver (run as guest code, so timed as it runs) aren't in it
enum GbaCostFunction {
    COST_CPUSET16_COPY, COST_CPUSET16_FILL, COST_CPUSET32_COPY, COST_CPUSET32_FILL, COST_CPUSET_NONE,
    COST_FASTSET_COPY, COST_FASTSET_FILL, COST_FASTSET_NONE, COST_DIV, COST_DIVARM, COST_SQRT, COST_ARCTAN,
    COST_ARCTAN2_AXIS, COST_ARCTAN2, COST_BGAFFINE, COST_OBJAFFINE, COST_BITUNPACK, COST_LZ77, COST_LZ77_VRAM,
    COST_HUFF, COST_RUNLEN, COST_RUNLEN_VRAM, COST_DIFF8, COST_DIFF8_VRAM, COST_DIFF16, COST_MIDIKEY,
    COST_CHECKSUM, COST_SOUNDBIAS, COST_COUNT
};

static const int32_t gbaCosts[COST_COUNT][5] = {
    // Base, then the cost of each counted step; the counts are given where each function calls gbaCost. Fills and
    // calls that refuse their source were only timed whole, so they get the copies' base
    { 163, 2816 }, { 164, 2048 }, { 161, 2560 }, { 161, 1793 }, { 161 }, // CpuSet: units
    { 210, 5888 }, { 210, 3408 }, { 210 }, // CpuFastSet: blocks of 8 words
    { 93, 0, 3328 }, { 96, 0, 3328 }, // Div and DivArm: quotient bits
    { 95, 1751, 3246, 0, 3210 }, // Sqrt: doublings of the first guess, rounds, quotient bits
    { 136 }, { 162 }, { 284, 0, 2816 }, // ArcTan, ArcTan2 on an axis, ArcTan2 otherwise: quotient bits
    { 190, 19968 }, { 142, 12800 }, // BgAffineSet and ObjAffineSet: entries
    { 342, 2976, 6010, 2096 }, // BitUnPack: bytes, units, words
    { 157, 2560, 4608, 6912, 2304 }, { 207, 2468, 5518, 7690, 5760 }, // LZ77: flag bytes, literals, copies, bytes copied
    { 242, 7424, 5120, 256, 2560 }, // Huffman: tree steps, units, words written, words read
    { 183, 158, 7840, 1987 }, { 180, 12376, 9570, 4927 }, // Run-length: literal runs, repeated runs, bytes
    { 137, 3328 }, { 170, 4736 }, { 137, 3328 }, // Diff8 and Diff16: units
    { 232 }, { 41047 }, { 107, 15745 } // MidiKey2Freq, GetBiosChecksum, SoundBias: steps
};

int HleBios::gbaCost(int function, uint32_t c0, uint32_t c1, uint32_t c2, uint32_t c3) {
    // The wait states of the function's own data accesses go on top of the fitted costs
    const int32_t *k = gbaCosts[function];
    int64_t cycles = k[0] + ((int64_t(k[1]) * c0 + int64_t(k[2]) * c1 + int64_t(k[3]) * c2 + int64_t(k[4]) * c3) >> 8);
    cycles += gbaWaits;
    gbaWaits = 0;
    return std::max<int64_t>(3, cycles);
}

void HleBios::gbaWait(uint32_t address, uint8_t size, bool sequential) {
    // Count the wait states of a GBA function's data access, which the real BIOS makes one at a time from its own
    // code, except for CpuFastSet's blocks of 8 words
    uint8_t region = address >> 24, word = (size == 4);
    if (region < 0x10) gbaWaits += (sequential ? core->memory.gbaWaitS : core->memory.gbaWaitN)[word][region];
}

template <typename T> T HleBios::dataRead(uint32_t address, bool sequential) {
    // Read data for a function, counting its wait states for the GBA
    if (swiTable == swiTableGba) gbaWait(address, sizeof(T), sequential);
    return core->memory.read<T>(arm7, address);
}

template <typename T> void HleBios::dataWrite(uint32_t address, T value, bool sequential) {
    // Write data for a function, counting its wait states for the GBA
    if (swiTable == swiTableGba) gbaWait(address, sizeof(T), sequential);
    core->memory.write<T>(arm7, address, value);
}

int HleBios::execute(uint8_t vector, uint32_t **registers) {
    // Execute the HLE version of the given exception vector
    switch (vector) {
    case 0x08: { // SWI
        // The PC was adjusted for an exception, so adjust it back
        *registers[15] += 4;

        // Use the comment from the SWI opcode to lookup what function to execute
        uint32_t address = *registers[15] - (core->interpreter[arm7].isThumb() ? 4 : 6);
        uint8_t comment = core->memory.read<uint8_t>(arm7, address);

        // Functions that call the caller's code, or are called by it, run as guest code from the BIOS area
        if (comment < 0x2B && guest->entries[comment]) {
            *registers[15] -= 4;
            return core->interpreter[arm7].enterBios(guest->entries[comment]);
        }
        uint8_t last = (swiTable == swiTableGba) ? 0x2B : 0x20;
        gbaWaits = 0;
        return (this->*swiTable[std::min<uint8_t>(comment, last)])(registers);
    }

    case 0x18: // IRQ
        // Let the interpreter handle HLE interrupts
        return core->interpreter[arm7].handleHleIrq();

    case 0x04: // Undefined instruction
        // There's no handler to run, so adjust the PC back and carry on after the instruction
        LOG_CRIT("Undefined instruction on ARM%d with HLE BIOS\n", arm7 ? 7 : 9);
        *registers[15] += 4;
        return 1;

    default:
        LOG_CRIT("Unimplemented ARM%d BIOS vector: 0x%02X\n", (arm7 ? 7 : 9), vector);
        return 3;
    }
}

void HleBios::checkWaitFlags() {
    // The GBA BIOS keeps its flags as a halfword, and leaves the flags it matched in r0, which the interrupt return
    // sets with finishWait once the caller's registers are back
    if (swiTable == swiTableGba) {
        Memory &mem = core->memory;
        uint32_t flags = mem.read<uint16_t>(1, 0x3007FF8), matched = flags & waitFlags;
        if (matched) {
            mem.write<uint16_t>(1, 0x3007FF8, flags ^ matched);
            waitMatched = matched;
            waitDone = true;
            waitFlags = 0;
            return;
        }
        core->interpreter[1].halt(0);
        return;
    }

    // Read the BIOS interrupt flags from memory
    uint32_t address = arm7 ? 0x3FFFFF8 : (core->cp15.dtcmAddr + 0x3FF8);
    uint32_t flags = core->memory.read<uint32_t>(arm7, address);

    // If a flag being waited for is set, clear it and stop waiting
    if (flags & waitFlags) {
        core->memory.write<uint32_t>(arm7, address, flags & ~waitFlags);
        waitFlags = 0;
        return;
    }

    // Continue waiting until a flag is set
    core->interpreter[arm7].halt(0);
}

void HleBios::sha1Copy(uint32_t dst, uint32_t src, uint32_t size) {
    // Copy bytes between guest addresses
    for (uint32_t i = 0; i < size; i++)
        core->memory.write<uint8_t>(0, dst + i, core->memory.read<uint8_t>(0, src + i));
}

void HleBios::sha1Transform(uint32_t context, uint32_t data, uint32_t size) {
    // Hash whole 64-byte blocks of big-endian words into the context's hash, from a word-aligned address
    Memory &mem = core->memory;
    uint32_t hash[5];
    for (int i = 0; i < 5; i++)
        hash[i] = mem.read<uint32_t>(0, context + i * 4);

    for (uint32_t pos = 0; pos < size; pos += 0x40) {
        uint32_t w[80];
        for (int i = 0; i < 16; i++)
            w[i] = __builtin_bswap32(mem.read<uint32_t>(0, data + pos + i * 4));
        for (int i = 16; i < 80; i++) {
            uint32_t value = w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16];
            w[i] = (value << 1) | (value >> 31);
        }

        uint32_t a = hash[0], b = hash[1], c = hash[2], d = hash[3], e = hash[4];
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6; }
            uint32_t next = ((a << 5) | (a >> 27)) + f + e + k + w[i];
            e = d;
            d = c;
            c = (b << 30) | (b >> 2);
            b = a;
            a = next;
        }
        hash[0] += a;
        hash[1] += b;
        hash[2] += c;
        hash[3] += d;
        hash[4] += e;
    }

    for (int i = 0; i < 5; i++)
        mem.write<uint32_t>(0, context + i * 4, hash[i]);
}

int HleBios::swiDsiSha1(uint8_t comment, uint32_t **registers) {
    // Run the DSi BIOS's SHA-1 update and finish natively, since games check what they read from the card with them
    // Memory ends up as it would with the real ones; return 0 to run those instead, when the BIOS isn't the one taking
    // the SWI or the context has a transform function of its own
    // The context is the hash, the length in bits, a 64-byte buffer, how much of that is used, and the function
    // Cycles are fitted to the real functions: each block hashed is most of it
    static const int BLOCK_CYCLES = 1413;
    comment &= 0x3F;
    Memory &mem = core->memory;
    if ((comment != 0x25 && comment != 0x26) || !core->cp15.exceptionAddr || (mem.readScfgRom() & BIT(1)))
        return 0;
    uint32_t context = *registers[comment == 0x25 ? 0 : 1], buffer = context + 0x1C;
    if (mem.read<uint32_t>(0, context + 0x60) != mem.read<uint32_t>(0, 0xFFFF4E1C))
        return 0;
    uint32_t used = mem.read<uint32_t>(0, context + 0x5C);

    if (comment == 0x25) {
        // Add to the length, then hash whatever makes up whole blocks and keep the rest in the buffer
        uint32_t src = *registers[1], size = *registers[2];
        if (!size) return 69;
        uint32_t low = mem.read<uint32_t>(0, context + 0x14), total = low + (size << 3);
        uint32_t high = mem.read<uint32_t>(0, context + 0x18) + (low > total) + (size >> 29);
        mem.write<uint32_t>(0, context + 0x14, total);
        mem.write<uint32_t>(0, context + 0x18, high);
        int blocks = 0, copied = 0;
        if (used) {
            if (used + size < 0x40) {
                sha1Copy(buffer + used, src, size);
                mem.write<uint32_t>(0, context + 0x5C, used + size);
                return 120 + size * 5 / 2;
            }
            uint32_t part = 0x40 - used;
            sha1Copy(buffer + used, src, part);
            sha1Transform(context, buffer, 0x40);
            mem.write<uint32_t>(0, context + 0x5C, 0);
            src += part;
            size -= part;
            blocks = 1;
            copied = part;
        }
        uint32_t whole = size & ~0x3F;
        size -= whole;
        blocks += whole / 0x40;
        copied += size + ((src & 0x3) ? whole : 0);
        if (src & 0x3) {
            // The transform only reads whole words, so unaligned data goes through the buffer
            for (uint32_t i = 0; i < whole; i += 0x40) {
                sha1Copy(buffer, src + i, 0x40);
                sha1Transform(context, buffer, 0x40);
            }
        }
        else if (whole) {
            sha1Transform(context, src, whole);
        }
        mem.write<uint32_t>(0, context + 0x5C, size);
        sha1Copy(buffer, src + whole, size);
        return 120 + blocks * BLOCK_CYCLES + copied * 5 / 2;
    }

    // Pad the buffer with a set bit and zeros, using another block if the length doesn't fit after them
    mem.write<uint8_t>(0, buffer + used, 0x80);
    for (uint32_t i = used + 1; i & 0x3; i++)
        mem.write<uint8_t>(0, buffer + i, 0);
    uint32_t word = (used >> 2) + 1;
    if (used >= 0x38) {
        for (; word < 16; word++)
            mem.write<uint32_t>(0, buffer + word * 4, 0);
        sha1Transform(context, buffer, 0x40);
        word = 0;
    }
    for (; word < 14; word++)
        mem.write<uint32_t>(0, buffer + word * 4, 0);

    // Finish with the length in bits as a big-endian value, then give the hash as big-endian words
    uint32_t low = mem.read<uint32_t>(0, context + 0x14), high = mem.read<uint32_t>(0, context + 0x18);
    for (int i = 0; i < 4; i++) {
        mem.write<uint8_t>(0, buffer + 0x38 + i, high >> (24 - i * 8));
        mem.write<uint8_t>(0, buffer + 0x3C + i, low >> (24 - i * 8));
    }
    sha1Transform(context, buffer, 0x40);
    uint32_t dst = *registers[0];
    for (int i = 0; i < 20; i++)
        mem.write<uint8_t>(0, dst + i, mem.read<uint32_t>(0, context + (i & ~3)) >> (24 - (i & 3) * 8));
    mem.write<uint32_t>(0, context + 0x5C, 0);
    return 130 + ((used >= 0x38) ? 2 : 1) * BLOCK_CYCLES;
}

void HleBios::fillWords(uint32_t address, uint32_t words) {
    // Clear memory a word at a time, as the BIOS's CpuFastSet fills do
    for (uint32_t i = 0; i < words; i++)
        core->memory.write<uint32_t>(arm7, address + i * 4, 0);
}

int HleBios::swiRegRamReset(uint32_t **registers) {
    // Reset what the flags select in the GBA BIOS's order, writing what it writes, starting with forced blank
    Memory &mem = core->memory;
    uint32_t flags = *registers[0];
    mem.write<uint16_t>(arm7, 0x4000000, 0x80); // DISPCNT

    if (flags & BIT(7)) {
        // Registers other than serial and sound: the interrupt block, acknowledging every request, then display, DMA,
        // timers and KEYCNT, with the rotation scales of BG2 and BG3 set to 1
        fillWords(0x4000200, 8);
        mem.write<uint16_t>(arm7, 0x4000202, 0xFFFF); // IF
        fillWords(0x4000004, 8);
        fillWords(0x4000020, 16);
        fillWords(0x40000B0, 24);
        mem.write<uint32_t>(arm7, 0x4000130, 0); // KEYINPUT/KEYCNT
        mem.write<uint16_t>(arm7, 0x4000020, 0x100); // BG2PA
        mem.write<uint16_t>(arm7, 0x4000030, 0x100); // BG3PA
        mem.write<uint16_t>(arm7, 0x4000026, 0x100); // BG2PD
        mem.write<uint16_t>(arm7, 0x4000036, 0x100); // BG3PD
    }

    // Serial registers, with RCNT in general-purpose mode; without the flag, the 7 meant for JOYCNT lands on the low
    // byte of SIODATA32, which GBATEK lists as a BIOS bug
    if (flags & BIT(5)) {
        fillWords(0x4000110, 8);
        mem.write<uint16_t>(arm7, 0x4000134, 0x8000); // RCNT
        mem.write<uint8_t>(arm7, 0x4000140, 7); // JOYCNT
        fillWords(0x4000140, 8);
    }
    else {
        mem.write<uint8_t>(arm7, 0x4000120, 7); // SIODATA32
    }

    if (flags & BIT(6)) {
        // Sound registers: master on, mixing set as at power-up, the bias kept but not its resolution, both wave RAM
        // banks cleared, then master off
        mem.write<uint8_t>(arm7, 0x4000084, 0x00); // SOUNDCNT_X
        mem.write<uint8_t>(arm7, 0x4000084, 0x80);
        mem.write<uint32_t>(arm7, 0x4000080, 0x880E0000); // SOUNDCNT_L/H
        mem.write<uint16_t>(arm7, 0x4000088, mem.read<uint16_t>(arm7, 0x4000088) & 0x3FF); // SOUNDBIAS
        mem.write<uint8_t>(arm7, 0x4000070, 0x70); // SOUND3CNT_L
        fillWords(0x4000090, 8);
        mem.write<uint8_t>(arm7, 0x4000070, 0x00);
        fillWords(0x4000090, 8);
        mem.write<uint8_t>(arm7, 0x4000084, 0x00);
    }

    // Memory: on-board WRAM, VRAM, OAM, palettes, and on-chip WRAM except its last 0x200 bytes
    if (flags & BIT(0)) fillWords(0x2000000, 0x10000);
    if (flags & BIT(3)) fillWords(0x6000000, 0x6000);
    if (flags & BIT(4)) fillWords(0x7000000, 0x100);
    if (flags & BIT(2)) fillWords(0x5000000, 0x100);
    if (flags & BIT(1)) fillWords(0x3000000, 0x1F80);

    // Leave the registers as the BIOS's code does: r0 holds its stack pointer after any fill other than the
    // register block's, which ends with r0 at 0x100; r1 the last address it set up, and r3 its return address
    if (flags & 0x7F)
        *registers[0] = *registers[13] - 0x20;
    else if (flags & BIT(7))
        *registers[0] = 0x100;
    *registers[1] = (flags & BIT(1)) ? 0x3007E00 : 0x3000000;
    *registers[3] = 0x170;
    return 3;
}

int HleBios::swiSoftReset(uint32_t **) {
    // The GBA's: clear the top 0x200 bytes of the stack area, then restart in ARM system mode at the cartridge, or at
    // on-board WRAM if the byte at 0x3007FFA is set
    bool ram = core->memory.read<uint8_t>(1, 0x3007FFA);
    fillWords(0x3007E00, 0x80);
    core->interpreter[1].hleSoftReset(0x3007FE0, 0x3007FA0, 0x3007F00, 0x1F, 13, ram ? 0x2000000 : 0x8000000);
    return 3;
}

int HleBios::swiHardReset(uint32_t **) {
    // Reboot the GBA; there's no intro to play, so reset everything the boot would and start the cartridge as the
    // core does when it boots it directly
    core->memory.write<uint8_t>(arm7, 0x4000208, 0); // IME
    uint32_t flags = 0xFF;
    uint32_t *args[] = { &flags };
    swiRegRamReset(args);
    fillWords(0x3007E00, 0x80);
    core->interpreter[arm7].directBoot();
    core->memory.write<uint16_t>(arm7, 0x4000088, 0x200); // SOUNDBIAS
    return 3;
}

int HleBios::swiGetBiosChecksum(uint32_t **registers) {
    // Give the sum of the GBA BIOS's words that a DS in GBA mode gives, with the registers its loop leaves
    *registers[0] = 0xBAAE1880;
    *registers[1] = 1;
    *registers[3] = 0x4000;
    return gbaCost(COST_CHECKSUM);
}

int HleBios::swiCustomHalt(uint32_t **registers) {
    // Write the low byte of r2 to HALTCNT
    core->memory.write<uint8_t>(arm7, 0x4000301, *registers[2]);
    return 3;
}

int HleBios::swiCustomPost(uint32_t **registers) {
    // Write r0 to POSTFLG as a word
    core->memory.write<uint32_t>(arm7, 0x4000300, *registers[0]);
    return 3;
}

int HleBios::swiGetBootProcs(uint32_t **registers) {
    // Give the ARM7 BIOS's addresses of its card boot procedures, XORed with each other as it gives them
    *registers[0] = 0x145B ^ 0x1E75;
    *registers[1] = 0x1E75 ^ 0x3249;
    *registers[3] = 0x11A4 ^ 0x145B;
    return 3;
}

int HleBios::swiMidiKey2Freq(uint32_t **registers) {
    // Work out a sound channel frequency from a wave's frequency, a MIDI key and a fine adjustment in 256ths of a
    // halftone, as the GBA BIOS does: each key is a halftone of 2^31 * 2^(n/12), shifted right by its octave below
    // the top one, keys above 178 are 178 with the adjustment at its most, and the steps are interpolated
    auto halftone = [](uint32_t key) {
        static const uint32_t steps[12] = { 0x80000000, 0x879C7C97, 0x8FACD61E, 0x9837F052, 0xA14517CC, 0xAADC0848,
            0xB504F334, 0xBFC886BB, 0xCB2FF52A, 0xD744FCCB, 0xE411F03A, 0xF1A1BF39 };
        return steps[key % 12] >> ((14 - key / 12) & 31); // Negative keys read past the BIOS table; keep the shift valid
    };
    uint32_t key = *registers[1], fine = (*registers[2] & 0xFF) << 24;
    if (int32_t(key) > 178) {
        key = 178;
        fine = 0xFF000000;
    }
    uint32_t low = halftone(key), high = halftone(key + 1);
    uint32_t freq = low + uint32_t((uint64_t(high - low) * fine) >> 32);
    uint32_t wave = core->memory.read<uint32_t>(arm7, *registers[0] + 4);
    *registers[0] = uint64_t(wave) * freq >> 32;
    *registers[1] = freq;
    *registers[3] = 0x170; // The BIOS's return address, which its THUMB functions return through
    return gbaCost(COST_MIDIKEY);
}

int HleBios::swiMultiBoot(uint32_t **registers) {
    // A DS has no link port to send a program through, so report the transfer as failed
    *registers[0] = 1;
    return 3;
}

int HleBios::swiWaitByLoop(uint32_t **registers) {
    // Wait 4 cycles for each loop iteration (1 for subtraction, 3 for branch)
    uint32_t loops = *registers[0];
    *registers[0] = 0;
    return loops * 4 + 3;
}

int HleBios::swiIntrWaitGba(uint32_t **registers) {
    // The GBA BIOS checks with IME off, then sets IME: with r0 set, matching old flags are cleared first and it waits
    // for a new one; with r0 clear, its halt goes astray the first time (GBATEK's "compensated" bug), so an old flag
    // returns at once. It leaves r0 with the flags matched and r3 at 0
    Memory &mem = core->memory;
    uint32_t wanted = *registers[1];
    auto check = [&]() {
        mem.write<uint8_t>(1, 0x4000208, 0);
        uint32_t flags = mem.read<uint16_t>(1, 0x3007FF8), matched = wanted & flags;
        if (matched) mem.write<uint16_t>(1, 0x3007FF8, flags ^ matched);
        mem.write<uint8_t>(1, 0x4000208, 1);
        return matched;
    };
    *registers[3] = 0;
    if (*registers[0]) {
        check();
    }
    else if (uint32_t matched = check()) {
        *registers[0] = matched;
        return 3;
    }
    waitFlags = wanted;
    core->interpreter[1].halt(0);
    return 3;
}

int HleBios::swiInterruptWait(uint32_t **registers) {
    if (swiTable == swiTableGba) return swiIntrWaitGba(registers);
    // Set the flags to wait for and start waiting
    waitFlags = *registers[1];
    core->interpreter[arm7].halt(0);

    if (*registers[0]) { // Discard old
        // Clear old flags and continue waiting for a new one
        checkWaitFlags();
        waitFlags = *registers[1];
        core->interpreter[arm7].halt(0);
    }
    else if (arm7) {
        // Check old flags and don't wait if one is already set
        // This is bugged on ARM9; it always waits for at least one interrupt
        checkWaitFlags();
    }
    return 3;
}

int HleBios::swiVBlankIntrWait(uint32_t **registers) {
    // Wait until a new V-blank interrupt occurs
    *registers[0] = 1;
    *registers[1] = 1;
    return swiInterruptWait(registers);
}

int HleBios::swiHalt(uint32_t **) {
    // Halt the CPU
    core->interpreter[arm7].halt(0);
    return 3;
}

int HleBios::swiSleep(uint32_t **) {
    // Put the ARM7 in sleep mode
    core->memory.write<uint8_t>(1, 0x4000301, 0xC0); // HALTCNT
    return 3;
}

int HleBios::swiSoundBias(uint32_t **registers) {
    // The GBA BIOS steps the bias level by 2 towards 0x200 or 0, keeping the other bits and waiting a little between
    // steps, and leaves r1 with the level reached and r3 with the register's address
    if (swiTable != swiTableGba) {
        // The DS's sets the level at once, which hasn't been checked against its BIOS
        core->memory.write<uint16_t>(1, 0x4000504, *registers[0] ? 0x200 : 0); // SOUNDBIAS
        return 3;
    }
    uint32_t address = 0x4000088, steps = 0;
    Memory &mem = core->memory;
    while (true) {
        uint32_t value = mem.read<uint16_t>(arm7, address), level = value & 0x3FF;
        *registers[1] = level;
        if (*registers[0] ? (int32_t(level) >= 0x200) : (int32_t(level) <= 0)) break;
        mem.write<uint16_t>(arm7, address, value + (*registers[0] ? 2 : -2));
        steps++;
    }
    *registers[3] = address;
    return gbaCost(COST_SOUNDBIAS, steps);
}

static uint32_t biosDivide(uint32_t &value, uint32_t divisor, uint32_t *steps = nullptr) {
    // The BIOS's unsigned shift-and-subtract division: returns the quotient and leaves the remainder in value; a 0
    // divisor gives what its loop does when Sqrt reaches one, a quotient of 1 with value kept, or 0 from 0. Adds the
    // shifts up and the quotient bits to steps[0] and steps[1]
    uint32_t step = divisor, quotient = 0, up = 0, bits = 0;
    while (step && step < (value >> 1)) step <<= 1, up++; // The BIOS would loop forever here on 0
    if (step <= (value >> 1) && step) step <<= 1, up++;
    while (true) {
        bool fits = value >= step;
        quotient = (quotient << 1) | fits;
        if (fits) value -= step;
        bits++;
        if (step == divisor) break;
        step >>= 1;
    }
    if (steps) steps[0] += up, steps[1] += bits;
    return quotient;
}

static void signedDivide(uint32_t **registers, uint32_t *steps) {
    // Divide magnitudes as the BIOS does, then give the quotient the sign of both and the remainder the numerator's;
    // r3 gets the quotient's magnitude. The BIOS loops forever on 0, so this gives what mGBA does instead
    uint32_t numerator = *registers[0], denominator = *registers[1];
    bool negative = int32_t(numerator) < 0, negativeDen = int32_t(denominator) < 0;
    uint32_t value = negative ? -numerator : numerator, divisor = negativeDen ? -denominator : denominator;
    if (!divisor) {
        *registers[0] = negative ? -1 : 1;
        *registers[1] = numerator;
        *registers[3] = 1;
        return;
    }
    uint32_t quotient = biosDivide(value, divisor, steps);
    *registers[0] = (negative != negativeDen) ? -quotient : quotient;
    *registers[1] = negative ? -value : value;
    *registers[3] = quotient;
}

int HleBios::swiDivide(uint32_t **registers) {
    uint32_t steps[2] = {};
    signedDivide(registers, steps);
    return (swiTable == swiTableGba) ? gbaCost(COST_DIV, steps[0], steps[1]) : 3;
}

int HleBios::swiDivArm(uint32_t **registers) {
    // Divide with numerator and denominator swapped
    SWAP(*registers[0], *registers[1]);
    uint32_t steps[2] = {};
    signedDivide(registers, steps);
    return gbaCost(COST_DIVARM, steps[0], steps[1]);
}

int HleBios::swiSquareRoot(uint32_t **registers) {
    // The DS's, which hasn't been checked against its BIOS
    if (swiTable != swiTableGba) {
        *registers[0] = sqrt(*registers[0]);
        return 3;
    }

    // The GBA BIOS's Newton iteration from a power of 2 at least the root, with the registers its last step leaves
    uint32_t x = *registers[0], guess = 1, doublings = 0, rounds = 0, steps[2] = {};
    for (uint32_t t = x; t > guess; t >>= 1) guess <<= 1, doublings++;
    uint32_t root, quotient;
    do {
        root = guess;
        uint32_t value = x;
        quotient = biosDivide(value, guess, steps);
        guess = (guess + quotient) >> 1;
        rounds++;
    } while (guess < root);
    *registers[0] = root;
    *registers[1] = guess;
    *registers[3] = quotient;
    return gbaCost(COST_SQRT, doublings, rounds, steps[0], steps[1]);
}

static int32_t arcTan(int32_t tan, uint32_t &square, uint32_t &poly) {
    // The GBA BIOS's polynomial for the arctangent of a 1.14 fixed-point tangent, with its intermediate values
    int32_t x2 = -(int32_t(uint32_t(tan) * uint32_t(tan)) >> 14);
    int32_t result = ((x2 * 0xA9) >> 14) + 0x390;
    result = ((result * x2) >> 14) + 0x91C;
    result = ((result * x2) >> 14) + 0xFB6;
    result = ((result * x2) >> 14) + 0x16AA;
    result = ((result * x2) >> 14) + 0x2081;
    result = ((result * x2) >> 14) + 0x3651;
    result = ((result * x2) >> 14) + 0xA2F9;
    square = x2;
    poly = result;
    return int32_t(uint32_t(result) * uint32_t(tan)) >> 16;
}

int HleBios::swiArcTan(uint32_t **registers) {
    // r1 and r3 are left with the negated square and the polynomial
    *registers[0] = arcTan(*registers[0], *registers[1], *registers[3]);
    return gbaCost(COST_ARCTAN);
}

int HleBios::swiArcTan2(uint32_t **registers) {
    // The angle of (x, y) from 0 to 0xFFFF, as the GBA BIOS works it out: the axes directly, otherwise the
    // arctangent of the smaller coordinate over the larger, placed by quadrant; r3 is left with its return address
    int32_t x = *registers[0], y = *registers[1];
    uint32_t square = *registers[1], poly;
    uint32_t steps[2] = {};
    bool divided = false;
    auto angle = [&](int32_t num, int32_t den) {
        uint32_t regs[4] = { uint32_t(num) << 14, uint32_t(den), 0, 0 };
        uint32_t *args[] = { &regs[0], &regs[1], &regs[2], &regs[3] };
        signedDivide(args, steps);
        divided = true;
        return arcTan(regs[0], square, poly);
    };
    int32_t result;
    if (y == 0) result = (x >= 0) ? 0 : 0x8000;
    else if (x == 0) result = (y >= 0) ? 0x4000 : 0xC000;
    else if (y >= 0) {
        if (x >= 0) result = (x >= y) ? angle(y, x) : 0x4000 - angle(x, y);
        else result = (-x < y) ? 0x4000 - angle(x, y) : 0x8000 + angle(y, x);
    }
    else {
        if (x > 0) result = (x < -y) ? 0xC000 - angle(x, y) : 0x10000 + angle(y, x);
        else result = (-x > -y) ? 0x8000 + angle(y, x) : 0xC000 - angle(x, y);
    }
    *registers[0] = result;
    *registers[1] = square;
    *registers[3] = 0x170;
    return divided ? gbaCost(COST_ARCTAN2, steps[0], steps[1]) : gbaCost(COST_ARCTAN2_AXIS);
}

int HleBios::swiCpuSet(uint32_t **registers) {
    // Decode some parameters
    bool word = (*registers[2] & BIT(26));
    bool fixed = (*registers[2] & BIT(24));
    uint32_t size = (*registers[2] & 0xFFFFF) << (1 + word);

    if (word) {
        // Copy/fill memory from the source to the destination (32-bit)
        for (uint32_t i = 0; i < size; i += 4) {
            uint32_t address = *registers[0] + (fixed ? 0 : i);
            uint32_t value = core->memory.read<uint32_t>(arm7, address);
            core->memory.write<uint32_t>(arm7, *registers[1] + i, value);
        }
    }
    else {
        // Copy/fill memory from the source to the destination (16-bit)
        for (uint32_t i = 0; i < size; i += 2) {
            uint32_t address = *registers[0] + (fixed ? 0 : i);
            uint16_t value = core->memory.read<uint16_t>(arm7, address);
            core->memory.write<uint16_t>(arm7, *registers[1] + i, value);
        }
    }
    return 3;
}

int HleBios::swiCpuFastSet(uint32_t **registers) {
    // Decode some parameters
    bool fixed = (*registers[2] & BIT(24));
    uint32_t size = (*registers[2] & 0xFFFFF) << 2;

    // Copy/fill memory from the source to the destination
    for (uint32_t i = 0; i < size; i += 4) {
        uint32_t address = *registers[0] + (fixed ? 0 : i);
        uint32_t value = core->memory.read<uint32_t>(arm7, address);
        core->memory.write<uint32_t>(arm7, *registers[1] + i, value);
    }
    return 3;
}

int HleBios::swiGetCrc16(uint32_t **registers) {
    static const uint16_t table[] = { 0xC0C1, 0xC181, 0xC301, 0xC601, 0xCC01, 0xD801, 0xF001, 0xA001 };

    // Calculate a CRC16 value for the given data
    for (size_t i = 0; i < *registers[2]; i++) {
        *registers[0] ^= core->memory.read<uint8_t>(arm7, *registers[1] + i);
        for (size_t j = 0; j < 8; j++)
            *registers[0] = (*registers[0] >> 1) ^ ((*registers[0] & 1) ? (table[j] << (7 - j)) : 0);
    }
    return 3;
}

int HleBios::swiIsDebugger(uint32_t **registers) {
    // Report that this isn't a debugger
    *registers[0] = 0;
    return 3;
}

// Affine table taken from the open-source Cult of GBA BIOS
const uint16_t HleBios::affineTable[0x100] = {
    0x0000, 0x0192, 0x0323, 0x04B5, 0x0645, 0x07D5, 0x0964, 0x0AF1,
    0x0C7C, 0x0E05, 0x0F8C, 0x1111, 0x1294, 0x1413, 0x158F, 0x1708,
    0x187D, 0x19EF, 0x1B5D, 0x1CC6, 0x1E2B, 0x1F8B, 0x20E7, 0x223D,
    0x238E, 0x24DA, 0x261F, 0x275F, 0x2899, 0x29CD, 0x2AFA, 0x2C21,
    0x2D41, 0x2E5A, 0x2F6B, 0x3076, 0x3179, 0x3274, 0x3367, 0x3453,
    0x3536, 0x3612, 0x36E5, 0x37AF, 0x3871, 0x392A, 0x39DA, 0x3A82,
    0x3B20, 0x3BB6, 0x3C42, 0x3CC5, 0x3D3E, 0x3DAE, 0x3E14, 0x3E71,
    0x3EC5, 0x3F0E, 0x3F4E, 0x3F84, 0x3FB1, 0x3FD3, 0x3FEC, 0x3FFB,
    0x4000, 0x3FFB, 0x3FEC, 0x3FD3, 0x3FB1, 0x3F84, 0x3F4E, 0x3F0E,
    0x3EC5, 0x3E71, 0x3E14, 0x3DAE, 0x3D3E, 0x3CC5, 0x3C42, 0x3BB6,
    0x3B20, 0x3A82, 0x39DA, 0x392A, 0x3871, 0x37AF, 0x36E5, 0x3612,
    0x3536, 0x3453, 0x3367, 0x3274, 0x3179, 0x3076, 0x2F6B, 0x2E5A,
    0x2D41, 0x2C21, 0x2AFA, 0x29CD, 0x2899, 0x275F, 0x261F, 0x24DA,
    0x238E, 0x223D, 0x20E7, 0x1F8B, 0x1E2B, 0x1CC6, 0x1B5D, 0x19EF,
    0x187D, 0x1708, 0x158F, 0x1413, 0x1294, 0x1111, 0x0F8C, 0x0E05,
    0x0C7C, 0x0AF1, 0x0964, 0x07D5, 0x0645, 0x04B5, 0x0323, 0x0192,
    0x0000, 0xFE6E, 0xFCDD, 0xFB4B, 0xF9BB, 0xF82B, 0xF69C, 0xF50F,
    0xF384, 0xF1FB, 0xF074, 0xEEEF, 0xED6C, 0xEBED, 0xEA71, 0xE8F8,
    0xE783, 0xE611, 0xE4A3, 0xE33A, 0xE1D5, 0xE075, 0xDF19, 0xDDC3,
    0xDC72, 0xDB26, 0xD9E1, 0xD8A1, 0xD767, 0xD633, 0xD506, 0xD3DF,
    0xD2BF, 0xD1A6, 0xD095, 0xCF8A, 0xCE87, 0xCD8C, 0xCC99, 0xCBAD,
    0xCACA, 0xC9EE, 0xC91B, 0xC851, 0xC78F, 0xC6D6, 0xC626, 0xC57E,
    0xC4E0, 0xC44A, 0xC3BE, 0xC33B, 0xC2C2, 0xC252, 0xC1EC, 0xC18F,
    0xC13B, 0xC0F2, 0xC0B2, 0xC07C, 0xC04F, 0xC02D, 0xC014, 0xC005,
    0xC000, 0xC005, 0xC014, 0xC02D, 0xC04F, 0xC07C, 0xC0B2, 0xC0F2,
    0xC13B, 0xC18F, 0xC1EC, 0xC252, 0xC2C2, 0xC33B, 0xC3BE, 0xC44A,
    0xC4E0, 0xC57E, 0xC626, 0xC6D6, 0xC78F, 0xC851, 0xC91B, 0xC9EE,
    0xCACA, 0xCBAD, 0xCC99, 0xCD8C, 0xCE87, 0xCF8A, 0xD095, 0xD1A6,
    0xD2BF, 0xD3DF, 0xD506, 0xD633, 0xD767, 0xD8A1, 0xD9E1, 0xDB26,
    0xDC72, 0xDDC3, 0xDF19, 0xE075, 0xE1D5, 0xE33A, 0xE4A3, 0xE611,
    0xE783, 0xE8F8, 0xEA71, 0xEBED, 0xED6C, 0xEEEF, 0xF074, 0xF1FB,
    0xF384, 0xF50F, 0xF69C, 0xF82B, 0xF9BB, 0xFB4B, 0xFCDD, 0xFE6E
};

int HleBios::swiBgAffineSet(uint32_t **registers) {
    // 20-byte sources (centre, display point, scales, angle and 2 bytes unused) into 16-byte BG parameters; pb is the
    // negated product, shifted before it's negated. r0, r1 and r3 are left as the BIOS leaves them
    uint32_t src = *registers[0], dst = *registers[1];
    for (int32_t count = *registers[2]; --count >= 0; src += 20, dst += 16) {
        uint32_t angle = dataRead<uint16_t>(src + 16) >> 8;
        int32_t cos = int16_t(affineTable[(angle + 0x40) & 0xFF]), sin = int16_t(affineTable[angle]);
        int32_t scaleX = int16_t(dataRead<uint16_t>(src + 12)), scaleY = int16_t(dataRead<uint16_t>(src + 14));
        int32_t pa = (cos * scaleX) >> 14, pb = (sin * scaleX) >> 14, pc = (sin * scaleY) >> 14, pd = (cos * scaleY) >> 14;
        uint32_t centreX = dataRead<uint32_t>(src), centreY = dataRead<uint32_t>(src + 4);
        uint32_t display = dataRead<uint32_t>(src + 8);
        int32_t dispX = int16_t(display), dispY = int32_t(display) >> 16;
        dataWrite<uint32_t>(dst + 8, centreX + pa * -dispX + pb * dispY);
        dataWrite<uint32_t>(dst + 12, centreY + pc * -dispX + pd * -dispY);
        dataWrite<uint16_t>(dst + 0, pa);
        dataWrite<uint16_t>(dst + 2, -pb);
        dataWrite<uint16_t>(dst + 4, pc);
        dataWrite<uint16_t>(dst + 6, pd);
        *registers[3] = pa;
    }
    *registers[0] = src;
    *registers[1] = dst;
    return (swiTable == swiTableGba) ? gbaCost(COST_BGAFFINE, std::max<int32_t>(0, *registers[2])) : 3;
}

int HleBios::swiObjAffineSet(uint32_t **registers) {
    // 8-byte sources (scales, angle and 2 bytes unused) into parameters r3 bytes apart; r0 and r1 are left advanced
    uint32_t src = *registers[0], dst = *registers[1], stride = *registers[3];
    for (int32_t count = *registers[2]; --count >= 0; src += 8) {
        uint32_t angle = dataRead<uint16_t>(src + 4) >> 8;
        int32_t cos = int16_t(affineTable[(angle + 0x40) & 0xFF]), sin = int16_t(affineTable[angle]);
        int32_t scaleX = int16_t(dataRead<uint16_t>(src)), scaleY = int16_t(dataRead<uint16_t>(src + 2));
        int32_t values[4] = { (cos * scaleX) >> 14, -((sin * scaleX) >> 14), (sin * scaleY) >> 14, (cos * scaleY) >> 14 };
        for (int i = 0; i < 4; i++, dst += stride)
            dataWrite<uint16_t>(dst, values[i]);
    }
    *registers[0] = src;
    *registers[1] = dst;
    return (swiTable == swiTableGba) ? gbaCost(COST_OBJAFFINE, std::max<int32_t>(0, *registers[2])) : 3;
}

int HleBios::swiBitUnpack(uint32_t **registers) {
    // Read the parameters from memory
    uint16_t size = core->memory.read<uint16_t>(arm7, *registers[2]);
    uint8_t srcWidth = core->memory.read<uint8_t>(arm7, *registers[2] + 2);
    uint8_t dstWidth = core->memory.read<uint8_t>(arm7, *registers[2] + 3);
    uint32_t offset = core->memory.read<uint32_t>(arm7, *registers[2] + 4);

    uint32_t dst = 0;
    uint32_t dstValue = 0;
    uint8_t dstBits = 0;

    for (uint32_t src = 0; src < size; src++) {
        // Read 8 bits of source data
        uint8_t srcValue = core->memory.read<uint8_t>(arm7, *registers[0] + src);

        for (uint8_t srcBits = 0; srcBits < 8; srcBits += srcWidth) {
            // Isolate a single value from the source
            uint32_t value = srcValue << (dstWidth - srcWidth);
            uint32_t mask = (1 << dstWidth) - 1;
            value &= mask;

            // Apply the offset if non-zero or the zero flag is set
            if (value || (offset & BIT(31)))
                value = (value + offset) & mask;

            // Add the value to the destination data
            dstValue |= value << dstBits;
            dstBits += dstWidth;

            // Flush the destination data once there are 32 bits
            if (dstBits == 32) {
                core->memory.write<uint32_t>(arm7, *registers[1] + dst, dstValue);
                dst += 4;
                dstValue = 0;
                dstBits = 0;
            }

            // Move to the next source value
            srcValue >>= srcWidth;
        }
    }
    return 3;
}

int HleBios::swiLz77Uncomp(uint32_t **registers) {
    // Get the size from the header and set the initial addresses
    uint32_t size = core->memory.read<uint32_t>(arm7, *registers[0]) >> 8;
    uint32_t src = 4;
    uint32_t dst = 0;

    while (true) {
        // Read the flags for the next 8 sections
        uint16_t flags = core->memory.read<uint8_t>(arm7, *registers[0] + src++);

        for (uint32_t i = 0; i < 8; i++) {
            // Finish once the destination size is reached
            if (dst >= size)
                return 3;

            if ((flags <<= 1) & BIT(8)) { // Next flag
                // Decode some parameters
                uint8_t val1 = core->memory.read<uint8_t>(arm7, *registers[0] + src++);
                uint8_t val2 = core->memory.read<uint8_t>(arm7, *registers[0] + src++);
                uint8_t size = 3 + ((val1 >> 4) & 0xF);
                uint16_t offset = 1 + ((val1 & 0xF) << 8) + val2;

                // Repeat a group of bytes from a previous offset in the destination
                for (uint32_t j = 0; j < size; j++) {
                    uint8_t value = core->memory.read<uint8_t>(arm7, *registers[1] + dst - offset);
                    core->memory.write<uint8_t>(arm7, *registers[1] + dst++, value);
                }
            }
            else {
                // Copy a new byte from the source to the destination
                uint8_t value = core->memory.read<uint8_t>(arm7, *registers[0] + src++);
                core->memory.write<uint8_t>(arm7, *registers[1] + dst++, value);
            }
        }
    }
}

int HleBios::swiHuffUncomp(uint32_t **registers) {
    // Read the header and set size parameters
    uint32_t header = core->memory.read<uint32_t>(arm7, *registers[0]);
    uint8_t treeSize = core->memory.read<uint8_t>(arm7, *registers[0] + 4);
    uint8_t dataSize = header & 0xF;
    uint8_t wordCount = 32 / dataSize;
    uint8_t count = 0;

    // Set the initial addresses for decompression
    uint32_t nodeAddress = *registers[0] + 5;
    uint32_t bitsAddress = *registers[0] + (treeSize << 1) + 7;
    uint32_t outAddress = *registers[1];
    uint32_t endAddress = *registers[1] + (header >> 8);
    uint32_t buffer = 0;

    while (true) {
        // Read the next set of node bits
        uint32_t bits = core->memory.read<uint32_t>(arm7, bitsAddress);
        bitsAddress += 4;

        // Process the node bits
        for (int i = 0; i < 32; i++) {
            // Move to the next node based on the current node and bit
            uint8_t bit = (bits >> 31);
            uint8_t node = core->memory.read<uint8_t>(arm7, nodeAddress);
            nodeAddress = (nodeAddress & ~0x1) + bit + ((node & 0x3F) << 1) + 2;
            bits <<= 1;

            // Push data to the buffer when reached and return to the root node
            if (~node & BIT(7 - bit)) continue;
            node = core->memory.read<uint8_t>(arm7, nodeAddress);
            buffer = (buffer >> dataSize) | (node << (32 - dataSize));
            nodeAddress = *registers[0] + 5;

            // Write the buffer to memory when it's full and stop when finished
            if (++count != wordCount) continue;
            core->memory.write<uint32_t>(arm7, outAddress, buffer);
            if ((outAddress += 4) >= endAddress) return 3;
            count = 0;
        }
    }
}

int HleBios::swiRunlenUncomp(uint32_t **registers) {
    // Get the size from the header and set the initial addresses
    uint32_t size = core->memory.read<uint32_t>(arm7, *registers[0]) >> 8;
    uint32_t src = 4;
    uint32_t dst = 0;

    while (dst < size) {
        // Read the flags for the next section
        uint8_t flags = core->memory.read<uint8_t>(arm7, *registers[0] + src++);

        if (flags & BIT(7)) { // Compressed
            // Fill a length of destination data with the same source value
            uint8_t value = core->memory.read<uint8_t>(arm7, *registers[0] + src++);
            for (uint32_t j = 0; j < (flags & 0x7Fu) + 3; j++)
                core->memory.write<uint8_t>(arm7, *registers[1] + dst++, value);
        }
        else {
            // Copy a length of uncompressed data from the source to the destination
            for (uint32_t j = 0; j < (flags & 0x7Fu) + 1; j++) {
                uint8_t value = core->memory.read<uint8_t>(arm7, *registers[0] + src++);
                core->memory.write<uint8_t>(arm7, *registers[1] + dst++, value);
            }
        }
    }
    return 3;
}

int HleBios::swiDiffUnfilt8(uint32_t **registers) {
    // Get the size from the header and set the initial value
    uint32_t size = core->memory.read<uint32_t>(0, *registers[0]) >> 8;
    uint8_t value = 0;

    // Accumulate the source values and write them to the destination (8-bit)
    for (uint32_t i = 0; i < size; i++) {
        uint32_t address = *registers[0] + 4 + i;
        value += core->memory.read<uint8_t>(0, address);
        core->memory.write<uint8_t>(0, *registers[1] + i, value);
    }
    return 3;
}

int HleBios::swiDiffUnfilt16(uint32_t **registers) {
    // Get the size from the header and set the initial value
    uint32_t size = core->memory.read<uint32_t>(0, *registers[0]) >> 8;
    uint16_t value = 0;

    // Accumulate the source values and write them to the destination (16-bit)
    for (uint32_t i = 0; i < size; i += 2) {
        uint32_t address = *registers[0] + 4 + i;
        value += core->memory.read<uint16_t>(0, address);
        core->memory.write<uint16_t>(0, *registers[1] + i, value);
    }
    return 3;
}

int HleBios::swiGetSineTable(uint32_t **registers) {
    // Sine table taken from the open-source DraStic BIOS
    static const uint16_t sineTable[] = {
        0x0000, 0x0324, 0x0648, 0x096A, 0x0C8C, 0x0FAB, 0x12C8, 0x15E2,
        0x18F9, 0x1C0B, 0x1F1A, 0x2223, 0x2528, 0x2826, 0x2B1F, 0x2E11,
        0x30FB, 0x33DF, 0x36BA, 0x398C, 0x3C56, 0x3F17, 0x41CE, 0x447A,
        0x471C, 0x49B4, 0x4C3F, 0x4EBF, 0x5133, 0x539B, 0x55F5, 0x5842,
        0x5A82, 0x5CB3, 0x5ED7, 0x60EB, 0x62F1, 0x64E8, 0x66CF, 0x68A6,
        0x6A6D, 0x6C23, 0x6DC9, 0x6F5E, 0x70E2, 0x7254, 0x73B5, 0x7504,
        0x7641, 0x776B, 0x7884, 0x7989, 0x7A7C, 0x7B5C, 0x7C29, 0x7CE3,
        0x7D89, 0x7E1D, 0x7E9C, 0x7F09, 0x7F61, 0x7FA6, 0x7FD8, 0x7FF5
    };

    // Read a value from the sine table
    *registers[0] = sineTable[std::min(*registers[0], 0x40U)];
    return 3;
}

int HleBios::swiGetPitchTable(uint32_t **registers) {
    // Pitch table taken from the open-source DraStic BIOS
    static const uint16_t pitchTable[] = {
        0x0000, 0x003B, 0x0076, 0x00B2, 0x00ED, 0x0128, 0x0164, 0x019F,
        0x01DB, 0x0217, 0x0252, 0x028E, 0x02CA, 0x0305, 0x0341, 0x037D,
        0x03B9, 0x03F5, 0x0431, 0x046E, 0x04AA, 0x04E6, 0x0522, 0x055F,
        0x059B, 0x05D8, 0x0614, 0x0651, 0x068D, 0x06CA, 0x0707, 0x0743,
        0x0780, 0x07BD, 0x07FA, 0x0837, 0x0874, 0x08B1, 0x08EF, 0x092C,
        0x0969, 0x09A7, 0x09E4, 0x0A21, 0x0A5F, 0x0A9C, 0x0ADA, 0x0B18,
        0x0B56, 0x0B93, 0x0BD1, 0x0C0F, 0x0C4D, 0x0C8B, 0x0CC9, 0x0D07,
        0x0D45, 0x0D84, 0x0DC2, 0x0E00, 0x0E3F, 0x0E7D, 0x0EBC, 0x0EFA,
        0x0F39, 0x0F78, 0x0FB6, 0x0FF5, 0x1034, 0x1073, 0x10B2, 0x10F1,
        0x1130, 0x116F, 0x11AE, 0x11EE, 0x122D, 0x126C, 0x12AC, 0x12EB,
        0x132B, 0x136B, 0x13AA, 0x13EA, 0x142A, 0x146A, 0x14A9, 0x14E9,
        0x1529, 0x1569, 0x15AA, 0x15EA, 0x162A, 0x166A, 0x16AB, 0x16EB,
        0x172C, 0x176C, 0x17AD, 0x17ED, 0x182E, 0x186F, 0x18B0, 0x18F0,
        0x1931, 0x1972, 0x19B3, 0x19F5, 0x1A36, 0x1A77, 0x1AB8, 0x1AFA,
        0x1B3B, 0x1B7D, 0x1BBE, 0x1C00, 0x1C41, 0x1C83, 0x1CC5, 0x1D07,
        0x1D48, 0x1D8A, 0x1DCC, 0x1E0E, 0x1E51, 0x1E93, 0x1ED5, 0x1F17,
        0x1F5A, 0x1F9C, 0x1FDF, 0x2021, 0x2064, 0x20A6, 0x20E9, 0x212C,
        0x216F, 0x21B2, 0x21F5, 0x2238, 0x227B, 0x22BE, 0x2301, 0x2344,
        0x2388, 0x23CB, 0x240E, 0x2452, 0x2496, 0x24D9, 0x251D, 0x2561,
        0x25A4, 0x25E8, 0x262C, 0x2670, 0x26B4, 0x26F8, 0x273D, 0x2781,
        0x27C5, 0x280A, 0x284E, 0x2892, 0x28D7, 0x291C, 0x2960, 0x29A5,
        0x29EA, 0x2A2F, 0x2A74, 0x2AB9, 0x2AFE, 0x2B43, 0x2B88, 0x2BCD,
        0x2C13, 0x2C58, 0x2C9D, 0x2CE3, 0x2D28, 0x2D6E, 0x2DB4, 0x2DF9,
        0x2E3F, 0x2E85, 0x2ECB, 0x2F11, 0x2F57, 0x2F9D, 0x2FE3, 0x302A,
        0x3070, 0x30B6, 0x30FD, 0x3143, 0x318A, 0x31D0, 0x3217, 0x325E,
        0x32A5, 0x32EC, 0x3332, 0x3379, 0x33C1, 0x3408, 0x344F, 0x3496,
        0x34DD, 0x3525, 0x356C, 0x35B4, 0x35FB, 0x3643, 0x368B, 0x36D3,
        0x371A, 0x3762, 0x37AA, 0x37F2, 0x383A, 0x3883, 0x38CB, 0x3913,
        0x395C, 0x39A4, 0x39ED, 0x3A35, 0x3A7E, 0x3AC6, 0x3B0F, 0x3B58,
        0x3BA1, 0x3BEA, 0x3C33, 0x3C7C, 0x3CC5, 0x3D0E, 0x3D58, 0x3DA1,
        0x3DEA, 0x3E34, 0x3E7D, 0x3EC7, 0x3F11, 0x3F5A, 0x3FA4, 0x3FEE,
        0x4038, 0x4082, 0x40CC, 0x4116, 0x4161, 0x41AB, 0x41F5, 0x4240,
        0x428A, 0x42D5, 0x431F, 0x436A, 0x43B5, 0x4400, 0x444B, 0x4495,
        0x44E1, 0x452C, 0x4577, 0x45C2, 0x460D, 0x4659, 0x46A4, 0x46F0,
        0x473B, 0x4787, 0x47D3, 0x481E, 0x486A, 0x48B6, 0x4902, 0x494E,
        0x499A, 0x49E6, 0x4A33, 0x4A7F, 0x4ACB, 0x4B18, 0x4B64, 0x4BB1,
        0x4BFE, 0x4C4A, 0x4C97, 0x4CE4, 0x4D31, 0x4D7E, 0x4DCB, 0x4E18,
        0x4E66, 0x4EB3, 0x4F00, 0x4F4E, 0x4F9B, 0x4FE9, 0x5036, 0x5084,
        0x50D2, 0x5120, 0x516E, 0x51BC, 0x520A, 0x5258, 0x52A6, 0x52F4,
        0x5343, 0x5391, 0x53E0, 0x542E, 0x547D, 0x54CC, 0x551A, 0x5569,
        0x55B8, 0x5607, 0x5656, 0x56A5, 0x56F4, 0x5744, 0x5793, 0x57E2,
        0x5832, 0x5882, 0x58D1, 0x5921, 0x5971, 0x59C1, 0x5A10, 0x5A60,
        0x5AB0, 0x5B01, 0x5B51, 0x5BA1, 0x5BF1, 0x5C42, 0x5C92, 0x5CE3,
        0x5D34, 0x5D84, 0x5DD5, 0x5E26, 0x5E77, 0x5EC8, 0x5F19, 0x5F6A,
        0x5FBB, 0x600D, 0x605E, 0x60B0, 0x6101, 0x6153, 0x61A4, 0x61F6,
        0x6248, 0x629A, 0x62EC, 0x633E, 0x6390, 0x63E2, 0x6434, 0x6487,
        0x64D9, 0x652C, 0x657E, 0x65D1, 0x6624, 0x6676, 0x66C9, 0x671C,
        0x676F, 0x67C2, 0x6815, 0x6869, 0x68BC, 0x690F, 0x6963, 0x69B6,
        0x6A0A, 0x6A5E, 0x6AB1, 0x6B05, 0x6B59, 0x6BAD, 0x6C01, 0x6C55,
        0x6CAA, 0x6CFE, 0x6D52, 0x6DA7, 0x6DFB, 0x6E50, 0x6EA4, 0x6EF9,
        0x6F4E, 0x6FA3, 0x6FF8, 0x704D, 0x70A2, 0x70F7, 0x714D, 0x71A2,
        0x71F7, 0x724D, 0x72A2, 0x72F8, 0x734E, 0x73A4, 0x73FA, 0x7450,
        0x74A6, 0x74FC, 0x7552, 0x75A8, 0x75FF, 0x7655, 0x76AC, 0x7702,
        0x7759, 0x77B0, 0x7807, 0x785E, 0x78B4, 0x790C, 0x7963, 0x79BA,
        0x7A11, 0x7A69, 0x7AC0, 0x7B18, 0x7B6F, 0x7BC7, 0x7C1F, 0x7C77,
        0x7CCF, 0x7D27, 0x7D7F, 0x7DD7, 0x7E2F, 0x7E88, 0x7EE0, 0x7F38,
        0x7F91, 0x7FEA, 0x8042, 0x809B, 0x80F4, 0x814D, 0x81A6, 0x81FF,
        0x8259, 0x82B2, 0x830B, 0x8365, 0x83BE, 0x8418, 0x8472, 0x84CB,
        0x8525, 0x857F, 0x85D9, 0x8633, 0x868E, 0x86E8, 0x8742, 0x879D,
        0x87F7, 0x8852, 0x88AC, 0x8907, 0x8962, 0x89BD, 0x8A18, 0x8A73,
        0x8ACE, 0x8B2A, 0x8B85, 0x8BE0, 0x8C3C, 0x8C97, 0x8CF3, 0x8D4F,
        0x8DAB, 0x8E07, 0x8E63, 0x8EBF, 0x8F1B, 0x8F77, 0x8FD4, 0x9030,
        0x908C, 0x90E9, 0x9146, 0x91A2, 0x91FF, 0x925C, 0x92B9, 0x9316,
        0x9373, 0x93D1, 0x942E, 0x948C, 0x94E9, 0x9547, 0x95A4, 0x9602,
        0x9660, 0x96BE, 0x971C, 0x977A, 0x97D8, 0x9836, 0x9895, 0x98F3,
        0x9952, 0x99B0, 0x9A0F, 0x9A6E, 0x9ACD, 0x9B2C, 0x9B8B, 0x9BEA,
        0x9C49, 0x9CA8, 0x9D08, 0x9D67, 0x9DC7, 0x9E26, 0x9E86, 0x9EE6,
        0x9F46, 0x9FA6, 0xA006, 0xA066, 0xA0C6, 0xA127, 0xA187, 0xA1E8,
        0xA248, 0xA2A9, 0xA30A, 0xA36B, 0xA3CC, 0xA42D, 0xA48E, 0xA4EF,
        0xA550, 0xA5B2, 0xA613, 0xA675, 0xA6D6, 0xA738, 0xA79A, 0xA7FC,
        0xA85E, 0xA8C0, 0xA922, 0xA984, 0xA9E7, 0xAA49, 0xAAAC, 0xAB0E,
        0xAB71, 0xABD4, 0xAC37, 0xAC9A, 0xACFD, 0xAD60, 0xADC3, 0xAE27,
        0xAE8A, 0xAEED, 0xAF51, 0xAFB5, 0xB019, 0xB07C, 0xB0E0, 0xB145,
        0xB1A9, 0xB20D, 0xB271, 0xB2D6, 0xB33A, 0xB39F, 0xB403, 0xB468,
        0xB4CD, 0xB532, 0xB597, 0xB5FC, 0xB662, 0xB6C7, 0xB72C, 0xB792,
        0xB7F7, 0xB85D, 0xB8C3, 0xB929, 0xB98F, 0xB9F5, 0xBA5B, 0xBAC1,
        0xBB28, 0xBB8E, 0xBBF5, 0xBC5B, 0xBCC2, 0xBD29, 0xBD90, 0xBDF7,
        0xBE5E, 0xBEC5, 0xBF2C, 0xBF94, 0xBFFB, 0xC063, 0xC0CA, 0xC132,
        0xC19A, 0xC202, 0xC26A, 0xC2D2, 0xC33A, 0xC3A2, 0xC40B, 0xC473,
        0xC4DC, 0xC544, 0xC5AD, 0xC616, 0xC67F, 0xC6E8, 0xC751, 0xC7BB,
        0xC824, 0xC88D, 0xC8F7, 0xC960, 0xC9CA, 0xCA34, 0xCA9E, 0xCB08,
        0xCB72, 0xCBDC, 0xCC47, 0xCCB1, 0xCD1B, 0xCD86, 0xCDF1, 0xCE5B,
        0xCEC6, 0xCF31, 0xCF9C, 0xD008, 0xD073, 0xD0DE, 0xD14A, 0xD1B5,
        0xD221, 0xD28D, 0xD2F8, 0xD364, 0xD3D0, 0xD43D, 0xD4A9, 0xD515,
        0xD582, 0xD5EE, 0xD65B, 0xD6C7, 0xD734, 0xD7A1, 0xD80E, 0xD87B,
        0xD8E9, 0xD956, 0xD9C3, 0xDA31, 0xDA9E, 0xDB0C, 0xDB7A, 0xDBE8,
        0xDC56, 0xDCC4, 0xDD32, 0xDDA0, 0xDE0F, 0xDE7D, 0xDEEC, 0xDF5B,
        0xDFC9, 0xE038, 0xE0A7, 0xE116, 0xE186, 0xE1F5, 0xE264, 0xE2D4,
        0xE343, 0xE3B3, 0xE423, 0xE493, 0xE503, 0xE573, 0xE5E3, 0xE654,
        0xE6C4, 0xE735, 0xE7A5, 0xE816, 0xE887, 0xE8F8, 0xE969, 0xE9DA,
        0xEA4B, 0xEABC, 0xEB2E, 0xEB9F, 0xEC11, 0xEC83, 0xECF5, 0xED66,
        0xEDD9, 0xEE4B, 0xEEBD, 0xEF2F, 0xEFA2, 0xF014, 0xF087, 0xF0FA,
        0xF16D, 0xF1E0, 0xF253, 0xF2C6, 0xF339, 0xF3AD, 0xF420, 0xF494,
        0xF507, 0xF57B, 0xF5EF, 0xF663, 0xF6D7, 0xF74C, 0xF7C0, 0xF834,
        0xF8A9, 0xF91E, 0xF992, 0xFA07, 0xFA7C, 0xFAF1, 0xFB66, 0xFBDC,
        0xFC51, 0xFCC7, 0xFD3C, 0xFDB2, 0xFE28, 0xFE9E, 0xFF14, 0xFF8A
    };

    // Read a value from the pitch table
    *registers[0] = pitchTable[std::min(*registers[0], 0x300U)];
    return 3;
}

int HleBios::swiGetVolumeTable(uint32_t **registers) {
    // Volume table taken from the open-source DraStic BIOS
    static const uint8_t volumeTable[] = {
        0x00, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
        0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
        0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
        0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
        0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
        0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
        0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
        0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
        0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
        0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
        0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
        0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
        0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02,
        0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02,
        0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02,
        0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02,
        0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02,
        0x02, 0x02, 0x02, 0x02, 0x02, 0x03, 0x03, 0x03,
        0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03,
        0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03,
        0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03,
        0x03, 0x03, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04,
        0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04,
        0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04,
        0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05,
        0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05,
        0x05, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06,
        0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06,
        0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07,
        0x07, 0x07, 0x07, 0x07, 0x08, 0x08, 0x08, 0x08,
        0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x09,
        0x09, 0x09, 0x09, 0x09, 0x09, 0x09, 0x09, 0x09,
        0x09, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A,
        0x0A, 0x0B, 0x0B, 0x0B, 0x0B, 0x0B, 0x0B, 0x0B,
        0x0B, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C,
        0x0C, 0x0D, 0x0D, 0x0D, 0x0D, 0x0D, 0x0D, 0x0E,
        0x0E, 0x0E, 0x0E, 0x0E, 0x0E, 0x0E, 0x0F, 0x0F,
        0x0F, 0x0F, 0x0F, 0x10, 0x10, 0x10, 0x10, 0x10,
        0x10, 0x11, 0x11, 0x11, 0x11, 0x11, 0x12, 0x12,
        0x12, 0x12, 0x12, 0x13, 0x13, 0x13, 0x13, 0x14,
        0x14, 0x14, 0x14, 0x14, 0x15, 0x15, 0x15, 0x15,
        0x16, 0x16, 0x16, 0x16, 0x17, 0x17, 0x17, 0x18,
        0x18, 0x18, 0x18, 0x19, 0x19, 0x19, 0x19, 0x1A,
        0x1A, 0x1A, 0x1B, 0x1B, 0x1B, 0x1C, 0x1C, 0x1C,
        0x1D, 0x1D, 0x1D, 0x1E, 0x1E, 0x1E, 0x1F, 0x1F,
        0x1F, 0x20, 0x20, 0x20, 0x21, 0x21, 0x22, 0x22,
        0x22, 0x23, 0x23, 0x24, 0x24, 0x24, 0x25, 0x25,
        0x26, 0x26, 0x27, 0x27, 0x27, 0x28, 0x28, 0x29,
        0x29, 0x2A, 0x2A, 0x2B, 0x2B, 0x2C, 0x2C, 0x2D,
        0x2D, 0x2E, 0x2E, 0x2F, 0x2F, 0x30, 0x31, 0x31,
        0x32, 0x32, 0x33, 0x33, 0x34, 0x35, 0x35, 0x36,
        0x36, 0x37, 0x38, 0x38, 0x39, 0x3A, 0x3A, 0x3B,
        0x3C, 0x3C, 0x3D, 0x3E, 0x3F, 0x3F, 0x40, 0x41,
        0x42, 0x42, 0x43, 0x44, 0x45, 0x45, 0x46, 0x47,
        0x48, 0x49, 0x4A, 0x4A, 0x4B, 0x4C, 0x4D, 0x4E,
        0x4F, 0x50, 0x51, 0x52, 0x52, 0x53, 0x54, 0x55,
        0x56, 0x57, 0x58, 0x59, 0x5A, 0x5B, 0x5D, 0x5E,
        0x5F, 0x60, 0x61, 0x62, 0x63, 0x64, 0x65, 0x67,
        0x68, 0x69, 0x6A, 0x6B, 0x6D, 0x6E, 0x6F, 0x71,
        0x72, 0x73, 0x75, 0x76, 0x77, 0x79, 0x7A, 0x7B,
        0x7D, 0x7E, 0x7F, 0x20, 0x21, 0x21, 0x21, 0x22,
        0x22, 0x23, 0x23, 0x23, 0x24, 0x24, 0x25, 0x25,
        0x26, 0x26, 0x26, 0x27, 0x27, 0x28, 0x28, 0x29,
        0x29, 0x2A, 0x2A, 0x2B, 0x2B, 0x2C, 0x2C, 0x2D,
        0x2D, 0x2E, 0x2E, 0x2F, 0x2F, 0x30, 0x30, 0x31,
        0x31, 0x32, 0x33, 0x33, 0x34, 0x34, 0x35, 0x36,
        0x36, 0x37, 0x37, 0x38, 0x39, 0x39, 0x3A, 0x3B,
        0x3B, 0x3C, 0x3D, 0x3E, 0x3E, 0x3F, 0x40, 0x40,
        0x41, 0x42, 0x43, 0x43, 0x44, 0x45, 0x46, 0x47,
        0x47, 0x48, 0x49, 0x4A, 0x4B, 0x4C, 0x4D, 0x4D,
        0x4E, 0x4F, 0x50, 0x51, 0x52, 0x53, 0x54, 0x55,
        0x56, 0x57, 0x58, 0x59, 0x5A, 0x5B, 0x5C, 0x5D,
        0x5E, 0x5F, 0x60, 0x62, 0x63, 0x64, 0x65, 0x66,
        0x67, 0x69, 0x6A, 0x6B, 0x6C, 0x6D, 0x6F, 0x70,
        0x71, 0x73, 0x74, 0x75, 0x77, 0x78, 0x79, 0x7B,
        0x7C, 0x7E, 0x7E, 0x40, 0x41, 0x42, 0x43, 0x43,
        0x44, 0x45, 0x46, 0x47, 0x47, 0x48, 0x49, 0x4A,
        0x4B, 0x4C, 0x4C, 0x4D, 0x4E, 0x4F, 0x50, 0x51,
        0x52, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59,
        0x5A, 0x5B, 0x5C, 0x5D, 0x5E, 0x5F, 0x60, 0x61,
        0x62, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6B,
        0x6C, 0x6D, 0x6E, 0x70, 0x71, 0x72, 0x74, 0x75,
        0x76, 0x78, 0x79, 0x7B, 0x7C, 0x7D, 0x7E, 0x40,
        0x41, 0x42, 0x42, 0x43, 0x44, 0x45, 0x46, 0x46,
        0x47, 0x48, 0x49, 0x4A, 0x4B, 0x4B, 0x4C, 0x4D,
        0x4E, 0x4F, 0x50, 0x51, 0x52, 0x53, 0x54, 0x55,
        0x56, 0x57, 0x58, 0x59, 0x5A, 0x5B, 0x5C, 0x5D,
        0x5E, 0x5F, 0x60, 0x61, 0x62, 0x63, 0x65, 0x66,
        0x67, 0x68, 0x69, 0x6A, 0x6C, 0x6D, 0x6E, 0x6F,
        0x71, 0x72, 0x73, 0x75, 0x76, 0x77, 0x79, 0x7A,
        0x7C, 0x7D, 0x7E, 0x7F
    };

    // Read a value from the volume table
    *registers[0] = volumeTable[std::min(*registers[0], 0x2D4U)];
    return 3;
}


// The GBA BIOS's versions of the copy, unpacking and decompression functions, which differ from the DS's in what they
// refuse to read and in the registers they leave: its THUMB functions return with r3 holding their return address

bool HleBios::gbaSourceOk(uint32_t src, uint32_t length) {
    // The BIOS only reads sources from 0x2000000 on, through their length counted as given
    if (!length) return false;
    uint32_t end = (length & 0x1FFFFFF) + src;
    return (src & 0xE000000) && (end & 0xE000000);
}

uint32_t HleBios::gbaLoad16(uint32_t address) {
    // A halfword load from an odd address comes rotated on the ARM7TDMI
    uint32_t value = dataRead<uint16_t>(address);
    return (address & 1) ? ((value >> 8) | (value << 24)) : value;
}

uint32_t HleBios::gbaLoad32(uint32_t address) {
    // A word load from an unaligned address comes rotated
    uint32_t value = dataRead<uint32_t>(address);
    int shift = (address & 3) * 8;
    return shift ? ((value >> shift) | (value << (32 - shift))) : value;
}

int HleBios::swiCpuSetGba(uint32_t **registers) {
    uint32_t src = *registers[0], dst = *registers[1], control = *registers[2], value = *registers[3];
    uint32_t length = (control & 0x1FFFFF) << 2, units = 0;
    int cost = COST_CPUSET_NONE;
    if (gbaSourceOk(src, length)) {
        if (control & BIT(26)) {
            uint32_t end = dst + length;
            cost = (control & BIT(24)) ? COST_CPUSET32_FILL : COST_CPUSET32_COPY;
            if (control & BIT(24)) {
                value = dataRead<uint32_t>(src);
                src += 4;
                for (; int32_t(dst) < int32_t(end); dst += 4, units++) dataWrite<uint32_t>(dst, value);
            }
            else {
                for (; int32_t(dst) < int32_t(end); dst += 4, src += 4, units++)
                    dataWrite<uint32_t>(dst, value = dataRead<uint32_t>(src));
            }
        }
        else {
            length >>= 1;
            cost = (control & BIT(24)) ? COST_CPUSET16_FILL : COST_CPUSET16_COPY;
            units = std::max<int32_t>(0, (int32_t(length) + 1) >> 1);
            if (control & BIT(24)) {
                value = gbaLoad16(src);
                for (uint32_t i = 0; int32_t(i) < int32_t(length); i += 2) dataWrite<uint16_t>(dst + i, value);
            }
            else {
                for (uint32_t i = 0; int32_t(i) < int32_t(length); i += 2)
                    dataWrite<uint16_t>(dst + i, value = gbaLoad16(src + i));
            }
        }
    }
    *registers[0] = src;
    *registers[1] = dst;
    *registers[3] = 0x170;
    return gbaCost(cost, units);
}

int HleBios::swiCpuFastSetGba(uint32_t **registers) {
    // Whole blocks of 8 words, so counts round up to a multiple of 8
    uint32_t src = *registers[0], dst = *registers[1], control = *registers[2];
    uint32_t length = (control & 0x1FFFFF) << 2;
    if (!gbaSourceOk(src, length)) return gbaCost(COST_FASTSET_NONE);
    uint32_t end = dst + length, last = *registers[3], blocks = 0;
    bool fill = control & BIT(24);
    if (fill) {
        uint32_t value = dataRead<uint32_t>(src);
        for (; int32_t(dst) < int32_t(end); dst += 32, blocks++)
            for (int i = 0; i < 8; i++) dataWrite<uint32_t>(dst + i * 4, value, i);
        last = value;
    }
    else {
        for (; int32_t(dst) < int32_t(end); dst += 32, src += 32, blocks++) {
            for (int i = 0; i < 8; i++) {
                uint32_t value = dataRead<uint32_t>(src + i * 4, i);
                if (i == 1) last = value;
                dataWrite<uint32_t>(dst + i * 4, value, i);
            }
        }
    }
    *registers[0] = src;
    *registers[1] = dst;
    *registers[3] = last;
    return gbaCost(fill ? COST_FASTSET_FILL : COST_FASTSET_COPY, blocks);
}

int HleBios::swiBitUnpackGba(uint32_t **registers) {
    // Units from the low bits up, with the offset added to non-zero ones, or all with bit 31 of it set
    uint32_t src = *registers[0], dst = *registers[1], info = *registers[2];
    uint32_t length = dataRead<uint16_t>(info), bytes = 0, units = 0, words = 0;
    if (!gbaSourceOk(src, length)) return gbaCost(COST_BITUNPACK);
    uint32_t srcWidth = dataRead<uint8_t>(info + 2), dstWidth = dataRead<uint8_t>(info + 3);
    uint32_t offsetWord = dataRead<uint32_t>(info + 4), offset = offsetWord & 0x7FFFFFFF;
    bool zeros = offsetWord >> 31;
    uint32_t out = 0, bits = 0;
    while (int32_t(--length) >= 0) {
        uint32_t mask = 0xFF >> (8 - srcWidth), byte = dataRead<uint8_t>(src++);
        bytes++;
        for (uint32_t shift = 0; shift < 8; shift += srcWidth, mask <<= srcWidth, units++) {
            uint32_t unit = (byte & mask) >> shift;
            if (unit || zeros) unit += offset;
            out |= unit << bits;
            bits += dstWidth;
            if (int32_t(bits) >= 32) {
                dataWrite<uint32_t>(dst, out);
                dst += 4;
                out = bits = 0;
                words++;
            }
        }
    }
    *registers[0] = src;
    *registers[1] = dst;
    *registers[3] = bits;
    return gbaCost(COST_BITUNPACK, bytes, units, words);
}

int HleBios::swiLz77Gba(uint32_t **registers) {
    // LZ77 a byte at a time (SWI 0x11)
    uint32_t src = *registers[0], dst = *registers[1], last = *registers[3];
    uint32_t flagBytes = 0, literals = 0, copies = 0, copied = 0;
    int32_t size = gbaLoad32(src) >> 8;
    src += 4;
    if (gbaSourceOk(src, size)) {
        while (size > 0) {
            uint32_t flags = dataRead<uint8_t>(src++);
            flagBytes++;
            for (int block = 8; --block >= 0 && size > 0; flags <<= 1) {
                if (!(flags & 0x80)) {
                    dataWrite<uint8_t>(dst++, dataRead<uint8_t>(src++));
                    size--;
                    literals++;
                    continue;
                }
                uint32_t first = dataRead<uint8_t>(src++);
                int32_t length = 3 + (first >> 4);
                uint32_t disp = (((first & 0xF) << 8) | dataRead<uint8_t>(src++)) + 1;
                size -= length;
                copies++;
                do dataWrite<uint8_t>(dst, dataRead<uint8_t>(dst - disp)), dst++, copied++; while (--length > 0);
                last = 0;
            }
        }
    }
    *registers[0] = src;
    *registers[1] = dst;
    *registers[3] = last;
    return gbaCost(COST_LZ77, flagBytes, literals, copies, copied);
}

int HleBios::swiLz77VramGba(uint32_t **registers) {
    // LZ77 a halfword at a time (SWI 0x12): copies read back from what's been stored, so a copy from the byte just
    // before a pending one reads what memory had there
    uint32_t src = *registers[0], dst = *registers[1], pending = 0, shift = 0;
    uint32_t flagBytes = 0, literals = 0, copies = 0, copied = 0;
    int32_t size = gbaLoad32(src) >> 8;
    src += 4;
    if (gbaSourceOk(src, size)) {
        while (size > 0) {
            uint32_t flags = dataRead<uint8_t>(src++);
            flagBytes++;
            for (int block = 8; --block >= 0 && size > 0; flags <<= 1) {
                if (!(flags & 0x80)) {
                    pending |= dataRead<uint8_t>(src++) << shift;
                    size--;
                    literals++;
                    if (!(shift ^= 8)) {
                        dataWrite<uint16_t>(dst, pending);
                        dst += 2;
                        pending = 0;
                    }
                    continue;
                }
                uint32_t first = dataRead<uint8_t>(src++);
                int32_t length = 3 + (first >> 4);
                uint32_t disp = (((first & 0xF) << 8) | dataRead<uint8_t>(src++)) + 1;
                uint32_t lane = (8 - shift) ^ ((disp & 1) << 3);
                size -= length;
                copies++;
                do {
                    lane ^= 8;
                    copied++;
                    uint32_t back = ((disp + ((8 - shift) >> 3)) >> 1) << 1;
                    uint32_t half = dataRead<uint16_t>(dst - back);
                    pending |= ((half & (0xFF << lane)) >> lane) << shift;
                    if (!(shift ^= 8)) {
                        dataWrite<uint16_t>(dst, pending);
                        dst += 2;
                        pending = 0;
                    }
                } while (--length > 0);
            }
        }
    }
    *registers[0] = src;
    *registers[1] = dst;
    *registers[3] = pending;
    return gbaCost(COST_LZ77_VRAM, flagBytes, literals, copies, copied);
}

int HleBios::swiHuffGba(uint32_t **registers) {
    // Huffman, read a word at a time most significant bit first and written a word at a time; only the source's
    // start is checked
    uint32_t src = *registers[0], dst = *registers[1], value = *registers[3];
    uint32_t steps = 0, units = 0, words = 0, srcWords = 0;
    if (src & 0xE000000) {
        uint32_t bits = dataRead<uint8_t>(src) & 0xF, perWord = (bits & 7) + 4, count = 0;
        int32_t size = dataRead<uint32_t>(src) >> 8;
        uint32_t root = src + 5, node = root;
        src = src + 4 + ((dataRead<uint8_t>(src + 4) + 1) << 1);
        value = 0;
        while (size > 0) {
            uint32_t word = gbaLoad32(src);
            src += 4;
            srcWords++;
            for (int bit = 32; --bit >= 0 && size > 0; word <<= 1) {
                uint32_t right = word >> 31, entry = dataRead<uint8_t>(node);
                steps++;
                node = ((node >> 1) << 1) + (((entry & 0x3F) + 1) << 1) + right;
                if (!((entry << right) & 0x80)) continue;
                value = (value >> bits) | (dataRead<uint8_t>(node) << (32 - bits));
                node = root;
                units++;
                if (++count == perWord) {
                    dataWrite<uint32_t>(dst, value);
                    dst += 4;
                    size -= 4;
                    count = 0;
                    words++;
                }
            }
        }
    }
    *registers[0] = src;
    *registers[1] = dst;
    *registers[3] = value;
    return gbaCost(COST_HUFF, steps, units, words, srcWords);
}

int HleBios::swiRunlenGba(uint32_t **registers) {
    // Run-length data a byte (SWI 0x14) or a halfword (SWI 0x15) at a time
    bool vram = *registers[15] &&
        core->memory.read<uint8_t>(1, *registers[15] - ((core->interpreter[1].isThumb()) ? 4 : 6)) == 0x15;
    uint32_t src = *registers[0], dst = *registers[1], pending = 0, shift = 0, literalRuns = 0, repeatRuns = 0;
    uint32_t bytes = 0;
    int32_t size = dataRead<uint32_t>(src) >> 8;
    src += 4;
    auto put = [&](uint32_t byte) {
        bytes++;
        if (!vram) {
            dataWrite<uint8_t>(dst++, byte);
            return;
        }
        pending |= byte << shift;
        if (!(shift ^= 8)) {
            dataWrite<uint16_t>(dst, pending);
            dst += 2;
            pending = 0;
        }
    };
    if (gbaSourceOk(src, size)) {
        while (size > 0) {
            uint32_t flag = dataRead<uint8_t>(src++);
            int32_t count = flag & 0x7F;
            if (!(flag & 0x80)) {
                size -= ++count;
                literalRuns++;
                do put(dataRead<uint8_t>(src++)); while (--count > 0);
            }
            else {
                count += 3;
                repeatRuns++;
                size -= count;
                uint32_t byte = dataRead<uint8_t>(src++);
                do put(byte); while (--count > 0);
            }
        }
    }
    *registers[0] = src;
    *registers[1] = dst;
    *registers[3] = 0x170;
    return gbaCost(vram ? COST_RUNLEN_VRAM : COST_RUNLEN, literalRuns, repeatRuns, bytes);
}

int HleBios::swiDiff8Gba(uint32_t **registers) {
    // 8-bit differences written a byte (SWI 0x16) or a halfword (SWI 0x17) at a time
    uint32_t swi = *registers[15] - ((core->interpreter[1].isThumb()) ? 4 : 6);
    bool vram = core->memory.read<uint8_t>(1, swi) == 0x17;
    uint32_t src = *registers[0], dst = *registers[1], units = 0;
    int32_t size = dataRead<uint32_t>(src) >> 8;
    src += 4;
    if (gbaSourceOk(src, size)) {
        units = size;
        uint32_t value = dataRead<uint8_t>(src++);
        if (!vram) {
            dataWrite<uint8_t>(dst++, value);
            while (--size > 0) {
                value += dataRead<uint8_t>(src++);
                dataWrite<uint8_t>(dst++, value);
            }
        }
        else {
            uint32_t pending = value, shift = 8;
            while (--size > 0) {
                value += dataRead<uint8_t>(src++);
                pending |= (value & 0xFF) << shift;
                if (!(shift ^= 8)) {
                    dataWrite<uint16_t>(dst, pending);
                    dst += 2;
                    pending = 0;
                }
            }
        }
    }
    *registers[0] = src;
    *registers[1] = dst;
    *registers[3] = 0x170;
    return gbaCost(vram ? COST_DIFF8_VRAM : COST_DIFF8, units);
}

int HleBios::swiDiff16Gba(uint32_t **registers) {
    // 16-bit differences; r3 is left with the last difference read
    uint32_t src = *registers[0], dst = *registers[1], units = 0;
    int32_t size = dataRead<uint32_t>(src) >> 8;
    src += 4;
    if (gbaSourceOk(src, size)) {
        units = (size + 1) >> 1;
        uint32_t value = gbaLoad16(src);
        src += 2;
        dataWrite<uint16_t>(dst, value);
        dst += 2;
        while ((size -= 2) > 0) {
            uint32_t diff = gbaLoad16(src);
            value += diff;
            *registers[3] = diff;
            src += 2;
            dataWrite<uint16_t>(dst, value);
            dst += 2;
        }
    }
    *registers[0] = src;
    *registers[1] = dst;
    return gbaCost(COST_DIFF16, units);
}

int HleBios::swiUnknown(uint32_t **registers) {
    // Handle an unknown SWI comment
    uint32_t address = *registers[15] - (core->interpreter[arm7].isThumb() ? 4 : 6);
    uint8_t comment = core->memory.read<uint8_t>(arm7, address);
    if (swiTable == swiTableGba)
        LOG_CRIT("Unknown GBA BIOS SWI: 0x%02X\n", comment);
    else
        LOG_CRIT("Unknown ARM%d BIOS SWI: 0x%02X\n", (arm7 ? 7 : 9), comment);
    return 3;
}
