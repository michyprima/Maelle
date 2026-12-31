// The Wii U's GPU in software, as far as the GPU 3D renderer uses it: it runs the shaders' own microcode and draws with
// rules meant to be the hardware's, see README.md for which of them were checked against a console and which are guesses
// Copyright 2026 michyprima
//
// The microcode's encoding is AMD's R700 one, documented in "R700-Family Instruction Set Architecture"; Cemu's source
// (MPL 2.0, src/Cafe/HW/Latte/ISA) was used to look up fields, without taking code from it

#include "latte.h"

#include <algorithm>
#include <array>
#include <cfenv>
#include <functional>
#include <cmath>
#include <atomic>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include <unistd.h>
#include <zlib.h>

#include "rules.h"

static uint8_t *base;
static Rules rules;

[[noreturn]] static void fatal(const char *format, ...) {
    va_list args;
    va_start(args, format);
    fprintf(stderr, "latte: ");
    vfprintf(stderr, format, args);
    va_end(args);
    fputc('\n', stderr);
    _exit(4);
}

// Guest memory, big-endian
static inline uint8_t *mem(uint32_t address) { return base + address; }
static inline uint32_t rd32(uint32_t a) { uint32_t v; memcpy(&v, base + a, 4); return __builtin_bswap32(v); }
static inline uint16_t rd16(uint32_t a) { uint16_t v; memcpy(&v, base + a, 2); return __builtin_bswap16(v); }
static inline void wr32(uint32_t a, uint32_t v) { v = __builtin_bswap32(v); memcpy(base + a, &v, 4); }
static inline float asFloat(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }
static inline uint32_t asBits(float f) { uint32_t v; memcpy(&v, &f, 4); return v; }
// The same from what a call was given, which can be a copy
static inline uint32_t word(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return __builtin_bswap32(v); }

// ---------------------------------------------------------------------------------------------------------------------
// Surfaces

enum Format { R8 = 0x01, R16 = 0x05, R16G16 = 0x0F, D24S8 = 0x11, RGBA8 = 0x1A, SRGB8 = 0x41A, R32F = 0x80E, R32G32F = 0x81E, RGBA32F = 0x823 };

// Where each channel is in a texel's bits, or in a block of 4x4 for the compressed formats. The upper bits of a format's number are
// its kind, how the channels' bits are read. The numbers are from Cemu's LatteReg.h
enum Kind { NORM = 0, UINT = 1, SNORM = 2, SINT = 3, SRGB = 4, FLOAT = 8 };
struct Layout { uint8_t bytes = 0, channels = 0, bits[4] = {}, shift[4] = {}, block = 1; };

static const Layout &layoutOf(uint32_t format) {
    static const std::array<Layout, 64> all = [] {
        std::array<Layout, 64> t = {};
        auto set = [&](int number, std::initializer_list<int> bits) {
            // From the lowest bits up
            Layout &l = t[number];
            int at = 0;
            for (int b : bits) {
                l.bits[l.channels] = b;
                l.shift[l.channels++] = at;
                at += b;
            }
            l.bytes = at / 8;
        };
        set(0x01, { 8 }); set(0x02, { 4, 4 }); set(0x05, { 16 }); set(0x06, { 16 }); set(0x07, { 8, 8 }); set(0x08, { 5, 6, 5 });
        set(0x0A, { 5, 5, 5, 1 }); set(0x0B, { 4, 4, 4, 4 }); set(0x0C, { 1, 5, 5, 5 }); set(0x0D, { 32 }); set(0x0E, { 32 });
        set(0x0F, { 16, 16 }); set(0x10, { 16, 16 }); set(0x11, { 24, 8 }); set(0x16, { 11, 11, 10 }); set(0x19, { 10, 10, 10, 2 });
        set(0x1A, { 8, 8, 8, 8 }); set(0x1B, { 2, 10, 10, 10 }); set(0x1C, { 32 }); set(0x1D, { 32, 32 }); set(0x1E, { 32, 32 });
        set(0x1F, { 16, 16, 16, 16 }); set(0x20, { 16, 16, 16, 16 }); set(0x22, { 32, 32, 32, 32 }); set(0x23, { 32, 32, 32, 32 });
        t[0x1C].bytes = 8;
        for (int i = 0; i < 5; i++) {
            Layout &l = t[0x31 + i];
            l.block = 4;
            l.bytes = i == 0 || i == 3 ? 8 : 16;
            l.channels = i < 3 ? 4 : i - 2;
            std::fill(l.bits, l.bits + l.channels, 8);
        }
        return t;
    }();
    // Of depths and stencils in 64 bits, textures only have the one that they ask for
    static const Layout stencils = { 8, 1, { 8 }, { 32 }, 1 };
    const uint32_t kind = format >> 8;
    const Layout &l = format == 0x11C ? stencils : all[format & 0x3F];
    if (format == 0x81) return all[1]; // NV12, whose first plane is like any of 8 bits
    if (!l.bytes || format & 0xC0 || (kind > SRGB && kind != FLOAT)) fatal("unknown surface format %X", format);
    return l;
}
static int formatBytes(uint32_t format) { return layoutOf(format).bytes; } // Of a block, for the compressed ones

// How a level of a surface is laid out, as Cemu's LatteAddrLib.cpp works it out: 2 pipes, 4 banks and 256-byte interleaving.
// What's in tiles is kept as rows here, one slice after the other, with the size it has there
struct Shape { uint32_t dim, width, height, depth, format, samples, use, mode; };
struct Place { uint32_t mode, pitch, rows, slices, alignment, pitchAlign, rowAlign, size; };

static bool isThick(uint32_t mode) { return mode == 3 || mode == 7 || mode == 11 || mode == 13 || mode == 15; } // Tiles of 4 slices
static uint32_t roundUp(uint32_t v, uint32_t to) { return (v + to - 1) / to * to; }
static uint32_t powerUp(uint32_t v) { uint32_t p = 1; while (p < v) p <<= 1; return p; }

// The sides of a level, in pixels, and its slices
static void sidesOf(const Shape &s, uint32_t level, uint32_t &width, uint32_t &height, uint32_t &depth) {
    width = std::max(s.width >> level, 1u);
    height = s.dim == 0 || s.dim == 4 ? 1 : std::max(s.height >> level, 1u);
    depth = s.dim == 2 ? std::max(s.depth >> level, 1u) : s.dim == 3 ? std::max(s.depth, 6u) : s.dim == 4 || s.dim == 5 || s.dim == 7 ? std::max(s.depth, 1u) : 1;
}

static Place layOut(const Shape &s, uint32_t level) {
    const Layout &format = layoutOf(s.format);
    const uint32_t bytes = format.bytes, samples = s.samples;
    uint32_t width, height, slices, mode = s.mode;
    sidesOf(s, level, width, height, slices);
    if (level) { // All but the first are as large as powers of 2
        width = powerUp(width);
        height = powerUp(height);
        if (s.dim != 3) slices = powerUp(slices);
    }
    width = (width + format.block - 1) / format.block;
    height = (height + format.block - 1) / format.block;

    // Thick tiles are only for colors of one sample that aren't too large
    static const uint8_t thin[] = { 0, 1, 2, 2, 4, 5, 6, 4, 8, 9, 10, 8, 12, 12, 14, 14 }, plain[] = { 0, 1, 2, 3, 4, 5, 6, 7, 4, 5, 6, 7, 12, 13, 12, 13 };
    if (mode > 15 || !mode) fatal("unknown tile mode %u", mode);
    if ((mode == 2 || mode == 3) && samples > 1) mode = 4;
    if (isThick(mode) && (samples > 1 || s.use & 4 || (bytes == 16 && mode != 3))) mode = thin[mode];
    auto aspectOf = [](uint32_t mode) { return mode == 5 || mode == 9 ? 2u : mode == 6 || mode == 10 ? 4u : 1u; };
    if (level && mode > 1) {
        // Large tiles become small ones once a level isn't as large as one of them
        mode = plain[mode];
        const uint32_t small = samples * bytes * 64 * (isThick(mode) ? 4 : 1), aspect = aspectOf(mode);
        if (mode > 3 && (powerUp(width) < std::max(256 / small, 1u) * 32 / aspect || powerUp(height) < 16 * aspect)) mode = isThick(mode) ? 3 : 2;
        if (isThick(mode) && powerUp(slices) < 4) {
            mode = thin[mode];
            if (mode > 3 && (width < std::max(32, 32 * int(256 / (8 * bytes) / 32)) * std::max(32 / (8 * bytes), 1u) || height < 16)) mode = 2;
        }
    }
    Place p = { mode, 0, 0, slices, 256, 8, 8, 0 };
    const uint32_t thickness = isThick(mode) ? 4 : 1;
    if (mode == 1) {
        p.pitchAlign = std::max(64u, 256 / bytes);
        p.rowAlign = 1;
    }
    else if (mode < 4) p.pitchAlign = std::max(8u, 256 / (8 * bytes) / samples / thickness);
    else {
        const uint32_t aspect = aspectOf(mode), across = 32 / aspect;
        p.rowAlign = 16 * aspect;
        p.pitchAlign = across * std::max(1u, 256 / (8 * bytes) / (8 * thickness) / samples);
        p.alignment = thickness > 1 ? 4 * p.rowAlign * bytes * p.pitchAlign :
            // Tiles of more than 2048 bytes are in parts, and what's as large as one of those is enough
            std::max(samples * bytes * 32 * 16, samples * bytes * p.rowAlign * p.pitchAlign) / std::max(1u, samples * bytes * 64 / 2048);
        if ((mode >= 8 && mode < 12) || mode > 13) {
            // Banks that are swapped every so often
            const uint32_t each = thickness > 1 ? 4 : samples, tile = 64 * bytes, split = std::max(1u, samples / std::max(1u, 2048 / tile));
            const uint32_t wide = std::max(128 / (8 * bytes), 1u) * 32, most = 2 * 4 * 2048 / std::max(1u, each * aspect * 2 * 8 * bytes / split);
            uint32_t swap = most >= wide ? std::max(wide, 256 * 8 * 4 / (each * tile / split)) : most;
            while (swap >= 2 * width) swap >>= 1;
            p.pitchAlign = std::max(p.pitchAlign, swap);
        }
    }
    p.pitch = roundUp(width, p.pitchAlign);
    p.rows = roundUp(height, p.rowAlign);
    if (s.dim == 3 && level) p.slices = powerUp(slices);
    p.slices = roundUp(p.slices, thickness);
    p.size = p.pitch * p.rows * p.slices * bytes * samples;
    return p;
}

// GX2Surface, at the start of GX2ColorBuffer, GX2DepthBuffer and GX2Texture
struct Surface {
    uint32_t width = 0, height = 0, format = 0, samples = 1, imageSize = 0, image = 0, use = 0, tileMode = 0, pitch = 0;
    uint32_t dim = 1, depth = 1, levels = 1, slice = 0, shown = 1; // How many slices this level has, and the bytes from one to the next. Drawing can only get to some
    bool nothing = false; // Just the border
    int face = -1; // Of a cube, whose edges are next to the other ones
    int bytes = 0, block = 1; // For the compressed formats, rows are of blocks of 4x4, and so is the pitch
    const uint8_t *copy = nullptr; // Read in place of the memory, when it's being drawn to

    // One of its levels, from one of its slices on
    void load(const uint8_t *p, uint32_t level = 0, uint32_t from = 0) {
        dim = word(p);
        width = word(p + 0x04); height = word(p + 0x08); format = word(p + 0x14); samples = 1 << word(p + 0x18);
        imageSize = word(p + 0x20); image = word(p + 0x24); use = word(p + 0x1C); tileMode = word(p + 0x30); pitch = word(p + 0x3C);
        levels = std::max(word(p + 0x10), 1u);
        bytes = formatBytes(format);
        block = layoutOf(format).block;
        depth = 1;
        const bool layers = dim >= 2 && dim != 6;
        if (!level && !layers) return;
        const Shape shape = { dim, width, height, word(p + 0x0C), format, samples, use, tileMode };
        if (level && level >= levels) fatal("level %u of a surface with %u", level, levels);
        const Place place = layOut(shape, level);
        sidesOf(shape, level, width, height, depth);
        if (level) {
            pitch = place.pitch;
            image = word(p + 0x2C) + (level > 1 ? word(p + 0x40 + (level - 1) * 4) : 0);
            if (!word(p + 0x2C)) fatal("a surface's levels aren't set");
            tileMode = place.mode;
            imageSize = place.size;
        }
        slice = pitch * place.rows * bytes * samples;
        if (from >= depth) fatal("slice %u of a surface with %u", from, depth);
        // A snapshot starts at the first visible slice, so it has fewer bytes left to copy.
        if (uint64_t(from) * slice > imageSize) fatal("slice %u starts past the end of the image", from);
        image += from * slice;
        imageSize -= from * slice;
        depth -= from;
    }
    uint8_t *at(uint32_t x, uint32_t y, uint32_t sample = 0) const {
        return base + image + ((y * pitch + x) * samples + sample) * size_t(bytes);
    }
};

