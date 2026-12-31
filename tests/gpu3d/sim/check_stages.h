// The checks of what vertices are read from, other depth buffers and textures, and the shaders between vertices and pixels
// Copyright 2026 michyprima

#pragma once

#include "check_code.h"

// ---------------------------------------------------------------------------------------------------------------------
// Values of vertices

static uint8_t *fetchData;
static const uint32_t FETCH_DATA = 4096 * 64;

static void pointsForVertices(uint32_t count, uint32_t width, uint32_t height) {
    // Each vertex in a pixel of its own
    for (uint32_t i = 0; i < count; i++)
        vertices[i] = { { (i % width * 2 + 1) / float(width) - 1, 1 - (i / width * 2 + 1) / float(height), 0, 1 }, {} };
    DCFlushRange(vertices, count * sizeof(Corner));
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, vertices, count * sizeof(Corner));
}

static void checkAnyFetches(uint32_t seeds) {
    static GX2VertexShader shader;
    static bool made;
    if (!made) {
        Code code;
        code.callFetch();
        splitBits(code, 2, 3, 4);
        code.give(1, Code::POSITION, 1, true);
        code.give(2, 0, 3, false);
        code.give(2, 1, 4, true);
        shader = describeVertex(code, 2);
        fetchData = (uint8_t*)memalign(0x100, FETCH_DATA);
        made = true;
    }
    BitsTarget target(64, 64);
    auto draw = [&](const std::string &name, uint32_t format, uint32_t swap, uint32_t stride, uint32_t offset, uint32_t mask, uint32_t size) {
        static GX2FetchShader fetch;
        static uint8_t *program = (uint8_t*)memalign(GX2_SHADER_PROGRAM_ALIGNMENT, 0x100);
        GX2AttribStream streams[2] = { valueGroup.attributes[0], valueGroup.attributes[1] };
        streams[1].buffer = 1;
        streams[1].offset = offset;
        streams[1].format = GX2AttribFormat(format);
        streams[1].mask = mask;
        streams[1].endianSwap = GX2EndianSwapMode(swap);
        GX2InitFetchShaderEx(&fetch, program, 2, streams, GX2_FETCH_SHADER_TESSELLATION_NONE, GX2_TESSELLATION_MODE_DISCRETE);
        DCFlushRange(program, fetch.size);
        GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, program, fetch.size);
        target.start();
        GX2SetFetchShader(&fetch);
        GX2SetVertexShader(&shader);
        GX2SetPixelShader(&twoTargets());
        GX2SetAttribBuffer(0, MAX_VERTICES * sizeof(Corner), sizeof(Corner), vertices);
        GX2SetAttribBuffer(1, size, stride, fetchData);
        GX2DrawEx(GX2_PRIMITIVE_MODE_POINTS, 4096, 0, 1);
        target.save(name);
    };
    // Bytes that go up, then special floats of any size, then anything
    seed = 0xFE7C0001 + seeds;
    for (uint32_t i = 0; i < FETCH_DATA; i++) fetchData[i] = i < 0x4000 ? (i & 1 ? i >> 1 : i >> 9) + (i >> 13) : rnd();
    static const uint32_t special[] = { 0, 0x80000000, 1, 0x80000001, 0x007FFFFF, 0x7F800000, 0xFF800000, 0x7FC00000, 0x7F800001, 0xFFFFFFFF, 0x7FFFFFFF,
        0x80000002, 0x3F800000, 0x00800000, 0x7F7FFFFF, 0x01000001, 0x7C007C00, 0xFC00FC00, 0x7E017C01, 0x04000400, 0x03FF03FF, 0x7BFFFBFF, 0x80018000 };
    for (uint32_t i = 0; i < 0x1000; i++) {
        const uint32_t v = special[rnd(sizeof(special) / 4)];
        memcpy(fetchData + 0x4000 + i * 4, &v, 4);
    }
    DCFlushRange(fetchData, FETCH_DATA);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, fetchData, FETCH_DATA);
    pointsForVertices(4096, 64, 64);
    static const char *kinds[] = { "u", "s", "ui", "i", "uf", "sf" };
    static const uint32_t flags[] = { 0, 0x200, 0x100, 0x300, 0x800, 0xA00 };
    static const uint8_t sizes[20] = { 1, 1, 2, 2, 2, 4, 4, 4, 4, 4, 4, 4, 8, 8, 8, 8, 12, 12, 16, 16 };
    const std::string number = seeds ? std::to_string(seeds) : "";
    for (uint32_t type = 0; type < 20; type++) {
        const uint32_t step = (sizes[type] + 3) & ~3;
        auto name = [&](const std::string &kind) { return "fetch" + number + "-" + std::to_string(type) + "-" + kind; };
        // Every kind, then with the bytes in other orders and the channels too, and with the flag for sRGB
        for (int k = 0; k < 6; k++) draw(name(kinds[k]), type | flags[k], 3, 16, 0, 0x00010203, FETCH_DATA);
        for (uint32_t swap = 0; swap < 3; swap++) draw(name("swap" + std::to_string(swap)), type | flags[2], swap, 16, 0, 0x00010203, FETCH_DATA);
        draw(name("order"), type | flags[rnd(6)], 3, 16, 0, 0x03040500 | rnd(4), FETCH_DATA);
        draw(name("ones"), type | flags[2 + seeds % 2 * 2], 3, 16, 0, 0x05000501, FETCH_DATA);
        draw(name("srgb"), type | 0x400, 3, 16, 0, 0x00010203, FETCH_DATA);
        // Right after each other, then with an offset that isn't a whole number of words, and with a buffer that ends inside of a vertex
        draw(name("close"), type | flags[2], 3, step, step, 0x00010203, FETCH_DATA);
        draw(name("odd"), type | flags[2], 3, 20, 1 + rnd(7), 0x00010203, FETCH_DATA);
        draw(name("past"), type | flags[4], 3, step, 0, 0x00010203, step * 2048 + 1 + rnd(step));
    }
}

static void checkFetchShaders() {
    // The code that reads attributes itself, for lists of any
    Words out;
    seed = 0xFE7C1001;
    uint8_t *program = (uint8_t*)memalign(GX2_SHADER_PROGRAM_ALIGNMENT, 0x400);
    for (int i = 0; i < 64; i++) {
        const uint32_t count = i < 20 ? i : 1 + rnd(20), size = GX2CalcFetchShaderSizeEx(count, GX2_FETCH_SHADER_TESSELLATION_NONE, GX2_TESSELLATION_MODE_DISCRETE);
        const uint32_t divisors[2] = { 2 + rnd(5), 7 + rnd(100) };
        std::vector<GX2AttribStream> streams(count + 1);
        for (GX2AttribStream &s : streams) {
            s = { rnd(32), rnd(16), rnd(64), GX2AttribFormat(rnd(20) | rnd(4) << 8), GX2_ATTRIB_INDEX_PER_VERTEX, 0, 0x00010203, GX2EndianSwapMode(rnd(4)) };
            if (!rnd(3)) { s.type = GX2_ATTRIB_INDEX_PER_INSTANCE; const uint32_t d = rnd(3); s.aluDivisor = d ? divisors[d - 1] : 1; }
            if (rnd(2)) s.mask = rnd(6) << 24 | rnd(6) << 16 | rnd(6) << 8 | rnd(6);
            if (rnd(2)) s.format = GX2AttribFormat((s.format & 0xFF) | 0x800 | (rnd(2) << 9));
        }
        GX2FetchShader shader;
        memset(&shader, 0, sizeof(shader));
        memset(program, 0, size);
        GX2InitFetchShaderEx(&shader, program, count, streams.data(), GX2_FETCH_SHADER_TESSELLATION_NONE, GX2_TESSELLATION_MODE_DISCRETE);
        out.all(size, shader.type, shader.regs.sq_pgm_resources_fs, shader.size, shader.program == program, shader.attribCount, shader.numDivisors,
            shader.divisors[0], shader.divisors[1]);
        for (uint32_t at = 0; at < size; at += 4) { uint32_t v; memcpy(&v, program + at, 4); out.add(v); }
    }
    free(program);
    out.save("fetch-shaders");
}

static void checkFirstRegister() {
    // What vertex shaders start with, and reading a buffer by it without a fetch shader's help
    static GX2VertexShader shaders[4];
    for (int n = 0; n < 4; n++) {
        Code code;
        code.op(I_MOV, 6, 0, R(0, 0));
        for (int k = 1; k < 4; k++) code.op(I_MOV, 6, k, R(0, k));
        code.callFetch();
        for (int k = 0; k < 4; k++) code.op(I_ADD, 1, k, R(1, k), R(2, k));
        if (n) code.values(0xA2, 6, 6, n == 2 ? 3 : 0, 0x22, 16, 2, n - 1);
        splitBits(code, 6, 3, 4);
        code.give(1, Code::POSITION, 1, true);
        code.give(2, 0, 3, false);
        code.give(2, 1, 4, true);
        shaders[n] = describeVertex(code, 2);
    }
    seed = 0xFE7C2001;
    BitsTarget target(64, 64);
    // Places are a vertex's across and an instance's down
    for (uint32_t i = 0; i < 2048; i++) {
        vertices[i] = { { (int(i % 64) * 2 - 63) / 64.0f, 0, 0, 1 }, {} };
        vertices[2048 + i] = { { 0, (63 - int(i % 64) * 2) / 64.0f, 0, 0 }, {} };
    }
    DCFlushRange(vertices, 4096 * sizeof(Corner));
    for (uint32_t i = 0; i < FETCH_DATA / 4; i++) ((uint32_t*)fetchData)[i] = i;
    DCFlushRange(fetchData, FETCH_DATA);
    // Not all of memory at once, which the CPU would have to go through
    GX2Invalidate(GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER, vertices, 4096 * sizeof(Corner));
    GX2Invalidate(GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER, fetchData, FETCH_DATA);
    for (int n = 0; n < 4; n++) for (int kind = 0; kind < 4; kind++) {
        static GX2FetchShader fetch;
        static uint8_t *program = (uint8_t*)memalign(GX2_SHADER_PROGRAM_ALIGNMENT, 0x100);
        GX2AttribStream streams[4] = { valueGroup.attributes[0], valueGroup.attributes[0], valueGroup.attributes[0], valueGroup.attributes[0] };
        streams[1].location = 1;
        streams[1].buffer = 1;
        streams[1].type = GX2_ATTRIB_INDEX_PER_INSTANCE;
        streams[1].aluDivisor = 1;
        for (int i = 2; i < 4; i++) { // Which only set the divisors, as no register has their places
            streams[i].location = 10 + i;
            streams[i].type = GX2_ATTRIB_INDEX_PER_INSTANCE;
            streams[i].aluDivisor = i == 2 ? 3 : 5;
        }
        GX2InitFetchShaderEx(&fetch, program, kind & 1 ? 4 : 2, streams, GX2_FETCH_SHADER_TESSELLATION_NONE, GX2_TESSELLATION_MODE_DISCRETE);
        DCFlushRange(program, fetch.size);
        GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, program, fetch.size);
        target.start();
        GX2SetFetchShader(&fetch);
        GX2SetVertexShader(&shaders[n]);
        GX2SetPixelShader(&twoTargets());
        GX2SetAttribBuffer(0, 2048 * sizeof(Corner), sizeof(Corner), vertices);
        GX2SetAttribBuffer(1, 2048 * sizeof(Corner), sizeof(Corner), vertices + 2048);
        GX2SetAttribBuffer(2, FETCH_DATA, 32, fetchData);
        if (kind < 2) GX2DrawEx2(GX2_PRIMITIVE_MODE_POINTS, 64, 64 * 3, 64, 64 * 5);
        else {
            static uint16_t *index = (uint16_t*)memalign(0x40, 128);
            waitGpu();
            for (int i = 0; i < 64; i++) index[i] = i * 7 % 64 + (i & 1) * 128;
            DCFlushRange(index, 128);
            GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, index, 128);
            GX2DrawIndexedEx2(GX2_PRIMITIVE_MODE_POINTS, 64, GX2_INDEX_TYPE_U16, index, 64 * 2, 64, 64);
        }
        target.save("fetch-first-" + std::to_string(n) + "-" + std::to_string(kind));
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Other depth buffers

// In the console's library, but not in wut's headers
extern "C" void GX2ConvertDepthBufferToTextureSurface(const GX2DepthBuffer *depth, GX2Surface *texture, uint32_t level, uint32_t slice);

struct DepthFormat { const char *name; uint32_t format; };
static const DepthFormat DEPTHS[] = { { "d16", 0x05 }, { "d24s8", 0x11 }, { "d24fs8", 0x811 }, { "d32f", 0x80E }, { "d32fs8", 0x81C } };

static void makeDepthOf(GX2DepthBuffer &depth, uint32_t format, uint32_t width, uint32_t height, GX2AAMode aa = GX2_AA_MODE1X) {
    depth = {};
    depth.surface = describe(width, height, GX2SurfaceFormat(format), GX2SurfaceUse(GX2_SURFACE_USE_DEPTH_BUFFER | GX2_SURFACE_USE_TEXTURE), GX2_TILE_MODE_DEFAULT, aa);
    allocate(depth.surface);
    depth.viewNumSlices = 1;
    depth.depthClear = 1.0f;
    GX2InitDepthBufferRegs(&depth);
}

static void saveDepth(const std::string &name, GX2DepthBuffer &depth, bool memory = false) {
    // What's in one, as a texture made from it, or as the texture its memory is
    const uint32_t width = depth.surface.width, height = depth.surface.height;
    GX2Texture texture = {};
    GX2Invalidate(GX2InvalidateMode(GX2_INVALIDATE_MODE_DEPTH_BUFFER | GX2_INVALIDATE_MODE_TEXTURE), depth.surface.image, depth.surface.imageSize);
    texture.surface = memory ? depth.surface : describe(width, height, depth.surface.format, GX2_SURFACE_USE_TEXTURE, GX2_TILE_MODE_DEFAULT);
    if (!memory) {
        allocate(texture.surface);
        GX2ConvertDepthBufferToTextureSurface(&depth, &texture.surface, 0, 0);
        GX2SetContextState(state);
        GX2Invalidate(GX2_INVALIDATE_MODE_TEXTURE, texture.surface.image, texture.surface.imageSize);
    }
    for (int stencil = 0; stencil < (depth.surface.format == GX2_SURFACE_FORMAT_FLOAT_X8_X24 ? 2 : 1); stencil++) {
        if (stencil) texture.surface.format = GX2_SURFACE_FORMAT_UINT_G8_X24;
        texture.viewNumMips = 1; texture.viewNumSlices = 1; texture.compMap = 0x00010203;
        GX2InitTextureRegs(&texture);
        Target target(width, height, stencil ? GX2_SURFACE_FORMAT_UINT_R32_G32_B32_A32 : RGBA32F);
        begin(target);
        bind(texelGroup);
        GX2SetPixelTexture(&texture, 0);
        GX2SetPixelSampler(&samplers[2], 0);
        static const float zero[4] = { 0, 0, 0, 0 }, one[4] = { 1, 1, 0, 0 };
        rectangle(target, 0, 0, width, height, zero, one);
        draw();
        // Only the channels that say something
        target.finish();
        const uint32_t keep = !stencil && (depth.surface.format & 0x3F) == 0x11 ? 2 : 1, pitch = target.buffer.surface.pitch;
        std::vector<uint32_t> words;
        for (uint32_t i = 0; i < width * height; i++) for (uint32_t k = 0; k < keep; k++)
            words.push_back(((uint32_t*)target.buffer.surface.image)[(i / width * pitch + i % width) * 4 + k]);
        record(name + (stencil ? "-s" : ""), words.data(), words.size() * 4);
    }
    waitGpu();
    if (!memory) give(texture.surface.image);
}

