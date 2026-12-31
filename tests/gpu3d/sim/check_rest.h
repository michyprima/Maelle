// The checks of what was left: shaders with loops and branches, and what's made of them
// Copyright 2026 michyprima

#pragma once

#include "check_stages.h"
#ifndef GUEST_GPU
#include <coreinit/memorymap.h>
#endif

// ---------------------------------------------------------------------------------------------------------------------
// Which instructions run

// Programs with any loops, branches, kills and relative registers in each other, on whole numbers. They have registers of their own:
// numbers that everything's done with, counters and limits of the loops around, one for conditions, and an array
struct AnyProgram {
    enum { NUMBERS = 16, COUNTERS = 20, TEST = 21, LIMITS = 22, ARRAY = 24, HIGH = 28, LOW = 29 };
    enum { XOR = 0x32, MAX_I = 0x36, MIN_I = 0x37, KILL_GT = 0x47, PRED_FLOAT = 0x20, PRED = 0x42 };
    Code &code;
    const bool kills, clauses; // Whether it has ALU clauses that leave loops by themselves, after which parts can run for nothing
    struct Loop { std::vector<int> leaves; int branches; }; // What goes to its end, and how many branches there are in it
    std::vector<Loop> loops;
    int left = 24; // Parts, so that it ends
    bool byClause = false; // Whether loops are left by ALU clauses that do it themselves, or by a break with a pop after it, as Mesa's r600 driver does it

    AnyProgram(Code &code, bool kills, bool clauses = false) : code(code), kills(kills), clauses(clauses) {}
    Source number() { return rnd(8) ? R(NUMBERS + rnd(4), rnd(4)) : loops.size() && rnd(2) ? R(COUNTERS, rnd(loops.size())) : literal(rnd(64)); }
    void start(Source x, Source y) {
        // From two numbers, every register another
        for (int i = 0; i < 16; i++) {
            const int gpr = NUMBERS + i / 4, k = i % 4;
            code.op(I_MULLO, TEST, 0, x, literal(rnd(1 << 12) | 1)).op(I_MULLO, TEST, 1, y, literal(rnd(1 << 12) | 1));
            code.op(I_ADD_INT, gpr, k, R(TEST, 0), R(TEST, 1)).op(I_LSHR, gpr, k, R(gpr, k), literal(rnd(6)));
        }
        for (int i = 0; i < 16; i++) code.op(I_MOV, ARRAY + i / 4, i % 4, R(NUMBERS + i % 4, i / 4));
        for (int k = 0; k < 4; k++) code.op(I_MOV, COUNTERS, k, ZERO).op(I_MOV, LIMITS, k, ZERO);
    }
    void sum() {
        static const uint32_t what[] = { I_ADD_INT, I_SUB_INT, XOR, I_OR, MAX_I, MIN_I, I_MULLO, I_ADD_INT };
        for (int i = 1 + rnd(3); i--;) code.op(what[rnd(8)], NUMBERS + rnd(4), rnd(4), number(), number());
    }
    void leaveWhen(uint32_t which, bool floats, Source a, Source b, uint32_t inst) {
        // Which is ==, >, >= or !=
        const uint32_t base = floats ? uint32_t(PRED_FLOAT) : uint32_t(PRED);
        if (byClause) { // What stays has to pass
            const bool turned = which == 1 || which == 2;
            code.test(base + 3 - which, turned ? b : a, turned ? a : b, inst == Code::BREAK ? Code::BREAKS : Code::CONTINUES);
            return;
        }
        code.test(base + which, a, b, Code::PUSH_BEFORE);
        skip(inst);
    }
    void test(uint32_t type, uint32_t leaving = 0) {
        // About half pass, of whole numbers or floats
        const uint32_t which = rnd(4);
        code.op(I_AND, TEST, 0, number(), literal(7u));
        if (rnd(3)) {
            const Source with = literal(which == 0 || which == 3 ? rnd(4) : 2u + rnd(4));
            if (leaving) leaveWhen(which, false, R(TEST, 0), with, leaving); else code.test(PRED + which, R(TEST, 0), with, type);
        }
        else {
            code.op(I_INT_TO_FLT, TEST, 0, R(TEST, 0));
            const Source with = literal(float(rnd(8)));
            if (leaving) leaveWhen(which, true, R(TEST, 0), with, leaving); else code.test(PRED_FLOAT + which, R(TEST, 0), with, type);
        }
    }
    // These give whether something may be left to run after them. Where nothing is, the next part has to be jumped past: in the first
    // run on a console, programs that didn't do that are the likeliest reason why its GPU stopped
    bool branch() {
        // With the ways to end it
        if (loops.size()) loops.back().branches++;
        test(Code::PUSH_BEFORE);
        const int jump = code.branch(Code::JUMP);
        bool sure = block();
        if (rnd(2)) {
            const int turn = code.branch(Code::ELSE, 1);
            code.flow[jump].to = turn;
            const bool other = block();
            end(other);
            code.flow[turn].to = code.here();
            sure = sure && other;
        }
        else {
            end(sure);
            code.flow[jump].words[1] |= 1;
            code.flow[jump].to = code.here();
        }
        if (loops.size()) loops.back().branches--;
        return sure;
    }
    void end(bool sure) {
        if (!sure || rnd(3)) { code.branch(Code::POP, 1); return; }
        code.closed = true;
        sum();
        code.kind(Code::POP_AFTER);
    }
    void leave(uint32_t inst) { // All that run here go to the end of the loop
        loops.back().leaves.push_back(code.branch(inst));
    }
    void loop() {
        // As often for all or not
        const int n = loops.size();
        if (rnd(2)) code.op(I_MOV, LIMITS, n, literal(rnd(6)));
        else code.op(I_AND, LIMITS, n, number(), literal(7u));
        code.op(I_MOV, COUNTERS, n, ZERO);
        const int start = code.branch(Code::LOOP_START);
        loops.push_back({ {}, 0 });
        if (clauses && rnd(2)) code.test(PRED + 1, R(LIMITS, n), R(COUNTERS, n), Code::BREAKS);
        else {
            leaveWhen(2, false, R(COUNTERS, n), R(LIMITS, n), Code::BREAK);
        }
        code.op(I_ADD_INT, COUNTERS, n, R(COUNTERS, n), literal(1u));
        block();
        if (clauses && rnd(3) == 0) { test(Code::CONTINUES); sum(); }
        const int last = code.branch(Code::LOOP_END, 0, start + 1);
        code.flow[start].to = last + 1;
        for (int from : loops.back().leaves) code.flow[from].to = last;
        loops.pop_back();
    }
    void skip(uint32_t inst) { // After a test: what passes leaves, and the rest jumps past that
        const int jump = code.branch(Code::JUMP, 1);
        loops.back().branches++;
        leave(inst);
        loops.back().branches--;
        code.branch(Code::POP, 1);
        code.flow[jump].to = code.here();
    }
    void moved() {
        // An address only holds in the clause that sets it
        code.closed = true;
        code.op(I_AND, TEST, 0, number(), literal(3u));
        code.address(R(TEST, 0));
        const int k = rnd(4);
        if (rnd(2)) { code.op(I_MOV, ARRAY, k, number()); code.change(1 << 28); }
        else { Source from = R(ARRAY, k); from.moved = true; code.op(I_ADD_INT, NUMBERS + rnd(4), rnd(4), from, number()); }
    }
    bool block() {
        for (int i = 1 + rnd(3); i--;) {
            const uint32_t what = left-- > 0 ? rnd(10) : 0;
            // Inside a branch nothing may be left once some have left the loop. Between branches the loop goes on elsewhere then
            const bool within = loops.size() && loops.back().branches;
            if (what < 3) sum();
            else if (what < 6) { if (!branch() && within) return false; }
            else if (what == 6 && loops.size() < 3) loop();
            else if (what == 7) moved();
            else if (what == 8 && loops.size()) {
                // Some leave the loop, or go on with its next time
                const uint32_t inst = rnd(2) ? Code::BREAK : Code::CONTINUE;
                test(Code::PUSH_BEFORE, inst);
                if (within) return false;
            }
            else if (what == 9 && kills) {
                code.op(I_AND, TEST, 0, number(), literal(15u)).op(KILL_GT, TEST, 1, R(TEST, 0), literal(12u + rnd(3)));
                code.change(1 << 4);
            }
            else sum();
        }
        return true;
    }
    void finish() {
        // Every register counts, in the four numbers that can be seen
        for (int k = 0; k < 4; k++) {
            for (int gpr = NUMBERS + 1; gpr < ARRAY + 4; gpr++) if (gpr != TEST && gpr != LIMITS + 1)
                code.op(I_MULLO, NUMBERS, k, R(NUMBERS, k), literal(5u)).op(XOR, NUMBERS, k, R(NUMBERS, k), R(gpr, k));
        }
        splitBits(code, NUMBERS, HIGH, LOW);
    }
};
// How often loops run at most, which is 0 as long as nothing says so. This is the most, and what Mesa's r600 driver sets
static GX2LoopVar manyRounds[1] = { { 0, 0x1000FFF } };
template <typename T> static void withLoops(T &shader, GX2LoopVar *constants = manyRounds, int count = 1) {
    shader.loopVarCount = count;
    shader.loopVars = constants;
}
static uint32_t withStack(uint32_t resources, int entries) { return (resources & ~0xFF00) | entries << 8; }

