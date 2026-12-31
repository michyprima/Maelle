// The checks of what the simulator only guessed, and of what GX2 does for itself
// Copyright 2026 michyprima

#pragma once

#include "check_rest.h"

extern "C" { // Not in wut's headers
void GX2RSetGeometryShaderInputRingBuffer(const GX2RBuffer *buffer);
void GX2RSetGeometryShaderOutputRingBuffer(const GX2RBuffer *buffer);
void GX2RSetStreamOutBuffer(uint32_t number, const StreamBuffer *buffer);
}

static void checkCubeEdges() {
    // Blocks on two faces of a cube, as far apart as a level starts at, or by a few of the last bits more or less
    static const int kinds[] = { 0, 3 };
    for (int n = 0; n < 6; n++) {
        const std::string name = "guess-edges-" + std::to_string(n);
        if (!attempt(name)) continue;
        seed = 0x6E550001 + CHECK_SEEDS + n;
        Layers layers(GX2_SURFACE_DIM_TEXTURE_CUBE, 16 << n % 3, 16 << n % 3, 6, 5 + n % 3, kinds[n / 3]);
        layers.any();
        Image places(128, 128, RGBA32F);
        for (uint32_t y = 0; y < 128; y += 2) for (uint32_t x = 0; x < 128; x += 2) {
            const int first = rnd(3), second = (first + 1 + rnd(2)) % 3, other = 3 - first - second;
            const float signs[2] = { rnd(2) ? 1.0f : -1.0f, rnd(2) ? 1.0f : -1.0f }, along = (int(rnd(1 << 10)) - 512) / 1024.0f;
            // Where one of the 64 steps between levels starts, for the sum of both parts, or a few of the last bits from it. Most have a
            // part of more than half a face, whose last bit is the one that counts
            const float sum = ldexpf(1 + rnd(64) / 64.0f - 1 / 256.0f, 1 - int(rnd(4) ? rnd(2) : 2 + rnd(5))), last = 0x1p-22f;
            const float least = std::max(sum - 2, 0.0f), most = std::min(sum, 2.0f);
            float p = least + rnd(1 << 22) * last * (most - least);
            p = floorf(p / last) * last;
            const float q = std::max(sum - p + (int(rnd(7)) - 3) * last, 0.0f);
            for (int i = 0; i < 4; i++) {
                float *v = places.floats(x + (i & 1), y + (i >> 1));
                const bool over = n & 1 ? i >> 1 : i & 1;
                v[first] = signs[0] * (over ? 1 - q : 1);
                v[second] = signs[1] * (over ? 1 : 1 - p);
                v[other] = along;
                v[3] = 0;
            }
        }
        places.done();
        readLayers(name, layers.texture, samplerOf(GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_CLAMP_MODE_CLAMP, false, GX2_TEX_Z_FILTER_MODE_POINT,
            n < 3 ? GX2_TEX_MIP_FILTER_MODE_POINT : GX2_TEX_MIP_FILTER_MODE_LINEAR), places, layerShader(FROM_PIXELS, false, true));
    }
}

static void checkRepeated() {
    // Where geometry shaders find their vertices with indices that come back soon, later or much later
    for (int n = 0; n < 24; n++) {
        const std::string name = "guess-repeated-" + std::to_string(n);
        if (!attempt(name)) continue;
        seed = 0x6E560001 + CHECK_SEEDS + n;
        // The last ones also with two instances
        static const GX2PrimitiveMode modes[] = { GX2_PRIMITIVE_MODE_TRIANGLES, GX2_PRIMITIVE_MODE_LINES, GX2_PRIMITIVE_MODE_POINTS, GX2_PRIMITIVE_MODE_TRIANGLE_STRIP,
            GX2_PRIMITIVE_MODE_QUADS, GX2_PRIMITIVE_MODE_QUAD_STRIP, GX2_PRIMITIVE_MODE_LINE_LOOP, GX2_PRIMITIVE_MODE_LINE_STRIP, GX2_PRIMITIVE_MODE_TRIANGLE_FAN };
        const int kind = n < 12 ? n % 4 : n < 22 ? 4 + n % 5 : n % 4;
        const bool twice = n > 16;
        static const int from[] = { 8, 24, 100 };
        Target target(64, 64, RGBA32F);
        Stream buffer(0x10000, 224);
        begin(target);
        bind(valueGroup);
        GX2SetRasterizerClipControlHalfZ(FALSE, FALSE, TRUE);
        GX2SetStreamOutEnable(TRUE);
        GX2SetStreamOutBuffer(0, &buffer.info);
        GX2SetStreamOutContext(0, &buffer.info, 1);
        {
            Rings rings(askingShaders(false));
            someVertices(target, 100);
            std::vector<uint32_t> index;
            for (int i = 0; i < (twice ? 72 : 180); i++) index.push_back(rnd(n < 12 ? from[n / 4] : 24 + n % 3 * 8));
            drawIndexed(modes[kind], index, n & 1 ? GX2_INDEX_TYPE_U16 : GX2_INDEX_TYPE_U32, 0, PLAIN, twice ? 2 : 1);
            waitGpu();
            GX2SaveStreamOutContext(0, &buffer.info);
            GX2SetStreamOutEnable(FALSE);
            uniformMode();
            waitGpu();
        }
        GX2SetRasterizerClipControlHalfZ(TRUE, FALSE, TRUE);
        GX2Invalidate(GX2_INVALIDATE_MODE_STREAM_OUT_BUFFER, buffer.info.data, buffer.info.size);
        waitGpu();
        DCInvalidateRange(buffer.info.data, buffer.info.size);
        // Without the registers of more vertices than there are
        const int corners = kind == 1 || kind == 6 || kind == 7 ? 2 : kind == 2 ? 1 : 3;
        static const uint8_t registers[3] = { 0, 1, 3 };
        uint32_t *words = (uint32_t*)buffer.info.data, *end = words + (buffer.info.size / 224) * 56;
        for (; words < end; words += 56) for (int i = 0; i < 56; i++) {
            bool given = i >= 8 && i / 8 - 1 < corners;
            for (int k = 0; k < corners; k++) given |= i == registers[k];
            if (!given && i != 2 && words[i] != Stream::FILL) words[i] = 0;
        }
        DCFlushRange(buffer.info.data, buffer.info.size);
        buffer.save(name);
        restart();
    }
}

static void checkTwoStreams() {
    // What's split written to two buffers, one of which gets full first
    static GX2VertexShader shaders[3];
    static const int kinds[3] = { 0x82, 0x84, 0x93 };
    for (int n = 0; n < 18; n++) {
        const std::string name = "guess-two-streams-" + std::to_string(n);
        if (!attempt(name)) continue;
        seed = 0x6E570001 + CHECK_SEEDS + n;
        const int kind = n % 3, corners = kind ? 3 : 2;
        GX2VertexShader &s = shaders[kind];
        if (!s.size) {
            Code code;
            code.stream(0, 0, 0, 3); // Only where it is in the patch
            code.stream(1, 0, 0, 3);
            code.op(I_MULADD, 4, 0, R(0, 0), literal(0.9f), literal(-0.5f)).op(I_MULADD, 4, 1, R(0, 1), literal(0.9f), literal(-0.5f)).op(I_MOV, 4, 2, ZERO).op(I_MOV, 4, 3, ONE);
            code.give(1, Code::POSITION, 4, true);
            code.give(2, 0, 4, true);
            s = describeVertex(code, 1);
            s.hasStreamOut = TRUE;
            s.regs.vgt_strmout_buffer_en = 3;
            s.streamOutStride[0] = 8;
            s.streamOutStride[1] = 8;
        }
        const uint32_t each = 8 * corners;
        const int most = 3 + rnd(12), other = rnd(2) ? most + 1 + rnd(4) : 64;
        Target target(16, 16, RGBA32F);
        Stream first(each * (n & 1 ? most : other), 8), second(each * (n & 1 ? other : most), 8);
        begin(target);
        bind(valueGroup);
        GX2SetVertexShader(&s);
        GX2SetRasterizerClipControlHalfZ(FALSE, FALSE, TRUE);
        GX2SetStreamOutEnable(TRUE);
        GX2SetStreamOutBuffer(0, &first.info);
        GX2SetStreamOutBuffer(1, &second.info);
        GX2SetStreamOutContext(0, &first.info, 1);
        GX2SetStreamOutContext(1, &second.info, 1);
        static uint32_t *list = (uint32_t*)memalign(0x40, 0x40);
        for (int i = 0; i < 4; i++) list[i] = 100 + i;
        DCFlushRange(list, 0x40);
        GX2SetTessellation(GX2TessellationMode(n / 3 & 1), GX2PrimitiveMode(kinds[kind]), GX2_INDEX_TYPE_U32);
        GX2SetMinTessellationLevel(1);
        GX2SetMaxTessellationLevel(kind ? 4.5f : 12);
        GX2SetPrimitiveRestartIndex(0xFFFFFFFF);
        GX2DrawIndexedEx(GX2PrimitiveMode(kinds[kind]), kind + 2, GX2_INDEX_TYPE_U32, list, 0, 1);
        waitGpu();
        GX2SaveStreamOutContext(0, &first.info);
        GX2SaveStreamOutContext(1, &second.info);
        waitGpu();
        GX2SetStreamOutEnable(FALSE);
        GX2SetRasterizerClipControlHalfZ(TRUE, FALSE, TRUE);
        first.save(name + "-a");
        second.save(name + "-b");
        restart();
    }
}

static void checkOwnSlices() {
    // Shapes whose corners each want another slice, as points, lines and triangles, and strips of those
    static GeometryShaders shaders[3];
    for (int n = 0; n < 6; n++) {
        const std::string name = "guess-slices-" + std::to_string(n);
        if (!attempt(name)) continue;
        seed = 0x6E580001 + CHECK_SEEDS + n;
        GeometryShaders &s = shaders[n % 3];
        if (!s.shader.size) {
            Code vertex, geometry, copy;
            toGeometry(vertex);
            for (int k = 0; k < 3; k++) {
                geometry.fromRing(2 + k * 2, givenIn[k][0], givenIn[k][1], 0);
                geometry.fromRing(3 + k * 2, givenIn[k][0], givenIn[k][1], 16);
            }
            for (int turn = 0; turn < 2; turn++) for (int k = 0; k < 3; k++) {
                // Then the same turned around, in a strip of its own or going on
                const int from = 2 + (turn ? 2 - k : k) * 2, to = 10 + turn * 3 + k;
                geometry.op(I_FLT_TO_INT, to, 2, R(from + 1, 2)).op(I_MOV, to, 0, ZERO).op(I_MOV, to, 1, ZERO).op(I_MOV, to, 3, ZERO);
            }
            for (int turn = 0, at = 0; turn < 2; turn++) {
                for (int k = 0; k < 3; k++, at += 12) {
                    const int from = 2 + (turn ? 2 - k : k) * 2;
                    geometry.toRing(at, from);
                    geometry.toRing(at + 4, from + 1);
                    geometry.toRing(at + 8, 10 + turn * 3 + k);
                    geometry.emit();
                }
                if (turn) geometry.cut();
            }
            for (int i = 0; i < 3; i++) copy.fromRing(1 + i, 0, 0, i * 16);
            copy.give(1, Code::POSITION, 1, false);
            copy.give(1, 61, 3, true);
            copy.give(2, 0, 2, true);
            s = describeGeometry(vertex, 8, geometry, n % 3, 6, copy, 1, 12, miscOutputs(false, true));
        }
        Layers layers(GX2_SURFACE_DIM_TEXTURE_2D_ARRAY, 64, 64, 4, 1, 8);
        GX2ColorBuffer buffer = {};
        buffer.surface = layers.texture.surface;
        buffer.surface.use = GX2SurfaceUse(GX2_SURFACE_USE_TEXTURE | GX2_SURFACE_USE_COLOR_BUFFER);
        buffer.viewNumSlices = 4;
        GX2InitColorBufferRegs(&buffer);
        GX2ClearColor(&buffer, -1, -1, -1, -1);
        Target target(64, 64, RGBA32F);
        begin(target);
        GX2SetColorBuffer(&buffer, GX2_RENDER_TARGET_0);
        bind(valueGroup);
        {
            Rings rings(s);
            for (int i = 0; i < (n < 3 ? 6 : 24); i++) add(place(target, rnd(256) / 4.0f, rnd(256) / 4.0f, i, rnd(256) / 256.0f, rnd(4), rnd(256) / 256.0f));
            draw(GX2_PRIMITIVE_MODE_TRIANGLES);
            uniformMode();
            GX2Invalidate(GX2InvalidateMode(GX2_INVALIDATE_MODE_COLOR_BUFFER | GX2_INVALIDATE_MODE_TEXTURE), nullptr, 0xFFFFFFFF);
            waitGpu();
        }
        for (int slice = 0; slice < 4; slice++) {
            GX2CopySurface(&layers.texture.surface, 0, slice, &target.buffer.surface, 0, 0);
            GX2SetContextState(state);
            target.save(name + "-" + std::to_string(slice));
        }
        restart();
    }
}