static void checkAnyDepths() {
    // The registers they go in, for some sizes
    Words regs, info;
    for (const DepthFormat &f : DEPTHS) for (int i = 0; i < 12; i++) {
        GX2DepthBuffer depth = {};
        depth.surface = describe(16 << (i / 2 % 4), i & 1 ? 256 : 100, GX2SurfaceFormat(f.format), GX2_SURFACE_USE_DEPTH_BUFFER, GX2_TILE_MODE_DEFAULT, GX2AAMode(i < 8 ? 0 : i - 9 > 0 ? 2 : 1));
        GX2CalcSurfaceSizeAndAlignment(&depth.surface);
        regs.all(depth.surface.imageSize, depth.surface.alignment, depth.surface.pitch, depth.surface.tileMode);
        depth.viewNumSlices = 1;
        GX2InitDepthBufferRegs(&depth);
        for (uint32_t v : depth.regs) info.add(v);
    }
    regs.save("depths-sizes");
    info.save("depths-info-regs"); // Just to look things up
    int number = 0;
    for (const DepthFormat &f : DEPTHS) {
        const bool hasStencil = f.format != 0x05 && f.format != 0x80E;
        auto start = [&](Target &colors, GX2DepthBuffer &depth, float clearTo, uint32_t seeds) {
            begin(colors);
            GX2SetDepthBuffer(&depth);
            GX2ClearDepthStencilEx(&depth, clearTo, 0x2A, hasStencil ? GX2_CLEAR_FLAGS_BOTH : GX2_CLEAR_FLAGS_DEPTH);
            GX2SetContextState(state);
            bind(valueGroup);
            seed = seeds + number;
        };
        const std::string name = std::string("depths-") + f.name + "-";
        number++;
        GX2DepthBuffer depth;
        // Shapes of any kind, with depths from 0 to 1, then ones that go outside
        for (int n = 0; n < 5; n++) {
            static const char *kinds[] = { "depth", "perspective", "weights", "weights-perspective", "weights-lines" };
            makeDepthOf(depth, f.format, 512, 512);
            Target colors(512, 512, RGBA8);
            start(colors, depth, n == 1 ? 0.3f : 1.0f, 0xDE000001 + n * 256);
            if (n == 1) GX2SetViewport(0, 0, 512, 512, 0.03125f, 0.96875f);
            writeDepth();
            shapes(colors, kinds[n]);
            draw(n == 4 ? GX2_PRIMITIVE_MODE_LINES : GX2_PRIMITIVE_MODE_TRIANGLES);
            saveDepth(name + std::to_string(n), depth);
            if (n == 0) saveDepth(name + "memory", depth, true);
            restart();
            give(depth.surface.image);
        }
        // Many small ones that are tested, with any stencil operations, and moved by any offset
        for (int samples = 0; samples < 3; samples++) {
            makeDepthOf(depth, f.format, 512, 512, GX2AAMode(samples));
            Target colors(512, 512, RGBA8, GX2AAMode(samples), true);
            GX2ClearColor(&colors.buffer, 0, 0, 0, 0);
            start(colors, depth, 0.5f, 0xDE010001 + samples * 256);
            for (int i = 0; i < 1024; i++) {
                const float z = rnd(4) ? rnd(1 << 16) / 65536.0f : ldexpf(1, -int(rnd(26))), tilt = ldexpf(rnd(256) / 256.0f, -int(rnd(12)));
                const float x = rnd(480), y = rnd(480), size = 4 + rnd(64);
                for (int k = 0; k < 3; k++) {
                    Corner c = place(colors, x + (k == 1) * size, y + (k == 2) * size, rnd(256) / 255.0f, rnd(256) / 255.0f, 1, 1, 1);
                    c.position[2] = std::min(z + (k ? tilt * rnd(256) / 256 : 0), 1.0f);
                    add(c);
                }
                const bool stencils = hasStencil && rnd(2);
                GX2SetStencilMask(rnd(256), rnd(256), rnd(256), 0xFF, 0xFF, 0);
                GX2SetDepthStencilControl(TRUE, rnd(4) != 0, GX2CompareFunction(rnd(8)), stencils, FALSE, GX2CompareFunction(rnd(8)), GX2StencilFunction(rnd(8)),
                    GX2StencilFunction(rnd(8)), GX2StencilFunction(rnd(8)), GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP);
                const BOOL moved = samples == 0 && rnd(2);
                GX2SetPolygonControl(GX2_FRONT_FACE_CCW, FALSE, FALSE, FALSE, GX2_POLYGON_MODE_TRIANGLE, GX2_POLYGON_MODE_TRIANGLE, moved, moved, FALSE);
                const float constant = int(rnd(65)) - 32.0f, factor = (int(rnd(33)) - 16) / 4.0f;
                GX2SetPolygonOffset(constant, factor, constant, factor, 0);
                draw();
            }
            GX2SetPolygonControl(GX2_FRONT_FACE_CCW, FALSE, FALSE, FALSE, GX2_POLYGON_MODE_TRIANGLE, GX2_POLYGON_MODE_TRIANGLE, FALSE, FALSE, FALSE);
            waitGpu();
            saveDepth(name + "tests-" + std::to_string(1 << samples), depth);
            rows(colors, name + "colors-" + std::to_string(1 << samples));
            restart();
            give(depth.surface.image);
        }
        // Points with any depth at all, by the vertices and then by the pixel shader, and cleared to some
        for (int own = 0; own < 2; own++) {
            static GX2PixelShader shader = [] {
                Code code;
                code.give(0, 0, 0, false);
                code.give(0, 61, 0, true, 0xFF9); // Its second value in red
                GX2PixelShader s = describePixel(code, 1, 1);
                s.regs.sq_pgm_exports_ps |= 1;
                s.regs.db_shader_control |= 1;
                return s;
            }();
            makeDepthOf(depth, f.format, 256, 256);
            Target colors(256, 256, RGBA8);
            start(colors, depth, 1.0f, 0xDE020001);
            GX2SetViewport(0, 0, 256, 256, -1.0f, 1.0f);
            writeDepth();
            if (own) GX2SetPixelShader(&shader);
            for (int i = 0; i < 65536; i++) {
                const float z = i & 1 ? mantissa(-1 - int(rnd(34))) : (i & 2 ? 1 : -1) * ldexpf(rnd(1 << 24) / float(1 << 24), i & 4 ? 2 : 0);
                Corner c = place(colors, i % 256 + 0.5f, i / 256 + 0.5f, 0, z, 0, 0);
                c.position[2] = own ? 0.25f : std::min(std::max(z, 0.0f), 1.0f);
                add(c);
            }
            draw(GX2_PRIMITIVE_MODE_POINTS);
            restart();
            saveDepth(name + (own ? "given" : "points"), depth);
            restart();
            give(depth.surface.image);
        }
        for (int i = 0; i < 24; i++) {
            static const float to[] = { 0, 1, 0.5f, -1, 2, 1e-30f, 1 / 3.0f, 0.99999994f };
            makeDepthOf(depth, f.format, 64, 64);
            const float value = i < 8 ? to[i] : mantissa(-1 - int(rnd(20)));
            GX2ClearDepthStencilEx(&depth, 0.25f, 0x5A, hasStencil ? GX2_CLEAR_FLAGS_BOTH : GX2_CLEAR_FLAGS_DEPTH);
            GX2ClearDepthStencilEx(&depth, value, 0xA7, hasStencil && i % 3 != 1 ? i % 3 ? GX2_CLEAR_FLAGS_STENCIL : GX2_CLEAR_FLAGS_BOTH : GX2_CLEAR_FLAGS_DEPTH);
            GX2SetContextState(state);
            saveDepth(name + "clear-" + std::to_string(i), depth);
            restart();
            give(depth.surface.image);
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Textures

static void checkRepeats() {
    // Textures of any size that repeat, mostly where they do, which is where the console adds up the sides apart. Kept in rows
    // and in tiles, and in every format that can be filtered
    static const int sizes[][2] = { { 768, 576 }, { 240, 160 }, { 854, 480 }, { 1920, 1080 }, { 47, 100 }, { 192, 256 }, { 256, 192 },
        { 3, 3 }, { 5, 6 }, { 12, 7 }, { 9, 24 }, { 40, 17 }, { 33, 20 }, { 48, 65 }, { 96, 80 }, { 129, 112 }, { 320, 136 }, { 384, 264 }, { 640, 528 } };
    const int count = std::size(sizes);
    static GX2Sampler samplers[4];
    for (int n = 0; n < 4; n++) {
        const GX2TexClampMode x = n == 1 ? GX2_TEX_CLAMP_MODE_MIRROR : n == 2 ? GX2_TEX_CLAMP_MODE_CLAMP : GX2_TEX_CLAMP_MODE_WRAP;
        GX2InitSampler(&samplers[n], x, n == 3 ? GX2_TEX_XY_FILTER_MODE_POINT : GX2_TEX_XY_FILTER_MODE_LINEAR);
        if (n == 2) GX2InitSamplerClamping(&samplers[n], x, GX2_TEX_CLAMP_MODE_WRAP, x);
    }
    for (int i = 0; i < count + KINDS * 2; i++) {
        // Other formats with two of the sizes
        const int kind = i < count ? 0 : (i - count) / 2, *size = sizes[i < count ? i : 6 + (i - count) % 2 * 5];
        seed = 0xFE9E0001 + i;
        Image image(size[0], size[1], texelKinds[kind].format), coordinates(128, 128, RGBA32F);
        anyTexels(image, kind, false);
        GX2Texture tiled = image.texture;
        tiled.surface.tileMode = GX2_TILE_MODE_DEFAULT;
        allocate(tiled.surface);
        GX2InitTextureRegs(&tiled);
        GX2CopySurface(&image.texture.surface, 0, 0, &tiled.surface, 0, 0);
        GX2SetContextState(state);
        GX2Invalidate(GX2_INVALIDATE_MODE_TEXTURE, tiled.surface.image, tiled.surface.imageSize);
        for (int y = 0; y < 128; y++) for (int x = 0; x < 128; x++) {
            float *v = coordinates.floats(x, y);
            const int near = y >> 1 & 3; // Both of a block of pixels are looked up at once
            for (int k = 0; k < 2; k++) {
                if (near & (1 << k)) v[k] = int(rnd(4)) - 1 + (int(rnd(2048)) - 1024) / 1024.0f / size[k];
                else v[k] = rnd(1 << 24) / float(1 << 22) - 1.5f;
            }
        }
        coordinates.done();
        for (int n = 0; n < (i < count ? 6 : 2); n++) {
            // Repeating in rows and then in tiles, the other ways, then without filtering
            if (n > 1 && i % 4 != n - 2) continue;
            Target target(128, 128, RGBA32F);
            begin(target);
            GX2SetPixelTexture(n & 1 ? &tiled : &image.texture, 1);
            GX2SetPixelSampler(&samplers[n < 2 ? 0 : std::min(n - 1, 3)], 1);
            drawImage(target, coordinates, lookupGroup);
            target.save("repeats-" + std::to_string(size[0]) + "x" + std::to_string(size[1]) + "-" + texelKinds[kind].name + "-" + std::to_string(n));
            restart();
        }
        waitGpu();
        give(tiled.surface.image);
    }
}

// In the library, but not in wut's headers
extern "C" {
void GX2SetGeometrySamplerBorderColor(uint32_t unit, float red, float green, float blue, float alpha);
uint32_t GX2GetSurfaceMipPitch(const GX2Surface *surface, uint32_t level);
uint32_t GX2GetSurfaceMipSliceSize(const GX2Surface *surface, uint32_t level);
void GX2SetComputeSampler(const GX2Sampler *sampler, uint32_t unit);
void GX2SetComputeSamplerBorderColor(uint32_t unit, float red, float green, float blue, float alpha);
void GX2SetComputeTexture(const GX2Texture *texture, uint32_t unit);
void GX2SetComputeUniformBlock(uint32_t location, uint32_t size, const void *data);
}

static GX2Sampler samplerOf(GX2TexClampMode x, GX2TexClampMode y, GX2TexClampMode z, bool linear, GX2TexZFilterMode depth = GX2_TEX_Z_FILTER_MODE_POINT,
        GX2TexMipFilterMode levels = GX2_TEX_MIP_FILTER_MODE_POINT) {
    GX2Sampler s;
    GX2InitSampler(&s, x, linear ? GX2_TEX_XY_FILTER_MODE_LINEAR : GX2_TEX_XY_FILTER_MODE_POINT);
    GX2InitSamplerClamping(&s, x, y, z);
    GX2InitSamplerZMFilter(&s, depth, levels);
    return s;
}

struct Layers {
    // A texture with slices or levels, each of which is copied from rows of its own
    GX2Texture texture = {};
    int kind;
    Layers(GX2SurfaceDim dim, uint32_t width, uint32_t height, uint32_t depth, uint32_t levels, int kind, bool rows = false) : kind(kind) {
        GX2Surface &s = texture.surface;
        s = describe(width, height, texelKinds[kind].format, GX2_SURFACE_USE_TEXTURE, rows ? GX2_TILE_MODE_LINEAR_ALIGNED : GX2_TILE_MODE_DEFAULT);
        s.dim = dim;
        s.depth = depth;
        s.mipLevels = levels;
        GX2CalcSurfaceSizeAndAlignment(&s);
        const uint32_t start = s.mipmapSize ? s.mipLevelOffset[0] : s.imageSize;
        s.image = take(start + s.mipmapSize, s.alignment);
        if (s.mipmapSize) s.mipmaps = (uint8_t*)s.image + start;
        memset(s.image, 0x5A, start + s.mipmapSize);
        DCFlushRange(s.image, start + s.mipmapSize);
        texture.viewNumMips = s.mipLevels;
        texture.viewNumSlices = dim == GX2_SURFACE_DIM_TEXTURE_CUBE ? 6 : depth;
        texture.compMap = 0x00010203;
        GX2InitTextureRegs(&texture);
    }
    ~Layers() { give(texture.surface.image); }
    Layers(const Layers&) = delete;
    uint32_t slices(uint32_t level) const {
        const GX2Surface &s = texture.surface;
        return s.dim == GX2_SURFACE_DIM_TEXTURE_3D ? std::max(s.depth >> level, 1u) : std::max(s.depth, 1u);
    }
    template <typename Fill> void each(Fill fill) {
        const GX2Surface &s = texture.surface;
        for (uint32_t level = 0; level < s.mipLevels; level++) for (uint32_t slice = 0; slice < slices(level); slice++) {
            Image image(std::max(s.width >> level, 1u), std::max(s.height >> level, 1u), s.format);
            fill(image, level, slice);
            DCFlushRange(image.texture.surface.image, image.texture.surface.imageSize);
            GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, image.texture.surface.image, image.texture.surface.imageSize);
            GX2CopySurface(&image.texture.surface, 0, 0, &texture.surface, level, slice);
            waitGpu();
        }
        GX2SetContextState(state);
        GX2Invalidate(GX2_INVALIDATE_MODE_TEXTURE, nullptr, 0xFFFFFFFF);
    }
    void any() { each([&](Image &image, uint32_t, uint32_t) { anyTexels(image, kind, false); }); }
};

// Reads places from one texture and what's there from another. How is the instruction, from AMD's documents
enum { FROM_PIXELS = 0x10, LEVEL_GIVEN = 0x11, LEVEL_MOVED = 0x12, FIRST_LEVEL = 0x13 };
static const GX2PixelShader &layerShader(int how, bool slices, bool direction, int bias = 0) {
    static std::map<int, GX2PixelShader> made;
    const int key = how | slices << 8 | direction << 9 | (bias & 0x7F) << 10;
    if (made.count(key)) return made[key];
    Code code;
    code.texture(FIRST_LEVEL, 0, 0, 1, 0);
    if (direction) {
        // As compilers do it: where it is on the face, from 1 to 2
        code.cube(2, 1);
        code.op(I_RECIP, 3, 0, R(2, 2));
        code.op(I_MAX, 3, 2, R(3, 0), { 3, 0, true, 0 }); // Without its sign
        code.op(I_MULADD, 4, 0, R(2, 1), R(3, 2), literal(1.5f)).op(I_MULADD, 4, 1, R(2, 0), R(3, 2), literal(1.5f)).op(I_MOV, 4, 2, R(2, 3)).op(I_MOV, 4, 3, R(1, 3));
        code.texture(how, 1, 1, 0, 4, 0x688, 0x688, bias, true);
    }
    else code.texture(how, 1, 1, 0, 1, 0x688, 0x688, bias, slices);
    code.give(0, 0, 0, true);
    return made[key] = describePixel(code, 1, 1);
}

static void readLayers(const std::string &name, const GX2Texture &texture, const GX2Sampler &sampler, Image &places, const GX2PixelShader &shader) {
    Target target(places.texture.surface.width, places.texture.surface.height, RGBA32F);
    begin(target);
    bind(lookupGroup);
    GX2SetPixelShader(&shader);
    GX2SetPixelTexture(&places.texture, 0);
    GX2SetPixelSampler(&samplers[2], 0);
    GX2SetPixelTexture(&texture, 1);
    GX2SetPixelSampler(&sampler, 1);
    static const float zero[4] = { 0, 0, 0, 0 }, one[4] = { 1, 1, 0, 0 };
    rectangle(target, 0, 0, target.buffer.surface.width, target.buffer.surface.height, zero, one);
    draw();
    target.save(name);
    restart();
}

static void anyPlaces(Image &places, const float (&sizes)[3], bool slices) {
    // Anywhere, some just next to where one of 64 steps ends, some to the edges, and some between two texels
    for (uint32_t y = 0; y < places.texture.surface.height; y++) for (uint32_t x = 0; x < places.texture.surface.width; x++) {
        float *v = places.floats(x, y);
        for (int k = 0; k < 3; k++) {
            const float size = sizes[k];
            const int how = rnd(4);
            if (how == 0) v[k] = rnd(1 << 24) / float(1 << 23) - 0.5f;
            else if (how == 1) v[k] = (int(rnd((size + 2) * 128)) / 128.0f - 1 + (rnd(2) ? 1 : -1) * mantissa(-10 - int(rnd(8)))) / size;
            else if (how == 2) v[k] = (int(rnd((size + 2) * 128)) / 128.0f - 1) / size;
            else v[k] = rnd(1 << 24) / float(1 << 24);
            if (slices && k == 2) v[k] = v[k] * size - 0.5f;
        }
        v[3] = 0;
    }
    places.done();
}

static void checkLayers() {
    // What they're described as, for any size, format and way to keep them, with and without levels
    Words sizes;
    seed = 0x1A7E0001;
    for (int i = 0; i < 600; i++) {
        static const GX2SurfaceFormat formats[] = { RGBA8, RGBA8, GX2_SURFACE_FORMAT_UNORM_R8, GX2_SURFACE_FORMAT_UNORM_R5_G6_B5, GX2_SURFACE_FORMAT_FLOAT_R32_G32,
            RGBA32F, GX2_SURFACE_FORMAT_UNORM_BC1, GX2_SURFACE_FORMAT_UNORM_BC3, GX2_SURFACE_FORMAT_UNORM_NV12 };
        static const GX2SurfaceUse uses[] = { GX2_SURFACE_USE_TEXTURE, GX2_SURFACE_USE_TEXTURE, GX2_SURFACE_USE_COLOR_BUFFER, GX2SurfaceUse(3) };
        const int format = rnd(std::size(formats)), dim = rnd(6);
        // Any mode there is, but the default for most
        GX2Surface s = describe(1 + rnd(1 << rnd(11)), 1 + rnd(1 << rnd(11)), formats[format], uses[rnd(4)], GX2TileMode(rnd(2) ? 0 : i < 300 ? 1 + rnd(4) : rnd(16)));
        s.dim = GX2SurfaceDim(dim);
        s.depth = dim < 2 ? 1 : dim == 3 ? 6 : 1 + rnd(1 << rnd(7));
        s.mipLevels = format == 8 ? 1 : 1 + rnd(12) * rnd(2);
        if (format == 8) s.dim = GX2_SURFACE_DIM_TEXTURE_2D, s.depth = 1;
        GX2CalcSurfaceSizeAndAlignment(&s);
        sizes.reg(s);
        for (uint32_t level = 0; level < s.mipLevels; level++) sizes.all(GX2GetSurfaceMipPitch(&s, level), GX2GetSurfaceMipSliceSize(&s, level));
    }
    sizes.save("layers-sizes");

    // Reading them, by all the ways to go past the edges
    static const struct { const char *name; GX2SurfaceDim dim; uint32_t width, height, depth; bool rows; } shapes[] = {
        { "3d", GX2_SURFACE_DIM_TEXTURE_3D, 32, 32, 16, false }, { "3d-odd", GX2_SURFACE_DIM_TEXTURE_3D, 37, 20, 7, false },
        { "3d-flat", GX2_SURFACE_DIM_TEXTURE_3D, 16, 16, 2, false }, { "3d-rows", GX2_SURFACE_DIM_TEXTURE_3D, 24, 12, 5, true },
        { "array", GX2_SURFACE_DIM_TEXTURE_2D_ARRAY, 32, 32, 9, false }, { "array-rows", GX2_SURFACE_DIM_TEXTURE_2D_ARRAY, 20, 33, 4, true },
        { "1d", GX2_SURFACE_DIM_TEXTURE_1D, 100, 1, 1, false }, { "1d-array", GX2_SURFACE_DIM_TEXTURE_1D_ARRAY, 64, 1, 12, false },
        { "cube", GX2_SURFACE_DIM_TEXTURE_CUBE, 32, 32, 6, false } };
    for (int i = 0; i < int(std::size(shapes)); i++) for (int kind = 0; kind < KINDS; kind++) {
        const auto &s = shapes[i];
        if (i && kind != 0 && kind != 8 && kind != 3) continue;
        seed = 0x1A7E1001 + i * 16 + kind;
        Layers layers(s.dim, s.width, s.height, s.depth, 1, kind, s.rows);
        layers.any();
        const bool deep = s.dim == GX2_SURFACE_DIM_TEXTURE_3D, faces = s.dim == GX2_SURFACE_DIM_TEXTURE_CUBE, slices = !deep && s.depth > 1;
        const float sides[3] = { float(s.width), float(s.height), float(s.depth) };
        const std::string name = std::string("layers-") + s.name + "-" + texelKinds[kind].name + "-";
        for (int n = 0; n < (deep ? 8 : 4); n++) {
            // Clamped, repeated, mirrored, and with a border; without and with filtering
            static const GX2TexClampMode modes[] = { GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_CLAMP_MODE_WRAP, GX2_TEX_CLAMP_MODE_MIRROR, GX2_TEX_CLAMP_MODE_CLAMP_BORDER };
            const GX2TexClampMode mode = modes[(n & 3) == 3 ? 3 : (n + kind) % 3];
            GX2Sampler sampler = samplerOf(mode, mode, mode, (n & 1) || n > 3, n > 3 ? GX2_TEX_Z_FILTER_MODE_LINEAR : GX2TexZFilterMode(n / 2 % 2));
            GX2InitSamplerBorderType(&sampler, GX2_TEX_BORDER_TYPE_WHITE);
            Image places(128, 128, RGBA32F);
            if (faces) {
                // Any direction, some to where two or three faces meet
                for (int y = 0; y < 128; y++) for (int x = 0; x < 128; x++) {
                    float *v = places.floats(x, y);
                    for (int k = 0; k < 3; k++) v[k] = (rnd(2) ? -1 : 1) * (rnd(4) ? mantissa(-int(rnd(4))) : 1.0f);
                    v[3] = 0;
                }
                places.done();
            }
            else anyPlaces(places, sides, slices);
            readLayers(name + std::to_string(n), layers.texture, sampler, places, layerShader(n & 1 ? FROM_PIXELS : FIRST_LEVEL, slices, faces));
        }
        if (faces) {
            // The places on each face as they are, on both sides of the edges
            for (int n = 0; n < 6; n++) {
                static const GX2TexClampMode modes[] = { GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_CLAMP_MODE_WRAP, GX2_TEX_CLAMP_MODE_MIRROR };
                Image places(128, 128, RGBA32F);
                for (int y = 0; y < 128; y++) for (int x = 0; x < 128; x++) {
                    float *v = places.floats(x, y);
                    v[0] = 0.75f + rnd(1 << 20) / float(1 << 20) * 1.5f;
                    v[1] = 0.75f + rnd(1 << 20) / float(1 << 20) * 1.5f;
                    v[2] = rnd(8) ? rnd(6) : int(rnd(64)) / 4.0f - 4;
                    v[3] = 0;
                }
                places.done();
                readLayers(name + "face-" + std::to_string(n), layers.texture, samplerOf(modes[n / 2], modes[n / 2], modes[n / 2], n & 1), places, layerShader(FIRST_LEVEL, true, false));
            }
        }
        if (slices && !faces) {
            // Only some of the slices
            GX2Texture some = layers.texture;
            some.viewFirstSlice = 1;
            some.viewNumSlices = 2;
            GX2InitTextureRegs(&some);
            Image places(128, 128, RGBA32F);
            anyPlaces(places, sides, true);
            readLayers(name + "some", some, samplerOf(GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_CLAMP_MODE_CLAMP, false), places, layerShader(FIRST_LEVEL, true, false));
        }
    }

    // Drawing to slices, clearing them, and reading that
    for (int i = 0; i < 3; i++) {
        seed = 0x1A7E3001 + i;
        static const GX2SurfaceDim dims[] = { GX2_SURFACE_DIM_TEXTURE_2D_ARRAY, GX2_SURFACE_DIM_TEXTURE_3D, GX2_SURFACE_DIM_TEXTURE_CUBE };
        Layers layers(dims[i], 64, 64, i == 2 ? 6 : 8, 1, 0);
        GX2ColorBuffer buffer = {};
        layers.any();
        buffer.surface = layers.texture.surface;
        buffer.surface.use = GX2SurfaceUse(GX2_SURFACE_USE_TEXTURE | GX2_SURFACE_USE_COLOR_BUFFER);
        for (int slice = 1; slice < 5; slice++) {
            buffer.viewFirstSlice = slice;
            buffer.viewNumSlices = slice == 4 ? 2 : 1;
            GX2InitColorBufferRegs(&buffer);
            if (!(slice & 1)) {
                GX2ClearColor(&buffer, 0.25f * slice, 0.5f, 0.75f, 1);
                GX2SetContextState(state);
                continue;
            }
            Target like(64, 64, RGBA8);
            begin(like);
            GX2SetColorBuffer(&buffer, GX2_RENDER_TARGET_0);
            bind(valueGroup);
            for (int k = 0; k < 24; k++) add(place(like, rnd(64), rnd(64), rnd(256) / 255.0f, rnd(256) / 255.0f, rnd(256) / 255.0f, rnd(256) / 255.0f));
            draw();
            restart();
        }
        GX2Invalidate(GX2InvalidateMode(GX2_INVALIDATE_MODE_COLOR_BUFFER | GX2_INVALIDATE_MODE_TEXTURE), layers.texture.surface.image, layers.texture.surface.imageSize);
        waitGpu();
        for (int slice = 0; slice < (i == 2 ? 6 : 8); slice++) {
            // Copied out as rows
            Target rows(64, 64, RGBA8);
            GX2CopySurface(&layers.texture.surface, 0, slice, &rows.buffer.surface, 0, 0);
            GX2SetContextState(state);
            rows.save("layers-drawn-" + std::to_string(i) + "-" + std::to_string(slice));
        }
        restart();
    }
}

static void checkPlanes() {
    // NV12, whose brightness is read as 8 bits and whose colors are pairs after that, with half the sides
    seed = 0x1A7E4001;
    for (int i = 0; i < 2; i++) {
        GX2Texture whole = {}, pairs = {};
        whole.surface = describe(i ? 128 : 100, i ? 64 : 52, GX2_SURFACE_FORMAT_UNORM_NV12, GX2_SURFACE_USE_TEXTURE, GX2_TILE_MODE_LINEAR_ALIGNED);
        allocate(whole.surface);
        whole.viewNumMips = whole.viewNumSlices = 1;
        whole.compMap = 0x00000005;
        for (uint32_t k = 0; k < whole.surface.imageSize / 4; k++) ((uint32_t*)whole.surface.image)[k] = rnd();
        DCFlushRange(whole.surface.image, whole.surface.imageSize);
        GX2InitTextureRegs(&whole);
        pairs.surface = describe(whole.surface.width / 2, whole.surface.height / 2, GX2_SURFACE_FORMAT_UNORM_R8_G8, GX2_SURFACE_USE_TEXTURE, GX2_TILE_MODE_LINEAR_ALIGNED);
        GX2CalcSurfaceSizeAndAlignment(&pairs.surface);
        pairs.surface.image = (uint8_t*)whole.surface.image + whole.surface.mipLevelOffset[0];
        pairs.viewNumMips = pairs.viewNumSlices = 1;
        pairs.compMap = 0x00010405;
        GX2InitTextureRegs(&pairs);
        GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, whole.surface.image, whole.surface.imageSize);
        const float sides[3] = { float(whole.surface.width), float(whole.surface.height), 1 };
        for (int n = 0; n < 4; n++) {
            Image places(128, 128, RGBA32F);
            anyPlaces(places, sides, false);
            readLayers("layers-nv12-" + std::to_string(i) + "-" + std::to_string(n), n & 1 ? pairs : whole,
                samplerOf(GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_CLAMP_MODE_CLAMP, n > 1), places, layerShader(FIRST_LEVEL, false, false));
        }
        give(whole.surface.image);
    }
}

static void checkCompute() {
    // What's set for compute shaders, as shaders for vertices read it: their textures, samplers and borders, one by one and together
    static GX2VertexShader shader;
    static bool made;
    if (!made) {
        // The value is where to read, and it gives what's there
        Code code;
        code.callFetch();
        code.texture(FIRST_LEVEL, 3, 5, 3, 2);
        code.give(1, Code::POSITION, 1, true);
        code.give(2, 0, 3, true);
        shader = describeVertex(code, 1);
        made = true;
    }
    seed = 0xC0390001;
    Image first(32, 32, RGBA8), second(32, 32, RGBA8);
    anyTexels(first, 0, false);
    anyTexels(second, 0, false);
    const GX2Sampler plain = samplerOf(GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_CLAMP_MODE_CLAMP, false);
    GX2Sampler other = samplerOf(GX2_TEX_CLAMP_MODE_CLAMP_BORDER, GX2_TEX_CLAMP_MODE_CLAMP_BORDER, GX2_TEX_CLAMP_MODE_CLAMP_BORDER, true);
    GX2InitSamplerBorderType(&other, GX2_TEX_BORDER_TYPE_VARIABLE);
    for (int n = 0; n < 6; n++) {
        Target target(64, 64, RGBA32F);
        begin(target);
        bind(valueGroup);
        GX2SetVertexShader(&shader);
        for (int i = 0; i < 4096; i++) {
            Corner c = place(target, i % 64 + 0.5f, i / 64 + 0.5f, rnd(1 << 24) / float(1 << 23) - 0.5f, rnd(1 << 24) / float(1 << 23) - 0.5f);
            add(c);
        }
        GX2SetVertexTexture(&first.texture, 3);
        GX2SetVertexSampler(&plain, 5);
        GX2SetVertexSamplerBorderColor(5, 0.25f, 0.5f, 0.75f, 1);
        if (n & 1) GX2SetComputeTexture(&second.texture, 3);
        if (n > 1) GX2SetComputeSampler(&other, 5);
        if (n > 3) GX2SetComputeSamplerBorderColor(5, 1, 0.125f, 0, 0.5f);
        draw(GX2_PRIMITIVE_MODE_POINTS);
        target.save("compute-" + std::to_string(n));
        restart();
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Levels

// Pixels in blocks of 2x2, each with a place and how it changes to the right and below. Kind is which of them do
static void blockPlaces(Image &places, int kind, float size) {
    for (uint32_t y = 0; y < places.texture.surface.height; y += 2) for (uint32_t x = 0; x < places.texture.surface.width; x += 2) {
        auto step = [&](int k) {
            // In texels: powers of 2, close to them, or any
            const float sign = rnd(2) ? 1 : -1, power = ldexpf(1, int(rnd(11)) - 2);
            const int how = rnd(4);
            return kind & (1 << k) ? sign * (how == 0 ? power : how == 1 ? power * (1 + (int(rnd(2001)) - 1000) / 65536.0f) : mantissa(int(rnd(11)) - 2)) / size : 0.0f;
        };
        const float right[2] = { step(0), step(1) }, down[2] = { step(2), step(3) }, at[2] = { rnd(1 << 20) / float(1 << 20), rnd(1 << 20) / float(1 << 20) };
        const float more = kind & 16 ? step(0) : 0; // The last pixel doesn't have to be where the others say
        for (int i = 0; i < 4; i++) {
            float *v = places.floats(x + (i & 1), y + (i >> 1));
            for (int k = 0; k < 2; k++) v[k] = at[k] + (i & 1) * right[k] + (i >> 1) * down[k] + (i == 3) * more;
            v[2] = rnd(1 << 20) / float(1 << 20);
            v[3] = 0;
        }
    }
    places.done();
}

static void checkSamplerWords() {
    // The words that all the settings go in
    Words words;
    seed = 0x1E7E0001;
    for (int i = 0; i < 400; i++) {
        GX2Sampler s;
        GX2InitSampler(&s, GX2TexClampMode(rnd(8)), GX2TexXYFilterMode(rnd(3)));
        words.reg(s);
        auto any = [&](float most) { return i < 100 ? (int(rnd(257)) - 128) / 128.0f * most : (rnd(2) ? 1 : -1) * mantissa(int(rnd(16)) - 9); };
        GX2InitSamplerXYFilter(&s, GX2TexXYFilterMode(rnd(3)), GX2TexXYFilterMode(rnd(3)), GX2TexAnisoRatio(rnd(5)));
        words.reg(s);
        GX2InitSamplerZMFilter(&s, GX2TexZFilterMode(rnd(3)), GX2TexMipFilterMode(rnd(3)));
        const float least = any(20), most = any(20), bias = any(40);
        GX2InitSamplerLOD(&s, least, most, bias);
        words.reg(s);
        words.all(least, most, bias);
        const float turn = any(4);
        const BOOL minor = rnd(2);
        GX2InitSamplerLODAdjust(&s, turn, minor);
        words.reg(s);
        words.all(turn, minor);
        GX2InitSamplerFilterAdjust(&s, rnd(2), GX2TexMipPerfMode(rnd(8)), GX2TexZPerfMode(rnd(4)));
        words.reg(s);
    }
    words.save("levels-samplers");
}

static void checkLevels(uint32_t seeds) {
    // A texture that says which level it is, and one where its places are too, so that what comes out tells how much of each was read
    Layers numbers(GX2_SURFACE_DIM_TEXTURE_2D, 256, 256, 1, 9, 8), wide(GX2_SURFACE_DIM_TEXTURE_2D, 512, 64, 1, 10, 8), many(GX2_SURFACE_DIM_TEXTURE_2D, 256, 256, 1, 9, 8);
    for (Layers *l : { &numbers, &wide, &many }) l->each([&](Image &image, uint32_t level, uint32_t) {
        const GX2Surface &s = image.texture.surface;
        for (uint32_t y = 0; y < s.height; y++) for (uint32_t x = 0; x < s.width; x++) {
            const float across = (x + 0.5f) / s.width, down = (y + 0.5f) / s.height, v[4] = { float(level), l == &many ? across : 0, l == &many ? down : 0, l == &many ? across * across : 1 };
            for (int k = 0; k < 4; k++) image.floats(x, y)[k] = bits(__builtin_bswap32(bits(v[k])));
        }
    });
    const GX2TexClampMode clamp = GX2_TEX_CLAMP_MODE_CLAMP, wrap = GX2_TEX_CLAMP_MODE_WRAP;
    // Which level comes from how the place changes
    static const int kinds[] = { 1, 4, 8, 5, 9, 15, 31 };
    for (int n = 0; n < 14; n++) {
        const Layers &from = n & 1 ? wide : numbers;
        seed = seeds + 0x1E7E1001 + n;
        Image places(256, 256, RGBA32F);
        blockPlaces(places, kinds[n / 2], from.texture.surface.width);
        readLayers("levels-from-" + std::to_string(n), from.texture, samplerOf(wrap, wrap, wrap, false, GX2_TEX_Z_FILTER_MODE_POINT, GX2_TEX_MIP_FILTER_MODE_LINEAR),
            places, layerShader(FROM_PIXELS, false, false));
    }
    // Levels that are given: every step, to both sides of them, past the ends, moved and limited, with the nearest or between two
    for (int n = 0; n < 16; n++) {
        seed = seeds + 0x1E7E2001 + n;
        Image places(128, 128, RGBA32F);
        for (int y = 0; y < 128; y++) for (int x = 0; x < 128; x++) {
            float *v = places.floats(x, y);
            v[0] = v[1] = 0.5f;
            v[2] = 0;
            v[3] = (y * 128 + x) / 1024.0f - 3 + (rnd(3) ? 0 : (rnd(2) ? 1 : -1) * mantissa(-12 - int(rnd(6))));
        }
        places.done();
        GX2Sampler sampler = samplerOf(clamp, clamp, clamp, false, GX2_TEX_Z_FILTER_MODE_POINT, GX2TexMipFilterMode(n & 1 ? 1 : 2));
        if (n / 2 % 4 == 1) GX2InitSamplerLOD(&sampler, 1.3f, 5.7f, 0);
        if (n / 2 % 4 == 2) GX2InitSamplerLOD(&sampler, 0, 13, 0.71f);
        if (n / 2 % 4 == 3) GX2InitSamplerLOD(&sampler, 2.21f, 4.5f, -1.37f);
        if (n == 15) GX2InitSamplerZMFilter(&sampler, GX2_TEX_Z_FILTER_MODE_NONE, GX2_TEX_MIP_FILTER_MODE_NONE);
        GX2Texture some = numbers.texture;
        if (n > 7) {
            some.viewFirstMip = 1 + n / 2 % 3;
            some.viewNumMips = 9 - some.viewFirstMip - n % 3;
            GX2InitTextureRegs(&some);
        }
        readLayers("levels-given-" + std::to_string(n), some, sampler, places, layerShader(LEVEL_GIVEN, false, false));
    }
    // Moved by the shader, one way or the other, and by the instruction
    for (int n = 0; n < 6; n++) {
        seed = seeds + 0x1E7E3001 + n;
        Image places(128, 128, RGBA32F);
        blockPlaces(places, 15, 256);
        for (int y = 0; y < 128; y++) for (int x = 0; x < 128; x++) {
            uint32_t &w = ((uint32_t*)places.floats(x, y))[3];
            w = __builtin_bswap32(bits((int(rnd(2049)) - 1024) / 256.0f));
        }
        DCFlushRange(places.texture.surface.image, places.texture.surface.imageSize);
        GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, places.texture.surface.image, places.texture.surface.imageSize);
        GX2Sampler sampler = samplerOf(wrap, wrap, wrap, false, GX2_TEX_Z_FILTER_MODE_POINT, GX2_TEX_MIP_FILTER_MODE_LINEAR);
        if (n > 3) GX2InitSamplerLOD(&sampler, 0.4f, 7.3f, 0.33f);
        readLayers("levels-moved-" + std::to_string(n), numbers.texture, sampler, places, layerShader(n & 1 ? LEVEL_MOVED : FROM_PIXELS, false, false, n < 2 ? 0 : n < 4 ? 13 : -21));
    }
    // Which of the two filters is used, on the first level and others
    for (int n = 0; n < 6; n++) {
        seed = seeds + 0x1E7E4001 + n;
        Image places(256, 256, RGBA32F);
        for (int y = 0; y < 256; y++) for (int x = 0; x < 256; x++) {
            float *v = places.floats(x, y);
            v[0] = rnd(1 << 24) / float(1 << 24);
            v[1] = rnd(1 << 24) / float(1 << 24);
            v[2] = 0;
            v[3] = rnd(2) ? (int(rnd(257)) - 128) / 64.0f : (rnd(2) ? 1 : -1) * mantissa(-int(rnd(20)));
        }
        places.done();
        GX2Sampler sampler = samplerOf(clamp, clamp, clamp, false, GX2_TEX_Z_FILTER_MODE_POINT, GX2TexMipFilterMode(n % 3));
        GX2InitSamplerXYFilter(&sampler, GX2TexXYFilterMode(n < 3), GX2TexXYFilterMode(n > 2), GX2_TEX_ANISO_RATIO_NONE);
        if (n == 5) GX2InitSamplerLOD(&sampler, 0, 13, 0.5f);
        readLayers("levels-filters-" + std::to_string(n), many.texture, sampler, places, layerShader(LEVEL_GIVEN, false, false));
    }
    // Anisotropic ones, of every ratio, and with what else can be set for them
    for (int n = 0; n < 16; n++) {
        seed = seeds + 0x1E7E5001 + n;
        Image places(128, 128, RGBA32F);
        blockPlaces(places, n & 1 ? 15 : 9, 256);
        GX2Sampler sampler = samplerOf(wrap, wrap, wrap, true, GX2_TEX_Z_FILTER_MODE_POINT, GX2TexMipFilterMode(1 + n / 4 % 2));
        GX2InitSamplerXYFilter(&sampler, GX2TexXYFilterMode(n / 8 % 2), GX2TexXYFilterMode(n / 8 % 2), GX2TexAnisoRatio(1 + n / 2 % 4));
        readLayers("levels-aniso-" + std::to_string(n), many.texture, sampler, places, layerShader(FROM_PIXELS, false, false));
    }
    for (int n = 0; n < 12; n++) {
#ifdef GUEST_GPU
        if (n % 6 == 5) continue;
#endif
        seed = seeds + 0x1E7E6001 + n / 6;
        Image places(128, 128, RGBA32F);
        blockPlaces(places, n < 6 ? 15 : 9, 256);
        GX2Sampler sampler = samplerOf(wrap, wrap, wrap, true, GX2_TEX_Z_FILTER_MODE_POINT, GX2_TEX_MIP_FILTER_MODE_LINEAR);
        const int what = n % 6;
        if (what < 3) GX2InitSamplerXYFilter(&sampler, GX2_TEX_XY_FILTER_MODE_LINEAR, GX2_TEX_XY_FILTER_MODE_LINEAR, GX2_TEX_ANISO_RATIO_8_TO_1);
        if (what == 0) GX2InitSamplerLODAdjust(&sampler, 1.0f, FALSE);
        if (what == 1) GX2InitSamplerLODAdjust(&sampler, 0, TRUE);
        if (what == 2) GX2InitSamplerFilterAdjust(&sampler, TRUE, GX2TexMipPerfMode(0), GX2TexZPerfMode(0));
        if (what == 3) GX2InitSamplerFilterAdjust(&sampler, TRUE, GX2TexMipPerfMode(0), GX2TexZPerfMode(0));
        if (what == 4) GX2InitSamplerFilterAdjust(&sampler, FALSE, GX2TexMipPerfMode(4), GX2TexZPerfMode(2));
        if (what == 5) GX2InitSamplerXYFilter(&sampler, GX2_TEX_XY_FILTER_MODE_BICUBIC, GX2_TEX_XY_FILTER_MODE_BICUBIC, GX2_TEX_ANISO_RATIO_NONE);
        readLayers("levels-info-" + std::to_string(n), many.texture, sampler, places, layerShader(FROM_PIXELS, false, false));
    }
    // The level that the GPU works out for each block, which one of its instructions gives
    for (int n = 0; n < 14; n++) {
        const Layers &from = n & 1 ? wide : numbers;
        seed = seeds + 0x1E7E1001 + n; // The same places as in levels-from
        Image places(256, 256, RGBA32F);
        blockPlaces(places, kinds[n / 2], from.texture.surface.width);
        GX2Sampler sampler = samplerOf(wrap, wrap, wrap, false, GX2_TEX_Z_FILTER_MODE_POINT, GX2_TEX_MIP_FILTER_MODE_LINEAR);
        readLayers("levels-info-level-" + std::to_string(n), from.texture, sampler, places, layerShader(6, false, false));
        if (n > 9) {
            GX2InitSamplerXYFilter(&sampler, GX2_TEX_XY_FILTER_MODE_LINEAR, GX2_TEX_XY_FILTER_MODE_LINEAR, GX2TexAnisoRatio(1 + n % 4));
            readLayers("levels-info-aniso-" + std::to_string(n), from.texture, sampler, places, layerShader(6, false, false));
        }
    }
}

enum { LEVEL_ALONE = 6, FIRST_COMPARED = 0x1B, PIXELS_COMPARED = 0x18 };
static void anyDirections(Image &places, bool near) {
    // A direction for each block of pixels and a bit away from it, or one for each pixel
    float middle[3] = {};
    for (uint32_t y = 0; y < places.texture.surface.height; y += 2) for (uint32_t x = 0; x < places.texture.surface.width; x += 2) {
        for (float &m : middle) m = (rnd(2) ? 1 : -1) * (rnd(256) / 256.0f + 0.01f);
        for (int i = 0; i < 4; i++) {
            float *v = places.floats(x + (i & 1), y + (i >> 1));
            for (int k = 0; k < 3; k++) v[k] = near ? middle[k] + (int(rnd(1025)) - 512) / 4096.0f : (rnd(2) ? 1 : -1) * (rnd(256) / 256.0f + 0.01f);
            v[3] = rnd(1025) / 1024.0f;
        }
    }
    places.done();
}

static void askLevels() {
    // The level itself, for textures of any shape: with 3 coordinates, sizes that aren't powers of 2, faces that are opposite, and biases
    static const struct { GX2SurfaceDim dim; uint32_t width, height, depth, levels; } shapes[] = { { GX2_SURFACE_DIM_TEXTURE_3D, 64, 64, 16, 7 },
        { GX2_SURFACE_DIM_TEXTURE_3D, 32, 32, 32, 6 }, { GX2_SURFACE_DIM_TEXTURE_3D, 40, 24, 9, 6 }, { GX2_SURFACE_DIM_TEXTURE_3D, 100, 60, 20, 7 },
        { GX2_SURFACE_DIM_TEXTURE_2D, 100, 60, 1, 7 }, { GX2_SURFACE_DIM_TEXTURE_2D, 333, 17, 1, 9 }, { GX2_SURFACE_DIM_TEXTURE_2D, 5, 200, 1, 8 },
        { GX2_SURFACE_DIM_TEXTURE_2D, 1000, 700, 1, 1 }, { GX2_SURFACE_DIM_TEXTURE_CUBE, 32, 32, 6, 6 }, { GX2_SURFACE_DIM_TEXTURE_CUBE, 64, 64, 6, 7 } };
    const GX2TexClampMode wrap = GX2_TEX_CLAMP_MODE_WRAP;
    for (int i = 0; i < int(std::size(shapes)); i++) {
        const auto &s = shapes[i];
        const bool solid = s.dim == GX2_SURFACE_DIM_TEXTURE_3D, cube = s.dim == GX2_SURFACE_DIM_TEXTURE_CUBE;
        Layers layers(s.dim, s.width, s.height, s.depth, s.levels, 0);
        for (int n = 0; n < (solid ? 6 : 3); n++) {
            seed = 0xA5C10001 + i * 16 + n;
            Image places(256, 256, RGBA32F);
            if (cube) anyDirections(places, n == 1);
            else {
                blockPlaces(places, n % 3 ? 15 : 9, s.width);
                if (solid) {
                    // The third one's steps too, of the same kinds, and at times the only ones or as long as another
                    for (uint32_t y = 0; y < 256; y += 2) for (uint32_t x = 0; x < 256; x += 2) {
                        float step[2], start = rnd(1 << 20) / float(1 << 20);
                        for (float &v : step) {
                            const float power = ldexpf(1, int(rnd(9)) - 3);
                            const int how = rnd(4);
                            v = (rnd(2) ? 1 : -1) * (how == 0 ? 0 : how == 1 ? power : how == 2 ? power * (1 + (int(rnd(2001)) - 1000) / 65536.0f) : mantissa(int(rnd(9)) - 3)) / s.depth;
                        }
                        for (int k = 0; k < 4; k++) ((uint32_t*)places.floats(x + (k & 1), y + (k >> 1)))[2] = __builtin_bswap32(bits(start + (k & 1) * step[0] + (k >> 1) * step[1]));
                    }
                    DCFlushRange(places.texture.surface.image, places.texture.surface.imageSize);
                    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, places.texture.surface.image, places.texture.surface.imageSize);
                }
            }
            GX2Sampler sampler = samplerOf(wrap, wrap, wrap, false, GX2_TEX_Z_FILTER_MODE_POINT, GX2_TEX_MIP_FILTER_MODE_LINEAR);
            if (n % 3 == 2) GX2InitSamplerLOD(&sampler, 0.4f, 4.3f, 0.33f);
            readLayers("levels-ask-" + std::to_string(i) + "-" + std::to_string(n), layers.texture, sampler, places, layerShader(LEVEL_ALONE, false, cube, n % 3 == 2 ? 13 : 0));
        }
    }
    // Every way to read fewer levels, or fewer slices, for speed
    Layers flat(GX2_SURFACE_DIM_TEXTURE_2D, 256, 256, 1, 9, 8), deep(GX2_SURFACE_DIM_TEXTURE_3D, 32, 32, 32, 6, 8);
    for (Layers *l : { &flat, &deep }) l->each([&](Image &image, uint32_t level, uint32_t slice) {
        const GX2Surface &s = image.texture.surface;
        for (uint32_t y = 0; y < s.height; y++) for (uint32_t x = 0; x < s.width; x++) {
            float *v = image.floats(x, y);
            v[0] = level;
            v[1] = slice;
            v[2] = x;
            v[3] = 1;
        }
        image.done();
    });
    for (int n = 0; n < 24; n++) {
        // Of levels, of slices, then of both with a filter between texels too
        const int mip = n < 8 ? n : n < 12 ? 0 : n % 8, z = n < 8 ? 0 : n % 4;
        seed = 0xA5C20001 + n;
        Image places(128, 128, RGBA32F);
        for (int y = 0; y < 128; y++) for (int x = 0; x < 128; x++) {
            float *v = places.floats(x, y);
            for (int k = 0; k < 3; k++) v[k] = rnd(1 << 14) / float(1 << 14);
            v[3] = rnd(6 * 64) / 64.0f;
        }
        places.done();
        GX2Sampler sampler = samplerOf(wrap, wrap, wrap, n > 15, n < 8 ? GX2_TEX_Z_FILTER_MODE_POINT : GX2_TEX_Z_FILTER_MODE_LINEAR, GX2_TEX_MIP_FILTER_MODE_LINEAR);
        GX2InitSamplerFilterAdjust(&sampler, FALSE, GX2TexMipPerfMode(mip), GX2TexZPerfMode(z));
        readLayers("levels-ask-perf-" + std::to_string(n), (n < 8 ? flat : deep).texture, sampler, places, layerShader(LEVEL_GIVEN, false, false));
    }
}

static void askCubes() {
    // Comparing depths with faces of cubes, near their corners as well
    static const int kinds[] = { 3, 6, 5 };
    for (int i = 0; i < 3; i++) {
        seed = 0xA5C30001 + i;
        Layers layers(GX2_SURFACE_DIM_TEXTURE_CUBE, 4, 4, 6, 1, kinds[i]);
        layers.any();
        for (int n = 0; n < 4; n++) {
            Image places(128, 128, RGBA32F);
            anyDirections(places, false);
            if (n > 1) {
                // Right at the corners
                for (uint32_t y = 0; y < 128; y++) for (uint32_t x = 0; x < 128; x++) for (int k = 0; k < 3; k++)
                    ((uint32_t*)places.floats(x, y))[k] = __builtin_bswap32(bits((rnd(2) ? 1 : -1) * (1 - rnd(1024) / 4096.0f)));
                DCFlushRange(places.texture.surface.image, places.texture.surface.imageSize);
                GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, places.texture.surface.image, places.texture.surface.imageSize);
            }
            GX2Sampler sampler = samplerOf(GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_CLAMP_MODE_CLAMP, true);
            GX2InitSamplerDepthCompare(&sampler, n & 1 ? GX2_COMPARE_FUNC_GREATER : GX2_COMPARE_FUNC_LEQUAL);
            readLayers("levels-ask-cube-" + std::to_string(i) + "-" + std::to_string(n), layers.texture, sampler, places, layerShader(FIRST_COMPARED, false, true));
        }
    }
}