static void drawNumbers(Code &code, const std::string &name, GX2LoopVar *constants = nullptr, uint32_t count = 0) {
    // What a program for pixels makes of their places
    code.give(0, 0, AnyProgram::HIGH, false);
    code.give(0, 1, AnyProgram::LOW, true);
    GX2PixelShader shader = describePixel(code, 1, 2);
    if (constants) withLoops(shader, constants, count); else withLoops(shader);
    shader.regs.sq_pgm_resources_ps = withStack(shader.regs.sq_pgm_resources_ps, 12);
    BitsTarget target(64, 64);
    target.start();
    bind(valueGroup);
    GX2SetPixelShader(&shader);
    static const float from[4] = { 0, 0, 0, 0 }, to[4] = { 64, 64, 64, 64 };
    rectangle(target.high, 0, 0, 64, 64, from, to);
    draw();
    target.save(name);
    restart();
}

static void checkLeaves() {
    // Loops that pixels leave at other times: alone, in a branch, from a branch in it, in each other, and going on with the next time.
    // With a break that itself takes something off the stack, instead of a pop after it, one of them was wrong on a console. The last one
    // with clauses isn't here, as a console leaves out some of its pixels
    for (int n = 0; n < 11; n++) {
        const int way = n < 6 ? 0 : 2, shape = n % 6;
        const std::string name = "flow-way-" + std::to_string(way) + "-" + std::to_string(shape);
        if (!attempt(name)) continue;
        seed = 0xF1040001 + shape;
        Code code;
        AnyProgram any(code, false);
        any.byClause = way;
        enum { COUNT = AnyProgram::COUNTERS, LIMIT = AnyProgram::LIMITS, TEST = AnyProgram::TEST, PRED = AnyProgram::PRED };
        for (int k = 0; k < 2; k++) code.op(I_FLT_TO_INT, 1, k, R(0, k));
        any.start(R(1, 0), R(1, 1));
        code.op(I_LSHR, LIMIT, 0, R(1, 1), literal(1u)).op(I_ADD_INT, LIMIT, 0, R(LIMIT, 0), R(1, 0)).op(I_AND, LIMIT, 0, R(LIMIT, 0), literal(7u));
        code.op(I_LSHR, LIMIT, 1, R(1, 0), literal(2u)).op(I_ADD_INT, LIMIT, 1, R(LIMIT, 1), R(1, 1)).op(I_AND, LIMIT, 1, R(LIMIT, 1), literal(3u));
        auto inside = [&](int channel, uint32_t of, auto body) { // For those with a number's lowest bits
            code.op(I_AND, TEST, 0, R(channel < 2 ? 1 : int(COUNT), channel & 1), literal(of));
            code.test(PRED + 3, R(TEST, 0), literal(0u), Code::PUSH_BEFORE);
            const int jump = code.branch(Code::JUMP, 1);
            if (any.loops.size()) any.loops.back().branches++;
            body();
            if (any.loops.size()) any.loops.back().branches--;
            code.branch(Code::POP, 1);
            code.flow[jump].to = code.here();
        };
        auto loop = [&](int n, Source most, auto body) {
            code.op(I_MOV, COUNT, n, ZERO);
            const int start = code.branch(Code::LOOP_START);
            any.loops.push_back({ {}, 0 });
            any.leaveWhen(2, false, R(COUNT, n), most, Code::BREAK);
            code.op(I_ADD_INT, COUNT, n, R(COUNT, n), literal(1u));
            body();
            any.sum();
            const int last = code.branch(Code::LOOP_END, 0, start + 1);
            code.flow[start].to = last + 1;
            for (int from : any.loops.back().leaves) code.flow[from].to = last;
            any.loops.pop_back();
        };
        auto sum = [&] { any.sum(); };
        if (shape == 0) loop(0, R(LIMIT, 0), sum);
        else if (shape == 1) inside(0, 2, [&] { loop(0, R(LIMIT, 0), sum); });
        else if (shape == 2) loop(0, literal(9u), [&] { inside(2, 1, [&] { any.leaveWhen(2, false, R(COUNT, 0), R(LIMIT, 0), Code::BREAK); }); });
        else if (shape == 3) loop(0, R(LIMIT, 0), [&] { loop(1, R(LIMIT, 1), sum); });
        else if (shape == 4) loop(0, literal(8u), [&] { any.leaveWhen(0, false, R(COUNT, 0), R(LIMIT, 0), Code::CONTINUE); });
        else loop(0, R(LIMIT, 0), [&] { loop(1, literal(4u), [&] {
            any.leaveWhen(0, false, R(COUNT, 1), R(LIMIT, 1), Code::CONTINUE);
            inside(1, 1, [&] { any.leaveWhen(1, false, R(COUNT, 0), R(COUNT, 1), Code::BREAK); });
        }); });
        any.sum();
        any.finish();
        drawNumbers(code, name);
    }
}

static void checkFlows(uint32_t seeds, bool clauses) {
    // In pixels, with some killed, and vertices, or in pixels with clauses that leave loops
    for (int n = 0; n < 60; n++) {
        const std::string name = n < 48 ? "flow-pixels-" + std::to_string(n) : "flow-clauses-" + std::to_string(n - 48);
        if ((n >= 48) != clauses || !attempt(name)) continue;
        seed = 0xF1000001 + seeds + n;
        Code code;
        AnyProgram any(code, n % 3 == 2, clauses);
        for (int k = 0; k < 2; k++) code.op(I_FLT_TO_INT, 1, k, R(0, k));
        any.start(R(1, 0), R(1, 1));
        if (n & 1) any.loop(); else any.branch();
        any.block();
        any.finish();
        drawNumbers(code, name);
    }
    for (int n = 0; n < (clauses ? 0 : 24); n++) {
        const std::string name = "flow-vertices-" + std::to_string(n);
        if (!attempt(name)) continue;
        seed = 0xF1010001 + seeds + n;
        Code code;
        AnyProgram any(code, false);
        code.callFetch();
        code.op(I_AND, 3, 0, R(0, 0), literal(63u)).op(I_LSHR, 3, 1, R(0, 0), literal(6u));
        any.start(R(3, 0), R(3, 1));
        if (n & 1) any.loop(); else any.branch();
        any.block();
        any.finish();
        code.give(1, Code::POSITION, 1, true);
        code.give(2, 0, AnyProgram::HIGH, false);
        code.give(2, 1, AnyProgram::LOW, true);
        GX2VertexShader shader = describeVertex(code, 2);
        withLoops(shader);
        shader.regs.sq_pgm_resources_vs = withStack(shader.regs.sq_pgm_resources_vs, 12);
        BitsTarget target(64, 64);
        pointsForVertices(4096, 64, 64);
        target.start();
        bind(valueGroup);
        GX2SetVertexShader(&shader);
        GX2SetPixelShader(&twoTargets());
        GX2SetAttribBuffer(0, MAX_VERTICES * sizeof(Corner), sizeof(Corner), vertices);
        GX2DrawEx(GX2_PRIMITIVE_MODE_POINTS, 4096, 0, 1);
        target.save(name);
        restart();
    }
}

static void checkEmpty(uint32_t seeds) {
    // Parts of a program that nothing runs, without a jump past them: for all of the picture, or half of it
    for (int n = 0; n < 6; n++) {
        const std::string name = "flow-empty-" + std::to_string(n);
        if (!attempt(name)) continue;
        seed = 0xF1050001 + seeds + n;
        Code code;
        AnyProgram any(code, false);
        for (int k = 0; k < 2; k++) code.op(I_FLT_TO_INT, 1, k, R(0, k));
        any.start(R(1, 0), R(1, 1));
        code.test(AnyProgram::PRED + 1, R(1, 0), literal(n < 3 ? 1000u : 31u), Code::PUSH_BEFORE);
        for (int i = 0; i < 1 + n % 3; i++) any.sum();
        if (n % 3 == 2) {
            code.test(AnyProgram::PRED + 1, R(1, 1), literal(20u), Code::PUSH_BEFORE);
            any.sum();
            code.branch(Code::POP, 1);
        }
        code.branch(Code::POP, 1);
        any.sum();
        any.finish();
        drawNumbers(code, name);
    }
}

