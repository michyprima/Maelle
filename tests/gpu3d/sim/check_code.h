// Shaders put together while the check runs, for what latte-assembler doesn't do and for ones that depend on numbers. One
// instruction a group, which is slow but always allowed. The encoding is AMD's R700 one, see latte.cpp
// Copyright 2026 michyprima

#pragma once

struct Source { uint32_t select, channel; bool negative; uint32_t literal; bool moved = false; }; // Moved by the first address register
static Source R(int gpr, int channel) { return { uint32_t(gpr), uint32_t(channel), false, 0 }; }
static Source constant(int number, int channel) { return { 256u + number, uint32_t(channel), false, 0 }; }
static Source literal(uint32_t value) { return { 253, 0, false, value }; }
static Source literal(float value) { return literal(bits(value)); }
static Source locked(int number, int channel) { return { 128u + number, uint32_t(channel), false, 0 }; } // Of what Code::lock got
static const Source ZERO = { 248, 0, false, 0 }, ONE = { 249, 0, false, 0 };

enum Instruction { I_ADD = 0x00, I_MUL = 0x01, I_MUL_IEEE = 0x02, I_MAX = 0x03, I_FLOOR = 0x14, I_MOV = 0x19, I_AND = 0x30, I_OR = 0x31, I_ADD_INT = 0x34, I_SUB_INT = 0x35, I_SETE_INT = 0x3A,
    I_FLT_TO_INT = 0x6B, I_INT_TO_FLT = 0x6C, I_UINT_TO_FLT = 0x6D, I_LSHR = 0x71, I_LSHL = 0x72, I_RECIP = 0x66, I_MULLO = 0x73, I_MULADD = 0x110, I_CNDE_INT = 0x11C };

struct Code {
    enum { POSITION = 60, NO_BARRIER = 1 };
    struct Flow { uint32_t words[2]; int clause; int to = -1; }; // The clause that goes at its address, or -1, and which one it goes to
    std::vector<Flow> flow;
    std::vector<std::vector<uint32_t>> clauses;
    std::vector<bool> fetches; // Which of them are, and need an even place
    int gprs = 1;
    uint32_t held[2] = {}; // The part of a uniform block that instructions can read

    void lock(int block, int line) { // The first 16 vectors from this line of 16
        held[0] = 1u << 30 | uint32_t(block) << 22;
        held[1] = uint32_t(line) << 2;
        control(0); // So that the ones before are apart
    }
    void unlock() { held[0] = held[1] = 0; control(0); }

    void control(uint32_t inst, uint32_t w0 = 0, uint32_t w1 = 0) { flow.push_back({ { w0, w1 | inst << 23 | 1u << 31 }, -1 }); }
    void callFetch() { control(0x13); }

    // What decides which instructions run, by AMD's R700 documents. Which one it goes to is set later when that isn't there yet
    enum { LOOP_END = 5, LOOP_START = 6, CONTINUE = 8, BREAK = 9, JUMP = 10, ELSE = 13, POP = 14 };
    enum { PLAIN = 8, PUSH_BEFORE = 9, POP_AFTER = 10, POP2_AFTER = 11, CONTINUES = 13, BREAKS = 14, ELSE_AFTER = 15 }; // Kinds of ALU clauses
    bool closed = false; // Whether the last clause is complete
    int branch(uint32_t inst, int pops = 0, int to = -1) {
        control(inst, 0, pops);
        flow.back().to = inst == POP && to < 0 ? int(flow.size()) : to; // A pop goes on with the next, as Mesa's r600 driver sets it
        return flow.size() - 1;
    }
    int here() const { return flow.size(); }
    void kind(uint32_t type) { // Of the clause that's last, which nothing's added to then
        flow.back().words[1] = (flow.back().words[1] & ~(15u << 26)) | type << 26;
        closed = true;
    }
    void change(uint32_t with) { clauses.back()[lastAt + 1] ^= with; } // The last instruction's second word
    void test(uint32_t inst, Source a, Source b, uint32_t type, bool stops = true, bool sets = true) {
        // Only what passes goes on
        op(inst, 0, 0, a, b);
        change(1 << 4 | uint32_t(stops) << 2 | uint32_t(sets) << 3);
        if (stops) kind(type);
    }
    void address(Source a, int channel = 0) { op(0x18, 0, channel, a).change(1 << 4); } // For relative registers
    size_t lastAt = 0;