static void calcSurface(uint32_t a) {
    Shape s = { rd32(a), rd32(a + 0x04), rd32(a + 0x08), rd32(a + 0x0C), rd32(a + 0x14), 1u << rd32(a + 0x18), rd32(a + 0x1C), rd32(a + 0x30) };
    Place p;
    if (s.mode == 0 && s.dim == 0 && !(s.use & 4) && s.samples == 1) s.mode = 1;
    if (s.mode == 0) {
        // The default is tiled in 2 dimensions, or in tiles of 8x8 when it's smaller than one of the large ones: fits all 275 sizes of
        // the console's. Of those with a depth, all but the ones that are drawn to have thick tiles
        s.mode = s.dim == 2 && !(s.use & 2) ? 7 : 4;
        p = layOut(s, 0);
        s.mode = p.mode;
        if (s.width < p.pitchAlign && s.height < p.rowAlign) s.mode = isThick(s.mode) ? 3 : 2;
    }
    const bool special = s.mode == 16; // Rows that are only as long as they have to be
    if (special) s.mode = 1;
    p = layOut(s, 0);
    // No more levels than it takes to get to a single pixel
    uint32_t levels = std::max(rd32(a + 0x10), 1u), most = 1;
    while (std::max({ s.width, s.height, s.dim == 2 ? s.depth : 0 }) >> most) most++;
    levels = std::min(levels, most);
    uint32_t swizzle = (rd32(a + 0x34) & 0xFF00FFFF) | (s.mode > 3 ? 0xD0000 : 0), last = s.mode, before = p.size, first = 0, sizes = 0;
    for (uint32_t i = 1; i < levels; i++) {
        const Place level = layOut(s, i);
        uint32_t pad = 0;
        if (last > 3 && level.mode <= 3) {
            // The first level with small tiles, which have no swizzle
            swizzle = (swizzle & 0xFF00FFFF) | i << 16;
            last = level.mode;
            if (i > 1) pad = swizzle & 0xFFFF;
        }
        pad += (level.alignment - before % level.alignment) % level.alignment;
        if (i == 1) first = pad + before;
        else wr32(a + 0x40 + (i - 1) * 4, sizes = pad + before + (i > 2 ? sizes : 0));
        before = level.size;
    }
    wr32(a + 0x40, first);
    wr32(a + 0x10, levels);
    wr32(a + 0x20, p.size);
    wr32(a + 0x28, levels > 1 ? before + sizes : 0);
    wr32(a + 0x30, special ? 16 : s.mode);
    wr32(a + 0x34, swizzle);
    wr32(a + 0x38, p.alignment);
    wr32(a + 0x3C, p.pitch);
    if (s.format == 0x81) {
        // NV12 has another plane of pairs with half the sides, after the first
        const uint32_t second = roundUp(p.size, p.alignment);
        wr32(a + 0x40, second);
        wr32(a + 0x20, second + p.size / 2);
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Shaders

struct AluOp {
    uint16_t op;
    bool op3, write, clamp;
    uint8_t omod, gpr, chan, only; // Only where the predicate is 0 or 1: 2 or 3
    bool stops, sets; // Whether it decides which pixels or vertices go on, and sets the predicate
    uint8_t index; bool moved; // Which register the relative ones are found by, and whether where it writes is
    struct Src { uint16_t sel; uint8_t chan; bool neg, abs, moved; } src[3];
};

struct Fetch {
    uint8_t op, texture, sampler, src, dst;
    uint8_t dstSel[4], srcSel[4];
    int8_t bias; // Of the level, in 1/16
    uint8_t whole; // A bit for each coordinate that's in texels, or slices
};

struct Export { uint8_t type, base, gpr, sel[4]; };

// Values written to memory: the 4 buffers of stream out, or the ring to the next shader. Places are in words, of a vertex or of all
// that a geometry shader gives
struct MemoryWrite {
    enum { RING = 4, SHARED = 5 }; // The last is the buffer that any shader can write to, at places that all of them share
    uint8_t to, gpr, index, mask;
    bool indexed;
    uint16_t base, most, step; // An index counts steps of so many words
};

// Values read from a buffer, by fetch shaders and others
struct VertexFetch {
    uint8_t op, index, buffer, src, srcSel; // What starts it: 0 is a vertex and 1 an instance, which count from the draw's first, and 2 is as it is
    uint8_t to, dstSel[4]; // A register, or the semantic of one
    uint8_t format, kind, swap;
    bool isSigned, noStride;
    uint16_t offset;
};

struct Clause {
    enum Kind { ALU, TEX, VERTEX, EXPORT, FETCH_SHADER, MEMORY, EMIT, CUT, EMIT_CUT, FLOW } kind;
    int flow = 0; // Which instruction decides what's run next, or the type of ALU clause
    int to = 0, pops = 0; // Where it goes, as one of the program's clauses, and how much it takes off the stack
    int rounds = 0; // Which constant says how often a loop runs
    struct Group { std::vector<AluOp> ops; uint32_t literal[4]; };
    std::vector<Group> groups;
    std::vector<Fetch> fetches;
    std::vector<VertexFetch> values;
    std::vector<Export> exports;
    std::vector<MemoryWrite> writes;
    struct { int block, first, count; } locks[2]; // The parts of uniform blocks an ALU clause can read, in vectors
};

struct Program {
    std::vector<Clause> clauses;
    int gprs = 0;
    bool kills = false, depth = false; // Whether it drops pixels or gives their depth
    uint32_t textures = 0; // A bit for each one it reads
    bool constants = false, blocks = false; // Whether it reads the register file's constants, or uniform blocks
    bool shares = false; // Whether it writes to the buffer for exports
    bool flows = false; // Whether it has loops or parts that only some run
    int stack = 0; // How many entries it says that it needs
    bool together = false; // Whether what it does is up to the pixels that run together
};

enum { ADD = 0, MUL = 1, MUL_IEEE = 2, MAX = 3, MIN = 4, MAX_DX10 = 5, MIN_DX10 = 6, SETE = 8, SETGT = 9, SETGE = 10,
    SETNE = 11, FRACT = 0x10, TRUNC = 0x11, RNDNE = 0x13, FLOOR = 0x14, MOV = 0x19, NOP = 0x1A, KILLE = 0x2C,
    KILLGT = 0x2D, KILLGE = 0x2E, KILLNE = 0x2F, EXP_IEEE = 0x61, LOG_CLAMPED = 0x62, LOG_IEEE = 0x63, RECIP_FF = 0x65,
    RECIP_IEEE = 0x66, SQRT_IEEE = 0x6A, INT_TO_FLT = 0x6C, UINT_TO_FLT = 0x6D,
    MULADD = 0x10, MULADD_IEEE = 0x14, CNDE = 0x18, CNDGT = 0x19, CNDGE = 0x1A, CNDE_INT = 0x1C, CNDGT_INT = 0x1D, CNDGE_INT = 0x1E,
    // On whole numbers, and floats that give 0 or all bits
    PRED_SETE = 0x20, PRED_SETNE = 0x23, PRED_SETE_INT = 0x42, PRED_SETGT_INT = 0x43, PRED_SETGE_INT = 0x44, PRED_SETNE_INT = 0x45, // Set the predicate, which others can depend on
    MOVA_FLOOR = 0x16, MOVA_INT = 0x18, // To the registers that others are found by
    KILLE_INT = 0x46, KILLNE_INT = 0x49,
    CUBE = 0x52, // Which face of a cube something is in the direction of, by all 4 at once
    SETE_DX10 = 0x0C, SETGT_DX10 = 0x0D, SETGE_DX10 = 0x0E, SETNE_DX10 = 0x0F, AND_INT = 0x30, OR_INT = 0x31, XOR_INT = 0x32, NOT_INT = 0x33,
    ADD_INT = 0x34, SUB_INT = 0x35, MAX_INT = 0x36, MIN_INT = 0x37, MAX_UINT = 0x38, MIN_UINT = 0x39, SETE_INT = 0x3A, SETGT_INT = 0x3B,
    SETGE_INT = 0x3C, SETNE_INT = 0x3D, SETGT_UINT = 0x3E, SETGE_UINT = 0x3F, FLT_TO_INT = 0x6B, ASHR_INT = 0x70, LSHR_INT = 0x71, LSHL_INT = 0x72,
    MULLO_INT = 0x73, MULLO_UINT = 0x75 };

// Reading textures, where the lowest bits are how the level is found: from the pixels, given, moved by what's given, or the first one
enum { GET_LEVEL = 0x06, SAMPLE = 0x10, SAMPLE_L = 0x11, SAMPLE_LB = 0x12, SAMPLE_LZ = 0x13, SAMPLE_C = 0x18, SAMPLE_C_LZ = 0x1B };

static bool transOnly(int op) { return op >= 0x60 && op < 0x80; }
static bool predicates(int op) { return (op >= PRED_SETE && op <= PRED_SETNE) || (op >= PRED_SETE_INT && op <= PRED_SETNE_INT); }

// What decides which instructions run. The names and numbers are AMD's, from its R700 documents
enum { LOOP_START = 4, LOOP_END = 5, LOOP_START_DX10 = 6, LOOP_START_NO_AL = 7, LOOP_CONTINUE = 8, LOOP_BREAK = 9, JUMP = 10, PUSH = 11, PUSH_ELSE = 12, ELSE = 13,
    POP = 14, ALU_PLAIN = 0x48, ALU_PUSH_BEFORE = 0x49, ALU_POP_AFTER = 0x4A, ALU_POP2_AFTER = 0x4B, ALU_CONTINUE = 0x4D, ALU_BREAK = 0x4E, ALU_ELSE_AFTER = 0x4F };

// Registers past the ones a shader says it has: writing one does nothing, and reading one gives the first. The last 4 are apart
static void limitRegisters(Program &program) {
    auto past = [&](int gpr) { return gpr >= program.gprs && gpr < 124; };
    auto read = [&](auto &gpr) { if (past(gpr)) gpr = 0; };
    for (Clause &clause : program.clauses) {
        for (auto &group : clause.groups) for (AluOp &op : group.ops) {
            for (auto &source : op.src) read(source.sel);
            if (past(op.gpr)) op.write = false;
        }
        for (Fetch &f : clause.fetches) { read(f.src); if (past(f.dst)) std::fill(f.dstSel, f.dstSel + 4, 7); }
        for (VertexFetch &f : clause.values) { read(f.src); if (past(f.to)) std::fill(f.dstSel, f.dstSel + 4, 7); }
        for (Export &e : clause.exports) read(e.gpr);
        for (MemoryWrite &w : clause.writes) { read(w.gpr); read(w.index); }
    }
}

static std::shared_ptr<Program> decode(uint32_t address, uint32_t size, uint32_t resources) {
    // The program is stored in the GPU's own order, little-endian
    std::vector<uint32_t> code(size / 4);
    memcpy(code.data(), mem(address), size / 4 * 4);
    auto program = std::make_shared<Program>();
    program->gprs = std::max<int>(resources & 0xFF, 1);
    program->stack = (resources >> 8) & 0xFF;
    std::vector<int> clauseAt; // Which clause each instruction of the flow is, for the ones that go to them
    for (size_t cf = 0; ; cf++) {
        if (cf * 2 + 1 >= code.size()) fatal("a shader runs past its end");
        clauseAt.push_back(program->clauses.size());
        uint32_t w0 = code[cf * 2], w1 = code[cf * 2 + 1], inst = (w1 >> 23) & 0x7F;
        Clause clause;
        if (inst >= 0x40) {
            clause.kind = Clause::ALU;
            clause.flow = 0x40 | ((w1 >> 26) & 0xF);
            if (clause.flow < ALU_PLAIN || clause.flow == 0x4C) fatal("unknown ALU clause type %X", (w1 >> 26) & 0xF);
            program->flows |= clause.flow != ALU_PLAIN;
            const uint32_t locks[2][3] = { { w0 >> 30, (w0 >> 22) & 15, (w1 >> 2) & 0xFF }, { w1 & 3, (w0 >> 26) & 15, (w1 >> 10) & 0xFF } };
            for (int i = 0; i < 2; i++) {
                if (locks[i][0] == 3) fatal("uniform blocks by a loop's index aren't simulated");
                clause.locks[i] = { int(locks[i][1]), int(locks[i][2] * 16), int(locks[i][0] * 16) };
                program->blocks |= locks[i][0] != 0;
            }
            uint32_t at = (w0 & 0x3FFFFF) * 2, end = at + (((w1 >> 18) & 0x7F) + 1) * 2;
            while (at < end) {
                Clause::Group group = {};
                group.ops.reserve(5);
                AluOp::Src *reads[3][4][13] = {};
                int literals = 0, taken = 0;
                for (bool last = false; !last; at += 2) {
                    if (at + 1 >= code.size() || group.ops.size() == 5) fatal("bad ALU group");
                    uint32_t a = code[at], b = code[at + 1];
                    last = a >> 31;
                    AluOp op = {};
                    op.op3 = ((b >> 13) & 0x1F) >= 8;
                    op.op = op.op3 ? ((b >> 13) & 0x1F) : ((b >> 7) & 0x7FF);
                    op.src[0] = { uint16_t(a & 0x1FF), uint8_t((a >> 10) & 3), bool((a >> 12) & 1), false };
                    op.src[1] = { uint16_t((a >> 13) & 0x1FF), uint8_t((a >> 23) & 3), bool((a >> 25) & 1), false };
                    for (int k = 0; k < 2; k++) op.src[k].moved = (a >> (k ? 22 : 9)) & 1;
                    op.index = (a >> 26) & 7;
                    op.moved = (b >> 28) & 1;
                    op.only = (a >> 29) & 3;
                    if (op.only == 1) fatal("unknown predicate");
                    if (op.op3) {
                        op.src[2] = { uint16_t(b & 0x1FF), uint8_t((b >> 10) & 3), bool((b >> 12) & 1), false, bool((b >> 9) & 1) };
                        op.write = true;
                    }
                    else {
                        op.src[0].abs = b & 1;
                        op.src[1].abs = (b >> 1) & 1;
                        op.write = (b >> 4) & 1;
                        op.omod = (b >> 5) & 3;
                        op.stops = (b >> 2) & 1;
                        op.sets = (b >> 3) & 1;
                        if ((op.stops || op.sets) && !predicates(op.op)) fatal("instruction %X sets a predicate", op.op);
                        program->flows |= op.stops;
                        const bool kills = (op.op >= KILLE && op.op <= KILLNE) || (op.op >= KILLE_INT && op.op <= KILLNE_INT);
                        program->kills |= kills;
                        if (op.only && (kills || op.op == CUBE || predicates(op.op))) fatal("instruction %X with a predicate isn't simulated", op.op);
                    }
                    op.gpr = (b >> 21) & 0x7F;
                    op.chan = (b >> 29) & 3;
                    op.clamp = b >> 31;
                    int sources = op.op3 ? 3 : 2;
                    for (int s = 0; s < sources; s++) {
                        if (op.src[s].sel == 253) literals = std::max(literals, op.src[s].chan + 1);
                        if (op.src[s].sel >= 256) program->constants = true;
                    }
                    if (op.op3 && op.omod) fatal("output modifiers on 3 operands");
                    group.ops.push_back(op);
                    // Instructions read registers in three turns, each with one register for each channel. When two want another one the
                    // last gets its own, for both: that's how GX2's fetch shader for quads gives the fourth vertex's number for the first too
                    if ((!op.op3 && transOnly(op.op)) || (taken >> op.chan) & 1) continue;
                    taken |= 1 << op.chan;
                    static const uint8_t turns[8][3] = { { 0, 1, 2 }, { 0, 2, 1 }, { 1, 2, 0 }, { 1, 0, 2 }, { 2, 0, 1 }, { 2, 1, 0 } };
                    const bool one = !op.op3 && ((op.op >= FRACT && op.op <= NOP) || op.op == NOT_INT); // The second isn't read then
                    for (int s = 0; s < (one ? 1 : sources); s++) {
                        const AluOp::Src &from = op.src[s];
                        if (from.sel >= 128) continue;
                        auto &read = reads[turns[(b >> 18) & 7][s]][from.chan];
                        for (AluOp::Src *other : read) if (other) other->sel = from.sel;
                        *std::find(read, read + 12, nullptr) = &group.ops.back().src[s];
                    }
                }
                // Literals follow the group in pairs
                for (int l = 0; l < (literals + 1) / 2 * 2; l++) group.literal[l] = code.at(at + l);
                at += (literals + 1) / 2 * 2;
                for (const Clause::Group &one : clause.groups) for (const AluOp &op : one.ops)
                    if (op.stops) fatal("instructions after one that stops others, in the same clause, aren't simulated");
                clause.groups.push_back(group);
            }
        }
        else if (inst == 0x01) {
            clause.kind = Clause::TEX;
            uint32_t count = (((w1 >> 10) & 7) | ((w1 >> 16) & 8)) + 1, at = w0 * 2;
            for (uint32_t i = 0; i < count; i++, at += 4) {
                uint32_t a = code.at(at), b = code.at(at + 1), c = code.at(at + 2);
                Fetch f = {};
                f.op = a & 0x1F;
                if (f.op != GET_LEVEL && ((f.op & ~8) < SAMPLE || (f.op & ~8) > SAMPLE_LZ)) fatal("unknown texture instruction %X", f.op);
                f.whole = ~b >> 28;
                f.bias = int8_t(b >> 20) >> 1;
                if (f.whole & ~4) fatal("texture coordinates in texels aren't simulated");
                if (c & 0x7FFF) fatal("texture offsets aren't simulated");
                f.texture = (a >> 8) & 0xFF;
                f.src = (a >> 16) & 0x7F;
                f.dst = b & 0x7F;
                f.sampler = (c >> 15) & 0x1F;
                for (int k = 0; k < 4; k++) {
                    f.dstSel[k] = (b >> (9 + k * 3)) & 7;
                    f.srcSel[k] = (c >> (20 + k * 3)) & 7;
                }
                clause.fetches.push_back(f);
                program->textures |= 1 << f.texture;
            }
        }
        else if (inst == 0x02 || inst == 0x03) {
            clause.kind = Clause::VERTEX;
            uint32_t count = (((w1 >> 10) & 7) | ((w1 >> 16) & 8)) + 1, at = w0 * 2;
            for (uint32_t i = 0; i < count; i++, at += 4) {
                const uint32_t a = code.at(at), b = code.at(at + 1), c = code.at(at + 2);
                VertexFetch f = {};
                f.op = a & 0x1F;
                if (f.op > 1) fatal("unknown vertex instruction %X", f.op);
                f.index = (a >> 5) & 3;
                f.buffer = a >> 8;
                f.src = (a >> 16) & 0x7F;
                f.srcSel = (a >> 24) & 3;
                f.to = f.op ? b & 0xFF : b & 0x7F;
                for (int k = 0; k < 4; k++) f.dstSel[k] = (b >> (9 + k * 3)) & 7;
                if (((a >> 23) & 1) || (!f.op && ((b >> 7) & 1))) fatal("relative registers aren't simulated");
                if ((b >> 21) & 1) fatal("a buffer's own format isn't simulated");
                f.format = (b >> 22) & 0x3F;
                f.kind = (b >> 28) & 3;
                f.isSigned = (b >> 30) & 1;
                if (b >> 31) fatal("signed values without a 0 aren't simulated");
                f.offset = c & 0xFFFF;
                f.swap = (c >> 16) & 3;
                f.noStride = (c >> 18) & 1;
                clause.values.push_back(f);
            }
        }
        else if (inst == 0x13) clause.kind = Clause::FETCH_SHADER;
        else if (inst == 0x27 || inst == 0x28) {
            clause.kind = Clause::EXPORT;
            uint32_t burst = ((w1 >> 17) & 0xF) + 1;
            for (uint32_t i = 0; i < burst; i++) {
                Export e = {};
                e.type = (w0 >> 13) & 3;
                e.base = (w0 & 0x1FFF) + i;
                e.gpr = ((w0 >> 15) & 0x7F) + i;
                for (int k = 0; k < 4; k++) e.sel[k] = (w1 >> (k * 3)) & 7;
                if (e.type == 0 && e.base == 61) program->depth = true;
                clause.exports.push_back(e);
            }
        }
        else if ((inst >= 0x20 && inst < 0x24) || inst == 0x26 || inst == 0x3A) {
            clause.kind = Clause::MEMORY;
            const uint32_t burst = ((w1 >> 17) & 0xF) + 1, type = (w0 >> 13) & 3;
            if (type > 1 || ((w0 >> 22) & 1)) fatal("unknown memory write of type %u", type);
            for (uint32_t i = 0; i < burst; i++) {
                MemoryWrite write = {};
                write.to = inst == 0x26 ? int(MemoryWrite::RING) : inst == 0x3A ? int(MemoryWrite::SHARED) : inst & 3;
                write.gpr = ((w0 >> 15) & 0x7F) + i;
                program->shares |= write.to == MemoryWrite::SHARED;
                write.indexed = type;
                write.index = (w0 >> 23) & 0x7F;
                write.base = (w0 & 0x1FFF) + i * ((w0 >> 30) + 1);
                write.most = w1 & 0xFFF;
                write.step = inst == 0x3A ? 1 : (w0 >> 30) + 1; // What's shared is counted in words, however many are written
                write.mask = (w1 >> 12) & 15;
                clause.writes.push_back(write);
            }
        }
        else if (inst >= 21 && inst <= 23) clause.kind = inst == 21 ? Clause::EMIT : inst == 22 ? Clause::EMIT_CUT : Clause::CUT;
        else if (inst >= LOOP_START && inst <= POP) {
            clause.kind = Clause::FLOW;
            clause.flow = inst;
            clause.to = w0 & 0x3FFFFF;
            clause.pops = w1 & 7;
            clause.rounds = (w1 >> 3) & 31;
            if ((w1 >> 8) & 3) fatal("flow that depends on a constant isn't simulated");
            if (inst == PUSH || inst == PUSH_ELSE) fatal("control flow instruction %X isn't simulated", inst);
            program->flows = true;
        }
        else if (inst != 0 && inst != 0x14) fatal("unknown control flow instruction %X", inst);
        if (inst != 0 && inst != 0x14) program->clauses.push_back(clause);
        if (inst < 0x40 && (((w1 >> 21) & 1) || inst == 0x14)) break; // Or a return
    }
    clauseAt.push_back(program->clauses.size());
    for (Clause &clause : program->clauses) if (clause.kind == Clause::FLOW) clause.to = clause.to < int(clauseAt.size()) ? clauseAt[clause.to] : program->clauses.size();
    for (size_t i = 0; i < program->clauses.size(); i++) {
        const Clause &clause = program->clauses[i];
        program->together |= clause.kind == Clause::ALU ? clause.flow == ALU_CONTINUE : clause.kind == Clause::FLOW && clause.flow == POP && clause.to != int(i) + 1;
    }
    if (resources) limitRegisters(*program); // Fetch shaders have the registers of what calls them
    return program;
}

// ---------------------------------------------------------------------------------------------------------------------
// State

struct Texture {
    Surface surface; // The largest level that's read
    std::shared_ptr<Surface> whole; // The largest one there is, if that's another. It's what's read without a filter for levels
    std::shared_ptr<std::vector<Surface>> levels; // All of them, if there's more than one
    uint8_t sel[4] = { 0, 1, 2, 3 };
    uint32_t first = 0; // Slice that's shown
    bool valid = false;

    void load(const uint8_t *p) {
        // The levels and slices that it's set to show. The console doesn't look at slices for depth, a guess
        const uint32_t level = word(p + 0x74), count = std::max(word(p + 0x78), 1u), dim = word(p), slices = word(p + 0x80);
        const uint32_t from = dim == 5 || dim == 4 || dim == 7 ? word(p + 0x7C) : 0;
        surface.load(p, level, from);
        first = from;
        whole = nullptr;
        if (level) {
            whole = std::make_shared<Surface>();
            whole->load(p, 0, from);
        }
        const bool part = dim == 4 || dim == 5 || dim == 7;
        if (part) surface.depth = std::min(surface.depth, std::max(slices, 1u));
        if (part && whole) whole->depth = std::min(whole->depth, std::max(slices, 1u));
        levels = nullptr;
        if (count > 1 && surface.levels > level + 1) {
            levels = std::make_shared<std::vector<Surface>>(1, surface);
            for (uint32_t i = 1; i < count && level + i < surface.levels; i++) {
                levels->emplace_back();
                levels->back().load(p, level + i, from);
                if (part) levels->back().depth = std::min(levels->back().depth, std::max(slices, 1u));
            }
        }
        const uint32_t map = word(p + 0x84);
        for (int k = 0; k < 4; k++) sel[k] = (map >> (24 - k * 8)) & 7;
        valid = true;
    }
};

struct Sampler {
    uint32_t words[3] = {};
    float color[4] = {}; // Of the border, if it has one of its own
    int clamp(int axis) const { return (words[0] >> (axis * 3)) & 7; }
    int filter() const { return (words[0] >> 9) & 7; }
    int minFilter() const { return (words[0] >> 12) & 7; }
    // How much anisotropic filters take the shorter side to be longer by, in 1/64 of a level
    int widened() const { return (words[2] >> 20 & 0x3F) * 2; }
    // The part of the second of two levels or slices in 1/64, where the nearest one can be read alone when it's close. Fits all that
    // the console gives with all of these modes
    static int closer(int part, int mode) { return mode ? std::min(std::max(int(rint(32 + (part - 32) * 8.0 / (8 - mode))), 0), 64) : part; }
    int closerLevel(int part) const { return closer(part, words[2] >> 15 & 7); }
    int closerSlice(int part) const { return closer(part, (words[2] >> 18 & 3) * 2); }
    int ratio() const { return (words[0] >> 19) & 7; } // Of an anisotropic filter, as a power of 2
    int across() const { return (words[0] >> 15) & 3; } // Slices of a depth: 2 is linear
    int levels() const { return (words[0] >> 17) & 3; } // 0 is just the first, 1 the nearest and 2 linear
    double least() const { return (words[1] & 0x3FF) / 64.0; }
    double most() const { return ((words[1] >> 10) & 0x3FF) / 64.0; }
    double bias() const { return (int32_t(words[1]) >> 20) / 64.0; }
    int border() const { return (words[0] >> 22) & 3; }
    int compare() const { return (words[0] >> 26) & 7; }
    bool truncates() const { return (words[2] >> 28) & 1; }
};

// What the shaders of one kind have
struct Stage {
    Texture textures[16];
    Sampler samplers[18];
    float constants[256][4] = {};
    struct { uint32_t size, address; } blocks[16] = {};
    uint32_t loops[32] = {}; // How often loops run at most in the low 12 bits, by the constant that each has
};

// A shader as GX2 describes it, taken when it's set: its code is only read when it's drawn with
template <int SIZE> struct Shader {
    uint8_t bytes[SIZE] = {};
    bool set = false;
    void load(const uint8_t *p) { memcpy(bytes, p, SIZE); set = true; }
    uint32_t operator[](uint32_t at) const { return word(bytes + at); }
};

struct State {
    Surface color[2], depth;
    Stage vertex, pixel, geometry;
    struct { uint32_t program = 0, size = 0, divisors[2] = {}, registers = 0; } fetchShader; // Its own registers, that come before the others
    Shader<0x134> vertexShader; // GX2VertexShader and GX2PixelShader, with the registers they set first
    Shader<0xE8> pixelShader;
    Shader<0xC0> geometryShader; // GX2GeometryShader
    uint32_t shaderMode = 0; // 1 for uniform blocks instead of the register file, 2 for that and geometry shaders, 3 for compute shaders
    struct { uint32_t resources = 0, size = 0, program = 0; } compute;
    struct { uint32_t address, size; } rings[2] = {}, exports = {}; // What geometry shaders read, and what they write, and what any can write to
    struct { uint32_t address, size, at, last, rectangles; bool drawn; } streams[4] = {}; // Buffers for stream out, how far each was filled, and that as it's saved,
    // which a place that's set only is once something's drawn
    struct { uint32_t size, stride, address; } buffers[16] = {};
    uint32_t regs[0x400] = {}; // The registers that gx2.cpp sets, from 0xA000 on; what's below is what they mean
    uint32_t shadow = 0; // Where the GPU keeps a copy of them, in the context's memory
    float viewport[6] = {}; // Scale and offset of x, y and z
    float zMin = 0, zMax = 1;
    int scissor[4] = { 0, 0, 8192, 8192 };
    bool ownPlaces = false; // Whether vertices are where the shader says in pixels, without a view
    bool zClip = true, halfZ = false; // Whether depths are clipped, and to 0 to W instead of -W to W
    float guard[2] = { 1, 1 }; // How far past the view across and down things get before they're clipped, in halves of it
    float lineWidth = 1, pointSize[2] = { 1, 1 }, pointLimits[2] = { 1, 1 };
    uint32_t restart = ~0u; // The index that starts a primitive over
    bool alphaTest = false;
    int alphaFunc = 0;
    float alphaRef = 0;
    struct Blend { int src, dst, op; bool separate; int srcA, dstA, opA; } blend[2] = {};
    float blendColor[4] = {};
    int blendEnable = 0;
    bool colorWrite = true;
    int logicOp = 0xCC; // A bit for each combination of the source's and the target's
    bool zTest = false, zWrite = false, stencilTest = false, backStencil = false;
    int zFunc = 7;
    struct Stencil { int func = 7, pass = 0, zFail = 0, fail = 0; uint8_t mask = 0xFF, write = 0xFF, ref = 0; } stencils[2]; // Front and back
    uint32_t channels[2] = { 15, 15 };
    uint32_t sampleMask = ~0u, alphaToMask = 0xAA00;
    // Which side is the front, what's dropped, and as what each is drawn, if not whole
    bool frontClockwise = false, cull[2] = {}, modes = false;
    int mode[2] = { 2, 2 };
    bool offsets[2] = {}, offsetOthers = false; // Which sides' depths move, and whether points' and lines' do
    float offset[2][2] = {}, offsetLimit = 0; // Slopes' factor and a constant for each
};

static std::unordered_map<uint32_t, State> contexts;
static State unbound, *cur = &unbound;
static uint64_t submitted = 1;
static std::atomic<bool> bordersRead; // Whether draws that the GPU may not have got to yet use borders' own colors
static uint32_t drawCount;

// Tracing: LATTE_PIXEL=x,y prints everything that happens to a pixel, of targets LATTE_WIDTH wide if it's set
static int traceX = -1, traceY = -1;
static uint32_t traceWidth;

// Compiled programs by address, checked against the code each time a shader's set
struct CachedProgram { std::vector<uint8_t> code; uint32_t resources; std::shared_ptr<Program> program; };
static std::unordered_map<uint32_t, CachedProgram> programs;
static std::shared_ptr<Program> getProgram(uint32_t address, uint32_t size, uint32_t resources) {
    CachedProgram &cached = programs[address];
    if (cached.code.size() != size || cached.resources != (resources & 0xFF) || memcmp(cached.code.data(), mem(address), size)) {
        cached.resources = resources & 0xFF;
        cached.code.assign(mem(address), mem(address) + size);
        cached.program = decode(address, size, resources);
    }
    return cached.program;
}

// ---------------------------------------------------------------------------------------------------------------------
// Running shaders, a batch of pixels or vertices at a time

static const int LANES = 64;
typedef uint32_t Lanes[LANES];

struct Machine {
    alignas(64) uint32_t r[128][4][LANES];
    uint32_t pv[4][LANES], ps[LANES];
    uint32_t outColor[2][4][LANES], outDepth[4][LANES], outPosition[4][LANES], outMisc[4][LANES], outParam[16][4][LANES];
    bool dead[LANES], predicate[LANES];
    bool predicated = false, left = false; // Whether this shader has set the predicates, and whether any has
    bool active[LANES]; // Which ones run, in programs where not all do
    bool passes[LANES]; // Which ones go on after a predicate that stops the others
    int32_t address[5][LANES], next[4][LANES]; // What relative registers are found by, and what they'll be after this group. The last is the loop's
    int registers = 0, moves = 0;
    bool blocks = false; // Whether there are 2x2 pixels after each other
    struct Memory *memory = nullptr;
    struct Shared *shared = nullptr;
    size_t by = 0; // The first lane's number, of all that a draw runs
    const uint8_t *cover = nullptr; // Which of the pixels in 2x2 are the triangle's
    bool grouped = false; // Whether the lanes are the pixels that a console runs together
};

// A draw's writes to the buffer for exports. Which one's last to the same place is up to when the GPU's units get to it
struct Shared {
    uint32_t address, size;
    struct Given { uint32_t value; size_t by; };
    std::unordered_map<uint32_t, Given> given;
    std::mutex lock; // Pixels are done by a few threads
    size_t count = 0;
    void start(Machine &m) { std::lock_guard<std::mutex> guard(lock); m.by = count; count += LANES; }
    void write(uint32_t at, uint32_t value, size_t by) { // Only what one of them writes is in order
        if (at >= size / 4) fatal("a shader writes word %u of %u of the export buffer", at, size / 4);
        std::lock_guard<std::mutex> guard(lock);
        const auto put = given.emplace(at, Given{ value, by });
        if (!put.second && put.first->second.by != by && put.first->second.value != value) fatal("a draw writes different things to word %u of the export buffer", at);
        put.first->second = { value, by };
        memcpy(mem(address + at * 4), &value, 4); // Little-endian
    }
};

// What shaders write to memory, apart from it until it's known where that goes
struct Memory {
    uint32_t size[5] = {}; // Of each lane's part, in words
    std::vector<uint32_t> words[5];
    std::vector<uint8_t> given[5];
    std::vector<Clause::Kind> events[LANES]; // The vertices a geometry shader gives, and where its strips end
    const std::vector<uint32_t> *ring = nullptr; // What can be read back
    void start(int lanes) {
        for (auto &e : events) e.clear();
        for (int i = 0; i < 5; i++) {
            words[i].assign(size_t(lanes) * size[i], 0);
            given[i].assign(size_t(lanes) * size[i], 0);
        }
    }
};

static void sampleTexture(const Stage &stage, const Fetch &f, Machine &m, int n);

static inline uint32_t flush(uint32_t v) { return (v & 0x7F800000) ? v : (v & 0x80000000); }

struct Locked { uint32_t v[2][32][4]; }; // The uniform blocks' values that a clause can read

static void runAlu(const Clause::Group &group, const float (*constants)[4], const Locked &locked, Machine &m, int n) {
    // Every instruction reads its sources before any writes
    alignas(64) uint32_t out[5][LANES];
    bool taken[4] = {};
    int slot[5];
    int faces = 0;
    alignas(64) uint32_t direction[3][LANES];
    for (size_t i = 0; i < group.ops.size(); i++) {
        const AluOp &op = group.ops[i];
        alignas(64) uint32_t src[3][LANES];
        int sources = op.op3 ? 3 : 2;
        for (int s = 0; s < sources; s++) {
            const AluOp::Src &in = op.src[s];
            uint32_t *to = src[s];
            if (in.moved) {
                // Found by one of the address registers, each for its own
                if (op.index > 4 || (in.sel >= 128 && in.sel < 256)) fatal("source %u by index %u isn't simulated", in.sel, op.index);
                for (int l = 0; l < n; l++) {
                    // Past the ones there are it's the first register, and 0 for the uniform ones
                    const int at = in.sel + m.address[op.index][l];
                    if (in.sel >= 256) to[l] = at < 256 || at >= 512 ? 0 : asBits(constants[at - 256][in.chan]);
                    else to[l] = m.r[at < 0 || at >= m.registers ? 0 : at][in.chan][l];
                }
            }
            else if (in.sel < 128) memcpy(to, m.r[in.sel][in.chan], n * 4);
            else {
                uint32_t v = 0;
                if (in.sel >= 256) v = asBits(constants[in.sel - 256][in.chan]);
                else if (in.sel < 192) v = locked.v[(in.sel >> 5) & 1][in.sel & 31][in.chan];
                else if (in.sel == 248) v = 0;
                else if (in.sel == 249) v = asBits(1.0f);
                else if (in.sel == 250) v = 1;
                else if (in.sel == 251) v = ~0u;
                else if (in.sel == 252) v = asBits(0.5f);
                else if (in.sel == 253) v = group.literal[in.chan];
                else if (in.sel == 254) { memcpy(to, m.pv[in.chan], n * 4); goto modifiers; }
                else if (in.sel == 255) { memcpy(to, m.ps, n * 4); goto modifiers; }
                else fatal("unknown ALU source %u", in.sel);
                for (int l = 0; l < n; l++) to[l] = v;
            }
        modifiers:
            if (in.abs) for (int l = 0; l < n; l++) to[l] &= 0x7FFFFFFF;
            if (in.neg) for (int l = 0; l < n; l++) to[l] ^= 0x80000000;
        }
        // A vector instruction goes in its channel's slot, and one more in the transcendental one
        if ((!op.op3 && transOnly(op.op)) || taken[op.chan]) slot[i] = 4;
        else { slot[i] = op.chan; taken[op.chan] = true; }

        uint32_t *o = out[i];
        const float *a = (const float*)src[0], *b = (const float*)src[1], *c = (const float*)src[2];
        float *f = (float*)o;
        const uint32_t *ai = src[0], *bi = src[1], *ci = src[2];
#define EACH(expression) for (int l = 0; l < n; l++) f[l] = (expression)
#define WHOLE(expression) for (int l = 0; l < n; l++) o[l] = uint32_t(expression)
        if (op.op3) switch (op.op) {
            case MULADD: case MULADD_IEEE:
                for (int l = 0; l < n; l++) f[l] = rules.mulAdd(a[l], b[l], c[l], op.op == MULADD);
                break;
            case CNDE: EACH(a[l] == 0 ? b[l] : c[l]); break;
            case CNDGT: EACH(a[l] > 0 ? b[l] : c[l]); break;
            case CNDGE: EACH(a[l] >= 0 ? b[l] : c[l]); break;
            case CNDE_INT: WHOLE(!ai[l] ? bi[l] : ci[l]); break;
            case CNDGT_INT: WHOLE(int32_t(ai[l]) > 0 ? bi[l] : ci[l]); break;
            case CNDGE_INT: WHOLE(int32_t(ai[l]) >= 0 ? bi[l] : ci[l]); break;
            default: fatal("unknown 3 operand instruction %X", op.op);
        }
        else switch (op.op) {
            case ADD: EACH(a[l] + b[l]); break;
            case MUL: EACH((a[l] == 0 || b[l] == 0) ? 0.0f : a[l] * b[l]); break;
            case MUL_IEEE: EACH(a[l] * b[l]); break;
            case MAX: case MAX_DX10: EACH(a[l] >= b[l] ? a[l] : b[l]); break;
            case MIN: case MIN_DX10: EACH(a[l] < b[l] ? a[l] : b[l]); break;
            case SETE: EACH(a[l] == b[l] ? 1.0f : 0.0f); break;
            case SETGT: EACH(a[l] > b[l] ? 1.0f : 0.0f); break;
            case SETGE: EACH(a[l] >= b[l] ? 1.0f : 0.0f); break;
            case SETNE: EACH(a[l] != b[l] ? 1.0f : 0.0f); break;
            case FRACT: EACH(a[l] - floorf(a[l])); break;
            case TRUNC: EACH(truncf(a[l])); break;
            case RNDNE: EACH(nearbyintf(a[l])); break;
            case FLOOR: EACH(floorf(a[l])); break;
            case MOV: memcpy(o, src[0], n * 4); break;
            case NOP: memset(o, 0, n * 4); break;
            case KILLE: for (int l = 0; l < n; l++) { bool k = a[l] == b[l]; m.dead[l] |= k; f[l] = k; } break;
            case KILLGT: for (int l = 0; l < n; l++) { bool k = a[l] > b[l]; m.dead[l] |= k; f[l] = k; } break;
            case KILLGE: for (int l = 0; l < n; l++) { bool k = a[l] >= b[l]; m.dead[l] |= k; f[l] = k; } break;
            case KILLNE: for (int l = 0; l < n; l++) { bool k = a[l] != b[l]; m.dead[l] |= k; f[l] = k; } break;
            case EXP_IEEE: EACH(rules.exp(a[l])); break;
            case LOG_IEEE: case LOG_CLAMPED: EACH(rules.log(a[l])); break;
            case RECIP_IEEE: EACH(rules.recip(a[l])); break;
            case SQRT_IEEE: EACH(sqrtf(a[l])); break;
            case INT_TO_FLT: EACH(float(int32_t(src[0][l]))); break;
            case UINT_TO_FLT: EACH(float(src[0][l])); break;
            case SETE_DX10: WHOLE(-(a[l] == b[l])); break;
            case SETGT_DX10: WHOLE(-(a[l] > b[l])); break;
            case SETGE_DX10: WHOLE(-(a[l] >= b[l])); break;
            case SETNE_DX10: WHOLE(-(a[l] != b[l])); break;
            case AND_INT: WHOLE(ai[l] & bi[l]); break;
            case OR_INT: WHOLE(ai[l] | bi[l]); break;
            case XOR_INT: WHOLE(ai[l] ^ bi[l]); break;
            case NOT_INT: WHOLE(~ai[l]); break;
            case ADD_INT: WHOLE(ai[l] + bi[l]); break;
            case SUB_INT: WHOLE(ai[l] - bi[l]); break;
            case MAX_INT: WHOLE(std::max(int32_t(ai[l]), int32_t(bi[l]))); break;
            case MIN_INT: WHOLE(std::min(int32_t(ai[l]), int32_t(bi[l]))); break;
            case MAX_UINT: WHOLE(std::max(ai[l], bi[l])); break;
            case MIN_UINT: WHOLE(std::min(ai[l], bi[l])); break;
            case SETE_INT: WHOLE(-(ai[l] == bi[l])); break;
#define PREDICATE(expression) for (int l = 0; l < n; l++) { const bool is = (expression); if (op.sets) m.predicate[l] = is; if (op.stops) m.passes[l] = is; f[l] = is ? 0.0f : 1.0f; } \
                if (op.sets) m.predicated = m.left = true; break
            case PRED_SETE: PREDICATE(a[l] == b[l]);
            case PRED_SETE + 1: PREDICATE(a[l] > b[l]);
            case PRED_SETE + 2: PREDICATE(a[l] >= b[l]);
            case PRED_SETNE: PREDICATE(a[l] != b[l]);
            case PRED_SETE_INT: PREDICATE(ai[l] == bi[l]);
            case PRED_SETGT_INT: PREDICATE(int32_t(ai[l]) > int32_t(bi[l]));
            case PRED_SETGE_INT: PREDICATE(int32_t(ai[l]) >= int32_t(bi[l]));
            case PRED_SETNE_INT: PREDICATE(ai[l] != bi[l]);
#undef PREDICATE
            case KILLE_INT: for (int l = 0; l < n; l++) { bool k = ai[l] == bi[l]; m.dead[l] |= k; f[l] = k; } break;
            case KILLE_INT + 1: for (int l = 0; l < n; l++) { bool k = int32_t(ai[l]) > int32_t(bi[l]); m.dead[l] |= k; f[l] = k; } break;
            case KILLE_INT + 2: for (int l = 0; l < n; l++) { bool k = int32_t(ai[l]) >= int32_t(bi[l]); m.dead[l] |= k; f[l] = k; } break;
            case KILLNE_INT: for (int l = 0; l < n; l++) { bool k = ai[l] != bi[l]; m.dead[l] |= k; f[l] = k; } break;
            case MOVA_INT: case MOVA_FLOOR:
                // What's further than this is past the registers from anywhere. Whether the console cuts it can't be told
                if (op.write) fatal("an address that's also written to a register");
                for (int l = 0; l < n; l++) m.next[op.chan][l] = std::min(std::max(op.op == MOVA_INT ? double(int32_t(ai[l])) : floor(double(a[l])), -512.0), 512.0);
                m.moves |= 1 << op.chan;
                break;
            case SETGT_INT: WHOLE(-(int32_t(ai[l]) > int32_t(bi[l]))); break;
            case SETGE_INT: WHOLE(-(int32_t(ai[l]) >= int32_t(bi[l]))); break;
            case SETNE_INT: WHOLE(-(ai[l] != bi[l])); break;
            case SETGT_UINT: WHOLE(-(ai[l] > bi[l])); break;
            case SETGE_UINT: WHOLE(-(ai[l] >= bi[l])); break;
            case ASHR_INT: WHOLE(int32_t(ai[l]) >> (bi[l] & 31)); break;
            case LSHR_INT: WHOLE(ai[l] >> (bi[l] & 31)); break;
            case LSHL_INT: WHOLE(ai[l] << (bi[l] & 31)); break;
            case MULLO_INT: case MULLO_UINT: WHOLE(ai[l] * bi[l]); break;
            case FLT_TO_INT: WHOLE(a[l] != a[l] ? 0 : int32_t(std::min(std::max(double(a[l]), -0x1p31), 0x1p31 - 1))); break; // Cut, as far as numbers go
            case CUBE:
                // The first of what they're given, as z z x y
                if (slot[i] != int(i) || op.omod || op.clamp) fatal("not all of a cube's instructions");
                faces++;
                if (i) memcpy(direction[i == 1 ? 2 : i - 2], src[0], n * 4);
                break;
            default: fatal("unknown 2 operand instruction %X", op.op);
        }
#undef EACH
#undef WHOLE
        if (op.omod) {
            float scale = op.omod == 1 ? 2.0f : op.omod == 2 ? 4.0f : 0.5f;
            for (int l = 0; l < n; l++) f[l] *= scale;
        }
        if (op.clamp) for (int l = 0; l < n; l++) f[l] = f[l] > 0 ? (f[l] < 1 ? f[l] : 1.0f) : 0.0f;
    }
    if (faces) {
        // Where it is on the face, twice the largest side, and the number of the face
        if (faces != 4) fatal("not all of a cube's instructions");
        for (int l = 0; l < n; l++) {
            const float x = asFloat(direction[0][l]), y = asFloat(direction[1][l]), z = asFloat(direction[2][l]);
            const bool deep = fabsf(z) >= fabsf(x) && fabsf(z) >= fabsf(y), high = !deep && fabsf(y) >= fabsf(x);
            const float face[4] = { high ? (y < 0 ? -z : z) : -y, deep ? (z < 0 ? -x : x) : high ? x : x < 0 ? z : -z, 2 * (deep ? z : high ? y : x),
                float(deep ? 4 + (z < 0) : high ? 2 + (y < 0) : x < 0) };
            for (int k = 0; k < 4; k++) out[k][l] = asBits(face[k]);
        }
    }
    for (size_t i = 0; i < group.ops.size(); i++) {
        const AluOp &op = group.ops[i];
        memcpy(slot[i] == 4 ? m.ps : m.pv[slot[i]], out[i], n * 4);
        if (op.write && op.moved) {
            if (op.index > 4 || op.only) fatal("a register written by index %u isn't simulated", op.index);
            for (int l = 0; l < n; l++) {
                const int at = op.gpr + m.address[op.index][l];
                if (at < 0 || at >= m.registers) continue; // Not written anywhere that the shader can see
                m.r[at][op.chan][l] = out[i][l];
            }
        }
        else if (op.write && !op.only) memcpy(m.r[op.gpr][op.chan], out[i], n * 4);
        else if (op.only && !m.predicated && m.left) fatal("a shader uses predicates that it hasn't set, and gets what others left there");
        else if (op.write) for (int l = 0; l < n; l++) if (m.predicate[l] == (op.only == 3)) m.r[op.gpr][op.chan][l] = out[i][l];
    }
    for (int k = 0; m.moves && k < 4; k++) if ((m.moves >> k) & 1) memcpy(m.address[k], m.next[k], n * 4);
    m.moves = 0;
}

static void lockBlocks(const Clause &clause, const Stage &stage, Locked &locked) {
    // Uniform blocks are little-endian in memory
    for (int i = 0; i < 2; i++) {
        const auto &lock = clause.locks[i];
        if (!lock.count) continue;
        const auto &block = stage.blocks[lock.block];
        if (!block.address) fatal("uniform block %d isn't set", lock.block);
        uint32_t from = lock.first * 16, size = lock.count * 16;
        memset(locked.v[i], 0, sizeof(locked.v[i])); // What's past a block's end, only seen with one whose size is 0
        if (from < block.size) memcpy(locked.v[i], mem(block.address + from), std::min(size, block.size - from));
    }
}

// Which lanes run, in shaders where not all do. Those that don't keep what they had
struct Flow {
    typedef std::array<bool, LANES> Mask;
    struct Loop {
        Mask from, broken, continued, gone, kept; int start; uint32_t left; size_t depth; int number; bool counts; // Gone are those that left in this round
    };
    std::vector<Mask> stack;
    // What's put on the stack also has which pixels left in this round, and those that leave until it's taken off. Those don't come back from
    // there. It has some of earlier rounds too, so a pixel can miss what follows a branch in a later round: a console keeps who left in one
    // place, which goes on the stack with the ones of this round, if there are any, and is empty after that. What's taken off goes back
    // there, and stays there for the next round. A loop's start does the same, but the loop in it still gets what was there, and what was
    // there since an earlier round doesn't go on the stack. When the last ones leave from a branch, the round ends there, and what goes back is
    // what was put in one of the stack's places, or in the last if there are less, without those that left since. Which one depends on where
    // the loop starts. All by the console's random loops of runs 50 to 56
    std::vector<Mask> kept, pushed; // Of each on the stack, now and when it was put there
    Mask left = {};
    bool earlier = false; // Whether that's from before this round
    const bool grouped; // Whether it runs what a console runs together
    std::vector<Loop> loops;
    Machine &m;
    const int n;
    const Stage &stage;
    Flow(Machine &m, int n, const Stage &stage, bool grouped) : grouped(grouped), m(m), n(n), stage(stage) { std::fill(m.active, m.active + LANES, true); }
    Mask now() const { Mask mask; std::copy(m.active, m.active + LANES, mask.begin()); return mask; }
    bool any() const { for (int l = 0; l < n; l++) if (m.active[l]) return true; return false; }
    bool all() const { for (int l = 0; l < n; l++) if (!m.active[l]) return false; return true; }
    bool gone(int l) const { return !loops.empty() && (loops.back().broken[l] || loops.back().continued[l]); }
    static Mask both(Mask a, const Mask &b) { for (int l = 0; l < LANES; l++) a[l] |= b[l]; return a; }
    void push() {
        if (grouped) {
            const bool some = !loops.empty() && loops.back().gone != Mask();
            kept.push_back(some ? both(left, loops.back().gone) : Mask());
            pushed.push_back(kept.back());
            left = {};
            earlier = false;
        }
        stack.push_back(now());
    }
    bool stays(int l) const { return !stack.back()[l] || gone(l) || (grouped && kept.back()[l]); }
    void pop(int count) {
        if (!count) return;
        for (; count; count--) {
            if (stack.empty()) fatal("a shader takes more off the stack than there is");
            for (int l = 0; l < n; l++) m.active[l] = !stays(l);
            stack.pop_back();
            if (!grouped) continue;
            left = kept.back();
            kept.pop_back();
            pushed.pop_back();
            earlier = false;
        }
    }
    void others() { // An else: the ones that were there before the part that ends here and didn't run it
        if (stack.empty()) fatal("an else without anything on the stack");
        for (int l = 0; l < n; l++) m.active[l] = !m.active[l] && !stays(l);
    }
    void leave(Mask Loop::*where, const Mask &which) {
        if (loops.empty()) fatal("a shader leaves a loop that it isn't in");
        for (int l = 0; l < n; l++) if (which[l]) {
            (loops.back().*where)[l] = loops.back().gone[l] = true;
            m.active[l] = false;
            if (grouped) for (size_t at = loops.back().depth; at < stack.size(); at++) kept[at][l] = true;
        }
    }
    void count() { std::fill(m.address[4], m.address[4] + LANES, loops.empty() ? 0 : loops.back().number); }
    int run(const Clause &clause, int at) { // Gives what's next
        switch (clause.flow) {
            case LOOP_START: case LOOP_START_DX10: case LOOP_START_NO_AL: {
                // One kind doesn't count, but still never runs if its constant wasn't set
                const uint32_t constant = stage.loops[clause.rounds];
                if (!any() || !(clause.flow == LOOP_START_DX10 ? constant : constant & 0xFFF)) return clause.to;
                // For a loop that starts right after this one it counts as from before
                const Mask gone = loops.empty() ? Mask() : loops.back().gone, keep = earlier ? gone : both(left, gone);
                earlier = true;
                loops.push_back({ now(), {}, {}, {}, keep, at + 1, clause.flow == LOOP_START_DX10 ? ~0u : constant & 0xFFF, stack.size() });
                // One kind has a number that relative registers can be found by. The others leave the one around them
                Loop &loop = loops.back();
                loop.number = clause.flow == LOOP_START ? (constant >> 12) & 0xFFF : loops.size() > 1 ? loops[loops.size() - 2].number : 0;
                loop.counts = clause.flow == LOOP_START;
                count();
                return at + 1;
            }
            case LOOP_END: {
                if (loops.empty()) fatal("a loop ends that didn't start");
                Loop &loop = loops.back();
                loop.continued = {};
                loop.gone = {};
                if (stack.size() > loop.depth) { // Of parts that everything left the loop from
                    stack.resize(loop.depth);
                    if (grouped) {
                        // By how many branches the loop is in: the next place that's 1 or 2 past a multiple of 4. GUESS for more than seven
                        size_t place = loop.depth;
                        while (place % 4 != 1 && place % 4 != 2) place++;
                        left = pushed[std::min(place, pushed.size() - 1)];
                        kept.resize(loop.depth);
                        pushed.resize(loop.depth);
                    }
                }
                earlier = true;
                for (int l = 0; l < n; l++) m.active[l] = loop.from[l] && !loop.broken[l];
                if (loop.counts) loop.number += stage.loops[clause.rounds] >> 24; // Of the constant that the end has, which can be another
                count();
                if (--loop.left && any()) {
                    if (clause.to != loop.start) fatal("a loop goes back to somewhere else");
                    return loop.start;
                }
                std::copy(loop.from.begin(), loop.from.end(), m.active);
                left = loop.kept;
                earlier = false;
                loops.pop_back();
                count();
                return at + 1;
            }
            case LOOP_BREAK: case LOOP_CONTINUE:
                leave(clause.flow == LOOP_BREAK ? &Loop::broken : &Loop::continued, now());
                // Others can still wait for the rest of the loop on the stack
                for (int l = 0; l < n; l++) if (loops.back().from[l] && !gone(l)) {
                    // It only takes something off when it jumps, so what's left there is up to which pixels a console runs together
                    if (clause.pops) fatal("some leave a loop while taking something off the stack");
                    return at + 1;
                }
                break;
            case ELSE: others(); break;
            case POP:
                // Where nothing was active before it, like after a break, a console goes on at its address. With one of 0 the program starts
                // again for what comes off the stack, which pixels are then drawn depends on which ones run together, or the GPU stops
                if (clause.to != at + 1) {
                    if (!grouped && !all()) fatal("a pop goes on elsewhere where nothing ran before it");
                    if (clause.to <= at) fatal("a pop goes back to what's before it");
                    const bool some = any();
                    pop(clause.pops);
                    return some ? at + 1 : clause.to;
                }
                pop(clause.pops);
                return at + 1;
        }
        // The others go on elsewhere when nothing's left that runs here
        if (any()) return at + 1;
        pop(clause.pops);
        return clause.to;
    }
};

static bool takesOff(const Clause &clause) {
    if (clause.kind == Clause::ALU) return clause.flow == ALU_POP_AFTER || clause.flow == ALU_POP2_AFTER || clause.flow == ALU_ELSE_AFTER;
    return clause.kind == Clause::FLOW && (clause.flow == POP || clause.flow == ELSE || clause.pops);
}

template <typename FetchVertices>
static void runProgram(const Program &program, const Stage &stage, Machine &m, int n, FetchVertices fetchVertices) {
    memset(m.address[4], 0, sizeof(m.address[4]));
    memset(m.dead, 0, n);
    std::fill(m.predicate, m.predicate + n, true); // As long as nothing has set them on a console, see below
    m.predicated = false;
    m.registers = program.gprs;
    m.moves = 0;
    if (m.shared) m.shared->start(m);
    Locked locked;
    const bool flows = program.flows;
    Flow flow(m, n, stage, m.grouped);
    if (program.together && !m.grouped) for (const Clause &clause : program.clauses) if (clause.kind == Clause::ALU && clause.flow == ALU_CONTINUE)
        for (size_t i = &clause - &program.clauses[0]; i < program.clauses.size(); i++) if (takesOff(program.clauses[i])) fatal("something comes off the stack after a clause that goes on to the next round, in a shader that isn't for pixels");
    static thread_local uint32_t kept[128][4][LANES];
    for (int at = 0, next; at < int(program.clauses.size()); at = next) {
        const Clause &clause = program.clauses[at];
        next = at + 1;
        if (clause.kind == Clause::FLOW) { next = flow.run(clause, at); continue; }
        const bool some = flows && !flow.all();
        bool dead[LANES], predicate[LANES];
        int32_t address[4][LANES];
        const Flow::Mask before = flows ? flow.now() : Flow::Mask();
        if (some) {
            if (clause.kind == Clause::EXPORT) fatal("a shader gives values from only some of what it runs for");
            memcpy(kept, m.r, program.gprs * sizeof(kept[0]));
            memcpy(dead, m.dead, n);
            memcpy(predicate, m.predicate, n);
            memcpy(address, m.address, sizeof(address));
        }
        if (clause.kind == Clause::ALU && flows) {
            if (clause.flow == ALU_PUSH_BEFORE) flow.push();
            std::fill(m.passes, m.passes + n, true);
        }
        switch (clause.kind) {
            case Clause::FLOW: break;
            case Clause::ALU:
                if (program.blocks) lockBlocks(clause, stage, locked);
                for (auto &group : clause.groups) runAlu(group, stage.constants, locked, m, n);
                break;
            case Clause::TEX: for (auto &f : clause.fetches) sampleTexture(stage, f, m, n); break;
            case Clause::FETCH_SHADER: fetchVertices(nullptr); break;
            case Clause::VERTEX: for (auto &f : clause.values) fetchVertices(&f); break;
            case Clause::MEMORY:
                for (const MemoryWrite &w : clause.writes) {
                    if (w.to == MemoryWrite::SHARED) {
                        if (!m.shared || !m.shared->size) fatal("a shader writes to the export buffer, which isn't set or isn't simulated for its kind");
                        // All of a 2x2 write, also those outside of the triangle or dropped by then, as long as there's one that isn't
                        auto any = [&](int l) {
                            if (!m.cover) return true;
                            for (int i = l & ~3; i < (l | 3) + 1; i++) if (m.cover[i] && !m.dead[i]) return true;
                            return false;
                        };
                        for (int k = 0; k < 4; k++) if ((w.mask >> k) & 1) for (int l = 0; l < n; l++)
                            if ((!flows || m.active[l]) && any(l)) m.shared->write(w.base + k + (w.indexed ? m.r[w.index][0][l] : 0), m.r[w.gpr][k][l], m.by + l);
                        continue;
                    }
                    if (!m.memory || !m.memory->size[w.to]) fatal("a shader writes to memory %u, which isn't set", w.to);
                    Memory &memory = *m.memory;
                    for (int k = 0; k < 4; k++) {
                        if (!((w.mask >> k) & 1) || k > w.most) continue;
                        for (int l = 0; l < n; l++) {
                            if (flows && !m.active[l]) continue;
                            const uint32_t at = w.base + k + (w.indexed ? m.r[w.index][0][l] * w.step : 0);
                            if (at >= memory.size[w.to]) fatal("a shader writes word %u of %u to memory %u", at, memory.size[w.to], w.to);
                            memory.words[w.to][size_t(l) * memory.size[w.to] + at] = m.r[w.gpr][k][l];
                            memory.given[w.to][size_t(l) * memory.size[w.to] + at] = 1;
                        }
                    }
                }
                break;
            case Clause::EMIT: case Clause::CUT: case Clause::EMIT_CUT:
                if (!m.memory) fatal("a shader gives vertices, but isn't for geometry");
                for (int l = 0; l < n; l++) if (!flows || m.active[l]) m.memory->events[l].push_back(clause.kind);
                break;
            case Clause::EXPORT:
                for (const Export &e : clause.exports) {
                    uint32_t (*to)[LANES] = nullptr;
                    if (e.type == 0 && e.base < 2) to = m.outColor[e.base];
                    else if (e.type == 0 && e.base == 61) to = m.outDepth;
                    else if (e.type == 1 && e.base == 60) to = m.outPosition;
                    else if (e.type == 1 && e.base == 61) to = m.outMisc;
                    else if (e.type == 2 && e.base < 16) to = m.outParam[e.base];
                    else fatal("unknown export %u of type %u", e.base, e.type);
                    for (int k = 0; k < 4; k++) {
                        if (e.sel[k] < 4) memcpy(to[k], m.r[e.gpr][e.sel[k]], n * 4);
                        else for (int l = 0; l < n; l++) to[k][l] = e.sel[k] == 5 ? asBits(1.0f) : 0;
                    }
                }
                break;
        }
        if (!flows) continue;
        if (some) for (int l = 0; l < n; l++) if (!before[l]) {
            for (int gpr = 0; gpr < program.gprs; gpr++) for (int k = 0; k < 4; k++) m.r[gpr][k][l] = kept[gpr][k][l];
            for (int k = 0; k < 4; k++) m.address[k][l] = address[k][l];
            m.dead[l] = dead[l];
            m.predicate[l] = predicate[l];
        }
        if (clause.kind != Clause::ALU) continue;
        Flow::Mask failed = {};
        for (int l = 0; l < n; l++) if (before[l] && !m.passes[l]) { failed[l] = true; m.active[l] = false; }
        if (clause.flow == ALU_BREAK) flow.leave(&Flow::Loop::broken, failed);
        else if (clause.flow == ALU_CONTINUE) flow.leave(&Flow::Loop::continued, failed);
        else if (clause.flow == ALU_POP_AFTER) flow.pop(1);
        else if (clause.flow == ALU_POP2_AFTER) flow.pop(2);
        else if (clause.flow == ALU_ELSE_AFTER) flow.others();
    }
}

static std::vector<VertexFetch> attributesOf(const State &state) {
    std::vector<VertexFetch> values;
    for (const Clause &clause : getProgram(state.fetchShader.program, state.fetchShader.size, 0)->clauses)
        values.insert(values.end(), clause.values.begin(), clause.values.end());
    return values;
}

static int wrap(int c, int size, int mode, bool filtered) {
    // Which texel a place gives, or -1 for the border's color
    switch (mode) {
        case 0: c %= size; return c < 0 ? c + size : c;
        case 1: c %= size * 2; if (c < 0) c += size * 2; return c < size ? c : size * 2 - 1 - c;
        case 2: return std::min(std::max(c, 0), size - 1);
        case 3: return std::min(c < 0 ? -1 - c : c, size - 1);
        case 4: if (!filtered) return std::min(std::max(c, 0), size - 1); // Only half of what's next to the edge is the border's
        case 6: return c < 0 || c >= size ? -1 : c;
        case 5: if (!filtered) return std::min(c < 0 ? -1 - c : c, size - 1);
        default: if (c < 0) c = -1 - c; return c >= size ? -1 : c;
    }
}

static inline float le32f(const uint8_t *p) { float f; memcpy(&f, p, 4); return f; }

static bool compare(int func, float a, float b) {
    return ((func & 1) && a < b) || ((func & 2) && a == b) || ((func & 4) && a > b);
}

// A texel as its format has it: whole numbers, or floats for the formats of those and the colors of sRGB. Formats with one or two
// channels repeat them
struct Texel { int raw[4]; float value[4]; bool border; };

static bool isFloat(uint32_t format) { return format >> 8 == 8; }
static int largest(uint32_t format) { return format == R16 || format == R16G16 ? 0xFFFF : format == D24S8 ? 0xFFFFFF : 0xFF; } // Of the first channel

static bool isOther(uint32_t format) {
    // Whether it goes through what's for any format, below
    switch (format) {
        case RGBA8: case SRGB8: case R8: case R16: case R16G16: case R32F: case R32G32F: case RGBA32F: case D24S8: return false;
        default: return true;
    }
}

static uint32_t bitsAt(const uint8_t *p, int shift, int bits) {
    // Little-endian, whatever the size
    uint64_t v = 0;
    const int from = shift / 8, to = (shift + bits + 7) / 8;
    for (int i = from; i < to; i++) v |= uint64_t(p[i]) << ((i - from) * 8);
    return uint32_t((v >> (shift & 7)) & ((uint64_t(1) << bits) - 1));
}

static float smallFloat(uint32_t v, int bits) {
    // Of 16 bits, or of 10 or 11 without a sign, all with 5 of exponent
    const int mantissa = bits == 16 ? 10 : bits - 5, e = (v >> mantissa) & 31, m = v & ((1 << mantissa) - 1);
    if (e == 31) return asFloat(m ? 0xFFC00000 : 0x7F800000 | (bits == 16 ? v >> 15 << 31 : 0));
    const double size = e ? ldexp((1 << mantissa) + m, e - 15 - mantissa) : ldexp(m, -14 - mantissa);
    return float(bits == 16 && v >> 15 ? -size : size);
}

static uint32_t toFloat(double v, int bits) {
    // And back: cut, and what's too large is the largest one
    const int mantissa = bits == 16 ? 10 : bits - 5;
    if (std::isnan(v)) return (bits == 16 ? 0x8000 : 0) | 31 << mantissa | 1 << (mantissa - 1);
    const uint32_t sign = bits == 16 && std::signbit(v) ? 0x8000 : 0;
    if (bits < 16 && v < 0) return 0;
    v = fabs(v);
    if (std::isinf(v)) return sign | 31 << mantissa;
    if (v >= 65536) return sign | ((31 << mantissa) - 1);
    const int e = v ? Rules::exponent(v) - 1 : -100;
    if (e < -14) return sign | uint32_t(ldexp(v, 14 + mantissa));
    return sign | (uint32_t(ldexp(v, mantissa - e)) + ((e + 14) << mantissa));
}

static void readBlock(int number, const uint8_t *p, int at, bool isSigned, int (&raw)[4]) {
    // Texel at (0 to 15) of a compressed block. What's between the two ends goes in steps of 1/64: found from the console's BC1 and
    // BC4, where the ends of blocks tell which one each pixel is from. The formats of a single channel keep all of that, and BC3's
    // alpha is cut to whole steps
    auto levels = [&](const uint8_t *p) {
        const int a = isSigned ? std::max<int>(int8_t(p[0]), -127) : p[0], b = isSigned ? std::max<int>(int8_t(p[1]), -127) : p[1];
        const bool more = a > b;
        uint64_t index = 0;
        for (int i = 0; i < 6; i++) index |= uint64_t(p[2 + i]) << (i * 8);
        const int i = (index >> (at * 3)) & 7;
        if (i < 2) return (i ? b : a) * 64;
        static const int eight[] = { 54, 46, 36, 28, 18, 10 }, six[] = { 52, 38, 26, 12 };
        if (!more && i > 5) return i == 7 ? (isSigned ? 127 : 255) * 64 : isSigned ? -127 * 64 : 0;
        const int part = more ? eight[i - 2] : six[i - 2];
        return a * part + b * (64 - part);
    };
    if (number >= 0x34) {
        raw[0] = raw[2] = levels(p);
        raw[1] = raw[3] = number == 0x35 ? levels(p + 8) : raw[0];
        return;
    }
    const uint8_t *colors = number == 0x31 ? p : p + 8;
    const int c[2] = { colors[0] | colors[1] << 8, colors[2] | colors[3] << 8 }, i = (colors[4 + at / 4] >> (at % 4 * 2)) & 3;
    const bool three = number == 0x31 && c[0] <= c[1];
    for (int k = 0; k < 3; k++) {
        int v[2];
        for (int n = 0; n < 2; n++) {
            const int bits = k == 1 ? 6 : 5, part = (c[n] >> (k == 0 ? 11 : k == 1 ? 5 : 0)) & ((1 << bits) - 1);
            v[n] = part << (8 - bits) | part >> (bits * 2 - 8);
        }
        raw[k] = i < 2 ? v[i] : three ? (i == 3 ? 0 : (v[0] + v[1]) >> 1) : (v[i & 1] * 42 + v[~i & 1] * 22) >> 6;
    }
    raw[3] = number == 0x31 ? (three && i == 3 ? 0 : 255) : number == 0x32 ? ((p[at / 2] >> (at % 2 * 4)) & 15) * 17 : levels(p) >> 6;
}

// BC4 and BC5 have their numbers in 1/64 of a step until the end, when what's read or filtered goes up to the next eighth
static bool inEighths(uint32_t format) { return (format & 0x3F) >= 0x34; }
static bool hasSign(uint32_t format, int bits) { return (format >> 8 == SNORM || format >> 8 == SINT) && bits > 2; } // An alpha of 2 bits never does

static void readOther(const Surface &s, int x, int y, const uint8_t *p, Texel &t) {
    // The same for all the others, by where their channels are
    const Layout &l = layoutOf(s.format);
    const uint32_t kind = s.format >> 8;
    if (l.block > 1) {
        readBlock(s.format & 0x3F, p, (y & 3) * 4 + (x & 3), kind == SNORM, t.raw);
        for (int k = 0; k < 4; k++)
            t.value[k] = kind == SRGB && k < 3 ? Rules::srgb8(t.raw[k]) : inEighths(s.format) ? float(((t.raw[k] + 7) >> 3) / (kind == SNORM ? 1016.0 : 2040.0)) : t.raw[k] / 255.0f;
        return;
    }
    for (int k = 0; k < 4; k++) {
        const int c = k % l.channels, bits = l.bits[c];
        const uint32_t v = bitsAt(p, l.shift[c], bits);
        if (hasSign(s.format, bits)) t.raw[k] = int32_t(v << (32 - bits)) >> (32 - bits);
        else t.raw[k] = int32_t(v);
        if (kind == FLOAT) t.value[k] = bits == 32 ? asFloat(v) : bits == 24 || bits == 8 ? float(v) : smallFloat(v, bits);
        else if (kind == UINT || kind == SINT) t.value[k] = asFloat(uint32_t(t.raw[k]));
        else if (hasSign(s.format, bits)) {
            const int most = (1 << (bits - 1)) - 1;
            t.raw[k] = std::max(t.raw[k], -most);
            t.value[k] = float(t.raw[k] / double(most));
        }
        else t.value[k] = float(v / double((uint64_t(1) << bits) - 1));
    }
}

static uint32_t valueOf(const VertexFetch &f, const Layout &layout, bool floats, const uint8_t *raw, int c) {
    // One of a vertex's values, as its kind asks: from 0 or -1 to 1, a whole number, or that as a float
    const int bits = layout.bits[c];
    const uint32_t v = bitsAt(raw, layout.shift[c], bits);
    if (floats) return bits == 32 ? v : asBits(smallFloat(v, bits));
    // On the console 32 bits stay as they are whatever's asked for, and fewer than 5 never have a sign
    if (bits == 32) return v;
    const bool isSigned = f.isSigned && bits > 4;
    const int64_t number = isSigned ? int64_t(int32_t(v << (32 - bits)) >> (32 - bits)) : int64_t(v);
    if (f.kind == 1) return uint32_t(number);
    if (f.kind == 2) return asBits(float(number));
    const int64_t most = (int64_t(1) << (bits - isSigned)) - 1;
    return asBits(float(std::max(number, -most) / double(most)));
}

static void fetchVertices(const State &state, const VertexFetch &f, int gpr, Machine &m, int n, uint32_t firstVertex, uint32_t firstInstance) {
    // Values from a buffer, a register's number of steps into it
    if (f.buffer == 0x9F) {
        // What the shader before this one wrote, in the GPU's own order
        if (!m.memory || !m.memory->ring) fatal("reading a ring that isn't set");
        const std::vector<uint32_t> &ring = *m.memory->ring;
        const int channels = f.format == 0x0D || f.format == 0x0E ? 1 : f.format == 0x1D || f.format == 0x1E ? 2 : f.format == 0x2F || f.format == 0x30 ? 3 :
            f.format == 0x22 || f.format == 0x23 ? 4 : 0;
        const bool floats = f.format == 0x0E || f.format == 0x1E || f.format == 0x30 || f.format == 0x23;
        if (!channels || f.swap || (f.offset & 3) || (!floats && f.kind != 1)) fatal("unknown values from a ring, of format %X", f.format);
        for (int l = 0; l < n; l++) {
            // Places are in words: both Cemu's and decaf's sources have steps of 4 bytes
            const size_t at = size_t(m.r[f.src][f.srcSel][l]) + f.offset / 4;
            if (at + channels > ring.size()) fatal("reading word %zu of a ring with %zu", at, ring.size());
            uint32_t values[8] = { 0, 0, 0, 0, 0, floats ? asBits(1.0f) : 1 };
            for (int k = 0; k < 4; k++) values[k] = ring[at + k % channels];
            for (int k = 0; k < 4; k++) if (f.dstSel[k] < 7) m.r[gpr][k][l] = values[f.dstSel[k]];
        }
        return;
    }
    if (f.buffer < 0xA0 || f.buffer >= 0xB0) fatal("reading values from buffer %X", f.buffer);
    const auto &buffer = state.buffers[f.buffer - 0xA0];
    if (!buffer.address) fatal("draw %u reads vertices from buffer %u, which isn't set", drawCount, f.buffer - 0xA0);
    const uint32_t first = f.index == 0 ? firstVertex : f.index == 1 ? firstInstance : 0, stride = f.noStride ? 0 : buffer.stride;
    uint32_t index[LANES];
    memcpy(index, m.r[f.src][f.srcSel], n * 4);
    const bool threes = f.format == 0x2F || f.format == 0x30; // 3 of 32 bits, which textures don't have
    static const Layout three = { 12, 3, { 32, 32, 32 }, { 0, 32, 64 }, 1 };
    const Layout &layout = threes ? three : layoutOf(f.format);
    if (layout.block > 1) fatal("reading values of format %X", f.format);
    const bool floats = f.format == 0x06 || f.format == 0x0E || f.format == 0x10 || f.format == 0x16 || f.format == 0x1E || f.format == 0x20 ||
        f.format == 0x23 || f.format == 0x30;
    const uint32_t one = f.kind == 1 && !floats ? 1 : asBits(1.0f);
    const bool plain = floats && f.swap == 2 && layout.bits[0] == 32;
    for (int l = 0; l < n; l++) {
        // The console starts at a multiple of the whole value's size, or of 4 bytes if that's more
        const uint32_t at = ((first + index[l]) * stride + f.offset) & ~(std::min<uint32_t>(layout.bytes, 4) - 1);
        // What isn't all inside of the buffer is 0
        const bool inside = uint64_t(at) + layout.bytes <= buffer.size;
        const uint8_t *from = mem(buffer.address + at);
        uint32_t values[8] = { 0, 0, 0, 0, 0, one };
        if (plain) for (int k = 0; k < 4; k++) values[k] = inside ? rd32(buffer.address + at + k % layout.channels * 4) : 0;
        else if (inside) {
            // The bytes are put in the GPU's order by 2 or 4 first, or by 4 as two halves
            static const uint8_t orders[4] = { 0, 1, 3, 2 };
            uint8_t raw[16];
            for (int i = 0; i < layout.bytes; i++) raw[i] = from[i ^ orders[f.swap]];
            for (int k = 0; k < 4; k++) values[k] = valueOf(f, layout, floats, raw, k % layout.channels);
        }
        for (int k = 0; k < 4; k++) if (f.dstSel[k] < 7) m.r[gpr][k][l] = values[f.dstSel[k]];
    }
}

// How a channel of a format is added up: as whole numbers, each part cut to 1/64 or 1/32, before the sum goes up to an eighth or a
// quarter, or as floats
struct Adding { bool floats; int times, drop, most, bits, below, kept; bool borders; };
static Adding addingOf(const Surface &s, int from) {
    const Layout &l = layoutOf(s.format);
    const uint32_t kind = s.format >> 8;
    const int bits = l.block > 1 ? 8 : l.bits[from % l.channels];
    if (kind == UINT || kind == SINT) fatal("filtering whole numbers of format %X", s.format);
    if (kind == SRGB && from < 3) return { true, 0, 0, 0, 11, 16, 12, true };
    if (kind == FLOAT && bits == 32) return { true, 0, 0, 0, 24, 32, 35, false };
    if (kind == FLOAT && bits <= 16 && bits != 8) return { true, 0, 0, 0, bits == 16 ? 17 : 11, 16, bits == 16 ? 23 : 12, false };
    if (kind == FLOAT) return { false, 1, bits == 24 ? 7 : 6, 1 };
    if (l.block > 1 && inEighths(s.format)) return { false, 1, 12, kind == SNORM ? 127 : 255 };
    if (bits == 1) return { false, 31, 6, 31 }; // Alphas of 1 and 2 bits get as many as the colors, and 4 bits are 8
    if (bits == 2) return { false, 341, 7, 1023 };
    if (bits == 4) return { false, 17, 6, 255 };
    return { false, 1, bits <= 8 ? 6 : 7, (1 << (bits - (kind == SNORM))) - 1 };
}

// What's added up for each channel, of the texels around a place and of several slices or levels: fits all of the console's 3D
// textures, in 8 formats
struct Mix {
    int64_t whole = 0;
    Rules::FloatSum floats = {};
    float odd = -0.0f; // So that adding -0 leaves that
    bool isOdd = false; // Something that isn't finite

    void add(const Adding &how, const Texel (&p)[4], int k, int x, int y, int apart, double part) {
        const int weights[4] = { (64 - x) * (64 - y), x * (64 - y), (64 - x) * y, x * y };
        add(how, p, k, weights, apart, part);
    }
    // Where three faces of a cube meet, nothing's there for one of the four texels. The others share its weight, in steps of
    // 1/4096, and this face's gets what's left. All six are cut apart, the other faces' first: fits all of the console's 30 pictures
    // in 3 formats
    void addCorner(const Adding &how, const Texel (&p)[4], int k, int x, int y, int missing, double part) {
        const int weights[4] = { (64 - x) * (64 - y), x * (64 - y), (64 - x) * y, x * y }, order[] = { missing ^ 2, missing ^ 1, 3 - missing };
        for (int i : order) {
            int only[4] = {};
            only[i] = weights[i];
            if (only[i]) add(how, p, k, only, 0, part);
        }
        for (int i : order) {
            int only[4] = {};
            only[i] = weights[missing] * (i == 3 - missing ? 1366 : 1365);
            if (weights[missing]) add(how, p, k, only, 0, part / 4096);
        }
    }
    void add(const Adding &how, const Texel (&p)[4], int k, const int (&weights)[4], int apart, double part) {
        if (!how.floats) {
            int64_t parts[4];
            for (int i = 0; i < 4; i++) parts[i] = int64_t(p[i].raw[k]) * weights[i] * how.times;
            whole += Rules::addApart(parts, apart, [&](int64_t v) { return part == 1 ? v >> how.drop : int64_t(floor(ldexp(double(v) * part, -how.drop))); });
            return;
        }
        const float values[4] = { p[0].value[k], p[1].value[k], p[2].value[k], p[3].value[k] };
        floats.bits = how.bits;
        floats.below = how.below;
        const int borders = how.borders ? p[0].border | p[1].border << 1 | p[2].border << 2 | p[3].border << 3 : 0;
        if (!Rules::addFloats(floats, values, weights, part, how.kept, borders, apart)) {
            const float v = Rules::withoutSize(values, weights);
            if (v == 0 && !(part == 1 && std::signbit(v))) return;
            odd += v;
            isOdd = true;
        }
    }
    float result(const Surface &s, const Adding &how) const {
        if (isOdd) return Rules::result(odd);
        if (how.floats) return floats.result();
        if (s.format == D24S8 && how.drop == 7) return Rules::whole24(whole);
        if (how.most == 1) return how.drop == 7 ? float(((whole + 7) >> 3) / 4.0) : float(((whole + 7) >> 3) / 8.0);
        return how.drop == 7 ? Rules::filterQuarters(whole, how.most) : Rules::filterEighths(whole, how.most);
    }
};

static uint32_t depthMemory(const Surface &s, int x, int y) {
    // Depth buffers read as they are: in memory each 8x8 pixels are 64 bytes of stencil and then 3 bytes of
    // depth a pixel, in the order that interleaves the bits of x and y, and the texture has whole pixels there
    auto pixel = [&](int i) {
        auto odd = [](int v) { return (v & 1) | ((v >> 1) & 2) | ((v >> 2) & 4); };
        return *(const uint32_t*)s.at((x & ~7) + odd(i), (y & ~7) + odd(i >> 1));
    };
    auto spread = [](int v) { return (v & 1) | ((v & 2) << 1) | ((v & 4) << 2); };
    int first = (spread(x & 7) | (spread(y & 7) << 1)) * 4;
    uint32_t word = 0;
    for (int k = 0; k < 4; k++) {
        int i = first + k - 64;
        word |= (i < 0 ? pixel(i + 64) >> 24 : (pixel(i / 3) >> (i % 3 * 8)) & 0xFF) << (k * 8);
    }
    return word;
}

static void readTexel(const Surface &s, int x, int y, const uint8_t *p, Texel &t) {
    uint32_t word;
    if ((s.use & 4) && (s.format & 0x3F) == D24S8) { word = depthMemory(s, x, y); p = (const uint8_t*)&word; }
    // Numbers are always little-endian, as the GPU writes them, even when the CPU wrote the texture: checked on the console
    switch (s.format) {
        case RGBA8: for (int k = 0; k < 4; k++) t.raw[k] = p[k]; break;
        case SRGB8: for (int k = 0; k < 4; k++) { t.raw[k] = p[k]; t.value[k] = Rules::srgb8(p[k]); } break;
        case R8: t.raw[0] = t.raw[1] = t.raw[2] = t.raw[3] = p[0]; break;
        case R16: t.raw[0] = t.raw[1] = t.raw[2] = t.raw[3] = p[0] | (p[1] << 8); break;
        case R16G16: t.raw[0] = t.raw[2] = p[0] | (p[1] << 8); t.raw[1] = t.raw[3] = p[2] | (p[3] << 8); break;
        case R32F: t.value[0] = t.value[1] = t.value[2] = t.value[3] = le32f(p); break;
        case R32G32F: t.value[0] = t.value[2] = le32f(p); t.value[1] = t.value[3] = le32f(p + 4); break;
        case RGBA32F: for (int k = 0; k < 4; k++) t.value[k] = le32f(p + k * 4); break;
        case D24S8: {
            const uint32_t word = *(const uint32_t*)p;
            t.raw[0] = t.raw[2] = word & 0xFFFFFF;
            t.raw[1] = t.raw[3] = word >> 24;
            break;
        }
        default: readOther(s, x, y, p, t);
    }
}

// Formats that start with alpha are drawn to with the red in the highest bits, as Cemu's GX2 asks for
static bool isTurned(uint32_t format) { return (format & 0x3F) == 0x0C || (format & 0x3F) == 0x1B; }

// Colors of 10 bits with a sign and 2 of alpha are cleared and averaged as if they had none
static bool signIgnored(uint32_t format) { return format == 0x219; }

static float numberOf(uint32_t format, const Texel &t, int k, bool averaged) {
    // A channel of a target as blending and averaging read it
    const uint32_t kind = format >> 8;
    if (kind == FLOAT) return t.value[k];
    if (kind == SRGB && k < 3) return Rules::fromSrgb(t.raw[k]);
    const int bits = layoutOf(format).bits[k];
    if (averaged && signIgnored(format)) return Rules::readBack(t.raw[k] & ((1 << bits) - 1), (1 << bits) - 1);
    if (kind == SNORM && t.raw[k] >> (bits - 1) == 1) return Rules::readBack(std::max(int(t.raw[k]) - (1 << bits), -1), (1 << (bits - 1)) - 1); // An alpha of 2
    return Rules::readBack(t.raw[k], (1 << (bits - (kind == SNORM))) - 1);
}

static int borderSlot(const Surface &s, const uint8_t *sel, int c) {
    // Which of the border's channels one of the texture's gets, by the order they're put in. That should undo the order, so that the
    // color comes out as it was given, but it only does for some. These fit the console's with all 1,296 orders in each of the 64
    // formats that were checked
    const Layout &l = layoutOf(s.format);
    if (s.format == 0x81C || s.format == 0x11C) c = 0; // A depth or stencil on its own
    else if (l.channels == 1) return sel[0] > 3 ? 3 : 0;
    else if (l.channels == 3) return sel[c == 3 ? 0 : c] & 3;
    else if (l.channels == 4) return sel[1] == 2 || sel[1] == 3 ? 3 - (sel[3 - c] & 3) : sel[c] & 3;
    return !((c ^ sel[0]) & 1) ? 0 : sel[2] > 3 ? 1 : 3;
}

static void borderTexel(const Surface &s, const float *color, const uint8_t *sel, Texel &t) {
    // The same for a border, in the texture's order already, with the precision of the channel that goes there
    const Layout &l = layoutOf(s.format);
    const uint32_t kind = s.format >> 8;
    for (int k = 0; k < 4; k++) {
        const int c = sel[k] & 3, bits = l.block > 1 ? 8 : l.bits[c % l.channels];
        const float v = color[borderSlot(s, sel, c)];
        const float within = v > 0 ? std::min(v, 1.0f) : 0.0f, around = v == v ? std::min(std::max(v, -1.0f), 1.0f) : 0.0f;
        t.border = true;
        t.raw[k] = 0;
        t.value[k] = v;
        const int most = bits < 32 ? (1 << bits) - 1 : 0;
        // Signed ones are stored with their sign, even an alpha of 2 bits, which is then read without it
        const bool isSigned = kind == SNORM || kind == SINT;
        const int whole = isSigned && bits < 32 ? Rules::toWhole(fabsf(around), most >> 1) * (v < 0 ? -1 : 1) : 0;
        if (s.format == 0x11C) t.raw[k] = asBits(v) >> 24; // The bits of a depth are where the stencil's are read from
        else if (kind == UINT) t.raw[k] = bits < 32 ? Rules::toWhole(within, most) : 0;
        else if (kind == SINT) t.raw[k] = hasSign(s.format, bits) ? whole : whole & most;
        if (kind == UINT || kind == SINT) { t.value[k] = asFloat(uint32_t(t.raw[k])); continue; }
        if (kind == FLOAT) {
            if (bits == 24 || bits == 8) t.value[k] = float(t.raw[k] = Rules::toWhole(within, most));
            else if (bits <= 16) t.value[k] = smallFloat(toFloat(v, bits), bits);
        }
        else if (kind == SRGB && c != 3) t.value[k] = float(Rules::cutTo(within, std::max(Rules::exponent(within) - 8, -23)));
        else if (l.block > 1 && inEighths(s.format)) {
            t.raw[k] = 2 * (kind == SNORM ? Rules::toWhole(fabsf(around), 127 * 32) * (v < 0 ? -1 : 1) : Rules::toWhole(within, 255 * 32)); // In 1/32
            t.value[k] = float(((t.raw[k] + 7) >> 3) / (kind == SNORM ? 1016.0 : 2040.0));
        }
        else if (kind == SNORM && hasSign(s.format, bits)) t.value[k] = float((t.raw[k] = whole) / double(most >> 1));
        else t.value[k] = float((t.raw[k] = kind == SNORM ? whole & most : Rules::toWhole(within, most)) / double(most));
    }
}


// A texel right outside of a cube's face, on the one that's next to it there
static void acrossCube(int size, int &face, int &x, int &y) {
    const int s = x * 2 + 1 - size, t = y * 2 + 1 - size; // As far out as the face itself is
    if (abs(s) < size && abs(t) < size) return;
    const int all[6][3] = { { size, -t, -s }, { -size, -t, s }, { s, size, t }, { s, -size, -t }, { s, -t, size }, { -s, -t, -size } };
    int at[3];
    for (int k = 0; k < 3; k++) at[k] = all[face][k];
    int main = face / 2;
    for (int k = 0; k < 3; k++) if (k != face / 2 && abs(at[k]) > size) main = k;
    at[face / 2] = at[face / 2] < 0 ? 1 - size : size - 1;
    const int side = at[main] < 0, sides[3][2][2] = { { { -at[2], -at[1] }, { at[2], -at[1] } }, { { at[0], at[2] }, { at[0], -at[2] } }, { { at[0], -at[1] }, { -at[0], -at[1] } } };
    face = main * 2 + side;
    x = (sides[main][side][0] + size - 1) / 2;
    y = (sides[main][side][1] + size - 1) / 2;
}

// Reads n places of one level and slice, or adds some of a single one to what others gave
static void sampleSurface(const Texture &t, const Surface &s, int filter, const Sampler &sampler, const Fetch &f, const float *u, const float *v,
        const float *reference, int n, float (*texel)[LANES], Mix *mixes = nullptr, double part = 1) {
    if (sampler.border() == 3 && !bordersRead) bordersRead = true;
    const int cx = sampler.clamp(0), cy = sampler.clamp(1);
    if (s.block > 1 && (s.tileMode == 1 || s.tileMode == 16)) fatal("a compressed texture in rows, which the console reads other blocks of, or stops");
    if ((filter & 3) > 1) fatal("bicubic filtering, which gives numbers like 1E16 on the console");
    const bool truncates = sampler.truncates(), compares = f.op & 8;
    if (compares) {
        // Others can be read, but the console doesn't compare them: even what always passes can give 0
        if (s.format != R8 && s.format != R16 && s.format != D24S8 && s.format != R32F && s.format != 0x81C) fatal("comparing depths of format %X", s.format);
    }
    const float white = sampler.border() == 2, solid = sampler.border() != 0, plain[4] = { white, white, white, solid };
    Texel border;
    const float *borderColor = sampler.border() == 3 ? sampler.color : plain;
    borderTexel(s, borderColor, t.sel, border);
    const bool inOrder = compares || (t.sel[0] == 0 && t.sel[1] == 1 && t.sel[2] == 2 && t.sel[3] == 3);
    auto read = [&](int x, int y, Texel &p, int64_t image = 0) {
        if (x < 0 || y < 0 || s.nothing) { p = border; return; }
        const uint32_t across = uint32_t(x) / s.block, down = uint32_t(y) / s.block;
        const uint8_t *at = (s.copy ? s.copy + (down * s.pitch + across) * s.samples * size_t(s.bytes) : s.at(across, down)) + image;
        p.border = false;
        if (inOrder) return readTexel(s, x, y, at, p);
        Texel own;
        readTexel(s, x, y, at, own);
        for (int k = 0; k < 4; k++) if (t.sel[k] < 4) { p.raw[k] = own.raw[t.sel[k]]; p.value[k] = own.value[t.sel[k]]; }
    };
    auto passes = [&](const Texel &p, int l) {
        // Depths of 16 bits are compared with one that's rounded to that too
        if (s.format == R16) return compare(sampler.compare(), uint32_t(Rules::toWhole(std::min(std::max(reference[l], 0.0f), 1.0f), 0xFFFF)), uint32_t(p.raw[0]));
        return compare(sampler.compare(), reference[l], s.format == R8 ? p.raw[0] / 255.0f : s.format == D24S8 ? float(p.raw[0] / 16777215.0) : p.value[0]);
    };
    // What passes is as large as the format has, the rest is 0, and they're filtered like that. Depths with a stencil have 0 for that
    auto becomePassed = [&](Texel &p, int l) {
        const bool pass = passes(p, l);
        const int most = s.format == R8 ? 0xFF : s.format == R16 ? 0xFFFF : 0xFFFFFF;
        for (int k = 0; k < 4; k++) {
            const bool counts = pass && !(s.format == D24S8 && (k & 1));
            p.raw[k] = counts ? most : 0;
            p.value[k] = counts;
        }
    };
    const float one = (s.format >> 8 == UINT && s.format != 0x11C) || s.format >> 8 == SINT ? asFloat(1) : 1.0f; // Which a 1 is, except with a stencil
    const bool floats = isFloat(s.format), srgb = s.format == SRGB8, small = s.format == R16 || s.format == R16G16, depth = s.format == D24S8, other = isOther(s.format);
    if (filter & 3) {
        // The 4 texels around the coordinate, each by how close it is
        const bool apartX = cx == 0 && s.width & (s.width - 1), apartY = cy == 0 && s.height & (s.height - 1), cube = s.face >= 0;
        for (int l = 0; l < n; l++) {
            int x0, y0;
            const float inX = cube ? std::min(std::max(u[l], 0.0f), 1.0f) : u[l], inY = cube ? std::min(std::max(v[l], 0.0f), 1.0f) : v[l];
            int fx = rules.between(inX, s.width, cube ? 2 : cx, truncates, x0), fy = rules.between(inY, s.height, cube ? 2 : cy, truncates, y0);
            Texel p[4];
            int apart = 0, missing = -1; // Which sides are cut apart, and which texel a cube's corner doesn't have
            if (cube) {
                // Each face that's read is cut apart
                const bool outX = x0 < 0 || x0 + 1 >= int(s.width), outY = y0 < 0 || y0 + 1 >= int(s.height);
                if (outX && outY) missing = (x0 < 0 ? 0 : 1) + (y0 < 0 ? 0 : 2);
                else if (outX) apart = x0 < 0 ? 4 : 1;
                else if (outY) apart = y0 < 0 ? 5 : 2;
                for (int k = 0; k < 4; k++) {
                    int face = s.face, x = x0 + (k & 1), y = y0 + (k >> 1);
                    if (k == missing) { p[k] = Texel(); continue; }
                    acrossCube(s.width, face, x, y);
                    read(x, y, p[k], int64_t(face - s.face) * int64_t(s.slice));
                }
            }
            else {
                const int x[] = { wrap(x0, s.width, cx, true), wrap(x0 + 1, s.width, cx, true) }, y[] = { wrap(y0, s.height, cy, true), wrap(y0 + 1, s.height, cy, true) };
                for (int k = 0; k < 4; k++) read(x[k & 1], y[k >> 1], p[k]);
                // The same texel twice counts as one. The sums are the same, but not the sign of 0
                if (x[0] == x[1]) fx = 0;
                if (y[0] == y[1]) fy = 0;
                apart = (apartX && x[1] < x[0]) | (apartY && y[1] < y[0]) << 1;
            }
            if (compares) for (int k = 0; k < 4; k++) if (k != missing) becomePassed(p[k], l);
            for (int k = 0; k < 4; k++) {
                const int from = t.sel[k];
                float &to = texel[k][l];
                if (mixes) {
                    if (from > 3) continue;
                    if (missing >= 0) mixes[k].addCorner(addingOf(s, from), p, k, fx, fy, missing, part);
                    else mixes[k].add(addingOf(s, from), p, k, fx, fy, apart, part);
                }
                else if (from > 3) to = from == 5 ? one : 0;
                else if (other || missing >= 0) {
                    const Adding how = addingOf(s, from);
                    Mix one;
                    if (missing >= 0) one.addCorner(how, p, k, fx, fy, missing, 1);
                    else one.add(how, p, k, fx, fy, apart, 1);
                    to = one.result(s, how);
                }
                else if (floats || (srgb && from < 3)) to = Rules::filterFloat({ p[0].value[k], p[1].value[k], p[2].value[k], p[3].value[k] }, fx, fy, srgb,
                    p[0].border | p[1].border << 1 | p[2].border << 2 | p[3].border << 3, apart);
                else if (small) to = Rules::filter16(p[0].raw[k], p[1].raw[k], p[2].raw[k], p[3].raw[k], fx, fy, apart);
                else if (depth && !(from & 1)) to = Rules::filter24(p[0].raw[k], p[1].raw[k], p[2].raw[k], p[3].raw[k], fx, fy, apart);
                else to = rules.filter(p[0].raw[k], p[1].raw[k], p[2].raw[k], p[3].raw[k], fx, fy, apart);
            }
        }
    }
    else for (int l = 0; l < n; l++) {
        Texel p;
        const int modeX = s.face < 0 ? cx : 2, modeY = s.face < 0 ? cy : 2; // Places outside of a cube's face stay on it
        read(wrap(rules.texel(u[l], s.width, modeX, truncates), s.width, modeX, false), wrap(rules.texel(v[l], s.height, modeY, truncates), s.height, modeY, false), p);
        if (compares) becomePassed(p, l);
        if (inOrder && !compares && s.format == RGBA8 && !mixes) {
            // By far the most common
            for (int k = 0; k < 4; k++) texel[k][l] = p.raw[k] / 255.0f;
            continue;
        }
        for (int k = 0; k < 4; k++) {
            const int from = t.sel[k];
            float &to = texel[k][l];
            if (mixes) {
                if (from > 3) continue;
                const Texel single[4] = { p, p, p, p };
                mixes[k].add(addingOf(s, from), single, k, 0, 0, 0, part);
            }
            else if (from > 3) to = from == 5 ? one : 0;
            else if (floats || other || (srgb && from < 3)) to = p.value[k];
            else if (depth) to = float(p.raw[k] / (from & 1 ? 255.0 : 16777215.0));
            else to = p.raw[k] / (small ? 65535.0f : 255.0f);
        }
    }
}

// Two places on different faces of a cube, as if both were on one that goes on: along the edge between the faces, and to it from
// both sides. Fits all of the console's blocks that are on two faces
static void acrossFaces(const float *const (&at)[3], int a, int b, double (&apart)[3]) {
    double places[2][3];
    int main[2], faces[2];
    for (int i = 0; i < 2; i++) {
        const int l = i ? b : a, face = std::min(std::max(int(at[2][l]), 0), 5);
        const double s = at[0][l] * 2.0 - 1, t = at[1][l] * 2.0 - 1;
        const double all[6][3] = { { 1, -t, -s }, { -1, -t, s }, { s, 1, t }, { s, -1, -t }, { s, -t, 1 }, { -s, -t, -1 } };
        memcpy(places[i], all[face], sizeof(places[i]));
        main[i] = face / 2;
        faces[i] = face;
    }
    double d[3];
    for (int k = 0; k < 3; k++) d[k] = fabs(places[1][k] - places[0][k]) / 2;
    if (main[0] == main[1]) { // On opposite ones it's without end
        apart[0] = apart[1] = INFINITY;
        return;
    }
    const int edge = 3 - main[0] - main[1];
    apart[0] = d[edge];
    // Where a sum is exactly the start of a step between levels, 1,579 of the console's blocks tell how it's made: from 1 on, parts have 22
    // bits. Below that it's a bit less between some faces, by the one that the first place is on
    static const uint8_t less[6] = { 0x1C, 0x20, 0x00, 0x33, 0x06, 0x09 };
    const double one = d[(edge + 1) % 3], other = d[(edge + 2) % 3];
    if (one + other >= 1) apart[1] = Rules::cut(one, 22) + Rules::cut(other, 22);
    else apart[1] = one + other - ((less[faces[0]] >> faces[1]) & 1 ? Rules::power(-24) : 0);
}

// How far apart the texels are that a block of 2x2 pixels reads: from the top left one to the one next to it and the one below
struct Spread { double along[2][3]; int sizes[2], narrow; }; // As places are, and their logarithms in 1/64 of texels; then of the shorter side
static Spread spreadOf(const Surface &s, const float *const (&at)[3], int block, int axes) {
    const uint32_t sides[3] = { s.width, s.height, s.depth };
    Spread spread = {};
    for (int way = 0; way < 2; way++) {
        int logs[3] = { Rules::noLog, Rules::noLog, Rules::noLog };
        double apart[3] = {};
        for (int k = 0; k < axes; k++) apart[k] = double(at[k][block + 1 + way]) - at[k][block];
        if (s.dim == 3 && at[2][block] != at[2][block + 1 + way]) acrossFaces(at, block, block + 1 + way, apart);
        for (int k = 0; k < axes; k++) {
            const double d = float(apart[k]);
            spread.along[way][k] = d;
            if (d) logs[k] = Rules::logOf(d) + Rules::logOfSize(sides[k]);
        }
        spread.sizes[way] = Rules::lengthOf(logs[0], logs[1], logs[2]) >> 3;
    }
    // The shorter side is the area between both ways by the longer one, but no more than that
    const int most = std::max(spread.sizes[0], spread.sizes[1]);
    const double area = Rules::areaOf(spread.along[0][0], spread.along[1][1], spread.along[0][1], spread.along[1][0]);
    spread.narrow = area ? std::min(((Rules::logOf(area) + Rules::logOfSize(s.width) + Rules::logOfSize(s.height)) >> 3) - most, most) : Rules::noLog;
    return spread;
}

static void sampleTexture(const Stage &stage, const Fetch &f, Machine &m, int n) {
    if (f.texture >= 16 || f.sampler >= 18) fatal("texture %u with sampler %u", f.texture, f.sampler);
    const Texture &t = stage.textures[f.texture];
    if (!t.valid) fatal("texture %u isn't set", f.texture);
    const Sampler &sampler = stage.samplers[f.sampler];
    const Surface &s = t.whole && !sampler.levels() ? *t.whole : t.surface;
    const bool plain = s.dim == 1 || s.dim == 6;
    const float *at[3] = {}, *reference = nullptr, *asked = nullptr;
    alignas(64) float texel[4][LANES], made[3][LANES], level[LANES];
    for (int k = 0; k < (plain ? 2 : 3); k++) {
        // One side has just the first, but slices are always the third
        if (k == 1 && (s.dim == 0 || s.dim == 4)) { std::fill(made[k], made[k] + n, 0.5f); at[k] = made[k]; continue; }
        if (k == 2 && s.dim == 0) continue;
        if (f.srcSel[k] > 3) fatal("constant texture coordinates");
        at[k] = (const float*)m.r[f.src][f.srcSel[k]];
    }
    if (!plain && s.dim && (s.dim == 2) != !(f.whole & 4)) fatal("slices as a part of the depth, or a depth in slices");
    if (f.op & 8) {
        if (f.srcSel[3] > 3) fatal("comparing depths with a constant");
        reference = (const float*)m.r[f.src][f.srcSel[3]];
    }
    const bool gives = f.op == GET_LEVEL; // Just the level is asked for
    const int how = gives ? 0 : f.op & 7, magnify = sampler.filter(), minify = sampler.minFilter(), across = sampler.across();
    if (how == 1 || how == 2) {
        if (reference) fatal("a level given with a depth to compare");
        std::fill(level, level + n, f.srcSel[3] == 5 ? 1.0f : 0.0f);
        asked = f.srcSel[3] > 3 ? level : (const float*)m.r[f.src][f.srcSel[3]];
    }

    // Which level each pixel reads. All that matters is whether it's the first, unless there are others
    const bool several = t.levels || magnify != minify || magnify & 4;
    if (plain && !several && !gives) sampleSurface(t, s, magnify, sampler, f, at[0], at[1], reference, n, texel);
    else {
        const int levels = t.levels ? int(t.levels->size()) : 1;
        auto given = [](float v) { return v == v ? rint(std::min(std::max(double(v), -100.0), 100.0) * 64) / 64 : 0; }; // Halves go to the even one
        if (s.dim == 3) for (int k = 0; k < 2; k++) { // Those have places from 1 to 2 on each face
            for (int l = 0; l < n; l++) made[k][l] = at[k][l] - 1;
            at[k] = made[k];
        }
        for (int l = 0; l < n; l++) {
            double by = 0;
            // With an anisotropic filter, places along the longer way, as many as it's longer than the shorter side
            Rules::Along along = { 1, { 0 }, { 16 }, 0 };
            double reach[2] = {};
            if (several || gives) {
                if (how == 1) by = given(asked[l]);
                else if (how != 3 && m.blocks) {
                    const Spread spread = spreadOf(s, at, l & ~3, s.dim == 2 ? 3 : 2);
                    const int longer = spread.sizes[1] > spread.sizes[0];
                    int apart = spread.sizes[longer];
                    if ((minify | magnify) & 4 && apart > Rules::noLog / 16) {
                        const int level = std::max(std::min(spread.narrow + sampler.widened(), apart), apart - 64 * sampler.ratio());
                        along = Rules::alongOf(apart > 0 ? apart - std::max(level, 0) : 0);
                        for (int k = 0; k < 2; k++) reach[k] = spread.along[longer][k];
                        apart = level;
                    }
                    by = apart / 64.0 + (how == 2 ? given(asked[l]) : 0);
                }
                if (how != 3) by += sampler.bias() + f.bias / 16.0;
                if (gives) texel[0][l] = texel[2][l] = by;
                by = std::min(std::max(by, sampler.least()), sampler.most());
            }
            if (gives) {
                texel[1][l] = texel[3][l] = std::min(std::max(by, 0.0), levels - 1.0);
                continue;
            }
            const int filter = (by > 0 ? minify : magnify) & 3;
            // Up to two levels with up to two slices each, by how close they are
            struct { const Surface *level; int slice, weight; } parts[4];
            int count = 0;
            const int steps = int(std::min(std::max(by, 0.0), levels - 1.0) * 64);
            const int first = sampler.levels() == 0 ? 0 : sampler.levels() == 1 ? (steps + 32) >> 6 : steps >> 6, beside = sampler.levels() == 2 ? sampler.closerLevel(steps & 63) : 0;
            for (int i = 0; i < (beside ? 2 : 1); i++) {
                const Surface &from = t.levels && sampler.levels() ? (*t.levels)[first + i] : s;
                const int weight = beside ? (i ? beside : 64 - beside) : 64;
                if (plain || !s.dim) parts[count++] = { &from, 0, weight * 64 };
                else if (s.dim == 2) {
                    if (across == 2 || (!across && filter & 3)) { // Without a filter of its own, slices have the one for the sides
                        int slice;
                        const int z = sampler.closerSlice(rules.between(at[2][l], from.depth, sampler.clamp(2), sampler.truncates(), slice));
                        const int near = wrap(slice, from.depth, sampler.clamp(2), true), far = wrap(slice + 1, from.depth, sampler.clamp(2), true);
                        if (near == far || !z) parts[count++] = { &from, near, weight * 64 };
                        else {
                            parts[count++] = { &from, near, weight * (64 - z) };
                            parts[count++] = { &from, far, weight * z };
                        }
                    }
                    else parts[count++] = { &from, wrap(rules.texel(at[2][l], from.depth, sampler.clamp(2), sampler.truncates()), from.depth, sampler.clamp(2), false), weight * 64 };
                }
                else parts[count++] = { &from, int(std::min(std::max(floor(rint(double(float(double(at[2][l]) + t.first)) * 64) / 64) - t.first, 0.0), from.depth - 1.0)), weight * 64 };
            }
            Mix mixes[4];
            for (int i = count; i--;) for (int time = 0; time < along.count; time++) { // The last level or slice first, which only matters for floats
                Surface from = *parts[i].level;
                from.nothing = parts[i].slice < 0;
                if (!from.nothing) {
                    const uint32_t offset = parts[i].slice * from.slice;
                    from.image += offset;
                    if (from.copy) from.copy += offset;
                }
                if (from.dim == 3) from.face = parts[i].slice % 6;
                float one[4][LANES];
                const float x = Rules::placeOf(at[0][l], along.at(time, reach[0])), y = Rules::placeOf(at[1][l], along.at(time, reach[1])), with = reference ? reference[l] : 0;
                sampleSurface(t, from, filter, sampler, f, &x, &y, &with, 1, one, count * along.count > 1 ? mixes : nullptr, parts[i].weight * along.weights[time] / 65536.0);
                for (int k = 0; k < 4 && count * along.count == 1; k++) texel[k][l] = one[k][0];
            }
            if (count * along.count > 1) for (int k = 0; k < 4; k++) {
                if (t.sel[k] > 3) texel[k][l] = t.sel[k] == 5 ? 1.0f : 0.0f;
                else texel[k][l] = mixes[k].result(s, addingOf(s, t.sel[k]));
            }
        }
    }
    for (int k = 0; k < 4; k++) {
        int sel = f.dstSel[k];
        if (sel < 4) memcpy(m.r[f.dst][k], texel[sel], n * 4);
        else if (sel < 6) for (int l = 0; l < n; l++) m.r[f.dst][k][l] = sel == 5 ? asBits(1.0f) : 0;
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Drawing

struct ShadedVertex {
    float position[4];
    float params[8][4];
    float size; // Of a point, if the shader gives it
    int layer; // The slice it's drawn to, the same way
    int32_t x, y; // In 1/256 of a pixel
    float z, rw; // On the screen, and 1/W
    int outside; // A bit for each side of the view it's beyond, then for depths below and above
    bool clipped; // Whether what it's part of has to be cut before it can be on the screen
    float part[3]; // Of each corner of the polygon it was cut from. Values are worked out from those, never where it's cut
};

static bool compare(int func, uint32_t a, uint32_t b) {
    return ((func & 1) && a < b) || ((func & 2) && a == b) || ((func & 4) && a > b);
}

static uint8_t stencilOp(int op, uint8_t value, uint8_t ref) {
    switch (op) {
        case 0: return value;
        case 1: return 0;
        case 2: return ref;
        case 3: return value == 255 ? 255 : value + 1;
        case 4: return value ? value - 1 : 0;
        case 5: return ~value;
        case 6: return value + 1;
        default: return value - 1;
    }
}

// A thread pool that has each worker draw its own rows, so what's drawn to a pixel stays in order
struct Pool {
    std::vector<std::thread> threads;
    std::mutex mutex;
    std::condition_variable start, done;
    const std::function<void(int, int)> *work = nullptr;
    uint64_t generation = 0;
    int remaining = 0, count = 1;

    void init(int workers) {
        count = std::max(workers, 1);
        for (int i = 1; i < count; i++) {
            threads.emplace_back([this, i] {
                fesetenv(FE_DFL_DISABLE_DENORMS_ENV);
                uint64_t seen = 0;
                while (true) {
                    const std::function<void(int, int)> *job;
                    {
                        std::unique_lock<std::mutex> lock(mutex);
                        start.wait(lock, [&] { return generation != seen; });
                        seen = generation;
                        job = work;
                    }
                    (*job)(i, count);
                    std::lock_guard<std::mutex> lock(mutex);
                    if (!--remaining) done.notify_one();
                }
            });
            threads.back().detach();
        }
    }
    void run(const std::function<void(int, int)> &job, bool parallel) {
        if (!parallel || count == 1) {
            job(0, 1);
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            work = &job;
            remaining = count - 1;
            generation++;
        }
        start.notify_all();
        job(0, count);
        std::unique_lock<std::mutex> lock(mutex);
        done.wait(lock, [&] { return !remaining; });
    }
};
static Pool *pool;

struct Input { bool flat, linear, used; int param; };

// The GPU keeps the colors of a pixel's samples in numbered places, and which one each sample has. What's drawn takes the first that no
// other sample has, unless it depends on what's there: then each color that's covered changes where it is, and only what's covered of one
// that isn't all goes to another. Only the averages of floats depend on it, as they add each place once, from the last to the first.
// 2 bits for each sample. Fits all the 6,502 pixels that can tell of 36 pictures from the console
static std::unordered_map<uint32_t, std::vector<uint8_t>> places;
static uint8_t *placesOf(const Surface &s) {
    if (s.samples < 2 || s.format >> 8 != FLOAT || !s.image) return nullptr;
    std::vector<uint8_t> &all = places[s.image];
    all.resize(size_t(s.pitch) * s.height);
    return all.data();
}
static void takePlace(uint8_t &places, uint8_t mask, int samples, bool blend) {
    uint8_t taken = 0, first = 0;
    if (blend) {
        uint8_t covered[4] = {}, left = 0;
        for (int s = 0; s < samples; s++) {
            const int place = (places >> (s * 2)) & 3;
            taken |= 1 << place;
            if (mask & (1 << s)) covered[place] |= 1 << s;
            else left |= 1 << place;
        }
        for (int i = 0; i < 4; i++) if (covered[i] && left & (1 << i)) {
            for (first = 0; taken & (1 << first);) first++;
            taken |= 1 << first;
            for (int s = 0; s < samples; s++) if (covered[i] & (1 << s)) places = (places & ~(3 << (s * 2))) | first << (s * 2);
        }
        return;
    }
    for (int s = 0; s < samples; s++) if (!(mask & (1 << s))) taken |= 1 << ((places >> (s * 2)) & 3);
    while (taken & (1 << first)) first++;
    for (int s = 0; s < samples; s++) if (mask & (1 << s)) places = (places & ~(3 << (s * 2))) | first << (s * 2);
}

struct DrawInfo {
    const State *state;
    std::shared_ptr<Program> ps;
    Input inputs[32];
    int inputCount;
    uint32_t shaderMask;
    int left, top, right, bottom, samples;
    bool shade; // Whether the pixel shader can change anything
    bool early = false, late = false; // Whether pixels that are dropped still change depths and stencils, and whether ones that fail are shaded
    bool masked; // Whether some samples are never drawn
    bool trace;
    Shared *shared = nullptr; // What pixels write to, if they do
    uint8_t *places[2] = {}; // Where the samples' colors are, for the targets that need it
    bool blocks; // Whether all 4 pixels of a block have to be shaded, as the levels that textures are read from depend on them
    bool grouped; // Whether the shader depends on which pixels a console runs together
    bool tested; // And whether those had all their tests before
};

// A triangle or line set up for drawing: its edges, in 1/256-pixel units, and its vertices' weights
struct Setup {
    const ShadedVertex *v[3]; // The first is the one weights count from. A line has the corners its values come from
    const ShadedVertex *from[3]; // Where values come from, which are others when it was cut
    double start[2], startOver[2]; // The second and third weights at the first vertex, and those over W
    int64_t a[4], b[4], c[4]; // Edge k is a*x + b*y + c, positive inside
    bool owns[4]; // Whether pixels exactly on an edge are its
    int edges;
    bool line;
    bool xMajor, ownsLeast; // Of a line: its longer axis, and which end of its part of the other one has the pixels exactly there
    int first, last; // The pixels a line starts and ends at along its longer axis, the lower one first
    int64_t least, most; // The part of the other axis it takes up
    int64_t half; // Of a line's width, or of a point's longer side
    Rules::Slopes slopes[2]; // How the second and third vertices' weights change with each pixel
    Rules::Slopes over[3]; // The same for the weights over W, and 1/W
    Rules::DepthSlopes depth; // And the depth, in steps of 2^-24
    bool perspective;
    bool back = false; // Whether it's the back of a polygon
    double offset = 0; // What's added to the depth
    int layer = 0; // The slice it goes to
    const ShadedVertex *whole; // The vertex that values which don't change come from
};

struct Batch {
    int n = 0;
    int x[LANES], y[LANES];
    uint8_t cover[LANES]; // Samples that are covered, and passed the tests if they came first
    uint8_t passed[LANES]; // Those that passed, also when the others have something to do
    bool whole[LANES]; // Whether they're tested when the shader drops them
    double shade[2][2][LANES]; // The second and third vertices' weights, with perspective and without
    uint32_t depth[LANES][4];
    const Setup *of[LANES]; // Whose each is, when there can be more than one's
};

struct Worker {
    Machine m;
    Batch batch;
    uint64_t passed = 0; // Samples that passed the tests
    // Which samples were written of the pixels that copies of depths take from later, by their column
    struct Written { const Setup *setup; uint32_t draw; int y; uint8_t samples; };
    std::vector<Written> written;
    // And what the first sample of each was before this draw, with the last shape that changed it
    struct Changed { const Setup *setup; uint32_t draw; int y; uint32_t depth; uint8_t stencil; };
    std::vector<Changed> changed;
};
static std::vector<std::unique_ptr<Worker>> workers;

static bool isDepth(uint32_t format) { return format == R16 || format == D24S8 || format == 0x811 || format == R32F || format == 0x81C; }

struct DepthPlace {
    // Where a depth and its stencil are: the lowest bits are the depth's, and the stencil is right after, if there's one
    uint8_t *at;
    uint32_t format;
    DepthPlace(const Surface &s, int x, int y, int sample) : at(s.at(x, y, sample)), format(s.format) {}
    DepthPlace(const Surface &s, uint8_t *at) : at(at), format(s.format) {}
    uint32_t depth() const {
        uint32_t v;
        if (format == R16) return at[0] | at[1] << 8;
        memcpy(&v, at, 4);
        return (format & 0x3F) == D24S8 ? v & 0xFFFFFF : v;
    }
    uint8_t stencil() const { return (format & 0x3F) == D24S8 ? at[3] : format == 0x81C ? at[4] : 0; }
    void set(uint32_t depth, uint8_t stencil) {
        if (format == R16) { at[0] = depth; at[1] = depth >> 8; return; }
        if ((format & 0x3F) == D24S8) depth |= uint32_t(stencil) << 24;
        else if (format == 0x81C) at[4] = stencil;
        memcpy(at, &depth, 4);
    }
};
static bool depthPasses(int func, uint32_t format, uint32_t a, uint32_t b) {
    return format == R32F || format == 0x81C ? compare(func, asFloat(a), asFloat(b)) : compare(func, a, b);
}

static Rules::Factor blendFactor(int mode, int k, const float *src, const float *dst, const float *constant) {
    auto plain = Rules::Factor::plain, inverse = Rules::Factor::minus;
    switch (mode) {
        case 0: return plain(0);
        case 1: return { 1, 0, false, true };
        case 2: return plain(src[k]);
        case 3: return inverse(src[k]);
        case 4: return plain(src[3]);
        case 5: return inverse(src[3]);
        case 6: return plain(dst[3]);
        case 7: return inverse(dst[3]);
        case 8: return plain(dst[k]);
        case 9: return inverse(dst[k]);
        case 13: return plain(constant[k]);
        case 14: return inverse(constant[k]);
        default: fatal("unknown blend mode %d", mode);
    }
}

static uint32_t storedBits(uint32_t format, int k, float v, bool averaged) {
    // A channel as the format has it, from what the shader gives, or what was blended or averaged
    const uint32_t kind = format >> 8;
    const int bits = layoutOf(format).bits[k];
    const uint32_t all = uint32_t((uint64_t(1) << bits) - 1), half = all >> 1;
    if (kind == UINT) return std::min(asBits(v), all);
    if (kind == SINT) return uint32_t(std::min<int64_t>(std::max<int64_t>(int32_t(asBits(v)), -int64_t(half) - 1), half)) & all;
    if (kind == FLOAT) return bits == 32 ? asBits(v) : toFloat(v, bits);
    if (!(v == v)) return 0;
    if (kind == SNORM && !(averaged && signIgnored(format))) return uint32_t(Rules::stored(std::min(std::max(v, -1.0f), 1.0f), half)) & all;
    const float within = std::min(std::max(v, 0.0f), 1.0f);
    return kind == SRGB && k < 3 ? Rules::toSrgb(within) : uint32_t(Rules::stored(within, all));
}

static void storeOther(const Surface &s, const float *color, uint32_t mask, bool averaged, uint8_t *p) {
    const Layout &l = layoutOf(s.format);
    for (int k = 0; k < l.channels; k++) {
        const int c = isTurned(s.format) ? 3 - k : k; // Which of the shader's
        if (!(mask & (1 << c))) continue;
        const uint32_t v = storedBits(s.format, k, color[c], averaged);
        const int from = l.shift[k] / 8, bytes = (l.shift[k] + l.bits[k] + 7) / 8 - from, by = l.shift[k] & 7;
        uint64_t word = 0;
        memcpy(&word, p + from, bytes);
        const uint64_t those = ((uint64_t(1) << l.bits[k]) - 1) << by;
        word = (word & ~those) | (uint64_t(v) << by);
        memcpy(p + from, &word, bytes);
    }
}

static bool takesAll(uint32_t format) {
    // Formats of 16 bits or more a channel get all of the shader's bits, and the others and 16-bit floats 12, as Cemu's GX2 asks for
    const uint32_t kind = format >> 8, bits = layoutOf(format).bits[0];
    return kind == UINT || kind == SINT || (bits >= 16 && !(kind == FLOAT && bits == 16));
}

static float depthValue(uint32_t format, uint32_t depth) {
    return format == R32F || format == 0x81C ? asFloat(depth) : format == 0x811 ? Rules::fromDepthFloat24(depth) : float(depth / (format == R16 ? 65535.0 : 16777215.0));
}

static void copyDepth(const State &state, int x, int y, int sample, bool other, const Worker::Changed *changed, float *color) {
    // What GX2's special states that copy depths make of a color: the first two channels are the depth and the stencil as they're left
    // by the tests, as a float and a whole number
    const uint32_t format = state.color[0].format;
    const bool all = (format & 0x3F) == D24S8 || takesAll(format);
    const int in = (y & 1) * 2 + (x & 1);
    if (!all && in == 3) return;
    const bool next = !all && in == 2;
    const DepthPlace from(state.depth, next ? x + 1 : x, next ? y - 1 : y, next && !other ? 0 : sample);
    const float depth = depthValue(from.format, from.depth());
    // Without stencils there the shader's own channel stays
    const bool stencils = (from.format & 0x3F) == D24S8 || from.format == 0x81C;
    if (all) {
        color[0] = depth;
        if (stencils) color[1] = asFloat(uint32_t(from.stencil()));
        return;
    }
    // Colors with 12 bits of mantissa take up 18 each, so 72 a pixel, but these two are still put at every 128 bits of a 2x2, with 32
    // each. Those of the first pixel are all in it, those of the second at its end and in the third, and the others' are lost.
    // Where the second one has no such sample in the same shape, it's its first. The console often gets what that was before then, if
    // less than about 6 blocks were drawn since it changed, but not always
    if (next && !other && changed && (asBits(depthValue(from.format, changed->depth)) >> 16 != asBits(depth) >> 16 || (stencils && changed->stencil != from.stencil())))
        fatal("copying depths next to an edge, where what a console gets depends on its timing");
    unsigned __int128 bits = 0;
    for (int k = 0; k < 4; k++) bits |= (unsigned __int128)(Rules::float18(color[k])) << (k * 18);
    auto put = [&](uint32_t value, int at, int count) {
        const unsigned __int128 those = ((unsigned __int128)(1) << count) - 1;
        bits = (bits & ~(those << at)) | ((unsigned __int128)(value) & those) << at;
    };
    if (in == 0) put(asBits(depth), 0, 32);
    else if (in == 1) put(asBits(depth), 56, 16);
    else put(asBits(depth) >> 16, 0, 16);
    if (stencils && in != 1) put(from.stencil(), in ? 16 : 32, 32);
    for (int k = 0; k < 4; k++) color[k] = Rules::fromFloat18(uint32_t(bits >> (k * 18)) & 0x3FFFF);
}

static __attribute__((noinline)) void copySample(const State &state, const Worker &worker, const Setup *setup, uint32_t draw, int x, int y, int s, float *color) {
    // The same for a sample that was just drawn. With multisampling off all get the first one's, even if that one failed
    const bool own = !state.regs[0x293] || (state.regs[0x293] & 1);
    // The pixel up and to the right, which the third of a 2x2 takes from
    const Worker::Written *next = size_t(x + 1) < worker.written.size() ? &worker.written[x + 1] : nullptr;
    const bool other = next && next->setup == setup && next->draw == draw && next->y == y - 1 && (next->samples >> s) & 1;
    const Worker::Changed *changed = size_t(x + 1) < worker.changed.size() ? &worker.changed[x + 1] : nullptr;
    if (changed && (changed->draw != draw || changed->y != y - 1 || (changed->setup == setup && (!own || !s)))) changed = nullptr;
    copyDepth(state, x, y, own ? s : 0, other, changed, color);
}

static void writeOther(const State &state, int target, const float *color, bool blend, uint32_t mask, uint8_t *p) {
    // Any format that has no way of its own below
    const Surface &s = state.color[target];
    const Layout &l = layoutOf(s.format);
    const uint32_t kind = s.format >> 8;
    if (l.block > 1) fatal("drawing to compressed format %X", s.format);
    const bool whole = kind == UINT || kind == SINT;
    // The console loses some of what's drawn over something else here, 8 pixels at a time and never the same ones
    if (blend && !whole && s.bytes < 4 && (s.tileMode == 1 || s.tileMode == 16)) fatal("blending in rows of %d bytes a pixel, which the console gets wrong", s.bytes);
    float src[4];
    const bool full = takesAll(s.format);
    const float least = kind == NORM || kind == SRGB ? 0 : -1;
    auto taken = [&](float v) {
        if (!whole && kind != FLOAT) v = v == v ? std::min(std::max(v, least), 1.0f) : 0.0f;
        if (!full && std::isfinite(v) && v) v = float(Rules::cut(v, 12));
        // These floats have 6 bits of exponent: the console's blends of any size fit just these limits
        if (!full && std::isfinite(v)) v = fabsf(v) < 0x1p-30f ? copysignf(0, v) : std::min(std::max(v, -0x1.ffep31f), 0x1.ffep31f);
        return v;
    };
    for (int k = 0; k < 4; k++) src[k] = taken(color[k]);
    if (blend && !whole) {
        const State::Blend &b = state.blend[target];
        Texel before;
        readTexel(s, 0, 0, p, before);
        float dst[4], after[4], constant[4];
        for (int k = 0; k < 4; k++) {
            const int c = isTurned(s.format) ? 3 - k : k;
            dst[k] = k >= l.channels ? (k == 3 ? 1.0f : 0.0f) : numberOf(s.format, before, c, false);
            constant[k] = taken(state.blendColor[k]);
        }
        for (int k = 0; k < 4; k++) {
            const bool alpha = k == 3 && b.separate;
            after[k] = Rules::blend(alpha ? b.opA : b.op, src[k], blendFactor(alpha ? b.srcA : b.src, k, src, dst, constant), dst[k],
                blendFactor(alpha ? b.dstA : b.dst, k, src, dst, constant), full);
        }
        memcpy(src, after, sizeof(src));
    }
    storeOther(s, src, mask, false, p);
}

static void writeColor(const State &state, int target, const float *color, uint32_t mask, uint8_t *p) {
    const Surface &s = state.color[target];
    float src[4] = { color[0], color[1], color[2], color[3] };
    bool blend = (state.blendEnable >> target) & 1;
    if (state.logicOp != 0xCC && (blend || s.format != RGBA8)) fatal("logic operation %02X with blending or format %X", state.logicOp, s.format);
    if ((s.format & 0x3F) == D24S8) {
        // The first channel, cut when it's for depths that are floats, and a whole number of up to 8 bits. They're never blended
        DepthPlace at(s, p);
        const uint32_t depth = s.format == D24S8 ? rules.depth24(src[0]) : uint32_t(std::min(std::max(double(src[0]), 0.0), 1.0) * 0xFFFFFF);
        at.set(mask & 1 ? depth : at.depth(), mask & 2 ? std::min(asBits(src[1]), 255u) : at.stencil());
        return;
    }
    if (s.format == RGBA8 || (s.format == R8 && !blend)) {
        for (int k = 0; k < 4; k++) src[k] = src[k] > 0 ? (src[k] < 1 ? rules.exportColor(src[k]) : 1.0f) : 0.0f;
        if (blend) {
            uint8_t before[4], after[4];
            memcpy(before, p, 4);
            const State::Blend &b = state.blend[target];
            float dst[4], constant[4];
            for (int k = 0; k < 4; k++) dst[k] = Rules::stored8(before[k]);
            for (int k = 0; k < 4; k++) constant[k] = rules.exportColor(state.blendColor[k] > 0 ? std::min(state.blendColor[k], 1.0f) : 0.0f);
            for (int k = 0; k < 4; k++) {
                bool alpha = (k == 3 && b.separate);
                int op = alpha ? b.opA : b.op;
                after[k] = Rules::blended8(Rules::blend(op, src[k], blendFactor(alpha ? b.srcA : b.src, k, src, dst, constant), dst[k],
                    blendFactor(alpha ? b.dstA : b.dst, k, src, dst, constant), false));
            }
            for (int k = 0; k < 4; k++) if (mask & (1 << k)) p[k] = after[k];
        }
        else for (int k = 0; k < s.bytes; k++) if (mask & (1 << k)) {
            const uint8_t from = rules.unorm8(src[k]), before = p[k], op = state.logicOp;
            p[k] = op == 0xCC ? from : (op & 8 ? from & before : 0) | (op & 4 ? from & ~before : 0) | (op & 2 ? ~from & before : 0) |
                (op & 1 ? ~from & ~before : 0);
        }
        return;
    }
    if (blend || isOther(s.format) || s.format == SRGB8) writeOther(state, target, color, blend, mask, p);
    else if (s.format == R32G32F || s.format == RGBA32F || s.format == R32F) {
        for (int k = 0; k < s.bytes / 4; k++) if (mask & (1 << k)) memcpy(p + k * 4, &src[k], 4);
    }
    else if (s.format == R16G16 || s.format == R16) {
        for (int k = 0; k < s.bytes / 2; k++) {
            if (!(mask & (1 << k))) continue;
            uint16_t v = rules.unorm16(src[k]);
            memcpy(p + k * 2, &v, 2);
        }
    }
    else fatal("unknown target format %X", s.format);
}

static uint8_t afterStencil(const State &state, const State::Stencil &st, bool pass, bool zPass, uint8_t stencil) {
    if (!state.stencilTest) return stencil;
    return (stencil & ~st.write) | (stencilOp(!pass ? st.fail : zPass ? st.pass : st.zFail, stencil, st.ref) & st.write);
}

template <bool GROUPED = false>
static void finishBatch(const DrawInfo &draw, const Setup &one, Worker &worker) {
    Batch &batch = worker.batch;
    Machine &m = worker.m;
    const State &state = *draw.state;
    int n = batch.n;
    if (!n) return;
    batch.n = 0;
    if (draw.shade) {
        // Interpolate what the shader takes, then run it
        for (int l0 = 0, l1 = n; l0 < n; l0 = l1, l1 = n) {
        const Setup &setup = GROUPED ? *batch.of[l0] : one;
        if (GROUPED) for (l1 = l0; l1 < n && batch.of[l1] == &setup; ) l1++;
        for (int i = 0; i < draw.inputCount; i++) {
            const Input &in = draw.inputs[i];
            float *to[4] = { (float*)m.r[i][0], (float*)m.r[i][1], (float*)m.r[i][2], (float*)m.r[i][3] };
            for (int k = 0; k < 4; k++) {
                float p0 = setup.from[0]->params[in.param][k];
                if (in.flat) {
                    std::fill(to[k] + l0, to[k] + l1, setup.whole->params[in.param][k]);
                    continue;
                }
                double d1 = Rules::difference(setup.from[1]->params[in.param][k], p0);
                double d2 = Rules::difference(setup.from[2]->params[in.param][k], p0);
                const auto &w = batch.shade[in.linear];
                for (int l = l0; l < l1; l++) to[k][l] = Rules::interpolate(p0, d1, d2, w[0][l], w[1][l]);
            }
        }
        }
        m.blocks = draw.blocks;
        m.shared = draw.shared;
        m.cover = batch.passed;
        m.grouped = GROUPED;
        runProgram(*draw.ps, state.pixel, m, n, [](const VertexFetch*) { fatal("a pixel shader reads vertices"); });
    }
    else memset(m.dead, 0, n);

    const bool copies = state.regs[0x343] & 4; // GX2's special states that copy depths
    for (int l = 0; l < n; l++) {
        const Setup &setup = GROUPED ? *batch.of[l] : one;
        const State::Stencil &st = state.stencils[setup.back && state.backStencil];
        int x = batch.x[l], y = batch.y[l];
        bool traced = draw.trace && x == traceX && y == traceY;
        float color[2][4];
        if (draw.shade) for (int t = 0; t < 2; t++) for (int k = 0; k < 4; k++) color[t][k] = asFloat(m.outColor[t][k][l]);
        if (traced && draw.shade) {
            fprintf(stderr, "  shaded %.9g %.9g %.9g %.9g | %.9g %.9g%s\n", color[0][0], color[0][1], color[0][2],
                color[0][3], color[1][0], color[1][1], m.dead[l] ? " killed" : "");
        }
        if (m.dead[l] && !(draw.early && batch.whole[l])) continue;
        if (state.alphaTest) {
            float a = color[0][3];
            // Compared as integers in the floats' order, since the threads here flush the smallest floats and the console doesn't
            auto order = [](float f) { int32_t i = int32_t(asBits(f)); return i < 0 ? -(i & 0x7FFFFFFF) : i; };
            int32_t with = order(state.alphaRef), alpha = order(a);
            bool pass = !std::isnan(a) && (((state.alphaFunc & 1) && alpha < with) || ((state.alphaFunc & 2) && alpha == with) ||
                ((state.alphaFunc & 4) && alpha > with));
            if (!pass) {
                if (traced) fprintf(stderr, "  dropped by the alpha test\n");
                continue;
            }
        }
        if (state.alphaToMask & 1) batch.cover[l] &= rules.alphaSamples(color[0][3], ((state.alphaToMask >> (8 + ((y & 1) * 2 + (x & 1)) * 2)) & 3) * 2 + ((state.alphaToMask >> 16) & 1), draw.samples);
        uint8_t drawn[2] = {};
        for (int s = 0; s < draw.samples; s++) {
            if (!(batch.cover[l] & (1 << s))) continue;
            if ((state.zTest || state.stencilTest) && !(GROUPED && draw.tested)) {
                DepthPlace stored(state.depth, x, y, s);
                uint32_t z = stored.depth(), value = draw.ps->depth && !m.dead[l] ? rules.depthOf(stored.format, std::min(std::max(asFloat(m.outDepth[0][l]), state.zMin), state.zMax)) : batch.depth[l][s];
                uint8_t stencil = stored.stencil();
                bool pass = !state.stencilTest || compare(st.func, uint32_t(st.ref & st.mask), uint32_t(stencil & st.mask));
                bool zPass = !state.zTest || depthPasses(state.zFunc, stored.format, value, z);
                const uint8_t after = afterStencil(state, st, pass, zPass, stencil);
                if (traced) fprintf(stderr, "  sample %d depth %06X over %06X %s, stencil %02X to %02X %s\n", s, value, z,
                    zPass ? "passes" : "fails", stencil, after, pass ? "passes" : "fails");
                bool written = pass && zPass && state.zTest && state.zWrite;
                stored.set(written ? value : z, after);
                if (copies && !s && !(y & 1) && (x & 1)) {
                    if (worker.changed.size() <= size_t(x)) worker.changed.resize(x + 1);
                    Worker::Changed &here = worker.changed[x];
                    if (here.draw != drawCount || here.y != y) here = { &setup, drawCount, y, z, stencil };
                    here.setup = &setup;
                }
                if (!pass || !zPass) continue;
            }
            worker.passed++; // Also for those that are dropped after their tests
            if (copies) {
                if (worker.written.size() <= size_t(x)) worker.written.resize(x + 1);
                Worker::Written &here = worker.written[x];
                if (here.setup != &setup || here.draw != drawCount || here.y != y) here = { &setup, drawCount, y, 0 };
                here.samples |= 1 << s;
            }
            if (!draw.shade || m.dead[l]) continue;
            for (int t = 0; t < 2; t++) {
                uint32_t mask = state.channels[t] & (draw.shaderMask >> (t * 4)) & 15;
                if (!mask || !state.colorWrite || !state.color[t].image) continue;
                if (x >= int(state.color[t].width) || y >= int(state.color[t].height)) continue;
                uint8_t *p = state.color[t].at(x, y, s);
                if (draw.places[t]) drawn[t] |= 1 << s;
                const float *from = color[t];
                float with[4];
                if (copies && !t) {
                    memcpy(with, from, sizeof(with));
                    copySample(state, worker, &setup, drawCount, x, y, s, with);
                    from = with;
                }
                writeColor(state, t, from, mask, p);
                if (traced) {
                    fprintf(stderr, "  target %d sample %d now", t, s);
                    for (int k = 0; k < state.color[t].bytes; k++) fprintf(stderr, " %02X", p[k]);
                    fprintf(stderr, "\n");
                }
            }
        }
        for (int t = 0; t < 2; t++) if (drawn[t]) {
            uint8_t &places = draw.places[t][y * state.color[t].pitch + x];
            // Writing only some of the channels is like blending
            const bool reads = (state.blendEnable >> t) & 1 ||
                ~(state.channels[t] & (draw.shaderMask >> (t * 4))) & ((1 << layoutOf(state.color[t].format).channels) - 1);
            // The state that copies the depths of each sample draws them one after the other
            if (copies && state.regs[0x293] & 0x20000) for (int s = 0; s < draw.samples; s++) { if (drawn[t] & (1 << s)) takePlace(places, 1 << s, draw.samples, false); }
            else takePlace(places, drawn[t], draw.samples, reads);
        }
    }
}

static bool alongLine(const Setup &setup, int x, int y) {
    // Whether a pixel is between a line's first and last, and its center in the part of the minor axis the line takes up
    int along = setup.xMajor ? x : y;
    int64_t beside = (setup.xMajor ? y : x) * 256 + 128;
    return along >= setup.first && along <= setup.last && (setup.ownsLeast ? beside >= setup.least && beside < setup.most :
        beside > setup.least && beside <= setup.most);
}

static int cornerOf(const Setup &setup) {
    // Where a console starts to go over a triangle, 1 for the right and 2 for the bottom. That's its leftmost vertex if it has one edge on
    // the left, and its rightmost one if it has two, which always is the first or last one down too. What's level counts as if it was turned
    // a little: edges at the top are on the left, and of two vertices the lower one is more to the right. From triangles of any kind on a console
    if (setup.line) return (setup.b[0] < 0) | (setup.a[0] > 0) << 1; // From their first end
    if (setup.edges != 3) { // Rectangles from their first vertex, and points from the top left
        bool right = false, below = false;
        for (const ShadedVertex *v : setup.v) { right |= v->x < setup.v[0]->x; below |= v->y < setup.v[0]->y; }
        return right | below << 1;
    }
    int left = 0, start = 0;
    for (int e = 0; e < 3; e++) left += setup.a[e] > 0 || (!setup.a[e] && setup.b[e] > 0);
    auto before = [&](int i, int j) { const ShadedVertex &p = *setup.v[i], &q = *setup.v[j]; return p.x < q.x || (p.x == q.x && p.y < q.y); };
    for (int k = 1; k < 3; k++) if (left > 1 ? before(start, k) : before(k, start)) start = k;
    bool top = true;
    for (int k = 0; k < 3; k++) top &= setup.v[k]->y > setup.v[start]->y || (setup.v[k]->y == setup.v[start]->y && setup.v[k]->x <= setup.v[start]->x);
    return (left > 1) | !top << 1;
}

template <bool GROUPED = false>
static void drawSetup(const DrawInfo &draw, const Setup &setup, Worker &worker, int part, int parts) {
    // Go over the pixels whose centers or samples can be inside, in the rows this worker has
    const State &state = *draw.state;
    int32_t minX = INT32_MAX, minY = INT32_MAX, maxX = INT32_MIN, maxY = INT32_MIN;
    int margin = setup.half ? int(setup.half) * 2 + 256 : 0; // Corners of lines can be on the other side of their ends
    for (const ShadedVertex *v : setup.v) {
        minX = std::min(minX, v->x); maxX = std::max(maxX, v->x);
        minY = std::min(minY, v->y); maxY = std::max(maxY, v->y);
    }
    int left = std::max(draw.left, ((minX - margin) >> 8) - 1), right = std::min(draw.right, ((maxX + margin) >> 8) + 2);
    int top = std::max(draw.top, ((minY - margin) >> 8) - 1), bottom = std::min(draw.bottom, ((maxY + margin) >> 8) + 2);
    if (left >= right || top >= bottom) return;
    Batch &batch = worker.batch;
    if (!GROUPED) batch.n = 0;
    int64_t sx[4] = { 128, 128, 128, 128 }, sy[4] = { 128, 128, 128, 128 };
    const bool whole = state.regs[0x293] && !(state.regs[0x293] & 1); // Samples are all in the middle
    if (draw.samples > 1 && !whole) for (int s = 0; s < draw.samples; s++) {
        const int *at = draw.samples == 2 ? rules.sample2[s] : rules.sample4[s];
        sx[s] = 128 + at[0] * 16; sy[s] = 128 + at[1] * 16;
    }
    const ShadedVertex &v0 = *setup.v[0], &v1 = *setup.v[1], &v2 = *setup.v[2];
    const State::Stencil &st = state.stencils[setup.back && state.backStencil];
    auto covers = [&](int x, int y) {
        uint8_t cover = 0;
        if (setup.line && !alongLine(setup, x, y)) return cover;
        for (int s = 0; s < draw.samples; s++) {
            int64_t px = x * 256 + sx[s], py = y * 256 + sy[s];
            bool in = true;
            for (int e = 0; e < setup.edges && in; e++) {
                int64_t d = setup.a[e] * px + setup.b[e] * py + setup.c[e];
                in = d > 0 || (d == 0 && setup.owns[e]);
            }
            if (in) cover |= 1 << s;
        }
        if (draw.masked) cover &= state.sampleMask >> (((y & 1) * 2 + (x & 1)) * 8);
        return cover;
    };
    // GX2's special state for clears draws at the depth that they leave. Stencils still do as they're told
    const bool clears = state.regs[0x343] == 3 && state.zTest;
    const uint32_t clearDepth = clears ? rules.depthOf(state.depth.format, asFloat(state.regs[0x00B])) : 0;
    auto wholeTile = [&](int x, int y) {
        // Whether all of an 8x8 tile is inside. How far that reaches from its middle is 3.62 to 3.63 pixels by the console's tiles, 3.745
        // to 3.77 with 2 samples and 3.86 to 3.92 with 4, so an eighth more for each doubling
        const int reach = draw.samples == 1 ? 928 : draw.samples == 2 ? 960 : 992;
        bool all = true;
        for (int i = 0; i < 4; i++) {
            const int64_t px = ((x & ~7) + 4) * 256 + (i & 1 ? reach : -reach), py = ((y & ~7) + 4) * 256 + (i >> 1 ? reach : -reach);
            for (int e = 0; e < setup.edges; e++) all &= setup.a[e] * px + setup.b[e] * py + setup.c[e] >= 0;
        }
        return all;
    };
    auto shade = [&](int x, int y, uint8_t cover) {
        int l = batch.n;
        // When shaders give depths those are only tested, with their triangle's, in tiles of 8x8 pixels that it covers all of
        batch.whole[l] = !(draw.early && draw.ps->depth && state.zTest) || wholeTile(x, y);
        // The weights of the second and third vertices, at the pixel's center
        double i, j;
        bool right = x & 1, below = y & 1;
        double px = ((x & ~1) * 256 + 128 - v0.x) / 256.0, py = ((y & ~1) * 256 + 128 - v0.y) / 256.0;
        batch.shade[1][0][l] = i = Rules::weight(Rules::plane(setup.start[0], setup.slopes[0], px, py, right, below));
        batch.shade[1][1][l] = j = Rules::weight(Rules::plane(setup.start[1], setup.slopes[1], px, py, right, below));
        if (setup.perspective) {
            double w = Rules::plane(v0.rw, setup.over[2], px, py, right, below);
            i = rules.weight(Rules::plane(setup.startOver[0], setup.over[0], px, py, right, below), w);
            j = rules.weight(Rules::plane(setup.startOver[1], setup.over[1], px, py, right, below), w);
        }
        batch.shade[0][0][l] = i;
        batch.shade[0][1][l] = j;
        bool traced = draw.trace && x == traceX && y == traceY;
        uint8_t passed = cover;
        if (state.zTest || state.stencilTest) {
            for (int s = 0; s < draw.samples; s++) {
                if (!(cover & (1 << s))) continue;
                batch.depth[l][s] = Rules::polygonDepthOf(state.depth.format, Rules::polygonDepth(v0.z + setup.offset, setup.depth,
                    (x | 7) - 3 - v0.x / 256.0, (y | 7) - 3 - v0.y / 256.0, (x & 7) - 4 + sx[s] / 256.0, (y & 7) - 4 + sy[s] / 256.0), state.zMin, state.zMax);
                if (clears) batch.depth[l][s] = clearDepth;
                // Leave out samples that fail with nothing to do for it before shading
                if (draw.ps->depth || draw.late || (traced && !(GROUPED && draw.tested))) continue;
                const DepthPlace stored(state.depth, x, y, s);
                bool pass = !state.stencilTest || compare(st.func, uint32_t(st.ref & st.mask), uint32_t(stored.stencil() & st.mask));
                bool zPass = !state.zTest || depthPasses(state.zFunc, stored.format, batch.depth[l][s], stored.depth());
                if (GROUPED && draw.tested) {
                    // What comes later can be run together with this, and has to find what it leaves
                    DepthPlace(stored).set(pass && zPass && state.zTest && state.zWrite ? batch.depth[l][s] : stored.depth(), afterStencil(state, st, pass, zPass, stored.stencil()));
                    if (!pass || !zPass) passed &= ~(1 << s);
                    cover = passed;
                    continue;
                }
                if (pass && zPass) continue;
                passed &= ~(1 << s);
                if (!state.stencilTest || (pass ? st.zFail : st.fail) == 0) cover &= ~(1 << s);
            }
            if (!cover && !draw.blocks) return;
        }
        if (traced) fprintf(stderr, " triangle (%.3f,%.3f) (%.3f,%.3f) (%.3f,%.3f) covers it, weights %.6f %.6f\n",
            v0.x / 256.0, v0.y / 256.0, v1.x / 256.0, v1.y / 256.0, v2.x / 256.0, v2.y / 256.0,
            batch.shade[1][0][l], batch.shade[1][1][l]);
        batch.x[l] = x;
        batch.y[l] = y;
        batch.cover[l] = cover;
        batch.passed[l] = passed;
        batch.of[l] = &setup;
        batch.n++;
        if (!GROUPED && batch.n == LANES) finishBatch(draw, setup, worker);
    };
    auto shadeBlock = [&](int x, int y) {
        uint8_t cover[4], any = 0;
        for (int i = 0; i < 4; i++) {
            const int px = x + (i & 1), py = y + (i >> 1);
            any |= cover[i] = px >= left && px < right && py >= top && py < bottom ? covers(px, py) : 0;
        }
        if (!any) return;
        for (int i = 0; i < 4; i++) shade(x + (i & 1), y + (i >> 1), cover[i]);
        if (!GROUPED) return;
        // Blocks that have nothing left after their tests aren't run
        if (draw.tested && !(batch.passed[batch.n - 4] | batch.passed[batch.n - 3] | batch.passed[batch.n - 2] | batch.passed[batch.n - 1])) batch.n -= 4;
        if (batch.n == LANES) finishBatch<true>(draw, setup, worker);
    };
    if (GROUPED) {
        // The order that a console packs blocks of 2x2 pixels in, 16 at a time, from what its shaders told of it: tiles of 32x32 in rows,
        // of 8x8 in those, and of 4x4, all from the corner that it starts at. The blocks in those always go the same way. But with more
        // samples a tile of 8x8 goes in rows of 4 blocks from that corner, for 2 samples with each two of them the same way, but for those
        // that are covered whole, aren't cut by the scissor and have no depths or stencils to test
        const bool tests = state.zTest || state.stencilTest;
        const int corner = cornerOf(setup), flipX = corner & 1, flipY = corner >> 1;
        const int columns = (((right - 1) | 31) - (left & ~31)) >> 5, rows = (((bottom - 1) | 31) - (top & ~31)) >> 5;
        for (int j = 0; j <= rows; j++) for (int i = 0; i <= columns; i++) for (int tile = 0; tile < 64; tile++) {
            const int tx = (left & ~31) + (flipX ? columns - i : i) * 32 + (tile >> 2 & 3 ^ flipX * 3) * 8 + (tile & 1 ^ flipX) * 4;
            const int ty = (top & ~31) + (flipY ? rows - j : j) * 32 + (tile >> 4 ^ flipY * 3) * 8 + (tile >> 1 & 1 ^ flipY) * 4;
            const int x = tx & ~7, y = ty & ~7;
            const bool cut = x < draw.left || x + 8 > draw.right || y < draw.top || y + 8 > draw.bottom;
            if (draw.samples > 1 && (tests || cut || !wholeTile(tx, ty))) {
                // Two rows of blocks at a time, with the first of the 4x4 tiles that they have
                if (!(tile & 1)) for (int k = 0; k < 8; k++)
                    shadeBlock((tx & ~7) + (k >> 1 & 1 ^ flipX) * 4 + (k & 1 ^ (flipX && draw.samples > 2)) * 2, ty + (k >> 2 ^ flipY) * 2);
                continue;
            }
            if (tx >= right || tx + 4 <= left || ty >= bottom || ty + 4 <= top) continue;
            for (int k = 0; k < 4; k++) shadeBlock(tx + (k & 1) * 2, ty + (k >> 1) * 2);
        }
        return;
    }
    int block = 16;
    for (int y = top; y < bottom; y++) {
        if (parts > 1 && (y / block) % parts != part) {
            // Skip to this worker's next rows
            y = (y / block + 1) * block - 1;
            continue;
        }
        // Narrow the row down to where every edge can be positive
        int from = left, to = right;
        for (int e = 0; e < setup.edges; e++) {
            double at = double(setup.b[e]) * (y * 256 + 128) + setup.c[e];
            double slack = 256.0 * (std::abs(double(setup.a[e])) + std::abs(double(setup.b[e])));
            if (setup.a[e] > 0) from = std::max(from, int(std::max(-1e6, std::floor((-at - slack) / setup.a[e] / 256))) - 1);
            else if (setup.a[e] < 0) to = std::min(to, int(std::min(1e6, std::ceil((-at - slack) / setup.a[e] / 256))) + 2);
            else if (at + slack < 0) from = to;
        }
        if (!draw.blocks) {
            for (int x = from; x < to; x++) if (uint8_t cover = covers(x, y)) shade(x, y, cover);
            continue;
        }
        if (y & 1 && y > top) continue; // Both rows come with the first
        for (int x = left & ~1; x < right; x += 2) {
            shadeBlock(x, y & ~1);
        }
    }
    finishBatch(draw, setup, worker);
}

static void setupWeights(Setup &s, const float (*parts)[3] = nullptr) {
    static const float whole[3][3] = { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } };
    if (!parts) {
        parts = whole;
        for (int k = 0; k < 3; k++) s.from[k] = s.v[k];
    }
    const ShadedVertex &a = *s.v[0], &b = *s.v[1], &c = *s.v[2];
    double edges[2][2] = { { (c.y - a.y) / 256.0, -(c.x - a.x) / 256.0 }, { -(b.y - a.y) / 256.0, (b.x - a.x) / 256.0 } };
    double overArea = Rules::overArea(int64_t(b.x - a.x) * (c.y - a.y) - int64_t(b.y - a.y) * (c.x - a.x)), over = Rules::cut(overArea, 24);
    double d1 = Rules::add(b.rw, -a.rw), d2 = Rules::add(c.rw, -a.rw);
    auto slope = [&](int axis, double d1, double d2) { return Rules::cut(Rules::cut(edges[0][axis] * d1 + edges[1][axis] * d2, 24) * over, 24); };
    auto slopes = [&](double at, double first, double second) {
        const double d1 = Rules::add(first, -at), d2 = Rules::add(second, -at);
        return Rules::Slopes{ slope(0, d1, d2), slope(1, d1, d2) };
    };
    for (int k = 0; k < 2; k++) {
        // Which are 0 and 1 in what wasn't cut
        const double w[3] = { parts[0][k + 1], parts[1][k + 1], parts[2][k + 1] };
        const double o[3] = { Rules::cut(w[0] * a.rw, 24), Rules::cut(w[1] * b.rw, 24), Rules::cut(w[2] * c.rw, 24) };
        s.start[k] = w[0]; s.startOver[k] = o[0];
        s.slopes[k] = slopes(w[0], w[1], w[2]);
        s.over[k] = slopes(o[0], o[1], o[2]);
    }
    s.over[2] = { slope(0, d1, d2), slope(1, d1, d2) };
    s.perspective = a.rw != 1 || b.rw != 1 || c.rw != 1; // The same W for all is still divided by, and 1 changes nothing
    const double z1 = Rules::add(b.z, -a.z), z2 = Rules::add(c.z, -a.z);
    double alongX = edges[0][0] * z1 + edges[1][0] * z2, alongY = edges[0][1] * z1 + edges[1][1] * z2;
    auto depthSlopes = [&](int bits) { return Rules::Slopes{ Rules::depthSlope(alongX, overArea, bits), Rules::depthSlope(alongY, overArea, bits) }; };
    s.depth = { depthSlopes(32), depthSlopes(28) };
}

static bool setupTriangle(const ShadedVertex &first, const ShadedVertex &second, const ShadedVertex &third, Setup &s, const std::vector<const ShadedVertex*> &whole = {}, bool inOrder = false) {
    // Pick the vertex values count from
    const ShadedVertex *in[3] = { &first, &second, &third };
    auto corner = [&](int i) {
        const ShadedVertex &p = *in[i], &q = *in[(i + 1) % 3], &r = *in[(i + 2) % 3];
        return (p.x == q.x && p.y == r.y) || (p.x == r.x && p.y == q.y);
    };
    bool flat = first.rw == second.rw && first.rw == third.rw;
    auto before = [&](int i, int j) {
        const float p = fabsf(in[i]->rw), q = fabsf(in[j]->rw); // Cutting can leave a W right below 0
        if (p != q) return p > q;
        if (flat && corner(i) != corner(j)) return corner(i);
        return in[i]->x < in[j]->x || (in[i]->x == in[j]->x && in[i]->y < in[j]->y);
    };
    int start = before(1, 0) ? 1 : 0;
    if (before(2, start)) start = 2;
    if (inOrder) start = 0;
    const ShadedVertex &a = *in[start], &b = *in[(start + 1) % 3], &c = *in[(start + 2) % 3];
    int64_t area = int64_t(b.x - a.x) * (c.y - a.y) - int64_t(b.y - a.y) * (c.x - a.x);
    if (!area) return false;
    s.line = false;
    s.half = 0;
    s.edges = 3;
    s.v[0] = &a; s.v[1] = &b; s.v[2] = &c;
    // Edge k is opposite vertex k, so its value over the area is that vertex's weight
    const ShadedVertex *from[3] = { &b, &c, &a }, *to[3] = { &c, &a, &b };
    int sign = area > 0 ? 1 : -1;
    for (int e = 0; e < 3; e++) {
        int64_t dx = to[e]->x - from[e]->x, dy = to[e]->y - from[e]->y;
        s.a[e] = -dy * sign;
        s.b[e] = dx * sign;
        s.c[e] = (dy * from[e]->x - dx * from[e]->y) * sign;
        // Top and left edges have the pixels exactly on them: the inside is to the right of a left edge, and below a top one
        s.owns[e] = s.a[e] > 0 || (s.a[e] == 0 && s.b[e] > 0);
    }
    if (whole.empty()) {
        setupWeights(s);
        return true;
    }
    // What was cut counts from the corner as far along in the polygon it was as this vertex is in this triangle
    float parts[3][3];
    for (int k = 0; k < 3; k++) {
        s.from[k] = whole[(start + k) % 3];
        for (int v = 0; v < 3; v++) parts[v][k] = s.v[v]->part[(start + k) % 3];
    }
    setupWeights(s, parts);
    if (!a.position[3]) {
        // 1/W is infinite there, and dividing by that leaves nothing of the weights. It fits the only shape in the check that shows it
        s.start[0] = s.start[1] = 0;
        s.slopes[0] = s.slopes[1] = {};
        s.perspective = false;
    }
    return true;
}

static void setupRectangle(Setup &s) {
    // A rectangle has three corners, and is all of the box between the first and the last, wherever the second is. In a direction where
    // those two are level it goes to the second instead. Values go on past the triangle's sides as they are inside
    const ShadedVertex &a = *s.v[0], &b = *s.v[1], &c = *s.v[2];
    const int32_t x = c.x != a.x ? c.x : b.x, y = c.y != a.y ? c.y : b.y;
    const int32_t left = std::min(a.x, x), right = std::max(a.x, x), top = std::min(a.y, y), bottom = std::max(a.y, y);
    const int64_t edges[4][3] = { { 1, 0, -int64_t(left) }, { 0, 1, -int64_t(top) }, { -1, 0, right }, { 0, -1, bottom } };
    s.edges = 4;
    for (int e = 0; e < 4; e++) { s.a[e] = edges[e][0]; s.b[e] = edges[e][1]; s.c[e] = edges[e][2]; s.owns[e] = e < 2; }
}

static bool setupLine(const ShadedVertex &a, const ShadedVertex &b, float width, Setup &s, ShadedVertex *corners,
        const std::vector<const ShadedVertex*> &whole = {}) {
    // A line covers what's within half its width of it along its minor axis, with the edges going as a triangle's. Along its major
    // one it goes from the pixel it starts in, unless it's past the diamond around that one's center, to before the pixel it
    // ends in, unless it gets past the diamond there. A diamond's border isn't part of it, and with an end level with one of its
    // corners to the sides, the center counts as further left or up
    int64_t dx = b.x - a.x, dy = b.y - a.y;
    if (!dx && !dy) return false;
    s.line = true;
    s.edges = 2;
    bool xMajor = s.xMajor = std::abs(dx) >= std::abs(dy);
    int64_t half = s.half = int64_t(width * 128);
    int64_t length = std::abs(xMajor ? dx : dy);
    int64_t la = -dy, lb = dx, lc = dy * a.x - dx * a.y;
    s.a[0] = la; s.b[0] = lb; s.c[0] = lc + half * length; s.owns[0] = la > 0 || (la == 0 && lb > 0);
    s.a[1] = -la; s.b[1] = -lb; s.c[1] = -lc + half * length; s.owns[1] = !s.owns[0];
    bool forward = (xMajor ? dx : dy) > 0;
    int pixels[2];
    for (int k = 0; k < 2; k++) {
        const ShadedVertex &end = k ? b : a;
        int64_t along = xMajor ? end.x : end.y, beside = xMajor ? end.y : end.x;
        // From the pixel's center, and how far the diamond reaches from there
        int64_t from = (along & 255) - 128, reach = 128 - std::abs((beside & 255) - 128);
        // Whether it's further right or down than the border that a line in this direction leaves by
        bool right = !reach ? from > 0 : forward ? from >= reach : from > -reach;
        pixels[k] = int(along >> 8);
        if (k ? right != forward : right == forward) pixels[k] += (k ? !forward : forward) ? 1 : -1;
    }
    s.first = std::min(pixels[0], pixels[1]);
    s.last = std::max(pixels[0], pixels[1]);
    if (forward ? pixels[1] < pixels[0] : pixels[0] < pixels[1]) return false; // It never leaves a diamond
    // With several samples, pixels whose center is beyond the line's ends across are left out, whatever their samples
    s.least = std::min(xMajor ? a.y : a.x, xMajor ? b.y : b.x) - half;
    s.most = std::max(xMajor ? a.y : a.x, xMajor ? b.y : b.x) + half;
    s.ownsLeast = s.owns[0] == (xMajor ? dx > 0 : dy < 0);
    // Values are the ones of a triangle, with a corner beside the start and two beside the end
    corners[0] = a;
    corners[1] = corners[2] = b;
    int side = (xMajor ? dy < 0 : dx >= 0) ? 1 : -1;
    const int sides[3] = { side, -1, 1 };
    for (int k = 0; k < 3; k++) {
        (xMajor ? corners[k].y : corners[k].x) += sides[k] * int32_t(half);
        s.v[k] = &corners[k];
    }
    if (whole.empty()) {
        setupWeights(s);
        return true;
    }
    // Weights go along both sides of a cut line like those of a slanted rectangle, with the third corner of the triangle its
    // values are from being the other one beside the end
    const int beside = side < 0 ? 1 : 2, other = 3 - beside;
    float parts[3][3] = {};
    parts[0][beside] = a.part[1];
    parts[beside][beside] = b.part[1];
    parts[other][beside] = -b.part[0];
    parts[other][other] = 1;
    s.from[0] = whole[0]; s.from[1] = s.from[2] = whole[1];
    setupWeights(s, parts);
    return true;
}

static void setupPoint(const ShadedVertex &p, const float *size, Setup &s) {
    // A rectangle around the vertex, with its values all over. Its top is rounded up to 1/16 of a pixel, and no other side is
    s.line = false;
    s.edges = 4;
    int64_t across = int64_t(size[0] * 128), down = int64_t(size[1] * 128);
    s.half = std::max(across, down);
    const int64_t edges[4][3] = { { 1, 0, across - p.x }, { -1, 0, across + p.x }, { 0, 1, down + 15 - p.y }, { 0, -1, down + p.y } };
    for (int e = 0; e < 4; e++) { s.a[e] = edges[e][0]; s.b[e] = edges[e][1]; s.c[e] = edges[e][2]; s.owns[e] = !(e & 1); }
    for (int k = 0; k < 3; k++) { s.v[k] = s.from[k] = &p; s.over[k] = {}; }
    s.slopes[0] = s.slopes[1] = {};
    s.depth = {};
    s.perspective = false;
}

// ---------------------------------------------------------------------------------------------------------------------
// Recordings of what the app draws on its screens, for the GPU check to draw again on the console and here.
// LATTE_RECORD=path:N,N,... writes all of refresh N to path.N.bin, and the pictures it reads as <hash>.img next to it. They have
// every draw whose places are 2 floats, which are the interface's; what the 3D renderer and clears leave are pictures

static std::array<float, 6> givenView(const State &s) {
    // What GX2SetViewport was given for the registers there are
    const float *v = s.viewport;
    std::array<float, 6> view = { v[1] - v[0], v[3] + v[2], v[0] * 2, v[2] * -2, v[4] < 0 ? s.zMax : s.zMin, v[4] < 0 ? s.zMin : s.zMax };
    if (view[0] + view[2] * 0.5f != v[1] || view[1] + view[3] * 0.5f != v[3]) fatal("recording a viewport that isn't on whole pixels");
    return view;
}

static std::string recordPath;
static std::vector<uint32_t> recordSwaps;

struct Recorder {
    struct Known { uint32_t id, width, height; };
    std::vector<uint8_t> surfaces, draws;
    uint32_t surfaceCount = 0, drawn = 0;
    std::unordered_map<uint32_t, Known> targets; // By address, those drawn to with nothing else done to them since
    std::unordered_map<uint64_t, uint32_t> pictures; // By what they have

    static void put(std::vector<uint8_t> &to, uint32_t v) { for (int i = 24; i >= 0; i -= 8) to.push_back(v >> i); }
    static uint32_t hash(const uint8_t *data, size_t size, uint32_t h = 0x811C9DC5) {
        for (size_t i = 0; i < size; i++) h = (h ^ data[i]) * 0x01000193;
        return h;
    }

    uint32_t add(const Surface &s, bool target) {
        // Words as runs of one, as the ones above, or as they are, with how many in the low 30 bits before
        if (s.format != RGBA8 || s.samples != 1) fatal("recording a surface of format %X", s.format);
        std::vector<uint32_t> words(size_t(s.width) * s.height);
        for (uint32_t y = 0; y < s.height; y++) for (uint32_t x = 0; x < s.width; x++) words[size_t(y) * s.width + x] = rd32(s.image + (size_t(y) * s.pitch + x) * 4);
        const uint8_t *bytes = (const uint8_t*)words.data();
        uint64_t key = uint64_t(hash(bytes, words.size() * 4)) << 32 | hash(bytes, words.size() * 4, s.width * 31 + s.height);
        auto found = pictures.find(key);
        if (!target && found != pictures.end()) return found->second;
        char name[32];
        snprintf(name, sizeof(name), "%016llx.img", (unsigned long long)key);
        put(surfaces, s.width); put(surfaces, s.height); put(surfaces, key >> 32); put(surfaces, uint32_t(key)); put(surfaces, target);
        if (!target) pictures[key] = surfaceCount;
        std::string path = recordPath.substr(0, recordPath.rfind('/') + 1) + name;
        if (access(path.c_str(), F_OK)) {
            std::vector<uint8_t> out;
            size_t n = words.size(), w = s.width, plain = 0;
            auto flush = [&](size_t end) {
                if (plain == end) return;
                put(out, uint32_t(end - plain));
                for (; plain < end; plain++) put(out, words[plain]);
            };
            for (size_t i = 0; i < n;) {
                size_t run = 1, above = 0;
                while (i + run < n && words[i + run] == words[i]) run++;
                while (i >= w && i + above < n && words[i + above] == words[i + above - w]) above++;
                if (std::max(run, above) < 4) { i++; continue; }
                flush(i);
                if (above >= run) put(out, 0x80000000 | uint32_t(above));
                else { put(out, 0x40000000 | uint32_t(run)); put(out, words[i]); }
                plain = i += std::max(run, above);
            }
            flush(n);
            FILE *file = fopen(path.c_str(), "wb");
            if (!file || fwrite(out.data(), out.size(), 1, file) != 1) fatal("can't write %s", path.c_str());
            fclose(file);
        }
        return surfaceCount++;
    }

    uint32_t read(const Surface &s) {
        auto found = targets.find(s.image);
        if (found != targets.end() && found->second.width == s.width && found->second.height == s.height) return found->second.id;
        return add(s, false);
    }
    uint32_t write(const Surface &s) {
        auto found = targets.find(s.image);
        if (found != targets.end() && found->second.width == s.width && found->second.height == s.height) return found->second.id;
        uint32_t id = add(s, true);
        targets[s.image] = { id, s.width, s.height };
        return id;
    }
    void changed(uint32_t image) { targets.erase(image); }

    void draw(const State &s, const Program &ps, uint32_t code, uint32_t size, uint32_t mode, const std::vector<uint32_t> &index) {
        const std::vector<VertexFetch> values = attributesOf(s);
        if (s.zTest || s.stencilTest || !s.colorWrite || values.size() != 3 || s.color[0].format != RGBA8)
            fatal("draw %u has %zu attributes, tests %d %d and target format %X", drawCount, values.size(), s.zTest, s.stencilTest, s.color[0].format);
        put(draws, hash(mem(code), size));
        std::vector<uint32_t> read(16, ~0u);
        for (const Clause &clause : ps.clauses) for (const Fetch &f : clause.fetches) {
            if (f.texture != f.sampler) fatal("draw %u reads texture %u with sampler %u", drawCount, f.texture, f.sampler);
            const Texture &t = s.pixel.textures[f.texture];
            if (!t.valid || f.texture >= 16) fatal("texture %u isn't set", f.texture);
            read[f.texture] = this->read(t.surface);
        }
        put(draws, write(s.color[0]));
        for (int i = 0; i < 16; i++) {
            const uint8_t *sel = s.pixel.textures[i].sel;
            const Sampler &sampler = s.pixel.samplers[i];
            put(draws, read[i]);
            put(draws, sel[0] << 24 | sel[1] << 16 | sel[2] << 8 | sel[3]);
            for (int v : { sampler.clamp(0), sampler.clamp(1), sampler.filter() }) put(draws, v);
        }
        for (int i = 0; i < 32 * 4; i++) put(draws, asBits(s.pixel.constants[i / 4][i % 4]));
        for (float v : givenView(s)) put(draws, asBits(v));
        for (int v : s.scissor) put(draws, v);
        put(draws, s.alphaTest); put(draws, s.alphaFunc); put(draws, asBits(s.alphaRef));
        put(draws, s.blendEnable & 1);
        const auto &b = s.blend[0];
        if ((s.blendEnable & 1) && std::max({ b.src, b.dst, b.srcA, b.dstA }) >= 13) fatal("draw %u blends with a constant", drawCount);
        for (int v : { b.src, b.dst, b.op, int(b.separate), b.srcA, b.dstA, b.opA }) put(draws, v);
        put(draws, s.channels[0]);
        put(draws, mode); put(draws, uint32_t(index.size()));
        for (uint32_t i : index) for (const VertexFetch &f : values) {
            const auto &buffer = s.buffers[f.buffer - 0xA0];
            uint32_t words = f.format == 0x1E ? 2 : 4;
            if (words != (f.to == 2 ? 4 : 2) || f.index)
                fatal("draw %u has attribute %u in format %X", drawCount, f.to, f.format);
            for (uint32_t k = 0; k < words; k++) put(draws, rd32(buffer.address + i * buffer.stride + f.offset + k * 4));
        }
        drawn++;
    }

    void finish(uint32_t swap, const uint32_t (&shown)[2]) {
        std::vector<uint8_t> out;
        put(out, 0x4D534352); // MSCR
        put(out, surfaceCount); put(out, drawn);
        for (uint32_t image : shown) put(out, targets.count(image) ? targets[image].id : ~0u);
        out.insert(out.end(), surfaces.begin(), surfaces.end());
        out.insert(out.end(), draws.begin(), draws.end());
        std::string path = recordPath + "." + std::to_string(swap) + ".bin";
        FILE *file = fopen(path.c_str(), "wb");
        if (!file || fwrite(out.data(), out.size(), 1, file) != 1) fatal("can't write %s", path.c_str());
        fclose(file);
    }
};
static std::unique_ptr<Recorder> recorder;

// Places on the screen stop at 16384 pixels either way, as far as 23 bits with a sign go
static double limitPlace(double at) { return std::min(std::max(at, -16384.0), 16384 - 1 / 256.0); }

// Cut exactly where W is 0, where something times 1/W goes as far as places do, but 0 times that is no place
static bool nowhere(const ShadedVertex &v) { return !v.position[3] && (!v.position[0] || !v.position[1] || !v.position[2]); }

static void place(const State &state, ShadedVertex &v) {
    // Where a vertex is on the screen
    const float *p = v.position;
    v.rw = p[3] ? rules.recipW(p[3]) : 0x1p+127f;
    v.x = rules.snap(limitPlace(rules.toScreen(p[0], v.rw, state.viewport[0], state.viewport[1])));
    v.y = rules.snap(limitPlace(rules.toScreen(p[1], v.rw, state.viewport[2], state.viewport[3])));
    v.z = float(std::min(std::max(rules.toScreen(p[2], v.rw, state.viewport[4], state.viewport[5]), -0x1p+127), 0x1p+127));
}

static void project(const State &state, ShadedVertex &v) {
    // Where a vertex is on the screen, if it can be there
    if (state.ownPlaces) {
        // As the names in AMD's R6xx register guide tell, and the console's pictures: nothing's cut. Only with a W of 1, as those had
        if (v.position[3] != 1 || !((state.regs[0x204] >> 16) & 1)) fatal("places in pixels with a W of %g, or that are cut", v.position[3]);
        v.outside = 0; v.clipped = false; v.rw = 1;
        v.x = rules.snap(limitPlace(v.position[0])); v.y = rules.snap(limitPlace(v.position[1])); v.z = v.position[2];
        return;
    }
    const float *p = v.position, w = p[3], least = state.halfZ ? 0 : -w;
    v.outside = (p[0] < -w) | (p[0] > w) << 1 | (p[1] < -w) << 2 | (p[1] > w) << 3;
    if (state.zClip) v.outside |= (p[2] < least) << 4 | (p[2] > w) << 5;
    v.clipped = !(w > 0) || (v.outside >> 4) || !(fabsf(p[0]) <= state.guard[0] * w) || !(fabsf(p[1]) <= state.guard[1] * w);
    if (!v.clipped) place(state, v);
}

struct Outline { std::vector<const ShadedVertex*> v, from; std::vector<int> sides; }; // With which side of the whole polygon starts at each corner, or -1

// Cut a polygon, or a line, at every side where some of it can't be drawn: too near or far, or so far past the view that it doesn't
// fit in the numbers for places. The order of the sides and corners and every rounding fit all the console's pixels, with values
// told by the triangles that are left
static void clip(const State &state, Outline &shape, bool line, std::deque<ShadedVertex> &made) {
    if (!line) {
        // Corners are taken from the leftmost one, which decides the triangles that what's left is drawn as. When two tie for it,
        // which all those far enough do, it's the third one, and when all three do it's the first
        double x[3];
        for (int i = 0; i < 3; i++) {
            const float *p = shape.v[i]->position;
            x[i] = rules.snap(limitPlace(Rules::toScreen(p[0], Rules::recipW(p[3]), state.viewport[0], state.viewport[1])));
        }
        size_t first = 0;
        for (int i = 0; i < 3; i++) {
            const double p = x[(i + 1) % 3], q = x[(i + 2) % 3];
            if ((x[i] < p && x[i] < q) || (p == q && x[i] >= p)) {
                first = i;
                break;
            }
        }
        std::rotate(shape.v.begin(), shape.v.begin() + first, shape.v.end());
        std::rotate(shape.sides.begin(), shape.sides.begin() + first, shape.sides.end());
    }
    shape.from = shape.v;
    for (size_t i = 0; i < shape.v.size(); i++) {
        made.push_back(*shape.v[i]);
        for (size_t k = 0; k < 3; k++) made.back().part[k] = i == k;
        shape.v[i] = &made.back();
    }

    for (int side = state.zClip ? 0 : 2; side < 6 && !shape.v.empty(); side++) {
        // How far inside of it a vertex is
        auto inside = [&](const ShadedVertex &v) {
            const float *p = v.position;
            const double sign = (side & 1) ? -1 : 1;
            if (side < 2) return (side == 0 && state.halfZ) ? double(p[2]) : Rules::add(p[3], sign * p[2]);
            const int axis = side / 2 - 1;
            return Rules::add(Rules::cut(double(state.guard[axis]) * p[3], 24), sign * p[axis]);
        };
        Outline out;
        out.from = shape.from;
        const size_t n = shape.v.size();
        auto keep = [&](const ShadedVertex *v, int from) {
            out.v.push_back(v);
            out.sides.push_back(from);
        };
        for (size_t i = 0; i < (line ? 1 : n); i++) {
            // The side that ends at each corner, starting with the one that ends at the first
            const size_t start = line ? 0 : (i + n - 1) % n, end = line ? 1 : i;
            const ShadedVertex &a = *shape.v[start], &b = *shape.v[end];
            const double da = inside(a), db = inside(b);
            auto cut = [&](const ShadedVertex &from, const ShadedVertex &to, double df, double dt) {
                const double over = Rules::recipW(float(Rules::cut(df - dt, 24)));
                const double share = Rules::cut(df * over, 24), rest = Rules::cut(-dt * over, 24);
                auto blend = [&](double p, double q) { return float(Rules::add(Rules::cut(p * rest, 24), Rules::cut(q * share, 24))); };
                made.push_back(from);
                ShadedVertex &v = made.back();
                v.clipped = true; // So it gets a place of its own afterwards
                // What's the same at both ends stays the same, instead of getting a bit smaller
                for (int k = 0; k < 4; k++) if (from.position[k] != to.position[k]) v.position[k] = blend(from.position[k], to.position[k]);
                for (int k = 0; k < 3; k++) if (from.part[k] != to.part[k]) v.part[k] = blend(from.part[k], to.part[k]);
                // Just for the sides and corners of polygons drawn as those, and how that rounds is a guess
                for (int p = 0; p < 8; p++) for (int k = 0; k < 4; k++) v.params[p][k] = blend(from.params[p][k], to.params[p][k]);
                return &v;
            };
            if (line && da >= 0) keep(&a, shape.sides[start]);
            if (da >= 0 && db < 0) keep(cut(a, b, da, db), -1); // From there it goes along the side it was cut at
            if (da < 0 && db >= 0) keep(cut(b, a, db, da), shape.sides[start]);
            if (db >= 0) keep(&b, shape.sides[end]);
        }
        shape = out;
    }
    if (shape.v.size() < (line ? 2 : 3)) shape.v.clear();
    for (const ShadedVertex *&v : shape.v) {
        if (!v->clipped) continue;
        made.push_back(*v);
        place(state, made.back());
        v = &made.back();
    }
}

static double depthStep(uint32_t format, double furthest) {
    // The size of the last bit, in steps of 2^-24
    if (format == R16) return 256;
    if (isDepth(format) && format != D24S8) return Rules::power(std::max(Rules::exponent(furthest), -126) + (format == 0x811 ? 3 : 0));
    return 1;
}

static double depthOffset(const State &state, const Rules::Slopes *slopes, int side, double furthest) {
    // How far a shape's depth is moved: by its steepest slope for a pixel, and by steps of 2^-24. Fits all the console's pixels.
    // Steps are 2^-16 with 16 bits, and with floats the last bit of 24, or of 21, of the shape's furthest depth
    const double steepest = slopes ? Rules::cut(std::max(fabs(slopes->x), fabs(slopes->y)), 24) : 0;
    const double product = Rules::cut(steepest * (state.offset[side][0] / 16), 24), constant = state.offset[side][1] * depthStep(state.depth.format, furthest);
    const int grid = std::max(Rules::exponent(product), Rules::exponent(constant)) - 24;
    double offset = 0;
    if (grid > -1000) offset = (floor(product * Rules::power(-grid)) + floor(constant * Rules::power(-grid))) * Rules::power(grid) * 0x1p-24;
    if (state.offsetLimit > 0) offset = std::min<double>(offset, state.offsetLimit);
    if (state.offsetLimit < 0) offset = std::max<double>(offset, state.offsetLimit);
    return Rules::cut(offset, 24);
}

// Go over what vertices make, in runs of them for each instance. Triangles come with a bit for each side that's only inside of a quad,
// starting with the first to the second
template <typename Point, typename Line, typename Triangle>
static void assemble(uint32_t mode, const std::vector<uint32_t> &runs, size_t count, uint32_t instances, Point point, Line line, Triangle triangle) {
    auto stripQuad = [&](size_t a, size_t b, size_t c, size_t d) {
        triangle(a, b, d, 4);
        triangle(c, a, d, 2);
    };
    auto quad = [&](size_t a, size_t b, size_t c, size_t d) {
        if (rules.quadSplit) { triangle(a, b, d, 2); triangle(b, c, d, 4); }
        else { triangle(a, b, c, 4); triangle(a, c, d, 1); }
    };
    for (uint32_t instance = 0; instance < instances; instance++) for (size_t run = 0; run + 1 < runs.size(); run++) {
        const size_t at = size_t(instance) * count + runs[run], n = runs[run + 1] - runs[run];
        switch (mode) {
            case 1: for (size_t i = 0; i < n; i++) point(at + i); break;
            case 2: for (size_t i = 0; i + 1 < n; i += 2) line(at + i, at + i + 1); break;
            case 3: case 18: // A strip, or a loop, which goes back to where it started
                for (size_t i = 0; i + 1 < n; i++) line(at + i, at + i + 1);
                if (mode == 18 && n > 1) line(at + n - 1, at);
                break;
            case 4: for (size_t i = 0; i + 2 < n; i += 3) triangle(at + i, at + i + 1, at + i + 2, 0); break;
            case 5: for (size_t i = 1; i + 1 < n; i++) triangle(at, at + i, at + i + 1, 0); break;
            case 6: for (size_t i = 0; i + 2 < n; i++) triangle(at + i + (i & 1), at + i + !(i & 1), at + i + 2, 0); break;
            case 17: for (size_t i = 0; i + 2 < n; i += 3) triangle(at + i, at + i + 1, at + i + 2, 0); break; // Rectangles by three corners
            case 19: for (size_t i = 0; i + 3 < n; i += 4) quad(at + i, at + i + 1, at + i + 2, at + i + 3); break;
            case 20: for (size_t i = 0; i + 3 < n; i += 2) stripQuad(at + i, at + i + 1, at + i + 2, at + i + 3); break;
            default: fatal("unknown primitive %u", mode);
        }
    }
}

// What a geometry shader gets for each primitive: the vertices, with the ones next to it for the modes that have those
struct Given { std::vector<uint32_t> vertices; uint32_t number; };
static std::vector<Given> givenPrimitives(uint32_t mode, const std::vector<uint32_t> &runs, size_t count, uint32_t instances) {
    std::vector<Given> all;
    uint32_t number = 0;
    auto give = [&](std::initializer_list<size_t> list) {
        Given g;
        for (size_t v : list) g.vertices.push_back(v);
        g.number = number++; // It starts over with each instance
        all.push_back(g);
    };
    if (mode < 10 || mode > 13) {
        for (uint32_t instance = 0; instance < instances; instance++) {
            std::vector<uint32_t> own = runs;
            for (uint32_t &at : own) at += instance * count;
            number = 0;
            if (mode == 19 || mode == 20) {
                // Two triangles with the quad's number, in the order the console gives them
                for (size_t run = 0; run + 1 < own.size(); run++) for (size_t v = own[run]; v + 3 < own[run + 1]; v += mode == 19 ? 4 : 2) {
                    give({ v, v + 1, v + 3 });
                    number--;
                    if (mode == 19) give({ v + 1, v + 2, v + 3 }); else give({ v + 2, v, v + 3 });
                }
                continue;
            }
            assemble(mode, own, count, 1, [&](size_t a) { give({ a }); }, [&](size_t a, size_t b) { give({ a, b }); },
                [&](size_t a, size_t b, size_t c, uint32_t) { give({ a, b, c }); });
        }
        return all;
    }
    for (uint32_t instance = 0; instance < instances; instance++) {
        number = 0;
        for (size_t run = 0; run + 1 < runs.size(); run++) {
            const size_t at = size_t(instance) * count + runs[run], n = runs[run + 1] - runs[run];
            if (mode == 10) for (size_t i = 0; i + 3 < n; i += 4) give({ at + i, at + i + 1, at + i + 2, at + i + 3 });
            else if (mode == 11) for (size_t i = 0; i + 3 < n; i++) give({ at + i, at + i + 1, at + i + 2, at + i + 3 });
            else if (mode == 12) for (size_t i = 0; i + 5 < n; i += 6) give({ at + i, at + i + 1, at + i + 2, at + i + 3, at + i + 4, at + i + 5 });
            else {
                // As OpenGL describes it (ARB_geometry_shader4, table 2.X.1), but every other one starts with its first vertex too
                const size_t triangles = n < 6 ? 0 : (n - 4) / 2;
                for (size_t i = 0; i < triangles; i++) {
                    const size_t v = at + i * 2;
                    const bool first = !i, last = i + 1 == triangles;
                    const size_t before = first ? v + 1 : v - 2, after = last ? v + 5 : v + 6;
                    if (i & 1) give({ v, v + 3, v + 4, after, v + 2, before });
                    else give({ v, before, v + 2, after, v + 4, v + 3 });
                }
            }
        }
    }
    return all;
}

// Where a vertex is in its patch, and the numbers of the patch's vertices. Those come with the ones that are nearer to it first or last
struct Inside { float place[3]; uint32_t vertices[4]; }; // With a level for each side, these are the patch's number and the order of its vertices
struct Patches {
    std::vector<Inside> points; // In the order that they're made
    std::vector<uint32_t> corners; // Of the lines or triangles between them
    std::vector<uint32_t> given; // What a geometry shader gets, which has more of them, and each one's patch
    std::vector<uint32_t> numbers;
    std::vector<size_t> starts; // Where each instance's points start, if they aren't all the same. All of them are there then
    bool leveled = false; // Whether they have a level for each side
    std::vector<uint32_t> steps; // How many of the points are out after each line or triangle that the hardware counts
};

// Indices of patches wait in a queue, in pieces of 16 bytes. Every instance of a draw adds them and takes as many from the front, and what's
// left of the last piece that it took from goes. But strips with a level for each side only take the indices of one patch, even if they have
// less, so from then on every draw that splits something gets what others left, which a console does too. It reads that with its own size
// of indices, so two of 16 bits are one of 32, the first in the lower half, and an odd one goes together with half of the next draw's. Those
// strips have the most that's set as the level of all sides, and as vertices the patch's number and the second and third index that they
// took, the same for the whole strip. The index that starts others over counts when it's taken. For levels it's just one that isn't a number
static std::deque<std::vector<uint16_t>> waiting;
static void addWaiting(const std::vector<uint32_t> &index, bool wide) {
    for (size_t k = 0, each = wide ? 4 : 8; k < index.size(); k += each) {
        std::vector<uint16_t> piece;
        for (size_t i = k; i < std::min(k + each, index.size()); i++) {
            piece.push_back(index[i]);
            if (wide) piece.push_back(index[i] >> 16);
        }
        waiting.push_back(piece);
    }
}
static std::vector<uint32_t> takeWaiting(size_t count, bool wide) {
    std::vector<uint16_t> halves;
    while (halves.size() < count << wide) {
        if (waiting.empty()) fatal("draw %u waits for more levels than there are", drawCount);
        halves.insert(halves.end(), waiting.front().begin(), waiting.front().end());
        waiting.pop_front();
    }
    std::vector<uint32_t> taken(count);
    for (size_t i = 0; i < count; i++) taken[i] = wide ? halves[i * 2] | halves[i * 2 + 1] << 16 : halves[i];
    return taken;
}

static Patches splitPatches(const State &state, uint32_t mode, const std::vector<uint32_t> &index, bool wide, uint32_t instances) {
    // Places are in 1/2^18, and what's past the middle is given from the other end, with the vertices the other way around. The points are
    // from what a console wrote to memory, and the triangles between them from its pictures
    const bool strip = state.regs[0x285] == 2 && (mode == 0x83 || mode == 0x86 || mode == 0x94);
    const bool whole = !state.regs[0x285], adaptive = state.regs[0x285] == 2 && !strip;
    const int each = mode < 0x84 ? 2 : mode < 0x90 ? 3 : 4, ONE = 1 << 18, HALF = ONE / 2;
    // The most that's set is the level, and the least doesn't count. Only 2 bits of the exponent and none of the sign do
    const float level = asFloat((state.regs[0x286] & 0x7FFFFF) | 127 << 23) * (1 << (((state.regs[0x286] >> 23) + 1) & 3));
    const int parts = int(level) + 1;
    const uint32_t count = index.size();
    for (uint32_t i = 0; i < instances; i++) addWaiting(index, wide);
    std::vector<std::vector<uint32_t>> taken;
    for (uint32_t i = 0; i < instances; i++) taken.push_back(takeWaiting(strip ? std::min(size_t(each), index.size()) : index.size(), wide));
    if (strip && index.size() < size_t(each)) return {}; // Not even one patch
    if (mode == 0x94) return {}; // The console makes nothing of strips of quads
    auto pointsAt = [&](float level) {
        // How far apart points are is from a table of 1/n in 10 bits, and in between for the level's part in 8 bits
        const int part = int((level - int(level)) * 256), parts = int(level) + 1;
        if (each > 2 && parts > 15) fatal("draw %u: a level from 15 to 16 hangs the GPU, at least with triangles in rows", drawCount);
        const int step = 1024 / parts * 256 - (1024 / parts - 1024 / (parts + 1)) * part;
        std::vector<int> points = { 0 };
        for (int k = 1, last = (parts + (part > 0) + 1) / 2; k < last; k++) points.push_back(k * step);
        points.push_back(HALF);
        return points;
    };
    std::vector<int> points = pointsAt(adaptive ? 1 : level);
    std::vector<int> down = points; // In a quad's second direction
    int middle = points.size() - 1, high = middle;
    Patches all;
    uint32_t patch = 0;
    auto give = [&](std::initializer_list<uint32_t> list) {
        all.given.insert(all.given.end(), list.begin(), list.end());
        all.numbers.push_back(patch); // The same for all of a patch
    };
    float sides[4];
    bool apart = false; // Whether they aren't all the same, or for quads the ones that are across
    auto split = [&](uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
        const uint32_t v[4] = { a, b, c, d };
        auto put = [&](int x, int y, int z, int p, int q, int r, int o = 3) {
            all.points.push_back({ { float(x) / ONE, float(y) / ONE, float(z) / ONE }, { v[p], v[q], v[r], v[o] } });
        };
        // Rows of points are counted as one for each point of the first row, and one for each that isn't the first of the others. That isn't
        // how many triangles there are
        auto countRows = [&](uint32_t from, int wide, int high) {
            for (int j = 0; j <= high; j++) for (int i = j > 0; i <= wide; i++) all.steps.push_back(from + j * (wide + 1) + i + 1);
        };
        // Geometry shaders get those as well: the first row's points alone, and then both triangles of each cell
        auto giveRows = [&](uint32_t from, int wide, int high, bool turned) {
            for (int i = 0; i <= wide; i++) give({ from + i, from + i, from + i });
            for (int j = 0; j < high; j++) for (int i = 0; i < wide; i++) {
                const uint32_t v = from + j * (wide + 1) + i, right = v + 1, below = v + wide + 1, across = below + 1;
                if (turned) { give({ v, below, across }); give({ v, across, right }); }
                else { give({ below, v, across }); give({ v, right, across }); }
            }
        };
        // A corner's part up to the middle, in rows of as many points each. Triangles are cut from the corner towards the middle. Some
        // parts are the other way around, and then the triangles are turned back
        auto grid = [&](bool turned) {
            const uint32_t from = all.points.size() - (middle + 1) * (high + 1);
            auto at = [&](int i, int j) { return from + j * (middle + 1) + i; };
            for (int j = 0; j < high; j++) for (int i = 0; i < middle; i++) {
                if (turned) for (uint32_t p : { at(i, j), at(i + 1, j + 1), at(i + 1, j), at(i, j), at(i, j + 1), at(i + 1, j + 1) }) all.corners.push_back(p);
                else for (uint32_t p : { at(i, j), at(i + 1, j), at(i + 1, j + 1), at(i, j + 1), at(i, j), at(i + 1, j + 1) }) all.corners.push_back(p);
            }
            countRows(from, middle, high);
            giveRows(from, middle, high, turned);
        };
        if (each == 2) {
            // Each half from its own end
            for (int back = 0; back < 2; back++) for (int i = 0; i <= middle; i++) {
                if (i) for (uint32_t p : { 1, 0 }) all.corners.push_back(all.points.size() - (p ^ back));
                put(points[i], 0, 0, back, !back, 2);
                if (i) all.steps.push_back(all.points.size());
                const uint32_t last = all.points.size() - 1;
                if (i) { if (back && i > 1) give({ last, last - 1 }); else give({ last - 1, last }); }
            }
            return;
        }
        // On the lines through a quad's middle, points belong to the first vertex of the two or four
        auto inQuad = [&](int corner, int x, int y) {
            const int from = x == HALF && y == HALF ? 0 : x == HALF ? std::min(corner, corner ^ 1) : y == HALF ? std::min(corner, corner ^ 3) : corner;
            put(x, y, 0, from, from ^ 1, from ^ 2, from ^ 3);
        };
        // Rings around a triangle's middle, each a third of the way to the vertex across. The corner's part has both sides of them next to it.
        // The points along a side can be another level's
        auto inTriangle = [&](int corner, int i, int j, const std::vector<int> &points, const std::vector<int> &rings) {
            const int u = (corner + 1) % 3, w = (corner + 2) % 3;
            const int ring = std::min(i, j), side = std::max(i, j), across = i < j ? u : w, other = i < j ? w : u;
            const int third = rings[ring] / 3, y = third * 2, z = points[side] - third, x = ONE - y - z;
            if (rings[ring] == HALF) put(x, y, z, 0, 1, 2);
            else if (points[side] == HALF) put(x, y, z, std::min(corner, other), across, std::max(corner, other));
            else put(x, y, z, other, across, corner);
        };
        if (each == 4 && !apart) for (int corner = 0; corner < 4; corner++) {
            for (int j = 0; j <= high; j++) for (int i = 0; i <= middle; i++) inQuad(corner, points[i], down[j]);
            grid(corner & 1);
        }
        else if (apart) for (int n = 0; n < each; n++) {
            // A level for each side: strips from both sides of a corner to the inside, which has the least of the sides' levels, for quads of the
            // two that are across. Each point on a side is followed by one inside, up to the last. Then comes what's inside of those
            const int corner = each == 3 ? 2 - n : n;
            const int next[2] = { each == 3 ? corner : corner & 2, each == 3 ? (corner + 2) % 3 : corner == 0 || corner == 3 ? 3 : 1 };
            const std::vector<int> inside[2] = { pointsAt(each == 3 ? std::min({ sides[0], sides[1], sides[2] }) : std::min(sides[0], sides[2])),
                pointsAt(each == 3 ? std::min({ sides[0], sides[1], sides[2] }) : std::min(sides[1], sides[3])) };
            const int size[2] = { int(inside[0].size()) - 1, int(inside[1].size()) - 1 };
            for (int second = 0; second < 2; second++) {
                const std::vector<int> outside = pointsAt(sides[next[second]]);
                const int last = outside.size() - 1;
                const uint32_t from = all.points.size();
                auto near = [&](int k) { return std::min(k + 1, size[second]); };
                for (int k = 0; k <= last; k++) {
                    if (each == 3) inTriangle(corner, second ? 0 : k, second ? k : 0, outside, inside[0]);
                    else inQuad(corner, second ? 0 : outside[k], second ? outside[k] : 0);
                    if (k == last) break;
                    const int i = second ? 1 : near(k), j = second ? near(k) : 1;
                    if (each == 3) inTriangle(corner, i, j, inside[0], inside[0]);
                    else inQuad(corner, inside[0][i], inside[1][j]);
                }
                const bool back = second ^ (each == 4 && corner & 1);
                auto add = [&](uint32_t a, uint32_t b, uint32_t c) {
                    for (uint32_t p : { a, back ? c : b, back ? b : c }) all.corners.push_back(from + p);
                    all.steps.push_back(from + c + 1);
                };
                for (int k = 0; k < last; k++) {
                    const uint32_t v = from + k * 2;
                    if (k && near(k) != near(k - 1)) {
                        add(k * 2 - 1, k * 2, k * 2 + 1);
                        if (back) give({ v - 1, v + 1, v }); else give({ v - 1, v, v + 1 });
                    }
                    add(k * 2 + 1, k * 2, k * 2 + 2);
                    if (!k) give({ v, v + 1, v + 2 }); // The same both ways
                    else if (back) give({ v + 1, v + 2, v }); else give({ v + 1, v, v + 2 });
                }
            }
            if (size[0] < 2 || size[1] < 2) continue;
            const uint32_t from = all.points.size();
            for (int j = 1; j <= size[1]; j++) for (int i = 1; i <= size[0]; i++) {
                if (each == 3) inTriangle(corner, i, j, inside[0], inside[0]);
                else inQuad(corner, inside[0][i], inside[1][j]);
            }
            const int wide = size[0] - 1, high = size[1] - 1;
            auto at = [&](int i, int j) { return from + j * (wide + 1) + i; };
            for (int j = 0; j < high; j++) for (int i = 0; i < wide; i++) {
                if (each == 4 && corner & 1) for (uint32_t p : { at(i, j), at(i + 1, j + 1), at(i + 1, j), at(i, j), at(i, j + 1), at(i + 1, j + 1) }) all.corners.push_back(p);
                else for (uint32_t p : { at(i, j), at(i + 1, j), at(i + 1, j + 1), at(i, j + 1), at(i, j), at(i + 1, j + 1) }) all.corners.push_back(p);
            }
            countRows(from, wide, high);
            giveRows(from, wide, high, each == 4 && corner & 1);
        }
        else if (!whole) for (int corner = 2; corner >= 0; corner--) {
            for (int j = 0; j <= middle; j++) for (int i = 0; i <= middle; i++) inTriangle(corner, i, j, points, points);
            grid(false);
        }
        else {
            // Rows of the same size from the last vertex on, but for what's left at the first vertex. Here only whole levels count. Rows are
            // done up to 13 triangles wide, and then what's left of them starts over
            const int size = 1024 / parts * 256;
            const size_t first = all.corners.size();
            auto point = [&](int i, int j) { // How far from the first to the last and the second
                const int k = parts - i - j, side[3] = { k, j, i };
                if ((i > 0) + (j > 0) + (k > 0) != 2) { // Corners, and inside
                    const int x = i == parts ? ONE : i * size, y = j == parts ? ONE : j * size;
                    return put(x, y, ONE - x - y, 0, 1, 2);
                }
                const int across = !k ? 0 : !j ? 1 : 2, p = (across + 1) % 3, q = (across + 2) % 3, small = std::min(side[p], side[q]);
                const int x = side[p] == side[q] ? HALF : small * size, less = side[p] < side[q] ? p : q;
                put(x, ONE - x, 0, across, 3 - across - less, less);
            };
            for (int start = 0; start < parts; start += 13) {
                uint32_t before = 0;
                for (int i = parts - start; i >= 0; i--) {
                    const uint32_t from = all.points.size();
                    const int last = std::min(parts - i, start + 13);
                    for (int j = start; j <= last; j++) {
                        point(i, j);
                        if (j > start) all.steps.push_back(all.points.size()); // Not how many triangles there are
                    }
                    if (i < parts - start) for (int j = start; j < last; j++) {
                        // The row before has the points that are nearer to the last vertex
                        const uint32_t near = before + j - start, here = from + j - start;
                        const bool more = i + j + 2 <= parts;
                        if (j == start) for (uint32_t p : { near, here, here + 1 }) all.corners.push_back(p);
                        else for (uint32_t p : { here + 1, near, here }) all.corners.push_back(p);
                        if (more) for (uint32_t p : { here + 1, near + 1, near }) all.corners.push_back(p);
                    }
                    before = from;
                }
            }
            for (size_t i = first; i < all.corners.size(); i += 3) give({ all.corners[i], all.corners[i + 1], all.corners[i + 2] });
        }
    };
    all.leveled = adaptive;
    auto splitAll = [&](const std::vector<uint32_t> &index) {
        patch = 0;
        if (adaptive) {
            // The indices are the levels of the sides, as floats, and just one for lines. They're between the least and the most that are set
            const int count = each == 2 ? 1 : each;
            const float least = asFloat(state.regs[0x287]), most = asFloat(state.regs[0x286]);
            size_t size = index.size() / count * count;
            // The index that starts others over is a level like others, but not as a quad's fourth. All 62 draws that had it there with
            // any more after it stopped the console, and at the end of an instance that quad isn't made
            for (size_t i = 3; each == 4 && i + 1 < index.size(); i += 4) if (index[i] == state.restart)
                fatal("draw %u hangs the GPU: a quad's fourth level is the index that starts others over, and there are more after it", drawCount);
            if (each == 4 && size && index[size - 1] == state.restart) size -= count;
            for (size_t i = 0; i < size; i += count) {
                for (int k = 0; k < count; k++) {
                    // What isn't a number is over or under all others by its sign. Levels have 8 bits below 1
                    const float level = std::isnan(asFloat(index[i + k])) ? index[i + k] >> 31 ? least : most : asFloat(index[i + k]);
                    sides[k] = std::floor((level > least ? std::min(level, most) : least) * 256) / 256;
                }
                apart = false;
                for (int k = 1; k < count; k++) apart |= sides[k] != sides[count == 4 ? k & 1 : 0];
                points = pointsAt(sides[0]);
                down = pointsAt(sides[count == 4]);
                middle = points.size() - 1;
                high = down.size() - 1;
                const size_t from = all.points.size();
                patch = i / count;
                split(0, 1, 2, 3);
                for (size_t k = from; k < all.points.size(); k++) {
                    // Which way around the vertices are: 0 to 2 for a triangle's turned ones and 4 to 6 for the others, or a quad's first
                    static const uint8_t orders[3][3] = { { 9, 0, 5 }, { 4, 9, 2 }, { 1, 6, 9 } };
                    uint32_t (&v)[4] = all.points[k].vertices;
                    const uint32_t order = each == 3 ? orders[v[0]][v[1]] : v[0];
                    v[0] = i / count;
                    v[1] = order;
                }
            }
            return;
        }
        auto next = [&](uint32_t a, uint32_t b, uint32_t c, uint32_t d) { split(a, b, c, d); patch++; };
        if (strip) {
            for (uint32_t i = 0; i + each <= count; i++) {
                if (each == 2) next(i, index[1], 0, 0);
                else if (i & 1) next(index[1], i, index[2], 0);
                else next(i, index[1], index[2], 0);
            }
            return;
        }
        for (size_t at = 0, end; at < index.size(); at = end + 1) {
            end = std::find(index.begin() + at, index.end(), state.restart) - index.begin();
            const size_t n = end - at;
            switch (mode) {
                case 0x82: case 0x84: case 0x93: for (size_t i = 0; i + each <= n; i += each) next(index[at + i], index[at + i + 1], each > 2 ? index[at + i + 2] : 0, each > 3 ? index[at + i + 3] : 0); break;
                case 0x83: for (size_t i = 0; i + 1 < n; i++) next(index[at + i], index[at + i + 1], 0, 0); break;
                case 0x86: for (size_t i = 0; i + 2 < n; i++) next(index[at + i + (i & 1)], index[at + i + !(i & 1)], index[at + i + 2], 0); break;
                default: fatal("unknown primitive %u with tessellation", mode);
            }
        }
    };
    if (std::equal(taken.begin() + 1, taken.end(), taken.begin())) splitAll(taken[0]);
    else for (const auto &index : taken) {
        all.starts.push_back(all.points.size());
        splitAll(index);
    }
    return all;
}

// What queries read, which only goes up, and whether draws are left out as one says
static struct { uint64_t passed, needed, written; } counters;
static bool skipping, asking;

static void query(uint32_t type, uint32_t at, bool end) {
    // Samples that pass the tests, 0 for the CPU and 2 for the GPU, or primitives that are written to memory, 1 and 3. It's in memory as
    // the console has it, but samples are all in the first of its counters: only what their sums differ by is the same
    if (type > 3) fatal("a query of kind %u", type);
    const uint32_t DONE = 0x80000000;
    if (!end) for (uint32_t i = 0; i < 0x40 && type != 3; i += 4) wr32(at + i, 0);
    if (!(type & 1)) for (int k = 0; k < (type ? 4 : 2); k++) {
        const uint64_t value = (k ? 0 : counters.passed) | uint64_t(DONE) << 32;
        memcpy(mem(at + k * 16 + (end ? 8 : 0)), &value, 8);
        if (k > 1 && !end) memset(mem(at + k * 16 + 8), 0, 8);
    }
    else for (int k = 0; k < 2; k++) {
        const uint32_t value = uint32_t(k ? counters.written : counters.needed), place = at + (end ? 16 : 0) + k * 8;
        wr32(place, type == 1 ? DONE : value);
        wr32(place + 4, type == 1 ? value : DONE);
    }
    asking = !end;
}

static bool seen(uint32_t type, uint32_t at) {
    // Whether anything passed, or everything fit in memory. The second is as Mesa's r600 driver describes it
    if (type == 3) return rd32(at + 16) - rd32(at) == rd32(at + 24) - rd32(at + 8);
    if (type != 2) fatal("drawing by a query of kind %u", type);
    uint64_t pairs[8], sum = 0;
    memcpy(pairs, mem(at), sizeof(pairs));
    for (int k = 0; k < 4; k++) sum += pairs[k * 2 + 1] - pairs[k * 2];
    return sum;
}

static void draw(uint32_t mode, uint32_t count, uint32_t first, uint32_t instances, const uint8_t *indices = nullptr, uint32_t type = 0,
        uint32_t firstInstance = 0) {
    State &state = *cur;
    drawCount++;
    if (!count) fatal("draw %u has no vertices, which hangs the GPU", drawCount);
    if (skipping) return; // Whole draws, so nothing's written to memory either
    if (state.shaderMode == 3) fatal("draw %u in the mode for compute shaders", drawCount);
    bool patches = mode & 0x80;
    // GX2's special states 3 and 7, which expand colors, change none that are drawn with: only depths and stencils
    const uint32_t special = (state.regs[0x202] >> 4) & 7;
    if (state.regs[0x202] & 0xF || (special > 1 && special < 6)) fatal("unknown color control %08X", state.regs[0x202]);
    // 1 is for clears, and 4 and 8 draw as always. 5 and 6 put depths in the colors, and 5 draws samples as if there was one
    const uint32_t depths = state.regs[0x343], more = state.regs[0x344];
    const bool known = (depths == 0 && (more == 0 || more == 0x10000)) || (depths == 3 && !more) || (depths == 0x860 && more == 0x4000200) || ((depths == 0x80C || depths == 0x88C) && more == 0x2A);
    if (depths == 3 && state.pixelShader[0x9C] & 1) fatal("a shader that gives depths in the state for clears isn't simulated");
    if (!known) fatal("draw %u in one of GX2's special states", drawCount);
    if (depths & 4 && (!(state.regs[0x202] >> 4 == 0xCC000) || state.blendEnable)) fatal("depths copied with other color controls");
    if (depths & 4 && !state.depth.image) fatal("copying depths without a depth buffer");

    // The vertices, and where each run of them that the restart index ends starts. Patches have theirs later
    std::vector<uint32_t> index, runs = { 0 };
    index.reserve(count);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t v = i;
        if (indices) {
            if (type != 0 && type != 1 && type != 4 && type != 9) fatal("unknown index type %u", type);
            const bool wide = type & 1, little = type < 2;
            v = wide ? word(indices + i * 4) : indices[i * 2] << 8 | indices[i * 2 + 1];
            if (little) v = wide ? __builtin_bswap32(v) : __builtin_bswap16(v);
            if (v == state.restart && !patches) {
                if (runs.back() != index.size()) runs.push_back(index.size());
                continue;
            }
        }
        index.push_back(v);
    }
    if (index.empty()) return;
    if (runs.back() != index.size()) runs.push_back(index.size());
    count = index.size();
    const bool geometry = state.shaderMode == 2;
    Patches inside;
    const int patchVertices = mode < 0x84 ? 2 : mode < 0x90 ? 3 : 4;
    if (patches) {
        inside = splitPatches(state, mode, index, !indices || type & 1, instances);
        if (inside.points.empty()) return;
        if (!inside.starts.empty()) instances = 1;
        mode = mode < 0x84 ? 2 : 4;
        count = inside.points.size();
    }
    if (!state.vertexShader.set || !state.pixelShader.set || !state.fetchShader.program || (geometry && !state.geometryShader.set))
        fatal("draw %u without shaders", drawCount);
    const auto &vs = state.vertexShader;
    const auto &ps = state.pixelShader;
    const auto &gs = state.geometryShader;
    // Programs are at their address, or else in the GX2R buffer WHB loads them to
    const uint32_t vsCode = vs[0xD4] ? vs[0xD4] : vs[0x124 + 12], psCode = ps[0xA8] ? ps[0xA8] : ps[0xD8 + 12];
    auto vsProgram = getProgram(vsCode, vs[0xD0], vs[0]);
    DrawInfo info;
    info.state = &state;
    info.ps = getProgram(psCode, ps[0xA4], ps[0]);
    // With a geometry shader the vertices' one gives it what it wants through a ring, and another gets what it gave to the screen
    std::shared_ptr<Program> gsProgram, copyProgram;
    if (geometry) {
        if (!gs[0x50] || !gs[0x58]) fatal("a geometry shader in a GX2R buffer isn't simulated");
        if (!state.rings[0].address || !state.rings[1].address) fatal("draw %u: a geometry shader without its rings", drawCount);
        gsProgram = getProgram(gs[0x50], gs[0x4C], gs[0]);
        copyProgram = getProgram(gs[0x58], gs[0x54], gs[0x10]);
    }
    for (const Program *program : { vsProgram.get(), info.ps.get(), gsProgram.get(), copyProgram.get() }) if (program && (state.shaderMode ? program->constants : program->blocks))
        fatal("draw %u reads constants from where shader mode %u doesn't have them", drawCount, state.shaderMode);
    uint32_t semantics = vs[0x40];
    const auto fetchProgram = getProgram(state.fetchShader.program, state.fetchShader.size, 0);
    const uint32_t firstVertex = first;

    // Match what the pixel shader takes with what the vertex shader gives, by their semantics
    uint32_t outputs = geometry ? gs[0x1C] : vs[0x0C];
    auto outputIds = [&](uint32_t i) { return geometry ? gs[0x20 + i * 4] : vs[0x10 + i * 4]; };
    auto findParam = [&](uint32_t semantic) {
        for (uint32_t i = 0; i < outputs * 4; i++)
            if (((outputIds(i / 4) >> ((i & 3) * 8)) & 0xFF) == semantic) return int(i);
        fatal("draw %u: the pixel shader takes %u, which the vertex shader doesn't give", drawCount, semantic);
    };
    info.inputCount = std::min(ps[0x10], ps[0x08] & 0x3F);
    for (int i = 0; i < info.inputCount; i++) {
        uint32_t control = ps[0x14 + i * 4];
        info.inputs[i] = { bool((control >> 10) & 1), bool((control >> 12) & 1), true, findParam(control & 0xFF) };
        if (info.inputs[i].param >= 8) fatal("too many parameters");
    }
    info.shaderMask = ps[0x94];
    const uint32_t given = geometry ? gs[0x0C] : vs[0x38];
    const bool ownSizes = ((given >> 16) & 1) && ((given >> 21) & 1); // Whether the vertex shader gives points' sizes
    const bool ownLayers = ((given >> 18) & 1) && ((given >> 21) & 1); // And which slices things go to
    // Buffers that vertices are written to, whose sizes the last shader before the screen has
    const bool streaming = state.regs[0x2AC] & 1;
    Memory streamed, ring;
    if (geometry ? gs[0x8C] : vs[0x110]) for (int i = 0; i < 4; i++) streamed.size[i] = (geometry ? gs[0x90 + i * 4] : vs[0x114 + i * 4]) / 4;
    std::vector<uint32_t> streamWords[4];
    std::vector<uint8_t> streamGiven[4];

    if (recorder && state.color[0].image) {
        // The interface's draws are the ones with 2 floats for each place
        const std::vector<VertexFetch> values = attributesOf(state);
        if (values.empty() || values[0].format != 0x1E) {
            for (const Surface &color : state.color) recorder->changed(color.image);
        }
        else if (indices || instances != 1) fatal("draw %u has %u instances or indices", drawCount, instances);
        else {
            std::vector<uint32_t> places = index;
            for (uint32_t &v : places) v += first;
            recorder->draw(state, *info.ps, psCode, ps[0xA4], mode, places);
        }
    }

    // Fetch and shade the vertices
    std::vector<ShadedVertex> shaded;
    static std::unique_ptr<Machine> machine(new Machine);
    Machine &m = *machine;
    Shared shared;
    shared.address = state.exports.address; shared.size = state.exports.size;
    m.shared = &shared;
    info.shared = info.ps->shares ? &shared : nullptr;
    auto fetchAll = [&](const VertexFetch *own, int n) {
        if (own) return fetchVertices(state, *own, own->to, m, n, firstVertex, firstInstance);
        // What the hardware gives is in the fetch shader's registers. The vertex shader's come after those, and what it wants is written there
        const int before = state.fetchShader.registers;
        for (const Clause &clause : fetchProgram->clauses) {
            for (const auto &group : clause.groups) runAlu(group, state.vertex.constants, Locked(), m, n);
            for (const VertexFetch &f : clause.values) {
                // An attribute goes in the register whose semantic has its location
                int gpr = f.op ? -1 : f.to;
                if (f.op) for (uint32_t i = 0; i < semantics && i < 32; i++)
                    if ((vs[0x44 + i * 4] & 0xFF) == f.to) { gpr = i + 1; break; }
                if (gpr >= 0 && gpr < vsProgram->gprs) fetchVertices(state, f, before + gpr, m, n, firstVertex, firstInstance);
            }
        }
        if (before) memmove(m.r[0], m.r[before], sizeof(m.r[0]) * vsProgram->gprs);
    };
    auto startVertices = [&](size_t start, int n) {
        if (patches) for (int l = 0; l < n; l++) {
            // Where it is in the patch, then the numbers of the patch's vertices
            const Inside &in = inside.points[(start + l) % count];
            const int numbers = patchVertices == 2 ? 1 : patchVertices == 3 ? 4 : 2;
            for (int k = 0; k < 4; k++) m.r[0][k][l] = m.r[1][k][l] = 0;
            m.r[0][3][l] = (start + l) / count; // The instance, as GX2's fetch shaders have it
            if (!inside.starts.empty()) m.r[0][3][l] = std::upper_bound(inside.starts.begin(), inside.starts.end(), start + l) - inside.starts.begin() - 1;
            if (inside.leveled) {
                // Or its number and their order, which GX2's fetch shaders make the numbers from
                const uint32_t lines[3] = { asBits(in.place[0]), in.vertices[1], in.vertices[0] }, quads[3] = { in.vertices[0], asBits(in.place[0]), asBits(in.place[1]) };
                for (int k = 0; k < 3; k++) m.r[0][k][l] = patchVertices == 2 ? lines[k] : patchVertices == 4 ? quads[k] : asBits(in.place[k]);
                m.r[1][0][l] = patchVertices == 4 ? in.vertices[1] : in.vertices[0];
                m.r[1][1][l] = patchVertices == 3 ? in.vertices[1] : 0;
                continue;
            }
            for (int k = 0; k < numbers && k < 3; k++) m.r[0][k][l] = asBits(in.place[k]);
            for (int k = 0; k < patchVertices; k++) {
                const uint32_t v = in.vertices[k];
                m.r[(numbers + k + (numbers == 2 && k)) / 4][(numbers + k + (numbers == 2 && k)) % 4][l] = v;
            }
        }
        else for (int l = 0; l < n; l++) {
            // The vertex, and the instance in the last one. The two between are instances over the fetch shader's divisors
            const uint32_t instance = (start + l) / count;
            m.r[0][0][l] = index[(start + l) % count];
            for (int k = 0; k < 2; k++) m.r[0][1 + k][l] = state.fetchShader.divisors[k] ? instance / state.fetchShader.divisors[k] : 0;
            m.r[0][3][l] = instance;
        }
    };
    auto takeVertices = [&](size_t start, int n) {
        for (int l = 0; l < n; l++) {
            ShadedVertex &v = shaded[start + l];
            for (int k = 0; k < 4; k++) v.position[k] = asFloat(m.outPosition[k][l]);
            for (uint32_t p = 0; p < 8 && p < outputs * 4; p++)
                for (int k = 0; k < 4; k++) v.params[p][k] = asFloat(m.outParam[p][k][l]);
            if (!std::isfinite(v.position[0]) || !std::isfinite(v.position[1]) || !std::isfinite(v.position[2]) || !std::isfinite(v.position[3])) {
                if ((state.regs[0x204] >> 22) & 1) continue; // Nothing's drawn, so it doesn't matter where
                fatal("draw %u: a vertex is at %g, %g, %g, %g", drawCount, v.position[0], v.position[1], v.position[2], v.position[3]);
            }
            v.size = ownSizes ? asFloat(m.outMisc[0][l]) : 0;
            v.layer = ownLayers ? int(m.outMisc[2][l]) : 0;
            project(state, v);
        }
        if (streaming) for (int i = 0; i < 4; i++) {
            streamWords[i].insert(streamWords[i].end(), streamed.words[i].begin(), streamed.words[i].end());
            streamGiven[i].insert(streamGiven[i].end(), streamed.given[i].begin(), streamed.given[i].end());
        }
    };
    if (!geometry) {
        m.memory = &streamed;
        shaded.resize(size_t(count) * instances);
        for (size_t start = 0; start < shaded.size(); start += LANES) {
            int n = std::min<size_t>(LANES, shaded.size() - start);
            startVertices(start, n);
            streamed.start(n);
            runProgram(*vsProgram, state.vertex, m, n, [&](const VertexFetch *own) { fetchAll(own, n); });
            takeVertices(start, n);
        }
    }
    else {
        // Every vertex, then every primitive, then every vertex that those gave
        std::vector<uint32_t> toGeometry, toScreen;
        const uint32_t each = vs[0x10C], whole = gs[0x88] & 0x7FFF, step = gs[0x14];
        const size_t before = size_t(count) * instances;
        ring.size[MemoryWrite::RING] = each;
        m.memory = &ring;
        for (size_t start = 0; start < before; start += LANES) {
            int n = std::min<size_t>(LANES, before - start);
            startVertices(start, n);
            ring.start(n);
            runProgram(*vsProgram, state.vertex, m, n, [&](const VertexFetch *own) { fetchAll(own, n); });
            toGeometry.insert(toGeometry.end(), ring.words[4].begin(), ring.words[4].end());
        }
        std::vector<Given> primitives;
        if (!patches) primitives = givenPrimitives(mode, runs, count, instances);
        else for (uint32_t instance = 0; instance < instances; instance++) for (size_t i = 0, k = mode == 2 ? 2 : 3; i < inside.numbers.size(); i++) {
            Given g = { {}, inside.numbers[i] };
            for (size_t j = 0; j < k; j++) g.vertices.push_back(instance * count + inside.given[i * k + j]);
            primitives.push_back(g);
        }
        // Vertices are in the ring in the order that they're first used
        // Indices find the last 16 that were put there, as they are before a primitive adds its own. Fits all 24 of the console's lists.
        // The halves of quads are primitives of their own for that
        std::vector<uint32_t> slots(before, UINT32_MAX), ordered;
        std::deque<std::pair<uint32_t, uint32_t>> known; // Indices and where they are
        size_t instance = 0;
        ordered.reserve(toGeometry.size());
        auto put = [&](uint32_t v) {
            ordered.insert(ordered.end(), toGeometry.begin() + size_t(v) * each, toGeometry.begin() + size_t(v + 1) * each);
            return uint32_t(ordered.size() / std::max(each, 1u) - 1);
        };
        for (Given &g : primitives) {
            if (!patches && indices) {
                if (g.vertices[0] / count != instance) known.clear();
                instance = g.vertices[0] / count;
                for (uint32_t &v : g.vertices) {
                    const uint32_t number = index[v % count];
                    auto found = std::find_if(known.begin(), known.end(), [&](const auto &k) { return k.first == number; });
                    if (found == known.end()) found = known.insert(known.end(), { number, put(v) });
                    v = found->second;
                }
                while (known.size() > 16) known.pop_front();
            }
            else for (uint32_t &v : g.vertices) {
                if (slots[v] == UINT32_MAX) slots[v] = put(v);
                v = slots[v];
            }
        }
        toGeometry.swap(ordered);
        patches = false; // From here on it's what the geometry shader gives
        ring.size[MemoryWrite::RING] = whole;
        ring.ring = &toGeometry;
        std::vector<uint32_t> places; // Where each vertex that's given is
        runs = { 0 };
        for (size_t start = 0; start < primitives.size(); start += LANES) {
            int n = std::min<size_t>(LANES, primitives.size() - start);
            for (int l = 0; l < n; l++) {
                // The primitive's number is after the first two vertices, as in Mesa's r600 driver
                static const uint8_t registers[6][2] = { { 0, 0 }, { 0, 1 }, { 0, 3 }, { 1, 0 }, { 1, 1 }, { 1, 2 } };
                const Given &given = primitives[start + l];
                for (size_t i = 0; i < 6; i++) m.r[registers[i][0]][registers[i][1]][l] = i < given.vertices.size() ? given.vertices[i] * each : 0;
                m.r[0][2][l] = given.number;
                m.r[1][3][l] = 0;
            }
            ring.start(n);
            runProgram(*gsProgram, state.geometry, m, n, [&](const VertexFetch *own) {
                if (!own) fatal("a geometry shader calls the fetch shader");
                fetchVertices(state, *own, own->to, m, n, 0, 0);
            });
            const size_t base = toScreen.size();
            toScreen.insert(toScreen.end(), ring.words[4].begin(), ring.words[4].end());
            for (int l = 0; l < n; l++) {
                uint32_t vertex = 0;
                for (Clause::Kind event : ring.events[l]) {
                    if (event != Clause::CUT) {
                        if ((vertex + 1) * step > whole) fatal("draw %u: a geometry shader gives more vertices than it has place for", drawCount);
                        places.push_back(base + size_t(l) * whole + vertex++ * step);
                    }
                    if (event != Clause::EMIT && runs.back() != places.size()) runs.push_back(places.size());
                }
                if (runs.back() != places.size()) runs.push_back(places.size());
            }
        }
        count = places.size();
        instances = 1;
        mode = gs[4] == 0 ? 1 : gs[4] == 1 ? 3 : 6; // Points, or strips
        if (gs[4] > 2) fatal("unknown primitive %u from a geometry shader", gs[4]);
        if (!count) return;
        streamed.ring = &toScreen;
        m.memory = &streamed;
        shaded.resize(count);
        for (size_t start = 0; start < count; start += LANES) {
            int n = std::min<size_t>(LANES, count - start);
            for (int l = 0; l < n; l++) {
                m.r[0][0][l] = places[start + l];
                for (int k = 1; k < 4; k++) m.r[0][k][l] = 0;
            }
            streamed.start(n);
            runProgram(*copyProgram, state.geometry, m, n, [&](const VertexFetch *own) { if (own) fetchVertices(state, *own, own->to, m, n, 0, 0); });
            takeVertices(start, n);
        }
    }
    for (auto &stream : state.streams) stream.drawn = true; // Also when nothing's written: the place that was set is known from then on
    if (streaming && patches) {
        // Every vertex once, one after the other, but what's written next goes after as many as the hardware counts. In a buffer that's too
        // small that's as many as fit, with the points that are out by then. With two buffers, as many as fit in both
        const uint32_t enabled = vs[0xC4], corners = patchVertices == 2 ? 2 : 3;
        size_t counted = inside.steps.size() * instances;
        for (const auto &stream : state.streams) if (stream.rectangles) fatal("writing what's split to memory after rectangles isn't simulated");
        for (int i = 0; i < 4; i++) if (((enabled >> i) & 1) && streamed.size[i]) {
            const auto &to = state.streams[i];
            counted = std::min<size_t>(counted, to.at < to.size ? (to.size - to.at) / (corners * streamed.size[i] * 4) : 0);
        }
        const size_t each = inside.steps.size(), out = counted ? (counted - 1) / each * inside.points.size() + inside.steps[(counted - 1) % each] : 0;
        for (int i = 0; i < 4; i++) {
            if (!((enabled >> i) & 1)) continue;
            auto &to = state.streams[i];
            const uint32_t size = streamed.size[i];
            for (size_t w = 0; w < out * size; w++) if (streamGiven[i][w]) memcpy(mem(to.address + to.at + w * 4), &streamWords[i][w], 4);
            to.at += counted * corners * size * 4;
        }
        counters.needed += inside.steps.size() * instances;
        counters.written += counted;
    }
    else if (streaming) {
        // Whole primitives, each with all of its vertices. What doesn't fit in one of the buffers isn't written to any, and what comes
        // after it isn't either, even if it would fit
        const uint32_t enabled = geometry ? gs[0x48] : vs[0xC4];
        bool full = false;
        // Rectangles are written without looking at how much fits. What's next goes after them, but isn't counted from there
        const bool rectangles = mode == 17;
        auto write = [&](std::initializer_list<size_t> list) {
            for (int i = 0; i < 4; i++) if (((enabled >> i) & 1) && !rectangles) {
                const auto &to = state.streams[i];
                const size_t end = to.at + list.size() * streamed.size[i] * 4;
                if (end > to.size && end - to.rectangles <= to.size) fatal("a buffer that's full if rectangles count isn't simulated");
                if (end > to.size) full = true;
            }
            counters.needed++;
            if (full) return;
            counters.written++;
            for (size_t v : list) for (int i = 0; i < 4; i++) {
                if (!((enabled >> i) & 1)) continue;
                auto &to = state.streams[i];
                if (rectangles) to.rectangles += streamed.size[i] * 4;
                for (uint32_t w = 0; w < streamed.size[i]; w++, to.at += 4)
                    if (streamGiven[i][v * streamed.size[i] + w]) memcpy(mem(to.address + to.at), &streamWords[i][v * streamed.size[i] + w], 4);
            }
        };
        assemble(mode, runs, count, instances, [&](size_t a) { write({ a }); }, [&](size_t a, size_t b) { write({ a, b }); },
            [&](size_t a, size_t b, size_t c, uint32_t) { write({ a, b, c }); });
    }
    if ((state.regs[0x204] >> 22) & 1) return; // Nothing gets past the vertices without the rasterizer

    // What's drawn to
    bool depthUsed = state.zTest || state.stencilTest;
    info.left = std::max(state.scissor[0], 0); info.top = std::max(state.scissor[1], 0);
    info.right = state.scissor[2]; info.bottom = state.scissor[3];
    info.samples = 1;
    bool colors = false;
    for (int t = 0; t < 2; t++) {
        if (!state.colorWrite || !(state.channels[t] & (info.shaderMask >> (t * 4)) & 15) || !state.color[t].image) continue;
        colors = true;
        info.samples = state.color[t].samples;
        info.right = std::min<int>(info.right, state.color[t].width);
        info.bottom = std::min<int>(info.bottom, state.color[t].height);
    }
    if (depthUsed) {
        if (!state.depth.image) fatal("draw %u tests a depth buffer that isn't set", drawCount);
        if (!isDepth(state.depth.format)) fatal("draw %u tests a depth buffer of format %X", drawCount, state.depth.format);
        if (colors && info.samples != int(state.depth.samples)) fatal("draw %u mixes sample counts", drawCount);
        info.samples = state.depth.samples;
        info.right = std::min<int>(info.right, state.depth.width);
        info.bottom = std::min<int>(info.bottom, state.depth.height);
    }
    // Samples are still counted as the target has them when none of its channels are written
    for (int t = 0; t < 2; t++) info.places[t] = placesOf(state.color[t]);
    if (!colors && !depthUsed && state.color[0].image) info.samples = state.color[0].samples;
    info.shade = colors || state.alphaTest || (state.alphaToMask & 1) || info.ps->kills || info.ps->depth;
    // Shaders tell the GPU if they drop pixels, as all that a compiler makes do. If not it does the tests before them
    const bool drops = state.pixelShader[0x9C] & 0x40;
    info.early = depthUsed && info.ps->kills && !drops && !(state.alphaToMask & 1) && !(info.ps->depth && state.alphaTest);
    if (info.early && state.alphaTest) fatal("an alpha test, with a shader that drops pixels without telling, isn't simulated");
    info.grouped = info.ps->together;
    info.blocks = info.ps->shares || info.grouped;
    if (info.ps->shares) info.shade = true;
    if (info.blocks) {
        // What the alpha test drops writes as well, but not what depth and stencil tests do when they come first
        // Shaders that give depths always go before the tests
        info.late = depthUsed && (info.ps->depth || state.alphaToMask & 1 || state.alphaTest || (info.ps->kills && drops));
    }
    info.tested = info.grouped && depthUsed && !info.late && !(state.regs[0x343] & 4);
    for (const Clause &clause : info.ps->clauses) for (const Fetch &f : clause.fetches) if ((!(f.op & 5) || f.op == GET_LEVEL) && f.texture < 16 && f.sampler < 18) {
        const Sampler &sampler = state.pixel.samplers[f.sampler];
        info.blocks |= f.op == GET_LEVEL || state.pixel.textures[f.texture].levels || sampler.filter() != sampler.minFilter() || sampler.filter() & 4;
    }
    info.masked = false;
    for (int i = 0; i < 4; i++) info.masked |= (state.sampleMask >> (i * 8) & ((1 << info.samples) - 1)) != (1u << info.samples) - 1;
    uint32_t width = state.color[0].image ? state.color[0].width : state.depth.width;
    info.trace = traceX >= 0 && (!traceWidth || width == traceWidth);
    if (info.trace) {
        fprintf(stderr, "draw %u: mode %u, %u vertices from %u, %u instances, shader %08X, target %08X %ux%u masks %X %X, z %d "
            "func %d write %d, stencil %d func %d ref %02X mask %02X write %02X ops %d %d %d, alpha %d %d %g, blend %d, "
            "viewport %g %g %g %g %g %g\n", drawCount, mode, count, first, instances, psCode, state.color[0].image, width,
            state.color[0].height, state.channels[0], state.channels[1], state.zTest, state.zFunc, state.zWrite,
            state.stencilTest, state.stencils[0].func, state.stencils[0].ref, state.stencils[0].mask, state.stencils[0].write,
            state.stencils[0].pass, state.stencils[0].zFail, state.stencils[0].fail,
            state.alphaTest, state.alphaFunc, state.alphaRef, state.blendEnable, state.viewport[0], state.viewport[1],
            state.viewport[2], state.viewport[3], state.viewport[4], state.viewport[5]);
    }
    if (info.left >= info.right || info.top >= info.bottom) return;

    // Put the primitives together, then have every worker draw its rows of all of them
    std::vector<Setup> setups;
    std::deque<std::array<ShadedVertex, 3>> corners; // Of lines
    std::deque<ShadedVertex> made; // Where shapes were cut
    double area = 0;
    auto offsetOf = [&](Setup &s, int side, bool on, double furthest) { return on ? depthOffset(state, &s.depth.inTile, side, furthest) : 0.0; };
    // Points with the middle outside of the view are dropped, but the corners of polygons aren't
    auto point = [&](const ShadedVertex &v, bool back, double offset, bool corner = false) {
        if (v.clipped || (v.outside && !corner)) return;
        float size[2] = { state.pointSize[0], state.pointSize[1] };
        if (ownSizes) {
            // Rounded to eighths, as the ones that are set. When the limits are the wrong way around, what's over the upper one gets
            // that, and the rest the lower one
            const float cut = floorf(v.size * 8) / 8, own = floorf(v.size * 8 + 0.5f) / 8;
            size[0] = size[1] = cut > state.pointLimits[1] ? state.pointLimits[1] : cut < state.pointLimits[0] ? state.pointLimits[0] : own;
        }
        setups.emplace_back();
        setupPoint(v, size, setups.back());
        setups.back().back = back;
        setups.back().offset = offset;
        area += size[0] * size[1];
    };
    auto segment = [&](const ShadedVertex &a, const ShadedVertex &b, bool back, double offset, bool own = false) {
        // Lines with both ends beyond one side are dropped, even when they're wide enough to reach back in. The sides of polygons aren't
        if (rules.dropOutside && own && (a.outside & b.outside)) return;
        Outline ends;
        ends.v = { &a, &b };
        ends.sides = { 0, -1 };
        if (a.clipped || b.clipped) clip(state, ends, true, made);
        if (ends.v.empty() || nowhere(*ends.v[0]) || nowhere(*ends.v[1])) return; // For lines that's a guess
        Setup s;
        corners.emplace_back();
        if (!setupLine(*ends.v[0], *ends.v[1], state.lineWidth, s, corners.back().data(), ends.from)) return;
        s.back = back;
        s.offset = own ? offsetOf(s, 0, state.offsetOthers, std::max(ends.v[0]->z, ends.v[1]->z)) : offset;
        setups.push_back(s);
    };
    const bool rectangles = mode == 17;
    auto line = [&](size_t a, size_t b) { segment(shaded[a], shaded[b], false, 0, true); };
    auto triangle = [&](size_t a, size_t b, size_t c, uint32_t hidden) {
        Outline shape;
        shape.v = { &shaded[a], &shaded[b], &shaded[c] };
        shape.sides = { 0, 1, 2 };
        if (shaded[a].outside & shaded[b].outside & shaded[c].outside) return;
        if (rectangles) {
            // Those are never culled, always fronts and always filled
            if (shaded[a].clipped || shaded[b].clipped || shaded[c].clipped) fatal("draw %u: a rectangle that has to be cut isn't simulated", drawCount);
            Setup s = {};
            if (nowhere(shaded[a]) || nowhere(shaded[b]) || nowhere(shaded[c]) || !setupTriangle(shaded[a], shaded[b], shaded[c], s, {}, true)) return;
            setupRectangle(s);
            s.offset = offsetOf(s, 0, state.offsets[0], std::max({ shaded[a].z, shaded[b].z, shaded[c].z }));
            area += double(s.c[2] + s.c[0]) * (s.c[3] + s.c[1]) / 65536;
            setups.push_back(s);
            return;
        }
        if (shaded[a].clipped || shaded[b].clipped || shaded[c].clipped) clip(state, shape, false, made);
        for (size_t i = 1; i + 1 < shape.v.size(); i++) {
            const ShadedVertex &p = *shape.v[0], &q = *shape.v[i], &r = *shape.v[i + 1];
            if (nowhere(p) || nowhere(q) || nowhere(r)) continue; // Only these pieces go
            Setup s = {};
            if (!setupTriangle(p, q, r, s, shape.from) && !state.modes) continue; // Without an area it can still have sides and corners
            const double size = double(q.x - p.x) * (r.y - p.y) - double(q.y - p.y) * (r.x - p.x);
            s.back = !size || (size > 0) != state.frontClockwise; // Rows go down, so it's clockwise when this is positive. Without an area it's a back
            if (state.cull[s.back]) continue;
            s.offset = offsetOf(s, s.back, state.offsets[s.back], std::max({ p.z, q.z, r.z }));
            const int as = state.modes ? state.mode[s.back] : 2;
            if (as == 2) {
                if (!size) continue;
                area += std::abs(size) / (2 * 65536);
                setups.push_back(s);
                continue;
            }
            // The piece's sides or corners instead, but not where it was cut or split. Each side is cut on its own, as a line
            const size_t v[3] = { a, b, c }, last = shape.v.size() - 1;
            const int sides[3] = { i == 1 ? shape.sides[0] : -1, shape.sides[i], i + 1 == last ? shape.sides[last] : -1 };
            for (int side : sides) {
                if (side < 0 || ((hidden >> side) & 1)) continue;
                if (as == 1) segment(shaded[v[side]], shaded[v[(side + 1) % 3]], s.back, s.offset);
                else point(shaded[v[side]], s.back, s.offset, true);
            }
        }
    };
    // The values that don't change come from the last vertex, in every kind of primitive, and the slice from the first
    auto to = [&](size_t from, size_t v, size_t last) {
        for (size_t i = from; i < setups.size(); i++) {
            setups[i].layer = shaded[v].layer;
            setups[i].whole = &shaded[last];
        }
    };
    // What tessellation makes is between the points that it lists
    const size_t vertexCount = count;
    if (patches) {
        count = inside.corners.size();
        runs = { 0, count };
    }
    auto real = [&](size_t a) { return patches ? a / count * vertexCount + inside.corners[a % count] : a; };
    assemble(mode, runs, count, instances, [&](size_t a) {
        const size_t from = setups.size();
        point(shaded[a], false, state.offsetOthers ? depthOffset(state, nullptr, 0, shaded[a].z) : 0);
        to(from, a, a);
    }, [&](size_t a, size_t b) {
        a = real(a); b = real(b);
        const size_t from = setups.size();
        line(a, b);
        to(from, a, b);
    }, [&](size_t a, size_t b, size_t c, uint32_t hidden) {
        a = real(a); b = real(b); c = real(c);
        const size_t from = setups.size();
        triangle(a, b, c, hidden);
        to(from, a, c);
    });
    // What the GPU reads while it's drawing over it depends on when its caches are written out; here it's what was there
    // before the draw, so at least it doesn't depend on the order pixels are drawn in
    std::vector<std::vector<uint8_t>> copies;
    std::vector<Surface*> copied;
    auto snapshot = [&](Surface &texture) {
        for (int t = 0; t < 2; t++) {
            const Surface &target = state.color[t];
            if (!target.image || texture.image >= target.image + target.imageSize || target.image >= texture.image + texture.imageSize) continue;
            copies.emplace_back(texture.at(0, 0), texture.at(0, 0) + texture.imageSize);
            texture.copy = copies.back().data();
            copied.push_back(&texture);
            break;
        }
    };
    if (!rules.readsDrawn) for (int i = 0; i < 16; i++) {
        Texture &texture = state.pixel.textures[i];
        if (!texture.valid || !((info.ps->textures >> i) & 1)) continue;
        snapshot(texture.surface);
        if (texture.whole) snapshot(*texture.whole);
        if (texture.levels) {
            // The first level is also stored separately for sampling without mipmaps.
            Surface &first = texture.levels->front();
            if ((first.copy = texture.surface.copy)) copied.push_back(&first);
            for (size_t j = 1; j < texture.levels->size(); j++) snapshot((*texture.levels)[j]);
        }
    }
    size_t now = 0, end = 0;
    std::function<void(int, int)> job = [&](int part, int parts) {
        for (size_t i = now; i < end; i++) drawSetup(info, setups[i], *workers[part], part, parts);
    };
    for (; now < setups.size(); now = end) {
        // Everything that goes to one slice at once
        const int layer = setups[now].layer;
        for (end = now; end < setups.size() && setups[end].layer == layer; ) end++;
        std::unique_ptr<State> moved;
        if (layer) {
            moved.reset(new State(state));
            for (Surface *s : { &moved->color[0], &moved->color[1], &moved->depth }) {
                // Others can still be set from before
                const int t = s - moved->color;
                if (!s->image || !(s == &moved->depth ? depthUsed : state.colorWrite && (state.channels[t] & (info.shaderMask >> (t * 4)) & 15))) continue;
                if (layer < 0 || uint32_t(layer) >= s->shown) fatal("draw %u: slice %d of %u", drawCount, layer, s->shown);
                s->image += layer * s->slice;
            }
            info.state = moved.get();
        }
        if (info.grouped) {
            // One after the other, since what runs together can be from more than one of them
            workers[0]->batch.n = 0;
            for (size_t i = now; i < end; i++) drawSetup<true>(info, setups[i], *workers[0], 0, 1);
            finishBatch<true>(info, setups[now], *workers[0]);
        }
        else pool->run(job, area > 4000 && !info.trace);
        info.state = &state;
    }
    for (auto &worker : workers) { counters.passed += worker->passed; worker->passed = 0; }
    for (Surface *surface : copied) surface->copy = nullptr;
}

static void dispatch(uint32_t groups) {
    // Compute shaders run as if for vertices, which only have their number. A console ran 64 for every group, whatever size the shader
    // says they are, and all but the first register have what others left in them. Uniform blocks, textures and samplers are the vertices' ones
    const State &state = *cur;
    if (skipping || asking) fatal("compute shaders with a query aren't simulated");
    if (state.shaderMode != 3 || !state.compute.program) fatal("a compute shader that isn't set, or not in its mode");
    if (!groups) fatal("compute shaders for no groups");
    const auto program = getProgram(state.compute.program, state.compute.size, state.compute.resources);
    for (const Clause &clause : program->clauses) if (clause.kind != Clause::ALU && clause.kind != Clause::MEMORY && clause.kind != Clause::FLOW && clause.kind != Clause::TEX)
        fatal("compute shaders that read vertices or export to elsewhere aren't simulated");
    if (program->constants) fatal("a compute shader reads the register file");
    static std::unique_ptr<Machine> machine(new Machine);
    Machine &m = *machine;
    Shared shared;
    shared.address = state.exports.address; shared.size = state.exports.size;
    m.shared = &shared;
    for (uint32_t start = 0; start < groups * 64; start += LANES) {
        const int n = std::min<uint32_t>(LANES, groups * 64 - start);
        memset(m.r[0], 0, sizeof(m.r[0]) * program->gprs);
        for (int l = 0; l < n; l++) m.r[0][0][l] = start + l;
        runProgram(*program, state.vertex, m, n, [](const VertexFetch*) { fatal("a compute shader reads vertices"); });
    }
    m.shared = nullptr;
}

// ---------------------------------------------------------------------------------------------------------------------
// GX2

static void setRegister(State &s, uint32_t reg, uint32_t v) {
    // Keep a register, and take what it means apart. Draws look at the ones that can ask for something that isn't simulated
    if (reg >= 0x2900 && reg < 0x2A48 && (reg & 0x7F) < 72) {
        // Borders' colors, for the pixel, vertex and geometry shaders' samplers
        const int stage = (reg - 0x2900) >> 7, at = reg & 0x7F;
        {
            // The console changes these at once, even for draws from before that it's yet to do
            float &color = (stage == 2 ? s.geometry : stage ? s.vertex : s.pixel).samplers[at / 4].color[at % 4];
            if (asBits(color) != v && bordersRead) fatal("a border's color changes without waiting for the draws before it, which may get it too");
            color = asFloat(v);
        }
        if (s.shadow) memcpy(mem(s.shadow - 0x2C00 + (reg - 0x2000) * 4), &v, 4);
        return;
    }
    const uint32_t i = reg - 0xA000;
    if (i >= 0x400) fatal("unknown register %X", reg);
    s.regs[i] = v;
    if (s.shadow) memcpy(mem(s.shadow + i * 4), &v, 4); // Little-endian
    auto bits = [&](int first, int count) { return (v >> first) & ((1u << count) - 1); };
    switch (reg) {
        case 0xA00A: case 0xA00B: break; // What clears of hierarchical depths leave, which there are none of
        case 0xA08E: s.channels[0] = bits(0, 4); s.channels[1] = bits(4, 4); break;
        case 0xA090: s.scissor[0] = bits(0, 15); s.scissor[1] = bits(16, 15); break;
        case 0xA091: s.scissor[2] = bits(0, 15); s.scissor[3] = bits(16, 15); break;
        case 0xA0B4: s.zMin = asFloat(v); break;
        case 0xA0B5: s.zMax = asFloat(v); break;
        case 0xA103: s.restart = v; break;
        case 0xA104: s.alphaFunc = bits(0, 3); s.alphaTest = bits(3, 1); break;
        case 0xA105: case 0xA106: case 0xA107: case 0xA108:
            s.blendColor[reg - 0xA105] = asFloat(v);
            break;
        case 0xA10C: case 0xA10D: {
            State::Stencil &st = s.stencils[reg - 0xA10C];
            st.ref = bits(0, 8); st.mask = bits(8, 8); st.write = bits(16, 8);
            break;
        }
        case 0xA10E: s.alphaRef = asFloat(v); break;
        case 0xA10F: case 0xA110: case 0xA111: case 0xA112: case 0xA113: case 0xA114: s.viewport[reg - 0xA10F] = asFloat(v); break;
        case 0xA1E0: case 0xA1E1:
            s.blend[reg - 0xA1E0] = { int(bits(0, 5)), int(bits(8, 5)), int(bits(5, 3)), bool(bits(29, 1)), int(bits(16, 5)), int(bits(24, 5)), int(bits(21, 3)) };
            break;
        case 0xA1E2: case 0xA1E3: case 0xA1E4: case 0xA1E5: case 0xA1E6: case 0xA1E7: break; // Of targets that can't be set
        case 0xA200:
            s.stencilTest = bits(0, 1); s.zTest = bits(1, 1); s.zWrite = bits(2, 1); s.zFunc = bits(4, 3); s.backStencil = bits(7, 1);
            for (int i = 0; i < 2; i++) {
                State::Stencil &st = s.stencils[i];
                const int at = 8 + i * 12;
                st.func = bits(at, 3); st.fail = bits(at + 3, 3); st.pass = bits(at + 6, 3); st.zFail = bits(at + 9, 3);
            }
            break;
        case 0xA202: s.blendEnable = bits(8, 8); s.colorWrite = !bits(4, 3); s.logicOp = bits(16, 8); break;
        case 0xA204: s.zClip = bits(26, 2) != 3; s.halfZ = bits(19, 1); break;
        case 0xA206: // Whether places are the shader's own, in pixels
            if (v != 0x43F && v != 0x300) fatal("unknown places %08X", v);
            s.ownPlaces = v == 0x300;
            break;
        case 0xA293: case 0xA343: case 0xA344: break; // What GX2's own clears, copies and expansions set, which draws with it would need
        case 0xA34A: case 0xA34B: break; // What hierarchical stencils keep, which there are none of
        case 0xA205:
            s.cull[0] = bits(0, 1); s.cull[1] = bits(1, 1); s.frontClockwise = bits(2, 1); s.modes = bits(3, 2);
            s.mode[0] = bits(5, 3); s.mode[1] = bits(8, 3);
            s.offsets[0] = bits(11, 1); s.offsets[1] = bits(12, 1); s.offsetOthers = bits(13, 1);
            break;
        case 0xA2AC: break; // Whether vertices are written to memory
        case 0xA285: case 0xA286: case 0xA287: break; // How things are tessellated, which draws with it would need
        case 0xA280: s.pointSize[0] = bits(16, 16) / 8.0f; s.pointSize[1] = bits(0, 16) / 8.0f; break;
        case 0xA281: s.pointLimits[0] = bits(0, 16) / 8.0f; s.pointLimits[1] = bits(16, 16) / 8.0f; break;
        case 0xA282: s.lineWidth = bits(0, 16) / 8.0f; break;
        case 0xA303: s.guard[1] = asFloat(v); break;
        case 0xA305: s.guard[0] = asFloat(v); break;
        case 0xA304: case 0xA306: break; // The same for dropping things, which is always at the view's sides
        case 0xA312: s.sampleMask = v; break;
        case 0xA351: s.alphaToMask = v; break;
        case 0xA37F: s.offsetLimit = asFloat(v); break;
        case 0xA380: case 0xA381: case 0xA382: case 0xA383: s.offset[(reg - 0xA380) / 2][reg & 1] = asFloat(v); break;
        default: fatal("unknown register %X", reg);
    }
}

// Pictures of the TV and GamePad: LATTE_SHOTS=path:N,N,... saves those of these swaps, counted from 1, and path:/N of every Nth
struct Shot { uint32_t width, height; std::vector<uint8_t> pixels; };
static Shot shots[2];
static std::string shotPath;
static std::vector<uint32_t> shotSwaps;
static uint32_t swaps, shotEvery, shownImages[2];
static bool shotDue(uint32_t swap) {
    return (shotEvery && swap % shotEvery == 0) || std::find(shotSwaps.begin(), shotSwaps.end(), swap) != shotSwaps.end();
}

static void clearColor(const Surface &s, const float *color) {
    if (uint8_t *all = placesOf(s)) memset(all, 0, size_t(s.pitch) * s.height);
    uint8_t value[16] = {};
    State state;
    state.color[0] = s;
    float with[4];
    // In the formats of depths and stencils both are asked for as whole numbers, but for one
    const bool depths = (s.format & 0x3F) == D24S8 || s.format == 0x81C;
    const uint32_t kind = depths ? s.format == 0x811 ? uint32_t(FLOAT) : uint32_t(UINT) : s.format >> 8;
    for (int k = 0; k < 4; k++) {
        with[k] = s.format == 0x811 ? color[k] : Rules::flushed(color[k]);
        // Whole numbers are asked for as floats. The signed ones of 10 bits are limited as if they had no sign, and with the alpha
        // first it's always 0
        const double most = kind == UINT ? 4294967295.0 : 2147483647.0;
        if (kind == UINT || kind == SINT) with[k] = asFloat(s.format == 0x11B || !(color[k] == color[k]) ? 0 :
            uint32_t(int64_t(std::min(std::max(double(color[k]), kind == UINT ? 0.0 : -2147483648.0), most))));
    }
    if (s.format == 0x319 || s.format == 0x219) {
        state.color[0].format = s.format == 0x319 ? 0x119 : 0x019;
        state.color[0].bytes = 4;
    }
    if (s.format == 0x00B) for (int k = 0; k < 4; k++) with[k] = color[3 - k]; // The other way around from when it's drawn to
    if (depths) {
        uint32_t depth = asBits(with[0]), stencil = std::min(asBits(with[1]), 255u);
        // Those bits are the depth's then, but as a float's they're nearly always too small. In the other one all but 0 and the smallest float give the largest,
        // and the stencil is the lower half of a float of 16 bits
        if (s.format == D24S8) depth = with[0] == with[0] ? rules.depth24(Rules::flushed(with[0])) : 0;
        else if (s.format == 0x811) {
            state.color[0].format = 0x806;
            state.color[0].bytes = 2;
            writeColor(state, 0, &with[1], 1, value);
            stencil = value[0];
            depth = depth > 1 ? 0xFFFFFF : depth;
        }
        DepthPlace(s, value).set(depth, stencil);
    }
    else writeColor(state, 0, with, 15, value);
    // Of all the formats, just this one keeps the sign of what isn't a number
    if (s.format == 0x810) for (int k = 0; k < 2; k++) if (with[k] != with[k]) value[k * 2 + 1] = std::signbit(with[k]) ? 0xFE : 0x7E;
    // What's past the width of a row stays as it was
    for (uint32_t y = 0; y < s.height; y++) {
        uint8_t *to = s.at(0, y);
        for (size_t i = 0; i < size_t(s.width) * s.samples; i++) memcpy(to + i * s.bytes, value, s.bytes);
    }
}

static void copyRows(const Surface &from, const Surface &to, int x, int y, int width, int height, int toX, int toY) {
    if (from.format != to.format || from.samples != to.samples) fatal("unknown copy");
    if (from.block > 1) {
        // Whole blocks
        x /= 4; y /= 4; toX /= 4; toY /= 4;
        width = std::min({ (width + 3) / 4, int(from.width + 3) / 4 - x, int(to.width + 3) / 4 - toX });
        height = std::min({ (height + 3) / 4, int(from.height + 3) / 4 - y, int(to.height + 3) / 4 - toY });
        for (int row = 0; width > 0 && row < height; row++) memmove(to.at(toX, toY + row), from.at(x, y + row), size_t(width) * from.bytes);
        return;
    }
    // Only what both have, a guess
    if (x < 0 || y < 0 || toX < 0 || toY < 0) fatal("a copy from or to before a surface");
    width = std::min({ width, int(from.width) - x, int(to.width) - toX });
    height = std::min({ height, int(from.height) - y, int(to.height) - toY });
    if (width <= 0) return;
    for (int row = 0; row < height; row++) memmove(to.at(toX, toY + row), from.at(x, y + row), size_t(width) * from.bytes * from.samples);
}

static void resolve(const Surface &from, const Surface &to) {
    if (from.format != to.format || (from.samples != 2 && from.samples != 4) || to.samples != 1) fatal("unknown resolve");
    if (to.tileMode == 1 || to.tileMode == 0x10) fatal("resolving to a linear surface, which a console leaves empty");
    if (from.format != RGBA8) {
        if (from.format >> 8 == UINT || from.format >> 8 == SINT) fatal("resolving whole numbers");
        const Layout &l = layoutOf(from.format);
        const uint8_t *places = placesOf(from);
        for (uint32_t y = 0; y < std::min(from.height, to.height); y++) for (uint32_t x = 0; x < std::min(from.width, to.width); x++) {
            float each[4][4], all[4] = {};
            uint8_t counts[4] = {};
            int count = 0, last = -1, before = 0;
            for (int place = places ? 3 : 0; place >= 0; place--) for (uint32_t i = 0; i < from.samples; i++) {
                if (places && ((places[y * from.pitch + x] >> (i * 2)) & 3) != place) continue;
                if (places && place == last && !memcmp(from.at(x, y, i), from.at(x, y, before), from.bytes)) {
                    counts[count - 1]++;
                    continue;
                }
                Texel t;
                readTexel(from, 0, 0, from.at(x, y, i), t);
                last = place;
                before = i;
                counts[count] = 1;
                for (int k = 0; k < l.channels; k++) each[k][count] = numberOf(from.format, t, k, true);
                count++;
            }
            for (int k = 0; k < l.channels; k++) all[isTurned(from.format) ? 3 - k : k] = Rules::average(each[k], counts, count, from.samples, from.format >> 8 == FLOAT, l.bits[0] == 32);
            storeOther(to, all, 15, true, to.at(x, y));
        }
        return;
    }
    for (uint32_t y = 0; y < std::min(from.height, to.height); y++) {
        for (uint32_t x = 0; x < std::min(from.width, to.width); x++) {
            const uint8_t *p = from.at(x, y);
            uint8_t *o = to.at(x, y);
            for (int k = 0; k < 4; k++) o[k] = from.samples == 2 ? rules.resolve2(p[k], p[4 + k]) : rules.resolve4(p[k], p[4 + k], p[8 + k], p[12 + k]);
        }
    }
}

void latteInit(uint8_t *memory) {
    base = memory;
    fesetenv(FE_DFL_DISABLE_DENORMS_ENV);
    rules.init();
    // Next to this file
    std::string path = __FILE__;
    path = path.substr(0, path.rfind('/') + 1) + "reciprocals.bin";
    std::vector<uint8_t> packed(1 << 20), bits(Rules::MANTISSAS / 8);
    FILE *file = fopen(path.c_str(), "rb");
    uLongf size = file ? fread(packed.data(), 1, packed.size(), file) : 0, got = bits.size();
    if (file) fclose(file);
    if (uncompress(bits.data(), &got, packed.data(), size) != Z_OK || got != bits.size()) fatal("can't read %s", path.c_str());
    rules.recipUp = bits;
    int count = getenv("LATTE_THREADS") ? atoi(getenv("LATTE_THREADS")) : std::min(6u, std::thread::hardware_concurrency());
    pool = new Pool;
    pool->init(count);
    for (int i = 0; i < pool->count; i++) workers.emplace_back(new Worker);
    if (const char *pixel = getenv("LATTE_PIXEL")) sscanf(pixel, "%d,%d", &traceX, &traceY);
    if (const char *width = getenv("LATTE_WIDTH")) traceWidth = atoi(width);
    if (const char *list = getenv("LATTE_RECORD")) {
        recordPath = list;
        size_t colon = recordPath.rfind(':');
        if (colon == std::string::npos) fatal("LATTE_RECORD is path:N,N,...");
        recordPath.resize(colon);
        for (const char *at = list + colon + 1; at && *at; at = strchr(at, ',') ? strchr(at, ',') + 1 : nullptr) recordSwaps.push_back(atoi(at));
        if (std::find(recordSwaps.begin(), recordSwaps.end(), 1) != recordSwaps.end()) recorder.reset(new Recorder);
    }
    if (const char *list = getenv("LATTE_SHOTS")) {
        shotPath = list;
        size_t colon = shotPath.rfind(':');
        if (colon == std::string::npos) fatal("LATTE_SHOTS is path:N,N,... or path:/N");
        const char *at = list + colon + 1;
        shotPath.resize(colon);
        if (*at == '/') shotEvery = atoi(at + 1);
        else for (; at && *at; at = strchr(at, ',') ? strchr(at, ',') + 1 : nullptr) shotSwaps.push_back(atoi(at));
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// What GX2 gives the GPU to do. It's done at once, or kept in a display list if one is being made

struct Command {
    uint32_t call, r[10]; // The last two are the first on the stack
    float f[4];
    std::vector<uint8_t> data[4]; // What its pointers pointed to, which the caller can change afterwards
};

struct Pointed { int argument; uint32_t size; };

static bool isCommand(uint32_t call, const uint32_t *r, Pointed (&to)[4]) {
    // Whether a call is one of them, and what of the caller's memory it takes with it
    const uint32_t SURFACE = 0x74, COLOR = 0x9C, DEPTH = 0xAC, TEXTURE = 0x9C, SAMPLER = 12;
    auto takes = [&](std::initializer_list<Pointed> list) { std::copy(list.begin(), list.end(), to); return true; };
    switch (call) {
        case CALL_GX2SetColorBuffer: return takes({ { 0, COLOR } });
        case CALL_GX2SetDepthBuffer: return takes({ { 0, DEPTH } });
        case CALL_GX2ExpandAAColorBuffer: return takes({ { 0, COLOR } });
        case CALL_GX2ResolveAAColorBuffer: return takes({ { 0, COLOR }, { 1, SURFACE } });
        case CALL_GX2ConvertDepthBufferToTextureSurface: return takes({ { 0, DEPTH }, { 1, SURFACE } });
        case CALL_GX2CopySurface: return takes({ { 0, SURFACE }, { 3, SURFACE } });
        case CALL_GX2CopySurfaceEx: return takes({ { 0, SURFACE }, { 3, SURFACE }, { 7, r[6] * 16 }, { 8, r[6] * 8 } });
        case CALL_GX2SetPixelTexture: case CALL_GX2SetVertexTexture: case CALL_GX2SetGeometryTexture: return takes({ { 0, TEXTURE } });
        case CALL_GX2SetPixelSampler: case CALL_GX2SetVertexSampler: case CALL_GX2SetGeometrySampler: return takes({ { 0, SAMPLER } });
        case CALL_GX2SetFetchShader: return takes({ { 0, 0x20 } });
        case CALL_GX2SetVertexShader: return takes({ { 0, 0x134 } });
        case CALL_GX2SetPixelShader: return takes({ { 0, 0xE8 } });
        case CALL_GX2SetGeometryShader: return takes({ { 0, 0xC0 } });
        case CALL_GX2SetStreamOutContext: if (r[2] == 2) return takes({}); // A number, not a pointer
            return takes({ { 1, 0x20 } });
        case CALL_GX2SetStreamOutBuffer: case CALL_GX2SaveStreamOutContext: case CALL_GX2DrawStreamOut: return takes({ { 1, 0x20 } });
        case CALL_GX2SetVertexUniformReg: case CALL_GX2SetPixelUniformReg: return takes({ { 2, r[1] * 4 } });
        case CALL_GX2SetComputeShader: return takes({ { 0, 0x60 } });
        case CALL_GX2DispatchCompute: return takes({ { 0, 12 } });
        case CALL_LatteSetRegisters: return takes({ { 1, r[2] * 4 } });
        case CALL_GX2DrawIndexedImmediateEx: return takes({ { 3, r[1] * (r[2] & 1 ? 4 : 2) } });
        case CALL_GX2ClearColor: return takes({ { 0, COLOR } });
        case CALL_GX2ClearDepthStencilEx: return takes({ { 0, DEPTH } });
        case CALL_GX2SetShaderModeEx: case CALL_GX2SetAttribBuffer: case CALL_GX2SetVertexUniformBlock: case CALL_GX2SetPixelUniformBlock:
        case CALL_GX2SetGeometryUniformBlock: case CALL_GX2SetGeometryShaderInputRingBuffer: case CALL_GX2SetGeometryShaderOutputRingBuffer:
        case CALL_GX2SetShaderExportBuffer:
        case CALL_GX2DrawEx: case CALL_GX2DrawEx2: case CALL_GX2DrawIndexedEx: case CALL_GX2DrawIndexedEx2: case CALL_GX2SetContextState:
        case CALL_GX2QueryBegin: case CALL_GX2QueryEnd: case CALL_GX2QueryBeginConditionalRender: case CALL_GX2QueryEndConditionalRender:
        case CALL_GX2Invalidate: case CALL_GX2SetSemaphore: return takes({});
        default: return false;
    }
}

// Where a byte of a depth buffer's 8x8 pixels is in the console's memory, in 2D tiles, as Cemu's LatteAddrLib_Coord.cpp has it: 2
// pipes and 4 banks take turns every 256 bytes
static uint32_t tilePlace(const Surface &s, uint32_t x, uint32_t y, uint32_t samples, uint32_t byte) {
    const uint32_t pipe = ((y >> 3) ^ (x >> 3)) & 1, bank = (((y >> 5) ^ (x >> 3)) & 1) | (((y >> 4) ^ (x >> 4)) & 1) << 1;
    const uint32_t at = byte + ((x / 32 + s.pitch / 32 * (y / 16)) * samples * s.bytes * 32 * 16 >> 3);
    return (at & ~255) << 3 | bank << 9 | pipe << 8 | (at & 255);
}

// Between that and a depth here. All stencils of the 8x8 come first and then the depths, in 3 bytes or 4, with a pixel's samples together
static void moveDepth(std::vector<uint8_t> &tiles, bool store, const Surface &s, uint32_t x, uint32_t y, uint32_t sample, uint32_t samples, uint8_t *at) {
    uint32_t in = 0;
    for (int k = 0; k < 3; k++) in |= ((x >> k) & 1) << (k * 2) | ((y >> k) & 1) << (k * 2 + 1);
    in = in * samples + sample;
    auto move = [&](uint32_t byte, uint8_t &with) {
        uint8_t &tile = tiles[tilePlace(s, x, y, samples, byte)];
        if (store) tile = with; else with = tile;
    };
    const bool stencils = (s.format & 0x3F) == D24S8 || s.format == 0x81C;
    const uint32_t size = (s.format & 0x3F) == D24S8 ? 3 : std::min(s.bytes, 4);
    if (stencils) move(in, at[size]);
    for (uint32_t i = 0; i < size; i++) move((stencils ? 64 * samples : 0) + in * size + i, at[i]);
}

static void setLoops(Stage &stage, const uint8_t *shader) {
    // The constants of its loops: how many there are, and where. They stay for shaders that don't set them. Places are
    // numbers, not bytes as in decaf's source
    for (uint32_t i = 0, count = word(shader), at = word(shader + 4); i < count; i++) {
        const uint32_t place = rd32(at + i * 8);
        if (place >= 32) fatal("a loop constant at %X", place);
        stage.loops[place] = rd32(at + i * 8 + 4);
    }
}

static void execute(uint32_t call, const uint32_t *r, const float *f, const uint8_t *const *data) {
    State &s = *cur;
    const uint8_t *p = data[0];
    switch (call) { // The console draws for these
        case CALL_GX2ClearColor: case CALL_GX2ClearDepthStencilEx: case CALL_GX2ResolveAAColorBuffer: case CALL_GX2CopySurface:
        case CALL_GX2CopySurfaceEx: case CALL_GX2ConvertDepthBufferToTextureSurface:
            if (skipping || asking) fatal("clearing or copying with a query isn't simulated");
    }
    switch (call) {
        case CALL_GX2SetColorBuffer:
            if (r[1] > 1) fatal("render target %u", r[1]);
            s.color[r[1]].load(p, word(p + 0x74), word(p + 0x78));
            s.color[r[1]].shown = std::max(word(p + 0x7C), 1u);
            break;
        case CALL_GX2SetDepthBuffer:
            s.depth.load(p, word(p + 0x74), word(p + 0x78));
            s.depth.shown = std::max(word(p + 0x7C), 1u);
            break;
        case CALL_GX2ExpandAAColorBuffer: {
            // Each sample then has the place of its own number
            Surface surface;
            surface.load(p, word(p + 0x74), word(p + 0x78));
            if (uint8_t *all = placesOf(surface)) memset(all, surface.samples == 2 ? 0x4 : 0xE4, size_t(surface.pitch) * surface.height);
            break;
        }
        case CALL_GX2ResolveAAColorBuffer: {
            Surface from, to;
            from.load(p, word(p + 0x74), word(p + 0x78));
            to.load(data[1], r[2], r[3]);
            resolve(from, to);
            break;
        }
        case CALL_GX2ConvertDepthBufferToTextureSurface: {
            // A depth buffer in a place for a texture. The console reads one with more samples as if it had a single one
            Surface from, to;
            from.load(p, word(p + 0x74), word(p + 0x78));
            to.load(data[1], r[2], r[3]);
            if (from.format != to.format || to.samples != 1) fatal("unknown depth copy");
            std::vector<uint8_t> tiles;
            if (from.samples > 1) {
                if (from.tileMode != 4) fatal("converting multisampled depths in tile mode %u", from.tileMode);
                tiles.resize(size_t(from.pitch) * roundUp(from.height, 16) * from.samples * from.bytes);
                for (uint32_t y = 0; y < from.height; y++) for (uint32_t x = 0; x < from.pitch; x++) for (uint32_t i = 0; i < from.samples; i++)
                    moveDepth(tiles, true, from, x, y, i, from.samples, from.at(x, y, i));
            }
            for (uint32_t y = 0; y < std::min(from.height, to.height); y++) for (uint32_t x = 0; x < std::min(from.width, to.width); x++) {
                if (from.samples > 1) moveDepth(tiles, false, from, x, y, 0, 1, to.at(x, y));
                else memmove(to.at(x, y), from.at(x, y), from.bytes);
                if (from.bytes >= 4 && (from.format & 0x3F) != D24S8) { // Floats too small for a normal one get lost
                    uint32_t v;
                    memcpy(&v, to.at(x, y), 4);
                    if (!(v & 0x7F800000)) memset(to.at(x, y), 0, 4);
                }
            }
            if (from.format == 0x811) // Its whole number as a depth, so all but 0 are the largest there is, without stencils
                for (uint32_t y = 0; y < to.height; y++) for (uint32_t x = 0; x < to.width; x++) {
                    DepthPlace at(to, x, y, 0);
                    at.set(at.depth() ? 0xFFFFFF : 0, 0);
                }
            break;
        }
        case CALL_GX2CopySurface: case CALL_GX2CopySurfaceEx: {
            Surface from, to;
            from.load(p, r[1], r[2]);
            to.load(data[1], r[4], r[5]);
            if (recorder) recorder->changed(to.image);
            if (call == CALL_GX2CopySurface) copyRows(from, to, 0, 0, from.width, from.height, 0, 0);
            else for (uint32_t i = 0; i < r[6]; i++) { // Rectangles by their sides, and where each goes
                const uint8_t *rect = data[2] + i * 16, *at = data[3] + i * 8;
                const int x = word(rect), y = word(rect + 4);
                copyRows(from, to, x, y, int(word(rect + 8)) - x, int(word(rect + 12)) - y, word(at), word(at + 4));
            }
            break;
        }
        case CALL_GX2SetPixelTexture: case CALL_GX2SetVertexTexture: case CALL_GX2SetGeometryTexture: {
            if (r[1] >= 16) fatal("texture %u", r[1]);
            Texture &t = (call == CALL_GX2SetPixelTexture ? s.pixel : call == CALL_GX2SetVertexTexture ? s.vertex : s.geometry).textures[r[1]];
            t.load(p);
            break;
        }
        case CALL_GX2SetPixelSampler: case CALL_GX2SetVertexSampler: case CALL_GX2SetGeometrySampler:
            if (r[1] >= 18) fatal("sampler %u", r[1]);
            for (int k = 0; k < 3; k++) (call == CALL_GX2SetPixelSampler ? s.pixel : call == CALL_GX2SetVertexSampler ? s.vertex : s.geometry).samplers[r[1]].words[k] = word(p + k * 4);
            break;
        case CALL_GX2SetFetchShader: s.fetchShader = { word(p + 12), word(p + 8), { word(p + 24), word(p + 28) }, word(p + 4) & 0xFF }; break;
        case CALL_GX2SetVertexShader: s.vertexShader.load(p); setLoops(s.vertex, p + 0xF4); break;
        case CALL_GX2SetPixelShader: s.pixelShader.load(p); setLoops(s.pixel, p + 0xC8); break;
        case CALL_GX2SetGeometryShader: s.geometryShader.load(p); setLoops(s.geometry, p + 0x78); break;
        case CALL_GX2SetGeometryShaderInputRingBuffer: s.rings[0] = { r[0], r[1] }; break;
        case CALL_GX2SetGeometryShaderOutputRingBuffer: s.rings[1] = { r[0], r[1] }; break;
        case CALL_GX2SetShaderExportBuffer:
            if (r[0] & 0xFF) fatal("exports to %08X", r[0]);
            s.exports = { r[0], r[1] };
            break;
        case CALL_GX2SetComputeShader:
            if (!word(p + 0x34)) fatal("a compute shader in a GX2R buffer isn't simulated");
            s.compute = { word(p), word(p + 0x30), word(p + 0x34) };
            setLoops(s.vertex, p + 0x50); // The vertices' ones
            break;
        case CALL_GX2DispatchCompute: dispatch(word(p) * word(p + 4) * word(p + 8)); break;
        // A GX2StreamOutBuffer is a size, where it is, the size of a vertex, a GX2R buffer and where the GPU keeps how far it got
        case CALL_GX2SetStreamOutBuffer:
            if (r[0] > 3) fatal("stream out buffer %u", r[0]);
            s.streams[r[0]].address = word(p + 4) ? word(p + 4) : word(p + 0x18);
            s.streams[r[0]].size = word(p + 4) ? word(p) : word(p + 0x10) * word(p + 0x14);
            if (s.streams[r[0]].address & 0xFF) fatal("stream out to %08X", s.streams[r[0]].address);
            break;
        // That place is in words, by AMD's R6xx register guide, and little-endian. How it's set has 3 ways in decaf's source
        case CALL_GX2SetStreamOutContext: {
            if (r[0] > 3 || r[2] > 2) fatal("stream out buffer %u set as %u", r[0], r[2]);
            uint32_t at = r[2] == 2 ? r[1] : 0;
            if (!r[2]) memcpy(&at, mem(word(p + 0x1C)), 4);
            s.streams[r[0]].at = at * 4;
            s.streams[r[0]].rectangles = 0;
            s.streams[r[0]].drawn = false;
            break;
        }
        case CALL_GX2SaveStreamOutContext: {
            if (r[0] > 3) fatal("stream out buffer %u", r[0]);
            // The GPU only writes what it knew when it was last flushed, waited for or asked this, so right after a draw it's from
            // the draw before. On the console that's a race, which small draws win at times: two of three did in the check
            const uint32_t at = s.streams[r[0]].last / 4;
            memcpy(mem(word(p + 0x1C)), &at, 4);
            for (auto &stream : s.streams) if (stream.drawn) stream.last = stream.at - stream.rectangles;
            break;
        }
        case CALL_GX2DrawStreamOut: { // As many vertices as were written, which have to be set to be read like any others
            uint32_t at;
            memcpy(&at, mem(word(p + 0x1C)), 4);
            const uint32_t stride = word(p + 4) ? word(p + 8) : word(p + 0x10);
            if (stride < 4) fatal("stream out with vertices of %u bytes", stride);
            draw(r[0], at * 4 / stride, 0, 1);
            break;
        }
        case CALL_GX2SetShaderModeEx: if (r[0] > 3) fatal("shader mode %u", r[0]); s.shaderMode = r[0]; break;
        case CALL_GX2SetVertexUniformReg: case CALL_GX2SetPixelUniformReg: {
            if (r[0] + r[1] > 1024) fatal("%u uniform registers from %u", r[1], r[0]);
            float (*to)[4] = (call == CALL_GX2SetPixelUniformReg ? s.pixel : s.vertex).constants;
            for (uint32_t i = 0; i < r[1]; i++) to[(r[0] + i) / 4][(r[0] + i) % 4] = asFloat(word(p + i * 4));
            break;
        }
        case CALL_GX2SetVertexUniformBlock: case CALL_GX2SetPixelUniformBlock: case CALL_GX2SetGeometryUniformBlock:
            if (r[0] >= 16 || (r[2] & 0xFF)) fatal("uniform block %u at %08X", r[0], r[2]);
            // Sizes are in steps of 256 bytes and have 9 bits, so one of 0x20000 is 0: fits what the console's draws read then
            (call == CALL_GX2SetPixelUniformBlock ? s.pixel : call == CALL_GX2SetVertexUniformBlock ? s.vertex : s.geometry).blocks[r[0]] = { ((r[1] + 255) >> 8 & 0x1FF) << 8, r[2] };
            break;
        case CALL_GX2SetAttribBuffer: s.buffers[r[0]] = { r[1], r[2], r[3] }; break;
        case CALL_GX2DrawEx: draw(r[0], r[1], r[2], r[3]); break;
        case CALL_GX2DrawEx2: draw(r[0], r[1], r[2], r[3], nullptr, 0, r[4]); break;
        case CALL_GX2DrawIndexedImmediateEx: draw(r[0], r[1], r[4], r[5], p, r[2]); break;
        // Draws are done at once, so it doesn't matter when their indices are read
        case CALL_GX2DrawIndexedEx: draw(r[0], r[1], r[4], r[5], mem(r[3]), r[2]); break;
        case CALL_GX2DrawIndexedEx2: draw(r[0], r[1], r[4], r[5], mem(r[3]), r[2], r[6]); break;
        case CALL_GX2ClearColor: {
            // Every slice that the buffer shows
            Surface surface;
            surface.load(p, word(p + 0x74), word(p + 0x78));
            for (uint32_t i = 0; i < std::min(std::max(word(p + 0x7C), 1u), surface.depth); i++, surface.image += surface.slice) clearColor(surface, f);
            if (recorder) recorder->changed(surface.image);
            break;
        }
        case CALL_GX2ClearDepthStencilEx: {
            Surface surface;
            surface.load(p, word(p + 0x74), word(p + 0x78));
            if (!isDepth(surface.format)) fatal("clearing a depth buffer of format %X", surface.format);
            const uint32_t depth = rules.depthOf(surface.format, std::min(std::max(f[0], 0.0f), 1.0f));
            size_t count = size_t(surface.pitch) * surface.height * surface.samples;
            if (word(p + 0x7C) > 1 && surface.slice) count = size_t(std::min(word(p + 0x7C), surface.depth)) * surface.slice / surface.bytes;
            if (surface.format == R32F) { // The app's own are large
                if (r[2] & 1) std::fill_n((uint32_t*)mem(surface.image), count, depth);
                break;
            }
            for (size_t i = 0; i < count; i++) {
                DepthPlace at(surface, 0, 0, 0);
                at.at += i * surface.bytes;
                at.set(r[2] & 1 ? depth : at.depth(), r[2] & 2 ? uint8_t(r[1]) : at.stencil());
            }
            break;
        }
        case CALL_GX2SetContextState:
            // Without one it goes on with the same state, but the context's memory doesn't get what's set any more. When it's set again
            // it still comes back with all of that, as if it did
            if (!r[0]) { s.shadow = 0; break; }
            cur = &contexts[r[0]];
            cur->shadow = r[0] + 0xB00 * 4;
            break;
        case CALL_GX2Invalidate: break;
        case CALL_LatteSetRegisters: for (uint32_t i = 0; i < r[2]; i++) setRegister(s, r[0] + i, word(p + i * 4)); break;
        case CALL_GX2QueryBegin: query(r[0], r[1], false); break;
        case CALL_GX2QueryEnd: query(r[0], r[1], true); break;
        // With the hint the console draws when the result isn't there yet, which it always is here
        case CALL_GX2QueryBeginConditionalRender: skipping = seen(r[0], r[1]) != bool(r[3]); break;
        case CALL_GX2QueryEndConditionalRender: skipping = false; break;
        case CALL_GX2SetSemaphore: {
            // What's drawn is drawn in order, so whatever a semaphore could wait for was already there
            uint64_t value;
            memcpy(&value, mem(r[0]), 8); // Little-endian
            if (!r[1] && !value) fatal("the GPU waits for a semaphore that nothing signals");
            value += r[1] ? 1 : -1;
            memcpy(mem(r[0]), &value, 8);
            break;
        }
    }
}

// Display lists. Each command is one packet that the GPU would skip, as long as what the console has there but with only its number
// in here inside, so lists can be copied and called like the console's. Commands are never dropped, but the same ones are shared
static struct { uint32_t start = 0, size = 0, used = 0; } list;
static std::deque<Command> kept;
static std::unordered_map<std::string, uint32_t> keptBy;
static const uint32_t SKIPPED = 0xC0001000, FILLER = 0x80000000, MARK = 0x4D000000;

static uint32_t commandWords(const Command &c) {
    // How many words the console's GX2 has for it, from its own lists. The last ones weren't checked
    const uint32_t *r = c.r;
    auto shader = [&](int at) { return word(c.data[0].data() + at); };
    switch (c.call) {
        case CALL_LatteSetRegisters: return r[2] + 2;
        case CALL_GX2SetVertexUniformReg: case CALL_GX2SetPixelUniformReg: return r[1] + 2;
        case CALL_GX2SetPixelTexture: case CALL_GX2SetVertexTexture: case CALL_GX2SetAttribBuffer: return 9;
        case CALL_GX2SetVertexUniformBlock: case CALL_GX2SetPixelUniformBlock: return 15;
        case CALL_GX2SetPixelSampler: case CALL_GX2SetVertexSampler: return 5;
        case CALL_GX2SetColorBuffer: return 30;
        case CALL_GX2SetDepthBuffer: return 25;
        case CALL_GX2SetFetchShader: return 11;
        case CALL_GX2SetVertexShader: return 35 + shader(0x0C) + shader(0x40);
        case CALL_GX2SetPixelShader: return 26 + shader(0x10);
        case CALL_GX2SetShaderModeEx: return 15;
        case CALL_GX2SetShaderExportBuffer: return 14;
        case CALL_GX2SetComputeShader: return 21;
        case CALL_GX2DispatchCompute: return 19;
        case CALL_GX2DrawEx: return 11;
        case CALL_GX2DrawIndexedEx: return 16;
        case CALL_GX2DrawEx2: return 17;
        case CALL_GX2DrawIndexedEx2: return 22;
        case CALL_GX2DrawIndexedImmediateEx: return 13 + (r[2] & 1 ? r[1] : (r[1] + 1) / 2);
        case CALL_GX2SetSemaphore: return 3;
        case CALL_GX2Invalidate: return 5;
        case CALL_GX2SetContextState: return 176; // Which loads all of its registers
        default: return 20;
    }
}

static void addToList(const uint32_t *words, uint32_t count) {
    if (list.used + count * 4 > list.size) fatal("a display list of %u bytes is too small", list.size);
    for (uint32_t i = 0; i < count; i++, list.used += 4) wr32(list.start + list.used, words[i]);
}

static void keep(const Command &c) {
    std::string key((const char*)&c.call, sizeof(c.call) + sizeof(c.r) + sizeof(c.f));
    for (const auto &data : c.data) key.append((const char*)data.data(), data.size());
    auto found = keptBy.emplace(key, kept.size());
    if (found.second) kept.push_back(c);
    if (kept.size() >= 1 << 24) fatal("too many commands in display lists");
    std::vector<uint32_t> packet(std::max(commandWords(c), 2u));
    packet[0] = SKIPPED | (packet.size() - 2) << 16;
    packet[1] = MARK | found.first->second;
    addToList(packet.data(), packet.size());
}

static void callList(uint32_t at, uint32_t size) {
    for (uint32_t end = at + (size & ~3); at < end;) {
        const uint32_t header = rd32(at), number = rd32(at + 4) ^ MARK;
        if (header == FILLER) { at += 4; continue; }
        if ((header & 0xC000FFFF) != SKIPPED || number >= kept.size()) fatal("a display list has %08X, which wasn't put there here", header);
        const Command &c = kept[number];
        const uint8_t *data[4];
        for (int i = 0; i < 4; i++) data[i] = c.data[i].data();
        execute(c.call, c.r, c.f, data);
        at += ((header >> 16 & 0x3FFF) + 2) * 4;
    }
}

static void latteOther(uint32_t call, GuestArgs &g);

static float narrow(double v) {
    // A float from the register it's passed in. The smallest ones would become 0 in this thread, and one clear can tell
    uint64_t bits;
    memcpy(&bits, &v, 8);
    const int exponent = int(bits >> 52 & 0x7FF) - 1023;
    if (exponent >= -126 || exponent < -149) return float(v);
    return asFloat(uint32_t(bits >> 63) << 31 | uint32_t((bits & 0xFFFFFFFFFFFFF | 1ull << 52) >> (-97 - exponent)));
}

void latteCall(uint32_t call, GuestArgs &g) {
    const uint32_t *r = g.r;
    auto time = [&](uint64_t t) { g.result[0] = t >> 32; g.result[1] = uint32_t(t); };
    // The console's GPU stops at immediate indices of 16 bits that are little-endian, and draws nothing from those of 32, whose bytes it
    // seems to leave as they are
    if (call == CALL_GX2DrawIndexedImmediateEx && !(r[2] & ~1u)) fatal("immediate indices can't be little-endian");
    Pointed pointed[4] = {};
    Command c = {};
    c.call = call;
    for (int i = 0; i < 10; i++) c.r[i] = i < 8 ? r[i] : call == CALL_GX2CopySurfaceEx ? rd32(g.stack + (i - 8) * 4) : 0;
    for (int i = 0; i < 4; i++) c.f[i] = narrow(g.f[i]);
    if (isCommand(call, r, pointed)) {
        if (!list.start) {
            const uint8_t *data[4] = {};
            for (int i = 0; i < 4; i++) if (pointed[i].size) data[i] = mem(c.r[pointed[i].argument]);
            return execute(call, c.r, c.f, data);
        }
        if (call != CALL_GX2ClearColor && call != CALL_GX2ClearDepthStencilEx) memset(c.f, 0, sizeof(c.f)); // Left from anything else
        for (int i = 0; i < 4; i++) if (pointed[i].size) {
            const uint8_t *from = mem(c.r[pointed[i].argument]);
            c.data[i].assign(from, from + pointed[i].size);
        }
        return keep(c);
    }
    switch (call) {
        case CALL_GX2CalcSurfaceSizeAndAlignment: calcSurface(r[0]); break;
        case CALL_GX2CalcColorBufferAuxInfo: {
            // The compression data of multisampled colors, which isn't simulated, just its size: which samples have which color, and
            // then 4 bits for each 8x8 pixels. Fits all of the console's 3958 sizes
            Surface surface;
            surface.load(mem(r[0]));
            auto up = [](uint32_t v, uint32_t to) { return (v + to - 1) / to * to; };
            // Rows of those are in 256s, and their height in 128s, or 256s when the width isn't even
            const uint32_t across = up(surface.width, 256), tiles = across * up(surface.height, across & 256 ? 256 : 128) / 128;
            if (surface.tileMode == 2) { wr32(r[1], (surface.samples == 8 ? 1024 : 512) + tiles); wr32(r[2], 0x100); break; } // From one size
            wr32(r[1], (surface.samples == 4 ? up(surface.width, 128) * up(surface.height, 16) : surface.samples == 8 ? up(surface.width, 128) * up(surface.height, 16) * 3 : up(surface.width, 512) * up(surface.height, 16) / 4) + tiles);
            wr32(r[2], 0x800);
            break;
        }
        // The descriptions are read as they are when they're used, so there are no registers to work out
        // The registers of what's drawn to and read, with names from AMD's R6xx register guide. Nothing here reads them: they're for programs
        // that do, and fit all of the 1024 each that the console gave
        case CALL_GX2InitColorBufferRegs: {
            const uint8_t *p = mem(r[0]);
            const uint32_t width = word(p + 4), height = word(p + 8), format = word(p + 0x14), aa = word(p + 0x18), level = word(p + 0x74);
            const uint32_t bytes = formatBytes(format), depth = std::max(word(p + 0xC), 1u), first = word(p + 0x78), count = std::max(word(p + 0x7C), 1u);
            uint32_t pitch = word(p + 0x3C), mode = word(p + 0x30);
            if (!pitch || !bytes) break;
            uint32_t pixels = mode == 1 ? pitch * (height & ~7) : word(p + 0x20) / (bytes << aa) / depth;
            if (level) {
                const Place place = layOut({ word(p), width, height, word(p + 0xC), format, 1u << aa, word(p + 0x1C), mode }, level);
                pitch = place.pitch; mode = place.mode;
                pixels = pitch * (mode == 1 ? place.rows & ~7 : place.rows);
            }
            // How the values are kept: as numbers, whole ones or floats, and what blending and shaders do with those
            const uint32_t kind = format & 0x3F, type = format >> 8;
            const bool whole = type == 1 || type == 3, depths = kind == 0x11 || format == 0x81C;
            static const uint8_t types[] = { 0, 4, 1, 5, 6, 0, 0, 0, 7 };
            uint32_t info = kind << 2 | (aa && mode < 4 ? 4 : mode) << 8 | (type < 9 ? types[type] : 0) << 12 | (aa ? 2 : 0) << 18 | (whole || depths ? 1 << 22 : type == 8 ? 0 : 1 << 20);
            if (kind == 0x0C || kind == 0x1B) info |= 2 << 16;
            if (type == 8) info |= 1 << 25;
            if (!whole && (0x10E411DC6ull >> kind) & 1) info |= 1 << 27; // Those whose values all fit in 16 bits' floats
            // Where the samples' own data would be. Only seen up to 63x63
            uint32_t mask = 0, offset = 0;
            if (aa) {
                const bool small = mode == 2;
                const uint32_t across = roundUp(width, 256), blocks = across * roundUp(height, across & 256 ? 256 : 128) / 0x4000;
                const uint32_t size = roundUp(width, small ? (aa == 1 ? 128 : 32) : (aa == 1 ? 512 : 128)) * roundUp(height, small ? 8 : 16);
                mask = (blocks - 1) | (size / 64 - 1) << 12;
                offset = roundUp(size * (aa == 1 ? 2 : aa == 2 ? 8 : 24) / 8 * depth, small ? 512 : 1);
            }
            const uint32_t regs[] = { ((pitch / 8 - 1) & 0x3FF) | ((pixels / 64 - 1) & 0xFFFFF) << 10, info, first | (first + count - 1) << 13, mask, offset };
            for (int i = 0; i < 5; i++) wr32(r[0] + 0x88 + i * 4, regs[i]);
            break;
        }
        case CALL_GX2InitTextureRegs: {
            const uint8_t *p = mem(r[0]);
            const uint32_t dim = word(p), width = word(p + 4), height = word(p + 8), depth = std::max(word(p + 0xC), 1u), format = word(p + 0x14), aa = word(p + 0x18), map = word(p + 0x84);
            const uint32_t pitch = word(p + 0x3C) * layoutOf(format).block, level = word(p + 0x74), levels = std::max(word(p + 0x78), 1u), first = word(p + 0x7C), count = std::max(word(p + 0x80), 1u);
            if (!width) break;
            const bool flat = dim == 0 || dim == 4;
            const uint32_t slices = dim == 3 ? depth / 6 - 1 : dim == 2 || dim == 4 || dim == 5 || dim == 7 ? depth - 1 : 0;
            const uint32_t from = (map >> 24 & 7) | (map >> 16 & 7) << 3 | (map >> 8 & 7) << 6 | (map & 7) << 9; // Which channel each comes from
            const uint32_t regs[] = { dim | word(p + 0x30) << 3 | (std::max(pitch / 8, 1u) - 1) << 8 | (width - 1) << 19,
                (flat ? 0 : height - 1) | (slices & 0x1FFF) << 13 | (format & 0x3F) << 26,
                (format & 0x200 ? 0x55 : 0) | (format & 0x100 ? 1 : format & 0x800 ? 2 : 0) << 8 | (format & 0x400 ? 1 << 11 : 0) | 2 << 14 | from << 16 | level << 28,
                (dim > 5 ? aa : level + levels - 1) | first << 4 | (first + count - 1) << 17, 0x800000F0 };
            for (int i = 0; i < 5; i++) wr32(r[0] + 0x88 + i * 4, regs[i]);
            break;
        }
        case CALL_GX2InitDepthBufferRegs: {
            uint8_t *p = mem(r[0]);
            // As the console gives them for every format, with names from AMD's R6xx register guide, and for slices and those with HiZ
            const uint32_t width = word(p + 4), height = word(p + 8), format = word(p + 0x14), aa = word(p + 0x18), pitch = word(p + 0x3C);
            const int kind = format == 0x05 ? 0 : format == 0x11 ? 1 : format == 0x811 ? 2 : format == 0x80E ? 3 : format == 0x81C ? 4 : -1;
            if (kind < 0 || !pitch) break;
            static const uint32_t formats[] = { 1, 3, 5, 6, 7 }, bytes[] = { 2, 4, 4, 4, 8 }, offsets[] = { 0xF0, 0xE8, 0x1EC, 0x1E9, 0x1E9 }; // How precise the offset for slopes is
            const uint32_t depth = std::max(word(p + 0xC), 1u), pixels = word(p + 0x20) / (bytes[kind] << aa) / depth, first = word(p + 0x78), count = std::max(word(p + 0x7C), 1u);
            const uint32_t regs[] = { (pitch / 8 - 1) | (pixels / 64 - 1) << 10, first | (first + count - 1) << 13, formats[kind] | 8 | word(p + 0x30) << 15 | (word(p + 0x80) ? 1 << 25 : 0),
                0xB, height / 8 - 1, (width / 32) << 16 | (height / 32) << 24, offsets[kind] };
            for (int i = 0; i < 7; i++) {
                const uint32_t v = __builtin_bswap32(regs[i]);
                memcpy(p + 0x90 + i * 4, &v, 4);
            }
            break;
        }
        case CALL_GX2GetRetiredTimeStamp: bordersRead = false; // Everything's done by then
        case CALL_GX2GetLastSubmittedTimeStamp: time(submitted); break;
        case CALL_LatteStop: fatal("%s", (const char*)mem(r[0]));
        case CALL_LatteBeginList:
            if (list.start) fatal("a display list inside of another");
            list = { r[0], r[1], 0 };
            break;
        case CALL_LatteEndList:
            if (list.start) while (list.used & 31) addToList(&FILLER, 1);
            g.result[0] = list.start ? list.used : 0;
            list = {};
            break;
        case CALL_LatteCopyList: // To the list that's being made, or else as if it was called
            if (list.start) {
                std::vector<uint32_t> words(r[1] / 4);
                for (uint32_t i = 0; i < words.size(); i++) words[i] = rd32(r[0] + i * 4);
                addToList(words.data(), words.size());
            }
            else callList(r[0], r[1]);
            break;
        default:
            // The rest can't be in a list
            if (list.start) fatal("call %u in a display list isn't simulated", call);
            latteOther(call, g);
    }
}

static void latteOther(uint32_t call, GuestArgs &g) {
    const uint32_t *r = g.r;
    switch (call) {
        case CALL_LatteSetupContext: // A GX2ContextState, whose copy of these registers comes after 0xB00 others
            memset(mem(r[0]), 0, 0xA100);
            contexts[r[0]] = State();
            cur = &contexts[r[0]];
            cur->shadow = r[0] + 0xB00 * 4;
            break;
        case CALL_GX2DrawDone: case CALL_GX2WaitTimeStamp:
            bordersRead = false;
            for (auto &stream : cur->streams) if (stream.drawn) stream.last = stream.at - stream.rectangles;
            break;
        case CALL_GX2Flush:
            submitted++;
            for (auto &stream : cur->streams) if (stream.drawn) stream.last = stream.at - stream.rectangles;
            break;
        case CALL_LatteMipPlace: {
            const Shape shape = { rd32(r[0]), rd32(r[0] + 0x04), rd32(r[0] + 0x08), rd32(r[0] + 0x0C), rd32(r[0] + 0x14), 1u << rd32(r[0] + 0x18), rd32(r[0] + 0x1C), rd32(r[0] + 0x30) };
            const Place place = layOut(shape, r[1]);
            wr32(r[2], place.pitch);
            wr32(r[2] + 4, place.pitch * place.rows * formatBytes(shape.format) * shape.samples);
            break;
        }
        case CALL_LatteCallList: callList(r[0], r[1]); break;
        // The displays, as far as the app uses them: what's copied to them is what they show
        case CALL_GX2CopyColorBufferToScanBuffer: {
            Surface from;
            from.load(mem(r[0]));
            if (from.format != RGBA8 || from.samples != 1 || (r[1] != 1 && r[1] != 4)) fatal("unknown picture for display %u", r[1]);
            shownImages[r[1] == 4] = from.image;
            if (!shotDue(swaps + 1)) break;
            Shot &shot = shots[r[1] == 4];
            shot.width = from.width;
            shot.height = from.height;
            shot.pixels.resize(size_t(from.width) * from.height * 3);
            for (uint32_t y = 0; y < from.height; y++) for (uint32_t x = 0; x < from.width; x++)
                memcpy(&shot.pixels[(size_t(y) * from.width + x) * 3], from.at(x, y), 3);
            break;
        }
        case CALL_LatteSwap:
            swaps++;
            if (recorder) recorder->finish(swaps, shownImages);
            recorder.reset(std::find(recordSwaps.begin(), recordSwaps.end(), swaps + 1) != recordSwaps.end() ? new Recorder : nullptr);
            for (int i = 0; i < 2; i++) {
                if (shots[i].pixels.empty()) continue;
                std::string path = shotPath + "." + std::to_string(swaps) + (i ? ".drc.ppm" : ".tv.ppm");
                FILE *file = fopen(path.c_str(), "wb");
                if (!file) fatal("can't write %s", path.c_str());
                fprintf(file, "P6\n%u %u\n255\n", shots[i].width, shots[i].height);
                fwrite(shots[i].pixels.data(), shots[i].pixels.size(), 1, file);
                fclose(file);
                shots[i].pixels.clear();
            }
            g.result[0] = swaps;
            break;
        default: fatal("unknown call %u", call);
    }
}