static void checkRounds(uint32_t seeds) {
    // Loops with a constant that says how often they run, and for one kind also the number that relative registers are found by. All of
    // them also end after 9 rounds, since one kind doesn't count
    for (int n = 0; n < 24; n++) {
        static const int kinds[3] = { 4, 6, 7 };
        const int kind = kinds[n % 3];
        const std::string name = "flow-rounds-" + std::to_string(n);
        if (!attempt(name)) continue;
        seed = 0xF1030001 + seeds + n;
        const int which = n < 6 ? 0 : rnd(32);
        const uint32_t first = rnd(3), step = 1 + rnd(3), count = kind == 4 ? 1 + rnd((3 - first) / step + 1) : rnd(12);
        static GX2LoopVar constants[2];
        // The loop's end has a constant too, and the step is that one's. The count and where it starts are only the first one's
        const uint32_t ends = n % 6 == 3 ? (which + 1) % 32 : which;
        constants[0] = { uint32_t(which), (n == 1 || n == 7 ? 0 : count) | first << 12 | (ends == uint32_t(which) ? step : 3) << 24 };
        constants[1] = { uint32_t((which + 1) % 32), 5 | (n % 6 == 3 ? step : 1) << 24 };
        Code code;
        AnyProgram any(code, false);
        for (int k = 0; k < 2; k++) code.op(I_FLT_TO_INT, 1, k, R(0, k));
        any.start(R(1, 0), R(1, 1));
        const int start = code.branch(kind);
        code.flow[start].words[1] |= which << 3;
        any.loops.push_back({ {}, 0 });
        any.leaveWhen(2, false, R(AnyProgram::COUNTERS, 0), literal(9u), Code::BREAK);
        code.op(I_ADD_INT, AnyProgram::COUNTERS, 0, R(AnyProgram::COUNTERS, 0), literal(1u));
        for (int i = 0; i < 3; i++) any.sum();
        if (kind == 4) {
            code.op(I_MOV, AnyProgram::ARRAY, 0, any.number());
            code.change(1 << 28);
            code.clauses.back()[code.lastAt] |= 4 << 26; // By the loop's number
        }
        const int last = code.branch(Code::LOOP_END, 0, start + 1);
        code.flow[last].words[1] |= ends << 3;
        code.flow[start].to = last + 1;
        for (int from : any.loops.back().leaves) code.flow[from].to = last;
        any.loops.pop_back();
        any.finish();
        drawNumbers(code, name, constants, 2);
    }
}