    Code &op(uint32_t inst, int gpr, int channel, Source a, Source b = ZERO, Source c = ZERO, bool clamp = false) {
        // Those of 3 operands are from 0x100 on
        const bool three = inst >= 0x100;
        std::vector<uint32_t> literals;
        auto place = [&](Source &s) {
            if (s.select != 253) return;
            size_t i = std::find(literals.begin(), literals.end(), s.literal) - literals.begin();
            if (i == literals.size()) literals.push_back(s.literal);
            s.channel = i;
        };
        place(a); place(b);
        if (three) place(c);
        const uint32_t w0 = uint32_t(a.moved) << 9 | uint32_t(b.moved) << 22 | a.select | a.channel << 10 | uint32_t(a.negative) << 12 | b.select << 13 | b.channel << 23 | uint32_t(b.negative) << 25 | 1u << 31;
        uint32_t w1 = uint32_t(gpr) << 21 | uint32_t(channel) << 29 | uint32_t(clamp) << 31;
        if (three) w1 |= uint32_t(c.moved) << 9 | c.select | c.channel << 10 | uint32_t(c.negative) << 12 | (inst & 0x1F) << 13;
        else w1 |= 1 << 4 | inst << 7;
        if (literals.size() & 1) literals.push_back(0);
        const bool more = !closed && !flow.empty() && flow.back().clause >= 0 && !fetches[flow.back().clause] && clauses.back().size() + 2 + literals.size() <= 256;
        if (!more) {
            flow.push_back({ { held[0], held[1] | 8u << 26 | 1u << 31 }, int(clauses.size()) });
            clauses.emplace_back();
            fetches.push_back(false);
        }
        closed = false;
        std::vector<uint32_t> &to = clauses.back();
        lastAt = to.size();
        to.push_back(w0);
        to.push_back(w1);
        to.insert(to.end(), literals.begin(), literals.end());
        flow.back().words[1] = (flow.back().words[1] & ~(0x7Fu << 18)) | uint32_t(to.size() / 2 - 1) << 18;
        gprs = std::max(gprs, gpr + 1);
        return *this;
    }
    void cube(int to, int from) {
        // Which face a direction is on and where, all four instructions at once
        static const int first[4] = { 2, 2, 0, 1 }, second[4] = { 1, 0, 2, 2 };
        flow.push_back({ { 0, 8u << 26 | 1u << 31 | 3 << 18 }, int(clauses.size()) });
        clauses.emplace_back();
        fetches.push_back(true); // So that nothing's added to it
        for (int k = 0; k < 4; k++) {
            clauses.back().push_back(from | first[k] << 10 | from << 13 | second[k] << 23 | uint32_t(k == 3) << 31);
            clauses.back().push_back(uint32_t(to) << 21 | uint32_t(k) << 29 | 1 << 4 | 0x52 << 7);
        }
        gprs = std::max(gprs, to + 1);
    }
    void fetch(uint32_t inst, uint32_t a, uint32_t b, uint32_t c, int gpr) {
        // One instruction of a texture or vertex clause, which are CF instructions 1 and 2, or 3 to read vertices with the textures' cache
        flow.push_back({ { 0, inst << 23 | 1u << 31 }, int(clauses.size()) });
        clauses.push_back({ a, b, c, 0 });
        fetches.push_back(true);
        gprs = std::max(gprs, gpr + 1);
    }
    void texture(uint32_t inst, int unit, int sampler, int to, int from, uint32_t order = 0x688, uint32_t fromOrder = 0x688, uint32_t bias = 0, bool slices = false) {
        // With slices the third coordinate is a number of one, not a part of the depth
        fetch(1, inst | unit << 8 | from << 16, to | order << 9 | (bias & 0x7F) << 21 | (slices ? 0xBu : 0xFu) << 28, uint32_t(sampler) << 15 | fromOrder << 20, to);
    }
    void values(int buffer, int to, int from, int fromChannel, uint32_t format, uint32_t offset, uint32_t swap, int index = 2, uint32_t inst = 3) {
        // Whole numbers without a sign
        fetch(inst, index << 5 | buffer << 8 | from << 16 | fromChannel << 24, to | 0x688 << 9 | format << 22 | 1 << 28, offset | swap << 16, to);
    }
    void give(int type, int base, int gpr, bool last, uint32_t order = 0x688) { // 0 is a pixel, 1 a position and 2 a value
        gprs = std::max(gprs, gpr + 1);
        flow.push_back({ { uint32_t(base | type << 13 | gpr << 15), order | (last ? 0x28u : 0x27u) << 23 | 1u << 31 }, -1 });
    }