static void checkInnerNumbers() {
    // Relative registers in loops of the kinds without a number, in one that has one or not, and for the last ones after them too
    for (int n = 0; n < 12; n++) {
        const std::string name = "guess-numbers-" + std::to_string(n);
        if (!attempt(name)) continue;
        seed = 0x6E590001 + CHECK_SEEDS + n;
        static const int kinds[3] = { 4, 6, 7 };
        const int outer = kinds[n / 3 % 3], inner = kinds[n % 3];
        // All that any of them could start with or add is in the array
        static GX2LoopVar constants[2];
        constants[0] = { 3, 2 | (1 + rnd(2)) << 12 | 1 << 24 };
        constants[1] = { 7, 2 | rnd(3) << 12 | 1 << 24 };
        Code code;
        AnyProgram any(code, false);
        for (int k = 0; k < 2; k++) code.op(I_FLT_TO_INT, 1, k, R(0, k));
        any.start(R(1, 0), R(1, 1));
        auto byNumber = [&] {
            code.op(I_MOV, AnyProgram::ARRAY, rnd(4), any.number());
            code.change(1 << 28);
            code.clauses.back()[code.lastAt] |= 4 << 26;
            for (int i = 0; i < 2; i++) any.sum();
        };
        auto loop = [&](int which, int kind, auto body) {
            code.op(I_MOV, AnyProgram::COUNTERS, which, ZERO);
            const int start = code.branch(kind);
            code.flow[start].words[1] |= constants[which].offset << 3;
            any.loops.push_back({ {}, 0 });
            any.leaveWhen(2, false, R(AnyProgram::COUNTERS, which), literal(2u), Code::BREAK);
            code.op(I_ADD_INT, AnyProgram::COUNTERS, which, R(AnyProgram::COUNTERS, which), literal(1u));
            body();
            const int last = code.branch(Code::LOOP_END, 0, start + 1);
            code.flow[last].words[1] |= constants[which].offset << 3;
            code.flow[start].to = last + 1;
            for (int from : any.loops.back().leaves) code.flow[from].to = last;
            any.loops.pop_back();
        };
        loop(0, outer, [&] { byNumber(); loop(1, inner, byNumber); byNumber(); });
        if (n > 8) byNumber();
        any.finish();
        drawNumbers(code, name, constants, 2);
    }
}

static void checkSettings() {
    // Whether GX2R's functions make the same commands as the ones they're for
    if (attempt("guess-same")) {
        static uint32_t *lists[2] = { (uint32_t*)memalign(0x40, 0x400), (uint32_t*)memalign(0x40, 0x400) };
        static uint8_t *memory = (uint8_t*)plainMemory(0x4000);
        GX2RBuffer buffer = {};
        buffer.flags = GX2RResourceFlags(GX2R_RESOURCE_BIND_VERTEX_BUFFER | GX2R_RESOURCE_USAGE_CPU_READ | GX2R_RESOURCE_USAGE_CPU_WRITE | GX2R_RESOURCE_USAGE_GPU_READ | GX2R_RESOURCE_USAGE_GPU_WRITE);
        buffer.elemSize = 16;
        buffer.elemCount = 0x100;
        buffer.buffer = memory;
        StreamBuffer stream = { 0x1000, memory, 16, buffer, nullptr };
        const std::function<void()> calls[][2] = {
            { [&] { GX2RSetStreamOutBuffer(1, &stream); }, [&] { GX2SetStreamOutBuffer(1, &stream); } },
            { [&] { GX2RSetGeometryShaderInputRingBuffer(&buffer); }, [&] { GX2SetGeometryShaderInputRingBuffer(memory, 0x1000); } },
            { [&] { GX2RSetGeometryShaderOutputRingBuffer(&buffer); }, [&] { GX2SetGeometryShaderOutputRingBuffer(memory, 0x1000); } } };
        Words words;
        for (auto &both : calls) {
            uint32_t sizes[2];
            for (int k = 0; k < 2; k++) {
                memset(lists[k], 0, 0x400);
                DCFlushRange(lists[k], 0x400);
                GX2BeginDisplayListEx(lists[k], 0x400, TRUE);
                both[k]();
                sizes[k] = GX2EndDisplayList(lists[k]);
            }
#ifdef GUEST_GPU
            words.all(sizes[0] == sizes[1], true); // Every command it keeps in a list has a number of its own
#else
            words.all(sizes[0] == sizes[1], !memcmp(lists[0], lists[1], sizes[0]));
#endif
        }
        words.save("guess-same");
        GX2SetContextState(state);
    }
    // The registers of depth buffers with slices, by which of them are seen
    if (attempt("guess-depth-slices")) {
        Words words;
        seed = 0x6E5A0001;
        for (const DepthFormat &f : DEPTHS) for (int i = 0; i < 16; i++) {
            GX2DepthBuffer depth = {};
            depth.surface = describe(16 + rnd(500), 16 + rnd(500), GX2SurfaceFormat(f.format), GX2_SURFACE_USE_DEPTH_BUFFER, GX2_TILE_MODE_DEFAULT);
            depth.surface.dim = GX2_SURFACE_DIM_TEXTURE_2D_ARRAY;
            depth.surface.depth = 1 + rnd(9);
            GX2CalcSurfaceSizeAndAlignment(&depth.surface);
            depth.viewFirstSlice = rnd(depth.surface.depth);
            depth.viewNumSlices = 1 + rnd(depth.surface.depth - depth.viewFirstSlice);
            GX2InitDepthBufferRegs(&depth);
            for (uint32_t v : depth.regs) words.add(v);
        }
        words.save("guess-depth-slices");
    }
}

static void askAddresses() {
    // Which register a relative one is, by any number: each has its own, and what's asked is 54 and the number, for whole numbers,
    // then floats. Then the same of all 256 uniform registers, from the first and from the last one
    static uint32_t numbers[1024] __attribute__((aligned(32)));
    for (int i = 0; i < 1024; i++) numbers[i] = i / 4;
    for (int n = 0; n < 10; n++) {
        const std::string name = "guess-address-" + std::to_string(n);
        if (!attempt(name)) continue;
        Code code;
        for (int k = 0; k < 2; k++) code.op(I_FLT_TO_INT, 1, k, R(0, k));
        code.op(I_LSHL, 2, 0, R(1, 1), literal(6u)).op(I_ADD_INT, 2, 0, R(2, 0), R(1, 0)).op(I_SUB_INT, 2, 0, R(2, 0), literal(2048u));
        for (int i = 3; i < 112; i++) code.op(I_MOV, i, 0, literal(uint32_t(i))); // All there are, or what others left would be seen
        // By ones, by 61 and by very large steps
        if (n < 6 && n % 3) code.op(I_MULLO, 2, 0, R(2, 0), literal(n % 3 == 1 ? 61u : 0x00123457u));
        const bool floats = n > 2 && n != 6 && n != 7;
        if (floats) code.op(I_INT_TO_FLT, 2, 0, R(2, 0)).op(I_MUL_IEEE, 2, 0, R(2, 0), literal(0.25f));
        code.control(0);
        code.address(R(2, 0));
        if (floats) code.change((0x16 ^ 0x18) << 7); // MOVA_FLOOR instead of MOVA_INT
        Source from = n < 6 ? R(54, 0) : constant(n & 1 ? 255 : 0, 0);
        from.moved = true;
        code.op(I_MOV, 3, 0, from).op(I_MOV, 3, 1, R(2, 0));
        for (int k = 0; k < 2; k++) {
            code.op(I_LSHR, 110, k, R(3, k), literal(16u)).op(I_UINT_TO_FLT, 110, k, R(110, k));
            code.op(I_AND, 111, k, R(3, k), literal(0xFFFFu)).op(I_UINT_TO_FLT, 111, k, R(111, k));
        }
        for (int i = 110; i < 112; i++) for (int k = 2; k < 4; k++) code.op(I_MOV, i, k, ZERO);
        code.give(0, 0, 110, false);
        code.give(0, 1, 111, true);
        GX2PixelShader shader = describePixel(code, 1, 2);
        BitsTarget target(64, 64);
        target.start();
        bind(valueGroup);
        GX2SetPixelShader(&shader);
        GX2SetPixelUniformReg(0, 1024, numbers);
        static const float zero[4] = { 0, 0, 0, 0 }, whole[4] = { 64, 64, 64, 64 };
        rectangle(target.high, 0, 0, 64, 64, zero, whole);
        draw();
        target.save(name);
        restart();
    }
}

static void askKilled() {
    // Which depth pixels are tested with, and leave, when a shader gives depths and drops pixels without telling. Each gives its own, below
    // a half, and the triangles have theirs above that
    for (int n = 0; n < 48; n++) {
        // The last ones are larger, for more tiles that the triangles almost cover
        const int size = n < 24 ? 64 : 128;
        const std::string name = "guess-killed-" + std::to_string(n);
        if (!attempt(name)) continue;
        seed = 0x6E5D0001 + n;
        Code code;
        for (int k = 0; k < 2; k++) code.op(I_FLT_TO_INT, 1, k, R(0, k)).op(I_AND, 1, k, R(1, k), literal(63u));
        code.op(I_LSHL, 2, 0, R(1, 1), literal(6u)).op(I_ADD_INT, 2, 0, R(2, 0), R(1, 0)).op(I_UINT_TO_FLT, 2, 0, R(2, 0));
        auto depths = [&] { code.op(I_ADD, 5, 0, R(2, 0), literal(1.0f)).op(I_MUL_IEEE, 5, 0, R(5, 0), literal(1 / 8192.0f)); };
        const bool before = n & 1; // Whether the depth's there before pixels are dropped
        if (before) depths();
        code.op(I_MULLO, 4, 0, R(1, 0), literal(rnd(256) | 1)).op(I_MULLO, 4, 1, R(1, 1), literal(rnd(256) | 1));
        code.op(I_ADD_INT, 4, 0, R(4, 0), R(4, 1)).op(I_LSHR, 4, 0, R(4, 0), literal(2u)).op(I_AND, 4, 0, R(4, 0), literal(7u));
        code.op(AnyProgram::KILL_GT, 4, 1, R(4, 0), literal(3u)).change(1 << 4);
        if (n & 2) code.control(0);
        if (!before) depths();
        for (int k = 0; k < 4; k++) code.op(I_MOV, 3, k, k < 2 ? R(1, k) : ONE);
        code.give(0, 0, 3, false);
        code.give(0, 61, 5, true, 0xFF8);
        GX2PixelShader shader = describePixel(code, 1, 1);
        shader.regs.sq_pgm_exports_ps |= 1;
        shader.regs.db_shader_control |= 1;
        const GX2AAMode aa = n < 16 || (n > 23 && n < 32) ? GX2_AA_MODE1X : n < 20 || (n > 31 && n < 40) ? GX2_AA_MODE4X : GX2_AA_MODE2X; // With samples, only what depths are left
        Target target(size, size, aa ? RGBA8 : RGBA32F, aa);
        GX2DepthBuffer depth;
        makeDepthOf(depth, GX2_SURFACE_FORMAT_FLOAT_X8_X24, size, size, aa); // Which has its stencils saved as well
        const bool greater = n & 4;
        GX2ClearDepthStencilEx(&depth, greater ? 0.0f : 1.0f, 0x10, GX2ClearFlags(3));
        begin(target);
        clear(target);
        begin(target);
        bind(valueGroup);
        GX2SetPixelShader(&shader);
        GX2SetDepthBuffer(&depth);
        GX2SetDepthStencilControl(TRUE, TRUE, greater ? GX2_COMPARE_FUNC_GREATER : GX2_COMPARE_FUNC_LESS, TRUE, FALSE, GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_INCR_WRAP,
            GX2_STENCIL_FUNCTION_DECR_WRAP, GX2_STENCIL_FUNCTION_KEEP, GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP);
        GX2SetStencilMask(0xFF, 0xFF, 0x10, 0xFF, 0xFF, 0x10);
        for (int i = 0; i < (n > 7 ? 3 : 1); i++) {
            const float z = greater ? 0.6f + i * 0.1f : 0.9f - i * 0.1f;
            for (int k = 0; k < 3; k++) {
                const float x = n < 8 ? (k == 1 ? 64 : 0) * 2 : rnd(size * 4 + 1) / 4.0f, y = n < 8 ? (k == 2 ? 64 : 0) * 2 : rnd(size * 4 + 1) / 4.0f; // All of it first
                add(place(target, x, y, x, y, 0, 1, 1, z + k * 0.02f));
            }
        }
        draw();
        waitGpu();
        GX2SetContextState(state);
        if (!aa) target.save(name);
        saveDepth(name + "-depths", depth);
        restart();
        give(depth.surface.image);
    }
}