static void askFlat() {
    // Values that don't change over a primitive, whose vertex they come from in each kind, also in ones that are cut
    static GX2PixelShader shader;
    if (!shader.size) {
        Code code;
        code.give(0, 0, 0, true);
        shader = describePixel(code, 1, 1);
        shader.regs.spi_ps_input_cntls[0] |= 1 << 10;
    }
    static const int modes[] = { 1, 2, 3, 4, 5, 6, 18, 19, 20 };
    for (int mode : modes) for (int n = 0; n < 2; n++) {
        seed = 0xA5C50001 + mode * 4 + n;
        Target target(128, 128, RGBA32F);
        begin(target);
        bind(valueGroup);
        GX2SetPixelShader(&shader);
        if (mode == 1) GX2SetPointSize(9, 9);
        if (mode == 2 || mode == 3 || mode == 18) GX2SetLineWidth(3);
        for (int k = 0; k < (n ? 6 : 1); k++) {
            const int count = mode == 1 ? 12 : mode == 4 ? 12 : 8;
            for (int i = 0; i < count; i++) {
                // In a zigzag so that all are seen, then anywhere, with some behind the eye
                const float x = n ? rnd(1 << 15) / 256.0f : 8 + i / 2 * 32 + rnd(256) / 64.0f, y = n ? rnd(1 << 15) / 256.0f : 8 + ((i & 1) ^ (mode == 19 && (i & 2))) * 100 + rnd(256) / 64.0f;
                Corner c = place(target, x, y, i, k, rnd(1 << 24) / float(1 << 24), mode);
                const float w = n ? (rnd(5) ? 1 + rnd(256) / 64.0f : -0.25f) : 1;
                for (float &v : c.position) v *= w;
                add(c);
            }
            draw(GX2PrimitiveMode(mode));
        }
        target.save("levels-ask-flat-" + std::to_string(mode) + "-" + std::to_string(n));
        GX2SetPointSize(1, 1);
        GX2SetLineWidth(1);
        restart();
    }
}