    void stream(int buffer, int base, int gpr, uint32_t mask = 15) { // Values for stream out, from this word of a vertex
        gprs = std::max(gprs, gpr + 1); // Those past the count are read as the first
        flow.push_back({ { uint32_t(base | gpr << 15 | 3u << 30), 0xFFF | mask << 12 | uint32_t(0x20 + buffer) << 23 | 1u << 31 }, -1 });
    }
    void toRing(int base, int gpr, int index = -1) { // Four values for the next shader, from this word, or as many times 4 after it as a register has
        gprs = std::max(gprs, std::max(gpr, index) + 1);
        const uint32_t at = index < 0 ? 0 : 1u << 13 | uint32_t(index) << 23;
        flow.push_back({ { uint32_t(base | gpr << 15 | 3u << 30) | at, 0xFFF | 15 << 12 | 0x26u << 23 | 1u << 31 }, -1 });
    }
    void fromRing(int to, int from, int channel, uint32_t offset) { values(0x9F, to, from, channel, 0x22, offset, 0); }
    void emit() { control(21); }
    void cut() { control(23); }

    uint8_t *program = nullptr;
    uint32_t size = 0;
    void finish() {
        // The flow, then the clauses, in the GPU's own order
        std::vector<uint32_t> words;
        flow.back().words[1] |= 1 << 21;
        if (flow.back().clause >= 0) stop("A PROGRAM ENDS WITH A CLAUSE");
        uint32_t at = (flow.size() + 1) & ~1;
        for (Flow &f : flow) if (f.to >= 0) f.words[0] |= f.to;
        for (Flow &f : flow) if (f.clause >= 0) {
            if (fetches[f.clause]) at = (at + 1) & ~1;
            f.words[0] |= at;
            at += clauses[f.clause].size() / 2;
        }
        words.resize(((at + 7) & ~7) * 2); // GUESS: that it may look that far ahead
        for (size_t i = 0; i < flow.size(); i++) {
            memcpy(&words[i * 2], flow[i].words, 8);
            if (flow[i].clause >= 0) memcpy(&words[(flow[i].words[0] & 0x3FFFFF) * 2], clauses[flow[i].clause].data(), clauses[flow[i].clause].size() * 4);
        }
        for (uint32_t &w : words) w = __builtin_bswap32(w);
        size = words.size() * 4;
        program = (uint8_t*)memalign(GX2_SHADER_PROGRAM_ALIGNMENT, size);
        memcpy(program, words.data(), size);
        DCFlushRange(program, size);
        GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, program, size);
    }
};

// What the two kinds of shader say of themselves, from one that latte-assembler made, for as many values in between, with
// semantics from 0 up, and targets
static GX2VertexShader describeVertex(Code &code, int values) {
    code.finish();
    GX2VertexShader s = *valueGroup.vertexShader;
    s.size = code.size;
    s.program = code.program;
    s.gx2rBuffer = {};
    s.regs.sq_pgm_resources_vs = (s.regs.sq_pgm_resources_vs & ~0xFF) | code.gprs;
    s.regs.spi_vs_out_config = std::max(values - 1, 0) << 1;
    s.regs.num_spi_vs_out_id = (values + 3) / 4;
    for (int i = 0; i < 10; i++) s.regs.spi_vs_out_id[i] = 0xFFFFFFFF;
    for (int i = 0; i < values; i++) s.regs.spi_vs_out_id[i / 4] ^= (0xFF ^ i) << (i % 4 * 8);
    return s;
}
static GX2PixelShader describePixel(Code &code, int values, int targets) {
    code.finish();
    GX2PixelShader s = *valueGroup.pixelShader;
    s.size = code.size;
    s.program = code.program;
    s.gx2rBuffer = {};
    s.regs.sq_pgm_resources_ps = (s.regs.sq_pgm_resources_ps & ~0xFF) | std::max(code.gprs, values);
    s.regs.sq_pgm_exports_ps = targets << 1;
    s.regs.spi_ps_in_control_0 = (s.regs.spi_ps_in_control_0 & ~0x3F) | values;
    s.regs.num_spi_ps_input_cntl = values;
    for (int i = 0; i < values; i++) s.regs.spi_ps_input_cntls[i] = (s.regs.spi_ps_input_cntls[0] & ~0xFF) | i;
    s.regs.cb_shader_mask = (1u << (targets * 4)) - 1;
    s.regs.cb_shader_control = (1u << targets) - 1;
    return s;
}