static void askSurfaces() {
    // The registers of textures, targets and depth buffers of any kind, each after what they're for
    if (!attempt("guess-registers")) return;
    seed = 0x6E5B0001;
    std::vector<uint32_t> words;
    auto save = [&](const std::string &name) { record(name, words.data(), words.size() * 4); words.clear(); };
    static const uint32_t formats[] = { 0x01, 0x02, 0x05, 0x06, 0x07, 0x08, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x10, 0x11, 0x16, 0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F, 0x20, 0x22, 0x23,
        0x31, 0x32, 0x33, 0x34, 0x35, 0x41A, 0x431, 0x432, 0x433, 0x234, 0x235, 0x101, 0x107, 0x10D, 0x119, 0x11A, 0x11D, 0x122, 0x201, 0x207, 0x20F, 0x219, 0x21A, 0x21F, 0x301, 0x30D, 0x31A,
        0x80E, 0x806, 0x810, 0x816, 0x820, 0x823, 0x811, 0x81C };
    static const uint32_t dims[] = { GX2_SURFACE_DIM_TEXTURE_1D, GX2_SURFACE_DIM_TEXTURE_2D, GX2_SURFACE_DIM_TEXTURE_3D, GX2_SURFACE_DIM_TEXTURE_CUBE, GX2_SURFACE_DIM_TEXTURE_1D_ARRAY,
        GX2_SURFACE_DIM_TEXTURE_2D_ARRAY, GX2_SURFACE_DIM_TEXTURE_2D_MSAA, GX2_SURFACE_DIM_TEXTURE_2D_MSAA_ARRAY };
    for (int targets = 0; targets < 2; targets++) {
        for (int i = 0; i < 1024; i++) {
            GX2Texture texture = {};
            GX2Surface &s = texture.surface;
            const uint32_t dim = dims[i < 512 ? 1 : rnd(targets ? 6 : 8)];
            const bool samples = dim > 5, flat = dim == GX2_SURFACE_DIM_TEXTURE_1D || dim == GX2_SURFACE_DIM_TEXTURE_1D_ARRAY;
            const uint32_t format = formats[i < 256 ? i % std::size(formats) : rnd(std::size(formats))];
            const bool blocks = (format & 0x3F) > 0x30;
            const int most = i & 1 && i < 512 ? 64 : 600;
            s = describe(1 + rnd(most), flat ? 1 : 1 + rnd(most), GX2SurfaceFormat(targets && blocks ? 0x1A : format), targets ? GX2_SURFACE_USE_COLOR_BUFFER : GX2_SURFACE_USE_TEXTURE,
                samples || i % 4 ? GX2_TILE_MODE_DEFAULT : GX2_TILE_MODE_LINEAR_ALIGNED, samples ? GX2AAMode(1 + rnd(2)) : targets && i % 8 == 1 ? GX2AAMode(1 + rnd(2)) : GX2_AA_MODE1X);
            s.dim = GX2SurfaceDim(dim);
            s.depth = dim == GX2_SURFACE_DIM_TEXTURE_CUBE ? 6 : dim == GX2_SURFACE_DIM_TEXTURE_2D || flat ? 1 : 1 + rnd(12);
            s.mipLevels = samples || s.aa || (targets && i < 768) || rnd(2) ? 1 : 1 + rnd(5);
            GX2CalcSurfaceSizeAndAlignment(&s);
            s.image = (void*)uintptr_t(0x20000000 + rnd(1 << 10) * 0x10000);
            if (s.mipLevels > 1) s.mipmaps = (void*)uintptr_t(0x24000000 + rnd(1 << 10) * 0x10000);
            const uint32_t slice = rnd(s.depth), count = 1 + rnd(s.depth - slice);
            for (const uint32_t v : { uint32_t(s.dim), s.width, s.height, s.depth, s.mipLevels, uint32_t(s.format), uint32_t(s.aa), uint32_t(s.use), s.imageSize, uint32_t(uintptr_t(s.image)), s.mipmapSize,
                uint32_t(uintptr_t(s.mipmaps)), uint32_t(s.tileMode), s.swizzle, s.alignment, s.pitch, slice, count }) words.push_back(v);
            if (targets) {
                GX2ColorBuffer buffer = {};
                buffer.surface = s;
                buffer.viewMip = rnd(s.mipLevels);
                words.push_back(buffer.viewMip);
                buffer.viewFirstSlice = slice;
                buffer.viewNumSlices = count;
                GX2InitColorBufferRegs(&buffer);
                for (uint32_t v : buffer.regs) words.push_back(v);
            }
            else {
                texture.viewFirstMip = rnd(s.mipLevels);
                texture.viewNumMips = 1 + rnd(s.mipLevels - texture.viewFirstMip);
                texture.viewFirstSlice = slice;
                texture.viewNumSlices = count;
                texture.compMap = rnd(6) << 24 | rnd(6) << 16 | rnd(6) << 8 | rnd(6);
                GX2InitTextureRegs(&texture);
                words.insert(words.end(), { texture.viewFirstMip, texture.viewNumMips, texture.compMap });
                for (uint32_t v : texture.regs) words.push_back(v);
            }
        }
        save(targets ? "guess-target-registers" : "guess-texture-registers");
    }
    for (const DepthFormat &f : DEPTHS) for (int i = 0; i < 12; i++) {
        // With a hierarchical one, whose size GX2 tells
        GX2DepthBuffer depth = {};
        depth.surface = describe(16 + rnd(600), 16 + rnd(600), GX2SurfaceFormat(f.format), GX2_SURFACE_USE_DEPTH_BUFFER, GX2_TILE_MODE_DEFAULT, GX2AAMode(i % 3));
        GX2CalcSurfaceSizeAndAlignment(&depth.surface);
        depth.viewNumSlices = 1;
        uint32_t size = 0, alignment = 0;
        GX2CalcDepthBufferHiZInfo(&depth, &size, &alignment);
        depth.hiZPtr = (void*)uintptr_t(0x28000000);
        depth.hiZSize = size;
        GX2InitDepthBufferRegs(&depth);
        words.insert(words.end(), { depth.surface.width, depth.surface.height, uint32_t(depth.surface.format), uint32_t(depth.surface.aa), depth.surface.pitch, uint32_t(depth.surface.tileMode), depth.surface.imageSize, size, alignment });
        for (uint32_t v : depth.regs) words.push_back(v);
    }
    save("guess-registers");
}

static int layoutBits(uint32_t format) { // Of the first channel, with floats of 16 bits as one of less, for the formats that are used here
    return format == 0x820 || format == 0x806 || format == 0x810 ? 11 : (format & 0x3F) == 0x05 || (format & 0x3F) == 0x0D || (format & 0x3F) == 0x0E || (format & 0x3F) == 0x0F || (format & 0x3F) > 0x1B || (format & 0x3F) == 0x11 ? 16 : 8;
}

static void specialDraw(const std::string &name, uint32_t number, GX2AAMode aa, int depthFormat, GX2SurfaceFormat format, GX2SurfaceFormat seen, float left, GX2CompareFunction order) {
    // Six triangles as always and two in the state. The colors are saved as another format of the same size, that copies leave as it is
    Target target(64, 64, format, aa, true);
    GX2DepthBuffer depth;
    makeDepthOf(depth, DEPTHS[depthFormat].format, 64, 64, aa);
    // What clears leave in the formats of 24 bits isn't known, so those are drawn over
    const bool drawn = (format & 0x3F) == 0x11;
    if (!drawn) GX2ClearColor(&target.buffer, 0.25f, 0.5f, 0.75f, 1);
    GX2ClearDepthStencilEx(&depth, 0.5f, 0x55, GX2ClearFlags(3));
    GX2SetContextState(state);
    if (drawn) {
        begin(target);
        bind(valueGroup);
        for (int k = 0; k < 3; k++) add(place(target, k == 1 ? 128 : 0, k == 2 ? 128 : 0, 0.25f, 0.5f, 0.75f, 1));
        draw();
        waitGpu();
    }
    auto shapes = [&](int count) {
        for (int i = 0; i < count * 3; i++) add(place(target, rnd(256) / 4.0f, rnd(256) / 4.0f, rnd(256) / 255.0f, rnd(256) / 255.0f, rnd(256) / 255.0f, rnd(256) / 255.0f, 1, rnd(256) / 128.0f - 1));
    };
    begin(target);
    bind(valueGroup);
    GX2SetDepthBuffer(&depth);
    GX2SetDepthStencilControl(TRUE, TRUE, order, TRUE, FALSE, GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_INCR_WRAP, GX2_STENCIL_FUNCTION_DECR_WRAP, GX2_STENCIL_FUNCTION_KEEP,
        GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP);
    shapes(6);
    draw();
    GX2SetClearDepthStencil(&depth, left, 0x33); // What a clear leaves is up to these
    waitGpu();
    GX2SetSpecialState(number, TRUE);
    // One after the other, since copies can get depths from before the last few blocks that were drawn. Those of each sample next to
    // edges always can, so they're rectangles that have whole blocks
    if (number == 6 && aa && layoutBits(format) < 16) for (int i = 0; i < 2; i++) {
        GX2SetDepthStencilControl(TRUE, TRUE, GX2_COMPARE_FUNC_ALWAYS, TRUE, FALSE, GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_INCR_WRAP, GX2_STENCIL_FUNCTION_DECR_WRAP, GX2_STENCIL_FUNCTION_KEEP,
            GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP);
        const float x0 = rnd(16) * 2, y0 = rnd(16) * 2, x1 = 34 + rnd(16) * 2, y1 = 34 + rnd(16) * 2;
        for (int k = 0; k < 3; k++) add(place(target, k ? x1 : x0, k > 1 ? y1 : y0, rnd(256) / 255.0f, rnd(256) / 255.0f, rnd(256) / 255.0f, rnd(256) / 255.0f, 1, rnd(256) / 128.0f - 1));
        draw(GX2_PRIMITIVE_MODE_RECTS);
        waitGpu();
    }
    else for (int i = 0; i < 2; i++) {
        shapes(1);
        draw();
        waitGpu();
    }
    GX2SetSpecialState(number, FALSE);
    GX2SetContextState(state);
    target.buffer.surface.format = seen;
    rows(target, name + "-colors");
    target.buffer.surface.format = format;
    saveDepth(name + "-depths", depth);
    restart();
    // The console can write out clears of these as late as three draws after, over what has their memory by then, so nothing gets it
    target.buffer.surface.image = nullptr;
}