static void askRegisters() {
    // Registers past the ones that a shader has: written, then read by the next instruction, as what the last one gave and by another
    for (int n = 0; n < 4; n++) {
        Code code;
        code.op(I_MOV, 1, 0, literal(0.25f)).op(I_MOV, 1, 1, literal(0.5f)).op(I_MOV, 1, 2, literal(0.75f)).op(I_MOV, 1, 3, ONE);
        for (int k = 0; k < 4; k++) code.op(I_MOV, 6, k, literal(2.0f + k));
        if (n < 2) for (int k = 0; k < 4; k++) code.op(I_ADD, 2, k, R(n ? 6 : 1, k), R(6, (k + 1) % 4));
        else for (int k = 0; k < 4; k++) code.op(I_MOV, 6, k, literal(3.0f + k)).op(I_ADD, 2, k, { 254, uint32_t(k), false, 0 }, ONE);
        code.give(0, 0, n == 3 ? 6 : 2, true);
        code.gprs = 3;
        const GX2PixelShader shader = describePixel(code, 1, 1);
        seed = 0xA5C40001 + n;
        Target target(32, 32, RGBA32F);
        begin(target);
        bind(valueGroup);
        GX2SetPixelShader(&shader);
        static const float from[4] = { 0, 0, 1, 2 }, to[4] = { 1, 1, 3, 4 };
        rectangle(target, 0, 0, 32, 32, from, to);
        draw();
        target.save("levels-ask-registers-" + std::to_string(n));
        restart();
    }
}