static void splitBits(Code &code, int from, int high, int low) {
    // A register's bits as floats that can hold them, since values go through floats on the way to the pixels
    for (int k = 0; k < 4; k++) {
        code.op(I_LSHR, high, k, R(from, k), literal(16u)).op(I_UINT_TO_FLT, high, k, R(high, k));
        code.op(I_AND, low, k, R(from, k), literal(0xFFFFu)).op(I_UINT_TO_FLT, low, k, R(low, k));
    }
}

static const GX2PixelShader &twoTargets() {
    // The first two values, one in each target
    static GX2PixelShader shader = [] {
        Code code;
        code.give(0, 0, 0, false);
        code.give(0, 1, 1, true);
        return describePixel(code, 2, 2);
    }();
    return shader;
}

static void beginTwo(Target &first, Target &second, float with = -1) {
    GX2ClearColor(&first.buffer, with, with, with, with);
    GX2ClearColor(&second.buffer, with, with, with, with);
    begin(first);
    GX2SetColorBuffer(&second.buffer, GX2_RENDER_TARGET_1);
    const GX2ChannelMask all = GX2_CHANNEL_MASK_RGBA, none = GX2ChannelMask(0);
    GX2SetTargetChannelMasks(all, all, none, none, none, none, none, none);
}

struct BitsTarget {
    // Two pictures for the halves of whatever 32 bits a vertex has, which is a point with a pixel of its own
    Target high, low;
    BitsTarget(uint32_t width, uint32_t height) : high(width, height, RGBA32F), low(width, height, RGBA32F) {}
    void start() {
        beginTwo(high, low);
    }
    void save(const std::string &name) {
        high.finish();
        low.finish();
        std::vector<uint32_t> bits(high.buffer.surface.width * high.buffer.surface.height * 4);
        auto row = [](Target &t, uint32_t y) { return (uint32_t*)t.buffer.surface.image + y * t.buffer.surface.pitch * 4; };
        auto read = [](uint32_t v) { v = __builtin_bswap32(v); float f; memcpy(&f, &v, 4); return f; };
        for (uint32_t i = 0; i < bits.size(); i++) {
            const uint32_t across = high.buffer.surface.width * 4;
            const float a = read(row(high, i / across)[i % across]), b = read(row(low, i / across)[i % across]);
            bits[i] = a < 0 || b < 0 ? 0xDEADBEEF : uint32_t(a) << 16 | uint32_t(b);
        }
        record(name, bits.data(), bits.size() * 4);
    }
};

// A geometry shader, with the one that brings what it gives to the screen: as many values after the position, 4 words each. The
// first gets each vertex as the vertices' shader left it in the ring, which is described here too
struct GeometryShaders {
    GX2VertexShader before;
    GX2GeometryShader shader;
};
static uint32_t miscOutputs(bool sizes, bool layers) { return sizes || layers ? 1u << 21 | uint32_t(sizes) << 16 | uint32_t(layers) << 18 : 0; }
static GeometryShaders describeGeometry(Code &vertex, int words, Code &geometry, int primitive, int vertices, Code &copy, int values, int each, uint32_t misc = 0) {
    GeometryShaders s = {};
    s.before = describeVertex(vertex, 0);
    s.before.mode = GX2_SHADER_MODE_GEOMETRY_SHADER;
    s.before.ringItemsize = words;
    geometry.control(0);
    const GX2VertexShader after = describeVertex(copy, values);
    geometry.finish();
    const uint32_t flags = after.regs.sq_pgm_resources_vs & ~0xFF;
    s.shader.regs.sq_pgm_resources_gs = flags | geometry.gprs;
    s.shader.regs.vgt_gs_out_prim_type = primitive;
    s.shader.regs.vgt_gs_mode = 3 | (vertices <= 128 ? 3 : vertices <= 256 ? 2 : vertices <= 512 ? 1 : 0) << 3;
    s.shader.regs.pa_cl_vs_out_cntl = misc;
    s.shader.regs.sq_pgm_resources_vs = after.regs.sq_pgm_resources_vs;
    s.shader.regs.sq_gs_vert_itemsize = each;
    s.shader.regs.spi_vs_out_config = after.regs.spi_vs_out_config;
    s.shader.regs.num_spi_vs_out_id = after.regs.num_spi_vs_out_id;
    memcpy(s.shader.regs.spi_vs_out_id, after.regs.spi_vs_out_id, sizeof(after.regs.spi_vs_out_id));
    s.shader.size = geometry.size;
    s.shader.program = geometry.program;
    s.shader.vertexProgramSize = after.size;
    s.shader.vertexProgram = after.program;
    s.shader.mode = GX2_SHADER_MODE_GEOMETRY_SHADER;
    s.shader.ringItemSize = each * vertices;
    return s;
}