static void askSpecialDraws() {
    // Triangles drawn in the states that GX2 has for its own clears, copies and expansions, with a depth buffer that has something in it.
    // The ones that are likeliest to stop the GPU are last
    static const uint8_t states[14] = { 1, 4, 8, 5, 6, 1, 4, 8, 5, 6, 3, 7 }; // Without samples the last two would have nothing to work on
    for (int n = 0; n < 12; n++) {
        const uint32_t number = states[n];
        const std::string name = "guess-special-" + std::to_string(n);
        if (!attempt(name)) continue;
        seed = 0x6E5C0001 + number;
        specialDraw(name, number, n > 4 ? GX2_AA_MODE4X : GX2_AA_MODE1X, 1, RGBA8, RGBA8, 0.125f, GX2_COMPARE_FUNC_LESS);
    }
    // The one for clears, with every kind of depth buffer
    for (int n = 0; n < 10; n++) {
        const std::string name = "guess-cleared-" + std::to_string(n);
        if (!attempt(name)) continue;
        seed = 0x6E5E0001 + n;
        const float left = (1 + rnd(255)) / 256.0f;
        specialDraw(name, 1, n > 4 ? GX2_AA_MODE4X : GX2_AA_MODE1X, n % 5, RGBA8, RGBA8, left, n & 1 ? GX2_COMPARE_FUNC_GEQUAL : GX2_COMPARE_FUNC_LESS);
    }
    // The two that put depths in the colors, with those of the same size, and with larger ones that show more of what's put there
    static const struct { uint8_t depth; uint16_t format, seen; } copies[] = { { 1, 0x811, 0x80E }, { 1, 0x011, 0x80E }, { 3, 0x80E, 0x80E }, { 0, 0x005, 0x005 }, { 1, 0x80E, 0x80E }, { 1, 0x823, 0x823 }, { 1, 0x81E, 0x81E }, { 1, 0x01F, 0x01F } };
    for (int n = 0; n < 24; n++) {
        const std::string name = "guess-copied-" + std::to_string(n);
        if (!attempt(name)) continue;
        const auto &copy = copies[n < 16 ? n / 2 : 4 + (n - 16) / 4]; // The last ones with samples
        seed = 0x6E5F0001 + n;
        specialDraw(name, 5 + (n & 1), n < 16 ? GX2_AA_MODE1X : n & 2 ? GX2_AA_MODE2X : GX2_AA_MODE4X, copy.depth, GX2SurfaceFormat(copy.format), GX2SurfaceFormat(copy.seen), 0.125f, GX2_COMPARE_FUNC_LESS);
    }
    // In formats that get less of a color's bits, where they're put across a 2x2. Those are seen as whole numbers of the same size
    static const uint16_t formats[16] = { 0x01A, 0x019, 0x820, 0x816, 0x008, 0x00A, 0x00B, 0x001, 0x007, 0x21A, 0x41A, 0x11A, 0x806, 0x810, 0x01B, 0x119 };
    static const uint16_t seen[16] = { 0x01A, 0x01A, 0x01F, 0x01A, 0x007, 0x007, 0x007, 0x001, 0x007, 0x01A, 0x01A, 0x01A, 0x007, 0x01A, 0x01A, 0x01A };
    for (int n = 0; n < 48; n++) {
        const std::string name = "guess-scattered-" + std::to_string(n);
        if (!attempt(name)) continue;
        const bool samples = n > 31;
        const int which = samples ? (n - 32) / 2 % 4 == 3 ? 7 : (n - 32) / 2 % 4 : n / 2;
        seed = 0x6E620001 + n;
        specialDraw(name, 5 + (n & 1), !samples ? GX2_AA_MODE1X : n > 39 ? GX2_AA_MODE2X : GX2_AA_MODE4X, n % 5, GX2SurfaceFormat(formats[which]), GX2SurfaceFormat(samples ? formats[which] : seen[which]), 0.125f, GX2_COMPARE_FUNC_LESS);
    }
}

static void checkPlaces() {
    // Averages of floats of any size, which depend on the order they're added in, and that on how a pixel's samples were drawn before.
    // Many triangles over each other. Some with blending, for only some of the samples or channels, or with the surface expanded halfway,
    // and some with a clear in the middle
    static const uint16_t formats[6] = { 0x820, 0x816, 0x823, 0x806, 0x810, 0x80E };
    for (int n = 0; n < 60; n++) {
        const std::string name = "guess-places-" + std::to_string(n);
        if (!attempt(name)) continue;
        seed = 0x6E660001 + n;
        Target target(128, 128, GX2SurfaceFormat(formats[n % 6]), n / 6 & 1 ? GX2_AA_MODE2X : GX2_AA_MODE4X, true);
        clear(target, 0.25f);
        for (int i = 0; i < 12; i++) {
            if (i == 4 && n % 5 == 0) {
                waitGpu();
                clear(target, -0x1p-20f);
            }
            if (i == 6 && n / 12 == 4) {
                waitGpu();
                GX2ExpandAAColorBuffer(&target.buffer);
            }
            begin(target);
            bind(valueGroup);
            if (n / 12 == 1) {
                GX2SetColorControl(GX2_LOGIC_OP_COPY, 1, FALSE, TRUE);
                GX2SetBlendControl(GX2_RENDER_TARGET_0, GX2_BLEND_MODE_ONE, i & 1 ? GX2_BLEND_MODE_ZERO : GX2_BLEND_MODE_ONE, GX2_BLEND_COMBINE_MODE_ADD, FALSE, GX2_BLEND_MODE_ONE,
                    i & 1 ? GX2_BLEND_MODE_ZERO : GX2_BLEND_MODE_ONE, GX2_BLEND_COMBINE_MODE_ADD);
            }
            if (n / 12 == 2) {
                const uint8_t mask = 1 + rnd(255);
                GX2SetAAMask(mask, mask, mask, mask);
            }
            if (n / 12 == 3) {
                const GX2ChannelMask some = GX2ChannelMask(1 + rnd(15)), none = GX2ChannelMask(0);
                GX2SetTargetChannelMasks(some, none, none, none, none, none, none, none);
            }
            for (int t = 0; t < 12; t++) {
                const int x = int(rnd(640)) - 64, y = int(rnd(640)) - 64;
                float color[4];
                for (float &c : color) c = rnd(4) ? ldexpf(1 + rnd(1024) / 1024.0f, int(rnd(38)) - 24) * (rnd(2) ? 1 : -1) : (int(rnd(9)) - 4) * 0x1p-24f;
                for (int k = 0; k < 3; k++) add(place(target, (x + rnd(256)) / 4.0f, (y + rnd(256)) / 4.0f, color[0], color[1], color[2], color[3]));
            }
            draw();
            waitGpu();
            GX2SetAAMask(0xFF, 0xFF, 0xFF, 0xFF);
        }
        if (n / 12 == 4 && n % 2) GX2ExpandAAColorBuffer(&target.buffer);
        GX2SetContextState(state);
        rows(target, name);
        restart();
    }
}

static void askSamples() {
    // Every sample of copied depths next to the edges of many triangles, as they are in memory, since which one a pixel takes there isn't clear
#ifdef GUEST_GPU
    return; // They stop the simulator
#endif
    for (int n = 0; n < 6; n++) {
        // Each twice, to see if it's always the same
        const std::string name = "guess-info-samples-" + std::to_string(n);
        if (!attempt(name)) continue;
        seed = 0x6E630001 + n / 2 * 2;
        Target target(128, 128, RGBA8, n < 4 ? GX2_AA_MODE4X : GX2_AA_MODE2X, true);
        GX2DepthBuffer depth;
        makeDepthOf(depth, DEPTHS[1].format, 128, 128, n < 4 ? GX2_AA_MODE4X : GX2_AA_MODE2X);
        GX2ClearColor(&target.buffer, 0.25f, 0.5f, 0.75f, 1);
        GX2ClearDepthStencilEx(&depth, 0.5f, 0x55, GX2ClearFlags(3));
        GX2SetContextState(state);
        auto shapes = [&](int count, int most) {
            for (int i = 0; i < count; i++) {
                const int x = rnd(512), y = rnd(512);
                for (int k = 0; k < 3; k++) add(place(target, (x + rnd(most)) / 4.0f, (y + rnd(most)) / 4.0f, rnd(256) / 255.0f, rnd(256) / 255.0f, rnd(256) / 255.0f, rnd(256) / 255.0f, 1, rnd(256) / 128.0f - 1));
            }
        };
        begin(target);
        bind(valueGroup);
        GX2SetDepthBuffer(&depth);
        GX2SetDepthStencilControl(TRUE, TRUE, GX2_COMPARE_FUNC_LESS, TRUE, FALSE, GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_INCR_WRAP, GX2_STENCIL_FUNCTION_DECR_WRAP, GX2_STENCIL_FUNCTION_KEEP,
            GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP);
        shapes(60, 128);
        draw();
        waitGpu();
        GX2SetSpecialState(6, TRUE);
        shapes(40, n & 2 ? 64 : 160);
        draw();
        waitGpu();
        GX2SetSpecialState(6, FALSE);
        GX2ExpandAAColorBuffer(&target.buffer);
        GX2SetContextState(state);
        target.finish();
        record(name, target.buffer.surface.image, target.buffer.surface.imageSize);
        rows(target, name + "-colors");
        restart();
        give(depth.surface.image);
    }
}

// Which pixels run together: whether any that does is in 32 sets of about one of 64. A pop goes on at its address if nothing was active
// before it, and else with the next, which all of them run then. So what runs together gets the same bits
static void markGroups(Code &code, Source id, int to, int channel, int temporary) {
    code.op(I_MOV, to, channel, ZERO);
    for (int i = 0; i < 32; i++) {
        code.closed = true;
        code.op(I_MULLO, temporary, 0, id, literal(rnd(1 << 16) << 16 | rnd(1 << 16) | 1)).op(I_LSHR, temporary, 0, R(temporary, 0), literal(26u));
        code.test(AnyProgram::PRED, R(temporary, 0), literal(0u), Code::PUSH_BEFORE);
        const int pop = code.branch(Code::POP, 1);
        code.op(I_OR, to, channel, R(to, channel), literal(1u << i));
        code.closed = true;
        code.flow[pop].to = code.here();
    }
}