static void checkLevelSums(uint32_t seeds) {
    // How two levels, with one or two slices each, add up in every format; then levels of any shape
    for (int i = 0; i < KINDS * 3; i++) {
        const int kind = i / 3, what = i % 3;
        seed = seeds + 0x1E7E7001 + i;
        Layers layers(what ? GX2_SURFACE_DIM_TEXTURE_3D : GX2_SURFACE_DIM_TEXTURE_2D, 64, 64, what ? 16 : 1, 5, kind);
        layers.any();
        Image places(128, 128, RGBA32F);
        const float sides[3] = { 64, 64, 16 };
        anyPlaces(places, sides, false);
        for (int y = 0; y < 128; y++) for (int x = 0; x < 128; x++) ((uint32_t*)places.floats(x, y))[3] = __builtin_bswap32(bits(rnd(4 * 256) / 256.0f));
        DCFlushRange(places.texture.surface.image, places.texture.surface.imageSize);
        GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, places.texture.surface.image, places.texture.surface.imageSize);
        // In between levels at texels, then at any place, and with slices
        readLayers("levels-sums-" + std::string(texelKinds[kind].name) + "-" + std::to_string(what), layers.texture,
            samplerOf(GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_CLAMP_MODE_CLAMP, what != 1, what == 2 ? GX2_TEX_Z_FILTER_MODE_LINEAR : GX2_TEX_Z_FILTER_MODE_POINT,
                GX2_TEX_MIP_FILTER_MODE_LINEAR), places, layerShader(LEVEL_GIVEN, false, false));
    }
    static const struct { GX2SurfaceDim dim; uint32_t width, height, depth, levels; } shapes[] = { { GX2_SURFACE_DIM_TEXTURE_2D, 100, 60, 1, 7 },
        { GX2_SURFACE_DIM_TEXTURE_2D, 333, 17, 1, 9 }, { GX2_SURFACE_DIM_TEXTURE_2D, 5, 200, 1, 8 }, { GX2_SURFACE_DIM_TEXTURE_3D, 40, 24, 9, 6 },
        { GX2_SURFACE_DIM_TEXTURE_2D_ARRAY, 48, 48, 5, 6 }, { GX2_SURFACE_DIM_TEXTURE_CUBE, 32, 32, 6, 6 }, { GX2_SURFACE_DIM_TEXTURE_1D, 200, 1, 1, 8 } };
    for (int i = 0; i < int(std::size(shapes)); i++) {
        const auto &s = shapes[i];
        seed = seeds + 0x1E7E8001 + i;
        Layers layers(s.dim, s.width, s.height, s.depth, s.levels, 0);
        layers.any();
        const bool faces = s.dim == GX2_SURFACE_DIM_TEXTURE_CUBE, slices = s.dim == GX2_SURFACE_DIM_TEXTURE_2D_ARRAY;
        for (int n = 0; n < 4; n++) {
            Image places(128, 128, RGBA32F);
            blockPlaces(places, 15, s.width);
            for (int y = 0; y < 128; y++) for (int x = 0; x < 128; x++) {
                uint32_t *w = (uint32_t*)places.floats(x, y);
                const int block = (y / 2 * 64 + x / 2);
                if (slices) w[2] = __builtin_bswap32(bits(float(block % 6)));
                if (faces) for (int k = 0; k < 3; k++) { // A direction for each block, and a bit away from it
                    static float middle[3];
                    if (!(x & 1) && !(y & 1)) middle[k] = (rnd(2) ? 1 : -1) * (rnd(256) / 256.0f + 0.01f);
                    w[k] = __builtin_bswap32(bits(middle[k] + (int(rnd(1025)) - 512) / 4096.0f));
                }
                w[3] = __builtin_bswap32(bits(rnd(7 * 64) / 64.0f));
            }
            DCFlushRange(places.texture.surface.image, places.texture.surface.imageSize);
            GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, places.texture.surface.image, places.texture.surface.imageSize);
            const GX2TexClampMode mode = n & 1 ? GX2_TEX_CLAMP_MODE_MIRROR : GX2_TEX_CLAMP_MODE_WRAP;
            readLayers("levels-shape-" + std::to_string(i) + "-" + std::to_string(n), layers.texture,
                samplerOf(mode, mode, mode, n & 1, GX2_TEX_Z_FILTER_MODE_POINT, GX2_TEX_MIP_FILTER_MODE_POINT), places, layerShader(n > 1 ? FROM_PIXELS : LEVEL_GIVEN, slices, faces));
        }
    }

    // Drawing to levels, and reading what's there
    Layers layers(GX2_SURFACE_DIM_TEXTURE_2D, 128, 128, 1, 8, 0);
    layers.any();
    for (uint32_t level = 0; level < 5; level++) {
        seed = seeds + 0x1E7E9001 + level;
        GX2ColorBuffer buffer = {};
        buffer.surface = layers.texture.surface;
        buffer.surface.use = GX2SurfaceUse(GX2_SURFACE_USE_TEXTURE | GX2_SURFACE_USE_COLOR_BUFFER);
        buffer.viewMip = level;
        buffer.viewNumSlices = 1;
        GX2InitColorBufferRegs(&buffer);
        Target rows(128 >> level, 128 >> level, RGBA8);
        begin(rows);
        GX2SetColorBuffer(&buffer, GX2_RENDER_TARGET_0);
        bind(valueGroup);
        for (int k = 0; k < 24; k++) add(place(rows, rnd(128 >> level), rnd(128 >> level), rnd(256) / 255.0f, rnd(256) / 255.0f, rnd(256) / 255.0f, rnd(256) / 255.0f));
        draw();
        GX2Invalidate(GX2InvalidateMode(GX2_INVALIDATE_MODE_COLOR_BUFFER | GX2_INVALIDATE_MODE_TEXTURE), nullptr, 0xFFFFFFFF);
        waitGpu();
        GX2CopySurface(&layers.texture.surface, level, 0, &rows.buffer.surface, 0, 0);
        GX2SetContextState(state);
        rows.save("levels-drawn-" + std::to_string(level));
        restart();
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Stream out and geometry shaders

struct StreamBuffer { uint32_t size; void *data; uint32_t stride; GX2RBuffer buffer; void *context; };
extern "C" {
void GX2SetStreamOutBuffer(uint32_t number, const StreamBuffer *buffer);
void GX2SetStreamOutContext(uint32_t number, const StreamBuffer *buffer, uint32_t mode);
void GX2SaveStreamOutContext(uint32_t number, const StreamBuffer *buffer);
void GX2DrawStreamOut(GX2PrimitiveMode mode, const StreamBuffer *buffer);
}
static void uniformMode() { GX2SetShaderModeEx(GX2_SHADER_MODE_UNIFORM_REGISTER, 48, 64, 0, 0, 200, 192); }
static void geometryMode() { GX2SetShaderModeEx(GX2_SHADER_MODE_GEOMETRY_SHADER, 44, 32, 64, 48, 76, 176); }

struct Stream { // A buffer that vertices are written to, with something in it to see what isn't
    static const uint32_t FILL = 0xA5A5A5A5;
    StreamBuffer info = {};
    Stream(uint32_t size, uint32_t stride) {
        info.size = size;
        info.stride = stride;
        info.data = take(size + 0x100, 0x100);
        info.context = memalign(0x40, 0x40);
        memset(info.data, 0xA5, size + 0x100);
        memset(info.context, 0xA5, 0x40);
        DCFlushRange(info.data, size + 0x100);
        DCFlushRange(info.context, 0x40);
    }
    ~Stream() { give(info.data); free(info.context); }
    Stream(const Stream&) = delete;
    void save(const std::string &name) {
        GX2Invalidate(GX2_INVALIDATE_MODE_STREAM_OUT_BUFFER, info.data, info.size);
        waitGpu();
        DCInvalidateRange(info.data, info.size + 0x100);
        DCInvalidateRange(info.context, 0x40);
        record(name, info.data, info.size + 0x100);
        record(name + "-at", info.context, 0x40);
    }
};

static void someVertices(Target &target, int count) {
    for (int i = 0; i < count; i++) add(place(target, rnd(256) / 4.0f, rnd(256) / 4.0f, i, rnd(1 << 24) / float(1 << 24), rnd(256) / 256.0f, rnd(256) / 256.0f, 1 + rnd(4) / 4.0f, rnd(256) / 256.0f));
}

static void checkStreams() {
    static GX2VertexShader shaders[2];
    static bool made;
    if (!made) {
        for (int n = 0; n < 2; n++) {
            // Everything to one buffer, or parts to two, with some words that nothing's written to
            Code code;
            code.callFetch();
            code.stream(0, 0, 1);
            code.stream(n, n ? 1 : 4, 2, n ? 5 : 15);
            code.give(1, Code::POSITION, 1, true);
            code.give(2, 0, 2, true);
            shaders[n] = describeVertex(code, 1);
            shaders[n].hasStreamOut = TRUE;
            shaders[n].regs.vgt_strmout_buffer_en = n ? 3 : 1;
            shaders[n].streamOutStride[0] = n ? 16 : 32;
            shaders[n].streamOutStride[1] = n ? 20 : 0;
        }
        made = true;
    }
    auto start = [&](Target &target, int which, bool rasterizer) {
        begin(target);
        bind(valueGroup);
        GX2SetVertexShader(&shaders[which]);
        GX2SetRasterizerClipControlHalfZ(rasterizer, FALSE, TRUE);
        GX2SetStreamOutEnable(TRUE);
    };
    auto finish = [&] {
        GX2SetStreamOutEnable(FALSE);
        GX2SetRasterizerClipControlHalfZ(TRUE, FALSE, TRUE);
    };
    {
        // Something first: until a console has written any, it saves where the app before this one stopped
        Target target(64, 64, RGBA32F);
        Stream buffer(1024, 32);
        start(target, 0, false);
        someVertices(target, 3);
        GX2SetStreamOutBuffer(0, &buffer.info);
        GX2SetStreamOutContext(0, &buffer.info, 1);
        draw(GX2_PRIMITIVE_MODE_POINTS);
        waitGpu();
        GX2SaveStreamOutContext(0, &buffer.info);
        finish();
        buffer.save("stream-info-first");
        restart();
    }
    // Every primitive, with a few vertices too many for some
    static const GX2PrimitiveMode modes[] = { GX2_PRIMITIVE_MODE_POINTS, GX2_PRIMITIVE_MODE_LINES, GX2_PRIMITIVE_MODE_LINE_STRIP, GX2_PRIMITIVE_MODE_TRIANGLES,
        GX2_PRIMITIVE_MODE_TRIANGLE_FAN, GX2_PRIMITIVE_MODE_TRIANGLE_STRIP, GX2_PRIMITIVE_MODE_LINE_LOOP, GX2_PRIMITIVE_MODE_QUADS, GX2_PRIMITIVE_MODE_QUAD_STRIP };
    for (int i = 0; i < int(std::size(modes)) * 2; i++) {
        seed = 0x57E40001 + i;
        Target target(64, 64, RGBA32F);
        Stream buffer(16384, 32);
        start(target, 0, i & 1);
        someVertices(target, 23);
        GX2SetStreamOutBuffer(0, &buffer.info);
        GX2SetStreamOutContext(0, &buffer.info, 1);
        draw(modes[i / 2]);
        GX2SaveStreamOutContext(0, &buffer.info);
        finish();
        const std::string name = "stream-mode-" + std::to_string(modes[i / 2]) + (i & 1 ? "-drawn" : "");
        buffer.save(name);
        if (i & 1) target.save(name + "-picture");
        restart();
    }
    // Two buffers of which one gets full first, in several draws that go on from each other
    for (int i = 0; i < 6; i++) {
        seed = 0x57E41001 + i;
        Target target(64, 64, RGBA32F);
        Stream first(i < 3 ? 1024 : 4096, 16), second(i < 3 ? 4096 : 1024, 20);
        start(target, 1, false);
        for (int part = 0; part < 4; part++) {
            someVertices(target, 24);
            for (int k = 0; k < 2; k++) {
                const StreamBuffer *info = k ? &second.info : &first.info;
                GX2SetStreamOutBuffer(k, info);
                // From the start, then after what's there, and once from a number of words in
                if (part == 3 && i > 3) GX2SetStreamOutContext(k, (const StreamBuffer*)(uintptr_t)(k ? 40 : 32), 2);
                else GX2SetStreamOutContext(k, info, !part);
            }
            draw(modes[i % 3 == 0 ? 0 : i % 3 == 1 ? 1 : 3]);
            GX2SaveStreamOutContext(0, &first.info);
            GX2SaveStreamOutContext(1, &second.info);
            waitGpu();
        }
        finish();
        first.save("stream-full-" + std::to_string(i) + "-0");
        second.save("stream-full-" + std::to_string(i) + "-1");
        restart();
    }
    // Instances and strips that start over, then drawing as much as was written
    for (int i = 0; i < 2; i++) {
        seed = 0x57E42001 + i;
        Target target(64, 64, RGBA32F);
        Stream buffer(16384, 32);
        start(target, 0, false);
        someVertices(target, 24);
        GX2SetStreamOutBuffer(0, &buffer.info);
        GX2SetStreamOutContext(0, &buffer.info, 1);
        GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, vertices, MAX_VERTICES * sizeof(Corner));
        GX2SetAttribBuffer(0, MAX_VERTICES * sizeof(Corner), sizeof(Corner), vertices);
        DCFlushRange(vertices, vertexCount * sizeof(Corner));
        static uint16_t indices[32] __attribute__((aligned(32)));
        for (int k = 0; k < 24; k++) indices[k] = k == 7 || k == 15 ? 0xFFFF : k;
        DCFlushRange(indices, sizeof(indices));
        if (i) {
            GX2SetPrimitiveRestartIndex(0xFFFF);
            GX2DrawIndexedEx(GX2_PRIMITIVE_MODE_TRIANGLE_STRIP, 24, GX2_INDEX_TYPE_U16, indices, 0, 1);
        }
        else GX2DrawEx(GX2_PRIMITIVE_MODE_TRIANGLES, 24, 0, 3);
        GX2SaveStreamOutContext(0, &buffer.info);
        finish();
        const std::string name = "stream-again-" + std::to_string(i);
        buffer.save(name);
        // What was written is in the GPU's order, so these are attributes that aren't swapped
        static GX2FetchShader fetch;
        static uint8_t *program = (uint8_t*)memalign(GX2_SHADER_PROGRAM_ALIGNMENT, 0x100);
        GX2AttribStream streams[2] = { valueGroup.attributes[0], valueGroup.attributes[1] };
        for (GX2AttribStream &a : streams) a.endianSwap = GX2_ENDIAN_SWAP_NONE;
        GX2InitFetchShaderEx(&fetch, program, 2, streams, GX2_FETCH_SHADER_TESSELLATION_NONE, GX2_TESSELLATION_MODE_DISCRETE);
        DCFlushRange(program, fetch.size);
        GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, program, fetch.size);
        begin(target);
        bind(valueGroup);
        GX2SetFetchShader(&fetch);
        GX2SetAttribBuffer(0, 16384, 32, buffer.info.data);
        GX2Invalidate(GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER, buffer.info.data, 16384);
        GX2DrawStreamOut(GX2_PRIMITIVE_MODE_TRIANGLES, &buffer.info);
        target.save(name + "-drawn");
        restart();
    }
}

static void askStreams() {
    // Whether the first position that's saved is still the draw's before when the GPU was waited for, and if smaller ones are written
    // after a triangle that didn't fit
    static GX2VertexShader shader;
    static bool made;
    if (!made) {
        Code code;
        code.callFetch();
        code.stream(0, 0, 1);
        code.stream(0, 4, 2);
        code.give(1, Code::POSITION, 1, true);
        code.give(2, 0, 2, true);
        shader = describeVertex(code, 1);
        shader.hasStreamOut = TRUE;
        shader.regs.vgt_strmout_buffer_en = 1;
        shader.streamOutStride[0] = 32;
        made = true;
    }
    for (int n = 0; n < 5; n++) {
        seed = 0x57E43001 + n;
        Target target(64, 64, RGBA32F);
        Stream buffer(n == 4 ? 512 : 4096, 32); // Which is 16 vertices, or one more than 5 triangles
        begin(target);
        bind(valueGroup);
        GX2SetVertexShader(&shader);
        GX2SetRasterizerClipControlHalfZ(FALSE, FALSE, TRUE);
        GX2SetStreamOutEnable(TRUE);
        GX2SetStreamOutBuffer(0, &buffer.info);
        GX2SetStreamOutContext(0, &buffer.info, 1);
        Words saved;
        for (int part = 0; part < 3; part++) {
            someVertices(target, n == 4 ? (part ? 1 : 18) : 5 + part * 2);
            draw(n == 4 && !part ? GX2_PRIMITIVE_MODE_TRIANGLES : GX2_PRIMITIVE_MODE_POINTS);
            if (n == 1) GX2Flush();
            if (n == 2) waitGpu();
            if (n == 3) GX2DrawDone();
            GX2SaveStreamOutContext(0, &buffer.info);
            waitGpu();
            saved.all(*(uint32_t*)([&] { DCInvalidateRange(buffer.info.context, 4); return buffer.info.context; }()));
        }
        GX2SetStreamOutEnable(FALSE);
        GX2SetRasterizerClipControlHalfZ(TRUE, FALSE, TRUE);
        buffer.save("stream-ask-" + std::to_string(n));
        saved.save("stream-ask-" + std::to_string(n) + "-saved");
        restart();
    }
}

struct Rings {
    void *memory[2];
    Rings(const GeometryShaders &s) {
        const uint32_t sizes[2] = { GX2CalcGeometryShaderInputRingBufferSize(s.before.ringItemsize), GX2CalcGeometryShaderOutputRingBufferSize(s.shader.ringItemSize) };
        for (int i = 0; i < 2; i++) memory[i] = take(sizes[i], 0x1000);
        geometryMode();
        GX2SetVertexShader(&s.before);
        GX2SetGeometryShader(&s.shader);
        GX2SetGeometryShaderInputRingBuffer(memory[0], sizes[0]);
        GX2SetGeometryShaderOutputRingBuffer(memory[1], sizes[1]);
    }
    ~Rings() { for (void *m : memory) give(m); }
};
static void toGeometry(Code &code) { // The vertices' part: a position and a value
    code.callFetch();
    code.toRing(0, 1);
    code.toRing(4, 2);
    code.control(0);
}
static void toScreen(Code &code, int values) {
    for (int i = 0; i <= values; i++) code.fromRing(1 + i, 0, 0, i * 16);
    code.give(1, Code::POSITION, 1, true);
    for (int i = 0; i < values; i++) code.give(2, i, 2 + i, i + 1 == values);
}
static const int givenIn[6][2] = { { 0, 0 }, { 0, 1 }, { 0, 3 }, { 1, 0 }, { 1, 1 }, { 1, 2 } };