static void checkGivenAmounts(uint32_t seeds) {
    // Geometry shaders whose loops give as many points as each vertex says
    for (int n = 0; n < 6; n++) {
        const std::string name = "flow-geometry-" + std::to_string(n);
        if (!attempt(name)) continue;
        seed = 0xF1020001 + seeds + n;
        Code vertex, geometry, copy;
        toGeometry(vertex);
        geometry.fromRing(2, 0, 0, 0);
        geometry.fromRing(3, 0, 0, 16);
        geometry.op(I_FLT_TO_INT, 4, 0, R(3, 0)).op(I_AND, 4, 0, R(4, 0), literal(7u)).op(I_MOV, 5, 0, ZERO).op(I_MOV, 6, 0, ZERO);
        const int start = geometry.branch(Code::LOOP_START);
        AnyProgram any(geometry, false);
        any.loops.push_back({ {}, 0 });
        any.leaveWhen(2, false, R(5, 0), R(4, 0), Code::BREAK);
        geometry.op(I_ADD_INT, 5, 0, R(5, 0), literal(1u)).op(I_INT_TO_FLT, 5, 1, R(5, 0));
        geometry.op(I_MULADD, 2, 0, R(5, 1), literal(1 / 32.0f), R(2, 0)).op(I_ADD, 3, 1, R(3, 1), R(5, 1));
        geometry.op(I_MULADD, 2, 1, R(5, 1), literal(n & 1 ? 0.03f : -0.04f), R(2, 1));
        geometry.toRing(0, 2, 6);
        geometry.toRing(4, 3, 6);
        geometry.op(I_LSHR, 5, 3, R(5, 0), literal(n < 3 ? 0u : 1u)).op(I_AND, 5, 3, R(5, 3), literal(1u)).op(I_INT_TO_FLT, 5, 3, R(5, 3)); // From side to side
        geometry.op(I_MULADD, 2, 1, R(5, 3), literal(0.3f), R(2, 1));
        // Each goes after the ones that were given
        if (n < 3) { geometry.emit(); geometry.op(I_ADD_INT, 6, 0, R(6, 0), literal(2u)); }
        else {
            // Every other one
            geometry.op(I_AND, 5, 2, R(5, 0), literal(1u));
            geometry.test(0x42, R(5, 2), literal(1u), Code::PUSH_BEFORE);
            const int none = geometry.branch(Code::JUMP, 1);
            geometry.emit();
            geometry.op(I_ADD_INT, 6, 0, R(6, 0), literal(2u));
            geometry.flow[none].to = geometry.branch(Code::POP, 1) + 1;
        }
        const int last = geometry.branch(Code::LOOP_END, 0, start + 1);
        for (int from : any.loops.back().leaves) geometry.flow[from].to = last;
        geometry.flow[start].to = last + 1;
        geometry.cut();
        toScreen(copy, 1);
        GeometryShaders s = describeGeometry(vertex, 8, geometry, n % 3, 8, copy, 1, 8);
        withLoops(s.shader);
        s.shader.regs.sq_pgm_resources_gs = withStack(s.shader.regs.sq_pgm_resources_gs, 8);
        Target target(64, 64, RGBA32F);
        begin(target);
        bind(valueGroup);
        {
            Rings rings(s);
            someVertices(target, 40);
            draw(GX2_PRIMITIVE_MODE_POINTS);
            uniformMode();
            waitGpu();
        }
        target.save(name);
        restart();
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// What isn't known yet, so it's only to look at: the simulator doesn't have any of it

struct HiStencil { struct Part { uint32_t function; uint8_t first, second, unknown[2]; uint32_t enabled; } parts[2]; uint32_t regs[2]; }; // From Cemu's source
extern "C" { // Not in wut's headers. What they take is from decaf's and Cemu's sources
void GX2QueryBegin(uint32_t type, void *data);
void GX2QueryEnd(uint32_t type, void *data);
uint32_t GX2QueryGetOcclusionResult(const void *data, uint64_t *result);
uint32_t GX2QueryGetStreamOutStatsResult(const void *data, uint64_t *result);
void GX2QueryBeginConditionalRender(uint32_t type, const void *data, BOOL hint, BOOL predicate);
void GX2QueryEndConditionalRender();
void GX2ExpandAAColorBuffer(GX2ColorBuffer *buffer);
void GX2ExpandDepthBuffer(GX2DepthBuffer *buffer);
void GX2SetComputeShader(const void *shader);
void GX2DispatchCompute(const void *size);
void GX2SetShaderExportBuffer(void *memory, uint32_t size); // As the commands it makes have them
void GX2SetSpecialState(uint32_t number, BOOL enable);
void GX2InitHiStencilInfoRegs(struct HiStencil *info);
void GX2SetHiStencilInfo(const struct HiStencil *info);
int32_t GX2GetMiscParam(uint32_t number);
uint32_t GX2GetSurfaceFormatBits(uint32_t format);
uint32_t GX2SurfaceIsCompressed(uint32_t format);
uint32_t GX2GetAttribFormatBits(uint32_t format);
}

static void setPredicates() {
    // To what they are when nothing has set them yet, in case something did since the console was started
    if (!attempt("predicates")) return;
    Code code;
    code.callFetch();
    code.test(0x42, ZERO, ZERO, Code::PLAIN, false);
    code.give(1, Code::POSITION, 1, true);
    code.give(2, 0, 2, true);
    GX2VertexShader shader = describeVertex(code, 1);
    Target target(64, 64, RGBA32F);
    pointsForVertices(4096, 64, 64);
    begin(target);
    bind(valueGroup);
    GX2SetVertexShader(&shader);
    GX2SetAttribBuffer(0, MAX_VERTICES * sizeof(Corner), sizeof(Corner), vertices);
    for (int i = 0; i < 8; i++) GX2DrawEx(GX2_PRIMITIVE_MODE_POINTS, 4096, 0, 1);
    restart();
}

template <typename Work> static void listed(const std::string &name, Work work) {
    // The commands that GX2 makes, which aren't run
    if (!attempt(name)) return;
    static uint32_t *list = (uint32_t*)memalign(0x40, 0x1000);
    memset(list, 0, 0x1000);
    DCFlushRange(list, 0x1000);
    GX2BeginDisplayListEx(list, 0x1000, TRUE);
    work();
    const uint32_t size = GX2EndDisplayList(list);
    record(name, list, std::max(size, 4u));
    GX2SetContextState(state);
}

static void *plainMemory(uint32_t size) { // With something in it, to see what isn't written
    void *memory = memalign(0x100, size);
    memset(memory, 0xA5, size);
    DCFlushRange(memory, size);
    return memory;
}
static void saveMemory(const std::string &name, const void *memory, uint32_t size) {
    waitGpu();
    DCInvalidateRange((void*)memory, size);
    record(name, memory, size);
}

static void checkQueries() {
    // How many pixels pass: with and without depths, samples and a scissor, in one draw or several. Types 0 and 2 are for that
    static uint8_t *data = (uint8_t*)plainMemory(0x100);
    auto clean = [&] { memset(data, 0xA5, 0x100); DCFlushRange(data, 0x100); };
    auto passed = [&] { // What the GPU's kind wrote, which only the GPU looks at
        uint64_t v[8], sum = 0;
        DCInvalidateRange(data, 0x100);
        memcpy(v, data, sizeof(v));
        for (int i = 0; i < 8; i += 2) sum += __builtin_bswap64(v[i + 1]) - __builtin_bswap64(v[i]);
        return sum;
    };
    for (int n = 0; n < 32; n++) {
        const std::string name = "rest-count-" + std::to_string(n);
        if (!attempt(name)) continue;
        seed = 0x9E570001 + n / 2;
        const int as = n / 2;
        const uint32_t type = n & 1 ? 2 : 0;
        const bool samples = as == 3 || as == 8 || as == 9 || as == 10;
        Target target(64, 64, RGBA8, samples ? GX2_AA_MODE4X : as == 4 ? GX2_AA_MODE2X : GX2_AA_MODE1X, true);
        GX2ClearColor(&target.buffer, 0, 0, 0, 0);
        GX2SetContextState(state);
        begin(target);
        bind(valueGroup);
        if (as == 5 || as == 8) GX2SetScissor(5, 7, 30, 20);
        if (as == 6 || as == 9) GX2SetAlphaTest(TRUE, GX2_COMPARE_FUNC_GREATER, 0.5f);
        if (as == 7 || as == 10) GX2SetTargetChannelMasks(GX2ChannelMask(0), GX2ChannelMask(0), GX2ChannelMask(0), GX2ChannelMask(0), GX2ChannelMask(0), GX2ChannelMask(0), GX2ChannelMask(0), GX2ChannelMask(0));
        GX2DepthBuffer depth;
        if (as > 10) { // With depths, and draws that are over each other
            makeDepthOf(depth, DEPTHS[as % 3].format, 64, 64, GX2_AA_MODE1X);
            GX2ClearDepthStencilEx(&depth, 0.75f, 0, GX2ClearFlags(3));
            GX2SetContextState(state);
            begin(target);
            bind(valueGroup);
            GX2SetDepthBuffer(&depth);
            GX2SetDepthOnlyControl(TRUE, as & 1, GX2_COMPARE_FUNC_LESS);
        }
        clean();
        GX2QueryBegin(type, data);
        for (int i = 0; i < (as == 1 ? 0 : as == 2 || as > 10 ? 3 : 1); i++) { someVertices(target, 9); draw(as == 14 ? GX2_PRIMITIVE_MODE_POINTS : as == 15 ? GX2_PRIMITIVE_MODE_LINES : GX2_PRIMITIVE_MODE_TRIANGLES); }
        GX2QueryEnd(type, data);
        waitGpu();
        uint64_t result[2] = { 0xA5A5A5A5A5A5A5A5, 0xA5A5A5A5A5A5A5A5 };
        Words words;
        if (type) result[0] = passed(); else words.add(GX2QueryGetOcclusionResult(data, result));
        for (uint64_t v : result) words.all(uint32_t(v >> 32), uint32_t(v));
        words.save(name);
        if (samples || as == 4) rows(target, name + "-picture"); // Resolved to a tiled one first, as the console leaves others empty
        restart();
        if (as > 10) give(depth.surface.image);
    }
    // Drawing only when something did or didn't pass. With the hint it doesn't wait for the result, so that's there before
    for (int n = 0; n < 8; n++) {
        const std::string name = "rest-when-" + std::to_string(n);
        if (!attempt(name)) continue;
        Target target(64, 64, RGBA32F);
        begin(target);
        bind(valueGroup);
        clean();
        GX2QueryBegin(2, data);
        if (n & 4) {
            for (int k = 0; k < 3; k++) add(place(target, k == 1 ? 60 : 4, k == 2 ? 20 : 4, 1, 2, 3, 4));
            draw();
        }
        GX2QueryEnd(2, data);
        if (n & 1) waitGpu();
        GX2QueryBeginConditionalRender(2, data, n & 1, n >> 1 & 1);
        for (int k = 0; k < 3; k++) add(place(target, k == 1 ? 60 : 4, k == 2 ? 60 : 30, 5, 6, 7, 8));
        draw();
        GX2QueryEndConditionalRender();
        for (int k = 0; k < 3; k++) add(place(target, k == 1 ? 60 : 50, k == 2 ? 10 : 4, 9, 6, 7, 8)); // And that's over
        draw();
        target.save(name);
        restart();
    }
    // How many primitives were written to memory, and how many would have been, and drawing by whether they're as many
    static GX2VertexShader shader;
    if (!shader.size) {
        Code code;
        code.callFetch();
        code.stream(0, 0, 1);
        code.give(1, Code::POSITION, 1, true);
        code.give(2, 0, 2, true);
        shader = describeVertex(code, 1);
        shader.hasStreamOut = TRUE;
        shader.regs.vgt_strmout_buffer_en = 1;
        shader.streamOutStride[0] = 16;
    }
    for (int n = 0; n < 24; n++) {
        const bool when = n > 15;
        const std::string name = (when ? "rest-fits-" : "rest-stats-") + std::to_string(when ? n - 16 : n);
        if (!attempt(name)) continue;
        seed = 0x9E571001 + n;
        const uint32_t type = when || n & 1 ? 3 : 1;
        static const GX2PrimitiveMode modes[] = { GX2_PRIMITIVE_MODE_TRIANGLE_STRIP, GX2_PRIMITIVE_MODE_LINES, GX2_PRIMITIVE_MODE_QUADS, GX2_PRIMITIVE_MODE_QUAD_STRIP };
        Target target(64, 64, RGBA32F);
        Stream buffer((when ? n & 4 : n > 3) ? 256 : 4096, 16);
        begin(target);
        bind(valueGroup);
        GX2SetVertexShader(&shader);
        GX2SetStreamOutEnable(TRUE);
        GX2SetStreamOutBuffer(0, &buffer.info);
        GX2SetStreamOutContext(0, &buffer.info, 1);
        clean();
        GX2QueryBegin(type, data);
        for (int i = 0; i < (n > 7 ? 2 : 1); i++) {
            someVertices(target, 24);
            draw(n > 7 && !when ? modes[n / 2 % 4] : n & 2 ? GX2_PRIMITIVE_MODE_POINTS : GX2_PRIMITIVE_MODE_TRIANGLES);
        }
        GX2QueryEnd(type, data);
        waitGpu();
        GX2SetStreamOutEnable(FALSE);
        if (when) {
            GX2SetVertexShader(valueGroup.vertexShader);
            GX2QueryBeginConditionalRender(3, data, n & 1, n >> 1 & 1);
            for (int k = 0; k < 3; k++) add(place(target, k == 1 ? 60 : 4, k == 2 ? 60 : 30, 5, 6, 7, 8));
            draw();
            GX2QueryEndConditionalRender();
            target.save(name);
            restart();
            continue;
        }
        uint64_t result[4];
        memset(result, 0xA5, sizeof(result));
        Words words;
        if (type == 1) words.add(GX2QueryGetStreamOutStatsResult(data, result));
        else {
            uint32_t v[8];
            DCInvalidateRange(data, 0x100);
            memcpy(v, data, sizeof(v));
            result[0] = v[6] - v[2]; result[1] = v[4] - v[0];
        }
        for (uint64_t v : result) words.all(uint32_t(v >> 32), uint32_t(v));
        words.save(name);
        restart();
    }
}

static void checkSizes() {
    // Of the compression data of 2 samples, and what's known of formats
    if (!attempt("rest-sizes")) return;
    Words sizes, bits;
    static const uint32_t sides[] = { 1, 8, 9, 16, 32, 33, 64, 65, 96, 128, 129, 192, 256, 257, 384, 512, 513, 640, 768, 1024, 1025, 1280, 1536, 2048, 2049, 4096 };
    static const GX2SurfaceFormat formats[] = { RGBA8, GX2_SURFACE_FORMAT_UNORM_R8, GX2_SURFACE_FORMAT_UNORM_R5_G6_B5, GX2_SURFACE_FORMAT_FLOAT_R16_G16_B16_A16, RGBA32F };
    for (int aa = 1; aa < 4; aa++) for (int f = 0; f < (aa == 1 ? 5 : 1); f++) for (uint32_t width : sides) for (uint32_t height : sides) {
        if (aa > 1 && (width & 7 || height & 7)) continue;
        GX2ColorBuffer color = {};
        color.surface = describe(width, height, formats[f], GX2_SURFACE_USE_COLOR_BUFFER, GX2_TILE_MODE_DEFAULT, GX2AAMode(aa));
        GX2CalcSurfaceSizeAndAlignment(&color.surface);
        color.viewNumSlices = 1;
        uint32_t size = 0, alignment = 0;
        GX2CalcColorBufferAuxInfo(&color, &size, &alignment);
        sizes.all(aa, uint32_t(formats[f]), width, height, color.surface.imageSize, color.surface.pitch, uint32_t(color.surface.tileMode), size, alignment);
    }
    sizes.save("rest-sizes");
    for (const uint32_t f : { 0x1u, 0x2u, 0x5u, 0x6u, 0x7u, 0x8u, 0xAu, 0xBu, 0xCu, 0xDu, 0xEu, 0xFu, 0x10u, 0x11u, 0x13u, 0x14u, 0x16u, 0x19u, 0x1Au, 0x1Bu, 0x1Cu, 0x1Du, 0x1Eu, 0x1Fu, 0x20u, 0x22u, 0x23u, 0x31u, 0x32u, 0x33u, 0x34u, 0x35u, 0x81u })
        bits.all(f, GX2GetSurfaceFormatBits(f), GX2SurfaceIsCompressed(f));
    for (uint32_t f = 0; f < 20; f++) bits.all(f, GX2GetAttribFormatBits(f), GX2GetAttribFormatBits(f | 0x200));
    bits.save("rest-bits");
}

static void checkExpanded() {
    // Memory gets every sample and depth, for what reads it without the compression data. What's drawn after that goes on as before
    for (int n = 0; n < 8; n++) {
        const std::string name = "rest-expand-" + std::to_string(n);
        if (!attempt(name)) continue;
        seed = 0x9E572001 + n;
        const GX2SurfaceFormat format = n & 2 ? GX2_SURFACE_FORMAT_FLOAT_R16_G16_B16_A16 : RGBA8;
        Target target(64, 64, format, n & 1 ? GX2_AA_MODE4X : GX2_AA_MODE2X, true);
        GX2ClearColor(&target.buffer, 0.25f, 0.5f, 0.75f, 1);
        GX2SetContextState(state);
        begin(target);
        bind(valueGroup);
        for (int i = 0; i < (n & 4 ? 2 : 1); i++) {
            someVertices(target, 12);
            draw();
            GX2ExpandAAColorBuffer(&target.buffer);
            GX2SetContextState(state);
            begin(target);
            bind(valueGroup);
        }
        rows(target, name);
    }
    for (int n = 0; n < 6; n++) {
        // Depths with the ones for whole tiles, which go on being tested after
        const std::string name = "rest-expand-depth-" + std::to_string(n);
        if (!attempt(name)) continue;
        seed = 0x9E573001 + n;
        GX2DepthBuffer depth;
        makeDepthOf(depth, DEPTHS[n % 3 == 0 ? 1 : n % 3 == 1 ? 3 : 0].format, 128, 128, GX2_AA_MODE1X);
        uint32_t size = 0, alignment = 0;
        GX2CalcDepthBufferHiZInfo(&depth, &size, &alignment);
        void *hiZ = take(size, std::max(alignment, 0x100u));
        memset(hiZ, 0, size);
        DCFlushRange(hiZ, size);
        depth.hiZPtr = hiZ;
        depth.hiZSize = size;
        GX2InitDepthBufferHiZEnable(&depth, TRUE);
        GX2InitDepthBufferRegs(&depth);
        GX2ClearDepthStencilEx(&depth, 1.0f, 0x55, GX2ClearFlags(3));
        Target target(128, 128, RGBA32F);
        for (int i = 0; i < (n > 2 ? 3 : 2); i++) {
            GX2SetContextState(state);
            begin(target);
            bind(valueGroup);
            GX2SetDepthBuffer(&depth);
            GX2SetDepthOnlyControl(TRUE, TRUE, GX2_COMPARE_FUNC_LESS);
            for (int k = 0; k < 9; k++) add(place(target, rnd(128), rnd(128), k + i * 9, 0, 0, 0, 1, rnd(1 << 20) / float(1 << 20)));
            draw();
            GX2ExpandDepthBuffer(&depth);
        }
        GX2SetContextState(state);
        target.save(name);
        restart();
        give(depth.surface.image);
        give(hiZ);
    }
}

static void checkRectangles() {
    // Three corners each, in every order, not square, only one way around, with other distances, and several. Then what sides, offsets
    // and fronts mean for them
    for (int n = 0; n < 64; n++) {
        const std::string name = "rest-rects-" + std::to_string(n);
        if (!attempt(name)) continue;
        seed = 0x9E574001 + n;
        Target target(64, 64, RGBA32F);
        begin(target);
        bind(valueGroup);
        static const uint8_t orders[6][3] = { { 0, 1, 2 }, { 1, 2, 3 }, { 2, 3, 0 }, { 3, 0, 1 }, { 1, 0, 3 }, { 0, 2, 1 } };
        static const float corners[4][2] = { { 5.3f, 7.1f }, { 50.6f, 7.1f }, { 50.6f, 40.2f }, { 5.3f, 40.2f } };
        GX2DepthBuffer depth;
        const bool lines = n == 24 || n == 25, offsets = n == 26 || n == 27, stencils = n == 28 || n == 29;
        if (offsets || stencils) {
            makeDepthOf(depth, DEPTHS[offsets ? 3 : 0].format, 64, 64, GX2_AA_MODE1X);
            GX2ClearDepthStencilEx(&depth, 0.5f, 0x55, GX2ClearFlags(3));
            GX2SetContextState(state);
            begin(target);
            bind(valueGroup);
            GX2SetDepthBuffer(&depth);
            GX2SetDepthOnlyControl(TRUE, TRUE, GX2_COMPARE_FUNC_LESS);
        }
        for (int k = 0; k < (n == 15 || (n > 19 && n < 32) ? 9 : 3); k++) {
            const float *at = corners[orders[n < 6 ? n : 0][k % 3]];
            if (n > 31) add(place(target, rnd(4) * 16 + n / 8.0f, rnd(4) * 16 + n / 16.0f, k, k == 1, k == 2, 1)); // Often level
            else if (n < 6 || (n > 11 && n < 16)) add(place(target, at[0] + k / 3 * 7, at[1] + k / 3 * 5, k, k == 1, k == 2, 1, n == 12 ? 1 + k : n == 13 ? 2 : 1, n == 14 ? k / 4.0f : 0));
            else if (n > 15) add(place(target, rnd(256) / 4.0f, rnd(256) / 4.0f, k, k == 1, k == 2, 1, n < 24 ? 1 + rnd(8) / 4.0f : 1, rnd(1 << 16) / float(1 << 16)));
            else add(place(target, rnd(256) / 4.0f, rnd(256) / 4.0f, k, k == 1, k == 2, 1));
        }
        if (n == 10 || n == 11) GX2SetCullOnlyControl(GX2_FRONT_FACE_CCW, n == 10, n == 11);
        if (lines || offsets) GX2SetPolygonControl(GX2FrontFace(n & 1), FALSE, FALSE, lines, lines ? GX2_POLYGON_MODE_LINE : GX2_POLYGON_MODE_TRIANGLE,
            lines ? GX2_POLYGON_MODE_LINE : GX2_POLYGON_MODE_TRIANGLE, offsets, offsets, offsets);
        if (offsets) GX2SetPolygonOffset(0.25f, 2.0f, -0.125f, -3.0f, 0);
        if (stencils) GX2SetDepthStencilControl(FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS, TRUE, TRUE, GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_REPLACE, GX2_STENCIL_FUNCTION_KEEP,
            GX2_STENCIL_FUNCTION_KEEP, GX2_COMPARE_FUNC_NEVER, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP);
        if (stencils) GX2SetStencilMask(0xFF, 0xFF, 0x77, 0xFF, 0xFF, 0x11);
        draw(GX2_PRIMITIVE_MODE_RECTS);
        GX2SetPolygonControl(GX2_FRONT_FACE_CCW, FALSE, FALSE, FALSE, GX2_POLYGON_MODE_TRIANGLE, GX2_POLYGON_MODE_TRIANGLE, FALSE, FALSE, FALSE);
        GX2SetCullOnlyControl(GX2_FRONT_FACE_CCW, FALSE, FALSE);
        target.save(name);
        restart();
        if (offsets || stencils) give(depth.surface.image);
    }
}

static const GeometryShaders &askingShaders(bool tessellated) {
    // Gives a point for each primitive with what it got: its first two registers, then 8 words of each of up to 6 vertices
    static GeometryShaders shaders[2];
    GeometryShaders &s = shaders[tessellated];
    if (s.shader.size) return s;
    Code vertex, geometry, copy;
    if (!tessellated) vertex.callFetch();
    vertex.toRing(0, tessellated ? 0 : 1);
    vertex.toRing(4, tessellated ? 1 : 2);
    vertex.control(0);
    for (int k = 0; k < 6; k++) for (int i = 0; i < 2; i++) geometry.fromRing(2 + k * 2 + i, givenIn[k][0], givenIn[k][1], i * 16);
    for (int i = 0; i < 14; i++) geometry.toRing(i * 4, i);
    geometry.emit();
    geometry.cut();
    for (int i = 0; i < 14; i++) copy.fromRing(1 + i, 0, 0, i * 16);
    for (int i = 0; i < 14; i++) copy.stream(0, i * 4, 1 + i);
    for (int k = 0; k < 4; k++) copy.op(I_MOV, 15, k, k == 3 ? ONE : ZERO);
    copy.give(1, Code::POSITION, 15, true);
    copy.give(2, 0, 15, true);
    s = describeGeometry(vertex, 8, geometry, 0, 1, copy, 1, 56);
    s.shader.hasStreamOut = TRUE;
    s.shader.streamOutStride[0] = 224;
    s.shader.regs.vgt_strmout_buffer_en = 1;
    return s;
}

static void checkGiven(bool tessellated) {
    // What geometry shaders get for quads, strips of them, rectangles, loops of lines, and what's split
    for (int n = 0; n < (tessellated ? 24 : 12); n++) {
        const std::string name = std::string("rest-given-") + (tessellated ? "split-" : "") + std::to_string(n);
        if (!attempt(name)) continue;
        seed = 0x9E575001 + n;
        Target target(64, 64, RGBA32F);
        Stream buffer(0x10000, 224);
        begin(target);
        bind(valueGroup);
        GX2SetRasterizerClipControlHalfZ(FALSE, FALSE, TRUE);
        GX2SetStreamOutEnable(TRUE);
        GX2SetStreamOutBuffer(0, &buffer.info);
        GX2SetStreamOutContext(0, &buffer.info, 1);
        {
            Rings rings(askingShaders(tessellated));
            if (!tessellated) {
                static const GX2PrimitiveMode modes[] = { GX2_PRIMITIVE_MODE_QUADS, GX2_PRIMITIVE_MODE_QUAD_STRIP, GX2_PRIMITIVE_MODE_RECTS, GX2_PRIMITIVE_MODE_LINE_LOOP };
                // Also a part of the last one, instances, and indices that some vertices share
                someVertices(target, 14 - n / 4);
                if (n < 4) draw(modes[n]);
                else if (n < 8) {
                    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, vertices, MAX_VERTICES * sizeof(Corner));
                    GX2SetAttribBuffer(0, MAX_VERTICES * sizeof(Corner), sizeof(Corner), vertices);
                    DCFlushRange(vertices, vertexCount * sizeof(Corner));
                    GX2DrawEx(modes[n % 4], vertexCount, 0, 2);
                }
                else {
                    std::vector<uint32_t> index;
                    for (int i = 0; i < 13; i++) index.push_back(rnd(8));
                    drawIndexed(modes[n % 4], index, GX2_INDEX_TYPE_U16);
                }
            }
            else {
                static const int kinds[3] = { 0x82, 0x84, 0x93 };
                const int kind = n % 3, set = n % 12, mode = set < 6 ? set / 3 : 2, patches = n < 12 ? 1 : 2, count = mode == 2 && !kind ? 1 : kind + 2;
                const std::vector<uint32_t> levels = sideLevels(set < 9 ? 1 : 10, kind, patches);
                static uint32_t *list = (uint32_t*)memalign(0x40, 0x40);
                for (int i = 0; i < count * patches; i++) list[i] = mode == 2 ? levels[i % levels.size()] : 100 + i;
                DCFlushRange(list, 0x40);
                GX2SetTessellation(GX2TessellationMode(mode), GX2PrimitiveMode(kinds[kind]), GX2_INDEX_TYPE_U32);
                GX2SetMinTessellationLevel(1);
                GX2SetMaxTessellationLevel(mode == 2 ? 14 : 2.5f);
                GX2DrawIndexedEx(GX2PrimitiveMode(kinds[kind]), count * patches, GX2_INDEX_TYPE_U32, list, 0, n > 17 ? 2 : 1);
            }
            waitGpu();
            GX2SaveStreamOutContext(0, &buffer.info);
            GX2SetStreamOutEnable(FALSE);
            uniformMode();
            waitGpu();
        }
        GX2SetRasterizerClipControlHalfZ(TRUE, FALSE, TRUE);
        // Without what nothing sets: registers of more vertices than there are, and those that aren't used with this
        GX2Invalidate(GX2_INVALIDATE_MODE_STREAM_OUT_BUFFER, buffer.info.data, buffer.info.size);
        waitGpu();
        DCInvalidateRange(buffer.info.data, buffer.info.size);
        const int kind = tessellated ? n % 3 : n % 4 == 3 ? 0 : 1, mode = n % 12 < 6 ? n % 12 / 3 : 2, corners = kind ? 3 : 2;
        uint32_t *words = (uint32_t*)buffer.info.data, *end = words + (buffer.info.size / 224) * 56;
        for (; words < end; words += 56) for (int i = 0; i < 56; i++) {
            const int vertex = i / 8 - 1, at = i & 7;
            bool given = vertex < 0 ? at < 3 || (at == 3 && kind) : vertex < corners;
            // What's split has its numbers in a second register: three of them, or one or two with a level for each side
            if (given && tessellated && vertex >= 0 && at > 3) given = kind && at < (mode < 2 ? 7 : kind == 1 ? 6 : 5);
            if (!given && words[i] != Stream::FILL) words[i] = 0;
        }
        DCFlushRange(buffer.info.data, buffer.info.size);
        buffer.save(name);
        restart();
    }
}

// As Cemu's source has it, with what it doesn't know in the order that GX2VertexShader has. GUESS
struct ComputeShader {
    uint32_t registers[12], size;
    void *program;
    uint32_t blockCount;
    void *blocks;
    uint32_t uniformCount;
    void *uniforms;
    uint32_t initialCount;
    void *initial;
    uint32_t loopVarCount;
    GX2LoopVar *loopVars;
    uint32_t samplerCount;
    void *samplers;
    uint32_t group[3], special, more;
    GX2RBuffer buffer;
};
static const uint32_t EXPORTS = 0x10000;
static const GX2InvalidateMode EXPORTED = GX2InvalidateMode(GX2_INVALIDATE_MODE_STREAM_OUT_BUFFER | GX2_INVALIDATE_MODE_COLOR_BUFFER | GX2_INVALIDATE_MODE_EXPORT_BUFFER);

static void exports(Code &code, int kind, int elements, int from, int index, int base = 0, int mask = 15, int burst = 0) {
    // A write of a register, or some after it: to a place, or to one by another register
    code.flow.push_back({ { uint32_t(base) | uint32_t(kind) << 13 | uint32_t(from) << 15 | uint32_t(index) << 23 | uint32_t(elements) << 30,
        0xFFF | uint32_t(mask) << 12 | uint32_t(burst) << 17 | 0x3Au << 23 | 1u << 31 }, -1 });
}

static uint8_t *exportMemory() {
    static uint8_t *memory = (uint8_t*)plainMemory(EXPORTS);
    memset(memory, 0xA5, EXPORTS);
    DCFlushRange(memory, EXPORTS);
    return memory;
}

#ifndef GUEST_GPU
static bool exportTo(uint8_t *memory) {
    // Only when its commands have the memory's place, so nothing's written to any other
    alignas(0x40) static uint32_t list[0x100];
    memset(list, 0, sizeof(list));
    DCFlushRange(list, sizeof(list));
    GX2BeginDisplayListEx(list, sizeof(list), TRUE);
    GX2SetShaderExportBuffer(memory, EXPORTS);
    const uint32_t size = GX2EndDisplayList(list);
    GX2SetContextState(state);
    uint32_t place = (uint32_t)OSEffectiveToPhysical(uint32_t(memory)) >> 8;
    for (uint32_t i = 0; i + 1 < size / 4; i++) if (list[i] == 0x404 && list[i + 1] == place) return true;
    return false;
}
#endif

static void checkExports() {
    // Words that vertices write to a buffer that they share, each to its own: parts of registers, one or more, near or far from each other
    for (int n = 0; n < 24; n++) {
        const std::string name = "rest-export-" + std::to_string(n);
        if (!attempt(name)) continue;
        uint8_t *memory = exportMemory();
#ifndef GUEST_GPU
        if (!exportTo(memory)) { record(name, "", 0); continue; }
#endif
        seed = 0x9E5A0001 + CHECK_SEEDS + n;
        Code vertex;
        const int count = n % 3 ? 24 : 300, burst = rnd(4), elements = rnd(4), base = rnd(3) ? rnd(200) : 0;
        vertex.op(I_MULLO, 2, 0, R(0, 0), literal(17u + rnd(9)));
        for (int k = 0; k < 16; k++) vertex.op(I_ADD_INT, 3 + k / 4, k % 4, R(0, 0), literal((k + 1) * 0x10000u + rnd(256) * 0x1000000u));
        for (int i = 0; i <= n / 12; i++) exports(vertex, 1, i ? int(rnd(4)) : elements, 3 + (i ? int(rnd(4)) : 0), 2, base + i * 5, 1 + rnd(15), i ? 0 : burst);
        for (int k = 0; k < 4; k++) vertex.op(I_MOV, 7, k, k == 3 ? ONE : ZERO);
        vertex.give(1, Code::POSITION, 7, true);
        vertex.give(2, 0, 7, true);
        GX2VertexShader writes = describeVertex(vertex, 1);
        Target target(16, 16, RGBA32F);
        begin(target);
        bind(valueGroup);
        GX2SetVertexShader(&writes);
        GX2SetShaderExportBuffer(memory, EXPORTS);
        someVertices(target, count);
        draw(GX2_PRIMITIVE_MODE_POINTS);
        GX2Invalidate(EXPORTED, memory, EXPORTS);
        saveMemory(name, memory, 0x9000);
        restart();
    }
}

static bool startExports(const std::string &name, uint8_t *memory) {
#ifndef GUEST_GPU
    if (!exportTo(memory)) { record(name, "", 0); return false; }
#endif
    return true;
}

static void checkPixelExports() {
    static uint8_t *count = (uint8_t*)plainMemory(0x100);
    // Pixels that write to a place of their own, with some killed before or after it, in several triangles and with parts left out, then
    // with samples, and with depths and stencils that some pass, then with pixels that are dropped as well, and last
    // with ones that give their depth
    for (int n = 0; n < 112; n++) {
        const std::string name = "rest-export-pixels-" + std::to_string(n);
        if (!attempt(name)) continue;
        uint8_t *memory = exportMemory();
        if (!startExports(name, memory)) continue;
        seed = 0x9E5B0001 + CHECK_SEEDS + n;
        Code code;
        for (int k = 0; k < 2; k++) code.op(I_FLT_TO_INT, 1, k, R(0, k)).op(I_AND, 1, k, R(1, k), literal(63u));
        code.op(I_LSHL, 2, 0, R(1, 1), literal(6u)).op(I_ADD_INT, 2, 0, R(2, 0), R(1, 0)).op(I_LSHL, 2, 0, R(2, 0), literal(1u));
        for (int k = 0; k < 4; k++) code.op(I_MOV, 3, k, k < 2 ? R(1, k) : ONE);
        const bool deep = n > 23;
        const bool gives = n > 79; // In fours: nothing else, alpha to mask, killed untold twice, told twice, the alpha test, and with kills untold
        const int kills = !deep ? n % 4 : (n > 39 && n < 64) || (n > 87 && n < 104) || n > 107 ? 1 + n % 3 : 0; // None, before, after or both
        for (int part = 1; part < 3; part++) {
            if (kills & part) {
                code.op(I_MULLO, 4, 0, R(1, 0), literal(rnd(256) | 1)).op(I_MULLO, 4, 1, R(1, 1), literal(rnd(256) | 1));
                code.op(I_ADD_INT, 4, 0, R(4, 0), R(4, 1)).op(I_LSHR, 4, 0, R(4, 0), literal(2u)).op(I_AND, 4, 0, R(4, 0), literal(7u));
                code.op(AnyProgram::KILL_GT, 4, 1, R(4, 0), literal(2u + rnd(4))).change(1 << 4);
            }
            if (part == 1) exports(code, 1, 1, 3, 2, 0, 3);
        }
        if (n > 63) code.op(I_MOV, 3, 3, literal(rnd(256) / 255.0f)); // For the alpha test and samples
        if (gives) {
            code.op(I_MULLO, 5, 0, R(1, 0), literal(rnd(256) | 1)).op(I_MULLO, 5, 1, R(1, 1), literal(rnd(256) | 1)).op(I_ADD_INT, 5, 0, R(5, 0), R(5, 1));
            code.op(I_LSHR, 5, 0, R(5, 0), literal(2u)).op(I_AND, 5, 0, R(5, 0), literal(63u)).op(I_UINT_TO_FLT, 5, 0, R(5, 0)).op(I_MUL_IEEE, 5, 0, R(5, 0), literal(1 / 64.0f));
        }
        code.give(0, 0, 3, !gives);
        if (gives) code.give(0, 61, 5, true, 0xFF8);
        GX2PixelShader shader = describePixel(code, 1, 1);
        if (gives) {
            shader.regs.sq_pgm_exports_ps |= 1;
            shader.regs.db_shader_control |= 1;
        }
        if (kills && ((n > 51 && n < 64) || (n > 95 && n < 104))) shader.regs.db_shader_control |= 0x40; // As compilers do it
        const bool samples = n > 17 && n < 24;
        const bool alphas = (n > 63 && n < 72) || n > 103, masks = (n > 71 && n < 80) || (n > 83 && n < 88);
        Target target(64, 64, RGBA32F, samples ? GX2_AA_MODE4X : GX2_AA_MODE1X, samples);
        GX2DepthBuffer depth;
        if (deep) {
            makeDepthOf(depth, DEPTHS[1].format, 64, 64, GX2_AA_MODE1X);
            GX2ClearDepthStencilEx(&depth, 0.5f, 0x55, GX2ClearFlags(3));
        }
        begin(target);
        clear(target);
        begin(target);
        bind(valueGroup);
        GX2SetPixelShader(&shader);
        GX2SetShaderExportBuffer(memory, EXPORTS);
        if (deep) {
            GX2SetDepthBuffer(&depth);
            const bool stencil = n % 8 > 3;
            auto does = [] { return GX2StencilFunction(rnd(8)); };
            const GX2StencilFunction fail = does(), zFail = does(), pass = does();
            GX2SetDepthStencilControl(!stencil || rnd(2), rnd(2), n & 1 ? GX2_COMPARE_FUNC_LESS : GX2_COMPARE_FUNC_GREATER, stencil, FALSE,
                rnd(2) ? GX2_COMPARE_FUNC_EQUAL : GX2_COMPARE_FUNC_LEQUAL, pass, zFail, fail, GX2_COMPARE_FUNC_ALWAYS, pass, zFail, fail);
            GX2SetStencilMask(0xFF, 0xFF, 0x55, 0xFF, 0xFF, 0x55);
            if (masks) GX2SetAlphaToMask(TRUE, GX2_ALPHA_TO_MASK_MODE_NON_DITHERED);
            if (alphas) GX2SetAlphaTest(TRUE, n & 1 ? GX2_COMPARE_FUNC_GREATER : GX2_COMPARE_FUNC_LESS, 0.5f);
        }
        if ((n == 16 || n == 17 || n == 19)) GX2SetAlphaTest(TRUE, n & 1 ? GX2_COMPARE_FUNC_NEVER : GX2_COMPARE_FUNC_LESS, 0.5f);
        if (samples && n > 20) GX2SetAAMask(1 << rnd(4) | 1 << rnd(4), rnd(16), rnd(16), rnd(16));
        if (n < 24 && n % 5 == 3) GX2SetTargetChannelMasks(GX2ChannelMask(0), GX2ChannelMask(0), GX2ChannelMask(0), GX2ChannelMask(0), GX2ChannelMask(0), GX2ChannelMask(0), GX2ChannelMask(0), GX2ChannelMask(0));
        if (n < 24 && n % 5 == 4) GX2SetScissor(rnd(20), rnd(20), 9 + rnd(30), 9 + rnd(30));
        for (int i = 0; i < (deep ? 1 + n % 8 : 1 + n / 2); i++) for (int k = 0; k < 3; k++) {
            const float x = rnd(257) / 4.0f, y = rnd(257) / 4.0f;
            add(place(target, x, y, x, y, 0, 1, 1, deep ? rnd(513) / 256.0f - 1 : 0)); // Around the depth that's there
        }
        const bool counts = n > 39;
        if (counts) { memset(count, 0xA5, 0x100); DCFlushRange(count, 0x100); GX2QueryBegin(0, count); }
        draw();
        if (counts) GX2QueryEnd(0, count);
        GX2Invalidate(EXPORTED, memory, EXPORTS);
        saveMemory(name, memory, 0x8000);
        if (counts) {
            uint64_t result = 0;
            Words words;
            words.add(GX2QueryGetOcclusionResult(count, &result));
            words.all(uint32_t(result >> 32), uint32_t(result));
            words.save(name + "-count");
        }
        if (samples) GX2SetAAMask(0xFF, 0xFF, 0xFF, 0xFF); // The state that's put back has what was set last
        if (masks) GX2SetAlphaToMask(FALSE, GX2_ALPHA_TO_MASK_MODE_NON_DITHERED);
        GX2SetContextState(state);
        if (deep) { target.save(name + "-drawn"); give(depth.surface.image); }
        restart();
    }
}

static void checkComputed(uint32_t seeds) {
    // Programs that write what they make of their number: plain ones, with branches, loops and a uniform block or a texture, for groups
    // of any size and as many as they like
    static uint32_t *size = (uint32_t*)memalign(0x40, 0x40);
    static uint32_t block[64] __attribute__((aligned(256)));
    static ComputeShader shader;
    Image image(32, 32, RGBA8);
    seed = 0x9E5C0001;
    anyTexels(image, 0, false);
    for (uint32_t &v : block) v = __builtin_bswap32(rnd(1 << 24));
    DCFlushRange(block, sizeof(block));
    GX2Invalidate(GX2InvalidateMode(GX2_INVALIDATE_MODE_CPU | GX2_INVALIDATE_MODE_UNIFORM_BLOCK), block, sizeof(block));
    const GX2Sampler sampler = samplerOf(GX2_TEX_CLAMP_MODE_WRAP, GX2_TEX_CLAMP_MODE_WRAP, GX2_TEX_CLAMP_MODE_WRAP, false);
    for (int n = 0; n < 24; n++) {
        const std::string name = "rest-compute-" + std::to_string(n);
        if (!attempt(name)) continue;
        uint8_t *memory = exportMemory();
        if (!startExports(name, memory)) continue;
        seed = 0x9E5C1001 + seeds + n;
        Code code;
        AnyProgram any(code, false);
        code.op(I_AND, 1, 0, R(0, 0), literal(63u)).op(I_LSHR, 1, 1, R(0, 0), literal(6u)).op(I_LSHL, 2, 0, R(0, 0), literal(2u));
        any.start(R(1, 0), R(1, 1));
        if (n % 4 == 1) any.branch();
        if (n % 4 == 2) any.loop();
        if (n % 8 == 3) {
            code.lock(3, 0);
            for (int k = 0; k < 4; k++) code.op(I_ADD_INT, AnyProgram::NUMBERS + k, k, R(AnyProgram::NUMBERS + k, k), locked(rnd(16), rnd(4)));
            code.unlock();
        }
        if (n % 8 == 7) {
            for (int k = 0; k < 2; k++) code.op(I_UINT_TO_FLT, 3, k, R(1, k)).op(I_MUL_IEEE, 3, k, R(3, k), literal(k ? 0.0625f : 0.03125f)).op(I_ADD, 3, k, R(3, k), literal(0.015625f));
            code.texture(FIRST_LEVEL, 3, 5, AnyProgram::NUMBERS, 3);
        }
        any.sum();
        any.finish();
        exports(code, 1, 3, AnyProgram::NUMBERS, 2);
        code.control(0);
        code.finish();
        memset(&shader, 0, sizeof(shader));
        shader.registers[0] = withStack(code.gprs, 12);
        shader.size = code.size;
        shader.program = code.program;
        withLoops(shader);
        for (uint32_t &v : shader.group) v = 1 + rnd(8);
        for (int k = 0; k < 3; k++) size[k] = 1 + rnd(4);
        DCFlushRange(size, 0x40);
        GX2SetShaderModeEx(GX2_SHADER_MODE_COMPUTE_SHADER, 0, 0, 0, 0, 0, 0);
        GX2SetComputeShader(&shader);
        GX2SetComputeUniformBlock(3, sizeof(block), block);
        GX2SetComputeTexture(&image.texture, 3);
        GX2SetComputeSampler(&sampler, 5);
        GX2SetShaderExportBuffer(memory, EXPORTS);
        GX2DispatchCompute(size);
        GX2Invalidate(EXPORTED, memory, EXPORTS);
        saveMemory(name, memory, EXPORTS);
        uniformMode();
        GX2SetContextState(state);
        restart();
    }
}

static void checkRectangleStreams() {
    // Rectangles written to memory, to buffers that are too small too, then what's written after them, and what's saved of where that is
    for (int n = 0; n < 16; n++) {
        const bool ask = n > 7;
        const std::string name = "rest-stream-rects-" + std::to_string(n);
        if (!attempt(name)) continue;
        seed = 0x9E591001 + CHECK_SEEDS + n;
        Code code;
        code.callFetch();
        code.stream(0, 0, 1);
        code.give(1, Code::POSITION, 1, true);
        code.give(2, 0, 2, true);
        GX2VertexShader shader = describeVertex(code, 1);
        shader.hasStreamOut = TRUE;
        shader.regs.vgt_strmout_buffer_en = 1;
        shader.streamOutStride[0] = 16;
        Target target(64, 64, RGBA32F);
        const int count = n < 8 ? 3 + rnd(12) : 9;
        Stream buffer(n % 3 == 2 ? 256 : 4096, 16); // With 256 more after it
        begin(target);
        bind(valueGroup);
        GX2SetVertexShader(&shader);
        GX2SetStreamOutEnable(TRUE);
        GX2SetStreamOutBuffer(0, &buffer.info);
        GX2SetStreamOutContext(0, &buffer.info, 1);
        someVertices(target, count);
        if (ask) {
            draw(GX2_PRIMITIVE_MODE_RECTS);
            if (n & 1) waitGpu();
            if (n > 11) { waitGpu(); GX2SaveStreamOutContext(0, &buffer.info); waitGpu(); GX2SetStreamOutContext(0, &buffer.info, 0); }
            someVertices(target, 6);
            draw(n > 9 ? GX2_PRIMITIVE_MODE_POINTS : GX2_PRIMITIVE_MODE_RECTS);
            waitGpu(); // Or it may save where the draw before ended
            GX2SaveStreamOutContext(0, &buffer.info);
            waitGpu();
            GX2SetStreamOutEnable(FALSE);
            buffer.save(name);
        }
        else {
            draw(GX2_PRIMITIVE_MODE_RECTS);
            GX2SetStreamOutEnable(FALSE);
            GX2Invalidate(GX2_INVALIDATE_MODE_STREAM_OUT_BUFFER, buffer.info.data, buffer.info.size + 0x100);
            saveMemory(name, buffer.info.data, buffer.info.size + 0x100);
        }
        restart();
    }
}

static void checkStates() {
    // What GX2 sets for itself: triangles whose places are in pixels, and the registers of hierarchical stencils and other numbers
    for (int n = 0; n < 8; n++) {
        const std::string name = "rest-special-" + std::to_string(n);
        if (!attempt(name)) continue;
        seed = 0x9E5D0001 + CHECK_SEEDS + n;
        Target target(64, 64, RGBA32F);
        begin(target);
        bind(valueGroup);
        GX2SetSpecialState(0, TRUE);
        for (int i = 0; i < (n < 2 ? 1 : 12); i++) for (int k = 0; k < 3; k++)
            add({ { n < 2 ? (k == 1 ? 50.25f : 3.5f) : rnd(320) / 4.0f - 8, n < 2 ? (k == 2 ? 40.75f : 5) : rnd(320) / 4.0f - 8, rnd(256) / 128.0f - 0.5f, 1 },
                { rnd(256) / 16.0f, rnd(256) / 16.0f, float(i), 1 } });
        draw(n == 1 ? GX2_PRIMITIVE_MODE_RECTS : GX2_PRIMITIVE_MODE_TRIANGLES);
        GX2SetSpecialState(0, FALSE);
        GX2SetRasterizerClipControlHalfZ(TRUE, FALSE, TRUE);
        for (int k = 0; k < 3; k++) add(place(target, k == 1 ? 60 : 50, k == 2 ? 60 : 50, 1, 2, 3, 4)); // And that's over
        draw();
        target.save(name);
        restart();
    }
    if (!attempt("rest-numbers")) return;
    Words words;
    seed = 0x9E5D1001;
    for (int n = 0; n < 16; n++) {
        HiStencil info;
        memset(&info, 0, sizeof(info));
        for (auto &part : info.parts) { part.function = rnd(8); part.first = rnd(256); part.second = rnd(256); part.enabled = rnd(2); }
        GX2InitHiStencilInfoRegs(&info);
        words.reg(info);
    }
    for (uint32_t i = 0; i < 8; i++) words.add(uint32_t(GX2GetMiscParam(i)));
    words.save("rest-numbers");
}