static void drawGroups(Code &code, const std::string &name, int shape, int size, GX2LoopVar *constants = nullptr, bool waits = false) {
    // What a program makes of the places of the pixels that some shapes have. With some 24 groups or more still running a console can send
    // one before it's full, and others each time, so programs that take long are drawn in parts of up to 20 groups with a wait after each
    splitBits(code, 4, 5, 6);
    code.give(0, 0, 5, false);
    code.give(0, 1, 6, true);
    if (shape == 7) code.gprs = 100;
    GX2PixelShader shader = describePixel(code, 1, 2);
    if (constants) withLoops(shader, constants, 1);
    shader.regs.sq_pgm_resources_ps = withStack(shader.regs.sq_pgm_resources_ps, 12);
    BitsTarget target(size, size);
    target.start();
    bind(valueGroup);
    GX2SetPixelShader(&shader);
    const float from[4] = { 0, 0, 0, 0 }, to[4] = { float(size), float(size), float(size), float(size) };
    auto corner = [&](float x, float y) { add(place(target.high, x, y, x, y, 0, 1)); };
    auto next = [&](bool full, GX2PrimitiveMode kind = GX2_PRIMITIVE_MODE_TRIANGLES) {
        if (!waits || !full) return;
        draw(kind);
        waitGpu();
    };
    int blocks = 0;
    if (waits && shape == 0) for (int i = 0; i < 4; i++) { // The quarters
        const float x = i % 2 * size / 2, y = i / 2 * size / 2, half = size / 2;
        corner(x, y); corner(x + half, y); corner(x, y + half);
        corner(x + half, y); corner(x + half, y + half); corner(x, y + half);
        next(true);
    }
    else if (waits && shape == 4) for (int i = 0; i < 4; i++) {
        for (int k = 0; k < 3; k++) corner((i % 2 + (k == 1)) * size / 2, (i / 2 + (k == 2)) * size / 2);
        next(true, GX2_PRIMITIVE_MODE_RECTS);
    }
    else if (waits && shape == 2) for (int i = 0; i < 40; i++) { // Up to 32 pixels, which is up to 10 groups
        const float x = rnd(size * 2) / 4.0f, y = rnd(size * 2) / 4.0f;
        for (int k = 0; k < 3; k++) corner(x + rnd(size * 2) / 4.0f, y + rnd(size * 2) / 4.0f);
        next(i % 2);
    }
    else
    if (shape == 1) for (int k = 0; k < 3; k++) corner(k == 1 ? size * 2 : 0, k == 2 ? size * 2 : 0);
    else if (shape == 2) for (int i = 0; i < 120; i++) corner(rnd(size * 4) / 4.0f, rnd(size * 4) / 4.0f);
    else if (shape == 3) for (int i = 0; i < 128; i++) for (int k = 0; k < 3; k++) {
        const int x = i / 2 % 8 * 8, y = i / 16 * 8;
        corner(x + (i & 1 ? k > 0 : k == 1) * 8, y + (i & 1 ? k == 2 ? 0 : 8 : k == 2) * 8);
        if (k == 2) next(i % 8 == 7); // Every other one is higher than its place
    }
    else if (shape == 4) for (int k = 0; k < 3; k++) corner(k == 1 ? size : 0, k == 2 ? size : 0);
    else if (shape == 8 || shape == 9) for (int i = 0; i < 64; i++) {
        // Rectangles that have all of every 2x2, next to each other or anywhere
        const int wide = shape == 8 ? 8 : 2 + rnd(12) * 2, high = shape == 8 ? 8 : 2 + rnd(12) * 2;
        const int x = shape == 8 ? i % 8 * 8 : rnd((size - wide) / 2 + 1) * 2, y = shape == 8 ? i / 8 * 8 : rnd((size - high) / 2 + 1) * 2;
        for (int k = 0; k < 3; k++) corner(x + (k == 1) * wide, y + (k == 2) * high);
        blocks += wide * high / 4;
        next(blocks > 160 || i == 63, GX2_PRIMITIVE_MODE_RECTS); // The largest has 144
        if (blocks > 160) blocks = 0;
    }
    else if (shape == 5) for (int i = 0; i < 2; i++) {
        // Twice without a wait
        corner(0, 0); corner(i ? size : size / 2, 0); corner(0, i ? size / 2 : size);
        draw();
    }
    else rectangle(target.high, 0, 0, size, size, from, to);
    if (!waits && (shape == 4 || shape > 7)) draw(GX2_PRIMITIVE_MODE_RECTS);
    else if (!waits && shape != 5) draw();
    target.save(name);
    restart();
}

static void askGroups() {
    // Of a rectangle, a triangle, many, small ones, a rectangle by itself, two draws, a larger one and with many registers, all twice
    for (int n = 0; n < 16; n++) {
        const std::string name = "guess-groups-" + std::to_string(n);
        if (!attempt(name)) continue;
        seed = 0x6E670001 + n / 2;
        const int size = n / 2 == 6 ? 128 : 64;
        Code code;
        for (int k = 0; k < 2; k++) code.op(I_FLT_TO_INT, 1, k, R(0, k));
        code.op(I_MULLO, 2, 0, R(1, 1), literal(uint32_t(size))).op(I_ADD_INT, 2, 0, R(2, 0), R(1, 0)).op(I_ADD_INT, 2, 0, R(2, 0), literal(1u));
        for (int k = 0; k < 2; k++) markGroups(code, R(2, 0), 4, k, 3);
        code.op(I_MOV, 4, 2, R(2, 0)).op(I_MOV, 4, 3, ZERO);
        drawGroups(code, name, n / 2, size);
    }
}

static void askContinues() {
    // Loops of 8 rounds that pixels leave with an ALU clause for the next one, before something comes off the stack. Each pixel gets its
    // group's bits, and one for every round in which it runs right after that, in the branch, and after the branch
    static GX2LoopVar rounds[1] = { { 0, 0x1000008 } };
    for (int n = 0; n < 36; n++) {
        const std::string name = "guess-continue-" + std::to_string(n);
        if (!attempt(name)) continue;
        seed = 0x6E680001 + n;
        const int kind = n % 12;
        enum { ID = 2, TEST = 3, OUT = 4, COUNT = 7, BIT = 8 };
        Code code;
        for (int k = 0; k < 2; k++) code.op(I_FLT_TO_INT, 1, k, R(0, k));
        code.op(I_LSHL, ID, 0, R(1, 1), literal(6u)).op(I_ADD_INT, ID, 0, R(ID, 0), R(1, 0)).op(I_ADD_INT, ID, 0, R(ID, 0), literal(1u));
        // The first pixel of every 2x2 never leaves and is in all branches, so there's always something that runs. All that's drawn has
        // it, since whether a console counts the ones next to a triangle isn't known
        code.op(I_OR, ID, 1, R(1, 0), R(1, 1)).op(I_AND, ID, 1, R(ID, 1), literal(1u));
        markGroups(code, R(ID, 0), OUT, 0, TEST);
        for (int k = 1; k < 4; k++) code.op(I_MOV, OUT, k, ZERO);
        code.op(I_MOV, COUNT, 0, ZERO);
        auto any = [&](int bits) { // 1 in some pixels, others in each round, about one of as many as those bits have. 0 in the first of a 2x2
            code.op(I_MULLO, TEST, 1, R(COUNT, 0), literal(rnd(1 << 16) << 16 | rnd(1 << 16) | 1)).op(I_ADD_INT, TEST, 1, R(TEST, 1), R(ID, 0));
            code.op(I_MULLO, TEST, 1, R(TEST, 1), literal(rnd(1 << 16) << 16 | rnd(1 << 16) | 1)).op(I_LSHR, TEST, 2, R(TEST, 1), literal(15u));
            code.op(0x32, TEST, 1, R(TEST, 1), R(TEST, 2)).op(I_MULLO, TEST, 1, R(TEST, 1), literal(0x9E3779B1u));
            code.op(I_LSHR, TEST, 1, R(TEST, 1), literal(uint32_t(32 - bits))).op(AnyProgram::PRED - 8, TEST, 1, R(TEST, 1), literal(0u)).op(I_AND, TEST, 1, R(TEST, 1), R(ID, 1));
        };
        auto runs = [&](int which) { code.op(I_OR, OUT, which, R(OUT, which), R(BIT, 0)); };
        auto leaves = [&](int bits, uint32_t inst = Code::CONTINUES) {
            any(bits);
            code.test(AnyProgram::PRED, R(TEST, 1), literal(0u), inst);
        };
        auto branch = [&](auto body, bool after = false, bool other = false) {
            any(1);
            code.test(AnyProgram::PRED, R(TEST, 1), literal(0u), Code::PUSH_BEFORE);
            const int jump = code.branch(Code::JUMP, other ? 0 : 1);
            body();
            if (other) {
                const int turn = code.branch(Code::ELSE, 1);
                code.flow[jump].to = turn;
                runs(3);
                code.branch(Code::POP, 1);
                code.flow[turn].to = code.here();
                return;
            }
            if (after) code.kind(Code::POP_AFTER); else code.branch(Code::POP, 1);
            code.flow[jump].to = code.here();
        };
        const int often = n < 12 ? 3 : n < 24 ? 6 : 1; // One of 8, 64 or 2
        const int start = code.branch(7); // The kind that counts, without a number for registers
        code.op(I_ADD_INT, COUNT, 0, R(COUNT, 0), literal(1u)).op(I_LSHL, BIT, 0, literal(1u), R(COUNT, 0));
        if (kind == 9) { // The instruction instead, which is known
            any(often);
            code.test(AnyProgram::PRED + 3, R(TEST, 1), literal(0u), Code::PUSH_BEFORE);
            const int jump = code.branch(Code::JUMP, 1), leave = code.branch(Code::CONTINUE);
            code.branch(Code::POP, 1);
            code.flow[jump].to = code.here();
            code.flow[leave].to = -2;
        }
        else if (kind == 11) branch([&] { leaves(often); runs(1); }); // In a branch
        else leaves(often);
        if (kind == 8) leaves(6, Code::BREAKS);
        if (kind != 11) runs(1);
        code.closed = true;
        if (kind == 6) branch([&] { branch([&] { runs(2); }); });
        else if (kind == 7) { // Another loop in it, that some leave
            const int inner = code.branch(7);
            leaves(1, Code::BREAKS);
            runs(2);
            const int last = code.branch(Code::LOOP_END, 0, inner + 1);
            code.flow[inner].to = last + 1;
        }
        else if (kind == 10) { branch([&] { runs(2); }); leaves(often); branch([&] { runs(2); }); }
        else branch([&] { runs(2); }, kind == 5, kind == 4);
        if (kind != 4) runs(3);
        if (kind == 3) { // And again at the end of the round
            leaves(often);
            branch([&] { runs(2); });
        }
        const int last = code.branch(Code::LOOP_END, 0, start + 1);
        code.flow[start].to = last + 1;
        for (Code::Flow &f : code.flow) if (f.to == -2) f.to = last;
        drawGroups(code, name, kind == 1 ? 8 : kind == 2 ? 9 : 0, 64, rounds, true);
    }
}