static void checkGiven() {
    // Which vertices a geometry shader gets for each primitive, and its number: a point for each with all of that
    static const struct { GX2PrimitiveMode mode; int vertices; } modes[] = { { GX2_PRIMITIVE_MODE_POINTS, 1 }, { GX2_PRIMITIVE_MODE_LINES, 2 },
        { GX2_PRIMITIVE_MODE_LINE_STRIP, 2 }, { GX2_PRIMITIVE_MODE_TRIANGLES, 3 }, { GX2_PRIMITIVE_MODE_TRIANGLE_FAN, 3 }, { GX2_PRIMITIVE_MODE_TRIANGLE_STRIP, 3 },
        { GX2_PRIMITIVE_MODE_LINES_ADJACENCY, 4 }, { GX2_PRIMITIVE_MODE_LINE_STRIP_ADJACENCY, 4 }, { GX2_PRIMITIVE_MODE_TRIANGLES_ADJACENCY, 6 },
        { GX2_PRIMITIVE_MODE_TRIANGLE_STRIP_ADJACENCY, 6 } };
    static std::map<int, GeometryShaders> made;
    for (const auto &m : modes) for (int instances = 1; instances < 3; instances++) {
        if (!made.count(m.vertices)) {
            Code vertex, geometry, copy;
            toGeometry(vertex);
            for (int k = 0; k < 4; k++) geometry.op(I_MOV, 8, k, ZERO).op(I_MOV, 9, k, ZERO);
            for (int k = 0; k < m.vertices; k++) geometry.fromRing(2 + k, givenIn[k][0], givenIn[k][1], 16);
            for (int k = 0; k < m.vertices; k++) geometry.op(I_MOV, 8 + k / 4, k % 4, R(2 + k, 0));
            geometry.op(I_UINT_TO_FLT, 9, 2, R(0, 2));
            // At a pixel for each number
            geometry.op(I_AND, 10, 0, R(0, 2), literal(63u)).op(I_UINT_TO_FLT, 10, 0, R(10, 0)).op(I_ADD, 10, 0, R(10, 0), literal(0.5f - 32));
            geometry.op(I_MUL_IEEE, 10, 0, R(10, 0), literal(1 / 32.0f));
            geometry.op(I_LSHR, 10, 1, R(0, 2), literal(6u)).op(I_UINT_TO_FLT, 10, 1, R(10, 1)).op(I_ADD, 10, 1, R(10, 1), literal(0.5f - 32));
            geometry.op(I_MUL_IEEE, 10, 1, R(10, 1), literal(-1 / 32.0f)).op(I_MOV, 10, 2, ZERO).op(I_MOV, 10, 3, ONE);
            for (int k = 0; k < 3; k++) geometry.toRing(k * 4, k ? 7 + k : 10);
            geometry.emit();
            geometry.cut();
            toScreen(copy, 2);
            made[m.vertices] = describeGeometry(vertex, 8, geometry, 0, 1, copy, 2, 12);
        }
        seed = 0x6E040001;
        Target first(64, 64, RGBA32F), second(64, 64, RGBA32F);
        beginTwo(first, second);
        bind(valueGroup);
        GX2SetPixelShader(&twoTargets());
        {
            Rings rings(made[m.vertices]);
            // The second time with instances, that all draw at the same places if they start over, or else after each other
            someVertices(first, 37);
            GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, vertices, MAX_VERTICES * sizeof(Corner));
            GX2SetAttribBuffer(0, MAX_VERTICES * sizeof(Corner), sizeof(Corner), vertices);
            DCFlushRange(vertices, vertexCount * sizeof(Corner));
            GX2DrawEx(m.mode, vertexCount, 0, instances);
            uniformMode();
            waitGpu();
        }
        const std::string name = "geometry-given-" + std::to_string(m.mode) + "-" + std::to_string(instances);
        first.save(name + "-0");
        second.save(name + "-1");
        restart();
    }
}

static void checkGeometry() {
    // Every triangle comes out as it was, then again smaller and as a strip with its own values: as points, lines and triangles, and
    // with the places in the ring in the instructions or in a register
    static std::map<int, GeometryShaders> made;
    auto shaderFor = [&](int primitive, bool indexed, bool streamed) -> const GeometryShaders& {
        const int key = primitive | int(indexed) << 2 | int(streamed) << 3;
        if (made.count(key)) return made[key];
        Code vertex, geometry, copy;
        toGeometry(vertex);
        for (int k = 0; k < 3; k++) {
            geometry.fromRing(2 + k * 2, givenIn[k][0], givenIn[k][1], 0);
            geometry.fromRing(3 + k * 2, givenIn[k][0], givenIn[k][1], 16);
        }
        geometry.op(I_MOV, 10, 0, ZERO);
        int at = 0;
        auto give = [&](int position, int value) {
            geometry.toRing(indexed ? 0 : at, position, indexed ? 10 : -1);
            geometry.toRing(indexed ? 4 : at + 4, value, indexed ? 10 : -1);
            geometry.emit();
            if (indexed) geometry.op(I_ADD_INT, 10, 0, R(10, 0), literal(2u));
            at += 8;
        };
        for (int k = 0; k < 3; k++) give(2 + k * 2, 3 + k * 2);
        geometry.cut();
        for (int k = 0; k < 4; k++) {
            // The sides' middles, then the first corner
            const int a = 2 + k % 3 * 2, b = 2 + (k + 1) % 3 * 2;
            for (int c = 0; c < 4; c++) {
                if (k == 3) geometry.op(I_MOV, 8, c, R(2, c)).op(I_MOV, 9, c, R(3, 3 - c));
                else {
                    geometry.op(I_ADD, 8, c, R(a, c), R(b, c)).op(I_MUL_IEEE, 8, c, R(8, c), literal(0.5f));
                    geometry.op(I_ADD, 9, c, R(a + 1, c), R(b + 1, c)).op(I_MUL_IEEE, 9, c, R(9, c), literal(0.5f));
                }
            }
            give(8, 9);
        }
        geometry.cut();
        toScreen(copy, 1);
        if (streamed) {
            copy.flow.pop_back();
            copy.stream(0, 0, 1);
            copy.stream(0, 4, 2);
            copy.give(2, 0, 2, true);
        }
        GeometryShaders s = describeGeometry(vertex, 8, geometry, primitive, 7, copy, 1, 8);
        if (streamed) {
            s.shader.hasStreamOut = TRUE;
            s.shader.streamOutStride[0] = 32;
            s.shader.regs.vgt_strmout_buffer_en = 1;
        }
        return made[key] = s;
    };
    for (int n = 0; n < 12; n++) {
        seed = 0x6E041001 + n / 6;
        const bool streams = n > 8;
        Target target(64, 64, RGBA32F);
        Stream buffer(65536, 32);
        begin(target);
        bind(valueGroup);
        if (streams) {
            GX2SetStreamOutEnable(TRUE);
            GX2SetStreamOutBuffer(0, &buffer.info);
            GX2SetStreamOutContext(0, &buffer.info, 1);
        }
        {
            Rings rings(shaderFor(n % 3, n % 6 > 2, streams));
            someVertices(target, 30);
            draw(n < 6 ? GX2_PRIMITIVE_MODE_TRIANGLES : GX2_PRIMITIVE_MODE_TRIANGLE_STRIP);
            if (streams) {
                GX2SaveStreamOutContext(0, &buffer.info);
                GX2SetStreamOutEnable(FALSE);
            }
            uniformMode();
            waitGpu();
        }
        const std::string name = "geometry-drawn-" + std::to_string(n);
        if (streams) buffer.save(name + "-stream");
        target.save(name);
        restart();
    }
}

static void checkGeometrySettings() {
    // Points that get their value from the geometry shader's own uniform block, texture, sampler and border, and draw to a slice, of a size
    static GeometryShaders shaders[2];
    static bool made;
    for (int n = 0; n < 2 && !made; n++) {
        Code vertex, geometry, copy;
        toGeometry(vertex);
        geometry.fromRing(2, 0, 0, 0);
        geometry.fromRing(3, 0, 0, 16);
        geometry.texture(FIRST_LEVEL, 2, 4, 5, 3, 0x688, 0x688);
        // The layer goes by a whole number, and sizes are in pixels
        geometry.op(I_FLT_TO_INT, 6, 2, R(3, 2)).op(I_MOV, 6, 0, R(3, 3)).op(I_MOV, 6, 1, ZERO).op(I_MOV, 6, 3, ZERO);
        geometry.toRing(0, 2);
        geometry.toRing(4, 5);
        geometry.toRing(8, 6);
        geometry.emit();
        geometry.cut();
        copy.fromRing(1, 0, 0, 0);
        copy.fromRing(2, 0, 0, 16);
        copy.fromRing(3, 0, 0, 32);
        copy.give(1, Code::POSITION, 1, false);
        copy.give(1, 61, 3, true);
        copy.give(2, 0, 2, true);
        shaders[n] = describeGeometry(vertex, 8, geometry, 0, 1, copy, 1, 12, miscOutputs(n, true));
    }
    made = true;
    Image texture(32, 32, RGBA8);
    seed = 0x6E042001;
    anyTexels(texture, 0, false);
    for (int n = 0; n < 4; n++) {
        seed = 0x6E043001 + n;
        Layers layers(GX2_SURFACE_DIM_TEXTURE_2D_ARRAY, 64, 64, 4, 1, 8);
        GX2ColorBuffer buffer = {};
        buffer.surface = layers.texture.surface;
        buffer.surface.use = GX2SurfaceUse(GX2_SURFACE_USE_TEXTURE | GX2_SURFACE_USE_COLOR_BUFFER);
        buffer.viewFirstSlice = n > 1;
        buffer.viewNumSlices = 4 - buffer.viewFirstSlice;
        GX2InitColorBufferRegs(&buffer);
        GX2ClearColor(&buffer, -1, -1, -1, -1);
        Target target(64, 64, RGBA32F);
        begin(target);
        GX2SetColorBuffer(&buffer, GX2_RENDER_TARGET_0);
        bind(valueGroup);
        GX2SetPointLimits(0, 64);
        {
            Rings rings(shaders[n & 1]);
            GX2Sampler sampler = samplerOf(GX2_TEX_CLAMP_MODE_CLAMP_BORDER, GX2_TEX_CLAMP_MODE_CLAMP_BORDER, GX2_TEX_CLAMP_MODE_CLAMP_BORDER, n > 1);
            GX2InitSamplerBorderType(&sampler, GX2_TEX_BORDER_TYPE_VARIABLE);
            GX2SetGeometryTexture(&texture.texture, 2);
            GX2SetGeometrySampler(&sampler, 4);
            GX2SetGeometrySamplerBorderColor(4, 0.25f, 0.5f, 0.75f, 1);
            for (int i = 0; i < 200; i++) add(place(target, rnd(64) + 0.5f, rnd(64) + 0.5f, rnd(1 << 20) / float(1 << 19) - 0.5f, rnd(1 << 20) / float(1 << 19) - 0.5f,
                rnd(buffer.viewNumSlices), 1 + rnd(6)));
            draw(GX2_PRIMITIVE_MODE_POINTS);
            uniformMode();
            GX2Invalidate(GX2InvalidateMode(GX2_INVALIDATE_MODE_COLOR_BUFFER | GX2_INVALIDATE_MODE_TEXTURE), nullptr, 0xFFFFFFFF);
            waitGpu();
        }
        for (int slice = 0; slice < 4; slice++) {
            GX2CopySurface(&layers.texture.surface, 0, slice, &target.buffer.surface, 0, 0);
            GX2SetContextState(state);
            target.save("geometry-slices-" + std::to_string(n) + "-" + std::to_string(slice));
        }
        restart();
    }

    // A uniform block that moves and colors things, then what all of these are in a display list, to look things up
    static GeometryShaders moved;
    static bool also;
    if (!also) {
        Code vertex, geometry, copy;
        toGeometry(vertex);
        geometry.fromRing(2, 0, 0, 0);
        geometry.fromRing(3, 0, 0, 16);
        geometry.lock(3, 0);
        for (int c = 0; c < 4; c++) geometry.op(I_ADD, 4, c, R(2, c), locked(1, c)).op(I_MUL_IEEE, 5, c, R(3, c), locked(7, c));
        geometry.unlock();
        geometry.toRing(0, 4);
        geometry.toRing(4, 5);
        geometry.emit();
        geometry.cut();
        toScreen(copy, 1);
        moved = describeGeometry(vertex, 8, geometry, 0, 1, copy, 1, 8);
        also = true;
    }
    static float block[64] __attribute__((aligned(256)));
    for (int i = 0; i < 64; i++) block[i] = bits(__builtin_bswap32(bits(i == 4 ? 0.25f : i == 5 ? -0.125f : i < 8 ? 0 : i / 7.0f)));
    DCFlushRange(block, sizeof(block));
    GX2Invalidate(GX2InvalidateMode(GX2_INVALIDATE_MODE_CPU | GX2_INVALIDATE_MODE_UNIFORM_BLOCK), block, sizeof(block));
    static uint8_t list[4096] __attribute__((aligned(32)));
    Words sizes;
    Target target(64, 64, RGBA32F);
    begin(target);
    bind(valueGroup);
    {
        Rings rings(moved);
        GX2SetGeometryUniformBlock(3, sizeof(block), block);
        someVertices(target, 200);
        draw(GX2_PRIMITIVE_MODE_POINTS);
        waitGpu();
        Stream buffer(1024, 32);
        const GX2Sampler &sampler = samplers[0];
        const std::function<void()> calls[] = { [&] { geometryMode(); }, [&] { GX2SetVertexShader(&moved.before); }, [&] { GX2SetGeometryShader(&moved.shader); },
            [&] { GX2SetGeometryShaderInputRingBuffer(rings.memory[0], 0x10000); }, [&] { GX2SetGeometryShaderOutputRingBuffer(rings.memory[1], 0x20000); },
            [&] { GX2SetGeometryUniformBlock(3, sizeof(block), block); }, [&] { GX2SetGeometryTexture(&texture.texture, 2); }, [&] { GX2SetGeometrySampler(&sampler, 4); },
            [&] { GX2SetGeometrySamplerBorderColor(4, 1, 2, 3, 4); }, [&] { GX2SetStreamOutEnable(TRUE); }, [&] { GX2SetStreamOutEnable(FALSE); },
            [&] { GX2SetStreamOutBuffer(1, &buffer.info); }, [&] { GX2SetStreamOutContext(1, &buffer.info, 0); }, [&] { GX2SetStreamOutContext(1, &buffer.info, 1); },
            [&] { GX2SaveStreamOutContext(1, &buffer.info); }, [&] { GX2DrawStreamOut(GX2_PRIMITIVE_MODE_TRIANGLES, &buffer.info); },
            [&] { GX2SetComputeSampler(&sampler, 5); }, [&] { GX2SetComputeSamplerBorderColor(5, 1, 2, 3, 4); }, [&] { GX2SetComputeTexture(&texture.texture, 3); },
            [&] { GX2SetComputeUniformBlock(2, sizeof(block), block); } };
        for (int i = 0; i < int(std::size(calls)); i++) {
            memset(list, 0, sizeof(list));
            DCFlushRange(list, sizeof(list));
            GX2BeginDisplayListEx(list, sizeof(list), TRUE);
            calls[i]();
            sizes.all(GX2EndDisplayList(list));
            DCInvalidateRange(list, sizeof(list));
            record("geometry-info-list-" + std::to_string(i), list, 512);
        }
        uniformMode();
        waitGpu();
    }
    target.save("geometry-block");
    for (uint32_t i = 0; i < 64; i++) sizes.all(GX2CalcGeometryShaderInputRingBufferSize(i), GX2CalcGeometryShaderOutputRingBufferSize(i));
    sizes.save("geometry-info-sizes");
    restart();
}

// ---------------------------------------------------------------------------------------------------------------------
// Tessellation. Strips of quads make nothing on the console

// What the vertex shader of a split patch starts with, by how many vertices patches have: where it is in the patch, then the patch's
// vertices, in the registers that GX2's own fetch shaders take them from
struct PatchKind { const char *name; int mode, vertices; };
static const PatchKind PATCHES[] = { { "lines", 0x82, 2 }, { "line-strip", 0x83, 2 }, { "triangles", 0x84, 3 }, { "strip", 0x86, 3 }, { "quads", 0x93, 4 }, { "quad-strip", 0x94, 4 } }; // 0x80 is from decaf's source

static Source patchNumber(int vertices, int which) {
    const int at = vertices == 2 ? 1 + which : vertices == 3 ? 4 + which : which ? 3 + which : 2;
    return R(at / 4, at % 4);
}

static const GX2VertexShader &patchShader(int vertices) {
    // It's drawn where it's in the patch, whatever that turns out to be, with that and the vertices' numbers as values
    static std::map<int, GX2VertexShader> made;
    if (made.count(vertices)) return made[vertices];
    Code code;
    for (int k = 0; k < vertices; k++) {
        const Source from = patchNumber(vertices, k);
        code.values(0xA0, 4 + k, from.select, from.channel, 0x23, 0, 2, 0);
        code.op(I_AND, 9, k, from, literal(0xFFFFu)).op(I_UINT_TO_FLT, 9, k, R(9, k));
    }
    for (int k = vertices; k < 4; k++) code.op(I_MOV, 9, k, ZERO);
    if (vertices == 3) for (int k = 0; k < 4; k++) // In the order that GX2 has them
        code.op(I_MUL_IEEE, 8, k, R(4, k), R(0, 2)).op(I_MULADD, 8, k, R(5, k), R(0, 1), R(8, k)).op(I_MULADD, 8, k, R(6, k), R(0, 0), R(8, k));
    else {
        // From the first vertex to the second one, or as far as its value says
        for (int k = 0; k < 4; k++) code.op(I_MOV, 8, k, R(4, k));
        if (vertices == 2) for (int k = 0; k < 2; k++) code.op(I_ADD, 10, k, R(5, k), { 4, uint32_t(k), true, 0 }).op(I_MULADD, 8, k, R(10, k), R(0, 0), R(8, k));
        else {
            // Between the first two, between the last two, which are the other way around, and between those
            for (int k = 0; k < 2; k++) code.op(I_ADD, 10, k, R(5, k), { 4, uint32_t(k), true, 0 }).op(I_ADD, 11, k, R(6, k), { 7, uint32_t(k), true, 0 });
            for (int k = 0; k < 2; k++) code.op(I_MULADD, 10, k, R(10, k), R(0, 0), R(4, k)).op(I_MULADD, 11, k, R(11, k), R(0, 0), R(7, k));
            for (int k = 0; k < 2; k++) code.op(I_ADD, 11, k, R(11, k), { 10, uint32_t(k), true, 0 }).op(I_MULADD, 8, k, R(11, k), R(0, 1), R(10, k));
        }
    }
    code.op(I_MOV, 10, 0, R(0, 0)).op(I_MOV, 10, 1, R(0, 1)).op(I_MOV, 10, 2, R(0, 2)).op(I_MOV, 10, 3, ONE);
    code.give(1, Code::POSITION, 8, true);
    code.give(2, 0, 10, false);
    code.give(2, 1, 10, false);
    code.give(2, 2, 9, true);
    return made[vertices] = describeVertex(code, 3);
}

static const GX2PixelShader &patchPixels(bool numbers) {
    // The first value as the primitive's one vertex has it, then the second in between, or the third like the first
    static GX2PixelShader shaders[2];
    GX2PixelShader &s = shaders[numbers];
    if (s.size) return s;
    Code code;
    code.give(0, 0, 0, false);
    code.give(0, 1, 1, true);
    s = describePixel(code, 2, 2);
    s.regs.spi_ps_input_cntls[0] |= 1 << 10;
    if (numbers) s.regs.spi_ps_input_cntls[1] = (s.regs.spi_ps_input_cntls[1] & ~0xFF) | 2 | 1 << 10;
    return s;
}

// Other pictures of the same kinds are split at any levels, below the one that hangs the GPU
static float anyLevel(float usual, int n) {
    if (!CHECK_SEEDS) return usual;
    seed = 0x7E550001 + n;
    return 1 + rnd(14 << 16) / 65536.0f;
}

static uint32_t *patchIndices = (uint32_t*)memalign(0x40, 0x400); // From 100 up, or floats
static void patchCorners(Target &target, const PatchKind &kind, bool one = false) {
    // Vertices from 100 up, for up to three patches
    vertexCount = 100;
    for (int i = 0; i < 12; i++) {
        float x, y;
        const float w = target.buffer.surface.width, h = target.buffer.surface.height;
        if (kind.vertices == 2) { x = i & 1 ? w - 3 : 2; y = 2 + i * (h - 4) / 8; }
        else if (kind.vertices == 3) {
            // One big, or in strips
            static const float strip[8][2] = { { 0.02f, 0.02f }, { 0.02f, 0.97f }, { 0.48f, 0.05f }, { 0.53f, 0.95f }, { 0.97f, 0.03f }, { 0.99f, 0.98f }, { 0.6f, 0.4f }, { 0.4f, 0.6f } };
            static const float big[3][2] = { { 0.01f, 0.01f }, { 0.01f, 0.99f }, { 0.99f, 0.02f } };
            x = (one ? big[i % 3] : strip[i & 7])[0] * w;
            y = (one ? big[i % 3] : strip[i & 7])[1] * h;
        }
        else {
            static const float corners[4][2] = { { 0.02f, 0.03f }, { 0.97f, 0.05f }, { 0.94f, 0.98f }, { 0.04f, 0.93f } };
            x = (corners[i & 3][0] * (one ? 1 : 0.5f) + (one ? 0 : (i / 4) * 0.5f)) * w;
            y = corners[i & 3][1] * h;
        }
        add(place(target, x, y, 0, 0, 0, i));
    }
}

static void checkPatches(const PatchKind &kind, int mode, int level, float levels, int count, bool more) {
    // Lines are thin, so theirs are small pictures
    const uint32_t size = more ? 64 : 128, height = kind.vertices == 2 ? 16 : size;
    Target flat(size, height, RGBA32F), other(size, height, RGBA32F);
    beginTwo(flat, other);
    bind(valueGroup);
    GX2SetVertexShader(&patchShader(kind.vertices));
    GX2SetPixelShader(&patchPixels(more));
    patchCorners(flat, kind, !more);
    for (int i = 0; i < 12; i++) patchIndices[i] = 100 + i;
    DCFlushRange(patchIndices, 0x40);
    DCFlushRange(vertices, vertexCount * sizeof(Corner));
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, vertices, vertexCount * sizeof(Corner));
    GX2SetAttribBuffer(0, MAX_VERTICES * sizeof(Corner), sizeof(Corner), vertices);
    GX2SetTessellation(GX2TessellationMode(mode), GX2PrimitiveMode(kind.mode), GX2_INDEX_TYPE_U32);
    GX2SetMinTessellationLevel(1);
    GX2SetMaxTessellationLevel(levels);
    GX2DrawIndexedEx(GX2PrimitiveMode(kind.mode), count, GX2_INDEX_TYPE_U32, patchIndices, 0, 1);
    const std::string name = std::string("tess-") + kind.name + "-" + std::to_string(mode) + "-" + std::to_string(level) + (more ? "-n" : "");
    flat.save(name + "-flat");
    other.save(name + (more ? "-from" : "-smooth"));
    restart();
}

static void checkTessellation() {
    static uint8_t *program = (uint8_t*)memalign(GX2_SHADER_PROGRAM_ALIGNMENT, 0x1000);
#ifndef GUEST_GPU
    // What's in the display lists that the settings and draws make
    static uint8_t list[4096] __attribute__((aligned(64)));
    auto dump = [&](const std::string &name, const std::function<void()> &call) {
        memset(list, 0, sizeof(list));
        DCFlushRange(list, sizeof(list));
        GX2BeginDisplayListEx(list, sizeof(list), TRUE);
        call();
        const uint32_t size = GX2EndDisplayList(list);
        DCInvalidateRange(list, sizeof(list));
        record(name, list, std::max(size, 64u));
    };
    dump("tess-info-levels", [] { GX2SetMaxTessellationLevel(3.5f); GX2SetMinTessellationLevel(1.25f); GX2SetMaxTessellationLevel(100); GX2SetMinTessellationLevel(-1); });
    for (int mode = 0; mode < 3; mode++) for (const PatchKind &kind : PATCHES) for (int wide = 0; wide < 2; wide++) {
        const GX2IndexType type = wide ? GX2_INDEX_TYPE_U32 : GX2_INDEX_TYPE_U16;
        const std::string name = std::to_string(mode) + "-" + kind.name + "-" + std::to_string(wide);
        dump("tess-info-set-" + name, [&] { GX2SetTessellation(GX2TessellationMode(mode), GX2PrimitiveMode(kind.mode), type); });
        dump("tess-info-draw-" + name, [&] { GX2DrawIndexedEx(GX2PrimitiveMode(kind.mode), 12, type, patchIndices, 0, 1); });
    }
#endif
    // Fetch shaders of one to three attributes, and two more from a buffer 16 that isn't one: where in the patch a vertex is, and the
    // numbers of the patch's vertices, as decaf's source has it
    GX2AttribStream place = valueGroup.attributes[0], numbers = place, values[8];
    place.buffer = numbers.buffer = 16;
    place.location = 0; place.offset = 0;
    numbers.location = 1; numbers.offset = 1;
    for (int i = 0; i < 8; i++) {
        values[i] = valueGroup.attributes[i ? 1 : 0];
        values[i].location = 2 + i * 4;
    }
    Words sizes;
    auto fetch = [&](const std::string &name, int mode, int type, std::vector<GX2AttribStream> streams) {
        GX2FetchShader shader;
        const uint32_t size = GX2CalcFetchShaderSizeEx(streams.size(), GX2FetchShaderType(type), GX2TessellationMode(mode));
        sizes.all(uint32_t(mode), uint32_t(type), uint32_t(streams.size()), size);
        if (size > 0x1000) return;
        memset(program, 0, 0x1000);
        GX2InitFetchShaderEx(&shader, program, streams.size(), streams.data(), GX2FetchShaderType(type), GX2TessellationMode(mode));
        shader.program = nullptr;
        sizes.reg(shader);
        record(name, program, size);
    };
    for (int mode = 0; mode < 2; mode++) for (int type = 1; type < 4; type++) for (int count = 3; count < 6; count++) {
        std::vector<GX2AttribStream> streams = { place, numbers };
        streams.insert(streams.end(), values, values + count - 2);
        fetch("tess-fetch-" + std::to_string(mode) + "-" + std::to_string(type) + "-" + std::to_string(count), mode, type, streams);
    }
    sizes.save("tess-fetch-sizes");
    // And with those two apart, elsewhere, or not there, with a value for each instance, and with more than there's place for in one go.
    // What makes GX2 see the vertices' numbers, which offset 1 doesn't
    sizes.list.clear();
    static const int modes[] = { 0, 2 };
    for (int mode : modes) for (int type = 1; type < 4; type++) {
        const std::string name = std::string("tess-fetch-") + std::to_string(mode) + "-" + std::to_string(type) + "-";
        GX2AttribStream far = place, further = numbers, instance = values[1];
        far.location = 5;
        further.location = 9;
        instance.type = GX2_ATTRIB_INDEX_PER_INSTANCE;
        instance.aluDivisor = 1;
        fetch(name + "place", mode, type, { place, values[0] });
        fetch(name + "numbers", mode, type, { numbers, values[0] });
        fetch(name + "neither", mode, type, { values[0], values[1] });
        fetch(name + "after", mode, type, { values[0], numbers, place });
        fetch(name + "far", mode, type, { far, further, values[1], values[2] });
        fetch(name + "instance", mode, type, { place, numbers, values[0], instance });
        fetch(name + "many", mode, type, { place, numbers, values[0], values[1], values[2], values[3], values[4], values[5], values[6], values[7] });
        if (!mode) { sizes.save("tess-fetch-others-" + std::to_string(type)); sizes.list.clear(); }
    }
#ifndef GUEST_GPU
    sizes.save("tess-info-fetch-sizes");
    for (int type = 1; type < 4; type++) for (int n = 0; n < 6; n++) {
        static const uint8_t marks[6][2] = { { 16, 2 }, { 16, 4 }, { 16, 16 }, { 17, 0 }, { 17, 1 }, { 18, 0 } };
        GX2AttribStream marked = numbers;
        marked.location = 9;
        marked.buffer = marks[n][0];
        marked.offset = marks[n][1];
        fetch("tess-info-fetch-mark-" + std::to_string(type) + "-" + std::to_string(n), 0, type, { place, marked, values[1] });
    }
#endif
    static const float levels[2][16] = { { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 2.5f, 20 },
        { 1, 1.2f, 1.7f, 2, 2.6f, 3, 3.5f, 4.1f, 5, 6.3f, 7.75f, 8, 9.4f, 11, 12.9f, 14 } };
    for (const PatchKind &kind : PATCHES) for (int mode = 0; mode < 2; mode++) {
        if (kind.mode == 0x94) continue; // The console draws nothing, and nothing split after that either: checkQuadStrips()
        // Two or more patches with the vertices' numbers, then one of each level
        const bool strip = kind.mode == 0x83 || kind.mode == 0x86 || kind.mode == 0x94;
        for (int level : { 1, 4 }) checkPatches(kind, mode, level, anyLevel(levels[mode][level], kind.mode * 64 + mode * 16 + level), strip ? kind.vertices + 2 : kind.vertices * 2, true);
        for (int level = 0; level < 16 && !strip; level++) checkPatches(kind, mode, level, anyLevel(levels[mode][level], kind.mode * 64 + mode * 16 + level), kind.vertices, false);
    }

    // With GX2's own fetch shader
    for (const PatchKind &kind : PATCHES) {
        if (kind.mode == 0x94) continue;
        static std::map<int, GX2VertexShader> made;
        GX2VertexShader &shader = made[kind.vertices];
        if (!shader.size) {
            // The values go after the registers that it uses, and the last thing it leaves is the vertices' numbers
            Code code;
            code.callFetch();
            code.op(I_MOV, 12, 0, R(0, 0)).op(I_MOV, 12, 1, R(0, 1)).op(I_MOV, 12, 2, ZERO).op(I_MOV, 12, 3, ONE);
            for (int k = 0; k < 4; k++) code.op(I_UINT_TO_FLT, 13, k, R(0, k)); // The place was there before them
            code.op(I_ADD, 14, 0, ONE, { 0, 0, true, 0 }).op(I_ADD, 14, 1, ONE, { 0, 1, true, 0 });
            for (int k = 0; k < 4; k++) {
                if (kind.vertices == 2) code.op(I_MUL_IEEE, 15, k, R(8, k), R(14, 0)).op(I_MULADD, 15, k, R(9, k), R(0, 0), R(15, k));
                else if (kind.vertices == 3) code.op(I_MUL_IEEE, 15, k, R(8, k), R(0, 2)).op(I_MULADD, 15, k, R(9, k), R(0, 1), R(15, k)).op(I_MULADD, 15, k, R(10, k), R(0, 0), R(15, k));
                else code.op(I_MOV, 15, k, R(8, k));
            }
            if (kind.vertices == 4) {
                for (int k = 0; k < 2; k++) code.op(I_ADD, 14, k, R(9, k), { 8, uint32_t(k), true, 0 }).op(I_ADD, 14, 2 + k, R(10, k), { 11, uint32_t(k), true, 0 });
                for (int k = 0; k < 2; k++) code.op(I_MULADD, 14, k, R(14, k), R(0, 0), R(8, k)).op(I_MULADD, 14, 2 + k, R(14, 2 + k), R(0, 0), R(11, k));
                for (int k = 0; k < 2; k++) code.op(I_ADD, 14, 2 + k, R(14, 2 + k), { 14, uint32_t(k), true, 0 }).op(I_MULADD, 15, k, R(14, 2 + k), R(0, 1), R(14, k));
            }
            code.give(1, Code::POSITION, 15, true);
            code.give(2, 0, 12, false);
            code.give(2, 1, 13, true);
            shader = describeVertex(code, 2);
            shader.regs.num_sq_vtx_semantic = 11;
            for (int i = 0; i < 32; i++) shader.regs.sq_vtx_semantic[i] = i > 6 && i < 11 ? i - 5 : 0xFF;
        }
        for (int n = 0; n < 5; n++) {
            // Whole and other levels, then only the triangles that are this or that way around
            Target first(64, 64, RGBA32F), second(64, 64, RGBA32F);
            GX2FetchShader own;
            const GX2AttribStream streams[3] = { place, numbers, values[0] };
            memset(program, 0, 0x1000);
            GX2InitFetchShaderEx(&own, program, 3, streams, GX2FetchShaderType(kind.vertices - 1), GX2TessellationMode(n & 1));
            DCFlushRange(program, 0x1000);
            GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, program, 0x1000);
            beginTwo(first, second);
            bind(valueGroup);
            GX2SetFetchShader(&own);
            GX2SetVertexShader(&shader);
            GX2SetPixelShader(&twoTargets());
            patchCorners(first, kind);
            for (int i = 0; i < 12; i++) patchIndices[i] = 100 + i;
            DCFlushRange(patchIndices, 0x40);
            DCFlushRange(vertices, vertexCount * sizeof(Corner));
            GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, vertices, vertexCount * sizeof(Corner));
            GX2SetAttribBuffer(0, MAX_VERTICES * sizeof(Corner), sizeof(Corner), vertices);
            static const float levels[5] = { 3, 2.6f, 4, 3.7f, 1 };
            GX2SetTessellation(GX2TessellationMode(n & 1), GX2PrimitiveMode(kind.mode), GX2_INDEX_TYPE_U32);
            GX2SetMinTessellationLevel(1);
            GX2SetMaxTessellationLevel(levels[n]);
            GX2SetCullOnlyControl(n == 4 ? GX2_FRONT_FACE_CW : GX2_FRONT_FACE_CCW, n == 2, n > 2);
            GX2DrawIndexedEx(GX2PrimitiveMode(kind.mode), kind.vertices * 2, GX2_INDEX_TYPE_U32, patchIndices, 0, 1);
            GX2SetCullOnlyControl(GX2_FRONT_FACE_CCW, FALSE, FALSE);
            const std::string name = std::string("tess-own-") + kind.name + "-" + std::to_string(n);
            first.save(name);
            second.save(name + "-from");
            restart();
        }
    }
}

// The registers that vertices start with, for every one that's made and in the order that they are: written to memory, which comes before
// anything is cut or drawn. Each has 8 words, from R0.x, but only the first ones that there are of the second register
static const GX2VertexShader &splitShader(int second) {
    static GX2VertexShader shaders[4];
    GX2VertexShader &s = shaders[second];
    if (s.size) return s;
    Code code;
    code.stream(0, 0, 0);
    if (second) code.stream(0, 4, 1, (1 << second) - 1);
    // Quads with a level for each side have their place in the second and third
    const int place = second == 1;
    code.op(I_MULADD, 4, 0, R(0, place), literal(0.9f), literal(-0.5f)).op(I_MULADD, 4, 1, R(0, place + 1), literal(0.9f), literal(-0.5f)).op(I_MOV, 4, 2, ZERO).op(I_MOV, 4, 3, ONE);
    code.give(1, Code::POSITION, 4, true);
    code.give(2, 0, 4, true);
    s = describeVertex(code, 1);
    s.hasStreamOut = TRUE;
    s.regs.vgt_strmout_buffer_en = 1;
    s.streamOutStride[0] = 32;
    return s;
}