// Loops, branches and all the ways to leave them in each other, in any order. One pixel of every 2x2 never leaves and is in all branches
struct AnyLoops {
    enum { ID = 2, TEST = 3, OUT = 4, COUNT = 7, PRED = AnyProgram::PRED, XOR = 0x32 };
    Code &code;
    int left = 14, loops = 0, most = 2;
    std::vector<int> leaving[3]; // Instructions that go to the end of each loop
    AnyLoops(Code &code) : code(code) {}
    uint32_t odd() { const uint32_t high = rnd(1 << 16); return high << 16 | rnd(1 << 16) | 1; }
    void any(int bits) { // 1 for about one of as many as those bits have, others in every round
        code.op(I_MULLO, TEST, 1, R(COUNT, 0), literal(odd())).op(I_ADD_INT, TEST, 1, R(TEST, 1), R(ID, 0));
        code.op(I_MULLO, TEST, 2, R(COUNT, 1), literal(odd())).op(XOR, TEST, 1, R(TEST, 1), R(TEST, 2));
        if (most > 2) code.op(I_MULLO, TEST, 2, R(COUNT, 2), literal(odd())).op(XOR, TEST, 1, R(TEST, 1), R(TEST, 2));
        code.op(I_MULLO, TEST, 1, R(TEST, 1), literal(odd())).op(I_LSHR, TEST, 2, R(TEST, 1), literal(15u));
        code.op(XOR, TEST, 1, R(TEST, 1), R(TEST, 2)).op(I_MULLO, TEST, 1, R(TEST, 1), literal(0x9E3779B1u));
        code.op(I_LSHR, TEST, 1, R(TEST, 1), literal(uint32_t(32 - bits))).op(PRED - 8, TEST, 1, R(TEST, 1), literal(0u)).op(I_AND, TEST, 1, R(TEST, 1), R(ID, 1));
    }
    void mark() { // What a pixel has says where it was, in which order
        const int k = 1 + rnd(3);
        code.op(I_MULLO, OUT, k, R(OUT, k), literal(odd())).op(I_ADD_INT, OUT, k, R(OUT, k), literal(odd())).op(I_ADD_INT, OUT, k, R(OUT, k), R(COUNT, 0));
    }
    int often() { static const int bits[4] = { 1, 3, 5, 6 }; return bits[rnd(4)]; }
    void block(int depth) {
        // With more loops some leave more often where a round or a branch starts, which is what shows in the loops and rounds after it
        for (int i = 2 + rnd(3), first = most > 2 && loops; i--; first = 0) {
            const uint32_t what = left-- > 0 ? first && rnd(3) ? 5 + rnd(4) : most > 2 && rnd(4) == 0 ? 2 + rnd(3) : rnd(10) : 0;
            if (what < (most > 2 ? 1 : 2)) mark();
            else if (what < 5 && depth < 4) { // Some, and maybe others
                any(1);
                code.test(PRED, R(TEST, 1), literal(0u), Code::PUSH_BEFORE);
                const int jump = code.branch(Code::JUMP, 1);
                block(depth + 1);
                if (rnd(3) == 0) {
                    code.flow[jump].words[1] &= ~7u;
                    const int turn = code.branch(Code::ELSE, 1);
                    code.flow[jump].to = turn;
                    mark();
                    code.branch(Code::POP, 1);
                    code.flow[turn].to = code.here();
                }
                else {
                    if (rnd(2)) { code.closed = true; mark(); code.kind(Code::POP_AFTER); }
                    else code.branch(Code::POP, 1);
                    code.flow[jump].to = code.here();
                }
            }
            else if (what < 8 && loops) { // Out of the loop, or on to its next round
                any(often());
                code.test(PRED, R(TEST, 1), literal(0u), rnd(4) ? Code::CONTINUES : Code::BREAKS);
                mark();
            }
            else if (what == 8 && loops) { // The same by an instruction
                any(often());
                code.test(PRED + 3, R(TEST, 1), literal(0u), Code::PUSH_BEFORE);
                const int jump = code.branch(Code::JUMP, 1);
                leaving[loops - 1].push_back(code.branch(rnd(2) ? Code::BREAK : Code::CONTINUE));
                code.branch(Code::POP, 1);
                code.flow[jump].to = code.here();
            }
            else if ((what == 9 || (most > 2 && what == 1)) && loops < most) loop(depth);
            else mark();
        }
    }
    void leave(uint32_t inst = Code::CONTINUES) {
        any(often());
        code.test(PRED, R(TEST, 1), literal(0u), inst);
        mark();
    }
    template <typename T> void branch(T body) {
        any(1);
        code.test(PRED, R(TEST, 1), literal(0u), Code::PUSH_BEFORE);
        const int jump = code.branch(Code::JUMP, 1);
        body();
        code.branch(Code::POP, 1);
        code.flow[jump].to = code.here();
    }
    template <typename T> void repeat(T body) {
        const int n = loops++;
        code.op(I_MOV, COUNT, n, ZERO);
        const int start = code.branch(7);
        code.op(I_ADD_INT, COUNT, n, R(COUNT, n), literal(1u));
        body();
        const int last = code.branch(Code::LOOP_END, 0, start + 1);
        code.flow[start].to = last + 1;
        for (int from : leaving[n]) code.flow[from].to = last;
        leaving[n].clear();
        loops--;
    }
    void nested(int kind) {
        // A loop in another or in its branch, and branches after it, which use the same places of the stack. Some leave before and in all
        auto maybe = [&](int one) { if (rnd(one) == 0) leave(rnd(5) ? Code::CONTINUES : Code::BREAKS); };
        auto inner = [&] {
            maybe(2);
            branch([&] { maybe(3); if (rnd(2)) branch([&] { maybe(2); mark(); }); mark(); });
            maybe(2);
            mark();
        };
        repeat([&] {
            maybe(2);
            if (kind & 1) branch([&] { maybe(2); repeat(inner); maybe(2); });
            else repeat(inner);
            if (kind & 2) maybe(2);
            branch([&] { maybe(2); branch([&] { maybe(2); mark(); }); maybe(2); mark(); });
            mark();
        });
    }
    void maybeLeave(int one) { if (rnd(one) == 0) leave(rnd(5) ? Code::CONTINUES : Code::BREAKS); }
    void together(int one, int depth = 0, bool sure = false) { // A branch that all pixels go to the next round from, in some rounds, or a branch in it
        code.op(I_MULLO, TEST, 1, R(COUNT, loops - 1), literal(odd())).op(I_LSHR, TEST, 1, R(TEST, 1), literal(uint32_t(32 - one)));
        if (sure) code.op(I_MOV, TEST, 1, ZERO); // In all rounds
        code.test(PRED, R(TEST, 1), literal(0u), Code::PUSH_BEFORE);
        const int jump = code.branch(Code::JUMP, 1);
        mark();
        if (depth) {
            leave();
            if (rnd(2)) branch([&] { maybeLeave(2); mark(); });
            together(1, depth - 1, sure || (depth > 1 && rnd(2)));
            if (rnd(2)) leave();
            mark();
        }
        else leaving[loops - 1].push_back(code.branch(Code::CONTINUE));
        code.branch(Code::POP, 1);
        code.flow[jump].to = code.here();
    }
    void deep(int kind, int depth) { // The same in more branches, in a loop that's in nothing, in another loop, in a branch or in both, or in two or three
        auto some = [&] { branch([&] { maybeLeave(2); mark(); if (rnd(2)) leave(); }); };
        // What's left of the round before only shows if some leave before the first branch
        auto inner = [&] { leave(); some(); together(1, depth, depth > 1); maybeLeave(2); some(); mark(); };
        if (kind == 0) repeat(inner);
        if (kind == 1) repeat([&] { maybeLeave(2); repeat(inner); maybeLeave(2); some(); });
        if (kind == 2) branch([&] { repeat(inner); mark(); });
        if (kind == 3) repeat([&] { maybeLeave(2); branch([&] { maybeLeave(2); repeat(inner); mark(); }); some(); });
        if (kind == 4) branch([&] { mark(); branch([&] { repeat(inner); mark(); }); mark(); });
        if (kind == 5) repeat([&] { leave(); branch([&] { maybeLeave(2); branch([&] { maybeLeave(2); repeat(inner); mark(); }); mark(); }); some(); });
        if (kind == 6) branch([&] { branch([&] { branch([&] { repeat(inner); mark(); }); mark(); }); mark(); });
        if (kind == 7) branch([&] { repeat([&] { leave(); branch([&] { maybeLeave(2); repeat(inner); mark(); }); some(); }); mark(); });
        if (kind > 7) { // In more branches that most pixels run, two of them with another loop around some
            static const int branches[8][2] = { { 0, 2 }, { 0, 3 }, { 0, 4 }, { 0, 5 }, { 0, 6 }, { 0, 7 }, { 1, 3 }, { 2, 3 } };
            const int before = branches[kind - 8][0], after = branches[kind - 8][1];
            std::function<void(int)> inside = [&](int count) {
                if (!count) { if (before && loops == 0) repeat([&] { leave(); inside(after); some(); }); else repeat(inner); return; }
                any(3);
                code.test(PRED, R(TEST, 1), literal(0u), Code::PUSH_BEFORE);
                const int jump = code.branch(Code::JUMP, 1);
                inside(count - 1);
                mark();
                code.branch(Code::POP, 1);
                code.flow[jump].to = code.here();
            };
            inside(before ? before : after);
        }
        branch([&] { mark(); }); // What a loop leaves there
    }
    void straight(int kind) {
        auto maybe = [&](int one) { if (rnd(one) == 0) leave(rnd(5) ? Code::CONTINUES : Code::BREAKS); };
        auto some = [&] { branch([&] { maybe(2); mark(); if (rnd(2)) leave(); }); };
        auto inner = [&] { maybe(2); some(); maybe(2); mark(); };
        repeat([&] {
            if (kind > 1) maybe(2);
            else { // What's left of the round before only shows if nothing comes off the stack before the other loop
                leave();
                if (kind) some();
            }
            if (kind == 0) { repeat([&] { maybe(3); repeat(inner); maybe(2); some(); }); maybe(2); some(); }
            if (kind == 1) { repeat(inner); maybe(2); repeat(inner); maybe(2); some(); }
            if (kind == 2) { some(); together(1 + rnd(2)); maybe(2); some(); }
            if (kind > 3) { some(); maybe(2); together(1, kind - 3); maybe(2); some(); }
            if (kind == 3) { some(); repeat([&] { maybe(2); some(); together(1 + rnd(2)); maybe(2); some(); }); maybe(2); some(); }
            mark();
        });
    }
    void loop(int depth) {
        const int n = loops++;
        code.op(I_MOV, COUNT, n, ZERO);
        const int start = code.branch(7);
        code.op(I_ADD_INT, COUNT, n, R(COUNT, n), literal(1u));
        block(depth + 1);
        const int last = code.branch(Code::LOOP_END, 0, start + 1);
        code.flow[start].to = last + 1;
        for (int from : leaving[n]) code.flow[from].to = last;
        leaving[n].clear();
        loops--;
    }
};
static void askLoops() {
    // The later ones have more loops, up to three in each other, with fewer rounds, then a loop in a loop with branches around it, and the
    // last loops straight in or after each other, and rounds that all pixels leave from a branch, or from one in up to four others
    static GX2LoopVar six[1] = { { 0, 0x1000006 } }, four[1] = { { 0, 0x1000004 } };
    for (int n = 0; n < 536; n++) {
        GX2LoopVar *rounds = n < 72 ? six : four;
        const std::string name = "guess-loops-" + std::to_string(n);
        if (!attempt(name)) continue;
        seed = 0x6E690001 + n;
        Code code;
        for (int k = 0; k < 2; k++) code.op(I_FLT_TO_INT, 1, k, R(0, k));
        code.op(I_LSHL, 2, 0, R(1, 1), literal(6u)).op(I_ADD_INT, 2, 0, R(2, 0), R(1, 0)).op(I_ADD_INT, 2, 0, R(2, 0), literal(1u));
        code.op(I_OR, 2, 1, R(1, 0), R(1, 1)).op(I_AND, 2, 1, R(2, 1), literal(1u));
        markGroups(code, R(2, 0), 4, 0, 3);
        for (int k = 1; k < 4; k++) code.op(I_MOV, 4, k, ZERO);
        for (int k = 0; k < 3; k++) code.op(I_MOV, 7, k, ZERO);
        AnyLoops any(code);
        if (n > 71 && n < 120) any.most = 3, any.left = 28;
        if (n > 167) any.most = 3;
        if (n < 120) any.loop(0); else if (n < 168) any.nested(n % 4); else if (n < 280) any.straight(n < 232 ? n / 4 % 4 : 4 + n / 4 % 2); else if (n < 344) any.deep(n / 4 % 4, 1 + n / 16 % 4); else if (n < 408) any.deep(4 + n / 4 % 4, n / 16 % 4); else any.deep(8 + n / 4 % 8, n / 32 % 4);
        any.mark();
        static const int shapes[4] = { 0, 8, 9, 4 };
        drawGroups(code, name, n < 48 || n > 71 ? shapes[n % 4] : 2 + n % 2, 64, rounds, true); // Some cover parts of 2x2 pixels
    }
}

static void askLong() {
    // Whether groups are still full when shaders take long: loops of 8 rounds with more and more in them, and other counts of registers
    static GX2LoopVar rounds[1] = { { 0, 0x1000008 } };
    static const int lengths[8] = { 8, 16, 32, 64, 96, 128, 192, 256 }, registers[4] = { 0, 16, 32, 0 };
    for (int n = 0; n < 32; n++) {
        const std::string name = "guess-info-long-" + std::to_string(n);
        if (!attempt(name)) continue;
        seed = 0x6E6A0001;
        Code code;
        for (int k = 0; k < 2; k++) code.op(I_FLT_TO_INT, 1, k, R(0, k));
        code.op(I_LSHL, 2, 0, R(1, 1), literal(7u)).op(I_ADD_INT, 2, 0, R(2, 0), R(1, 0)).op(I_ADD_INT, 2, 0, R(2, 0), literal(1u));
        code.op(I_MOV, 4, 3, R(2, 0));
        const int start = code.branch(7);
        for (int i = 0; i < lengths[n % 8]; i++) code.op(I_MULLO, 4, 3, R(4, 3), literal(0x9E3779B1u));
        const int last = code.branch(Code::LOOP_END, 0, start + 1);
        code.flow[start].to = last + 1;
        for (int k = 0; k < 2; k++) markGroups(code, R(2, 0), 4, k, 3);
        code.op(I_MOV, 4, 2, R(2, 0));
        code.gprs = std::max(code.gprs, registers[n / 8]);
        drawGroups(code, name, 0, 128, rounds);
    }
}

static void askPacks() {
    // What runs together of anything that's drawn: with more samples, lines, points, rectangles from any corner, a part of the picture, and
    // with some behind what's there. The bits are in the bytes of a picture that's put together from the samples
    // The last ones are lines, points and rectangles with more samples, and stencils, depths and scissors with them
    static const struct { uint8_t kind, samples; bool stencil; } more[16] = { { 5, 1, false }, { 5, 2, false }, { 3, 1, false }, { 3, 2, false }, { 4, 2, false }, { 7, 0, true }, { 7, 2, true }, { 6, 2, false },
        { 7, 1, false }, { 7, 1, true }, { 6, 1, false }, { 7, 2, false }, { 7, 1, false }, { 7, 1, true }, { 6, 1, false }, { 6, 2, false } };
    for (int n = 0; n < 112; n++) {
        const std::string name = "guess-packs-" + std::to_string(n);
        if (!attempt(name)) continue;
        seed = 0x6E6B0001 + n;
        const int kind = n < 48 ? n % 8 : more[n < 88 ? n % 8 : 8 + n % 8].kind, samples = n > 47 ? more[n < 88 ? n % 8 : 8 + n % 8].samples : kind == 1 || kind == 2 ? kind : 0;
        const bool stencil = n > 47 && more[n < 88 ? n % 8 : 8 + n % 8].stencil;
        const GX2AAMode aa = samples == 1 ? GX2_AA_MODE2X : samples == 2 ? GX2_AA_MODE4X : GX2_AA_MODE1X;
        Code code;
        for (int k = 0; k < 3; k++) code.op(I_FLT_TO_INT, 1, k, R(0, k));
        code.op(I_LSHL, 2, 0, R(1, 1), literal(7u)).op(I_ADD_INT, 2, 0, R(2, 0), R(1, 0)).op(I_LSHL, 1, 2, R(1, 2), literal(14u)).op(I_ADD_INT, 2, 0, R(2, 0), R(1, 2));
        markGroups(code, R(2, 0), 4, 0, 3);
        for (int k = 0; k < 4; k++) code.op(I_LSHR, 5, k, R(4, 0), literal(uint32_t(k * 8))).op(I_AND, 5, k, R(5, k), literal(255u)).op(I_UINT_TO_FLT, 5, k, R(5, k)).op(I_MUL_IEEE, 5, k, R(5, k), literal(1 / 255.0f));
        code.give(0, 0, 5, true);
        GX2PixelShader shader = describePixel(code, 1, 1);
        shader.regs.sq_pgm_resources_ps = withStack(shader.regs.sq_pgm_resources_ps, 4);
        Target target(128, 128, GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8, aa, true);
        clear(target);
        GX2DepthBuffer depth;
        if (kind == 7) {
            makeDepthOf(depth, stencil ? DEPTHS[1].format : uint32_t(GX2_SURFACE_FORMAT_FLOAT_R32), 128, 128, aa);
            GX2ClearDepthStencilEx(&depth, 0.75f, 0, GX2_CLEAR_FLAGS_BOTH); // Depths go from 0.5 to 1
        }
        begin(target);
        bind(valueGroup);
        GX2SetPixelShader(&shader);
        if (kind == 7) {
            GX2SetDepthBuffer(&depth);
            GX2SetDepthStencilControl(TRUE, TRUE, GX2_COMPARE_FUNC_LESS, FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP,
                GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP);
            if (stencil) { // Up to three times in every place, or two that aren't in front
                GX2SetDepthStencilControl(TRUE, TRUE, GX2_COMPARE_FUNC_LESS, TRUE, FALSE, GX2_COMPARE_FUNC_GREATER, GX2_STENCIL_FUNCTION_INCR_CLAMP, GX2_STENCIL_FUNCTION_INCR_WRAP, GX2_STENCIL_FUNCTION_KEEP,
                    GX2_COMPARE_FUNC_GREATER, GX2_STENCIL_FUNCTION_INCR_CLAMP, GX2_STENCIL_FUNCTION_INCR_WRAP, GX2_STENCIL_FUNCTION_KEEP);
                GX2SetStencilMask(0xFF, 0xFF, 3, 0xFF, 0xFF, 3);
            }
        }
        if (kind == 3) GX2SetLineWidth(1 + rnd(9) / 2.0f);
        if (kind == 4) GX2SetPointSize(1 + rnd(20), 1 + rnd(20));
        if (kind == 6) GX2SetScissor(rnd(50), rnd(50), 40 + rnd(40), 40 + rnd(40));
        const int size = kind > 5 ? 64 << rnd(2) : 8 << rnd(5), corners = kind == 3 ? 2 : kind == 4 ? 1 : 3; // Up to 128
        int number = 0;
        for (int d = 0; d < 2; d++) {
            for (int i = 0; i < 16; i++, number++) {
                const float x0 = rnd(512) / 4.0f - size / 4, y0 = rnd(512) / 4.0f - size / 4;
                float x[3], y[3];
                for (int k = 0; k < 3; k++) x[k] = x0 + rnd(size * 4) / 4.0f, y[k] = y0 + rnd(size * 4) / 4.0f;
                if (kind == 5) { // The first and last are across from each other, and the second is next to both
                    for (int k = 0; k < 3; k++) x[k] = int(x[k]) & 127, y[k] = int(y[k]) & 127;
                    const bool side = rnd(2);
                    x[1] = side ? x[0] : x[2]; y[1] = side ? y[2] : y[0];
                }
                for (int k = 0; k < corners; k++) add(place(target, x[k], y[k], x[k], y[k], number + 0.5f, 1, 1, kind == 7 ? rnd(1024) / 1024.0f : 0));
            }
            draw(kind == 3 ? GX2_PRIMITIVE_MODE_LINES : kind == 4 ? GX2_PRIMITIVE_MODE_POINTS : kind == 5 ? GX2_PRIMITIVE_MODE_RECTS : GX2_PRIMITIVE_MODE_TRIANGLES);
        }
        waitGpu();
        GX2SetPointSize(1, 1);
        GX2SetLineWidth(1);
        rows(target, name);
        if (kind == 7) give(depth.surface.image);
        restart();
    }
}

static void askQueue() {
    // Strips and others with a level for each side in any order, with instances, indices that make no patch, and draws without levels in between
    // Later ones also have indices of 16 bits, and the one that starts others over, which can be any, and the last levels that aren't numbers
    // The last ones are some of the fifty-third run's again. There the first vertices of one were 36 too far and another's place was 0
    for (int at = 0; at < 256; at++) {
        const int n = at < 224 ? at : at < 240 ? at - 160 : at - 64; // 64 to 79 and 176 to 191
        seed = 0x6E6C0001 + n - (at > 223 ? CHECK_SEEDS - 0x4800 : 0);
        static const int kinds[5] = { 0x83, 0x86, 0x82, 0x84, 0x93 };
        const int kind = rnd(5), least = kind < 2 ? 2 + kind : kind - 1;
        Split split = { rnd(5) ? 2 : int(rnd(2)), kinds[kind], 1 + rnd(90) / 10.0f, 1 + rnd(20) / 10.0f, {}, 0x20000 };
        split.most = std::max(split.most, split.least);
        const int count = n > 71 && rnd(4) == 0 ? 1 + rnd(least) : least + rnd(12);
        for (int i = 0; i < count; i++) split.indices.push_back(split.mode < 2 ? n * 16 + i : bits(0.5f + rnd(1 << 16) / 8192.0f));
        if (n > 23 && (kind < 2 || split.mode < 2) && rnd(3) == 0) split.instances = 2 + rnd(2);
        if (n > 143) { // Levels that aren't numbers, or are the largest
            static const uint32_t odd[8] = { 0x7F800001, 0xFF800001, 0x7FC00000, 0xFFC00000, 0x7F800000, 0xFF800000, 0x7FFFFFFF, 0x80000001 };
            for (int i = 1 + rnd(4); i-- && split.mode == 2;) split.indices[rnd(count)] = odd[rnd(8)];
        }
        else if (n > 95) {
            if (split.mode == 2 && rnd(2)) split.mode = rnd(2), split.type = 0;
            else if (split.mode < 2) split.type = rnd(2);
            if (split.type == 0) for (int i = 0; i < count; i++) split.indices[i] = n * 16 + i;
            if (rnd(2)) {
                split.cut = split.type == 0 ? rnd(2) ? 0xFFFF : 0x1234 : rnd(2) ? 0xFFFFFFFF : 0x7F812345;
                for (int i = 1 + rnd(2); i--;) split.indices[rnd(count)] = split.cut;
                if (rnd(3) == 0) split.indices[count - 1] = split.cut;
            }
        }
        if (n > 175 && n < 208 && n % 2 == 0) { // Strips too short for a patch, with any number of instances. The next draw tells what they left
            split.mode = 2; split.type = 1; split.cut = 0xFFFFFFFF;
            split.primitive = n % 4 ? 0x86 : 0x83;
            split.indices.assign(n % 4 ? 1 + rnd(2) : 1, 0);
            for (uint32_t &index : split.indices) index = bits(0.5f + rnd(1 << 16) / 8192.0f);
            split.instances = 1 + n / 4 % 4;
        }
        if (n > 207 && n % 4) { // Triangles without a patch, one after another. After one of these the place in the buffer once was 0
            split.mode = 2; split.type = 1; split.cut = 0xFFFFFFFF; split.instances = 1;
            split.primitive = 0x84;
            split.indices = { n % 4 == 1 ? bits(7.5f) : 0xFFC00000, n % 4 == 1 ? 0xFFC00000 : 0x7F800001 };
        }
        // These can stop the console with what others left in the queue, see askFreezes, which has them instead
        if (split.mode == 2 && split.primitive == 0x93) continue;
        checkSplit("guess-queue-" + std::to_string(at), split);
    }
}

static void checkFreeze(const std::string &name, const Split &split) {
#ifdef GUEST_GPU
    checkSplit(name, split);
#else
    resetExpected = true;
    try { checkSplit(name, split); }
    catch (const Reset&) {
        addFrozen(name);
        vertexCount = drawn = 0;
        GX2SetContextState(state);
        GX2SetStreamOutEnable(FALSE);
        progress(name + " STOPPED THE GPU");
    }
    resetExpected = false;
#endif
}

static void askFreezes() {
    // Quads with a level for each side stop the GPU when the fourth one is the index that starts others over, and there are more after it:
    // 56 of 56 in the last two runs, and the six in runs before. Each of these changes one thing, 64 times, or until it stopped 8
    // times. A reset gets the GPU to work again. Nothing else may leave indices in the queue before these, so they aren't with the others
    enum { NUMBERS, CUT, OTHER_CUT, NOT_CUT, NOT_NUMBERS, NUMBER_CUT, ONE_PATCH, TRIANGLES, SAME_LEVELS, LESS_AFTER, INSTANCES };
    static const char *names[] = { "numbers", "cut", "other-cut", "not-cut", "not-numbers", "number-cut", "one-patch", "triangles", "same-levels",
        "less-after", "instances" };
    for (int kind = 0; kind < 11; kind++) for (int n = 0; n < 64; n++) {
        seed = 0x6E6D0001 + kind * 64 + n;
        const int each = kind == TRIANGLES ? 3 : 4, count = kind == ONE_PATCH ? 4 : kind == LESS_AFTER ? 5 + n % 3 + n / 3 % 2 * 4 : kind == INSTANCES ? 4 + n % 2 * 4 : 12;
        Split split = { kind == SAME_LEVELS ? 1 : 2, kind == TRIANGLES ? 0x84 : 0x93, 8, 1, {}, 0x10000 };
        for (int i = 0; i < (each == 3 ? 12 : count); i++) split.indices.push_back(kind == SAME_LEVELS ? i : bits(1 + rnd(7 << 10) / 1024.0f));
        uint32_t odd = 0xFFFFFFFF;
        if (kind == OTHER_CUT) split.cut = odd = 0x7F812345;
        if (kind == NOT_CUT) split.cut = 0x7F812345; // What usually starts others over, when it doesn't
        if (kind == NOT_NUMBERS) odd = n & 1 ? 0x7FC00000 : 0xFF800001;
        if (kind == NUMBER_CUT) split.cut = odd = bits(3.0f);
        if (kind == INSTANCES) split.instances = 2 + n / 2 % 2;
        if (kind == LESS_AFTER || kind == INSTANCES) split.indices[count / 4 * 4 - 1] = odd; // The last whole one's fourth
        else if (kind != NUMBERS) split.indices[n % count] = odd; // Each place in turn, and later two of them
        if (kind != NUMBERS && kind < LESS_AFTER && n >= 48) split.indices[rnd(count)] = odd;
#ifdef GUEST_GPU
        bool stops = false; // The simulator stops there as well
        for (int i = 3; split.mode == 2 && each == 4 && i + 1 < count; i += 4) stops |= split.indices[i] == split.cut;
        if (stops) continue;
#endif
        checkFreeze(std::string("hang-") + names[kind] + "-" + std::to_string(n), split);
    }
}