struct Split { int mode, primitive; float most, least; std::vector<uint32_t> indices; uint32_t size; int type = 1, instances = 1, first = 0; uint32_t cut = 0xFFFFFFFF; bool written = true; };
static void checkSplit(const std::string &name, const Split &split) {
    if (!attempt(name)) return;
    Target target(16, 16, RGBA32F);
    Stream buffer(split.size, 32);
    begin(target);
    bind(valueGroup);
    GX2SetVertexShader(&splitShader(split.primitive < 0x84 ? 0 : split.mode < 2 ? 3 : split.primitive < 0x90 ? 2 : 1));
    GX2SetRasterizerClipControlHalfZ(FALSE, FALSE, TRUE);
    GX2SetStreamOutEnable(split.written);
    GX2SetStreamOutBuffer(0, &buffer.info);
    GX2SetStreamOutContext(0, &buffer.info, 1);
    static uint32_t *list = (uint32_t*)memalign(0x40, 0x400);
    for (size_t i = 0; i < split.indices.size(); i++) split.type ? list[i] = split.indices[i] : ((uint16_t*)list)[i] = split.indices[i];
    DCFlushRange(list, 0x400);
    const GX2IndexType type = split.type ? GX2_INDEX_TYPE_U32 : GX2_INDEX_TYPE_U16;
    GX2SetTessellation(GX2TessellationMode(split.mode), GX2PrimitiveMode(split.primitive), type);
    GX2SetMinTessellationLevel(split.least);
    GX2SetPrimitiveRestartIndex(split.cut); // Another group may have left its own
    GX2SetMaxTessellationLevel(split.most);
    GX2DrawIndexedEx(GX2PrimitiveMode(split.primitive), split.indices.size(), type, list, split.first, split.instances);
    waitGpu();
    GX2SaveStreamOutContext(0, &buffer.info);
    waitGpu();
    GX2SetStreamOutEnable(FALSE);
    GX2SetRasterizerClipControlHalfZ(TRUE, FALSE, TRUE);
    buffer.save(name);
    restart();
}

static void checkSplits() {
    // One patch of each kind at many levels, which is all there's to it
    static const float levels[16] = { 1, 1.5f, 2, 2.25f, 3, 3.9999f, 4, 5.004f, 6, 7.01f, 8.9f, 10, 12, 13, 13.5f, 14 };
    static const int kinds[3] = { 0x82, 0x84, 0x93 };
    auto vertices = [](int count) { std::vector<uint32_t> list; for (int i = 0; i < count; i++) list.push_back(100 + i * 3); return list; };
    auto name = [](const char *what, int kind, int mode, int n) { return std::string("split-") + what + (kind == 2 ? "quads-" : kind ? "triangles-" : "lines-") + std::to_string(mode) + "-" + std::to_string(n); };
    for (int kind = 0; kind < 3; kind++) for (int mode = 0; mode < 2; mode++) for (int n = 0; n < 16; n++) {
        const float level = anyLevel(levels[n], 0x4000 + kind * 64 + mode * 16 + n);
        const int half = int(level) / 2 + 2, most[3] = { 4 * half, 18 * half * half, 24 * half * half }; // Vertices, or a few more
        checkSplit(name("", kind, mode, n), { mode, kinds[kind], level, 1, vertices(kind + 2), uint32_t(most[kind]) * 32 });
    }
    // Several patches, strips, a strip that's cut, numbers of 16 bits, a first vertex, and instances
    for (int mode = 0; mode < 2; mode++) {
        const std::string end = std::to_string(mode);
        for (int kind = 0; kind < 3; kind++) {
            checkSplit(name("many-", kind, mode, 0), { mode, kinds[kind], 2.5f, 1, vertices((kind + 2) * 3 + 1), 0x3000 });
            checkSplit(name("short-", kind, mode, 0), { mode, kinds[kind], 1, 1, vertices(kind + 2), 0x800, 0 });
            checkSplit(name("first-", kind, mode, 0), { mode, kinds[kind], 1, 1, vertices(kind + 2), 0x800, 1, 1, 7 });
            checkSplit(name("instance-", kind, mode, 0), { mode, kinds[kind], 1, 1, vertices((kind + 2) * 2), 0x4000, 1, 3 });
        }
        std::vector<uint32_t> cut = vertices(9);
        cut[4] = 0xFFFFFFFF;
        checkSplit("split-strip-lines-" + end, { mode, 0x83, 2.5f, 1, vertices(5), 0x1000 });
        checkSplit("split-strip-triangles-" + end, { mode, 0x86, 2.5f, 1, vertices(6), 0x2000 });
        checkSplit("split-cut-lines-" + end, { mode, 0x83, 1, 1, cut, 0x1000 });
        checkSplit("split-cut-triangles-" + end, { mode, 0x86, 1, 1, cut, 0x2000 });
        // Levels that the documents don't have, and where the least is what counts
        static const float odd[14][2] = { { 0, 1 }, { 0.5f, 0 }, { 1.003f, 1 }, { 1.0045f, 1 }, { 2.997f, 1 }, { 14.5f, 1 }, { 15, 1 }, { 15.99f, 1 }, { 16, 1 }, { 17, 1 }, { 32, 1 }, { 1, 3 }, { 5, 2.5f }, { -2, 1 } };
        for (int kind = 0; kind < 3; kind++) for (int n = 0; n < 14; n++) if (!kind || (n != 6 && n != 7)) // Triangles at 15 hang the GPU
            checkSplit(name("odd-", kind, mode, n), { mode, kinds[kind], odd[n][0], odd[n][1], vertices(kind + 2), kind ? 0x10000u : 0x800u });
    }
}

// Levels for each side: the usual ones, limits, and what the documents don't have. The last ones are the same after the limits, or only across
static const float SIDES[28][4] = { { 1, 1, 1, 1 }, { 2, 2, 2, 2 }, { 3, 3, 3, 3 }, { 4, 4, 4, 4 }, { 7, 7, 7, 7 }, { 2.5f, 2.5f, 2.5f, 2.5f }, { 3, 1, 1, 1 }, { 1, 3, 1, 1 },
    { 1, 1, 3, 1 }, { 1, 1, 1, 3 }, { 1, 5, 5, 5 }, { 2, 5, 3.4f, 7 }, { 8, 1, 4, 2.5f }, { 6, 6, 2, 2 }, { 1.5f, 4.25f, 9.75f, 12.9f }, { 5, 6, 7, 8 },
    { 2, 5, 3.4f, 7 }, { 2, 5, 3.4f, 7 }, { 14, 14, 14, 14 }, { 0.5f, 2, 2, 2 }, { 20, 3, 3, 3 }, { -1, 2, 2, 2 },
    { 2, 5, 2, 5 }, { 5, 2, 5, 2 }, { 3, 9, 6, 11 }, { 20, 14, 30, 16 }, { 0.5f, 1, -1, 0 }, { 3, 3, 3, 3.01f } };
static std::vector<uint32_t> sideLevels(int n, int kind, int patches) {
    // Every patch's sides are the one's before turned around by one. Other pictures have any levels
    std::vector<uint32_t> list;
    const int count = kind ? kind + 2 : 1;
    float levels[4];
    for (int k = 0; k < 4; k++) levels[k] = n > 5 && n < 16 ? anyLevel(SIDES[n][k], 0x8000 + n * 16 + kind * 4 + k) : SIDES[n][k];
    for (int k = 0; k < count * patches; k++) {
        uint32_t w;
        memcpy(&w, &levels[(k + k / count) % count], 4);
        list.push_back(w);
    }
    return list;
}
static float leastLevel(int n) { return n == 17 ? 3 : 1; }
static float mostLevel(int n) { return n == 16 ? 4 : 14; }

static void checkSides(bool odd) {
    // The registers with a level for each side of each patch, which is what the indices are then: floats, from AMD's R6xx guide
    static const int kinds[3] = { 0x82, 0x84, 0x93 };
    for (int n = odd ? 16 : 0; n < (odd ? 28 : 16); n++) for (int kind = 0; kind < 3; kind++) for (int patches = 1; patches < 3; patches++)
        checkSplit("split-sides-" + std::to_string(kind) + "-" + std::to_string(n) + (patches == 1 ? "-one" : ""), { 2, kinds[kind], mostLevel(n), leastLevel(n),
            sideLevels(n, kind, patches), kind ? 0x20000u : 0x1000u });
    for (int kind = 0; kind < 3 && !odd; kind++) {
        checkSplit("split-sides-first-" + std::to_string(kind), { 2, kinds[kind], 14, 1, sideLevels(1, kind, kind ? 2 : 8), 0x4000, 1, 1, 7 });
        checkSplit("split-sides-instance-" + std::to_string(kind), { 2, kinds[kind], 14, 1, sideLevels(1, kind, kind ? 2 : 8), 0x8000, 1, 2 });
    }
}

static void checkFullSplits() {
    // Buffers that are too small, by one more triangle each: which vertices are still written, and what's counted
    static const int kinds[3] = { 0x82, 0x84, 0x93 };
    for (int kind = 0; kind < 3; kind++) for (int mode = 0; mode < 3; mode++) for (int n = 1; n < (mode == 2 ? 31 : 17); n++) {
        if (!kind && (mode == 2 || n > 8)) continue;
        std::vector<uint32_t> list = { 100, 101, 102, 103 };
        list.resize(kind + 2);
        checkSplit("split-full-" + std::to_string(kind) + "-" + std::to_string(mode) + "-" + std::to_string(n), { mode, kinds[kind], mode == 2 ? 14 : 4.5f, 1,
            mode == 2 ? sideLevels(11, kind, 1) : list, uint32_t(n) * (kind ? 96 : 64) });
    }
}

// GX2's own fetch shader for tessellation, with the place in the sixth register and the vertices' values from the tenth
static const GX2FetchShader &ownFetch(int kind, int mode) {
    static GX2FetchShader all[3][3];
    GX2FetchShader &own = all[kind][mode];
    if (own.size) return own;
    GX2AttribStream place = valueGroup.attributes[0], numbers = place, value = place;
    place.buffer = numbers.buffer = 16;
    place.location = 5; place.offset = 0;
    numbers.location = 1; numbers.offset = 1;
    value.location = 8;
    const GX2AttribStream streams[3] = { place, numbers, value };
    const uint32_t size = GX2CalcFetchShaderSizeEx(3, GX2FetchShaderType(kind + 1), GX2TessellationMode(mode));
    void *program = memalign(GX2_SHADER_PROGRAM_ALIGNMENT, size);
    memset(program, 0, size);
    GX2InitFetchShaderEx(&own, (uint8_t*)program, 3, streams, GX2FetchShaderType(kind + 1), GX2TessellationMode(mode));
    DCFlushRange(program, size);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, program, size);
    return own;
}
static void ownSemantics(GX2VertexShader &shader) {
    shader.regs.num_sq_vtx_semantic = 12;
    for (int i = 0; i < 32; i++) shader.regs.sq_vtx_semantic[i] = i < 12 ? i : 0xFF; // Location n goes to register n + 1
}

static void checkOwnRegisters(bool lines) {
    // What registers have after it, but for the ones that nothing writes: the numbers, the place and the values
    static const int kinds[3] = { 0x82, 0x84, 0x93 };
    static uint32_t *list = (uint32_t*)memalign(0x40, 0x40);
    for (int kind = !lines; kind < (lines ? 1 : 3); kind++) for (int mode = 0; mode < 3; mode++) {
        static GX2VertexShader shaders[3];
        GX2VertexShader &shader = shaders[kind];
        if (!shader.size) {
            Code code;
            code.callFetch();
            code.stream(0, 0, 0);
            code.stream(0, 4, 5);
            for (int k = 0; k < kind + 2; k++) code.stream(0, 8 + k * 4, 9 + k);
            code.op(I_MOV, 17, 0, ZERO).op(I_MOV, 17, 1, ZERO).op(I_MOV, 17, 2, ZERO).op(I_MOV, 17, 3, ONE);
            code.give(1, Code::POSITION, 17, true);
            code.give(2, 0, 17, true);
            shader = describeVertex(code, 1);
            shader.hasStreamOut = TRUE;
            shader.regs.vgt_strmout_buffer_en = 1;
            shader.streamOutStride[0] = 96;
            ownSemantics(shader);
        }
        Target target(64, 64, RGBA32F);
        Stream buffer(0x8000, 96);
        begin(target);
        bind(valueGroup);
        GX2SetFetchShader(&ownFetch(kind, mode));
        GX2SetVertexShader(&shader);
        patchCorners(target, PATCHES[kind * 2]);
        for (int i = 0; i < 8; i++) {
            const float level = 1 + i % 3;
            if (mode < 2) list[i] = 100 + i; else memcpy(&list[i], &level, 4);
        }
        DCFlushRange(list, 0x40);
        DCFlushRange(vertices, vertexCount * sizeof(Corner));
        GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, vertices, vertexCount * sizeof(Corner));
        GX2SetAttribBuffer(0, 12 * sizeof(Corner), sizeof(Corner), vertices + (mode == 2 ? 100 : 0));
        if (mode < 2) GX2SetAttribBuffer(0, MAX_VERTICES * sizeof(Corner), sizeof(Corner), vertices);
        GX2SetRasterizerClipControlHalfZ(FALSE, FALSE, TRUE);
        GX2SetStreamOutEnable(TRUE);
        GX2SetStreamOutBuffer(0, &buffer.info);
        GX2SetStreamOutContext(0, &buffer.info, 1);
        GX2SetTessellation(GX2TessellationMode(mode), GX2PrimitiveMode(kinds[kind]), GX2_INDEX_TYPE_U32);
        GX2SetMinTessellationLevel(1);
        GX2SetMaxTessellationLevel(mode == 2 ? 14 : mode ? 2.3f : 3);
        GX2DrawIndexedEx(GX2PrimitiveMode(kinds[kind]), mode == 2 && !kind ? 2 : kind + 2, GX2_INDEX_TYPE_U32, list, 0, 1);
        waitGpu();
        GX2SetStreamOutEnable(FALSE);
        GX2SetRasterizerClipControlHalfZ(TRUE, FALSE, TRUE);
        buffer.save("split-own-" + std::to_string(kind) + "-" + std::to_string(mode));
        restart();
    }
}

static void checkSidePictures(bool lines) {
    // Patches with a level for each side, drawn: where in the patch, as the last vertex of each triangle has it and in between
    static const GX2TessellationMode mode = GX2_TESSELLATION_MODE_ADAPTIVE;
    for (int n = 0; n < 28; n++) for (int kind = !lines; kind < (lines ? 1 : 3); kind++) {
        static GX2VertexShader shaders[3];
        GX2VertexShader &shader = shaders[kind];
        if (!shader.size) {
            Code code;
            code.gprs = 13; // As many as the values need
            code.callFetch();
            for (int k = 0; k < 4; k++) {
                const Source to = R(4, k);
                if (kind == 0) code.op(I_ADD, 3, k, R(10, k), { 9, uint32_t(k), true, 0 }).op(I_MULADD, 4, k, R(3, k), R(5, 0), R(9, k));
                else if (kind == 1) code.op(I_MUL_IEEE, 4, k, R(9, k), R(5, 0)).op(I_MULADD, 4, k, R(10, k), R(5, 1), to).op(I_MULADD, 4, k, R(11, k), R(5, 2), to);
                else code.op(I_ADD, 2, k, R(10, k), { 9, uint32_t(k), true, 0 }).op(I_ADD, 3, k, R(11, k), { 12, uint32_t(k), true, 0 })
                    .op(I_MULADD, 2, k, R(2, k), R(5, 0), R(9, k)).op(I_MULADD, 3, k, R(3, k), R(5, 0), R(12, k)).op(I_ADD, 3, k, R(3, k), { 2, uint32_t(k), true, 0 })
                    .op(I_MULADD, 4, k, R(3, k), R(5, 1), R(2, k));
            }
            code.give(1, Code::POSITION, 4, true);
            code.give(2, 0, 5, false);
            code.give(2, 1, 5, true);
            shader = describeVertex(code, 2);
            ownSemantics(shader);
        }
        const uint32_t size = kind ? 128 : 64, height = kind ? 128 : 16;
        Target flat(size, height, RGBA32F), other(size, height, RGBA32F);
        beginTwo(flat, other);
        bind(valueGroup);
        GX2SetFetchShader(&ownFetch(kind, mode));
        GX2SetVertexShader(&shader);
        GX2SetPixelShader(&patchPixels(false));
        patchCorners(flat, PATCHES[kind * 2], n > 5);
        const std::vector<uint32_t> levels = sideLevels(n, kind, n > 5 && kind ? 1 : 2);
        memcpy(patchIndices, levels.data(), levels.size() * 4);
        DCFlushRange(patchIndices, 0x40);
        DCFlushRange(vertices, vertexCount * sizeof(Corner));
        GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, vertices, vertexCount * sizeof(Corner));
        GX2SetAttribBuffer(0, 12 * sizeof(Corner), sizeof(Corner), vertices + 100);
        GX2SetTessellation(mode, GX2PrimitiveMode(PATCHES[kind * 2].mode), GX2_INDEX_TYPE_U32);
        GX2SetMinTessellationLevel(leastLevel(n));
        GX2SetMaxTessellationLevel(mostLevel(n));
        GX2SetCullOnlyControl(GX2_FRONT_FACE_CCW, n % 5 == 3, n % 5 == 4);
        GX2DrawIndexedEx(GX2PrimitiveMode(PATCHES[kind * 2].mode), levels.size(), GX2_INDEX_TYPE_U32, patchIndices, 0, 1);
        GX2SetCullOnlyControl(GX2_FRONT_FACE_CCW, FALSE, FALSE);
        const std::string name = std::string("tess-sides-") + PATCHES[kind * 2].name + "-" + std::to_string(n);
        flat.save(name + "-flat");
        other.save(name + "-smooth");
        restart();
    }
}

static void checkQuadStrips() {
    // One of these at a time, with something else after each: lines that are split, and a draw without that
    for (int n = 0; n < 4; n++) {
        if (!attempt("quad-strips-" + std::to_string(n))) continue;
        std::vector<uint32_t> list;
        for (int i = 0; i < (n & 1 ? 6 : 4); i++) list.push_back(100 + i);
        checkSplit("split-end-" + std::to_string(n), { n / 2, 0x94, 1, 1, list, 0x2000 });
        checkSplit("split-end-lines-" + std::to_string(n), { 0, 0x82, 3, 1, { 100, 101 }, 0x800 });
        Target target(16, 16, RGBA32F);
        begin(target);
        bind(valueGroup);
        someVertices(target, 6);
        draw(GX2_PRIMITIVE_MODE_TRIANGLES);
        target.save("split-end-picture-" + std::to_string(n));
        restart();
    }
}