static void askStrips() {
    // Strips with a level for each side, whose indices are all others, also in other draws. That tells which of them vertices get
    static const int kinds[6] = { 0x83, 0x86, 0x82, 0x84, 0x93, 0x94 };
    int draws = 0;
    for (int kind = 0; kind < 6; kind++) for (int n = 0; n < (kind < 2 ? 50 : kind < 5 ? 8 : 2); n++) {
        if (kind == 4) { draws++; continue; } // The fiftieth run drew these, but the next two stopped at some of them, see askFreezes
        const int least = kind == 0 ? 2 : kind == 1 ? 3 : 0;
        int count = n < 20 ? least + n : least + rnd(20);
        if (n >= 32 || kind > 1) count = 12;
        Split split = { 2, kinds[kind], 1, 1, {}, 0x3000 };
        for (int i = 0; i < count; i++) split.indices.push_back(bits(1.0f + (draws * 32 + i) / 16384.0f));
        draws++;
        if (kind < 2 && n >= 32 && n < 38) {
            static const float levels[6][2] = { { 2.6f, 1 }, { 3.7f, 1 }, { 5, 3 }, { 8.9f, 1 }, { 14, 1 }, { 1.5f, 1 } };
            split.most = levels[n - 32][0]; split.least = levels[n - 32][1];
            split.size = 0x8000;
        }
        if (kind < 2 && (n == 38 || n == 39)) split.instances = 3;
        if (kind < 2 && (n == 40 || n == 41)) split.first = 2;
        const int cut = kind < 2 ? n - 42 : n;
        if (cut >= 0 && kind < 5) {
            split.indices[cut < 6 ? cut + 1 : 11] = 0xFFFFFFFF;
            if (cut == 7) split.indices[5] = 0xFFFFFFFF;
        }
        checkSplit("guess-strips-" + std::to_string(kind) + "-" + std::to_string(n), split);
    }
}

static void askDepthColors() {
    // Clears of colors in the formats of depth buffers, with values of every size, and at the end the ones that aren't numbers
    static const uint32_t formats[3] = { 0x011, 0x811, 0x81C };
    // The seventh has the reds that should give 0x011 a depth over 0, and the last the smallest there are, which 0x811 keeps
    for (int n = 0; n < 8; n++) {
        const std::string name = "guess-clears-" + std::to_string(n);
        if (!attempt(name)) continue;
        seed = 0x6E650001 + n;
        Target target(64, 64, GX2SurfaceFormat(formats[n == 7 ? 1 : n % 3]), GX2_AA_MODE1X, true); // 0x011 for 6
        std::vector<uint32_t> words;
        for (int i = 0; i < (n < 3 || n > 5 ? 128 : 16); i++) {
            float with[4];
            for (float &v : with) {
                static const float odd[8] = { INFINITY, -INFINITY, NAN, -0.0f, 0x1p-149f, 3e38f, -3e38f, 1 };
                const int kind = rnd(6);
                v = n > 2 && n < 6 ? odd[rnd(8)] : kind == 0 ? rnd(256) / 255.0f : kind == 1 ? rnd(300) : kind == 2 ? rnd(0x10000) * 65536.0f : kind == 3 ? ldexpf(rnd(4096) - 2048, int(rnd(40)) - 30) : kind == 4 ? 0 : 1 + rnd(1000) / 7.0f;
            }
            if (n == 7) {
                // Around each power of 2, and any others
                const uint32_t bits = i < 72 ? (1 << i / 3) + i % 3 - 1 : 1 + rnd(1 << (1 + rnd(23)));
                memcpy(&with[0], &bits, 4);
            }
            if (n == 6) with[0] = float(0x33000000 + rnd(0xD000) * 0x1000);
            GX2ClearColor(&target.buffer, with[0], with[1], with[2], with[3]);
            GX2SetContextState(state);
            target.finish();
            for (int k = 0; k < (n % 3 == 2 ? 2 : 1); k++) words.push_back(((const uint32_t*)target.buffer.surface.image)[k]);
        }
        record(name, words.data(), words.size() * 4);
    }

    // Blending in two of them: every pixel has values of its own, before and after, that are up to its place
    static const struct { GX2BlendMode from, to; GX2BlendCombineMode how; } modes[12] = {
        { GX2_BLEND_MODE_ONE, GX2_BLEND_MODE_ZERO, GX2_BLEND_COMBINE_MODE_ADD }, { GX2_BLEND_MODE_ZERO, GX2_BLEND_MODE_ONE, GX2_BLEND_COMBINE_MODE_ADD },
        { GX2_BLEND_MODE_ONE, GX2_BLEND_MODE_ONE, GX2_BLEND_COMBINE_MODE_ADD }, { GX2_BLEND_MODE_SRC_ALPHA, GX2_BLEND_MODE_INV_SRC_ALPHA, GX2_BLEND_COMBINE_MODE_ADD },
        { GX2_BLEND_MODE_DST_COLOR, GX2_BLEND_MODE_ZERO, GX2_BLEND_COMBINE_MODE_ADD }, { GX2_BLEND_MODE_ZERO, GX2_BLEND_MODE_SRC_COLOR, GX2_BLEND_COMBINE_MODE_ADD },
        { GX2_BLEND_MODE_ONE, GX2_BLEND_MODE_ONE, GX2_BLEND_COMBINE_MODE_MIN }, { GX2_BLEND_MODE_ONE, GX2_BLEND_MODE_ONE, GX2_BLEND_COMBINE_MODE_MAX },
        { GX2_BLEND_MODE_ONE, GX2_BLEND_MODE_ONE, GX2_BLEND_COMBINE_MODE_SUB }, { GX2_BLEND_MODE_ONE, GX2_BLEND_MODE_ONE, GX2_BLEND_COMBINE_MODE_REV_SUB },
        { GX2_BLEND_MODE_DST_ALPHA, GX2_BLEND_MODE_INV_DST_ALPHA, GX2_BLEND_COMBINE_MODE_ADD }, { GX2_BLEND_MODE_SRC_COLOR, GX2_BLEND_MODE_SRC_ALPHA, GX2_BLEND_COMBINE_MODE_ADD } };
    for (int n = 0; n < 48; n++) {
        const std::string name = "guess-blended-" + std::to_string(n);
        if (!attempt(name)) continue;
        seed = 0x6E640001 + n;
        const auto &mode = modes[n / 4];
        Target target(64, 64, GX2SurfaceFormat(n & 1 ? 0x811 : 0x011), GX2_AA_MODE1X, true);
        Code codes[2];
        GX2PixelShader shaders[2];
        for (int i = 0; i < 2; i++) {
            Code &code = codes[i];
            for (int k = 0; k < 2; k++) code.op(I_FLT_TO_INT, 1, k, R(0, k)).op(I_AND, 1, k, R(1, k), literal(63u));
            code.op(I_LSHL, 2, 0, R(1, 1), literal(6u)).op(I_ADD_INT, 2, 0, R(2, 0), R(1, 0)).op(I_ADD_INT, 2, 0, R(2, 0), literal(1u));
            static const uint32_t factors[2][4] = { { 0x9E3779B1, 0x85EBCA77, 0xC2B2AE3D, 0x27D4EB2F }, { 0x165667B1, 0xD3A2646C, 0xFD7046C5, 0xB55A4F09 } };
            for (int k = 0; k < 4; k++) code.op(I_MULLO, 3, k, R(2, 0), literal(factors[i][k]));
            // A depth of 24 bits, a whole number of 8 or a part of 1 with as many, and 8 for each of the others
            for (int k = 0; k < 4; k++) {
                code.op(I_LSHR, 3, k, R(3, k), literal(k ? 24u : 8u));
                if (k == 1 && !(i && n & 2)) continue;
                code.op(I_UINT_TO_FLT, 3, k, R(3, k)).op(I_MUL_IEEE, 3, k, R(3, k), literal(k ? 0x1p-8f : 0x1p-24f));
            }
            code.give(0, 0, 3, true);
            shaders[i] = describePixel(code, 1, 1);
        }
        for (int i = 0; i < 2; i++) {
            begin(target);
            bind(valueGroup);
            GX2SetPixelShader(&shaders[i]);
            if (i) {
                GX2SetColorControl(GX2_LOGIC_OP_COPY, 1, FALSE, TRUE);
                GX2SetBlendControl(GX2_RENDER_TARGET_0, mode.from, mode.to, mode.how, FALSE, mode.from, mode.to, mode.how);
            }
            for (int k = 0; k < 3; k++) {
                const float x = k == 1 ? 128 : 0, y = k == 2 ? 128 : 0;
                add(place(target, x, y, x, y, 0, 1));
            }
            draw();
            waitGpu();
        }
        GX2SetContextState(state);
        target.buffer.surface.format = RGBA8;
        rows(target, name);
        restart();
    }
}

#ifndef GUEST_GPU
static void askWritten() {
    // Where what's written past a shader's registers goes: which of its own have it afterwards, and how many
    if (!attempt("guess-info-written")) return;
    Code code;
    for (int k = 0; k < 2; k++) code.op(I_FLT_TO_INT, 1, k == 0 ? 0 : 2, R(0, k));
    code.op(I_LSHL, 2, 0, R(1, 2), literal(6u)).op(I_ADD_INT, 2, 0, R(2, 0), R(1, 0)).op(I_SUB_INT, 2, 0, R(2, 0), literal(2048u));
    for (int i = 0; i < 112; i++) code.op(I_MOV, i, 1, ZERO);
    code.control(0);
    code.address(R(2, 0));
    code.op(I_MOV, 54, 1, literal(999u)).change(1 << 28); // To the register that's found by that
    code.control(0);
    code.op(I_MOV, 3, 0, ZERO).op(I_MOV, 3, 2, ZERO);
    for (int i = 0; i < 112; i++) {
        code.op(I_SETE_INT, 4, 0, R(i, 1), literal(999u));
        code.op(I_AND, 4, 2, R(4, 0), literal(uint32_t(i + 1))).op(I_ADD_INT, 3, 0, R(3, 0), R(4, 2)).op(I_SUB_INT, 3, 2, R(3, 2), R(4, 0));
    }
    for (int k = 0; k < 2; k++) {
        code.op(I_LSHR, 110, k, R(3, k * 2), literal(16u)).op(I_UINT_TO_FLT, 110, k, R(110, k));
        code.op(I_AND, 111, k, R(3, k * 2), literal(0xFFFFu)).op(I_UINT_TO_FLT, 111, k, R(111, k));
    }
    for (int i = 110; i < 112; i++) for (int k = 2; k < 4; k++) code.op(I_MOV, i, k, ZERO);
    code.give(0, 0, 110, false);
    code.give(0, 1, 111, true);
    GX2PixelShader shader = describePixel(code, 1, 2);
    BitsTarget target(64, 64);
    target.start();
    bind(valueGroup);
    GX2SetPixelShader(&shader);
    static const float zero[4] = { 0, 0, 0, 0 }, whole[4] = { 64, 64, 64, 64 };
    rectangle(target.high, 0, 0, 64, 64, zero, whole);
    draw();
    target.save("guess-info-written");
    restart();
}
#endif
