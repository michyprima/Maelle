// Checks how the Wii U's GPU rounds and covers pixels, and what the GPU 3D renderer draws for made-up scenes, on the
// console and on the simulated GPU alike, so their results can be compared value by value; see README.md
// Copyright 2026 michyprima
//
// On the console it's an app of its own that runs by itself. The simulator's results go with it as a hash for each
// kilobyte, and only the kilobytes that come out different are written to the SD card

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>
#include <malloc.h>
#include <sys/stat.h>
#include <coreinit/cache.h>
#include <coreinit/core.h>
#include <coreinit/fastmutex.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <gx2/aperture.h>
#include <gx2/clear.h>
#include <gx2/context.h>
#include <gx2/display.h>
#include <gx2/displaylist.h>
#include <gx2/draw.h>
#include <gx2/event.h>
#include <gx2/mem.h>
#include <gx2/registers.h>
#include <gx2/sampler.h>
#include <gx2/semaphore.h>
#include <gx2/shaders.h>
#include <gx2/state.h>
#include <gx2/surface.h>
#include <gx2/swap.h>
#include <gx2/temp.h>
#include <gx2/tessellation.h>
#include <gx2/texture.h>
#include <gx2r/buffer.h>
#include <gx2r/displaylist.h>
#include <gx2r/draw.h>
#include <gx2r/mem.h>
#include <gx2r/surface.h>
#include <whb/gfx.h>
#ifndef GUEST_GPU
#include <whb/proc.h>
#include <whb/sdcard.h>
#endif
// Frames from games are given to the 3D renderer directly, in place of what the core has
#define private public
#define protected public
#include "core.h"
#undef protected
#undef private
#include "settings.h"
#include "worker_thread.h"
#include "../../rom/font.h"

void initGpu3D();
GX2Texture *createTiled3DTexture(uint32_t *data, int scale);
extern std::mutex gx2Mutex;
extern const uint8_t check_value_gsh[], check_texel_gsh[], check_lookup_gsh[], check_alu1_gsh[], check_alu2_gsh[], check_alu3_gsh[],
    check_size_gsh[], check_shadow_gsh[], check_block_gsh[], check_vtex_gsh[];

[[noreturn]] static void stop(const std::string &text);

// GX2 only works from the core that set it up, which is core 2 here as in Maelle, where the renderer's thread is too. So
// everything that uses it runs on a thread there, while the emulation is on core 1; this waits until it's done
static void onGpu(const std::function<void()> &work);

// Keeps GX2 from the renderer's thread; only used in what onGpu runs, which can hold it twice
struct Hold {
    static int depth;
    Hold() { if (!depth++) gx2Mutex.lock(); }
    ~Hold() { if (!--depth) gx2Mutex.unlock(); }
};
int Hold::depth = 0;

// ---------------------------------------------------------------------------------------------------------------------
// Results: a record for each check, with a name, its size and the kilobytes that differ from what's expected

static const uint32_t BLOCK = 1024;
static std::string outPath, folder = "."; // Where the results and the core's own files go
static std::map<std::string, std::vector<uint32_t>> expected;
static bool haveExpected;
static int records, recordsDiffer;
static uint32_t blocksDiffer, blocksKept;

static uint32_t hashBlock(const uint8_t *data, uint32_t size) {
    uint32_t hash = 0x811C9DC5;
    for (uint32_t i = 0; i < size; i++) hash = (hash ^ data[i]) * 0x01000193;
    return hash;
}

static void loadExpected(const char *path) {
    // A count, then for each record its name, how many hashes it has and the hashes
    FILE *file = fopen(path, "rb");
    if (!file) return;
    uint32_t count = 0, blocks = 0;
    char name[32];
    fread(&count, 4, 1, file);
    for (uint32_t i = 0; i < count && fread(name, 32, 1, file) == 1 && fread(&blocks, 4, 1, file) == 1; i++) {
        std::vector<uint32_t> &hashes = expected[std::string(name, strnlen(name, 32))];
        hashes.resize(blocks);
        fread(hashes.data(), 4, blocks, file);
    }
    fclose(file);
    haveExpected = true;
}

static void progress(const std::string &what);

static uint32_t gapSeeds; // Added to the seeds of the checks of gaps, for pictures made after the rules that the first ones told

static void record(std::string name, const void *data, uint32_t size) {
    if (gapSeeds && (!name.rfind("gaps-", 0) || !name.rfind("fmts-", 0))) name[3] = '1' + (gapSeeds >> 16);
    const uint8_t *bytes = (const uint8_t*)data;
    const std::vector<uint32_t> *hashes = expected.count(name) ? &expected[name] : nullptr;
    std::vector<uint32_t> differ;
    for (uint32_t i = 0; i * BLOCK < size; i++) {
        if (!hashes || i >= hashes->size() || hashBlock(bytes + i * BLOCK, std::min(BLOCK, size - i * BLOCK)) != (*hashes)[i])
            differ.push_back(i);
    }
    // The file's opened again for each record, so everything up to a hang is on the SD card
    FILE *file = fopen(outPath.c_str(), "ab");
    if (!file) stop("CAN'T WRITE " + outPath);
    char field[32] = {};
    strncpy(field, name.c_str(), 31);
    // The number of every one that differs, but the contents of only some of them, spread evenly, when there are many;
    // the simulator's own results need them all
    bool all = !name.rfind("scene-", 0) || !name.rfind("frame-", 0) || !name.rfind("vertex-", 0) || !name.rfind("setup-", 0) ||
        !name.rfind("filter-", 0) || !name.rfind("shader-", 0) || !name.rfind("quads-", 0) || !name.rfind("app-", 0) ||
        !name.rfind("calls-", 0) || !name.rfind("gaps-", 0) || !name.rfind("gap2-", 0) || !name.rfind("gap3-", 0) || !name.rfind("gap4-", 0) ||
        !name.rfind("fmt", 0) || !name.rfind("fetch", 0) || !name.rfind("repeats", 0) || !name.rfind("layers", 0) || !name.rfind("compute", 0) || !name.rfind("levels", 0) || !name.rfind("stream", 0) || !name.rfind("geometry", 0) || !name.rfind("tess", 0) || !name.rfind("split", 0) || !name.rfind("flow", 0) || !name.rfind("rest", 0) || !name.rfind("guess", 0);
    uint32_t limit = haveExpected ? (all ? 4096 : 192) : UINT32_MAX;
    uint32_t sizes[2] = { size, uint32_t(differ.size()) }, kept = 0;
    std::vector<uint8_t> packed;
    for (uint32_t n = 0; n < differ.size(); n++) {
        uint32_t i = differ[n];
        bool keep = differ.size() <= limit || uint64_t(n + 1) * limit / differ.size() != uint64_t(n) * limit / differ.size();
        uint32_t index = i | (keep ? 0 : 0x80000000);
        uint8_t block[4 + BLOCK] = {};
        memcpy(block, &index, 4);
        if (keep) memcpy(block + 4, bytes + i * BLOCK, std::min(BLOCK, size - i * BLOCK));
        packed.insert(packed.end(), block, block + (keep ? sizeof(block) : 4));
        kept += keep;
    }
    bool good = fwrite(field, 32, 1, file) == 1 && fwrite(sizes, 8, 1, file) == 1 &&
        (packed.empty() || fwrite(packed.data(), packed.size(), 1, file) == 1);
    if (fclose(file) || !good) stop("CAN'T WRITE " + outPath);
    records++;
    recordsDiffer += !differ.empty();
    blocksDiffer += differ.size();
    blocksKept += kept;
    progress(name);
}

// What was started is listed next to the results, so after something hangs the GPU the app goes on with what's next when it's opened again.
// The first line is which build it was, and each has how many records there were
static std::set<std::string> tried;
static bool goesOn; // Whether this is after a hang
static std::string lastTried;
#ifdef GUEST_GPU
static bool attempt(const std::string&) { return true; }
#else
static std::string triedPath() { return outPath + ".tried.txt"; }
static std::map<std::string, int> frozen; // How many stopped the GPU, of those that only differ in their number
static std::string familyOf(const std::string &name) {
    const size_t end = name.find_last_not_of("0123456789");
    return end == std::string::npos || end + 1 == name.size() ? name : name.substr(0, end + 1);
}
static const int HANGS = 8; // Of each family that's there to stop the GPU
static bool isHang(const std::string &name) { return name.rfind("hang-", 0) == 0; }
static void addFrozen(const std::string &name) {
    frozen[familyOf(name)]++;
    FILE *file = fopen(triedPath().c_str(), "a");
    if (!file || fprintf(file, "!%s\n", name.c_str()) < 0 || fclose(file)) stop("CAN'T WRITE " + triedPath());
}
static void loadTried() {
    std::string last;
#ifdef CHECK_BUILD
    uint32_t build = CHECK_BUILD; // Go on with what another build started, which had this after its time
#else
    uint32_t build = 0x811C9DC5; // Of the expected results, which every build has others of, and when it was compiled
    for (const char *c = __DATE__ __TIME__; *c; c++) build = (build ^ *c) * 0x01000193;
#endif
    for (auto &e : expected) for (uint32_t h : e.second) build = (build ^ h) * 0x01000193;
    char line[128];
    uint32_t known = 0;
    if (FILE *file = fopen(triedPath().c_str(), "r")) {
        goesOn = fgets(line, sizeof(line), file) && sscanf(line, "%x", &known) == 1 && known == build;
        while (goesOn && fgets(line, sizeof(line), file)) {
            char name[64];
            int all, differ;
            if (sscanf(line, "!%63s", name) == 1) { frozen[familyOf(name)]++; last.clear(); continue; }
            if (sscanf(line, "%63s %d %d", name, &all, &differ) != 3) continue;
            tried.insert(last = name);
            records = all;
            recordsDiffer = differ;
        }
        fclose(file);
    }
    if (goesOn) {
        // The last one is what stopped it. One of those that are there for it was the last of its family, unless a reset helped
        if (last.empty()) return;
        int times = isHang(last) ? HANGS : 1;
        if (FILE *file = fopen((outPath + ".hang.txt").c_str(), "r")) {
            while (fgets(line, sizeof(line), file)) if (!strncmp(line, (last + " after").c_str(), last.size() + 6) && strstr(line, "works again")) times = 1;
            fclose(file);
        }
        while (times--) addFrozen(last);
        return;
    }
    FILE *file = fopen(triedPath().c_str(), "w");
    if (!file || fprintf(file, "%08X\n", build) < 0 || fclose(file)) stop("CAN'T WRITE " + triedPath());
}
static bool attempt(const std::string &name) {
    // Not again after two like it, or after the first for shaders with loops and branches, which are all much the same
    const std::string family = familyOf(name);
    if (frozen.count(family) && frozen[family] >= (family.rfind("flow-", 0) == 0 ? 1 : isHang(name) ? HANGS : 2)) return false;
    if (!tried.insert(name).second) return false;
    lastTried = name;
    FILE *file = fopen(triedPath().c_str(), "a");
    if (!file || fprintf(file, "%s %d %d\n", name.c_str(), records, recordsDiffer) < 0 || fclose(file)) stop("CAN'T WRITE " + triedPath());
    return true;
}
#endif

// ---------------------------------------------------------------------------------------------------------------------
// GX2

static GX2ContextState *state;
static WHBGfxShaderGroup valueGroup, texelGroup, lookupGroup, aluGroups[3];
static GX2Sampler samplers[3]; // Repeating, mirrored and clamped
static const GX2SurfaceFormat RGBA8 = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8, RGBA32F = GX2_SURFACE_FORMAT_FLOAT_R32_G32_B32_A32;

struct Corner { float position[4], value[4]; };
static const uint32_t MAX_VERTICES = 65536;
static Corner *vertices;
static uint32_t vertexCount;

struct Reset {}; // Thrown when a reset helped, where that's expected
static bool resetExpected;
#ifndef GUEST_GPU
[[noreturn]] static void worksAgain();
#endif
static void gpuStopped(OSTime stamp) {
#ifndef GUEST_GPU
    // See if the GPU goes on after a reset, so that the console doesn't have to start again. What the number is for isn't known
    const std::string path = outPath + ".hang.txt";
    auto note = [&](const char *what) {
        if (FILE *file = fopen(path.c_str(), "a")) {
            fprintf(file, "%s after %d checks: %s, done %llX of %llX\n", lastTried.c_str(), records, what, (unsigned long long)GX2GetRetiredTimeStamp(), (unsigned long long)stamp);
            fclose(file);
        }
    };
    note("stopped");
    GX2ResetGPU(0);
    note("reset");
    for (int i = 0; i < 500; i++) {
        OSSleepTicks(OSMillisecondsToTicks(10));
        if (GX2GetRetiredTimeStamp() < stamp) continue;
        note("works again");
        if (resetExpected) throw Reset();
        worksAgain();
    }
    note("still stopped");
#endif
    stop("THE GPU STOPPED ANSWERING");
}
static void waitGpu() {
    // Wait for the GPU, but give up after 5 seconds, or 2 when it's expected, since a hang would never end
    GX2Flush();
    OSTime stamp = GX2GetLastSubmittedTimeStamp(), start = OSGetSystemTime();
    while (GX2GetRetiredTimeStamp() < stamp) {
        if (OSGetSystemTime() - start > OSTime(OSMillisecondsToTicks(resetExpected ? 2000 : 5000))) gpuStopped(stamp);
        OSSleepTicks(OSMillisecondsToTicks(1));
    }
}

static void loadShader(WHBGfxShaderGroup &group, const uint8_t *file) {
    if (!WHBGfxLoadGFDShaderGroup(&group, 0, file)) stop("CAN'T LOAD A SHADER");
    WHBGfxInitShaderAttribute(&group, "position", 0, offsetof(Corner, position), GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
    WHBGfxInitShaderAttribute(&group, "value", 0, offsetof(Corner, value), GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
    if (!WHBGfxInitFetchShader(&group)) stop("CAN'T LOAD A SHADER");
}

// Memory the GPU uses is kept for the next surface of the same size and never goes back to the heap, so nothing that's
// still written late can break it
static std::multimap<uint32_t, void*> pool;
static std::map<void*, uint32_t> poolSizes;
static void *take(uint32_t size, uint32_t alignment) {
    auto found = pool.find(size);
    if (found != pool.end() && !((uintptr_t)found->second & (alignment - 1))) {
        void *memory = found->second;
        pool.erase(found);
        return memory;
    }
    // In whole cache lines, or reading it back would undo what the CPU wrote next to it
    void *memory = memalign(std::max<uint32_t>(alignment, 0x100), (size + 31) & ~31);
    if (!memory) stop("OUT OF MEMORY");
    poolSizes[memory] = size;
    return memory;
}
static void give(void *memory) { if (memory) pool.emplace(poolSizes[memory], memory); }

static void *allocate(GX2Surface &surface) {
    GX2CalcSurfaceSizeAndAlignment(&surface);
    surface.image = take(surface.imageSize, surface.alignment);
    memset(surface.image, 0, surface.imageSize);
    DCFlushRange(surface.image, surface.imageSize);
    return surface.image;
}

static GX2Surface describe(uint32_t width, uint32_t height, GX2SurfaceFormat format, GX2SurfaceUse use, GX2TileMode tile,
        GX2AAMode aa = GX2_AA_MODE1X) {
    GX2Surface s = {};
    s.dim = aa ? GX2_SURFACE_DIM_TEXTURE_2D_MSAA : GX2_SURFACE_DIM_TEXTURE_2D;
    s.width = width; s.height = height; s.depth = 1; s.mipLevels = 1;
    s.format = format; s.aa = aa; s.use = use; s.tileMode = tile;
    return s;
}

struct Target {
    GX2ColorBuffer buffer = {};
    void *aux = nullptr;
    Target(uint32_t width, uint32_t height, GX2SurfaceFormat format, GX2AAMode aa = GX2_AA_MODE1X, bool tiled = false) {
        buffer.surface = describe(width, height, format, GX2_SURFACE_USE_COLOR_BUFFER,
            (aa || tiled) ? GX2_TILE_MODE_DEFAULT : GX2_TILE_MODE_LINEAR_ALIGNED, aa);
        allocate(buffer.surface);
        buffer.viewNumSlices = 1;
        if (aa) {
            uint32_t size = 0, alignment = 0;
            GX2CalcColorBufferAuxInfo(&buffer, &size, &alignment);
            aux = take(size, alignment);
            memset(aux, 0xCC, size); // As WHB does for its own multisampled buffers
            DCFlushRange(aux, size);
            buffer.aaBuffer = aux;
            buffer.aaSize = size;
        }
        GX2InitColorBufferRegs(&buffer);
    }
    ~Target() { give(buffer.surface.image); give(aux); }
    Target(const Target&) = delete;

    void finish() {
        // Let the GPU's caches out and the CPU see the result
        GX2Invalidate((GX2InvalidateMode)(GX2_INVALIDATE_MODE_COLOR_BUFFER | GX2_INVALIDATE_MODE_TEXTURE), buffer.surface.image,
            buffer.surface.imageSize);
        waitGpu();
        DCInvalidateRange(buffer.surface.image, buffer.surface.imageSize);
    }
    void save(const std::string &name) {
        finish();
        // Without the space at the end of each row
        uint32_t bytes = buffer.surface.imageSize / (buffer.surface.pitch * buffer.surface.height), row = buffer.surface.width * bytes;
        std::vector<uint8_t> rows(row * buffer.surface.height);
        for (uint32_t y = 0; y < buffer.surface.height; y++)
            memcpy(&rows[y * row], (uint8_t*)buffer.surface.image + y * buffer.surface.pitch * bytes, row);
        record(name, rows.data(), rows.size());
    }
};

struct Image {
    GX2Texture texture = {};
    Image(uint32_t width, uint32_t height, GX2SurfaceFormat format) {
        texture.surface = describe(width, height, format, GX2_SURFACE_USE_TEXTURE, GX2_TILE_MODE_LINEAR_ALIGNED);
        allocate(texture.surface);
        texture.viewNumMips = 1; texture.viewNumSlices = 1; texture.compMap = 0x00010203;
        GX2InitTextureRegs(&texture);
    }
    ~Image() { give(texture.surface.image); }
    Image(const Image&) = delete;
    float *floats(uint32_t x, uint32_t y) { return (float*)texture.surface.image + (y * texture.surface.pitch + x) * 4; }
    uint32_t &word(uint32_t x, uint32_t y) { return ((uint32_t*)texture.surface.image)[y * texture.surface.pitch + x]; }
    void done() {
        // The GPU reads floats little-endian, whoever wrote them
        if (texture.surface.format == RGBA32F) {
            uint32_t *words = (uint32_t*)texture.surface.image;
            for (uint32_t i = 0; i < texture.surface.imageSize / 4; i++) words[i] = __builtin_bswap32(words[i]);
        }
        DCFlushRange(texture.surface.image, texture.surface.imageSize);
        GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, texture.surface.image, texture.surface.imageSize);
    }
};

static void bind(const WHBGfxShaderGroup &group) {
    GX2SetFetchShader(&group.fetchShader);
    GX2SetVertexShader(group.vertexShader);
    GX2SetPixelShader(group.pixelShader);
}

static void begin(Target &target) {
    // Start from plain drawing: no tests, no blending, every channel written
    GX2SetContextState(state);
    GX2SetColorBuffer(&target.buffer, GX2_RENDER_TARGET_0);
    GX2SetViewport(0, 0, target.buffer.surface.width, target.buffer.surface.height, 0.0f, 1.0f);
    GX2SetScissor(0, 0, target.buffer.surface.width, target.buffer.surface.height);
    GX2SetRasterizerClipControlHalfZ(TRUE, FALSE, TRUE);
    GX2SetCullOnlyControl(GX2_FRONT_FACE_CCW, FALSE, FALSE);
    GX2SetDepthStencilControl(FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS, FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_KEEP,
        GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP, GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_KEEP,
        GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP);
    GX2SetAlphaTest(FALSE, GX2_COMPARE_FUNC_ALWAYS, 0.0f);
    GX2SetColorControl(GX2_LOGIC_OP_COPY, 0, FALSE, TRUE);
    GX2ChannelMask all = GX2_CHANNEL_MASK_RGBA, none = GX2ChannelMask(0);
    GX2SetTargetChannelMasks(all, none, none, none, none, none, none, none);
    GX2SetLineWidth(1.0f);
    GX2SetPointSize(1.0f, 1.0f);
}

static void clear(Target &target, float value = 0) {
    GX2ClearColor(&target.buffer, value, value, value, value);
    GX2SetContextState(state); // Clearing changes the state
}

static void add(const Corner &v) {
    if (vertexCount >= MAX_VERTICES) stop("TOO MANY VERTICES");
    vertices[vertexCount++] = v;
}

static uint32_t drawn;
static void draw(GX2PrimitiveMode mode = GX2_PRIMITIVE_MODE_TRIANGLES) {
    // Draw the vertices added since the last draw; the buffer's used again once the GPU's done with it
    if (vertexCount == drawn) return;
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, vertices, MAX_VERTICES * sizeof(Corner));
    GX2SetAttribBuffer(0, MAX_VERTICES * sizeof(Corner), sizeof(Corner), vertices);
    DCFlushRange(vertices + drawn, (vertexCount - drawn) * sizeof(Corner));
    GX2DrawEx(mode, vertexCount - drawn, drawn, 1);
    drawn = vertexCount;
}
static void restart() { waitGpu(); vertexCount = drawn = 0; }

// A vertex at a place in pixels of a target, whose sides are powers of 2 so nothing rounds before the GPU
static Corner place(Target &t, float x, float y, float a = 0, float b = 0, float c = 0, float d = 0, float w = 1, float z = 0) {
    float halfW = t.buffer.surface.width / 2.0f, halfH = t.buffer.surface.height / 2.0f;
    return { { (x / halfW - 1) * w, (1 - y / halfH) * w, z * w, w }, { a, b, c, d } };
}

static void rectangle(Target &t, float x0, float y0, float x1, float y1, const float *v0, const float *v1) {
    // The value goes from v0 to v1, in x and z along the width and y and w along the height
    Corner a = place(t, x0, y0, v0[0], v0[1], v0[2], v0[3]), b = place(t, x1, y0, v1[0], v0[1], v1[2], v0[3]);
    Corner c = place(t, x1, y1, v1[0], v1[1], v1[2], v1[3]), d = place(t, x0, y1, v0[0], v1[1], v0[2], v1[3]);
    for (const Corner &v : { a, b, c, a, c, d }) add(v);
}

static void drawImage(Target &target, Image &image, const WHBGfxShaderGroup &group) {
    // Every texel over its own pixel
    static const float zero[4] = { 0, 0, 0, 0 }, one[4] = { 1, 1, 0, 0 };
    bind(group);
    GX2SetPixelTexture(&image.texture, 0);
    GX2SetPixelSampler(&samplers[2], 0);
    rectangle(target, 0, 0, target.buffer.surface.width, target.buffer.surface.height, zero, one);
    draw();
}

// Builds with another CHECK_SEEDS draw other pictures of the same kinds, to try rules on what they weren't made from
#ifndef CHECK_SEEDS
#define CHECK_SEEDS 0
#endif
static struct Seed {
    uint32_t value = 0;
    void operator=(uint32_t v) { value = v + CHECK_SEEDS; }
    operator uint32_t() const { return value - CHECK_SEEDS; } // What gives the same when it's set again
} seed;
static uint32_t rnd() { uint32_t &v = seed.value; v ^= v << 13; v ^= v >> 17; v ^= v << 5; return v; }
static uint32_t rnd(uint32_t n) { return (rnd() >> 4) % n; }
static float bits(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }
static uint32_t bits(float f) { uint32_t v; memcpy(&v, &f, 4); return v; }
static float mantissa(int exponent) { return bits(uint32_t(127 + exponent) << 23 | (rnd() >> 9)); } // From 2^exponent to twice that

// ---------------------------------------------------------------------------------------------------------------------
// The checks

static void checkMath() {
    // The shader instructions, on values as they come up in the renderer and then on any
    for (int set = 0; set < 3; set++) {
        Image input(256, 256, RGBA32F);
        seed = 0xA1000001 + set;
        for (int y = 0; y < 256; y++) for (int x = 0; x < 256; x++) {
            float *v = input.floats(x, y);
            for (int k = 0; k < 3; k++) {
                int e = set == 0 ? int(rnd(3)) - 2 : set == 1 ? int(rnd(28)) - 12 : int(rnd(60)) - 30;
                v[k] = mantissa(e) * ((set && rnd(2)) ? -1 : 1);
            }
            if (set == 1) v[0] = fabsf(v[0]); // Logarithms of depths, and powers that bring them back
            if (set == 1) v[1] = mantissa(int(rnd(8)) - 3) * (rnd(2) ? 1 : -1);
            if (set == 2 && y < 4) {
                // Whole numbers, powers of 2 and what has no exact answer
                static const uint32_t special[] = { 0, 0x80000000, 0x7F800000, 0xFF800000, 0x7FC00000, 1, 0x00800000, 0x7F7FFFFF };
                v[0] = y == 0 ? float(x - 128) : y == 1 ? ldexpf(1, x / 2 - 64) : y == 2 ? bits(special[x & 7]) : x + 0.5f;
                v[1] = y == 0 ? float(x - 128) : y == 1 ? float(x) / 4 - 32 : y == 2 ? bits(special[(x >> 3) & 7]) : 0;
                v[2] = y == 2 ? bits(special[(x >> 5) & 7]) : float(x);
            }
            v[3] = 1;
        }
        input.done();
        for (int i = 0; i < 3; i++) {
            Target target(256, 256, RGBA32F);
            begin(target);
            drawImage(target, input, aluGroups[i]);
            target.save("math" + std::to_string(i + 1) + "-" + std::to_string(set));
            restart();
        }
    }
}

static void checkTables() {
    // The reciprocal and logarithm of every float from 1 to 2 and then from 0.5 to 1, and the power of 2 of as many values
    // from 0 to 1 and then from -1 to 0. The logarithms are saved whole, since they're far off in steps where they're small;
    // the others as how many steps they're from the exact results rounded, where 127 and -128 stand for that much or more
    static const int SIZE = 1024, PASSES = (1 << 23) / (SIZE * SIZE);
    for (int half = 0; half < 2; half++) for (int pass = 0; pass < PASSES; pass++) {
        Image input(SIZE, SIZE, RGBA32F);
        auto values = [&](int i, float *v) {
            uint32_t n = pass * SIZE * SIZE + i;
            v[0] = bits((half ? 0x3F000000 : 0x3F800000) | n);
            v[1] = half ? (n + 1) / -8388608.0f : n / 8388608.0f;
        };
        for (int i = 0; i < SIZE * SIZE; i++) {
            float *v = input.floats(i % SIZE, i / SIZE);
            values(i, v);
            v[2] = v[3] = 1;
        }
        input.done();
        Target target(SIZE, SIZE, RGBA32F);
        begin(target);
        drawImage(target, input, aluGroups[0]);
        target.finish();
        std::vector<int8_t> recip(SIZE * SIZE), exp(SIZE * SIZE);
        std::vector<uint32_t> log(SIZE * SIZE); // Little-endian, as the GPU writes them
        for (int i = 0; i < SIZE * SIZE; i++) {
            const uint32_t *got = (uint32_t*)target.buffer.surface.image + ((i / SIZE) * target.buffer.surface.pitch + i % SIZE) * 4;
            float v[2];
            values(i, v);
            auto steps = [&](int k, float exact) {
                int64_t apart = int64_t(int32_t(__builtin_bswap32(got[k]))) - int32_t(bits(exact));
                return int8_t(std::min<int64_t>(std::max<int64_t>(apart, -128), 127));
            };
            recip[i] = steps(0, 1.0f / v[0]);
            log[i] = got[1];
            exp[i] = steps(2, float(exp2(double(v[1]))));
        }
        std::string number = std::to_string(half * PASSES + pass);
        record("table-recip-" + number, recip.data(), recip.size());
        record("table-exp-" + number, exp.data(), exp.size());
        // In parts, since only so much of each check is saved
        for (int part = 0; part < 4; part++)
            record("table-log-" + number + "-" + std::to_string(part), &log[part * SIZE * SIZE / 4], SIZE * SIZE);
        restart();
    }
}

static void checkTexels() {
    // The float every value of a texture's format reads as
    static const struct { const char *name; GX2SurfaceFormat format; int bytes; } formats[] = {
        { "r8", GX2_SURFACE_FORMAT_UNORM_R8, 1 }, { "rgba8", RGBA8, 4 }, { "r16", GX2_SURFACE_FORMAT_UNORM_R16, 2 },
        { "rg16", GX2_SURFACE_FORMAT_UNORM_R16_G16, 4 } };
    for (auto &f : formats) {
        Image input(256, 256, f.format);
        for (int y = 0; y < 256; y++) for (int x = 0; x < 256; x++) {
            uint8_t *p = (uint8_t*)input.texture.surface.image + (y * input.texture.surface.pitch + x) * f.bytes;
            for (int k = 0; k < f.bytes; k++) p[k] = (k & 1) ? (f.bytes == 4 && k > 1 ? 255 - y : y) : (k > 1 ? 255 - x : x);
        }
        input.done();
        Target target(256, 256, RGBA32F);
        begin(target);
        drawImage(target, input, texelGroup);
        target.save(std::string("texel-") + f.name);
        restart();
    }
}

static void checkFormats() {
    // Colors as each format stores them: around every rounding point in ever finer steps, then any
    static const struct { const char *name; GX2SurfaceFormat format; int levels; } formats[] = {
        { "rgba8", RGBA8, 255 }, { "rg16", GX2_SURFACE_FORMAT_UNORM_R16_G16, 65535 }, { "r16", GX2_SURFACE_FORMAT_UNORM_R16, 65535 },
        { "rg32f", GX2_SURFACE_FORMAT_FLOAT_R32_G32, 255 } };
    for (auto &f : formats) {
        Image input(512, 512, RGBA32F);
        seed = 0xB2000001;
        for (int y = 0; y < 512; y++) for (int x = 0; x < 512; x++) {
            float *v = input.floats(x, y);
            for (int k = 0; k < 4; k++) {
                uint32_t level = f.levels == 255 ? uint32_t(y >> 1) : rnd(f.levels);
                double at = (level + 0.5) / f.levels, step = double(int(x) - 256) / 256;
                // One channel each for a hundredth, a tenth and a thousandth of a level, and one for any value
                double width = k == 0 ? 0.01 : k == 1 ? 0.1 : 0.001;
                v[k] = k == 3 ? (y & 1 ? float(rnd(256)) / 255 : mantissa(-1 - int(rnd(9)))) : float(at + step * width / f.levels);
            }
            if (y == 511) for (int k = 0; k < 4; k++) v[k] = float(x - 100 + k) / 200; // Past both ends
        }
        input.done();
        Target target(512, 512, f.format);
        begin(target);
        drawImage(target, input, texelGroup);
        target.save(std::string("format-") + f.name);
        restart();
    }
    // Clears have their own way to convert
    std::vector<uint32_t> clears;
    seed = 0xB2000002;
    Target target(64, 64, RGBA8);
    for (int i = 0; i < 64; i++) {
        begin(target);
        float c[4];
        for (int k = 0; k < 4; k++) c[k] = i < 32 ? rnd(32) / 31.0f : (rnd(255) + 0.5f) / 255 + (int(rnd(200)) - 100) * 1e-6f;
        GX2ClearColor(&target.buffer, c[0], c[1], c[2], c[3]);
        target.finish();
        clears.push_back(((uint32_t*)target.buffer.surface.image)[64 * 5 + 7]);
    }
    record("clears", clears.data(), clears.size() * 4);
}

static void blendTies(bool fog, uint32_t first, const std::string &name) {
    // Blended colors within a rounding step of where one 8-bit level turns into the next, which random ones hardly ever are;
    // each source color is worked out for a color below and an alpha, and kept when its 12 bits come close enough
    static const float constants[3] = { 0.2f, 0.45f, 0.8f };
    auto cut12 = [](float v) { return bits(bits(v) & ~0xFFF); };
    Image below(512, 8, RGBA32F), above(512, 8, RGBA32F);
    seed = first + fog;
    for (int y = 0; y < 8; y++) for (int x = 0; x < 512; x++) {
        float *a = above.floats(x, y), *b = below.floats(x, y);
        a[3] = cut12(mantissa(-1 - int(rnd(3))));
        b[3] = 0;
        for (int k = 0; k < 3; k++) {
            while (true) {
                int level = rnd(256);
                double c = cut12(constants[k]), d = level ? bits((bits(level / 255.0f) + 0x800) & ~0xFFF) : 0, edge = (rnd(255) + 0.5) / 255;
                double v = fog ? (edge - d) / (c - d) : (edge - d * (1 - double(a[3]))) / a[3];
                if (!(v > 0.01 && v < 1)) continue;
                a[k] = cut12(float(v) + bits(uint32_t(127 - 40) << 23));
                double sum = fog ? a[k] * c + d * (1 - double(a[k])) : double(a[k]) * a[3] + d * (1 - double(a[3]));
                int e;
                frexp(sum, &e);
                if (fabs(sum - edge) > ldexp(1.5, e - 24)) continue;
                b[k] = level / 255.0f;
                break;
            }
        }
    }
    below.done(); above.done();
    Target target(512, 8, RGBA8);
    begin(target);
    drawImage(target, below, texelGroup);
    GX2SetColorControl(GX2_LOGIC_OP_COPY, 1, FALSE, TRUE);
    GX2SetBlendConstantColor(constants[0], constants[1], constants[2], 1.0f);
    GX2SetBlendControl(GX2_RENDER_TARGET_0, fog ? GX2_BLEND_MODE_BLEND_FACTOR : GX2_BLEND_MODE_SRC_ALPHA,
        fog ? GX2_BLEND_MODE_INV_SRC_COLOR : GX2_BLEND_MODE_INV_SRC_ALPHA, GX2_BLEND_COMBINE_MODE_ADD, FALSE, GX2_BLEND_MODE_ONE,
        GX2_BLEND_MODE_ZERO, GX2_BLEND_COMBINE_MODE_ADD);
    drawImage(target, above, texelGroup);
    target.save(name + (fog ? "-fog" : "-alpha"));
    restart();
}

static void checkHalves() {
    // Sums that end exactly halfway between two floats, or almost, which random values hardly ever do
    for (int set = 0; set < 3; set++) {
        Image input(256, 256, RGBA32F);
        seed = 0xA7000001 + set;
        for (int y = 0; y < 256; y++) for (int x = 0; x < 256; x++) {
            float *v = input.floats(x, y);
            // One random number to a statement, so every compiler takes them in the same order
            int e = int(rnd(12)) - 6, lost = int(rnd(3)) / 2, sign0 = rnd(2) ? -1 : 1, sign1 = rnd(2) ? -1 : 1;
            if (set == 0) {
                // A product of a few bits, the last one half or a quarter of the last of what it's added to
                int bitsA = 1 + rnd(12), bitsB = 1 + rnd(11);
                int a = rnd(1 << bitsA) | 1, b = rnd(1 << bitsB) | 1, down = rnd(12);
                v[0] = ldexpf(a, -down) * sign0;
                v[1] = ldexpf(b, e - 24 - lost + down);
                v[2] = mantissa(e) * sign1;
            }
            else if (set == 1) {
                // The same with the product as the larger one
                int bitsC = 1 + rnd(22), c = rnd(1 << bitsC) | 1;
                v[0] = bits(bits(mantissa(0)) & ~0xFFF) * sign0;
                v[1] = bits(bits(mantissa(e)) & ~0xFFF);
                v[2] = ldexpf(c, std::ilogb(v[0] * v[1]) - 24 - lost) * sign1;
            }
            else {
                // Any product, with what brings the sum as close to a half as it gets
                v[0] = mantissa(0) * sign0;
                v[1] = mantissa(e);
                int whole = rnd(1 << 23), up = rnd(4);
                double goal = ldexp((1 << 23) + whole + 0.5, e + up - 25) * sign1;
                v[2] = float(goal - double(v[0]) * v[1]);
            }
            v[3] = 1;
        }
        input.done();
        Target target(256, 256, RGBA32F);
        begin(target);
        drawImage(target, input, aluGroups[1]);
        target.save("halves-" + std::to_string(set));
        restart();
    }
}

static void checkEqual() {
    // Triangles and quads where some corners have the same W, as those of anything that stands upright in a game do, many with
    // sides along the axes; the first set gives the weights themselves and the second values like texture coordinates
    for (std::string kind : { "weights", "values", "quads" }) {
        Target target(512, 512, RGBA32F);
        begin(target);
        clear(target);
        seed = 0xE9000001;
        bind(valueGroup);
        for (int i = 0; i < 500; i++) {
            int size = 8 << rnd(6), x = rnd(512), y = rnd(512), n = kind == "quads" ? 4 : 3, straight = rnd(3), same = rnd(6);
            auto near = [&](int v) { return std::min(std::max(v * 16 + int(rnd(size * 32)) - size * 16, 0), 512 * 16) / 16.0f + 127 / 256.0f; };
            float x0 = near(x), x1 = near(x), y0 = near(y), y1 = near(y), w[2];
            for (int k = 0; k < 2; k++) w[k] = mantissa(int(rnd(5)) - 2);
            int turn = rnd(4);
            for (int j = 0; j < n; j++) {
                int k = (j + turn) & 3;
                bool right = k == 1 || k == 2, low = k >= 2;
                float px = right ? x1 : x0, py = low ? y1 : y0;
                // Two of three have a straight corner, or for quads all of them, and the rest go anywhere
                if (!straight) { px = near(x); py = near(y); }
                float at = same == 0 ? w[0] : same < 3 ? w[right] : same < 5 ? w[low] : w[k & 1];
                float v[4] = { float(i + 1), float(k == 0), float(k == 1), float(k == 2) };
                if (kind != "weights") { v[1] = right ? 64 : 0; v[2] = low ? -32.5f : 96; v[3] = rnd(4097) / 16.0f - 128; }
                add(place(target, std::min(px, 512.0f), std::min(py, 512.0f), v[0], v[1], v[2], v[3], at));
            }
        }
        draw(kind == "quads" ? GX2_PRIMITIVE_MODE_QUADS : GX2_PRIMITIVE_MODE_TRIANGLES);
        target.save("equal-" + kind);
        restart();
    }
}

struct BlendKind { const char *name; GX2BlendMode src, dst, srcA, dstA; GX2BlendCombineMode opA, op; };

static void blendColors(const BlendKind &mode) {
    for (int set = 0; set < 2; set++) {
        Image below(512, 512, RGBA32F), above(512, 512, RGBA32F);
        seed = 0xC3000001 + set;
        for (int y = 0; y < 512; y++) for (int x = 0; x < 512; x++) {
            float *a = above.floats(x, y), *b = below.floats(x, y);
            for (int k = 0; k < 4; k++) {
                // Colors as the DS has them first, with every alpha it has, then any
                b[k] = (set ? rnd(256) : (x & 255)) / 255.0f;
                a[k] = set ? mantissa(-1 - int(rnd(4))) : k == 3 ? (y & 31) / 31.0f : rnd(64) / 63.0f;
            }
        }
        below.done(); above.done();
        Target target(512, 512, RGBA8);
        begin(target);
        drawImage(target, below, texelGroup);
        GX2SetColorControl(GX2_LOGIC_OP_COPY, 1, FALSE, TRUE);
        GX2SetBlendConstantColor(0.2f, 0.45f, 0.8f, 1.0f);
        GX2SetBlendControl(GX2_RENDER_TARGET_0, mode.src, mode.dst, mode.op, TRUE, mode.srcA, mode.dstA, mode.opA);
        drawImage(target, above, texelGroup);
        target.save(std::string("blend-") + mode.name + std::to_string(set));
        restart();
    }
}

static void checkBlending() {
    static const struct BlendKind modes[] = {
        { "alpha", GX2_BLEND_MODE_SRC_ALPHA, GX2_BLEND_MODE_INV_SRC_ALPHA, GX2_BLEND_MODE_ONE, GX2_BLEND_MODE_ONE, GX2_BLEND_COMBINE_MODE_MAX, GX2_BLEND_COMBINE_MODE_ADD },
        { "fog", GX2_BLEND_MODE_BLEND_FACTOR, GX2_BLEND_MODE_INV_SRC_COLOR, GX2_BLEND_MODE_BLEND_FACTOR, GX2_BLEND_MODE_INV_SRC_ALPHA, GX2_BLEND_COMBINE_MODE_ADD, GX2_BLEND_COMBINE_MODE_ADD },
        { "add", GX2_BLEND_MODE_ONE, GX2_BLEND_MODE_ONE, GX2_BLEND_MODE_ONE, GX2_BLEND_MODE_ONE, GX2_BLEND_COMBINE_MODE_ADD, GX2_BLEND_COMBINE_MODE_ADD } };
    for (auto &mode : modes) blendColors(mode);

    // The alpha test, with alphas a few of the smallest steps from what they're compared with, and then larger ones
    Image input(256, 256, RGBA32F);
    static const float refs[4] = { 0.0f, 0.99f, 3 / 31.0f, 0.5f };
    seed = 0xC3000009;
    for (int y = 0; y < 256; y++) for (int x = 0; x < 256; x++) {
        float *v = input.floats(x, y), ref = refs[y >> 6];
        v[0] = v[1] = v[2] = 1;
        v[3] = (y & 32) ? ref + (x - 128) * ldexpf(1, -int(y & 31) - 4) : bits(bits(ref) + uint32_t((x - 128) * (1 + (y & 31) * 8)));
    }
    input.done();
    Target target(256, 256, RGBA8);
    begin(target);
    clear(target);
    for (int i = 0; i < 4; i++) {
        GX2SetScissor(0, i * 64, 256, 64);
        GX2SetAlphaTest(TRUE, GX2_COMPARE_FUNC_GREATER, refs[i]);
        drawImage(target, input, texelGroup);
    }
    target.save("alphatest");
    restart();
}

static void checkLookups() {
    // Which texel a coordinate reads, close to where one ends and the next starts, for every size and way to repeat
    for (int size = 8; size <= 1024; size *= 2) {
        Image texels(size, size, RGBA8), coordinates(256, 256, RGBA32F);
        for (int y = 0; y < size; y++) for (int x = 0; x < size; x++)
            texels.word(x, y) = (x & 255) << 24 | (x >> 8) << 16 | (y & 255) << 8 | (y >> 8);
        seed = 0xD4000001 + size;
        for (int y = 0; y < 256; y++) for (int x = 0; x < 256; x++) {
            float *v = coordinates.floats(x, y);
            for (int k = 0; k < 2; k++) {
                // Texels from before the start to past the end, plus or minus from 1/2 to 1/2^20 of one
                float edge = int(rnd(size * 4)) - size * 3 / 2;
                v[k] = (edge + (rnd(2) ? 1 : -1) * mantissa(-1 - int(rnd(20)))) / size;
            }
            if (y >= 252) v[x & 1] = float(rnd(size * 2)) / size; // Exactly on an edge
        }
        texels.done(); coordinates.done();
        for (int mode = 0; mode < 3; mode++) {
            Target target(256, 256, RGBA8);
            begin(target);
            GX2SetPixelTexture(&texels.texture, 1);
            GX2SetPixelSampler(&samplers[mode], 1);
            drawImage(target, coordinates, lookupGroup);
            target.save("lookup-" + std::to_string(size) + "-" + std::to_string(mode));
            restart();
        }
    }
}

static void values(float *v, int id) { v[0] = id; v[1] = rnd(1025) - 512.0f; v[2] = rnd(4097) / 4096.0f; v[3] = mantissa(int(rnd(10))); }

static void shapes(Target &t, const std::string &kind) {
    // Triangles and lines of many kinds; the values that come out also tell which one each pixel is from
    float v[4][4];
    if (kind == "outside") {
        // Lines around the edges of the view, many of them all or partly past it
        for (int i = 0; i < 1500; i++) {
            float along = rnd(512 * 16) / 16.0f, past = rnd(1025) / 128.0f - 5;
            for (int k = 0; k < 2; k++) {
                float a = along + rnd(1025) / 32.0f - 16, b = past + rnd(513) / 256.0f - 1;
                values(v[k], i + 1);
                if (i & 1) b = 512 - b;
                add(place(t, (i & 2) ? a : b, (i & 2) ? b : a, v[k][0], v[k][1], v[k][2], v[k][3]));
            }
        }
        return;
    }
    if (kind.rfind("weights", 0) == 0) {
        // Each corner has a value of its own that's 1 there and 0 at the others, so what comes out are the weights
        // themselves; one corner's depth is 1 too. The corners are halfway between the GPU's steps of 1/256 of a pixel, so
        // how their places are rounded doesn't matter
        bool line = kind == "weights-lines";
        for (int i = 0; i < (line ? 1024 : 300); i++) {
            int size = line ? 8 : 8 << rnd(6), x = line ? (i & 31) * 16 + 8 : rnd(512), y = line ? (i >> 5) * 16 + 8 : rnd(512);
            for (int k = 0; k < (line ? 2 : 3); k++) {
                float px = std::min(std::max(x * 256 + int(rnd(size * 512)) - size * 256, 0), 512 * 256 - 1) / 256.0f + 1 / 512.0f;
                float py = std::min(std::max(y * 256 + int(rnd(size * 512)) - size * 256, 0), 512 * 256 - 1) / 256.0f + 1 / 512.0f;
                int e = int(rnd(6)) - 3;
                float w = mantissa(e);
                if (kind == "weights") w = 1;
                else if (kind == "weights-powers") w = ldexpf(1, e);
                add(place(t, px, py, i + 1, k == 0, k == 1, k == 2, w, k == i % (line ? 2 : 3)));
            }
        }
        return;
    }
    if (kind.rfind("signs", 0) == 0) {
        // Values of either sign: of about the same size, of any, and one large one with small ones across from it, like the
        // distances to a polygon's edges
        for (int i = 0; i < 400; i++) {
            float x = rnd(512), y = rnd(512), size = 16 << rnd(5);
            for (int k = 0; k < 3; k++) {
                float px = std::min(std::max(x + (rnd(2049) / 1024.0f - 1) * size, 0.0f), 512.0f);
                float py = std::min(std::max(y + (rnd(2049) / 1024.0f - 1) * size, 0.0f), 512.0f);
                float near = mantissa(-int(rnd(2))) * (rnd(2) ? 1 : -1), any = mantissa(int(rnd(12)) - 6) * (rnd(2) ? 1 : -1);
                float edge = k == i % 3 ? mantissa(int(rnd(10))) : -mantissa(-1 - int(rnd(12)));
                add(place(t, px, py, i + 1, near, any, (i & 1) ? edge : -edge, kind == "signs" ? 1.0f : mantissa(int(rnd(6)) - 3)));
            }
        }
        return;
    }
    if (kind == "line-ties") {
        // Lines on a grid of quarters of a pixel, or of eighths for samples, so that many edges and starts are exactly at one
        int step = t.buffer.surface.aa ? 8 : 4;
        for (int i = 0; i < 1024; i++) {
            float x = (i & 31) * 16 + 3, y = (i >> 5) * 16 + 3;
            for (int k = 0; k < 2; k++) {
                values(v[k], i + 1);
                float px = rnd(10 * step + 1) / float(step), py = rnd(10 * step + 1) / float(step);
                add(place(t, x + px, y + py, v[k][0], v[k][1], v[k][2], v[k][3], 1, (i + 1) / 1025.0f));
            }
        }
        return;
    }
    if (kind == "sample-ties") {
        for (int i = 0; i < 4096; i++) for (int k = 0; k < 3; k++) {
            float px = rnd(65) / 8.0f, py = rnd(65) / 8.0f;
            add(place(t, (i & 63) * 8 + px, (i >> 6) * 8 + py, 0, 0, 0, 0, 1, (i + 1) / 4097.0f));
        }
        return;
    }
    if (kind == "large" || kind == "depth" || kind == "perspective") {
        for (int i = 0; i < 300; i++) {
            float x = rnd(512), y = rnd(512), size = 8 << rnd(6);
            for (int k = 0; k < 3; k++) {
                values(v[k], i + 1);
                float px = std::min(std::max(x + (rnd(2049) / 1024.0f - 1) * size, 0.0f), 512.0f);
                float py = std::min(std::max(y + (rnd(2049) / 1024.0f - 1) * size, 0.0f), 512.0f);
                add(place(t, px, py, v[k][0], v[k][1], v[k][2], v[k][3], kind == "perspective" ? mantissa(int(rnd(6)) - 3) : 1.0f,
                    rnd(0x1000001) / float(0x1000000)));
            }
        }
        return;
    }
    if (kind == "edges") {
        // Straight edges in steps of 1/2048 of a pixel past where they start or stop covering a pixel
        for (int i = 0; i < 4096; i++) {
            float x = (i & 63) * 8, y = (i >> 6) * 8, at = (i - 2048) / 2048.0f / 8;
            float value[4] = { float(i + 1), 0, 0, 0 };
            float left = (i & 1) ? 3.5f + at * 0.25f : 2, top = (i & 1) ? 2 : 3.5f + at * 0.25f;
            rectangle(t, x + left, y + top, x + 6.5f + at, y + 5.5f - at, value, value);
        }
        return;
    }
    bool line = kind == "lines" || kind == "wide";
    int cell = kind == "quads" || line ? 16 : 8, across = 512 / cell, corners = kind == "quads" ? 4 : line ? 2 : 3;
    // Lines that touch share a corner exactly; ties puts corners on half pixels, so edges go through centers
    float step = kind == "ties" ? 2 : kind == "tiny" ? 1024 : 256;
    for (int i = 0; i < across * across; i++) {
        float x = (i % across) * cell, y = (i / across) * cell;
        for (int k = 0; k < corners; k++) {
            values(v[k], i + 1);
            float px = rnd(uint32_t(cell * step) + 1) / step, py = rnd(uint32_t(cell * step) + 1) / step;
            if (kind == "quads") {
                // Going around, so they don't cross themselves
                px = ((k == 1 || k == 2) ? 8 : 0) + px / 2;
                py = (k >= 2 ? 8 : 0) + py / 2;
            }
            add(place(t, x + px, y + py, v[k][0], v[k][1], v[k][2], v[k][3]));
        }
    }
}

static void checkShapes() {
    for (std::string kind : { "large", "perspective", "tiny", "ties", "edges", "quads", "lines", "wide", "outside",
            "weights", "weights-powers", "weights-perspective", "weights-lines" }) {
        Target target(512, 512, RGBA32F);
        begin(target);
        clear(target);
        seed = 0xE5000001;
        bind(valueGroup);
        shapes(target, kind);
        bool line = kind == "lines" || kind == "wide" || kind == "outside" || kind == "weights-lines";
        if (kind == "wide" || kind == "outside") GX2SetLineWidth(2.0f); // As the renderer marks cracks
        draw(kind == "quads" ? GX2_PRIMITIVE_MODE_QUADS : line ? GX2_PRIMITIVE_MODE_LINES : GX2_PRIMITIVE_MODE_TRIANGLES);
        target.save("shapes-" + kind);
        restart();
    }
}

static void checkSamples() {
    // Multisampling: which samples are covered, what color they get, and how they're put together
    for (std::string kind : { "edges", "tiny", "colors", "resolve" }) {
        // Resolving only works to a tiled surface, as the renderer does it, so that's then copied to rows
        Target samples(512, 512, RGBA8, GX2_AA_MODE4X), resolved(512, 512, RGBA8, GX2_AA_MODE1X, true), target(512, 512, RGBA8);
        begin(samples);
        clear(samples);
        seed = 0xF6000001;
        bind(valueGroup);
        if (kind == "edges") {
            // An edge at each 1/256 of a pixel from the left, right, top and bottom, and slanted ones
            const float white[4] = { 1, 1, 1, 1 };
            for (int i = 0; i < 1024; i++) {
                float x = (i & 63) * 8, y = (i >> 6) * 8, at = (i & 255) / 256.0f;
                if (i < 256) rectangle(samples, x + 3 + at, y + 2, x + 6, y + 6, white, white);
                else if (i < 512) rectangle(samples, x + 2, y + 2, x + 3 + at, y + 6, white, white);
                else if (i < 768) rectangle(samples, x + 2, y + 3 + at, x + 6, y + 6, white, white);
                else rectangle(samples, x + 2, y + 2, x + 6, y + 3 + at, white, white);
            }
            for (int i = 0; i < 2048; i++) {
                float x = (i & 63) * 8, y = 128 + (i >> 6) * 8, at = (i & 511) / 256.0f, side = (i & 1024) ? 1 : -1;
                float slope = (i & 512) ? 3 : 1, cx = x + 3 + at, cy = y + 3.5f;
                add(place(samples, cx - 3 * side / slope, cy - 3, 1, 1, 1, 1));
                add(place(samples, cx + 3 * side / slope, cy + 3, 1, 1, 1, 1));
                add(place(samples, x + 8, side > 0 ? cy - 3 : cy + 3, 1, 1, 1, 1));
            }
        }
        else if (kind == "resolve") {
            // One rectangle inside another, each leaving one more sample column out, so every sample gets its own color
            static const float lefts[4] = { 0, 0.25f, 0.5f, 0.75f };
            for (int i = 0; i < 4096; i++) for (int k = 0; k < 4; k++) {
                float x = (i & 63) * 8, y = (i >> 6) * 8, c[4];
                for (int j = 0; j < 4; j++) c[j] = rnd(256) / 255.0f;
                if (vertexCount + 6 > MAX_VERTICES) { draw(); restart(); }
                rectangle(samples, x + 3 + lefts[k], y + 2, x + 6, y + 6, c, c);
            }
        }
        else {
            int cell = kind == "tiny" ? 8 : 64, across = 512 / cell;
            for (int i = 0; i < across * across; i++) for (int k = 0; k < 3; k++) {
                float px = rnd(cell * 256 + 1) / 256.0f, py = rnd(cell * 256 + 1) / 256.0f, c[4];
                for (int j = 0; j < 4; j++) c[j] = kind == "tiny" ? 1 : rnd(256) / 255.0f;
                add(place(samples, (i % across) * cell + px, (i / across) * cell + py, c[0], c[1], c[2], c[3]));
            }
        }
        draw();
        GX2Invalidate(GX2_INVALIDATE_MODE_COLOR_BUFFER, samples.buffer.surface.image, samples.buffer.surface.imageSize);
        GX2ResolveAAColorBuffer(&samples.buffer, &resolved.buffer.surface, 0, 0);
        GX2CopySurface(&resolved.buffer.surface, 0, 0, &target.buffer.surface, 0, 0);
        GX2SetContextState(state);
        target.save("samples-" + kind);
        restart();
    }
}

static void makeDepth(GX2DepthBuffer &depth, uint32_t width, uint32_t height, GX2AAMode aa = GX2_AA_MODE1X) {
    depth = {};
    depth.surface = describe(width, height, GX2_SURFACE_FORMAT_UNORM_R24_X8,
        GX2SurfaceUse(GX2_SURFACE_USE_DEPTH_BUFFER | GX2_SURFACE_USE_TEXTURE), GX2_TILE_MODE_DEFAULT, aa);
    allocate(depth.surface);
    depth.viewNumSlices = 1;
    depth.depthClear = 1.0f;
    GX2InitDepthBufferRegs(&depth);
}

static void writeDepth() {
    GX2SetDepthStencilControl(TRUE, TRUE, GX2_COMPARE_FUNC_ALWAYS, FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_KEEP,
        GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP, GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_KEEP,
        GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP);
}

static void drawDepth(Target &target, GX2DepthBuffer &depth, uint32_t width, uint32_t height) {
    // Draw what's in a depth buffer's memory, read as a texture with one sample
    GX2Invalidate((GX2InvalidateMode)(GX2_INVALIDATE_MODE_DEPTH_BUFFER | GX2_INVALIDATE_MODE_TEXTURE), depth.surface.image, depth.surface.imageSize);
    waitGpu();
    GX2Texture texture = {};
    texture.surface = depth.surface;
    if (depth.surface.aa) {
        texture.surface = describe(width, height, GX2_SURFACE_FORMAT_UNORM_R24_X8,
            GX2SurfaceUse(GX2_SURFACE_USE_DEPTH_BUFFER | GX2_SURFACE_USE_TEXTURE), GX2_TILE_MODE_DEFAULT);
        GX2CalcSurfaceSizeAndAlignment(&texture.surface);
        texture.surface.image = depth.surface.image;
    }
    texture.viewNumMips = 1; texture.viewNumSlices = 1; texture.compMap = 0x00010203;
    GX2InitTextureRegs(&texture);
    begin(target);
    bind(texelGroup);
    GX2SetPixelTexture(&texture, 0);
    GX2SetPixelSampler(&samplers[2], 0);
    static const float zero[4] = { 0, 0, 0, 0 }, one[4] = { 1, 1, 0, 0 };
    rectangle(target, 0, 0, width, height, zero, one);
    draw();
}

static std::vector<uint32_t> depthWords(Target &target) {
    // The memory's words, from the two channels it's read as
    target.finish();
    uint32_t width = target.buffer.surface.width, height = target.buffer.surface.height;
    std::vector<uint32_t> words(width * height);
    for (uint32_t i = 0; i < words.size(); i++) {
        const uint32_t *got = (uint32_t*)target.buffer.surface.image + (i / width * target.buffer.surface.pitch + i % width) * 4;
        words[i] = uint32_t(bits(__builtin_bswap32(got[0])) * 16777215.0 + 0.5) | uint32_t(bits(__builtin_bswap32(got[1])) * 255.0f + 0.5f) << 24;
    }
    return words;
}

static uint32_t depthAt(const std::vector<uint32_t> &words, uint32_t width, uint32_t x, uint32_t y) {
    // Each 8x8 pixels are 64 bytes of stencil and then 3 bytes of depth a pixel, in the order that interleaves the bits of x and y
    auto spread = [](uint32_t v) { return (v & 1) | (v & 2) << 1 | (v & 4) << 2; };
    auto pack = [](uint32_t v) { return (v & 1) | (v >> 1 & 2) | (v >> 2 & 4); };
    uint32_t first = 64 + (spread(x & 7) | spread(y & 7) << 1) * 3, depth = 0;
    for (uint32_t k = 0; k < 3; k++) {
        uint32_t byte = first + k, pixel = byte / 4;
        depth |= (words[((y & ~7) + pack(pixel >> 1)) * width + (x & ~7) + pack(pixel)] >> (byte % 4 * 8) & 0xFF) << (k * 8);
    }
    return depth;
}

static void checkVertices() {
    // How a vertex's 1/W comes out: a point a pixel wide for every W from 1 to 2, with z so that the depth is 1/W. Saved are how
    // many steps the depth is from 1/W rounded; then the same for many W of other sizes
    static const int SIZE = 1024, PASSES = (1 << 23) / (SIZE * SIZE);
    for (int pass = 0; pass <= PASSES; pass++) {
        bool sizes = pass == PASSES;
        int size = sizes ? 256 : SIZE;
        GX2DepthBuffer depth;
        makeDepth(depth, size, size);
        std::vector<float> ws(sizes ? size * size : 0);
        seed = 0x28000001;
        for (float &w : ws) w = mantissa(int(rnd(32)) - 16);
        auto w = [&](int i) { return sizes ? ws[i] : bits(0x3F800000 | uint32_t(pass * SIZE * SIZE + i)); };
        Target target(size, size, RGBA32F);
        begin(target);
        GX2SetDepthBuffer(&depth);
        GX2ClearDepthStencilEx(&depth, 0.0f, 0, GX2_CLEAR_FLAGS_BOTH);
        GX2SetContextState(state);
        GX2SetViewport(0, 0, size, size, -1.0f, 1.0f); // Depth is z over W
        writeDepth();
        bind(valueGroup);
        for (int i = 0; i < size * size; i++) {
            if (vertexCount == MAX_VERTICES) { draw(GX2_PRIMITIVE_MODE_POINTS); restart(); }
            Corner v = place(target, i % size + 0.5f, i / size + 0.5f, 0, 0, 0, 0, w(i));
            v.position[2] = bits(bits(w(i)) & 0x7F800000);
            add(v);
        }
        draw(GX2_PRIMITIVE_MODE_POINTS);
        restart();
        drawDepth(target, depth, size, size);
        std::vector<uint32_t> words = depthWords(target);
        restart();
        std::vector<int8_t> steps(size * size);
        for (int i = 0; i < size * size; i++) {
            int64_t exact = 1.0f / bits((bits(w(i)) & 0x7FFFFF) | 0x3F800000) * 0x1000000;
            steps[i] = std::min<int64_t>(std::max<int64_t>(depthAt(words, size, i % size, i / size) - exact, -128), 127);
        }
        record("vertex-w-" + (sizes ? "sizes" : std::to_string(pass)), steps.data(), steps.size());
        give(depth.surface.image);
    }

    // The depth of each of a pixel's 4 samples, as it is in memory: check.py puts it in order
    GX2DepthBuffer depth;
    makeDepth(depth, 512, 512, GX2_AA_MODE4X);
    {
        Target colors(512, 512, RGBA8, GX2_AA_MODE4X), target(1024, 1024, RGBA32F);
        begin(colors);
        GX2SetDepthBuffer(&depth);
        GX2ClearDepthStencilEx(&depth, 1.0f, 0x2A, GX2_CLEAR_FLAGS_BOTH);
        GX2SetContextState(state);
        writeDepth();
        seed = 0x17000003;
        bind(valueGroup);
        shapes(colors, "weights");
        draw();
        waitGpu();
        drawDepth(target, depth, 1024, 1024);
        std::vector<uint32_t> words = depthWords(target);
        record("vertex-samples", words.data(), words.size() * 4);
        restart();
    }
    give(depth.surface.image);
}

static void checkDepths() {
    // What ends up in the depth buffer, read back as a texture; last, since the renderer never does that
    static const char *kinds[] = { "depth", "perspective", "weights", "weights-perspective", "weights-lines" };
    for (int n = 0; n < 5; n++) {
        bool half = n == 1;
        GX2DepthBuffer depth;
        makeDepth(depth, 512, 512);
        Target colors(512, 512, RGBA8), target(512, 512, RGBA32F);
        begin(colors);
        GX2SetDepthBuffer(&depth);
        GX2ClearDepthStencilEx(&depth, half ? 0.3f : 1.0f, 0x2A, GX2_CLEAR_FLAGS_BOTH);
        GX2SetContextState(state);
        // The second time as the renderer draws crack marks, with the depths scaled a little
        if (half) GX2SetViewport(0, 0, 512, 512, 0.03125f, 0.96875f);
        writeDepth();
        seed = 0x17000001 + n;
        bind(valueGroup);
        shapes(colors, kinds[n]);
        draw(n == 4 ? GX2_PRIMITIVE_MODE_LINES : GX2_PRIMITIVE_MODE_TRIANGLES);
        waitGpu();
        drawDepth(target, depth, 512, 512);
        // Every channel, since the console gives the stencil in the first one
        target.save("depths-" + std::to_string(n));
        restart();
        give(depth.surface.image);
    }
}

// The GPU's 1 / area starts from a table of 256 lines, by the first 8 bits of the area. This is the result with the lines a
// formula gives, moved by some steps: the triangles below are ones where that would show
static uint32_t overArea(uint64_t area, int up, int steeper) {
    int bits = 64 - __builtin_clzll(area);
    uint64_t m = bits > 32 ? area >> (bits - 32) : area << (32 - bits), x = 256 + ((m >> 23) & 0xFF);
    uint64_t part = ((m >> 14) & 0x1FF) * 2 + ((m & 0x3FFF) != 0 || (bits > 32 && (area << (96 - bits))));
    uint64_t first = (((1 << 27) / x + up) * 256 - ((1 << 25) / (x * (x + 1)) + steeper) * part) >> 9;
    return (first * ((uint64_t(2) << 32) - (first * m >> 17))) >> 18;
}

static void depthRecord(const std::string &name, const std::function<void(Target&)> &add, GX2PrimitiveMode mode, float width, bool samples) {
    // What some shapes leave in the depth buffer: of each pixel, or of its 4 samples as they are in memory
    GX2DepthBuffer depth;
    makeDepth(depth, 512, 512, samples ? GX2_AA_MODE4X : GX2_AA_MODE1X);
    {
        int size = samples ? 1024 : 512;
        Target colors(512, 512, RGBA8, samples ? GX2_AA_MODE4X : GX2_AA_MODE1X), target(size, size, RGBA32F);
        begin(colors);
        GX2SetDepthBuffer(&depth);
        GX2ClearDepthStencilEx(&depth, 1.0f, 0x2A, GX2_CLEAR_FLAGS_BOTH);
        GX2SetContextState(state);
        GX2SetViewport(0, 0, 512, 512, -1.0f, 1.0f); // Depth is z over W, so it can go all the way from 0 to 1
        writeDepth();
        bind(valueGroup);
        GX2SetLineWidth(width);
        add(colors);
        draw(mode);
        restart();
        drawDepth(target, depth, size, size);
        std::vector<uint32_t> words = depthWords(target);
        if (!samples) {
            std::vector<uint32_t> depths(words.size());
            for (int i = 0; i < size * size; i++) depths[i] = depthAt(words, size, i % size, i / size);
            words.swap(depths);
        }
        record(name, words.data(), words.size() * 4);
        restart();
    }
    give(depth.surface.image);
}

static void checkSetup() {
    // What the other groups left open: the table 1 / area starts from, values of either sign, and pixels and samples exactly on
    // a line's edges
    static const int CELL = 36, ACROSS = 512 / CELL, EACH = 48, COUNT = 256 * EACH;
    seed = 0x3D000001;
    for (int first = 0; first < COUNT; first += ACROSS * ACROSS) {
        depthRecord("setup-area-" + std::to_string(first / (ACROSS * ACROSS)), [&](Target &t) {
            for (int i = first; i < std::min(first + ACROSS * ACROSS, COUNT); i++) {
                // A triangle for each of the table's lines in turn, that comes out different if the line is moved: up to two
                // steps each way at its start and in how steep it is
                int line = i & 255, kind = i / 256 * 7 % 24, change = kind + (kind >= 12), side = CELL * 256, x[3], y[3];
                for (int tries = 0; tries < 400; tries++) {
                    x[0] = rnd(768); y[0] = rnd(768); x[1] = side - 1 - rnd(768); y[1] = rnd(768); x[2] = rnd(side);
                    int64_t area = (int64_t(256 + line) << 17) + rnd(1 << 17);
                    y[2] = y[0] + (area + int64_t(y[1] - y[0]) * (x[2] - x[0])) / (x[1] - x[0]);
                    area = int64_t(x[1] - x[0]) * (y[2] - y[0]) - int64_t(y[1] - y[0]) * (x[2] - x[0]);
                    if (y[2] < 0 || y[2] >= side || (area >> 17) != 256 + line) continue;
                    if (overArea(area, 0, 0) != overArea(area, change / 5 - 2, change % 5 - 2)) break;
                }
                int cell = i - first;
                for (int k = 0; k < 3; k++) add(place(t, cell % ACROSS * CELL + x[k] / 256.0f, cell / ACROSS * CELL + y[k] / 256.0f,
                    0, 0, 0, 0, 1, k == i / 256 % 3));
            }
        }, GX2_PRIMITIVE_MODE_TRIANGLES, 1, false);
    }
    for (std::string kind : { "signs", "signs-perspective", "line-ties", "line-ties-wide" }) {
        Target target(512, 512, RGBA32F);
        begin(target);
        clear(target);
        seed = 0x3D000002;
        bind(valueGroup);
        shapes(target, kind.substr(0, 4) == "line" ? "line-ties" : kind);
        if (kind == "line-ties-wide") GX2SetLineWidth(2.0f);
        draw(kind.substr(0, 4) == "line" ? GX2_PRIMITIVE_MODE_LINES : GX2_PRIMITIVE_MODE_TRIANGLES);
        target.save("setup-" + kind);
        restart();
    }
    seed = 0x3D000003;
    depthRecord("setup-line-samples", [](Target &t) { shapes(t, "line-ties"); }, GX2_PRIMITIVE_MODE_LINES, 1, true);
    depthRecord("setup-line-samples-wide", [](Target &t) { shapes(t, "line-ties"); }, GX2_PRIMITIVE_MODE_LINES, 2, true);
    depthRecord("setup-samples", [](Target &t) { shapes(t, "sample-ties"); }, GX2_PRIMITIVE_MODE_TRIANGLES, 1, true);
    // And blending in the ways the renderer doesn't use
    static const BlendKind modes[] = {
        { "sub", GX2_BLEND_MODE_ONE, GX2_BLEND_MODE_ONE, GX2_BLEND_MODE_SRC_ALPHA, GX2_BLEND_MODE_BLEND_FACTOR, GX2_BLEND_COMBINE_MODE_REV_SUB, GX2_BLEND_COMBINE_MODE_SUB },
        { "reverse", GX2_BLEND_MODE_SRC_ALPHA, GX2_BLEND_MODE_INV_SRC_ALPHA, GX2_BLEND_MODE_BLEND_FACTOR, GX2_BLEND_MODE_ONE, GX2_BLEND_COMBINE_MODE_SUB, GX2_BLEND_COMBINE_MODE_REV_SUB },
        { "min", GX2_BLEND_MODE_ONE, GX2_BLEND_MODE_ONE, GX2_BLEND_MODE_ONE, GX2_BLEND_MODE_ONE, GX2_BLEND_COMBINE_MODE_MIN, GX2_BLEND_COMBINE_MODE_MIN } };
    for (auto &mode : modes) blendColors(mode);
}

// ---------------------------------------------------------------------------------------------------------------------
// What the renderer draws

static const int FIRST_SCENES = 19, SECOND_SCENES = 33, SCENES = 47;

// A frame a game gave to the 3D renderer, as the harness's record3d writes it and check.py frames packs it
struct GameFrame {
    static const uint32_t SLOTS = 10; // 4 of textures and then 6 of palettes
    std::vector<uint32_t> words; // Polygons, vertices and registers
    uint8_t *memory; // All the slots, one after another
    bool mapped[SLOTS];

    GameFrame(): memory((uint8_t*)memalign(64, 4 * 0x20000 + 6 * 0x4000)) {}
    ~GameFrame() { free(memory); }
    static uint32_t slotSize(int slot) { return slot < 4 ? 0x20000 : 0x4000; }
    uint8_t *slot(int slot) { return mapped[slot] ? memory + std::min(slot, 4) * 0x20000 + std::max(slot - 4, 0) * 0x4000 : nullptr; }

    bool load(const std::string &path, int scale) {
        FILE *file = fopen((path + "-" + std::to_string(scale) + ".bin").c_str(), "rb");
        if (!file) return false;
        fseek(file, 0, SEEK_END);
        words.resize(ftell(file) / 4);
        fseek(file, 0, SEEK_SET);
        bool good = fread(words.data(), 4, words.size(), file) == words.size() && words[0] == 0x4D334431 && int(words[1]) == scale;
        fclose(file);
        if (!good || !(file = fopen((path + ".mem").c_str(), "rb"))) stop("BAD FRAME " + path);
        for (int i = 0; i < int(SLOTS); i++) {
            uint32_t there = 0;
            good &= fread(&there, 4, 1, file) == 1;
            mapped[i] = there;
            if (there) good &= fread(slot(i), slotSize(i), 1, file) == 1;
        }
        fclose(file);
        if (!good) stop("BAD FRAME " + path);
        return true;
    }

    void give(Core *core) {
        // In place of what the 3D engine made, once the renderer's done with the last frame
        static uint32_t changes = 1 << 24; // Not one the renderer has seen, since its textures outlive the core
        core->gpu3DRenderer.finishHardwareFrame();
        Gpu3D &gpu = core->gpu3D;
        Gpu3DRenderer &r = core->gpu3DRenderer;
        const uint32_t *w = &words[2];
        gpu.polygonCountOut = *w++;
        gpu.vertexCountOut = *w++;
        for (int i = 0; i < gpu.polygonCountOut; i++, w += 6) {
            _Polygon &p = gpu.polygonsOut[i];
            p.textureAddr = w[0]; p.paletteAddr = w[1];
            p.sizeS = w[2] >> 16; p.sizeT = w[2];
            p.vertices = w[3] >> 16; p.size = w[3] >> 8; p.wShift = w[3];
            p.textureFmt = w[4] >> 24; p.mode = w[4] >> 16; p.alpha = w[4] >> 8; p.id = w[4];
            bool *flags[] = { &p.repeatS, &p.repeatT, &p.flipS, &p.flipT, &p.transparent0, &p.wBuffer, &p.crossed, &p.clockwise,
                &p.transNewDepth, &p.depthTestEqual, &p.fog };
            for (int k = 0; k < 11; k++) *flags[k] = (w[5] >> k) & 1;
        }
        for (int i = 0; i < gpu.vertexCountOut; i++, w += 6) {
            Vertex &v = gpu.verticesOut[i];
            v.x = w[0]; v.y = w[1]; v.z = w[2]; v.w = w[3]; v.s = w[4] >> 16; v.t = w[4]; v.color = w[5];
        }
        r.disp3DCnt = *w++ & ~BIT(13);
        r.clearColor = *w++;
        r.clearDepth = *w >> 16; r.clearImageOffset = *w++;
        r.fogColor = *w++;
        r.fogOffset = *w >> 16; r.alphaTestRef = *w++;
        for (int i = 0; i < 8; i++) r.edgeColor[i] = *w++;
        for (int i = 0; i < 32; i++, w++) { r.toonTable[i] = *w >> 16; r.fogTable[i] = *w; }
        for (int i = 0; i < 4; i++) core->memory.tex3D[i] = slot(i);
        for (int i = 0; i < 6; i++) core->memory.pal3D[i] = slot(4 + i);
        core->memory.textureMapChanges = core->memory.paletteMapChanges = ++changes;
        core->gpu.dirty3D = BIT(0);
    }
};

static std::string framesFolder; // Where the frames from games are, if there are any

static void checkScenes(const std::string &rom, int scale, int antiAlias, bool tiled, int first, int last, bool frames = false) {
    // Scenes of the ROM, from first to last, or with frames, the frames from games instead, numbered from first as well
    Settings::load(folder);
    Settings::jit = 0;
    Settings::directBoot = 1;
    Settings::dsiMode = 0;
    Settings::threaded2D = Settings::fast2D = Settings::threaded3D = 0;
    Settings::emulateAudio = 0;
    Settings::fpsLimiter = 0;
    Settings::frameskip = 0;
    Settings::romInRam = 0;
    Settings::wifi = 0;
    Settings::savesFolder = 0;
    Settings::screenFilter = 0;
    Settings::gpuOverlap = 1;
    Settings::hardware3D = 1;
    Settings::gpuAntiAlias = antiAlias;
    Settings::highRes3D = scale - 1;
    std::string prefix = (frames ? "frame-" : "scene-") + std::to_string(scale) + "x-" + (antiAlias ? "ms" : "ds") + (tiled ? "-tiled-" : "-");
    static uint32_t *screen = (uint32_t*)memalign(64, 256 * 192 * 2 * 16 * sizeof(uint32_t));
    Core *core = nullptr;
    try { core = new Core(rom); }
    catch (CoreError error) { stop("CAN'T START THE ROM"); }
    core->gpu.acceptsTiled3D = tiled;
    // The ROM draws nothing for frames from games, which take the place of what it gives the renderer
    core->memory.write<uint32_t>(0, 0x021FFFF4, frames ? SCENES : first - 1);
    int done = first - 1;
    static GameFrame game;
    auto nextFrame = [&] {
        core->gpu3DRenderer.finishHardwareFrame(); // It reads the last one's textures on its own thread
        char name[8];
        snprintf(name, 8, "/%02d", done + 1);
        return game.load(framesFolder + name, scale);
    };
    bool given = false;
    if (frames) {
        if (!nextFrame()) last = 0;
        std::function<void()> scanline = core->tasks[NDS_SCANLINE256];
        core->tasks[NDS_SCANLINE256] = [core, scanline, &given] {
            if (core->gpu.vCount == 263 - 48 && given) game.give(core);
            scanline();
        };
    }
    for (int frame = 0; frame < 2000 && done < last; frame++) {
        do core->runCore(); while (!core->frameEnded.exchange(false));
        uint32_t *hiRes = nullptr;
        int screens = 0;
        if (!core->gpu.getFrame(screen, false, scale > 1 ? &hiRes : nullptr, &screens)) continue;
        // The ROM draws each scene for a few frames; take one once the last of them has been on the screen
        static uint32_t held, shown;
        if (!frame) held = shown = 0;
        uint32_t scene = core->memory.read<uint32_t>(0, 0x021FFFF0);
        if (frames && scene == uint32_t(SCENES + 1)) {
            // The ROM's ready
            given = true;
            scene = done + 1;
        }
        held = scene == shown ? held + 1 : 0;
        shown = scene;
        if (scene == uint32_t(done + 1) && held == (frames || done < FIRST_SCENES ? 3 : 7)) {
            std::string name = prefix + std::to_string(scene);
            record(name, screen, 256 * 192 * 4);
            if (hiRes) {
                uint32_t width = 256 * scale, height = 192 * scale;
                if (core->gpu.lastHiResTiled) onGpu([&] {
                    // The GPU keeps these in its own order, so have it copy them to rows
                    Hold hold;
                    GX2Texture *from = createTiled3DTexture(hiRes, scale);
                    Target rows(width, height, RGBA8);
                    begin(rows);
                    GX2CopySurface(&from->surface, 0, 0, &rows.buffer.surface, 0, 0);
                    GX2SetContextState(state);
                    rows.save(name + "-full");
                    delete from;
                });
                else {
                    // Written by the GPU, so this core can have older contents in its cache
                    DCInvalidateRange(hiRes, width * height * 4);
                    record(name + "-full", hiRes, width * height * 4);
                }
            }
            else if (scale > 1) record(name + "-none", "", 0);
            done++;
            if (frames && !nextFrame()) last = done;
        }
        if (hiRes) core->gpu.freeHiRes3D(hiRes);
    }
    delete core;
    if (done < last) stop("THE SCENES STOPPED AT " + std::to_string(done));
}

// ---------------------------------------------------------------------------------------------------------------------
// The menus and screens: linear filtering, vertices of 2 floats, and all the shaders that aren't the 3D renderer's

#define SCREEN_SHADERS(X) \
    X(screen_affine_packed_alpha_rgba8_wiiu) \
    X(screen_affine_packed_alpha_under_rgba8_wiiu) \
    X(screen_affine_packed_alpha_under_wiiu) \
    X(screen_affine_packed_alpha_wiiu) \
    X(screen_affine_packed_rgba8_wiiu) \
    X(screen_affine_packed_wiiu) \
    X(screen_affine_tiled_alpha_packed_wiiu) \
    X(screen_affine_tiled_alpha_under_packed_wiiu) \
    X(screen_affine_tiled_alpha_under_wiiu) \
    X(screen_affine_tiled_alpha_wiiu) \
    X(screen_affine_tiled_packed_wiiu) \
    X(screen_affine_tiled_wiiu) \
    X(screen_blend_wiiu) \
    X(screen_capture_wiiu) \
    X(screen_gba_wiiu) \
    X(screen_grid_blend_wiiu) \
    X(screen_grid_wiiu) \
    X(screen_mark_wiiu) \
    X(screen_merge_p2t_wiiu) \
    X(screen_merge_t2p_wiiu) \
    X(screen_merge_wiiu) \
    X(screen_packed_alpha_under_wiiu) \
    X(screen_packed_alpha_wiiu) \
    X(screen_packed_wiiu) \
    X(screen_sharp_blend_wiiu) \
    X(screen_sharp_wiiu) \
    X(screen_tiled_alpha_under_wiiu) \
    X(screen_tiled_alpha_wiiu) \
    X(screen_tiled_wiiu) \
    X(screen_top_wiiu) \
    X(screen_wiiu) \
    X(shader_wiiu)
#define X(name) extern "C" const uint8_t name##_gsh[];
SCREEN_SHADERS(X)
#undef X
static const struct { const char *name; const uint8_t *file; } screenShaders[] = {
#define X(name) { #name, name##_gsh },
    SCREEN_SHADERS(X)
#undef X
};

static WHBGfxShaderGroup &screenShader(const char *name) {
    static std::map<std::string, WHBGfxShaderGroup> groups;
    auto found = groups.find(name);
    if (found != groups.end()) return found->second;
    WHBGfxShaderGroup &group = groups[name];
    const uint8_t *file = nullptr;
    for (auto &shader : screenShaders) if (!strcmp(shader.name, name)) file = shader.file;
    if (!file || !WHBGfxLoadGFDShaderGroup(&group, 0, file)) stop("CAN'T LOAD A SHADER");
    // As the app has them
    WHBGfxInitShaderAttribute(&group, "position", 0, 0, GX2_ATTRIB_FORMAT_FLOAT_32_32);
    WHBGfxInitShaderAttribute(&group, "tex_coords", 1, 0, GX2_ATTRIB_FORMAT_FLOAT_32_32);
    WHBGfxInitShaderAttribute(&group, "vtx_color", 2, 0, GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
    if (!WHBGfxInitFetchShader(&group)) stop("CAN'T LOAD A SHADER");
    return group;
}

static void quad(const float *positions, const float *coords, const float *colors) {
    // Draw 4 corners from buffers of their own, which are used again after the GPU's done with all of them
    static const int COUNT = 256;
    static float *buffers[3];
    static int next;
    static const int floats[] = { 2, 2, 4 };
    if (!buffers[0]) for (int i = 0; i < 3; i++) buffers[i] = (float*)memalign(GX2_VERTEX_BUFFER_ALIGNMENT, COUNT * 4 * floats[i] * 4);
    if (next == COUNT) { waitGpu(); next = 0; }
    const float *from[] = { positions, coords, colors };
    for (int i = 0; i < 3; i++) {
        float *to = buffers[i] + next * 4 * floats[i];
        uint32_t size = 4 * floats[i] * sizeof(float);
        memcpy(to, from[i], size);
        DCFlushRange(to, size);
        GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, to, size);
        GX2SetAttribBuffer(i, size, floats[i] * sizeof(float), to);
    }
    GX2DrawEx(GX2_PRIMITIVE_MODE_QUADS, 4, 0, 1);
    next++;
}

static const float ones[16] = { 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1 };
static GX2Sampler linear[3]; // Repeating, mirrored and clamped

static void checkFilter() {
    // What comes out of a texture between texels, unrounded, on textures that have the weights come out and on any
    static const int sizes[][2] = { { 256, 256 }, { 256, 192 }, { 8, 8 }, { 16, 64 }, { 1024, 512 }, { 768, 576 }, { 240, 160 },
        { 854, 480 }, { 1920, 1080 }, { 47, 100 } };
    for (int n = -1; n < int(std::size(sizes)); n++) {
        int w = sizes[std::max(n, 0)][0], h = sizes[std::max(n, 0)][1];
        Image weights(w, h, RGBA8), any(w, h, RGBA8), coordinates(256, 256, RGBA32F);
        seed = 0xE5000002 + n;
        for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
            // The weights of odd texels along each side, of those odd along both, and of those odd along one
            int a = x & 1, b = y & 1;
            weights.word(x, y) = (a * 0xFF000000) | (b * 0xFF0000) | ((a & b) * 0xFF00) | ((a ^ b) * 0xFF);
            any.word(x, y) = rnd();
        }
        for (int y = 0; y < 256; y++) for (int x = 0; x < 256; x++) {
            float *v = coordinates.floats(x, y);
            for (int k = 0; k < 2; k++) {
                float size = k ? h : w;
                if (n < 0) {
                    // From one texel to the next in 65536 steps
                    uint32_t i = y * 256 + x;
                    v[k] = (k ? 5.5f + (i * 40503 & 0xFFFF) / 65536.0f : 3.5f + i / 65536.0f) / size;
                }
                else if (y % 4 == 0) v[k] = rnd(3 << 22) / float(1 << 23) - 0.25f;
                else if (y % 4 == 1) {
                    // Close to a step of 1/256
                    float step = int(rnd((size + 4) * 256)) / 256.0f - 2;
                    float sign = rnd(2) ? 1 : -1;
                    v[k] = (step + sign * mantissa(-9 - int(rnd(12)))) / size;
                }
                else if (y % 4 == 2) v[k] = int(rnd((size + 4) * 512)) / 512.0f / size - 2 / size;
                else v[k] = rnd(1 << 24) / float(1 << 24);
            }
        }
        weights.done(); any.done(); coordinates.done();
        for (int mode = 0; mode < 3; mode++) {
            if (mode < 2 && n) continue; // Others that repeat are in the group repeats
            for (int kind = 0; kind < 2; kind++) {
                Target target(256, 256, RGBA32F);
                begin(target);
                GX2SetPixelTexture(kind ? &any.texture : &weights.texture, 1);
                GX2SetPixelSampler(&linear[mode], 1);
                drawImage(target, coordinates, lookupGroup);
                std::string size = n < 0 ? "steps" : std::to_string(w) + "x" + std::to_string(h);
                target.save("filter-" + size + "-" + std::to_string(mode) + (kind ? "-any" : "-weights"));
                restart();
            }
        }
    }
}

static void checkScreenShaders() {
    // Every shader on random texels, with the kinds of values the app gives them
    static const float corners[] = { -1, 1, 1, 1, 1, -1, -1, -1 }, coords[] = { 0, 0, 1, 0, 1, 1, 0, 1 };
    static const float places[] = { 0, 0, 0, 0, 1, 0, 1, 0, 1, 1, 1, 1, 0, 1, 0, 1 };
    int index = 0;
    for (auto &shader : screenShaders) {
        WHBGfxShaderGroup &group = screenShader(shader.name);
        const GX2PixelShader *ps = group.pixelShader;
        for (int set = 0; set < 4; set++) {
            seed = 0xE6000001 + index * 16 + set;
            std::vector<std::unique_ptr<Image>> images;
            Target target(512, 384, RGBA8);
            begin(target);
            GX2SetFetchShader(&group.fetchShader);
            GX2SetVertexShader(group.vertexShader);
            GX2SetPixelShader(ps);
            for (uint32_t i = 0; i < ps->samplerVarCount; i++) {
                int scale = (i && set) ? set + 1 : 1;
                images.emplace_back(new Image(256 * scale, 192 * scale, RGBA8));
                for (int y = 0; y < 192 * scale; y++) for (int x = 0; x < 256 * scale; x++) images[i]->word(x, y) = rnd();
                images[i]->done();
                GX2SetPixelTexture(&images[i]->texture, ps->samplerVars[i].location);
                GX2SetPixelSampler(set == 3 ? &linear[2] : &samplers[2], ps->samplerVars[i].location);
            }
            for (uint32_t i = 0; i < ps->uniformVarCount; i++) {
                static const float usual[] = { 0, 1, 1 / 8.0f, 1 / 16.0f, 0.5f, 1 / 256.0f, 1 / 192.0f, 256, 192, 2, -1, 0.75f };
                std::vector<float> values(ps->uniformVars[i].count * 4);
                for (float &value : values) {
                    uint32_t pick = rnd(16);
                    value = pick < std::size(usual) ? usual[pick] : rnd(4097) / 4096.0f;
                }
                GX2SetPixelUniformReg(ps->uniformVars[i].offset, values.size(), values.data());
            }
            quad(corners, coords, (set & 1) ? places : ones);
            target.save("shader-" + std::to_string(index) + "-" + std::to_string(set));
        }
        index++;
    }
}

static void checkQuads() {
    // Screens and pieces of the menus where the app draws them, which puts their edges anywhere in a pixel
    static const int displays[][2] = { { 1920, 1080 }, { 1280, 720 }, { 854, 480 }, { 640, 480 } };
    static const char *const shaders[] = { "shader_wiiu", "screen_blend_wiiu", "screen_sharp_wiiu", "screen_sharp_blend_wiiu",
        "screen_grid_wiiu", "screen_grid_blend_wiiu" };
    for (int d = 0; d < 4; d++) {
        float width = displays[d][0], height = displays[d][1];
        seed = 0xE7000001 + d;
        std::unique_ptr<Image> screens[4][2];
        for (int s = 0; s < 4; s++) for (auto &screen : screens[s]) {
            // Shapes a few texels wide, with some noise
            int w = 256 * (s + 1), h = 192 * (s + 1);
            screen.reset(new Image(w, h, RGBA8));
            uint32_t a = rnd(), b = rnd();
            for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
                uint32_t c = ((x * x + y * y * 3) >> (9 + s)) & 1 ? a : b;
                screen->word(x, y) = ((rnd(8) ? c : rnd()) & 0xFFFFFF00) | 0xFF;
            }
            screen->done();
        }
        for (int i = 0; i < 6; i++) {
            Target target(displays[d][0], displays[d][1], RGBA8);
            begin(target);
            clear(target);
            begin(target);
            GX2SetDepthOnlyControl(FALSE, FALSE, GX2_COMPARE_FUNC_NEVER);
            WHBGfxShaderGroup &group = screenShader(shaders[i]);
            GX2SetFetchShader(&group.fetchShader);
            GX2SetVertexShader(group.vertexShader);
            GX2SetPixelShader(group.pixelShader);
            for (int side = 0; side < 2; side++) {
                // Two screens next to each other, of sizes and at places that needn't be whole pixels
                int s = (i + side + d) & 3;
                float w = width * (0.35f + rnd(100) / 800.0f), h = w * 0.75f;
                float x = side * width / 2 + rnd(256) / 16.0f, y = rnd(uint32_t(height - h));
                float x1 = x / (width / 2) - 1, y1 = -(y / (height / 2) - 1);
                float x2 = (x + w) / (width / 2) - 1, y2 = -((y + h) / (height / 2) - 1);
                float positions[] = { x1, y1, x2, y1, x2, y2, x1, y2 };
                static const float turned[2][8] = { { 0, 0, 1, 0, 1, 1, 0, 1 }, { 0, 1, 0, 0, 1, 0, 1, 1 } };
                float tw = 256 * (s + 1), th = 192 * (s + 1);
                if (i > 1) {
                    // As sharpValues() in main_wiiu.cpp works them out
                    float sx = std::max(1.0f, floorf(w / tw + 0.001f)), sy = std::max(1.0f, floorf(h / th + 0.001f));
                    float texels = s + 1, px = w / 256, py = h / 192, gap = std::max(0.6f, std::min(px, py) * 0.2f);
                    float values[] = { tw, th, 1 / tw, 1 / th, 0.5f / sx, 0.5f / sy, 1 - 0.5f / sx, 1 - 0.5f / sy, sx, sy,
                        gap / 2 / px, gap / 2 / py, tw / texels, th / texels, px, py, gap / 2 + 0.5f, -0.4f, std::min(gap, 1.0f), 0 };
                    GX2SetPixelUniformReg(0, i > 3 ? 20 : 12, values);
                }
                for (uint32_t k = 0; k < group.pixelShader->samplerVarCount; k++) {
                    GX2SetPixelTexture(&screens[s][k & 1]->texture, group.pixelShader->samplerVars[k].location);
                    GX2SetPixelSampler(&linear[2], group.pixelShader->samplerVars[k].location);
                }
                quad(positions, turned[i & side], ones);
            }
            target.save("quads-" + std::to_string(displays[d][0]) + "-" + std::to_string(i));
        }

        // Letters, corners and boxes over each other
        Image piece(128, 64, RGBA8);
        for (int y = 0; y < 64; y++) for (int x = 0; x < 128; x++) {
            int r = (x - 32) * (x - 32) + (y - 32) * (y - 32);
            uint32_t alpha = x < 64 ? std::min(std::max(1024 - r, 0), 255) : rnd(3) ? 0 : rnd(256);
            piece.word(x, y) = 0xFFFFFF00 | alpha;
        }
        piece.done();
        Target target(displays[d][0], displays[d][1], RGBA8);
        begin(target);
        clear(target, 0.18f);
        begin(target);
        GX2SetDepthOnlyControl(FALSE, FALSE, GX2_COMPARE_FUNC_NEVER);
        GX2SetAlphaTest(TRUE, GX2_COMPARE_FUNC_GREATER, 0.0f);
        GX2SetColorControl(GX2_LOGIC_OP_COPY, 1, FALSE, TRUE);
        GX2SetBlendControl(GX2_RENDER_TARGET_0, GX2_BLEND_MODE_SRC_ALPHA, GX2_BLEND_MODE_INV_SRC_ALPHA, GX2_BLEND_COMBINE_MODE_ADD,
            TRUE, GX2_BLEND_MODE_ONE, GX2_BLEND_MODE_ZERO, GX2_BLEND_COMBINE_MODE_ADD);
        WHBGfxShaderGroup &group = screenShader("shader_wiiu");
        GX2SetFetchShader(&group.fetchShader);
        GX2SetVertexShader(group.vertexShader);
        GX2SetPixelShader(group.pixelShader);
        GX2SetPixelTexture(&piece.texture, group.pixelShader->samplerVars[0].location);
        GX2SetPixelSampler(&linear[2], group.pixelShader->samplerVars[0].location);
        for (int i = 0; i < 200; i++) {
            float w = 8 + rnd(2000) / 16.0f, h = 8 + rnd(1000) / 16.0f;
            float x = rnd(uint32_t(width)) + rnd(16) / 16.0f - 20, y = rnd(uint32_t(height)) + rnd(16) / 16.0f - 20;
            float x1 = x / (width / 2) - 1, y1 = -(y / (height / 2) - 1);
            float x2 = (x + w) / (width / 2) - 1, y2 = -((y + h) / (height / 2) - 1);
            float s1 = rnd(100) / 128.0f, t1 = rnd(40) / 64.0f, s2 = s1 + rnd(28) / 128.0f, t2 = t1 + rnd(24) / 64.0f;
            float positions[] = { x1, y1, x2, y1, x2, y2, x1, y2 }, coords[] = { s1, t1, s2, t1, s2, t2, s1, t2 };
            float color[4], colors[16];
            for (float &c : color) c = rnd(256) / 255.0f;
            for (int k = 0; k < 16; k++) colors[k] = color[k & 3];
            quad(positions, coords, colors);
        }
        target.save("quads-" + std::to_string(displays[d][0]) + "-menu");
    }
}

static void checkScreens() {
    static const GX2TexClampMode modes[] = { GX2_TEX_CLAMP_MODE_WRAP, GX2_TEX_CLAMP_MODE_MIRROR, GX2_TEX_CLAMP_MODE_CLAMP };
    for (int i = 0; i < 3; i++) GX2InitSampler(&linear[i], modes[i], GX2_TEX_XY_FILTER_MODE_LINEAR);
    checkFilter();
    checkScreenShaders();
    checkQuads();
}

static bool replayScreen(const std::string &number) {
    // A screen of the app, from what LATTE_RECORD saved of it: every draw the interface made for it, on the pictures it had
    FILE *file = fopen((framesFolder + "/app-" + number + ".bin").c_str(), "rb");
    if (!file) return false;
    auto load = [](FILE *file) {
        std::vector<uint32_t> words;
        fseek(file, 0, SEEK_END);
        words.resize(ftell(file) / 4);
        fseek(file, 0, SEEK_SET);
        if (fread(words.data(), 4, words.size(), file) != words.size()) stop("BAD SCREEN");
        fclose(file);
        return words;
    };
    std::vector<uint32_t> words = load(file);
    const uint32_t *w = words.data();
    if (words.size() < 5 || w[0] != 0x4D534352) stop("BAD SCREEN " + number);
    uint32_t surfaceCount = w[1], draws = w[2], shown[2] = { w[3], w[4] };
    w += 5;

    struct Surface { std::unique_ptr<Image> image; std::unique_ptr<Target> target; GX2Texture texture = {}; };
    std::vector<Surface> surfaces(surfaceCount);
    GX2SetContextState(state);
    for (Surface &s : surfaces) {
        uint32_t width = w[0], height = w[1], isTarget = w[4];
        char name[32];
        snprintf(name, sizeof(name), "/%08x%08x.img", unsigned(w[2]), unsigned(w[3]));
        w += 5;
        if (!(file = fopen((framesFolder + name).c_str(), "rb"))) stop("NO PICTURE" + std::string(name));
        std::vector<uint32_t> packed = load(file);
        s.image.reset(new Image(width, height, RGBA8));
        std::vector<uint32_t> pixels;
        pixels.reserve(width * height);
        for (size_t i = 0; i < packed.size();) {
            uint32_t kind = packed[i] >> 30, count = packed[i] & 0x3FFFFFFF;
            i++;
            if (pixels.size() + count > width * height || (kind == 2 && pixels.size() < width)) stop("BAD PICTURE" + std::string(name));
            if (kind == 1) pixels.insert(pixels.end(), count, packed[i++]);
            else if (kind == 2) for (uint32_t k = 0; k < count; k++) pixels.push_back(pixels[pixels.size() - width]);
            else for (uint32_t k = 0; k < count; k++) pixels.push_back(packed[i++]);
        }
        if (pixels.size() != width * height) stop("BAD PICTURE" + std::string(name));
        for (uint32_t y = 0; y < height; y++) memcpy(&s.image->word(0, y), &pixels[y * width], width * 4);
        s.image->done();
        if (!isTarget) continue;
        // Tiled as the app's, with what it had before
        s.target.reset(new Target(width, height, RGBA8, GX2_AA_MODE1X, true));
        GX2CopySurface(&s.image->texture.surface, 0, 0, &s.target->buffer.surface, 0, 0);
        GX2SetContextState(state);
        s.texture.surface = s.target->buffer.surface;
        s.texture.surface.use = GX2_SURFACE_USE_TEXTURE;
        s.texture.viewNumMips = 1; s.texture.viewNumSlices = 1; s.texture.compMap = 0x00010203;
        GX2InitTextureRegs(&s.texture);
    }

    std::map<uint32_t, WHBGfxShaderGroup*> groups; // By a hash of the pixel shader's code
    for (auto &shader : screenShaders) {
        WHBGfxShaderGroup &group = screenShader(shader.name);
        const GX2PixelShader *ps = group.pixelShader;
        groups[hashBlock((const uint8_t*)(ps->program ? ps->program : ps->gx2rBuffer.buffer), ps->size)] = &group;
    }

    std::vector<float*> buffers;
    for (uint32_t d = 0; d < draws; d++) {
        auto found = groups.find(*w++);
        if (found == groups.end()) stop("UNKNOWN SHADER IN SCREEN " + number);
        WHBGfxShaderGroup &group = *found->second;
        Target &target = *surfaces[*w++].target;
        begin(target);
        GX2SetFetchShader(&group.fetchShader);
        GX2SetVertexShader(group.vertexShader);
        GX2SetPixelShader(group.pixelShader);
        for (int i = 0; i < 16; i++, w += 5) {
            if (w[0] == ~0u) continue;
            Surface &from = surfaces[w[0]];
            if (from.target) GX2Invalidate(GX2InvalidateMode(GX2_INVALIDATE_MODE_COLOR_BUFFER | GX2_INVALIDATE_MODE_TEXTURE),
                from.texture.surface.image, from.texture.surface.imageSize);
            GX2Texture texture = from.target ? from.texture : from.image->texture;
            texture.compMap = w[1];
            GX2InitTextureRegs(&texture);
            GX2SetPixelTexture(&texture, i);
            GX2Sampler sampler;
            GX2InitSampler(&sampler, GX2TexClampMode(w[2]), GX2TexXYFilterMode(w[4]));
            GX2InitSamplerClamping(&sampler, GX2TexClampMode(w[2]), GX2TexClampMode(w[3]), GX2_TEX_CLAMP_MODE_CLAMP);
            GX2SetPixelSampler(&sampler, i);
        }
        for (uint32_t i = 0; i < group.pixelShader->uniformVarCount; i++) {
            const GX2UniformVar &var = group.pixelShader->uniformVars[i];
            if (var.offset + var.count * 4 > 32 * 4) stop("TOO MANY VALUES IN SCREEN " + number);
            GX2SetPixelUniformReg(var.offset, var.count * 4, w + var.offset);
        }
        w += 32 * 4;
        const float *view = (const float*)w;
        GX2SetViewport(view[0], view[1], view[2], view[3], view[4], view[5]);
        w += 6;
        uint32_t right = std::min(w[2], target.buffer.surface.width), bottom = std::min(w[3], target.buffer.surface.height);
        GX2SetScissor(w[0], w[1], right - w[0], bottom - w[1]);
        w += 4;
        GX2SetDepthOnlyControl(FALSE, FALSE, GX2_COMPARE_FUNC_NEVER);
        GX2SetAlphaTest(w[0], GX2CompareFunction(w[1]), bits(w[2]));
        GX2SetColorControl(GX2_LOGIC_OP_COPY, w[3], FALSE, TRUE);
        GX2SetBlendControl(GX2_RENDER_TARGET_0, GX2BlendMode(w[4]), GX2BlendMode(w[5]), GX2BlendCombineMode(w[6]), w[7],
            GX2BlendMode(w[8]), GX2BlendMode(w[9]), GX2BlendCombineMode(w[10]));
        GX2ChannelMask none = GX2ChannelMask(0);
        GX2SetTargetChannelMasks(GX2ChannelMask(w[11]), none, none, none, none, none, none, none);
        uint32_t mode = w[12], count = w[13];
        w += 14;
        // Each vertex has 2 floats for its place, 2 for the texture and 4 for the color, which the app has in 3 buffers
        static const int sizes[] = { 2, 2, 4 };
        for (int i = 0, offset = 0; i < 3; offset += sizes[i++]) {
            uint32_t size = count * sizes[i] * sizeof(float);
            float *buffer = (float*)memalign(GX2_VERTEX_BUFFER_ALIGNMENT, size);
            if (!buffer) stop("OUT OF MEMORY");
            buffers.push_back(buffer);
            for (uint32_t v = 0; v < count; v++) memcpy(buffer + v * sizes[i], w + v * 8 + offset, sizes[i] * sizeof(float));
            DCFlushRange(buffer, size);
            GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, buffer, size);
            GX2SetAttribBuffer(i, size, sizes[i] * sizeof(float), buffer);
        }
        w += count * 8;
        GX2DrawEx(GX2PrimitiveMode(mode), count, 0, 1);
    }
    if (w != words.data() + words.size()) stop("BAD SCREEN " + number);

    // Everything it drew to: what the TV and GamePad show, and the screens put together for them
    for (uint32_t i = 0; i < surfaceCount; i++) {
        if (!surfaces[i].target) continue;
        GX2Surface &from = surfaces[i].target->buffer.surface;
        GX2Invalidate(GX2_INVALIDATE_MODE_COLOR_BUFFER, from.image, from.imageSize);
        Target rows(from.width, from.height, RGBA8);
        begin(rows);
        GX2CopySurface(&from, 0, 0, &rows.buffer.surface, 0, 0);
        GX2SetContextState(state);
        rows.save("app-" + number + (i == shown[0] ? "-tv" : i == shown[1] ? "-pad" : "-" + std::to_string(i)));
    }
    waitGpu();
    for (float *buffer : buffers) free(buffer);
    return true;
}

// ---------------------------------------------------------------------------------------------------------------------
// The app

// ---------------------------------------------------------------------------------------------------------------------
// GX2 functions that Maelle doesn't use: what they pack in registers and take back out, what they answer, and what they draw

struct Words {
    std::vector<uint32_t> list;
    template <typename T> void add(T value) { if constexpr (std::is_same_v<T, float>) list.push_back(bits(value)); else list.push_back(uint32_t(value)); }
    template <typename... T> void all(T... values) { (add(values), ...); }
    template <typename T> void reg(const T &value) {
        list.resize(list.size() + sizeof(T) / 4);
        memcpy(&list[list.size() - sizeof(T) / 4], &value, sizeof(T) / 4 * 4);
    }
    void save(const std::string &name) { record(name, list.data(), list.size() * 4); }
};

static GX2ContextState *spare; // For state that nothing's drawn with
static std::map<std::string, Words> packed;

static float anyFloat() { return (rnd(2) ? -1 : 1) * mantissa(int(rnd(24)) - 16); }
static float anySize() { return rnd(4) ? mantissa(int(rnd(17)) - 4) : rnd(256) / 8.0f; } // Up to 8192, past what fits

// Sets all there is to random values. What the registers are packed to and unpacked as goes in packed, if it's asked for; they're
// set with the function that takes the values, or else the one that takes the registers
static void anyState(bool direct, bool keep) {
    auto on = [] { return BOOL(rnd(2)); };
    auto compare = [] { return GX2CompareFunction(rnd(8)); };
    auto stencil = [] { return GX2StencilFunction(rnd(8)); };
    auto factor = [] { return GX2BlendMode(rnd(21)); };
    auto combine = [] { return GX2BlendCombineMode(rnd(5)); };
    auto byte = [] { return uint8_t(rnd(256)); };
    {
        GX2AlphaTestReg reg = {};
        BOOL a = on(); GX2CompareFunction b = compare(); float c = anyFloat();
        GX2InitAlphaTestReg(&reg, a, b, c);
        if (direct) GX2SetAlphaTest(a, b, c); else GX2SetAlphaTestReg(&reg);
        GX2GetAlphaTestReg(&reg, &a, &b, &c);
        if (keep) { packed["alpha-test"].reg(reg); packed["alpha-test"].all(a, b, c); }
    }
    {
        GX2BlendConstantColorReg reg = {};
        float c[4];
        for (float &v : c) v = anyFloat();
        GX2InitBlendConstantColorReg(&reg, c[0], c[1], c[2], c[3]);
        if (direct) GX2SetBlendConstantColor(c[0], c[1], c[2], c[3]); else GX2SetBlendConstantColorReg(&reg);
        GX2GetBlendConstantColorReg(&reg, &c[0], &c[1], &c[2], &c[3]);
        if (keep) { packed["blend-color"].reg(reg); packed["blend-color"].all(c[0], c[1], c[2], c[3]); }
    }
    for (int i = 0; i < 8; i++) {
        GX2BlendControlReg reg = {};
        GX2RenderTarget t = GX2RenderTarget(i);
        GX2BlendMode a = factor(), b = factor(), d = factor(), e = factor();
        GX2BlendCombineMode c = combine(), f = combine();
        BOOL separate = on();
        GX2InitBlendControlReg(&reg, t, a, b, c, separate, d, e, f);
        if (direct) GX2SetBlendControl(t, a, b, c, separate, d, e, f); else GX2SetBlendControlReg(&reg);
        GX2GetBlendControlReg(&reg, &t, &a, &b, &c, &separate, &d, &e, &f);
        if (keep) { packed["blend-control"].reg(reg); packed["blend-control"].all(t, a, b, c, separate, d, e, f); }
    }
    {
        static const GX2LogicOp ops[] = { GX2_LOGIC_OP_CLEAR, GX2_LOGIC_OP_XOR, GX2_LOGIC_OP_COPY, GX2_LOGIC_OP_OR, GX2_LOGIC_OP_SET };
        GX2ColorControlReg reg = {};
        GX2LogicOp op = ops[rnd(5)];
        uint8_t blend = rnd(3) ? byte() : rnd(2) * 255;
        BOOL multi = on(), write = on();
        GX2InitColorControlReg(&reg, op, blend, multi, write);
        if (direct) GX2SetColorControl(op, blend, multi, write); else GX2SetColorControlReg(&reg);
        GX2GetColorControlReg(&reg, &op, &blend, &multi, &write);
        if (keep) { packed["color-control"].reg(reg); packed["color-control"].all(op, blend, multi, write); }
    }
    {
        GX2DepthStencilControlReg reg = {};
        BOOL b[4] = { on(), on(), on(), on() };
        GX2CompareFunction f[3] = { compare(), compare(), compare() };
        GX2StencilFunction s[6] = { stencil(), stencil(), stencil(), stencil(), stencil(), stencil() };
        GX2InitDepthStencilControlReg(&reg, b[0], b[1], f[0], b[2], b[3], f[1], s[0], s[1], s[2], f[2], s[3], s[4], s[5]);
        if (!direct) GX2SetDepthStencilControlReg(&reg);
        else if (!rnd(4)) GX2SetDepthOnlyControl(b[0], b[1], f[0]);
        else GX2SetDepthStencilControl(b[0], b[1], f[0], b[2], b[3], f[1], s[0], s[1], s[2], f[2], s[3], s[4], s[5]);
        GX2GetDepthStencilControlReg(&reg, &b[0], &b[1], &f[0], &b[2], &b[3], &f[1], &s[0], &s[1], &s[2], &f[2], &s[3], &s[4], &s[5]);
        if (keep) {
            packed["depth-stencil"].reg(reg);
            packed["depth-stencil"].all(b[0], b[1], f[0], b[2], b[3], f[1], s[0], s[1], s[2], f[2], s[3], s[4], s[5]);
        }
    }
    {
        GX2StencilMaskReg reg = {};
        uint8_t m[6];
        for (uint8_t &v : m) v = byte();
        GX2InitStencilMaskReg(&reg, m[0], m[1], m[2], m[3], m[4], m[5]);
        if (direct) GX2SetStencilMask(m[0], m[1], m[2], m[3], m[4], m[5]); else GX2SetStencilMaskReg(&reg);
        GX2GetStencilMaskReg(&reg, &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]);
        if (keep) { packed["stencil-mask"].reg(reg); packed["stencil-mask"].all(m[0], m[1], m[2], m[3], m[4], m[5]); }
    }
    {
        GX2LineWidthReg reg = {};
        float width = anySize();
        GX2InitLineWidthReg(&reg, width);
        if (direct) GX2SetLineWidth(width); else GX2SetLineWidthReg(&reg);
        GX2GetLineWidthReg(&reg, &width);
        if (keep) { packed["line-width"].reg(reg); packed["line-width"].add(width); }
    }
    {
        GX2PointSizeReg reg = {};
        float width = anySize(), height = anySize();
        GX2InitPointSizeReg(&reg, width, height);
        if (direct) GX2SetPointSize(width, height); else GX2SetPointSizeReg(&reg);
        GX2GetPointSizeReg(&reg, &width, &height);
        if (keep) { packed["point-size"].reg(reg); packed["point-size"].all(width, height); }
    }
    {
        GX2ScissorReg reg = {};
        uint32_t limit = rnd(4) ? 2000 : 8192, x = rnd(limit), y = rnd(limit), width = rnd(limit) + 1, height = rnd(limit) + 1;
        GX2InitScissorReg(&reg, x, y, width, height);
        if (direct) GX2SetScissor(x, y, width, height); else GX2SetScissorReg(&reg);
        GX2GetScissorReg(&reg, &x, &y, &width, &height);
        if (keep) { packed["scissor"].reg(reg); packed["scissor"].all(x, y, width, height); }
    }
    {
        GX2TargetChannelMaskReg reg = {};
        GX2ChannelMask m[8];
        for (GX2ChannelMask &v : m) v = GX2ChannelMask(rnd(16));
        GX2InitTargetChannelMasksReg(&reg, m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7]);
        if (direct) GX2SetTargetChannelMasks(m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7]); else GX2SetTargetChannelMasksReg(&reg);
        GX2GetTargetChannelMasksReg(&reg, &m[0], &m[1], &m[2], &m[3], &m[4], &m[5], &m[6], &m[7]);
        if (keep) { packed["channel-masks"].reg(reg); packed["channel-masks"].all(m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7]); }
    }
    {
        // Half of them whole pixels as views usually are, the rest anything
        GX2ViewportReg reg = {};
        bool whole = rnd(2);
        float x = whole ? rnd(1024) : rnd(1 << 20) / 1024.0f - 256, y = whole ? rnd(1024) : rnd(1 << 20) / 1024.0f - 256;
        float width = whole ? rnd(2048) + 1 : mantissa(int(rnd(11))), height = whole ? rnd(2048) + 1 : mantissa(int(rnd(11)));
        float nearZ = whole ? rnd(2) : rnd(65537) / 65536.0f, farZ = whole ? 1 - nearZ : mantissa(-1 - int(rnd(4)));
        if (keep) packed["viewport"].all(x, y, width, height, nearZ, farZ);
        GX2InitViewportReg(&reg, x, y, width, height, nearZ, farZ);
        if (direct) GX2SetViewport(x, y, width, height, nearZ, farZ); else GX2SetViewportReg(&reg);
        GX2GetViewportReg(&reg, &x, &y, &width, &height, &nearZ, &farZ);
        if (keep) { packed["viewport"].reg(reg); packed["viewport"].all(x, y, width, height, nearZ, farZ); }
    }
    GX2FrontFace front = GX2FrontFace(rnd(2));
    BOOL cull[2] = { on(), on() }, clip[3] = { on(), on(), on() };
    GX2SetCullOnlyControl(front, cull[0], cull[1]);
    GX2SetRasterizerClipControlHalfZ(clip[0], clip[1], clip[2]);
    GX2SetPrimitiveRestartIndex(rnd());
}

static void addShadow(Words &words) {
    // The registers as the GPU left them in the context's memory, which is little-endian
    static const uint16_t from[][2] = { { 0x00A, 2 }, { 0x08E, 1 }, { 0x090, 2 }, { 0x0B4, 2 }, { 0x103, 6 }, { 0x10C, 9 }, { 0x1E0, 8 }, { 0x200, 1 },
        { 0x202, 1 }, { 0x204, 2 }, { 0x280, 1 }, { 0x282, 1 }, { 0x303, 4 } };
    waitGpu();
    DCInvalidateRange(&spare->shadowState, sizeof(spare->shadowState));
    for (const auto &some : from) for (uint32_t i = 0; i < some[1]; i++) words.add(__builtin_bswap32(spare->shadowState.context[some[0] + i]));
}

static void checkRegisters() {
    seed = 0xCA110001;
    spare = (GX2ContextState*)memalign(GX2_CONTEXT_STATE_ALIGNMENT, sizeof(GX2ContextState));
    GX2SetupContextStateEx(spare, TRUE);
    Words set, defaults;
    addShadow(defaults);
    GX2SetContextState(spare);
    for (int i = 0; i < 512; i++) {
        anyState(i & 1, true);
        if (i < 64) addShadow(set);
    }
    for (auto &some : packed) some.second.save("calls-reg-" + some.first);
    set.save("calls-registers");
    // A context only changes while it's the one that's set. Showing the progress sets another one. That it did so here when the
    // console gave its results for this is a GUESS. Now it's always done, which gives the same, but no console has run it like this
    GX2SetContextState(state);
    GX2SetDefaultState();
    addShadow(defaults);
    GX2SetPointSize(3, 5);
    addShadow(defaults);
    GX2SetContextState(spare);
    addShadow(defaults);
    GX2SetPointSize(7, 9);
    addShadow(defaults);
    defaults.save("calls-defaults");
    // Everything the state has then, to look things up in later; the simulator only has the ones above
    record("calls-info-context", spare->shadowState.context, sizeof(spare->shadowState.context));
    // The values that clears leave
    Words clears;
    GX2DepthBuffer depth;
    makeDepth(depth, 64, 64);
    for (int i = 0; i < 32; i++) {
        float z = rnd(4097) / 4096.0f;
        uint8_t stencil = rnd(256);
        if (i % 3 == 0) GX2SetClearDepth(&depth, z);
        else if (i % 3 == 1) GX2SetClearStencil(&depth, stencil);
        else GX2SetClearDepthStencil(&depth, z, stencil);
        clears.all(depth.depthClear, depth.stencilClear);
        waitGpu();
        DCInvalidateRange(&spare->shadowState, sizeof(spare->shadowState));
        clears.all(__builtin_bswap32(spare->shadowState.context[0x00A]), __builtin_bswap32(spare->shadowState.context[0x00B]));
    }
    clears.save("calls-clear-values");
    give(depth.surface.image);
    GX2SetContextState(state);
}

static uint32_t eventsTold;
static bool eventsRight = true;
static void onEvent(GX2EventType type, void *data) {
    eventsTold++;
    eventsRight &= type == GX2_EVENT_TYPE_VSYNC && data == &eventsTold;
}

static void checkAnswers() {
    seed = 0xCA110002;
    Words shaders, memory, system;
    for (int i = 0; i < 64; i++) {
        GX2VertexShader vs = {}; GX2PixelShader ps = {}; GX2GeometryShader gs = {};
        for (uint32_t k = 0; k < sizeof(vs.regs) / 4; k++) ((uint32_t*)&vs.regs)[k] = rnd();
        for (uint32_t k = 0; k < sizeof(ps.regs) / 4; k++) ((uint32_t*)&ps.regs)[k] = rnd();
        for (uint32_t k = 0; k < sizeof(gs.regs) / 4; k++) ((uint32_t*)&gs.regs)[k] = rnd();
        shaders.all(GX2GetVertexShaderGPRs(&vs), GX2GetVertexShaderStackEntries(&vs), GX2GetPixelShaderGPRs(&ps),
            GX2GetPixelShaderStackEntries(&ps), GX2GetGeometryShaderGPRs(&gs), GX2GetGeometryShaderStackEntries(&gs));
    }
    shaders.save("calls-shaders");

    // GX2R's flags for what things are used for are the lowest 11, then come 6 for who does
    for (int i = 0; i < 64; i++) {
        GX2RBuffer buffer = { GX2RResourceFlags(i < 12 ? (1 << i) >> 1 : rnd(1 << 11)), rnd(64) + 1, rnd(5000) + 1, nullptr };
        memory.all(buffer.flags, GX2RGetBufferAlignment(buffer.flags), GX2RGetBufferAllocationSize(&buffer), GX2RBufferExists(&buffer));
        memory.all(GX2RIsUserMemory(GX2RResourceFlags(buffer.flags | (i & 1 ? GX2R_RESOURCE_GX2R_ALLOCATED : 0))));
    }
    const GX2RResourceFlags used = GX2R_RESOURCE_USAGE_CPU_WRITE | GX2R_RESOURCE_USAGE_GPU_READ;
    uint8_t *block = (uint8_t*)take(0x10000, 0x100);
    memset(block, 0, 0x10000);
    for (bool extra : { false, true }) {
        GX2RBuffer buffer = { used | (extra ? GX2R_RESOURCE_BIND_INDEX_BUFFER : GX2R_RESOURCE_BIND_VERTEX_BUFFER), 16, 256, nullptr };
        memory.add(GX2RCreateBufferUserMemory(&buffer, block, 4096));
        memory.all(buffer.flags, buffer.elemSize, buffer.elemCount, buffer.buffer == block, GX2RBufferExists(&buffer));
        memory.add(GX2RLockBufferEx(&buffer, GX2R_RESOURCE_BIND_NONE) == block);
        memory.add(buffer.flags);
        GX2RUnlockBufferEx(&buffer, GX2R_RESOURCE_BIND_NONE);
        GX2RInvalidateBuffer(&buffer, used);
        GX2RInvalidateMemory(used | GX2R_RESOURCE_BIND_VERTEX_BUFFER, block, 4096);
        memory.add(buffer.flags);
        GX2RDestroyBufferEx(&buffer, GX2R_RESOURCE_BIND_NONE);
        memory.all(buffer.flags, buffer.buffer == nullptr);
        GX2Surface surface = describe(100, 60, RGBA8, GX2_SURFACE_USE_NONE, extra ? GX2_TILE_MODE_LINEAR_ALIGNED : GX2_TILE_MODE_DEFAULT);
        memory.add(GX2RCreateSurfaceUserMemory(&surface, block, extra ? block + 0x8000 : nullptr, used | GX2R_RESOURCE_BIND_TEXTURE));
        // The simulator keeps every surface as rows, so how big a tiled one is differs
        if (extra) memory.all(surface.imageSize, surface.tileMode, surface.swizzle, surface.alignment);
        memory.all(surface.resourceFlags, surface.mipmapSize, surface.pitch, surface.image == block, surface.mipmaps == (extra ? block + 0x8000 : nullptr));
        GX2RDestroySurfaceEx(&surface, GX2R_RESOURCE_BIND_NONE);
        memory.all(surface.resourceFlags, surface.image == nullptr, surface.mipmaps == nullptr);
    }
    give(block);
    memory.save("calls-gx2r");

    uint32_t interval = GX2GetSwapInterval();
    system.add(interval);
    GX2SetSwapInterval(2);
    system.add(GX2GetSwapInterval());
    GX2SetSwapInterval(interval);
    system.all(GX2TempGetGPUVersion(), GX2GetMainCoreId() == int(OSGetCoreId()));
    for (int i = 0; i < 5; i++) {
        GX2EventCallbackFunction func = onEvent;
        void *data = &system;
        GX2GetEventCallback(GX2EventType(i), &func, &data);
        system.all(func == nullptr, data == nullptr);
    }
    GX2EventCallbackFunction func = nullptr;
    void *data = nullptr;
    GX2SetEventCallback(GX2_EVENT_TYPE_VSYNC, onEvent, &eventsTold);
    GX2GetEventCallback(GX2_EVENT_TYPE_VSYNC, &func, &data);
    for (int i = 0; i < 10; i++) GX2WaitForVsync();
    GX2SetEventCallback(GX2_EVENT_TYPE_VSYNC, nullptr, nullptr);
    system.all(func == onEvent, data == &eventsTold, eventsTold >= 5, eventsRight);
    system.save("calls-system");

    Words gammas;
    for (GX2ScanTarget screen : { GX2_SCAN_TARGET_TV, GX2_SCAN_TARGET_DRC }) {
        float gamma = 0;
        gammas.all(GX2GetLastFrameGamma(screen, &gamma), gamma);
    }
    gammas.save("calls-gammas");

    // Last, since a wait that doesn't end would stop the GPU: a semaphore's count after some signals and waits
    Words counts;
    static uint64_t *semaphore = (uint64_t*)memalign(0x100, 0x100);
    for (int i = 0; i < 8; i++) {
        *semaphore = 0;
        DCFlushRange(semaphore, 0x100);
        int signals = rnd(200) + 57, waits = rnd(57);
        for (int k = 0; k < signals; k++) GX2SetSemaphore(semaphore, GX2_SEMAPHORE_ACTION_SIGNAL);
        for (int k = 0; k < waits; k++) GX2SetSemaphore(semaphore, GX2_SEMAPHORE_ACTION_WAIT);
        waitGpu();
        DCInvalidateRange(semaphore, 0x100);
        counts.all(*semaphore >> 32, *semaphore);
    }
    counts.save("calls-semaphores");
}

static uint8_t *indexMemory;
static uint32_t indexUsed;
enum IndexedBy { PLAIN, IMMEDIATE, BASE_INSTANCE, GX2R };
static void drawIndexed(GX2PrimitiveMode mode, const std::vector<uint32_t> &index, GX2IndexType type, uint32_t first = 0, IndexedBy by = PLAIN, uint32_t instances = 1) {
    // Draw vertices that were added, by these numbers of theirs from first on; restart() doesn't free the indices
    static const uint32_t SIZE = 0x100000;
    const bool wide = type & 1, little = type < 2;
    if (!indexMemory) indexMemory = (uint8_t*)memalign(GX2_INDEX_BUFFER_ALIGNMENT, SIZE);
    indexUsed = (indexUsed + 0x1F) & ~0x1F;
    uint32_t size = index.size() * (wide ? 4 : 2);
    if (indexUsed + size > SIZE) stop("TOO MANY INDICES");
    uint8_t *to = indexMemory + indexUsed;
    indexUsed += size;
    for (size_t i = 0; i < index.size(); i++) {
        if (wide) ((uint32_t*)to)[i] = little ? __builtin_bswap32(index[i]) : index[i];
        else ((uint16_t*)to)[i] = little ? __builtin_bswap16(index[i]) : index[i];
    }
    DCFlushRange(to, size);
    DCFlushRange(vertices, MAX_VERTICES * sizeof(Corner));
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, vertices, MAX_VERTICES * sizeof(Corner));
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, to, size);
    GX2SetAttribBuffer(0, MAX_VERTICES * sizeof(Corner), sizeof(Corner), vertices);
    if (by == PLAIN) GX2DrawIndexedEx(mode, index.size(), type, to, first, instances);
    else if (by == IMMEDIATE) GX2DrawIndexedImmediateEx(mode, index.size(), type, to, first, 1);
    else if (by == BASE_INSTANCE) GX2DrawIndexedEx2(mode, index.size(), type, to, first, 1, 5);
    else {
        GX2RBuffer buffer = { GX2R_RESOURCE_BIND_INDEX_BUFFER | GX2R_RESOURCE_USAGE_CPU_WRITE | GX2R_RESOURCE_USAGE_GPU_READ, uint32_t(wide ? 4 : 2),
            SIZE / (wide ? 4 : 2), nullptr };
        GX2RCreateBufferUserMemory(&buffer, indexMemory, SIZE);
        GX2RDrawIndexed(mode, &buffer, type, index.size(), (to - indexMemory) / buffer.elemSize, first, 1);
    }
}

static void addSpot(Target &t, int cell, int size) {
    // A vertex somewhere around a square of a target
    float v[4], across = t.buffer.surface.width / size;
    values(v, vertexCount + 1);
    float x = (cell % int(across)) * size + rnd(size * 320) / 256.0f - size / 8, y = (cell / int(across)) * size + rnd(size * 320) / 256.0f - size / 8;
    float limit = t.buffer.surface.width;
    add(place(t, std::min(std::max(x, 0.0f), limit), std::min(std::max(y, 0.0f), limit), v[0], v[1], v[2], v[3], rnd(2) ? 1 : mantissa(int(rnd(6)) - 3)));
}

static void startDraws(Target &target, uint32_t with) {
    begin(target);
    clear(target);
    bind(valueGroup);
    GX2SetPrimitiveRestartIndex(0xFFFFFFFF);
    seed = with;
    indexUsed = 0;
}

static void endDraws(Target &target, const std::string &name) {
    target.save("calls-draw-" + name);
    restart();
    GX2SetPrimitiveRestartIndex(0xFFFFFFFF);
}

static void checkImmediate() {
    // Indices that go in the GPU's commands. Little-endian ones aren't in it: the console's GPU stops at those of 16 bits, and drew
    // nothing with those of 32
    static const struct { const char *name; GX2IndexType type; int odd; } kinds[] = { { "16-even", GX2_INDEX_TYPE_U16, 0 }, { "32-even", GX2_INDEX_TYPE_U32, 0 },
        { "32-odd", GX2_INDEX_TYPE_U32, 1 }, { "16-odd", GX2_INDEX_TYPE_U16, 1 },
        { "restart", GX2_INDEX_TYPE_U16, 0 } };
    for (const auto &kind : kinds) {
        Target target(512, 512, RGBA32F);
        startDraws(target, 0xCA110070);
        const bool restarts = &kind == &kinds[4];
        for (int i = 0; i < 50 + 256 * 4; i++) addSpot(target, std::max(i - 50, 0) / 4, 32);
        if (restarts) GX2SetPrimitiveRestartIndex(0xFFFF);
        for (int i = 0; i < 256; i++) {
            std::vector<uint32_t> index;
            for (int k = 0, n = kind.odd ? 3 + rnd(2) * 6 : 6 + rnd(2) * 6; k < n; k++) index.push_back(restarts && k == n / 2 ? 0xFFFF : i * 4 + rnd(4));
            drawIndexed(restarts ? GX2_PRIMITIVE_MODE_TRIANGLE_STRIP : GX2_PRIMITIVE_MODE_TRIANGLES, index, kind.type, 50, IMMEDIATE);
        }
        endDraws(target, std::string("immediate-") + kind.name);
    }
}

static void checkDraws() {
    static const struct { const char *name; GX2PrimitiveMode mode; } modes[] = { { "line-strip", GX2_PRIMITIVE_MODE_LINE_STRIP },
        { "fan", GX2_PRIMITIVE_MODE_TRIANGLE_FAN }, { "strip", GX2_PRIMITIVE_MODE_TRIANGLE_STRIP }, { "loop", GX2_PRIMITIVE_MODE_LINE_LOOP },
        { "quad-strip", GX2_PRIMITIVE_MODE_QUAD_STRIP }, { "lines", GX2_PRIMITIVE_MODE_LINES }, { "triangles", GX2_PRIMITIVE_MODE_TRIANGLES },
        { "quads", GX2_PRIMITIVE_MODE_QUADS }, { "points", GX2_PRIMITIVE_MODE_POINTS } };
    static const GX2IndexType types[] = { GX2_INDEX_TYPE_U16, GX2_INDEX_TYPE_U32, GX2_INDEX_TYPE_U16_LE, GX2_INDEX_TYPE_U32_LE };
    const auto start = startDraws;
    const auto end = endDraws;

    // Strips, fans and loops of 3 to 12 vertices, with no indices
    for (int m = 0; m < 5; m++) {
        Target target(512, 512, RGBA32F);
        start(target, 0xCA110010 + m);
        for (int i = 0; i < 256; i++) {
            for (int k = 0, n = 3 + rnd(10); k < n; k++) addSpot(target, i, 32);
            draw(modes[m].mode);
        }
        end(target, modes[m].name);
    }
    // Every index type, with each function that takes them, past the first vertices
    for (int by : { PLAIN, BASE_INSTANCE, GX2R }) {
        Target target(512, 512, RGBA32F);
        start(target, 0xCA110020 + by);
        for (int i = 0; i < 50 + 256 * 4; i++) addSpot(target, std::max(i - 50, 0) / 4, 32);
        for (int i = 0; i < 256; i++) {
            std::vector<uint32_t> index;
            for (int k = 0, n = 3 * (1 + rnd(3)); k < n; k++) index.push_back(i * 4 + rnd(4));
            drawIndexed(GX2_PRIMITIVE_MODE_TRIANGLES, index, types[i & 3], 50, IndexedBy(by));
        }
        end(target, by == PLAIN ? "indexed" : by == GX2R ? "gx2r" : "base-instance");
    }
    // Points and lines of any size
    for (int n = 0; n < 6; n++) {
        // The first two are the ones the rules come from. The others test them, the last two with 4 samples
        const int m = n & 1 ? 5 : 8;
        Target target(512, 512, n < 4 ? RGBA32F : RGBA8, n < 4 ? GX2_AA_MODE1X : GX2_AA_MODE4X);
        start(target, 0xCA110030 + m + n / 2 * 0x100);
        for (int i = 0; i < 1024; i++) {
            float width = (rnd(2) ? rnd(256) / 16.0f : rnd(4096) / 256.0f) + 1 / 8.0f, height = (rnd(2) ? rnd(256) / 16.0f : rnd(4096) / 256.0f) + 1 / 8.0f;
            for (int k = 0; k < (m == 8 ? 1 : 2); k++) addSpot(target, i % 256, 32);
            if (m == 8) GX2SetPointSize(width, height); else GX2SetLineWidth(width / 2);
            draw(modes[m].mode);
        }
        static const char *ends[] = { "", "-2", "-samples" };
        const std::string name = std::string(m == 8 ? "point-sizes" : "line-widths") + ends[n / 2];
        if (n >= 4) {
            Target resolved(512, 512, RGBA8, GX2_AA_MODE1X, true), rows(512, 512, RGBA8);
            GX2Invalidate(GX2_INVALIDATE_MODE_COLOR_BUFFER, target.buffer.surface.image, target.buffer.surface.imageSize);
            GX2ResolveAAColorBuffer(&target.buffer, &resolved.buffer.surface, 0, 0);
            GX2CopySurface(&resolved.buffer.surface, 0, 0, &rows.buffer.surface, 0, 0);
            GX2SetContextState(state);
            end(rows, name);
        }
        else end(target, name);
    }
    // Instances from one after the first on, with places and values that go on every instance, or every 2 or 3
    {
        Target target(512, 512, RGBA32F);
        start(target, 0xCA110040);
        for (int i = 0; i < 1024; i++) add(place(target, (i % 32) * 16 + 8, (i / 32) * 16 + 8, i + 1, i & 31, i >> 5, 1));
        DCFlushRange(vertices, MAX_VERTICES * sizeof(Corner));
        GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, vertices, MAX_VERTICES * sizeof(Corner));
        GX2SetPointSize(8, 12);
        static const uint32_t steps[][2] = { { 1, 1 }, { 1, 2 }, { 2, 1 }, { 3, 1 }, { 2, 3 }, { 2, 2 } };
        static GX2FetchShader fetch[6];
        for (int k = 0; k < 6; k++) {
            GX2AttribStream streams[2] = { valueGroup.attributes[0], valueGroup.attributes[1] };
            for (int j = 0; j < 2; j++) {
                streams[j].buffer = 0;
                streams[j].type = GX2_ATTRIB_INDEX_PER_INSTANCE;
                streams[j].aluDivisor = steps[k][j];
            }
            uint32_t size = GX2CalcFetchShaderSizeEx(2, GX2_FETCH_SHADER_TESSELLATION_NONE, GX2_TESSELLATION_MODE_DISCRETE);
            uint8_t *program = (uint8_t*)memalign(GX2_SHADER_PROGRAM_ALIGNMENT, size);
            GX2InitFetchShaderEx(&fetch[k], program, 2, streams, GX2_FETCH_SHADER_TESSELLATION_NONE, GX2_TESSELLATION_MODE_DISCRETE);
            GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, program, size);
        }
        GX2SetAttribBuffer(0, MAX_VERTICES * sizeof(Corner), sizeof(Corner), vertices);
        static const uint16_t zero[2] __attribute__((aligned(32))) = { 0, 0 };
        for (int i = 0; i < 24; i++) {
            GX2SetFetchShader(&fetch[i % 6]);
            if (i < 12) GX2DrawEx2(GX2_PRIMITIVE_MODE_POINTS, 1, 0, 5 + i, i * 40 + i % 5);
            else GX2DrawIndexedEx2(GX2_PRIMITIVE_MODE_POINTS, 1, GX2_INDEX_TYPE_U16, zero, 0, 5 + i, i * 40 + i % 5);
        }
        // The next draw has to start from the first one again
        GX2SetFetchShader(&fetch[0]);
        GX2DrawEx(GX2_PRIMITIVE_MODE_POINTS, 1, 0, 3);
        end(target, "instances");
    }
    // Runs of any length that the restart index ends, in every mode; then other restart indices, and one that's a vertex too
    for (int m = 0; m < 13; m++) {
        static const char *names[] = { "low", "default-16", "default-32", "little" };
        const int kind = m - 9;
        Target target(512, 512, RGBA32F);
        start(target, 0xCA110050 + m);
        for (int i = 0; i < 256 * 8; i++) addSpot(target, i / 8, 32);
        vertexCount = MAX_VERTICES - 1; // The one that 0xFFFF is
        add(place(target, 256, 256, 9, 9, 9, 9));
        const uint32_t ends = kind == 0 ? 7 : kind == 2 ? 0xFFFFFFFF : 0xFFFF;
        if (kind != 1 && kind != 2) GX2SetPrimitiveRestartIndex(ends);
        for (int i = 0; i < 16; i++) {
            std::vector<uint32_t> index;
            for (int cell = i * 16; cell < i * 16 + 16; cell++) {
                for (int k = 0, n = 1 + rnd(9); k < n; k++) index.push_back(cell * 8 + rnd(8));
                if (rnd(8)) index.push_back(ends);
                if (!rnd(6)) index.push_back(ends);
            }
            drawIndexed(kind < 0 ? modes[m].mode : GX2_PRIMITIVE_MODE_TRIANGLE_STRIP, index, kind == 2 ? GX2_INDEX_TYPE_U32 : kind == 3 ? GX2_INDEX_TYPE_U16_LE :
                GX2_INDEX_TYPE_U16, kind == 0 ? 3 : 0);
        }
        end(target, std::string("restart-") + (kind < 0 ? modes[m].name : names[kind]));
    }
}

static void checkClears() {
    // Clears of colors with depths and stencils: each cell of a picture is drawn if it passes another test against them
    seed = 0xCA110003;
    GX2DepthBuffer depth;
    makeDepth(depth, 64, 64);
    std::vector<uint8_t> all;
    for (int i = 0; i < 24; i++) {
        Target target(64, 64, RGBA8);
        begin(target);
        GX2SetDepthBuffer(&depth);
        const uint32_t before = 0x900000 + rnd(0x700000), z = 0x900000 + rnd(0x700000);
        const uint8_t old = rnd(256), stencil = rnd(256);
        const GX2ClearFlags flags = GX2ClearFlags(1 + i % 3);
        GX2ClearDepthStencilEx(&depth, before / 16777215.0f, old, GX2_CLEAR_FLAGS_BOTH);
        GX2ClearBuffersEx(&target.buffer, &depth, rnd(256) / 255.0f, rnd(4097) / 4096.0f, mantissa(-3), rnd(2), z / 16777215.0f, stencil, flags);
        GX2SetContextState(state);
        bind(valueGroup);
        for (int cell = 0; cell < 64; cell++) {
            const uint32_t with = (flags & 1) ? z : before;
            const uint8_t ref = ((flags & 2) ? stencil : old) + (cell < 32 ? 0 : cell % 3 - 1);
            const GX2CompareFunction func = cell < 32 ? GX2_COMPARE_FUNC_EQUAL : cell & 1 ? GX2_COMPARE_FUNC_LESS : GX2_COMPARE_FUNC_GEQUAL;
            GX2SetDepthStencilControl(TRUE, FALSE, func, TRUE, FALSE, GX2_COMPARE_FUNC_EQUAL, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP,
                GX2_STENCIL_FUNCTION_KEEP, GX2_COMPARE_FUNC_EQUAL, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP);
            GX2SetStencilMask(0xFF, 0xFF, ref, 0xFF, 0xFF, ref);
            const float at = (int32_t(with) + cell % 8 - 4) / 16777216.0f, c = (cell + 1) / 255.0f;
            const float x = (cell % 8) * 8, y = (cell / 8) * 8;
            for (int k : { 0, 1, 2, 0, 2, 3 }) add(place(target, x + (k == 1 || k == 2 ? 6 : 2), y + (k > 1 ? 6 : 2), c, 1 - c, c, 1, 1, at * 2 - 1));
            draw();
        }
        target.finish();
        for (int y = 0; y < 64; y++) {
            const uint8_t *row = (uint8_t*)target.buffer.surface.image + y * target.buffer.surface.pitch * 4;
            all.insert(all.end(), row, row + 64 * 4);
        }
        restart();
    }
    record("calls-clear-buffers", all.data(), all.size());
    give(depth.surface.image);
}

static void checkApertures() {
    // What the CPU sees of tiled surfaces, and what the GPU sees of what the CPU writes there
    static const struct { const char *name; GX2SurfaceFormat format; int bytes; GX2EndianSwapMode swap; } kinds[] = {
        { "rgba8", RGBA8, 4, GX2_ENDIAN_SWAP_NONE }, { "rgba8-16", RGBA8, 4, GX2_ENDIAN_SWAP_8_IN_16 }, { "rgba8-32", RGBA8, 4, GX2_ENDIAN_SWAP_8_IN_32 },
        { "rgba32f", RGBA32F, 16, GX2_ENDIAN_SWAP_NONE }, { "rg16", GX2_SURFACE_FORMAT_UNORM_R16_G16, 4, GX2_ENDIAN_SWAP_NONE },
        { "r8", GX2_SURFACE_FORMAT_UNORM_R8, 1, GX2_ENDIAN_SWAP_NONE } };
    for (int n = 0; n < 9; n++) {
        // The rule for one byte a pixel comes from the first six; the others are of other sizes
        static const uint32_t sizes[3][2] = { { 300, 200 }, { 64, 32 }, { 188, 77 } };
        const auto &kind = kinds[std::min(n, 5)];
        const uint32_t WIDTH = n < 6 ? 100 : sizes[n - 6][0], HEIGHT = n < 6 ? 60 : sizes[n - 6][1];
        const std::string name = std::string(kind.name) + (n < 6 ? "" : "-" + std::to_string(WIDTH));
        seed = 0xCA110004;
        Target tiled(WIDTH, HEIGHT, kind.format, GX2_AA_MODE1X, true), rows(WIDTH, HEIGHT, kind.format);
        begin(tiled);
        clear(tiled, 0.25f);
        bind(valueGroup);
        for (int i = 0; i < 64 * 3; i++) add(place(tiled, rnd(WIDTH), rnd(HEIGHT), rnd(256) / 255.0f, rnd(256) / 255.0f, rnd(256) / 255.0f, rnd(256) / 255.0f));
        draw();
        tiled.finish();
        GX2ApertureHandle handle = 0;
        void *address = nullptr;
        GX2AllocateTilingApertureEx(&tiled.buffer.surface, 0, 0, kind.swap, &handle, &address);
        std::vector<uint32_t> seen;
        if (address) {
            // Word by word, since this memory may not take everything memcpy does
            const uint32_t pitch = tiled.buffer.surface.pitch * kind.bytes / 4, width = WIDTH * kind.bytes / 4;
            volatile uint32_t *words = (volatile uint32_t*)address;
            for (uint32_t y = 0; y < HEIGHT; y++) for (uint32_t x = 0; x < width; x++) seen.push_back(uint32_t(words[y * pitch + x]));
            for (uint32_t y = 10; y < 30; y++) for (uint32_t x = 5; x < width - 3; x++) words[y * pitch + x] = 0x01020304 * (1 + (x + y) % 40);
            __asm__ volatile("sync");
            GX2FreeTilingAperture(handle);
        }
        record("calls-aperture-" + name, seen.data(), seen.size() * 4);
        GX2Invalidate((GX2InvalidateMode)(GX2_INVALIDATE_MODE_CPU_TEXTURE | GX2_INVALIDATE_MODE_COLOR_BUFFER), tiled.buffer.surface.image, tiled.buffer.surface.imageSize);
        GX2CopySurface(&tiled.buffer.surface, 0, 0, &rows.buffer.surface, 0, 0);
        GX2SetContextState(state);
        rows.save("calls-written-" + name);
        restart();
    }
}

static void checkCalls() {
    checkRegisters();
    checkClears();
    checkDraws();
    checkAnswers();
    checkApertures();
    checkImmediate();
}

// ---------------------------------------------------------------------------------------------------------------------
// More of GX2, all of it checked in the same run: names with -2 are other shapes than those the rules were found with

static void any(BOOL &v) { v = rnd(2); }

static void checkMoreRegisters() {
    // As anyState, for the registers it doesn't have
    seed = 0xCB110001;
    static const uint16_t from[][2] = { { 0x204, 2 }, { 0x281, 1 }, { 0x312, 1 }, { 0x351, 1 }, { 0x37F, 5 } };
    GX2ContextState *spare = (GX2ContextState*)memalign(GX2_CONTEXT_STATE_ALIGNMENT, sizeof(GX2ContextState));
    GX2SetupContextStateEx(spare, TRUE);
    std::map<std::string, Words> packed;
    Words set;
    auto shadow = [&] {
        waitGpu();
        DCInvalidateRange(&spare->shadowState, sizeof(spare->shadowState));
        for (const auto &some : from) for (uint32_t i = 0; i < some[1]; i++) set.add(__builtin_bswap32(spare->shadowState.context[some[0] + i]));
    };
    shadow();
    GX2SetContextState(spare);
    for (int i = 0; i < 512; i++) {
        const bool direct = i & 1;
        {
            GX2PolygonControlReg reg = {};
            GX2FrontFace front = GX2FrontFace(rnd(2));
            BOOL b[6];
            for (BOOL &v : b) any(v);
            GX2PolygonMode m[2] = { GX2PolygonMode(rnd(3)), GX2PolygonMode(rnd(3)) };
            GX2InitPolygonControlReg(&reg, front, b[0], b[1], b[2], m[0], m[1], b[3], b[4], b[5]);
            if (direct) GX2SetPolygonControl(front, b[0], b[1], b[2], m[0], m[1], b[3], b[4], b[5]); else GX2SetPolygonControlReg(&reg);
            GX2GetPolygonControlReg(&reg, &front, &b[0], &b[1], &b[2], &m[0], &m[1], &b[3], &b[4], &b[5]);
            packed["polygon-control"].reg(reg);
            packed["polygon-control"].all(front, b[0], b[1], b[2], m[0], m[1], b[3], b[4], b[5]);
        }
        {
            GX2PolygonOffsetReg reg = {};
            float v[5];
            for (float &f : v) f = rnd(8) ? anyFloat() : 0;
            GX2InitPolygonOffsetReg(&reg, v[0], v[1], v[2], v[3], v[4]);
            if (direct) GX2SetPolygonOffset(v[0], v[1], v[2], v[3], v[4]); else GX2SetPolygonOffsetReg(&reg);
            GX2GetPolygonOffsetReg(&reg, &v[0], &v[1], &v[2], &v[3], &v[4]);
            packed["polygon-offset"].reg(reg);
            packed["polygon-offset"].all(v[0], v[1], v[2], v[3], v[4]);
        }
        {
            GX2PointLimitsReg reg = {};
            float least = anySize(), most = anySize();
            GX2InitPointLimitsReg(&reg, least, most);
            if (direct) GX2SetPointLimits(least, most); else GX2SetPointLimitsReg(&reg);
            GX2GetPointLimitsReg(&reg, &least, &most);
            packed["point-limits"].reg(reg);
            packed["point-limits"].all(least, most);
        }
        {
            GX2AAMaskReg reg = {};
            uint8_t m[4];
            for (uint8_t &v : m) v = rnd(256);
            GX2InitAAMaskReg(&reg, m[0], m[1], m[2], m[3]);
            if (direct) GX2SetAAMask(m[0], m[1], m[2], m[3]); else GX2SetAAMaskReg(&reg);
            GX2GetAAMaskReg(&reg, &m[0], &m[1], &m[2], &m[3]);
            packed["aa-mask"].reg(reg);
            packed["aa-mask"].all(m[0], m[1], m[2], m[3]);
        }
        {
            GX2AlphaToMaskReg reg = {};
            BOOL on;
            any(on);
            GX2AlphaToMaskMode mode = GX2AlphaToMaskMode(rnd(5));
            GX2InitAlphaToMaskReg(&reg, on, mode);
            if (direct) GX2SetAlphaToMask(on, mode); else GX2SetAlphaToMaskReg(&reg);
            GX2GetAlphaToMaskReg(&reg, &on, &mode);
            packed["alpha-to-mask"].reg(reg);
            packed["alpha-to-mask"].all(on, mode);
        }
        BOOL clip[3];
        for (BOOL &v : clip) any(v);
        if (direct) GX2SetRasterizerClipControl(clip[0], clip[1]); else GX2SetRasterizerClipControlEx(clip[0], clip[1], clip[2]);
        if (i < 64) shadow();
    }
    for (auto &some : packed) some.second.save("more-reg-" + some.first);
    set.save("more-registers");
    GX2SetContextState(state);

    // The list that sets a context again, which has to be inside of it
    Words list;
    void *at = nullptr;
    uint32_t size = 0;
    GX2GetContextStateDisplayList(spare, &at, &size);
    list.all((uint8_t*)at - (uint8_t*)spare, size);
    list.save("more-info-context-list");

    Words samplers;
    for (int i = 0; i < 512; i++) {
        GX2Sampler s;
        memset(&s, 0xA5, sizeof(s));
        GX2InitSampler(&s, GX2TexClampMode(rnd(8)), GX2TexXYFilterMode(rnd(2)));
        if (rnd(2)) GX2InitSamplerClamping(&s, GX2TexClampMode(rnd(8)), GX2TexClampMode(rnd(8)), GX2TexClampMode(rnd(8)));
        if (rnd(2)) GX2InitSamplerBorderType(&s, GX2TexBorderType(rnd(4)));
        if (rnd(2)) GX2InitSamplerDepthCompare(&s, GX2CompareFunction(rnd(8)));
        if (rnd(2)) GX2InitSamplerRoundingMode(&s, GX2RoundingMode(rnd(2)));
        samplers.reg(s);
    }
    samplers.save("more-samplers");

    Words swizzles, sizes;
    for (int i = 0; i < 256; i++) {
        GX2Surface s = {};
        s.swizzle = rnd();
        swizzles.add(GX2GetSurfaceSwizzle(&s));
        GX2SetSurfaceSwizzle(&s, rnd(i < 128 ? 8 : 256));
        swizzles.all(s.swizzle, GX2GetSurfaceSwizzle(&s));
    }
    swizzles.save("more-swizzles");
    for (int i = 0; i < 96; i++) {
        static const uint16_t known[][2] = { { 8, 8 }, { 64, 64 }, { 65, 64 }, { 64, 65 }, { 512, 512 }, { 854, 480 }, { 1280, 720 }, { 1920, 1080 }, { 256, 192 } };
        GX2DepthBuffer depth = {};
        const bool given = i < int(std::size(known));
        const uint32_t width = given ? known[i][0] : rnd(2048) + 1, height = given ? known[i][1] : rnd(2048) + 1;
        depth.surface = describe(width, height, i & 1 ? GX2_SURFACE_FORMAT_FLOAT_R32 : GX2_SURFACE_FORMAT_UNORM_R24_X8, GX2_SURFACE_USE_DEPTH_BUFFER,
            GX2_TILE_MODE_DEFAULT, GX2AAMode(given ? 0 : rnd(3)));
        GX2CalcSurfaceSizeAndAlignment(&depth.surface);
        depth.viewNumSlices = 1;
        GX2InitDepthBufferRegs(&depth);
        uint32_t size = 0, alignment = 0, before[7], after[7];
        GX2CalcDepthBufferHiZInfo(&depth, &size, &alignment);
        sizes.all(width, height, depth.surface.aa, size, alignment);
        memcpy(before, depth.regs, sizeof(before));
        GX2InitDepthBufferHiZEnable(&depth, TRUE);
        memcpy(after, depth.regs, sizeof(after));
        for (int k = 0; k < 7; k++) sizes.add(before[k] ^ after[k]);
        GX2InitDepthBufferHiZEnable(&depth, FALSE);
        for (int k = 0; k < 7; k++) sizes.add(before[k] ^ depth.regs[k]);
    }
    sizes.save("more-hiz");
}

static void rows(Target &from, const std::string &name) {
    // Save a target that's tiled, or resolved from 4 samples
    const uint32_t width = from.buffer.surface.width, height = from.buffer.surface.height;
    const GX2SurfaceFormat format = from.buffer.surface.format;
    Target resolved(width, height, format, GX2_AA_MODE1X, true), out(width, height, format);
    GX2Invalidate(GX2_INVALIDATE_MODE_COLOR_BUFFER, from.buffer.surface.image, from.buffer.surface.imageSize);
    if (from.buffer.surface.aa) GX2ResolveAAColorBuffer(&from.buffer, &resolved.buffer.surface, 0, 0);
    GX2CopySurface(from.buffer.surface.aa ? &resolved.buffer.surface : &from.buffer.surface, 0, 0, &out.buffer.surface, 0, 0);
    GX2SetContextState(state);
    out.save(name);
    restart();
}

static void paint(Target &target, uint32_t with, int count = 192) {
    // Something to copy: triangles of any color
    begin(target);
    clear(target, 0.25f);
    bind(valueGroup);
    seed = with;
    const uint32_t w = target.buffer.surface.width, h = target.buffer.surface.height;
    for (int i = 0; i < count; i++) add(place(target, rnd(w + 1), rnd(h + 1), rnd(256) / 255.0f, rnd(256) / 255.0f, rnd(256) / 255.0f, rnd(256) / 255.0f));
    draw();
}

static void checkCopies() {
    for (int n = 0; n < 3; n++) {
        const GX2SurfaceFormat format = n == 2 ? RGBA32F : RGBA8;
        Target from(512, 256, format, GX2_AA_MODE1X, n != 1), to(256, 512, format, GX2_AA_MODE1X, n == 1);
        paint(from, 0xCB110002 + n);
        GX2Invalidate(GX2_INVALIDATE_MODE_COLOR_BUFFER, from.buffer.surface.image, from.buffer.surface.imageSize);
        begin(to);
        clear(to, 0.5f);
        GX2Invalidate(GX2_INVALIDATE_MODE_COLOR_BUFFER, to.buffer.surface.image, to.buffer.surface.imageSize);
        for (int calls = 0; calls < 4; calls++) {
            // Of any size and at any place, some of them over others
            alignas(32) GX2Rect rects[8];
            alignas(32) GX2Point points[8];
            const uint32_t count = calls ? 1 + rnd(8) : 1;
            for (uint32_t i = 0; i < count; i++) {
                const int w = 1 + rnd(90), h = 1 + rnd(90), x = rnd(512 - w), y = rnd(256 - h);
                rects[i] = { x, y, x + w, y + h };
                points[i] = { int(rnd(256 - w)), int(rnd(512 - h)) };
            }
            DCFlushRange(rects, sizeof(rects));
            DCFlushRange(points, sizeof(points));
            GX2CopySurfaceEx(&from.buffer.surface, 0, 0, &to.buffer.surface, 0, 0, count, rects, points);
        }
        GX2SetContextState(state);
        waitGpu();
        rows(to, std::string(n == 2 ? "more-copy32-" : "more-copy-") + std::to_string(n));
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// What gets drawn

static void addAny(Target &t, int cell, int count) { for (int k = 0; k < count; k++) addSpot(t, cell, 32); }

struct Shape { const char *name; GX2PrimitiveMode mode; int count; };
static const Shape shapeKinds[] = { { "triangles", GX2_PRIMITIVE_MODE_TRIANGLES, 6 }, { "strip", GX2_PRIMITIVE_MODE_TRIANGLE_STRIP, 7 },
    { "fan", GX2_PRIMITIVE_MODE_TRIANGLE_FAN, 6 }, { "quads", GX2_PRIMITIVE_MODE_QUADS, 8 }, { "quad-strip", GX2_PRIMITIVE_MODE_QUAD_STRIP, 8 },
    { "lines", GX2_PRIMITIVE_MODE_LINES, 4 }, { "points", GX2_PRIMITIVE_MODE_POINTS, 3 } };

static void checkFaces() {
    // Which sides are drawn, and as what: whole, as lines or as points
    for (int n = 0; n < int(std::size(shapeKinds)); n++) {
        const Shape &shape = shapeKinds[n];
        Target target(512, 512, RGBA32F);
        startDraws(target, 0xCB110010 + n);
        for (int i = 0; i < 256; i++) {
            addAny(target, i, shape.count);
            GX2SetCullOnlyControl(GX2FrontFace(rnd(2)), rnd(3) == 0, rnd(3) == 0);
            draw(shape.mode);
        }
        target.save(std::string("more-draw-cull-") + shape.name);
        restart();
    }
    for (int n = 0; n < 5 * 3; n++) {
        const Shape &shape = shapeKinds[n % 5];
        const int kind = n / 5; // Lines, points, and any for each side
        Target target(512, 512, RGBA32F);
        startDraws(target, 0xCB110020 + n);
        GX2SetPointSize(3, 5);
        for (int i = 0; i < 256; i++) {
            addAny(target, i, shape.count);
            const GX2PolygonMode front = GX2PolygonMode(kind == 0 ? 1 : kind == 1 ? 0 : rnd(3)), back = kind < 2 ? front : GX2PolygonMode(rnd(3));
            if (kind == 2) GX2SetLineWidth(1 + rnd(24) / 8.0f);
            GX2SetPolygonControl(GX2FrontFace(rnd(2)), kind == 2 && !rnd(4), kind == 2 && !rnd(4), TRUE, front, back, FALSE, FALSE, FALSE);
            draw(shape.mode);
        }
        static const char *kinds[] = { "lines-", "points-", "modes-" };
        target.save(std::string("more-draw-") + kinds[kind] + shape.name);
        restart();
    }
    // Nothing at all, without the rasterizer
    Target target(512, 512, RGBA32F);
    startDraws(target, 0xCB110030);
    for (int i = 0; i < 256; i++) {
        addAny(target, i, 3);
        if (i & 1) GX2SetRasterizerClipControl((i & 2) != 0, FALSE); else GX2SetRasterizerClipControlEx((i & 2) != 0, FALSE, TRUE);
        draw();
    }
    target.save("more-draw-rasterizer");
    restart();
}

static void checkStencils() {
    // What both sides' operations leave in the stencils: their bits, 4 to a picture
    for (int n = 0; n < 2; n++) {
        GX2DepthBuffer depth;
        makeDepth(depth, 512, 512);
        Target target(512, 512, RGBA8);
        startDraws(target, 0xCB110040 + n);
        GX2SetDepthBuffer(&depth);
        GX2ClearDepthStencilEx(&depth, 0.5f, 0x3C, GX2_CLEAR_FLAGS_BOTH);
        GX2SetContextState(state);
        for (int i = 0; i < 512; i++) {
            addAny(target, i & 255, 6);
            for (uint32_t k = vertexCount - 6; k < vertexCount; k++) vertices[k].position[2] = (rnd(3) - 1.0f) / 2 * vertices[k].position[3];
            auto compare = [] { return GX2CompareFunction(rnd(8)); };
            auto action = [] { return GX2StencilFunction(rnd(8)); };
            GX2SetDepthStencilControl(TRUE, rnd(2), compare(), TRUE, n ? rnd(4) != 0 : TRUE, compare(), action(), action(), action(), compare(), action(), action(), action());
            GX2SetStencilMask(rnd(256), rnd(256), rnd(256), rnd(256), rnd(256), rnd(256));
            GX2SetCullOnlyControl(GX2FrontFace(rnd(2)), FALSE, FALSE);
            draw(i & 1 ? GX2_PRIMITIVE_MODE_TRIANGLES : i & 2 ? GX2_PRIMITIVE_MODE_LINES : GX2_PRIMITIVE_MODE_QUAD_STRIP);
        }
        restart();
        for (int half = 0; half < 2; half++) {
            GX2SetCullOnlyControl(GX2_FRONT_FACE_CCW, FALSE, FALSE);
            clear(target);
            for (int bit = 0; bit < 4; bit++) {
                static const float ones[4] = { 1, 1, 1, 1 };
                const GX2ChannelMask none = GX2ChannelMask(0);
                GX2SetTargetChannelMasks(GX2ChannelMask(1 << bit), none, none, none, none, none, none, none);
                GX2SetDepthStencilControl(FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS, TRUE, FALSE, GX2_COMPARE_FUNC_EQUAL, GX2_STENCIL_FUNCTION_KEEP,
                    GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP, GX2_COMPARE_FUNC_EQUAL, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP,
                    GX2_STENCIL_FUNCTION_KEEP);
                GX2SetStencilMask(1 << (half * 4 + bit), 0, 0xFF, 1 << (half * 4 + bit), 0, 0xFF);
                rectangle(target, 0, 0, 512, 512, ones, ones);
                draw();
            }
            target.save("more-byte-stencil-" + std::to_string(n) + "-" + std::to_string(half));
            restart();
        }
        give(depth.surface.image);
    }
}

static void checkLogic() {
    Target target(512, 512, RGBA8);
    paint(target, 0xCB110050);
    for (int i = 0; i < 512; i++) {
        addAny(target, i & 255, 3);
        for (uint32_t k = vertexCount - 3; k < vertexCount; k++) for (float &v : vertices[k].value) v = rnd(256) / 255.0f;
        GX2SetColorControl(GX2LogicOp((i & 15) * 0x11), 0, FALSE, TRUE);
        draw();
    }
    target.save("more-byte-logic");
    restart();
}

static void checkOffsets() {
    for (int n = 0; n < 8; n++) {
        // Slopes alone, constants alone, both with limits, then lines and points, the third again, and polygons as lines and points
        static const char *names[] = { "slope", "constant", "both", "lines", "points", "both-2", "modes", "modes-2" };
        const int kind = n >= 5 ? 2 : n;
        seed = 0xCB110060 + n;
        const GX2PrimitiveMode mode = kind == 3 ? GX2_PRIMITIVE_MODE_LINES : kind == 4 ? GX2_PRIMITIVE_MODE_POINTS : GX2_PRIMITIVE_MODE_TRIANGLES;
        depthRecord(std::string("more-offset-") + names[n], [&](Target &t) {
            for (int i = 0; i < 256; i++) {
                const int count = kind == 3 ? 2 : kind == 4 ? 1 : 3;
                addAny(t, i, count);
                const float middle = rnd(1 << 16) / 65536.0f * 0.5f + 0.25f, range = rnd(3) ? mantissa(-3 - int(rnd(18))) : 0.25f;
                for (uint32_t k = vertexCount - count; k < vertexCount; k++)
                    vertices[k].position[2] = (middle + (rnd(2049) / 1024.0f - 1) * range) * vertices[k].position[3];
                auto slope = [&] { return kind == 1 ? 0 : (rnd(2) ? 1 : -1) * (rnd(2) ? rnd(64) / 16.0f : mantissa(int(rnd(8)) - 4)); };
                auto constant = [&] { return kind == 0 ? 0 : (rnd(2) ? 1 : -1) * (rnd(2) ? float(rnd(4096)) : mantissa(int(rnd(20)))); };
                const float limit = kind < 2 || rnd(2) ? 0 : (rnd(2) ? 1 : -1) * mantissa(-8 - int(rnd(10)));
                const float a = constant(), b = slope(), c = constant(), d = slope();
                GX2SetPolygonOffset(a, b, c, d, limit);
                const GX2FrontFace front = GX2FrontFace(rnd(2));
                const bool frontOffset = kind < 2 || rnd(4), backOffset = kind < 2 || rnd(4), otherOffset = kind < 3 ? rnd(2) : rnd(4) != 0;
                const GX2PolygonMode as = n > 5 ? GX2PolygonMode(rnd(3)) : GX2_POLYGON_MODE_TRIANGLE, asBack = n > 5 ? GX2PolygonMode(rnd(3)) : GX2_POLYGON_MODE_TRIANGLE;
                GX2SetPolygonControl(front, FALSE, FALSE, n > 5, as, asBack, frontOffset, backOffset, otherOffset);
                if (kind == 4) GX2SetPointSize(8, 8);
                if (n > 5) GX2SetPointSize(3, 5);
                draw(mode);
            }
            GX2SetPolygonControl(GX2_FRONT_FACE_CCW, FALSE, FALSE, FALSE, GX2_POLYGON_MODE_TRIANGLE, GX2_POLYGON_MODE_TRIANGLE, FALSE, FALSE, FALSE);
        }, mode, 1, false);
    }
}

static void checkMasks() {
    // Samples that aren't drawn, by where a pixel is in 2x2 or by its alpha
    for (int n = 0; n < 2; n++) {
        Target target(512, 512, RGBA8, n ? GX2_AA_MODE4X : GX2_AA_MODE1X, true);
        startDraws(target, 0xCB110070);
        for (int i = 0; i < 256; i++) {
            addAny(target, i, 3);
            for (uint32_t k = vertexCount - 3; k < vertexCount; k++) for (float &v : vertices[k].value) v = rnd(256) / 255.0f;
            GX2SetAAMask(rnd(256), rnd(256), rnd(256), rnd(256));
            draw();
        }
        rows(target, n ? "more-byte-mask-4x" : "more-byte-mask-1x");
    }
    for (int n = 0; n < 5 + 4 + 1; n++) {
        // Every mode, then the first one's samples each alone, then with one a pixel
        Target target(512, 512, RGBA8, n < 9 ? GX2_AA_MODE4X : GX2_AA_MODE1X, true);
        startDraws(target, 0xCB110080);
        const uint8_t mask = n >= 5 && n < 9 ? 1 << (n - 5) : 0xFF;
        GX2SetAAMask(mask, mask, mask, mask);
        GX2SetAlphaToMask(TRUE, GX2AlphaToMaskMode(n < 5 ? n : 0));
        for (int i = 0; i < 64; i++) {
            // Alpha in ever finer steps, a part of the way from 0 to a bit more than 1 in each strip
            const float from = i / 64.0f * 1.02f, to = (i + 1) / 64.0f * 1.02f;
            const float a[4] = { 1, 1, 1, from }, b[4] = { 1, 1, 1, to };
            const float y0 = i * 8, y1 = y0 + 8;
            Corner p[4] = { place(target, 0, y0, 1, 1, 1, a[3]), place(target, 512, y0, 1, 1, 1, b[3]), place(target, 512, y1, 1, 1, 1, b[3]), place(target, 0, y1, 1, 1, 1, a[3]) };
            for (int k : { 0, 1, 2, 0, 2, 3 }) add(p[k]);
        }
        draw();
        rows(target, n < 5 ? "more-byte-alpha-" + std::to_string(n) : n < 9 ? "more-byte-alpha-sample-" + std::to_string(n - 5) : "more-byte-alpha-1x");
    }
    GX2SetAAMask(0xFF, 0xFF, 0xFF, 0xFF);
    GX2SetAlphaToMask(FALSE, GX2_ALPHA_TO_MASK_MODE_NON_DITHERED);
}

static WHBGfxShaderGroup sizeGroup, shadowGroup, blockGroup, vtexGroup;

static void checkPointLimits() {
    for (int n = 0; n < 2; n++) {
        Target target(512, 512, RGBA32F);
        startDraws(target, 0xCB110090 + n);
        bind(sizeGroup);
        for (int i = 0; i < 512; i++) {
            addSpot(target, i & 255, 32);
            vertices[vertexCount - 1].value[3] = n ? mantissa(int(rnd(8)) - 3) : rnd(512) / 16.0f;
            // The size that's set isn't used
            GX2SetPointSize(rnd(20), rnd(20));
            const float least = rnd(80) / 8.0f, most = rnd(8) ? least + rnd(160) / 8.0f : rnd(80) / 8.0f;
            GX2SetPointLimits(least, most);
            draw(GX2_PRIMITIVE_MODE_POINTS);
        }
        target.save(std::string("more-draw-point-limits") + (n ? "-2" : ""));
        restart();
    }
}

static void clipShapes(int kind, bool plain, const std::function<void()> &before = [] {}) {
    // Shapes that are partly too near, too far, behind the eye or far past the view, each in a view of its own
    for (int i = 0; i < 256; i++) {
        const int count = kind == 4 ? 2 : kind == 5 ? 1 : kind == 6 ? 4 : 3;
        GX2SetViewport((i & 15) * 32, (i >> 4) * 32, 32, 32, 0.0f, 1.0f);
        GX2SetScissor((i & 15) * 32, (i >> 4) * 32, 32, 32);
        GX2SetRasterizerClipControlHalfZ(TRUE, kind != 3 && (kind < 2 || rnd(4)), kind == 1 || (kind > 3 && rnd(2)));
        for (int k = 0; k < count; k++) {
            Corner v;
            values(v.value, vertexCount + 1);
            const bool behind = kind == 2 || (kind > 3 && rnd(2));
            const float w = behind ? (rnd(2) ? 1 : -1) * mantissa(int(rnd(3)) - 1) : rnd(2) ? 1 : mantissa(int(rnd(4)) - 2);
            const float reach = kind == 3 ? mantissa(int(rnd(13))) : 1.5f;
            for (int axis = 0; axis < 3; axis++) v.position[axis] = (rnd(4097) / 2048.0f - 1) * (axis == 2 ? 2.0f : reach) * fabsf(w);
            v.position[3] = w;
            add(v);
        }
        if (kind == 5) GX2SetPointSize(6, 6);
        before();
        draw(kind == 4 ? GX2_PRIMITIVE_MODE_LINES : kind == 5 ? GX2_PRIMITIVE_MODE_POINTS : kind == 6 ? GX2_PRIMITIVE_MODE_QUADS : GX2_PRIMITIVE_MODE_TRIANGLES);
    }
    if (plain) return;
    GX2SetPolygonControl(GX2_FRONT_FACE_CCW, FALSE, FALSE, FALSE, GX2_POLYGON_MODE_TRIANGLE, GX2_POLYGON_MODE_TRIANGLE, FALSE, FALSE, FALSE);
    GX2SetPointSize(1, 1);
    GX2SetLineWidth(1);
}

static void anyShapes(bool offsets) {
    // Any shape, cut or not, in views of any size, with any side left out or drawn as lines or points. Some corners are level with the
    // one before, since ties decide where a shape starts
    static const GX2PrimitiveMode modes[] = { GX2_PRIMITIVE_MODE_TRIANGLES, GX2_PRIMITIVE_MODE_QUADS, GX2_PRIMITIVE_MODE_QUAD_STRIP, GX2_PRIMITIVE_MODE_LINES,
        GX2_PRIMITIVE_MODE_POINTS };
    static const int counts[] = { 3, 4, 4, 2, 1 };
    for (int i = 0; i < 1024; i++) {
        const int pick = rnd(10), shape = pick < 4 ? 0 : pick < 6 ? 1 : pick < 8 ? 2 : pick - 5;
        const int size = 8 << rnd(6), left = (i & 15) * 32, top = (i >> 4 & 15) * 32;
        auto start = [&](int at) { return std::min(std::max(at + 16 - size / 2, 0), 512 - size); };
        GX2SetViewport(start(left), start(top), size, size, 0.0f, 1.0f);
        GX2SetScissor(left, top, 32, 32);
        const bool cutDepths = rnd(4), halfZ = rnd(2), wide = rnd(3) == 0, behind = rnd(2);
        GX2SetRasterizerClipControlHalfZ(TRUE, cutDepths, halfZ);
        float last[2] = {};
        for (int k = 0; k < counts[shape]; k++) {
            Corner v;
            values(v.value, vertexCount + 1);
            const float sign = behind && rnd(3) == 0 ? -1 : 1, w = rnd(3) ? sign * mantissa(int(rnd(4)) - 2) : sign, reach = wide ? mantissa(int(rnd(13))) : 1.5f;
            for (int axis = 0; axis < 3; axis++) {
                float at = (rnd(4097) / 2048.0f - 1) * (axis == 2 ? 2.0f : reach);
                if (axis < 2 && k && rnd(4) == 0) at = last[axis];
                if (axis < 2) last[axis] = at;
                v.position[axis] = at * w;
            }
            v.position[3] = w;
            add(v);
        }
        const GX2FrontFace front = GX2FrontFace(rnd(2));
        const bool noFront = rnd(6) == 0, noBack = rnd(6) == 0, others = rnd(2), first = offsets && rnd(2), second = offsets && rnd(2), third = offsets && rnd(2);
        const GX2PolygonMode as = GX2PolygonMode(rnd(3)), asBack = GX2PolygonMode(rnd(3));
        GX2SetPolygonControl(front, noFront, noBack, others, as, asBack, first, second, third);
        const float a = rnd(4096), b = rnd(64) / 16.0f, c = -float(rnd(4096)), d = rnd(64) / -16.0f;
        GX2SetPolygonOffset(a, b, c, d, 0);
        GX2SetLineWidth(1 + rnd(4) / 2.0f);
        const float across = 2 + rnd(5);
        GX2SetPointSize(across, 2 + rnd(5));
        draw(modes[shape]);
    }
    GX2SetPolygonControl(GX2_FRONT_FACE_CCW, FALSE, FALSE, FALSE, GX2_POLYGON_MODE_TRIANGLE, GX2_POLYGON_MODE_TRIANGLE, FALSE, FALSE, FALSE);
    GX2SetPointSize(1, 1);
    GX2SetLineWidth(1);
    GX2SetViewport(0, 0, 512, 512, 0.0f, 1.0f);
    GX2SetScissor(0, 0, 512, 512);
    GX2SetRasterizerClipControlHalfZ(TRUE, FALSE, TRUE);
}

static void checkAnyShapes(int first, int last) {
    for (int n = first; n < last; n++) {
        const std::string name = std::string(n & 1 ? "more-depth-any-" : "more-draw-any-") + std::to_string(n / 2);
        if (n & 1) {
            seed = 0xCB110160 + n;
            depthRecord(name, [&](Target&) { anyShapes(true); }, GX2_PRIMITIVE_MODE_TRIANGLES, 1, false);
            continue;
        }
        Target target(512, 512, RGBA32F);
        startDraws(target, 0xCB110160 + n);
        anyShapes(false);
        target.save(name);
        restart();
    }
}

static void checkClips() {
    static const char *names[] = { "near", "half", "behind", "wide", "lines", "points", "quads" };
    for (int n = 0; n < 18 + 2; n++) {
        const int kind = n < 18 ? n % 6 : 6, again = n < 18 ? n / 6 : n - 18;
        Target target(512, 512, RGBA32F);
        startDraws(target, 0xCB1100A0 + n);
        clipShapes(kind, true);
        target.save(std::string("more-draw-clip-") + names[kind] + (again ? "-" + std::to_string(again + 1) : ""));
        restart();
    }
    // Only their sides or corners
    for (int n = 0; n < 4; n++) {
        Target target(512, 512, RGBA32F);
        startDraws(target, 0xCB110140 + n);
        const GX2PolygonMode mode = n & 1 ? GX2_POLYGON_MODE_POINT : GX2_POLYGON_MODE_LINE;
        int shape = 0;
        clipShapes(n & 1 ? 2 : 6, false, [&] {
            GX2SetPointSize(3, 5);
            GX2SetLineWidth(1 + (shape++ & 3) / 2.0f);
            GX2SetPolygonControl(GX2_FRONT_FACE_CCW, FALSE, FALSE, TRUE, mode, mode, FALSE, FALSE, FALSE);
        });
        target.save(std::string("more-draw-clip-") + (n & 1 ? "corners" : "sides") + (n > 1 ? "-2" : ""));
        restart();
    }
    // And the depths, which stay in the view's when nothing's cut by them
    for (int n = 0; n < 12; n++) {
        static const int kinds[] = { 0, 1, 2, 3, 4, 6 };
        const int kind = kinds[n % 6];
        seed = 0xCB110150 + n;
        depthRecord(std::string("more-depth-clip-") + names[kind] + (n > 5 ? "-2" : ""), [&](Target&) {
            clipShapes(kind, false);
            GX2SetViewport(0, 0, 512, 512, 0.0f, 1.0f);
            GX2SetScissor(0, 0, 512, 512);
            GX2SetRasterizerClipControlHalfZ(TRUE, FALSE, TRUE);
        }, GX2_PRIMITIVE_MODE_TRIANGLES, 1, false);
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// What shaders read

static void checkSamplers() {
    // Every way to go past a texture's edge with every border, in 8x6 parts of a picture
    Image image(16, 16, RGBA8);
    seed = 0xCB1100B0;
    for (int y = 0; y < 16; y++) for (int x = 0; x < 16; x++) image.word(x, y) = rnd();
    image.done();
    for (int n = 0; n < 4; n++) {
        // Even steps, then truncated, then any coordinates, each one's four corners being near each other
        Target target(512, 512, RGBA32F);
        startDraws(target, 0xCB1100C0 + n);
        bind(texelGroup);
        GX2SetPixelTexture(&image.texture, 0);
        for (int part = 0; part < 48; part++) {
            GX2Sampler s;
            GX2InitSampler(&s, GX2TexClampMode(part & 7), GX2TexXYFilterMode((part / 8) & 1));
            if (n > 1) GX2InitSamplerClamping(&s, GX2TexClampMode(part & 7), GX2TexClampMode(rnd(8)), GX2_TEX_CLAMP_MODE_WRAP);
            GX2InitSamplerBorderType(&s, GX2TexBorderType(part / 16));
            GX2InitSamplerRoundingMode(&s, GX2RoundingMode(n & 1));
            GX2SetPixelSampler(&s, 0);
            const float x = (part & 7) * 64, y = (part >> 3) * 64;
            if (n < 2) {
                const float from[4] = { -2, -2, 0, 0 }, to[4] = { 3, 3, 0, 0 };
                rectangle(target, x, y, x + 64, y + 64, from, to);
            }
            else for (int k = 0; k < 64; k++) {
                const float left = rnd(1025) / 256.0f - 2, top = rnd(1025) / 256.0f - 2, size = mantissa(-9 + int(rnd(6)));
                const float from[4] = { left, top, 0, 0 }, to[4] = { left + size, top + size, 0, 0 };
                rectangle(target, x + (k & 7) * 8, y + (k >> 3) * 8, x + (k & 7) * 8 + 8, y + (k >> 3) * 8 + 8, from, to);
            }
            draw();
        }
        static const char *names[] = { "border", "truncate", "border-2", "truncate-2" };
        target.save(std::string("more-draw-") + names[n]);
        restart();
    }
    // Texels compared with a depth, in every way and with both filters
    for (int test = 0; test < 6; test++) {
        // With even steps, then with any coordinates and depths
        const int n = test & 1;
        Image depths(16, 16, n ? GX2_SURFACE_FORMAT_FLOAT_R32 : GX2_SURFACE_FORMAT_UNORM_R16);
        for (int y = 0; y < 16; y++) for (int x = 0; x < 16; x++) {
            uint8_t *p = (uint8_t*)depths.texture.surface.image + (y * depths.texture.surface.pitch + x) * (n ? 4 : 2);
            const uint32_t v = test > 1 ? (n ? bits(rnd() / 4294967296.0f) : rnd(0x10000)) : n ? bits(rnd(9) / 8.0f) : rnd(9) * 0x1FFF;
            for (int k = 0; k < (n ? 4 : 2); k++) p[k] = v >> (k * 8);
        }
        depths.done();
        Target target(512, 512, RGBA32F);
        startDraws(target, 0xCB1100D0 + test);
        bind(shadowGroup);
        GX2SetPixelTexture(&depths.texture, 0);
        for (int part = 0; part < 64; part++) {
            GX2Sampler s;
            GX2InitSampler(&s, part & 32 ? GX2_TEX_CLAMP_MODE_CLAMP_BORDER : GX2_TEX_CLAMP_MODE_CLAMP, GX2TexXYFilterMode((part / 8) & 1));
            GX2InitSamplerDepthCompare(&s, GX2CompareFunction(part & 7));
            GX2InitSamplerBorderType(&s, part & 16 ? GX2_TEX_BORDER_TYPE_WHITE : GX2_TEX_BORDER_TYPE_BLACK);
            GX2SetPixelSampler(&s, 0);
            if (test > 1) for (int k = 0; k < 64; k++) {
                const float left = rnd(1537) / 1024.0f - 0.25f, top = rnd(1537) / 1024.0f - 0.25f, size = mantissa(-9 + int(rnd(6))), with = rnd() / 4294967296.0f;
                const float from[4] = { left, top, with, 0 }, to[4] = { left + size, top + size, with, 0 };
                const float x = (part & 7) * 64 + (k & 7) * 8, y = (part >> 3) * 64 + (k >> 3) * 8;
                rectangle(target, x, y, x + 8, y + 8, from, to);
            }
            else for (int k = 0; k < 8; k++) {
                const float x = (part & 7) * 64, y = (part >> 3) * 64 + k * 8, with = k == 7 ? 1.25f : n ? k / 8.0f : k * 0x1FFF / 65535.0f;
                const float from[4] = { -0.25f, k / 8.0f, with, 0 }, to[4] = { 1.25f, (k + 1) / 8.0f, with, 0 };
                rectangle(target, x, y, x + 64, y + 8, from, to);
            }
            draw();
        }
        target.save(std::string("more-draw-shadow-") + (n ? "r32f" : "r16") + (test > 3 ? "-any-2" : test > 1 ? "-any" : ""));
        restart();
    }
}

static void checkBlocks(int n) {
    // Constants from memory, which the GPU reads little-endian like the CPU can't write them. A block of 0x20000 bytes reads as
    // zeros, which the first draw's is. The variants rule other causes out: the first draw is one that doesn't use GX2R, or isn't at
    // the memory's start, or waits for the GPU, or the shaders are set before the mode, or the mode changes every 8 draws
    static const uint32_t SIZE = 0x200, EACH = 4;
    uint8_t *memory = (uint8_t*)take(SIZE * EACH * 64, GX2_UNIFORM_BLOCK_ALIGNMENT);
    Target target(512, 512, RGBA32F);
    startDraws(target, 0xCB1100E0);
    auto on = [] { GX2SetShaderModeEx(GX2_SHADER_MODE_UNIFORM_BLOCK, 48, 64, 0, 0, 200, 192); };
    auto off = [] { GX2SetShaderModeEx(GX2_SHADER_MODE_UNIFORM_REGISTER, 48, 64, 0, 0, 200, 192); };
    float *floats = (float*)memory;
    for (uint32_t i = 0; i < SIZE * EACH * 64 / 4; i++) floats[i] = 0;
    for (int i = 0; i < 64; i++) for (uint32_t k = 0; k < EACH; k++) {
        float *block = (float*)(memory + (i * EACH + k) * SIZE);
        // Positions are moved a bit, and values scaled and added to
        for (uint32_t v = 0; v < SIZE / 4; v++) block[v] = k == 0 ? ((v & 3) < 2 ? int(rnd(65)) / 1024.0f - 1 / 32.0f : 0) : anyFloat();
    }
    for (uint32_t i = 0; i < SIZE * EACH * 64 / 4; i++) ((uint32_t*)memory)[i] = __builtin_bswap32(((uint32_t*)memory)[i]);
    DCFlushRange(memory, SIZE * EACH * 64);
    GX2Invalidate(GX2InvalidateMode(GX2_INVALIDATE_MODE_CPU | GX2_INVALIDATE_MODE_UNIFORM_BLOCK), memory, SIZE * EACH * 64);
    GX2RBuffer buffer = { GX2R_RESOURCE_BIND_UNIFORM_BLOCK | GX2R_RESOURCE_USAGE_CPU_WRITE | GX2R_RESOURCE_USAGE_GPU_READ, SIZE, EACH * 64, nullptr };
    GX2RCreateBufferUserMemory(&buffer, memory, SIZE * EACH * 64);
    if (n == 4) bind(blockGroup);
    on();
    if (n != 4) bind(blockGroup);
    if (n == 3) waitGpu();
    for (int step = 0; step < 64; step++) {
        const int i = n == 2 ? 63 - step : step;
        if (n == 5 && step && !(step & 7)) {
            off();
            bind(valueGroup);
            addAny(target, i * 4, 3);
            draw();
            on();
            bind(blockGroup);
        }
        addAny(target, i * 4 + rnd(4), 6);
        const uint32_t at = i * EACH * SIZE;
        if ((i & 1) != (n == 1)) {
            GX2SetVertexUniformBlock(1, SIZE, memory + at);
            GX2SetVertexUniformBlock(3, SIZE, memory + at + SIZE);
            GX2SetPixelUniformBlock(2, SIZE, memory + at + SIZE * 2);
            GX2SetPixelUniformBlock(0, SIZE, memory + at + SIZE * 3);
        }
        else {
            GX2RSetVertexUniformBlock(&buffer, 1, at);
            GX2RSetVertexUniformBlock(&buffer, 3, at + SIZE);
            GX2RSetPixelUniformBlock(&buffer, 2, at + SIZE * 2);
            GX2RSetPixelUniformBlock(&buffer, 0, at + SIZE * 3);
        }
        draw();
    }
    off();
    target.save("more-draw-blocks" + (n ? "-" + std::to_string(n) : std::string()));
    restart();
    // Whether the memory still has what was written to it
    DCInvalidateRange(memory, SIZE * EACH * 64);
    Words kept;
    for (uint32_t i = 0; i < SIZE * EACH / 4; i++) kept.add(((uint32_t*)memory)[i]);
    kept.save("more-block-memory-" + std::to_string(n));
    give(memory);
}

static void checkVertexTextures() {
    // Two textures that the vertex shader reads, and one of the pixel shader's with the same number
    Image nearest(32, 32, RGBA8), filtered(64, 16, RGBA8), own(16, 16, RGBA8);
    seed = 0xCB1100F0;
    for (Image *image : { &nearest, &filtered, &own }) {
        for (uint32_t y = 0; y < image->texture.surface.height; y++) for (uint32_t x = 0; x < image->texture.surface.width; x++) image->word(x, y) = rnd();
        image->done();
    }
    Target target(512, 512, RGBA32F);
    startDraws(target, 0xCB1100F1);
    bind(vtexGroup);
    GX2SetVertexTexture(&nearest.texture, 2);
    GX2SetVertexTexture(&filtered.texture, 5);
    GX2SetPixelTexture(&own.texture, 2);
    for (int i = 0; i < 256; i++) {
        addAny(target, i, 6);
        for (uint32_t k = vertexCount - 6; k < vertexCount; k++) for (float &v : vertices[k].value) v = rnd(4097) / 1024.0f - 2;
        GX2Sampler s[3];
        for (int k = 0; k < 3; k++) {
            GX2InitSampler(&s[k], GX2TexClampMode(rnd(3)), k == 1 ? GX2_TEX_XY_FILTER_MODE_LINEAR : GX2_TEX_XY_FILTER_MODE_POINT);
            if (k == 1) GX2SetVertexSampler(&s[k], 5); else if (k) GX2SetPixelSampler(&s[k], 2); else GX2SetVertexSampler(&s[k], 2);
        }
        draw();
    }
    target.save("more-draw-vertex-textures");
    restart();
}

// ---------------------------------------------------------------------------------------------------------------------
// Display lists

static const uint32_t LIST = 0x4000;
static uint8_t *listMemory(int which) {
    static uint8_t *memory;
    if (!memory) memory = (uint8_t*)memalign(0x20, LIST * 8);
    return memory + which * LIST;
}

static void checkListSizes() {
    // How long 8 of a command are, which is 32 bytes for each word of one
    seed = 0xCB110100;
    Target target(64, 64, RGBA8);
    GX2DepthBuffer depth;
    makeDepth(depth, 64, 64);
    Image image(16, 16, RGBA8);
    image.done();
    static const float floats[64] = {};
    static uint8_t *block = (uint8_t*)memalign(0x100, 0x400);
    alignas(32) static const uint32_t index[16] = {};
    const std::vector<std::function<void()>> commands = {
        [] {}, [] { GX2SetPointSize(1, 1); }, [] { GX2SetPointLimits(1, 1); }, [] { GX2SetLineWidth(1); }, [] { GX2SetAlphaTest(FALSE, GX2_COMPARE_FUNC_ALWAYS, 0); },
        [] { GX2SetBlendConstantColor(0, 0, 0, 0); }, [] { GX2SetColorControl(GX2_LOGIC_OP_COPY, 0, FALSE, TRUE); },
        [] { GX2SetBlendControl(GX2_RENDER_TARGET_0, GX2_BLEND_MODE_ONE, GX2_BLEND_MODE_ZERO, GX2_BLEND_COMBINE_MODE_ADD, FALSE, GX2_BLEND_MODE_ONE, GX2_BLEND_MODE_ZERO, GX2_BLEND_COMBINE_MODE_ADD); },
        [] { GX2SetDepthOnlyControl(FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS); }, [] { GX2SetStencilMask(1, 2, 3, 4, 5, 6); }, [] { GX2SetScissor(0, 0, 64, 64); },
        [] { GX2SetViewport(0, 0, 64, 64, 0, 1); },
        [] { GX2ChannelMask m = GX2_CHANNEL_MASK_RGBA; GX2SetTargetChannelMasks(m, m, m, m, m, m, m, m); },
        [] { GX2SetCullOnlyControl(GX2_FRONT_FACE_CCW, FALSE, FALSE); },
        [] { GX2SetPolygonControl(GX2_FRONT_FACE_CCW, FALSE, FALSE, FALSE, GX2_POLYGON_MODE_TRIANGLE, GX2_POLYGON_MODE_TRIANGLE, FALSE, FALSE, FALSE); },
        [] { GX2SetPolygonOffset(0, 0, 0, 0, 0); }, [] { GX2SetAAMask(255, 255, 255, 255); }, [] { GX2SetAlphaToMask(FALSE, GX2_ALPHA_TO_MASK_MODE_NON_DITHERED); },
        [] { GX2SetRasterizerClipControl(TRUE, TRUE); }, [] { GX2SetPrimitiveRestartIndex(0xFFFFFFFF); },
        [&] { GX2SetColorBuffer(&target.buffer, GX2_RENDER_TARGET_0); }, [&] { GX2SetDepthBuffer(&depth); }, [&] { GX2SetPixelTexture(&image.texture, 0); },
        [&] { GX2SetVertexTexture(&image.texture, 0); }, [] { GX2SetPixelSampler(&samplers[0], 0); }, [] { GX2SetVertexSampler(&samplers[0], 0); },
        [] { GX2SetVertexUniformReg(0, 4, floats); }, [] { GX2SetPixelUniformReg(0, 64, floats); }, [] { GX2SetVertexUniformBlock(1, 0x100, block); },
        [] { GX2SetPixelUniformBlock(1, 0x100, block); }, [] { GX2SetAttribBuffer(0, 64, 32, vertices); }, [] { GX2SetFetchShader(&valueGroup.fetchShader); },
        [] { GX2SetVertexShader(valueGroup.vertexShader); }, [] { GX2SetVertexShader(vtexGroup.vertexShader); }, [] { GX2SetVertexShader(sizeGroup.vertexShader); },
        [] { GX2SetPixelShader(valueGroup.pixelShader); }, [] { GX2SetPixelShader(vtexGroup.pixelShader); },
        [] { GX2SetShaderModeEx(GX2_SHADER_MODE_UNIFORM_REGISTER, 48, 64, 0, 0, 200, 192); }, [] { GX2DrawEx(GX2_PRIMITIVE_MODE_TRIANGLES, 3, 0, 1); },
        [] { GX2DrawEx2(GX2_PRIMITIVE_MODE_TRIANGLES, 3, 0, 1, 2); }, [] { GX2DrawIndexedEx(GX2_PRIMITIVE_MODE_TRIANGLES, 3, GX2_INDEX_TYPE_U16, index, 0, 1); },
        [] { GX2DrawIndexedEx2(GX2_PRIMITIVE_MODE_TRIANGLES, 3, GX2_INDEX_TYPE_U16, index, 0, 1, 2); },
        [] { GX2DrawIndexedImmediateEx(GX2_PRIMITIVE_MODE_TRIANGLES, 3, GX2_INDEX_TYPE_U16, index, 0, 1); },
        [] { GX2DrawIndexedImmediateEx(GX2_PRIMITIVE_MODE_TRIANGLES, 6, GX2_INDEX_TYPE_U16, index, 0, 1); },
        [] { GX2DrawIndexedImmediateEx(GX2_PRIMITIVE_MODE_TRIANGLES, 6, GX2_INDEX_TYPE_U32, index, 0, 1); },
        [] { GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, vertices, 64); }, [] { GX2Invalidate(GX2_INVALIDATE_MODE_TEXTURE, vertices, 64); } };
    Words sizes, contents;
    for (const auto &command : commands) {
        uint32_t *list = (uint32_t*)listMemory(0);
        memset(list, 0, LIST);
        DCFlushRange(list, LIST);
        GX2BeginDisplayListEx(list, LIST, TRUE);
        for (int i = 0; i < 8; i++) command();
        const uint32_t size = GX2EndDisplayList(list);
        sizes.add(size);
        DCInvalidateRange(list, LIST);
        for (uint32_t i = 0; i < 64; i++) contents.add(list[i]);
        // One alone, with what fills it up at the end
        GX2BeginDisplayListEx(list, LIST, TRUE);
        command();
        sizes.add(GX2EndDisplayList(list));
    }
    sizes.save("more-list-sizes");
    contents.save("more-info-lists"); // What the console has in them, to look things up in: the simulator's are its own
    // What's told about the one that's being made
    Words answers;
    auto ask = [&] {
        void *list = listMemory(7);
        uint32_t size = 0x12345678;
        answers.add(GX2GetDisplayListWriteStatus());
        answers.add(GX2GetCurrentDisplayList(&list, &size));
        answers.all((uint8_t*)list - listMemory(0), size);
    };
    ask();
    GX2BeginDisplayListEx(listMemory(1), 0x1000, FALSE);
    ask();
    GX2SetPointSize(1, 1);
    ask();
    answers.add(GX2EndDisplayList(listMemory(1)));
    ask();
    GX2RBuffer buffer = { GX2R_RESOURCE_BIND_DISPLAY_LIST | GX2R_RESOURCE_USAGE_CPU_WRITE | GX2R_RESOURCE_USAGE_GPU_READ, 0x20, 0x40, nullptr };
    GX2RCreateBufferUserMemory(&buffer, listMemory(2), 0x800);
    GX2RBeginDisplayListEx(&buffer, 0, GX2R_RESOURCE_BIND_NONE);
    ask();
    GX2SetPointSize(1, 1);
    answers.add(GX2REndDisplayList(&buffer));
    ask();
    answers.save("more-list-answers");
    give(depth.surface.image);
}

static void checkListDraws() {
    // Pictures drawn by lists that change the state between two shapes, called in every way with other states before
    Target target(512, 512, RGBA32F);
    startDraws(target, 0xCB110110);
    for (int i = 0; i < 256 * 6; i++) addSpot(target, i / 6, 32);
    DCFlushRange(vertices, MAX_VERTICES * sizeof(Corner));
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, vertices, MAX_VERTICES * sizeof(Corner));
    GX2SetAttribBuffer(0, MAX_VERTICES * sizeof(Corner), sizeof(Corner), vertices);
    GX2ContextState *other = (GX2ContextState*)memalign(GX2_CONTEXT_STATE_ALIGNMENT, sizeof(GX2ContextState));
    GX2SetupContextStateEx(other, TRUE);
    begin(target);
    for (int i = 0; i < 256; i += 4) {
        // A list for four cells: points, lines, and triangles with other views or scissors
        uint8_t *list = listMemory(i / 4 % 2), *copy = listMemory(2 + i / 4 % 2);
        const int kind = i / 4 % 6;
        waitGpu();
        GX2RBuffer buffer = { GX2R_RESOURCE_BIND_DISPLAY_LIST | GX2R_RESOURCE_USAGE_CPU_WRITE | GX2R_RESOURCE_USAGE_GPU_READ, 0x20, LIST / 0x20, nullptr };
        GX2RCreateBufferUserMemory(&buffer, list, LIST);
        if (kind == 4 || kind == 5) GX2RBeginDisplayListEx(&buffer, 0, GX2R_RESOURCE_BIND_NONE); else GX2BeginDisplayListEx(list, LIST, TRUE);
        bind(valueGroup);
        GX2SetPointSize(1 + rnd(8), 1 + rnd(8));
        GX2DrawEx(GX2_PRIMITIVE_MODE_POINTS, 6, i * 6, 1);
        GX2SetLineWidth(1 + rnd(16) / 8.0f);
        GX2DrawEx(GX2_PRIMITIVE_MODE_LINES, 6, i * 6 + 6, 1);
        GX2SetCullOnlyControl(GX2FrontFace(rnd(2)), TRUE, FALSE);
        GX2DrawEx(GX2_PRIMITIVE_MODE_TRIANGLES, 6, i * 6 + 12, 1);
        GX2SetCullOnlyControl(GX2_FRONT_FACE_CCW, FALSE, FALSE);
        GX2SetScissor(rnd(256), rnd(256), 256, 256);
        alignas(32) uint16_t index[6];
        for (uint16_t &v : index) v = rnd(6);
        GX2DrawIndexedImmediateEx(GX2_PRIMITIVE_MODE_TRIANGLES, 6, GX2_INDEX_TYPE_U16, index, i * 6 + 18, 1);
        GX2SetScissor(0, 0, 512, 512);
        uint32_t size = kind == 4 || kind == 5 ? GX2REndDisplayList(&buffer) : GX2EndDisplayList(list);
        // What's set before it that it doesn't change is still there, and what it changes stays
        GX2SetScissor(0, 0, 1, 1);
        GX2SetScissor(0, 0, 512, 512);
        if (kind == 0) GX2CallDisplayList(list, size);
        else if (kind == 1) { GX2Flush(); GX2DirectCallDisplayList(list, size); }
        else if (kind == 2) GX2CopyDisplayList(list, size);
        else if (kind == 3) {
            GX2BeginDisplayListEx(copy, LIST, TRUE);
            GX2CopyDisplayList(list, size);
            size = GX2EndDisplayList(copy);
            GX2CallDisplayList(copy, size);
        }
        else if (kind == 4) GX2RCallDisplayList(&buffer, size);
        else { GX2Flush(); GX2RDirectCallDisplayList(&buffer, size); }
        waitGpu();
        GX2DrawEx(GX2_PRIMITIVE_MODE_POINTS, 2, i * 6, 1);
    }
    target.save("more-draw-lists");
    // The list that sets a context, after another one was
    begin(target);
    clear(target);
    bind(valueGroup);
    GX2SetPointSize(9, 5);
    GX2SetAttribBuffer(0, MAX_VERTICES * sizeof(Corner), sizeof(Corner), vertices);
    GX2SetContextState(other);
    GX2SetPointSize(2, 2);
    void *list = nullptr;
    uint32_t size = 0;
    GX2GetContextStateDisplayList(state, &list, &size);
    GX2CallDisplayList(list, size);
    bind(valueGroup);
    GX2SetAttribBuffer(0, MAX_VERTICES * sizeof(Corner), sizeof(Corner), vertices);
    GX2DrawEx(GX2_PRIMITIVE_MODE_POINTS, 256 * 6, 0, 1);
    GX2SetContextState(state);
    target.save("more-draw-context-list");
    restart();
}

static void checkLastFrame() {
    // What it says of the pictures, but not where they are, nor what's in them: that's from before the app, and stays out of the results
    Words answers;
    for (GX2ScanTarget screen : { GX2_SCAN_TARGET_TV, GX2_SCAN_TARGET_DRC }) {
        GX2Texture texture = {};
        answers.add(GX2GetLastFrame(screen, &texture));
        const GX2Surface &s = texture.surface;
        answers.all(s.dim, s.width, s.height, s.depth, s.mipLevels, s.format, s.aa, s.use, s.imageSize, s.mipmapSize, s.tileMode, s.swizzle, s.alignment, s.pitch);
        answers.all(texture.viewFirstMip, texture.viewNumMips, texture.viewFirstSlice, texture.viewNumSlices, texture.compMap);
    }
    answers.save("more-last-frame");
}

static void checkMore() {
    loadShader(sizeGroup, check_size_gsh);
    loadShader(shadowGroup, check_shadow_gsh);
    loadShader(blockGroup, check_block_gsh);
    loadShader(vtexGroup, check_vtex_gsh);
    checkMoreRegisters();
    checkCopies();
    checkFaces();
    checkStencils();
    checkLogic();
    checkOffsets();
    checkMasks();
    checkPointLimits();
    checkSamplers();
    checkVertexTextures();
    checkClips();
    checkAnyShapes(0, 8);
    // What could stop the GPU if something's wrong comes last
    for (int n = 0; n < 6; n++) checkBlocks(n);
    checkListSizes();
    checkListDraws();
    checkLastFrame();
}

// ---------------------------------------------------------------------------------------------------------------------
// What the checks above left as guesses or didn't draw

// In the console's library, but not in wut's headers
extern "C" void GX2SetPixelSamplerBorderColor(uint32_t unit, float red, float green, float blue, float alpha);
extern "C" void GX2SetVertexSamplerBorderColor(uint32_t unit, float red, float green, float blue, float alpha);

static void zeroShape(int cell, int count) {
    // A shape whose corners are some number of times each other, usually a negative one, so it gets close to a W of 0 where the rest
    // is close to 0 too, or right there. Volatile, so that the corners are the same whatever builds this
    const int size = 8 << rnd(6), left = (cell & 15) * 32, top = (cell >> 4 & 15) * 32;
    auto start = [&](int at) { return std::min(std::max(at + 16 - size / 2, 0), 512 - size); };
    GX2SetViewport(start(left), start(top), size, size, 0.0f, 1.0f);
    GX2SetScissor(left, top, 32, 32);
    const bool cutDepths = rnd(4), halfZ = rnd(2);
    GX2SetRasterizerClipControlHalfZ(TRUE, cutDepths, halfZ);
    const uint32_t first = vertexCount;
    for (int k = 0; k < count; k++) {
        Corner v;
        values(v.value, vertexCount + 1);
        if (!k || (count > 2 && !rnd(4))) {
            volatile float w = mantissa(int(rnd(4)) - 2);
            for (int axis = 0; axis < 3; axis++) {
                volatile float at = (int(rnd(4097)) - 2048) * 3 / 4096.0f;
                v.position[axis] = at * w;
            }
            v.position[3] = w;
        }
        else {
            volatile float times = -mantissa(int(rnd(4)) - 2);
            if (rnd(2)) times = -1;
            for (int axis = 0; axis < 4; axis++) v.position[axis] = vertices[first].position[axis] * times;
            if (rnd(2)) {
                const int axis = rnd(2);
                v.position[axis] = int(rnd(4097)) / 2048.0f - 1;
                if (gapSeeds && rnd(2)) v.position[!axis] = int(rnd(4097)) / 2048.0f - 1; // Then only Z is 0 where W is
            }
        }
        add(v);
    }
}

// Which of those to draw: the ones here have a piece that covers some of its part of the picture and starts where W is 0, or was
// left out for having such a corner, or are lines cut there. Each is how many seeds after the one before
static const uint16_t zeroStarts[256] = {
    6010, 423, 98, 54, 3477, 2599, 1080, 2156, 29, 84, 6414, 462, 1750, 5658, 45, 1502, 228, 2445, 445, 2190, 383, 2818, 2358, 3390, 992, 3317, 2348,
    3431, 649, 3799, 3807, 5014, 6260, 4169, 90, 1432, 7032, 1823, 1910, 4835, 7605, 2514, 590, 3797, 12992, 944, 6830, 4846, 54, 504, 570, 5127,
    1921, 2637, 453, 14373, 11516, 2864, 8322, 4298, 458, 1730, 7353, 475, 508, 1824, 5583, 231, 2810, 759, 6503, 480, 7267, 4536, 1735, 5007, 3638,
    1454, 613, 2057, 8268, 3305, 1484, 2905, 84, 2594, 3636, 3105, 1563, 3264, 2591, 7467, 1985, 359, 1911, 3301, 3169, 5985, 1414, 221, 1855, 1688,
    1094, 1634, 1968, 4370, 1054, 7751, 1498, 2497, 7133, 583, 1509, 802, 3306, 4139, 4407, 3001, 8682, 735, 2190, 4588, 8107, 806, 1201, 1305, 9729,
    740, 4060, 1411, 1183, 454, 776, 1857, 2024, 8850, 1978, 1402, 370, 5133, 11646, 2700, 6238, 866, 1233, 2824, 5183, 2836, 6637, 5050, 2038, 2128,
    6846, 392, 936, 3444, 611, 3706, 6340, 6833, 998, 520, 680, 5147, 500, 4778, 4122, 796, 2201, 4227, 5662, 3322, 1491, 3518, 1562, 4012, 1231,
    3153, 598, 1061, 2763, 5156, 818, 5480, 10192, 837, 8729, 12, 9140, 261, 1313, 4628, 794, 2971, 11, 2093, 4582, 1577, 606, 6549, 2155, 2434, 4345,
    922, 7763, 1338, 146, 2895, 3645, 6704, 6153, 944, 2880, 194, 3279, 3430, 2879, 770, 836, 381, 1361, 4113, 3172, 4091, 3987, 1950, 2141, 87, 2926,
    5686, 3282, 1171, 535, 467, 331, 775, 63, 3808, 7851, 5049, 202, 1451, 3363, 6653, 135, 5383, 314, 3631, 3880, 1287, 1753, 4273, 315, 130, 936,
    13906 };
static const uint16_t zeroPieces[256] = {
    8, 13, 38, 1, 5, 2, 1, 1, 3, 16, 16, 3, 4, 2, 1, 15, 2, 5, 7, 4, 11, 1, 3, 12, 2, 3, 8, 5, 1, 4, 10, 4, 3, 6, 1, 4, 4, 12, 6, 2, 3, 2, 12, 21, 2,
    14, 36, 7, 5, 4, 3, 1, 1, 25, 2, 5, 5, 1, 2, 5, 3, 1, 1, 5, 18, 14, 2, 3, 10, 2, 10, 1, 4, 3, 1, 2, 6, 7, 4, 24, 8, 2, 1, 2, 7, 9, 1, 5, 3, 3, 5,
    1, 3, 6, 4, 4, 13, 4, 4, 6, 5, 12, 4, 12, 11, 1, 10, 20, 3, 8, 16, 2, 6, 3, 12, 2, 1, 1, 2, 1, 15, 1, 2, 7, 2, 4, 1, 8, 5, 9, 6, 3, 11, 1, 2, 7,
    5, 6, 1, 3, 2, 12, 10, 14, 6, 9, 1, 4, 1, 2, 3, 8, 9, 6, 6, 8, 4, 4, 10, 4, 12, 3, 8, 16, 3, 1, 2, 6, 2, 2, 2, 1, 10, 8, 21, 16, 11, 10, 3, 3, 1,
    4, 4, 1, 8, 1, 4, 15, 17, 5, 14, 3, 17, 4, 12, 4, 2, 11, 2, 1, 6, 1, 1, 5, 7, 7, 29, 2, 8, 5, 3, 1, 7, 2, 9, 18, 11, 3, 5, 1, 4, 2, 9, 1, 4, 6, 6,
    6, 4, 2, 3, 8, 1, 8, 1, 11, 3, 5, 4, 1, 3, 1, 3, 2, 6, 4, 8, 7, 7, 1, 2, 8, 3, 1, 4, 2 };
static const uint16_t zeroLines[256] = {
    6, 8, 1, 4, 6, 10, 1, 10, 5, 22, 3, 20, 10, 1, 4, 2, 12, 1, 2, 4, 7, 2, 2, 21, 1, 5, 3, 14, 1, 30, 5, 2, 25, 1, 4, 26, 2, 11, 14, 3, 22, 2, 5, 5,
    4, 7, 24, 12, 7, 3, 3, 1, 6, 2, 2, 12, 7, 5, 9, 1, 1, 2, 5, 6, 22, 1, 1, 13, 3, 3, 3, 5, 24, 19, 1, 3, 11, 5, 4, 32, 38, 11, 8, 3, 7, 3, 7, 2, 1,
    8, 3, 6, 4, 12, 4, 23, 2, 2, 2, 3, 1, 4, 3, 20, 20, 6, 4, 1, 1, 6, 4, 33, 5, 16, 4, 3, 8, 1, 2, 6, 10, 3, 9, 4, 8, 5, 22, 21, 6, 4, 2, 4, 3, 2, 1,
    5, 1, 5, 13, 2, 2, 1, 15, 1, 4, 5, 6, 6, 1, 3, 8, 9, 10, 4, 5, 10, 6, 4, 18, 11, 30, 23, 2, 2, 3, 3, 13, 2, 6, 10, 3, 2, 1, 2, 8, 10, 10, 5, 16,
    4, 2, 3, 2, 19, 13, 5, 2, 5, 1, 11, 5, 19, 6, 3, 4, 8, 6, 11, 2, 2, 4, 2, 8, 8, 7, 3, 1, 19, 30, 8, 13, 6, 3, 5, 5, 20, 20, 5, 8, 2, 6, 22, 11,
    16, 30, 20, 14, 5, 32, 2, 10, 4, 27, 22, 5, 1, 9, 15, 2, 17, 16, 15, 8, 2, 7, 24, 4, 40, 9, 2, 3, 9, 1, 1, 6, 19 };

// Ones with a corner where W and Z are both 0, but X and Y are the tiny numbers that rounding left. From 16,000,000 for each
static const uint32_t zeroDepths[256] = {
    132648, 444004, 315247, 215801, 163046, 173598, 1391575, 455408, 606773, 553345, 3228612, 776220, 922168, 507428, 1377043, 93515,
    1898788, 1057655, 225069, 103592, 43348, 237183, 286112, 168619, 1154133, 100067, 294730, 195059, 584322, 2494498, 2781967, 30108,
    746720, 104740, 2031885, 667368, 60897, 1511481, 118688, 865501, 861892, 1655589, 8953, 308563, 2512352, 972255, 729984, 369170,
    48192, 472746, 1610838, 617904, 1587261, 694392, 934163, 149799, 513244, 172446, 438864, 635394, 1151523, 1152242, 177233,
    1230077, 239499, 12420, 1187299, 2233738, 242342, 4585896, 759986, 635185, 663793, 1424130, 2869353, 4166386, 2031410, 76573,
    1235178, 788101, 70697, 67918, 730683, 2657866, 1200406, 279132, 772337, 892144, 399644, 416059, 582345, 657984, 676657, 1173484,
    2712734, 995141, 487187, 684527, 568551, 2878399, 1157135, 129297, 1344234, 4151074, 1182221, 412138, 979375, 465536, 1089488,
    2357348, 632683, 473160, 2774038, 161047, 412135, 223670, 402908, 295482, 460191, 300298, 716114, 1588916, 844341, 1660282,
    1112630, 81708, 323226, 813249, 421365, 1255568, 318627, 169238, 398612, 631008, 1518956, 116038, 211662, 85892, 330028, 480651,
    446171, 28531, 1169331, 2007276, 2639750, 1677994, 298757, 965287, 896487, 1759319, 514496, 219994, 2196210, 351409, 780833,
    1565424, 260337, 512259, 1208852, 2767406, 538611, 1223055, 737190, 2818997, 1229493, 370074, 21337, 960951, 686721, 111527,
    48881, 496706, 1050398, 625830, 391263, 816896, 530176, 377694, 74598, 804395, 946906, 1173433, 711665, 1392269, 1054356, 1790526,
    1736477, 1033121, 348170, 180145, 2858592, 2097536, 457715, 785675, 341696, 119338, 1306596, 424571, 1139853, 1940967, 3213155,
    5356979, 797265, 929364, 125797, 272715, 55540, 1542882, 259607, 6746, 14108, 1366383, 519776, 1653917, 958969, 80131, 824377,
    2444802, 921364, 444751, 569908, 118437, 519533, 2414068, 51138, 1336699, 84406, 52509, 1531100, 567347, 1443489, 3952451,
    1143937, 22329, 300932, 539443, 1104361, 661975, 51059, 1337374, 526043, 605812, 1337669, 3773361, 947083, 357297, 1462943, 83042,
    3631102, 342394, 159886, 971784, 1135528, 4306171, 435701, 1248647 };

static void zeroShapes(int kind) {
    if (kind == 11) {
        for (uint32_t i = 0; i < 256; i++) {
            seed = ((i * 16000000 + zeroDepths[i]) * 0x9E3779B9) | 1;
            for (int k = 0; k < 4; k++) rnd();
            zeroShape(i, 3);
            draw(GX2_PRIMITIVE_MODE_TRIANGLES);
        }
        return;
    }
    static const uint16_t *const picked[] = { zeroStarts, zeroPieces, zeroLines };
    uint32_t number = 0;
    for (int i = 0; i < 256; i++) {
        seed = ((number += picked[kind][i]) * 0x9E3779B9) | 1;
        for (int k = 0; k < 4; k++) rnd();
        GX2SetLineWidth(1 + (i & 7) / 2.0f);
        zeroShape(i, kind == 2 ? 2 : 3);
        draw(kind == 2 ? GX2_PRIMITIVE_MODE_LINES : GX2_PRIMITIVE_MODE_TRIANGLES);
    }
    GX2SetLineWidth(1);
}

static void anyZeroShapes() {
    // And any of them, as anything
    for (int i = 0; i < 1024; i++) {
        const int count = 2 + (rnd(3) > 0);
        const GX2FrontFace front = GX2FrontFace(rnd(2));
        const bool noFront = rnd(8) == 0, noBack = rnd(8) == 0, others = rnd(2);
        const GX2PolygonMode as = GX2PolygonMode(rnd(3)), asBack = GX2PolygonMode(rnd(3));
        GX2SetPolygonControl(front, noFront, noBack, others, as, asBack, FALSE, FALSE, FALSE);
        GX2SetLineWidth(1 + rnd(8) / 2.0f);
        const float across = 2 + rnd(5);
        GX2SetPointSize(across, 2 + rnd(5));
        zeroShape(i, count);
        draw(count == 2 ? GX2_PRIMITIVE_MODE_LINES : GX2_PRIMITIVE_MODE_TRIANGLES);
    }
    GX2SetPolygonControl(GX2_FRONT_FACE_CCW, FALSE, FALSE, FALSE, GX2_POLYGON_MODE_TRIANGLE, GX2_POLYGON_MODE_TRIANGLE, FALSE, FALSE, FALSE);
    GX2SetPointSize(1, 1);
    GX2SetLineWidth(1);
}

static void checkZeros() {
    static const char *names[] = { "starts", "pieces", "lines", "any-0", "any-1", "any-2", "any-3", "any-4", "any-5", "any-6", "any-7", "depths" };
    for (int depths = 0; depths < 2; depths++) for (int n = gapSeeds ? 3 : 0; n < (gapSeeds ? 12 : 6); n++) {
        const std::string name = std::string(depths ? "gaps-depth-zero-" : "gaps-draw-zero-") + names[n];
        auto shapes = [n] { if (n < 3 || n == 11) zeroShapes(n); else anyZeroShapes(); };
        if (depths) {
            if (n > 3 && !gapSeeds) continue;
            seed = gapSeeds + 0xCC110010 + n;
            depthRecord(name, [&](Target&) {
                shapes();
                GX2SetViewport(0, 0, 512, 512, 0.0f, 1.0f);
                GX2SetScissor(0, 0, 512, 512);
                GX2SetRasterizerClipControlHalfZ(TRUE, FALSE, TRUE);
            }, GX2_PRIMITIVE_MODE_TRIANGLES, 1, false);
            continue;
        }
        Target target(512, 512, RGBA32F);
        startDraws(target, gapSeeds + 0xCC110000 + n);
        shapes();
        target.save(name);
        restart();
    }
}

static void checkFlatDepths() {
    // Depths that hardly change, along triangles that reach far out of the picture
    depthRecord("gaps-depth-flat", [](Target &t) {
        seed = gapSeeds + 0xCC110018;
        for (int i = 0; i < 1024; i++) {
            const int left = (i & 15) * 32, top = (i >> 4 & 15) * 32;
            GX2SetScissor(left, top, 32, 32);
            const float middle = (rnd() >> 8) / 16777216.0f / (1 << rnd(6)), across = 1 << rnd(16), down = 1 << rnd(16);
            const int turn = rnd(4);
            float at[3][2] = { { -float(rnd(4000)), -float(rnd(4000)) }, { 512.0f + rnd(4000), -float(rnd(4000)) }, { float(rnd(512)), 512.0f + rnd(4000) } };
            for (auto &p : at) {
                float x = p[0], y = p[1];
                if (turn & 1) std::swap(x, y);
                if (turn & 2) x = 512 - x, y = 512 - y;
                const float z = middle + ((x - left) * (int(rnd(3)) - 1) / across + (y - top) * (int(rnd(3)) - 1) / down) / 65536;
                add(place(t, x, y, 0, 0, 0, 0, 1, std::min(std::max(z, 0.0f), 1.0f)));
            }
            draw();
        }
        GX2SetScissor(0, 0, 512, 512);
    }, GX2_PRIMITIVE_MODE_TRIANGLES, 1, false);
}

static void checkTwoSamples() {
    // As checkSamples and checkMasks, with 2 samples a pixel. Each of the first pictures has both, or only one
    Words sizes;
    seed = gapSeeds + 0xCC11001F;
    for (int i = 0; i < 32; i++) {
        static const uint16_t known[][2] = { { 8, 8 }, { 64, 64 }, { 65, 65 }, { 512, 512 }, { 854, 480 }, { 1280, 720 }, { 1920, 1080 }, { 256, 192 } };
        const uint32_t width = i < 8 ? known[i][0] : rnd(2048) + 1, height = i < 8 ? known[i][1] : rnd(2048) + 1;
        GX2ColorBuffer color = {};
        color.surface = describe(width, height, RGBA8, GX2_SURFACE_USE_COLOR_BUFFER, GX2_TILE_MODE_DEFAULT, GX2_AA_MODE2X);
        GX2CalcSurfaceSizeAndAlignment(&color.surface);
        color.viewNumSlices = 1;
        uint32_t size = 0, alignment = 0;
        GX2CalcColorBufferAuxInfo(&color, &size, &alignment);
        sizes.all(width, height, color.surface.imageSize, color.surface.alignment, color.surface.pitch, color.surface.tileMode, size, alignment);
    }
    sizes.save("gaps-info-2x-sizes"); // Tiled surfaces are kept in another way here
    static const char *const only[] = { "", "-first", "-second" };
    for (int n = 0; n < 12; n++) {
        const int kind = n / 3, mask = n % 3 ? n % 3 : 3;
        Target target(512, 512, RGBA8, GX2_AA_MODE2X);
        startDraws(target, gapSeeds + 0xCC110020 + kind);
        GX2SetAAMask(mask, mask, mask, mask);
        if (kind < 2) {
            // Small shapes of one color on any 1/256 of a pixel, then larger ones of different colors
            const int cell = kind ? 32 : 8, across = 512 / cell;
            for (int i = 0; i < across * across; i++) for (int k = 0; k < 3; k++) {
                const float px = rnd(cell * 256 + 1) / 256.0f, py = rnd(cell * 256 + 1) / 256.0f;
                float c[4];
                for (float &v : c) v = kind ? rnd(256) / 255.0f : 1;
                add(place(target, (i % across) * cell + px, (i / across) * cell + py, c[0], c[1], c[2], c[3]));
            }
            draw();
        }
        else if (kind == 2) {
            // Edges on each 1/16 of a pixel, where the samples can be
            const float white[4] = { 1, 1, 1, 1 };
            for (int i = 0; i < 4096; i++) {
                const float x = (i & 63) * 8, y = (i >> 6) * 8, at = (i & 15) / 16.0f, by = (i >> 4 & 15) / 16.0f, to = 5 + (i >> 8) / 16.0f;
                rectangle(target, x + 2 + at, y + 2 + by, x + to, y + to, white, white);
            }
            draw();
        }
        else for (int i = 0; i < 256; i++) {
            GX2SetLineWidth(1 + rnd(16) / 4.0f);
            const float across = 1 + rnd(40) / 8.0f;
            GX2SetPointSize(across, 1 + rnd(40) / 8.0f);
            addAny(target, i, i & 1 ? 4 : 3);
            for (uint32_t k = drawn; k < vertexCount; k++) for (float &v : vertices[k].value) v = rnd(256) / 255.0f;
            draw(i & 1 ? GX2_PRIMITIVE_MODE_LINES : GX2_PRIMITIVE_MODE_POINTS);
        }
        GX2SetAAMask(0xFF, 0xFF, 0xFF, 0xFF);
        static const char *const names[] = { "tiny", "colors", "edges", "lines" };
        rows(target, std::string("gaps-byte-2x-") + names[kind] + only[n % 3]);
    }
    {
        // Shapes through each other: each sample has the color of the closest one
        Target target(512, 512, RGBA8, GX2_AA_MODE2X);
        GX2DepthBuffer depth;
        makeDepth(depth, 512, 512, GX2_AA_MODE2X);
        startDraws(target, gapSeeds + 0xCC110030);
        GX2SetDepthBuffer(&depth);
        GX2ClearDepthStencilEx(&depth, 1.0f, 0, GX2_CLEAR_FLAGS_BOTH);
        GX2SetContextState(state);
        GX2SetDepthOnlyControl(TRUE, TRUE, GX2_COMPARE_FUNC_LESS);
        for (int i = 0; i < 256 * 12; i++) {
            addAny(target, i >> 2 & 255, 3);
            for (uint32_t k = vertexCount - 3; k < vertexCount; k++) {
                for (float &v : vertices[k].value) v = rnd(256) / 255.0f;
                vertices[k].position[2] = rnd(4097) / 4096.0f * vertices[k].position[3];
            }
        }
        draw();
        rows(target, "gaps-byte-2x-depth");
        give(depth.surface.image);
    }
    for (int n = 0; n < 8; n++) {
        // Any masks, then every way to take samples from alpha, and the first way's samples each alone
        Target target(512, 512, RGBA8, GX2_AA_MODE2X);
        startDraws(target, gapSeeds + 0xCC110031);
        if (!n) for (int i = 0; i < 256; i++) {
            addAny(target, i, 3);
            for (uint32_t k = vertexCount - 3; k < vertexCount; k++) for (float &v : vertices[k].value) v = rnd(256) / 255.0f;
            uint8_t mask[4];
            for (uint8_t &m : mask) m = rnd(256);
            GX2SetAAMask(mask[0], mask[1], mask[2], mask[3]);
            draw();
        }
        else {
            const uint8_t mask = n > 5 ? n - 5 : 0xFF;
            GX2SetAAMask(mask, mask, mask, mask);
            GX2SetAlphaToMask(TRUE, GX2AlphaToMaskMode(n > 5 ? 0 : n - 1));
            for (int i = 0; i < 64; i++) {
                const float a[4] = { 1, 1, 1, i / 64.0f * 1.02f }, b[4] = { 1, 1, 1, (i + 1) / 64.0f * 1.02f };
                const Corner p[4] = { place(target, 0, i * 8, 1, 1, 1, a[3]), place(target, 512, i * 8, 1, 1, 1, b[3]),
                    place(target, 512, i * 8 + 8, 1, 1, 1, b[3]), place(target, 0, i * 8 + 8, 1, 1, 1, a[3]) };
                for (int k : { 0, 1, 2, 0, 2, 3 }) add(p[k]);
            }
            draw();
        }
        GX2SetAAMask(0xFF, 0xFF, 0xFF, 0xFF);
        GX2SetAlphaToMask(FALSE, GX2_ALPHA_TO_MASK_MODE_NON_DITHERED);
        rows(target, !n ? "gaps-byte-2x-mask" : n > 5 ? "gaps-byte-2x-alpha-sample-" + std::to_string(n - 6) : "gaps-byte-2x-alpha-" + std::to_string(n - 1));
    }
}

static const struct { const char *name; GX2SurfaceFormat format; int channels, bytes; } texelKinds[] = {
    { "rgba8", RGBA8, 4, 1 }, { "srgb8", GX2_SURFACE_FORMAT_SRGB_R8_G8_B8_A8, 4, 1 }, { "r8", GX2_SURFACE_FORMAT_UNORM_R8, 1, 1 },
    { "r16", GX2_SURFACE_FORMAT_UNORM_R16, 1, 2 }, { "rg16", GX2_SURFACE_FORMAT_UNORM_R16_G16, 2, 2 }, { "d24", GX2_SURFACE_FORMAT_UNORM_R24_X8, 1, 4 },
    { "r32f", GX2_SURFACE_FORMAT_FLOAT_R32, 1, 4 }, { "rg32f", GX2_SURFACE_FORMAT_FLOAT_R32_G32, 2, 4 }, { "rgba32f", RGBA32F, 4, 4 } };
static const int KINDS = std::size(texelKinds);

static void anyTexels(Image &image, int kind, bool wide) {
    // Any values, little-endian; of floats from 0 to 1, or of any sign and size
    const auto &k = texelKinds[kind];
    for (uint32_t y = 0; y < image.texture.surface.height; y++) for (uint32_t x = 0; x < image.texture.surface.width; x++) {
        uint8_t *p = (uint8_t*)image.texture.surface.image + (y * image.texture.surface.pitch + x) * k.channels * k.bytes;
        for (int c = 0; c < k.channels; c++, p += k.bytes) {
            const uint32_t v = kind < 6 ? rnd() >> (32 - (k.bytes == 1 ? 8 : k.bytes == 2 ? 16 : gapSeeds ? 32 : 24)) : bits(wide ? anyFloat() : (rnd() >> 8) / 16777216.0f);
            for (int i = 0; i < k.bytes; i++) p[i] = v >> (i * 8);
        }
    }
    DCFlushRange(image.texture.surface.image, image.texture.surface.imageSize);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, image.texture.surface.image, image.texture.surface.imageSize);
}

static float borderValue() {
    if (gapSeeds > 0x20000 && rnd(2)) {
        // Right next to where it's rounded to another whole number
        static const int most[] = { 0xFF, 0xFFFF, 0xFFFFFF };
        const int n = most[rnd(3)];
        return float((rnd(n) + 0.5 + (int(rnd(33)) - 16) / 1024.0) / n);
    }
    // Mostly what a color can be, with some that are too large, below 0 or tiny
    const uint32_t pick = rnd(8);
    return pick < 5 ? rnd(4097) / 4096.0f : pick == 5 ? 1 + mantissa(int(rnd(4)) - 2) : pick == 6 ? -mantissa(int(rnd(4)) - 2) : mantissa(-20 + int(rnd(16)));
}

static void checkFormatFilters() {
    {
        // Each of the values that sRGB has, in all channels
        Image image(256, 4, GX2_SURFACE_FORMAT_SRGB_R8_G8_B8_A8);
        for (int y = 0; y < 4; y++) for (int x = 0; x < 256; x++) image.word(x, y) = 0x01010101u * x ^ (y ? 0x5Au << (y * 8 - 8) : 0);
        image.done();
        Target target(256, 4, RGBA32F);
        begin(target);
        drawImage(target, image, texelGroup);
        target.save("gaps-draw-srgb");
        restart();
    }
    for (int kind = 1; kind < KINDS; kind++) for (int n = 0; n < (kind < 6 ? 2 : 4); n++) {
        // Between any two texels in all 64 steps, then between any four at any place
        seed = gapSeeds + 0xCC110040 + kind * 4 + n;
        Image image(128, 128, texelKinds[kind].format), coordinates(256, 256, RGBA32F);
        anyTexels(image, kind, n > 1);
        for (int y = 0; y < 256; y++) for (int x = 0; x < 256; x++) {
            float *v = coordinates.floats(x, y);
            const uint32_t pair = y * 4 + x / 64;
            if (n & 1) for (int k = 0; k < 2; k++) v[k] = rnd(1 << 24) / float(1 << 24);
            else {
                const float along = (pair % 126 + 0.5f + (x & 63) / 64.0f) / 128, beside = (pair / 126 * 7 + 0.5f) / 128;
                v[y & 1] = along;
                v[!(y & 1)] = beside;
            }
        }
        coordinates.done();
        Target target(256, 256, RGBA32F);
        begin(target);
        GX2SetPixelTexture(&image.texture, 1);
        GX2SetPixelSampler(&linear[2], 1);
        drawImage(target, coordinates, lookupGroup);
        target.save(std::string("gaps-filter-") + texelKinds[kind].name + (n & 1 ? "-any" : "-pairs") + (n > 1 ? "-wide" : ""));
        restart();
    }
}

static void checkBorders() {
    // Every way to go past the edge, with borders of any color, without and with filtering
    for (int kind = 0; kind < KINDS; kind++) {
        seed = gapSeeds + 0xCC110070 + kind;
        Image image(16, 16, texelKinds[kind].format);
        anyTexels(image, kind, false);
        Target target(512, 512, RGBA32F);
        startDraws(target, gapSeeds + 0xCC110080 + kind);
        bind(texelGroup);
        for (int part = 0; part < 64; part++) {
            // The last two rows have their channels in another order
            image.texture.compMap = part < 48 ? 0x00010203 : part < 56 ? 0x03020100 : 0x02050004;
            GX2InitTextureRegs(&image.texture);
            GX2SetPixelTexture(&image.texture, 0);
            GX2Sampler s;
            GX2InitSampler(&s, GX2TexClampMode(part & 7), GX2TexXYFilterMode(part >> 3 & 1));
            GX2InitSamplerBorderType(&s, GX2_TEX_BORDER_TYPE_VARIABLE);
            GX2SetPixelSampler(&s, 0);
            float c[4];
            for (float &v : c) v = borderValue();
            waitGpu(); // The color changes at once, even for the draws before
            GX2SetPixelSamplerBorderColor(0, c[0], c[1], c[2], c[3]);
            const float x = (part & 7) * 64, y = (part >> 3) * 64, left = -1 - rnd(1025) / 1024.0f, top = -1 - rnd(1025) / 1024.0f;
            const float from[4] = { left, top, 0, 0 }, to[4] = { left + 4, top + 4, 0, 0 };
            rectangle(target, x, y, x + 64, y + 64, from, to);
            draw();
        }
        target.save(std::string("gaps-draw-border-") + texelKinds[kind].name);
        restart();
    }
    for (int n = 0; n < 2; n++) {
        // Compared with a depth
        const int kind = n ? 6 : 3;
        seed = gapSeeds + 0xCC110090 + n;
        Image image(16, 16, texelKinds[kind].format);
        anyTexels(image, kind, false);
        Target target(512, 512, RGBA32F);
        startDraws(target, gapSeeds + 0xCC110092 + n);
        bind(shadowGroup);
        GX2SetPixelTexture(&image.texture, 0);
        for (int part = 0; part < 64; part++) {
            GX2Sampler s;
            GX2InitSampler(&s, part & 16 ? GX2_TEX_CLAMP_MODE_CLAMP_BORDER : GX2TexClampMode(4 + rnd(4)), GX2TexXYFilterMode(part >> 3 & 1));
            GX2InitSamplerDepthCompare(&s, GX2CompareFunction(part & 7));
            GX2InitSamplerBorderType(&s, GX2_TEX_BORDER_TYPE_VARIABLE);
            GX2SetPixelSampler(&s, 0);
            float c[4];
            for (float &v : c) v = borderValue();
            waitGpu(); // The color changes at once, even for the draws before
            GX2SetPixelSamplerBorderColor(0, c[0], c[1], c[2], c[3]);
            for (int k = 0; k < 8; k++) {
                const float x = (part & 7) * 64, y = (part >> 3) * 64 + k * 8, with = k < 4 ? c[0] + (k - 1) / (gapSeeds > 0x20000 ? 2097152.0f : 4096.0f) : rnd(4097) / 4096.0f;
                const float from[4] = { -0.5f, k / 4.0f - 0.5f, with, 0 }, to[4] = { 1.5f, (k + 1) / 4.0f - 0.5f, with, 0 };
                rectangle(target, x, y, x + 64, y + 8, from, to);
            }
            draw();
        }
        target.save(std::string("gaps-draw-border-depth-") + texelKinds[kind].name);
        restart();
    }
    // Of the vertex shader's samplers, with another one for the pixel shader's of the same number
    Image nearest(32, 32, RGBA8), filtered(64, 16, RGBA8), own(16, 16, RGBA8);
    seed = gapSeeds + 0xCC1100A0;
    for (Image *image : { &nearest, &filtered, &own }) anyTexels(*image, 0, false);
    Target target(512, 512, RGBA32F);
    startDraws(target, gapSeeds + 0xCC1100A1);
    bind(vtexGroup);
    GX2SetVertexTexture(&nearest.texture, 2);
    GX2SetVertexTexture(&filtered.texture, 5);
    GX2SetPixelTexture(&own.texture, 2);
    for (int i = 0; i < 256; i++) {
        addAny(target, i, 6);
        for (uint32_t k = vertexCount - 6; k < vertexCount; k++) for (float &v : vertices[k].value) v = rnd(4097) / 1024.0f - 2;
        waitGpu();
        for (int k = 0; k < 3; k++) {
            GX2Sampler s;
            GX2InitSampler(&s, GX2TexClampMode(4 + rnd(4)), k == 1 ? GX2_TEX_XY_FILTER_MODE_LINEAR : GX2_TEX_XY_FILTER_MODE_POINT);
            GX2InitSamplerBorderType(&s, GX2_TEX_BORDER_TYPE_VARIABLE);
            float c[4];
            for (float &v : c) v = rnd(4097) / 4096.0f;
            if (k == 2) { GX2SetPixelSampler(&s, 2); GX2SetPixelSamplerBorderColor(2, c[0], c[1], c[2], c[3]); }
            else { GX2SetVertexSampler(&s, k ? 5 : 2); GX2SetVertexSamplerBorderColor(k ? 5 : 2, c[0], c[1], c[2], c[3]); }
        }
        draw();
    }
    target.save("gaps-draw-border-vertex");
    restart();
}

static void checkDefaultState() {
    if (!spare) {
        spare = (GX2ContextState*)memalign(GX2_CONTEXT_STATE_ALIGNMENT, sizeof(GX2ContextState));
        GX2SetupContextStateEx(spare, TRUE);
        GX2SetContextState(state);
    }
    // What's left of any state after the default one, by what's drawn with it
    static const char *const names[] = { "defaults", "context-again", "context-others", "context-listed", "context-none", "context-mixed", "context-waited" };
    Words memory;
    auto keepMemory = [&] {
        waitGpu();
        DCInvalidateRange(&state->shadowState, sizeof(state->shadowState));
        for (int reg : { 0x200, 0x205, 0x280, 0x282 }) memory.add(__builtin_bswap32(state->shadowState.context[reg]));
    };
    for (int n = 0; n < (gapSeeds > 0x10000 ? 7 : gapSeeds ? 5 : 2); n++) {
        Target target(512, 512, RGBA32F);
        GX2DepthBuffer depth;
        makeDepth(depth, 512, 512);
        startDraws(target, gapSeeds + 0xCC1100B0 + n);
        GX2ClearDepthStencilEx(&depth, 1.0f, 0x55, GX2_CLEAR_FLAGS_BOTH);
        GX2SetContextState(state);
        GX2SetDepthBuffer(&depth);
        for (int i = 0; i < 256; i++) {
            const int left = (i & 15) * 32, top = (i >> 4) * 32;
            auto compare = [] { return GX2CompareFunction(rnd(8)); };
            auto stencil = [] { return GX2StencilFunction(rnd(8)); };
            BOOL b[12];
            for (BOOL &v : b) any(v);
            // What isn't in the default state, as far as is known
            GX2SetViewport(left, top, 32, 32, 0.0f, 1.0f);
            GX2SetScissor(left + rnd(8), top + rnd(8), 24, 24);
            GX2SetPolygonControl(GX2FrontFace(rnd(2)), b[0], b[1], b[2], GX2_POLYGON_MODE_LINE, GX2_POLYGON_MODE_POINT, b[3], b[4], b[5]);
            GX2SetPolygonOffset(rnd(1 << 20), 1, rnd(1 << 20), 2, 0);
            GX2SetPointSize(rnd(64) / 8.0f, rnd(64) / 8.0f);
            GX2SetPointLimits(rnd(16), rnd(16));
            GX2SetLineWidth(rnd(32) / 8.0f);
            const GX2CompareFunction f[3] = { compare(), compare(), compare() };
            const GX2StencilFunction g[6] = { stencil(), stencil(), stencil(), stencil(), stencil(), stencil() };
            GX2SetDepthStencilControl(b[6], b[7], f[0], b[8], b[9], f[1], g[0], g[1], g[2], f[2], g[3], g[4], g[5]);
            GX2SetStencilMask(rnd() >> 24, rnd() >> 24, rnd() >> 24, rnd() >> 24, rnd() >> 24, rnd() >> 24);
            GX2SetAlphaTest(b[10], compare(), rnd(5) / 4.0f);
            const GX2ChannelMask m = GX2ChannelMask(rnd(3) ? 15 : rnd(16));
            GX2SetTargetChannelMasks(m, m, m, m, m, m, m, m);
            GX2SetAAMask(rnd() >> 24, rnd() >> 24, rnd() >> 24, rnd() >> 24);
            GX2SetRasterizerClipControlHalfZ(TRUE, b[11], rnd(2));
            GX2SetPrimitiveRestartIndex(rnd(8));
            GX2SetDefaultState();
            if (n == 6) keepMemory();
            if (n) {
                // Set after it, and then the context again
                GX2SetPointSize(6, 2);
                GX2SetLineWidth(5);
                GX2SetPolygonControl(GX2_FRONT_FACE_CCW, FALSE, FALSE, TRUE, GX2_POLYGON_MODE_LINE, GX2_POLYGON_MODE_LINE, FALSE, FALSE, FALSE);
                if (n == 6) keepMemory();
                if (n > 1 && (i & 4)) GX2SetContextState(state); // Even when it was already set
                if (n == 6) keepMemory();
                if (n == 2 || n > 4) GX2SetContextState(spare);
                if (n > 4) {
                    // Which the first one shouldn't get
                    GX2SetPointSize(3, 3);
                    GX2SetLineWidth(2);
                }
                if (n == 6) keepMemory();
                if (n == 3) {
                    const void *list;
                    uint32_t size;
                    GX2GetContextStateDisplayList(state, (void*)&list, &size);
                    GX2CallDisplayList(list, size);
                }
                if (n == 4) GX2SetContextState(nullptr);
                GX2SetContextState(state);
                if (n == 6) keepMemory();
                GX2SetDepthOnlyControl(FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS);
            }
            static const int counts[] = { 3, 2, 1, 3 };
            for (int k = 0; k < counts[i & 3]; k++) {
                Corner v;
                values(v.value, vertexCount + 1);
                v.value[3] = rnd(9) / 8.0f;
                for (int axis = 0; axis < 3; axis++) v.position[axis] = axis < 2 ? rnd(385) / 128.0f - 1.5f : rnd(257) / 200.0f - 0.25f;
                v.position[3] = 1;
                add(v);
            }
            static const GX2PrimitiveMode modes[] = { GX2_PRIMITIVE_MODE_TRIANGLES, GX2_PRIMITIVE_MODE_LINES, GX2_PRIMITIVE_MODE_POINTS, GX2_PRIMITIVE_MODE_TRIANGLES };
            draw(modes[i & 3]);
            if (n == 5 && i < 64) keepMemory();
            GX2SetContextState(state);
        }
        begin(target); // Nothing of that is for the ones after
        target.save(std::string("gaps-draw-") + names[n]);
        restart();
        GX2SetDefaultState();
        GX2SetContextState(state);
        give(depth.surface.image);
    }
    if (gapSeeds > 0x10000) memory.save("gaps-context-memory");
    GX2SetupContextStateEx(state, TRUE);
    GX2SetContextState(state);
    // And what the function gives the GPU, which its own lists tell. The simulator has no such list
    Words list;
    uint32_t *words = (uint32_t*)listMemory(0);
    memset(words, 0, LIST);
    DCFlushRange(words, LIST);
#ifndef GUEST_GPU
    GX2BeginDisplayListEx(words, LIST, TRUE);
    GX2SetDefaultState();
    list.add(GX2EndDisplayList(words));
    DCInvalidateRange(words, LIST);
    GX2SetContextState(state);
#else
    list.add(0);
#endif
    for (uint32_t i = 0; i < 1023; i++) list.add(words[i]);
    list.save("gaps-info-defaults");
}

static void checkContexts() {
    // Whether a context's memory gets the default state and what's set after it: of the last one made or not, that something was
    // drawn with or not, and after setting a little or a lot
    Words memory;
    GX2ContextState *const own = state;
    seed = gapSeeds + 0xCC1100C0;
    for (int n = 0; n < 16; n++) {
        GX2ContextState *made[2];
        for (auto &context : made) {
            context = (GX2ContextState*)memalign(GX2_CONTEXT_STATE_ALIGNMENT, sizeof(GX2ContextState));
            GX2SetupContextStateEx(context, TRUE);
        }
        GX2ContextState *with = made[n & 1];
        auto keepMemory = [&] {
            waitGpu();
            DCInvalidateRange(&with->shadowState, sizeof(with->shadowState));
            for (int reg : { 0x200, 0x205, 0x280, 0x282 }) memory.add(__builtin_bswap32(with->shadowState.context[reg]));
        };
        if (n & 2) {
            state = with;
            Target target(64, 64, RGBA32F);
            startDraws(target, seed);
            for (int i = 0; i < 3; i++) add(place(target, rnd(64), rnd(64), 1, 1, 1, 1));
            draw();
            restart();
            state = own;
        }
        if (n & 4) GX2SetContextState(made[!(n & 1)]);
        GX2SetContextState(with);
        for (int i = 0; i < (n & 8 ? 512 : 1); i++) anyState(true, false);
        keepMemory();
        GX2SetDefaultState();
        keepMemory();
        GX2SetPointSize(3, 5);
        keepMemory();
        GX2SetContextState(with);
        keepMemory();
        GX2SetPointSize(7, 9);
        keepMemory();
        GX2SetContextState(nullptr);
        GX2SetLineWidth(3);
        keepMemory();
        GX2SetContextState(own);
        waitGpu();
        for (auto context : made) free(context);
    }
    memory.save("gaps-context-made");
}

static void checkGaps(uint32_t seeds = 0) {
    gapSeeds = seeds;
    loadShader(shadowGroup, check_shadow_gsh);
    loadShader(vtexGroup, check_vtex_gsh);
    for (int i = 0; i < 3; i++) GX2InitSampler(&linear[i], i == 0 ? GX2_TEX_CLAMP_MODE_WRAP : i == 1 ? GX2_TEX_CLAMP_MODE_MIRROR : GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_XY_FILTER_MODE_LINEAR);
    if (gapSeeds > 0x20000) {
        checkContexts();
        checkBorders();
        return;
    }
    checkZeros();
    if (gapSeeds) checkFlatDepths();
    if (gapSeeds < 0x20000) checkFormatFilters();
    checkBorders();
    if (gapSeeds < 0x20000) checkTwoSamples();
    checkDefaultState();
}

// ---------------------------------------------------------------------------------------------------------------------
// Texture formats, all those of GX2 that the renderer doesn't use

enum FormatKind { UNORM, UINT, SNORM, SINT, SRGB, FLOAT };
struct AnyFormat {
    const char *name;
    GX2SurfaceFormat format;
    FormatKind kind;
    int bytes, channels, bits[4]; // Of a texel, or of a block for the compressed ones
    bool drawn; // Whether it can be drawn to
};
static const AnyFormat anyFormats[] = {
    { "rg8", GX2_SURFACE_FORMAT_UNORM_R8_G8, UNORM, 2, 2, { 8, 8 }, true },
    { "r5g6b5", GX2_SURFACE_FORMAT_UNORM_R5_G6_B5, UNORM, 2, 3, { 5, 6, 5 }, true },
    { "rgb5a1", GX2_SURFACE_FORMAT_UNORM_R5_G5_B5_A1, UNORM, 2, 4, { 5, 5, 5, 1 }, true },
    { "rgba4", GX2_SURFACE_FORMAT_UNORM_R4_G4_B4_A4, UNORM, 2, 4, { 4, 4, 4, 4 }, true },
    { "a1bgr5", GX2_SURFACE_FORMAT_UNORM_A1_B5_G5_R5, UNORM, 2, 4, { 5, 5, 5, 1 }, true },
    { "rgb10a2", GX2_SURFACE_FORMAT_UNORM_R10_G10_B10_A2, UNORM, 4, 4, { 10, 10, 10, 2 }, true },
    { "a2bgr10", GX2_SURFACE_FORMAT_UNORM_A2_B10_G10_R10, UNORM, 4, 4, { 10, 10, 10, 2 }, true },
    { "rgba16", GX2_SURFACE_FORMAT_UNORM_R16_G16_B16_A16, UNORM, 8, 4, { 16, 16, 16, 16 }, true },
    { "r8s", GX2_SURFACE_FORMAT_SNORM_R8, SNORM, 1, 1, { 8 }, true },
    { "rg8s", GX2_SURFACE_FORMAT_SNORM_R8_G8, SNORM, 2, 2, { 8, 8 }, true },
    { "rgba8s", GX2_SURFACE_FORMAT_SNORM_R8_G8_B8_A8, SNORM, 4, 4, { 8, 8, 8, 8 }, true },
    { "r16s", GX2_SURFACE_FORMAT_SNORM_R16, SNORM, 2, 1, { 16 }, true },
    { "rg16s", GX2_SURFACE_FORMAT_SNORM_R16_G16, SNORM, 4, 2, { 16, 16 }, true },
    { "rgba16s", GX2_SURFACE_FORMAT_SNORM_R16_G16_B16_A16, SNORM, 8, 4, { 16, 16, 16, 16 }, true },
    { "rgb10a2s", GX2_SURFACE_FORMAT_SNORM_R10_G10_B10_A2, SNORM, 4, 4, { 10, 10, 10, 2 }, true },
    { "r16f", GX2_SURFACE_FORMAT_FLOAT_R16, FLOAT, 2, 1, { 16 }, true },
    { "rg16f", GX2_SURFACE_FORMAT_FLOAT_R16_G16, FLOAT, 4, 2, { 16, 16 }, true },
    { "rgba16f", GX2_SURFACE_FORMAT_FLOAT_R16_G16_B16_A16, FLOAT, 8, 4, { 16, 16, 16, 16 }, true },
    { "r11g11b10f", GX2_SURFACE_FORMAT_FLOAT_R11_G11_B10, FLOAT, 4, 3, { 11, 11, 10 }, true },
    { "d24s8f", GX2_SURFACE_FORMAT_FLOAT_D24_S8, FLOAT, 4, 2, { 24, 8 }, false },
    { "d32s8f", GX2_SURFACE_FORMAT_FLOAT_X8_X24, FLOAT, 8, 2, { 32, 8 }, false },
    { "rg4", GX2_SURFACE_FORMAT_UNORM_R4_G4, UNORM, 1, 2, { 4, 4 }, false },
    { "r8ui", GX2_SURFACE_FORMAT_UINT_R8, UINT, 1, 1, { 8 }, true },
    { "rg8ui", GX2_SURFACE_FORMAT_UINT_R8_G8, UINT, 2, 2, { 8, 8 }, true },
    { "rgba8ui", GX2_SURFACE_FORMAT_UINT_R8_G8_B8_A8, UINT, 4, 4, { 8, 8, 8, 8 }, true },
    { "r16ui", GX2_SURFACE_FORMAT_UINT_R16, UINT, 2, 1, { 16 }, true },
    { "rg16ui", GX2_SURFACE_FORMAT_UINT_R16_G16, UINT, 4, 2, { 16, 16 }, true },
    { "rgba16ui", GX2_SURFACE_FORMAT_UINT_R16_G16_B16_A16, UINT, 8, 4, { 16, 16, 16, 16 }, true },
    { "r32ui", GX2_SURFACE_FORMAT_UINT_R32, UINT, 4, 1, { 32 }, true },
    { "rg32ui", GX2_SURFACE_FORMAT_UINT_R32_G32, UINT, 8, 2, { 32, 32 }, true },
    { "rgba32ui", GX2_SURFACE_FORMAT_UINT_R32_G32_B32_A32, UINT, 16, 4, { 32, 32, 32, 32 }, true },
    { "a2bgr10ui", GX2_SURFACE_FORMAT_UINT_A2_B10_G10_R10, UINT, 4, 4, { 10, 10, 10, 2 }, true },
    { "rgb10a2ui", GX2_SURFACE_FORMAT_UINT_R10_G10_B10_A2, UINT, 4, 4, { 10, 10, 10, 2 }, true },
    { "x24g8ui", GX2_SURFACE_FORMAT_UINT_X24_G8, UINT, 4, 2, { 24, 8 }, false },
    { "g8x24ui", GX2_SURFACE_FORMAT_UINT_G8_X24, UINT, 8, 2, { 32, 8 }, false },
    { "r8i", GX2_SURFACE_FORMAT_SINT_R8, SINT, 1, 1, { 8 }, true },
    { "rg8i", GX2_SURFACE_FORMAT_SINT_R8_G8, SINT, 2, 2, { 8, 8 }, true },
    { "rgba8i", GX2_SURFACE_FORMAT_SINT_R8_G8_B8_A8, SINT, 4, 4, { 8, 8, 8, 8 }, true },
    { "r16i", GX2_SURFACE_FORMAT_SINT_R16, SINT, 2, 1, { 16 }, true },
    { "rg16i", GX2_SURFACE_FORMAT_SINT_R16_G16, SINT, 4, 2, { 16, 16 }, true },
    { "rgba16i", GX2_SURFACE_FORMAT_SINT_R16_G16_B16_A16, SINT, 8, 4, { 16, 16, 16, 16 }, true },
    { "r32i", GX2_SURFACE_FORMAT_SINT_R32, SINT, 4, 1, { 32 }, true },
    { "rg32i", GX2_SURFACE_FORMAT_SINT_R32_G32, SINT, 8, 2, { 32, 32 }, true },
    { "rgba32i", GX2_SURFACE_FORMAT_SINT_R32_G32_B32_A32, SINT, 16, 4, { 32, 32, 32, 32 }, true },
    { "rgb10a2i", GX2_SURFACE_FORMAT_SINT_R10_G10_B10_A2, SINT, 4, 4, { 10, 10, 10, 2 }, true },
    { "bc1", GX2_SURFACE_FORMAT_UNORM_BC1, UNORM, 8, 4, {}, false }, { "bc2", GX2_SURFACE_FORMAT_UNORM_BC2, UNORM, 16, 4, {}, false },
    { "bc3", GX2_SURFACE_FORMAT_UNORM_BC3, UNORM, 16, 4, {}, false }, { "bc4", GX2_SURFACE_FORMAT_UNORM_BC4, UNORM, 8, 1, {}, false },
    { "bc5", GX2_SURFACE_FORMAT_UNORM_BC5, UNORM, 16, 2, {}, false }, { "bc4s", GX2_SURFACE_FORMAT_SNORM_BC4, SNORM, 8, 1, {}, false },
    { "bc5s", GX2_SURFACE_FORMAT_SNORM_BC5, SNORM, 16, 2, {}, false }, { "bc1srgb", GX2_SURFACE_FORMAT_SRGB_BC1, SRGB, 8, 4, {}, false },
    { "bc2srgb", GX2_SURFACE_FORMAT_SRGB_BC2, SRGB, 16, 4, {}, false }, { "bc3srgb", GX2_SURFACE_FORMAT_SRGB_BC3, SRGB, 16, 4, {}, false } };
// And how those that were already read or drawn to are drawn to and blended in
static const AnyFormat knownFormats[] = {
    { "r8", GX2_SURFACE_FORMAT_UNORM_R8, UNORM, 1, 1, { 8 }, true }, { "srgb8", GX2_SURFACE_FORMAT_SRGB_R8_G8_B8_A8, SRGB, 4, 4, { 8, 8, 8, 8 }, true },
    { "r16", GX2_SURFACE_FORMAT_UNORM_R16, UNORM, 2, 1, { 16 }, true }, { "rg16", GX2_SURFACE_FORMAT_UNORM_R16_G16, UNORM, 4, 2, { 16, 16 }, true },
    { "r32f", GX2_SURFACE_FORMAT_FLOAT_R32, FLOAT, 4, 1, { 32 }, true }, { "rg32f", GX2_SURFACE_FORMAT_FLOAT_R32_G32, FLOAT, 8, 2, { 32, 32 }, true },
    { "rgba32f", RGBA32F, FLOAT, 16, 4, { 32, 32, 32, 32 }, true } };
static const GX2SurfaceFormat RGBA32UI = GX2_SURFACE_FORMAT_UINT_R32_G32_B32_A32;

static bool isWhole(const AnyFormat &f) { return f.kind == UINT || f.kind == SINT; }
static bool isBlocks(const AnyFormat &f) { return !f.bits[0]; }

static bool moreFormats(int run = 3) { return int(gapSeeds >> 16) >= run - 1; } // Later runs have what the ones before left out

static void fillAny(Image &image, const AnyFormat &f) {
    // Every value of each 16 bits when there's room, in another order for each, and then any
    const GX2Surface &s = image.texture.surface;
    const uint32_t block = isBlocks(f) ? 4 : 1, width = s.width / block, height = s.height / block, pitch = s.imageSize / height / f.bytes;
    const uint32_t odd[] = { 1, 40503, 25173, 13849, 30011, 9377, 52429, 60493 };
    for (uint32_t y = 0; y < height; y++) for (uint32_t x = 0; x < width; x++) {
        uint8_t *p = (uint8_t*)s.image + (y * pitch + x) * f.bytes;
        for (int k = 0; k * 2 < f.bytes; k++) {
            uint32_t v = (y * width + x) * odd[k];
            if (width * height < 65536 || f.bits[0] == 32) v = rnd() >> 16;
            p[k * 2] = v;
            if (f.bytes > 1) p[k * 2 + 1] = v >> 8;
        }
        if (block > 1 && rnd(4) == 0) for (int half = 0; half * 8 < f.bytes; half++) {
            // Colors that are close to each other or the same
            uint8_t *c = p + half * 8;
            const uint32_t v = (c[0] | c[1] << 8) + rnd(64) - 32;
            if (f.channels < 4) c[1] = c[0] + rnd(9) - 4;
            else if (half * 8 + 8 == f.bytes) { c[2] = v; c[3] = v >> 8; }
        }
        if (f.kind == FLOAT && f.bits[0] == 32) {
            // From 0 to 1, or any
            const uint32_t v = bits(y & 1 ? anyFloat() : (rnd() >> 8) / 16777216.0f);
            for (int i = 0; i < 4; i++) p[i] = v >> (i * 8);
        }
    }
    DCFlushRange(s.image, s.imageSize);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, s.image, s.imageSize);
}

static void lessFloats(Image &image, const AnyFormat &f) {
    // Small floats without infinities, whose sums are what's looked at; every other row is from 0 to 1
    const GX2Surface &s = image.texture.surface;
    for (uint32_t y = 0; y < s.height; y++) for (uint32_t x = 0; x < s.width; x++) {
        uint8_t *p = (uint8_t*)s.image + (y * s.pitch + x) * f.bytes;
        uint64_t word = 0;
        for (int k = 0, at = 0; k < f.channels; at += f.bits[k++]) {
            const int mantissa = f.bits[k] == 16 ? 10 : f.bits[k] - 5, sign = f.bits[k] == 16 && !(y & 4) ? rnd(2) : 0;
            const uint64_t v = rnd(1 << mantissa) | (y & 4 ? 9 + rnd(6) : 1 + rnd(30)) << mantissa | sign << 15;
            word |= v << at;
        }
        for (int i = 0; i < f.bytes; i++) p[i] = word >> (i * 8);
    }
    DCFlushRange(s.image, s.imageSize);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, s.image, s.imageSize);
}
static void fillFiltered(Image &image, const AnyFormat &f) {
    if (f.kind == FLOAT && f.bits[0] <= 16) lessFloats(image, f);
    else fillAny(image, f);
}

// A copy of a texture in tiles, which the GPU needs for compressed ones: in rows it reads other blocks, and stops when it filters
struct Tiled {
    GX2Texture texture;
    Tiled(Image &from) : texture(from.texture) {
        texture.surface = describe(from.texture.surface.width, from.texture.surface.height, from.texture.surface.format, GX2_SURFACE_USE_TEXTURE, GX2_TILE_MODE_DEFAULT);
        allocate(texture.surface);
        GX2CopySurface(&from.texture.surface, 0, 0, &texture.surface, 0, 0);
        GX2SetContextState(state);
        GX2Invalidate(GX2InvalidateMode(GX2_INVALIDATE_MODE_COLOR_BUFFER | GX2_INVALIDATE_MODE_TEXTURE), texture.surface.image, texture.surface.imageSize);
        waitGpu();
        GX2InitTextureRegs(&texture);
    }
    ~Tiled() { give(texture.surface.image); }
    Tiled(const Tiled&) = delete;
};

static void drawTiled(Target &target, Image &image, const AnyFormat &f) {
    if (!isBlocks(f)) { begin(target); return drawImage(target, image, texelGroup); }
    const Tiled tiled(image);
    const GX2Texture rows = image.texture;
    image.texture = tiled.texture;
    begin(target);
    drawImage(target, image, texelGroup);
    waitGpu();
    image.texture = rows;
}

static void checkFormatTexels() {
    // How large they are as rows, which the simulator has to tell, and tiled, which it only has as rows
    Words sizes, tiled;
    for (const AnyFormat &f : anyFormats) for (int mode = 0; mode < 2; mode++) for (uint32_t size : { 1, 5, 64, 100, 257 }) {
        GX2Surface s = describe(size, size + 3, f.format, GX2_SURFACE_USE_TEXTURE, mode ? GX2_TILE_MODE_DEFAULT : GX2_TILE_MODE_LINEAR_ALIGNED);
        GX2CalcSurfaceSizeAndAlignment(&s);
        (mode ? tiled : sizes).all(f.format, s.imageSize, s.alignment, s.pitch, s.tileMode);
    }
    // And of what multisampled ones need besides, which more things may matter for
    Words aux;
    seed = gapSeeds + 0xCD110080;
    for (int i = 0; i < 256; i++) {
        static const AnyFormat *const some[] = { &anyFormats[0], &anyFormats[1], &anyFormats[7], &anyFormats[10], &anyFormats[17] };
        const uint32_t large = i & 32 ? 48 : 2048, width = 1 + rnd(large), height = 1 + rnd(large);
        GX2ColorBuffer color = {};
        color.surface = describe(width, height, i & 1 ? RGBA8 : some[i % 5]->format, GX2_SURFACE_USE_COLOR_BUFFER, GX2_TILE_MODE_DEFAULT,
            i & 64 ? GX2_AA_MODE2X : GX2_AA_MODE4X);
        GX2CalcSurfaceSizeAndAlignment(&color.surface);
        color.viewNumSlices = 1;
        uint32_t size = 0, alignment = 0;
        GX2CalcColorBufferAuxInfo(&color, &size, &alignment);
        aux.all(width, height, color.surface.format, color.surface.imageSize, color.surface.alignment, color.surface.pitch, color.surface.tileMode, size, alignment);
    }
    aux.save("fmts-aux-sizes");
    sizes.save("fmts-sizes");
    tiled.save("fmts-tiled");
    for (const AnyFormat &f : anyFormats) {
        const uint32_t size = isBlocks(f) ? 512 : 256;
        seed = gapSeeds + 0xCD110000 + (&f - anyFormats);
        Image image(size, size, f.format);
        fillAny(image, f);
        const GX2SurfaceFormat to = isWhole(f) ? RGBA32UI : !isBlocks(f) || f.channels == 4 ? RGBA32F : f.channels == 1 ? GX2_SURFACE_FORMAT_FLOAT_R32 : GX2_SURFACE_FORMAT_FLOAT_R32_G32;
        Target target(size, size, to);
        drawTiled(target, image, f);
        target.save(std::string("fmts-texel-") + f.name);
        restart();
    }
}

static void checkAnyFilters() {
    for (const AnyFormat &f : anyFormats) for (int n = 0; n < 2 && !isWhole(f); n++) {
        // Between two texels in all 64 steps, then between any four at any place
        seed = gapSeeds + 0xCD110100 + (&f - anyFormats) * 2 + n;
        Image image(128, 128, f.format), coordinates(256, 128, RGBA32F);
        fillFiltered(image, f);
        for (int y = 0; y < 128; y++) for (int x = 0; x < 256; x++) {
            float *v = coordinates.floats(x, y);
            const uint32_t pair = y * 4 + x / 64;
            if (n) for (int k = 0; k < 2; k++) v[k] = rnd(1 << 24) / float(1 << 24);
            else {
                v[y & 1] = (pair % 126 + 0.5f + (x & 63) / 64.0f) / 128;
                v[!(y & 1)] = (pair / 126 * 7 + 0.5f) / 128;
            }
        }
        coordinates.done();
        std::unique_ptr<Tiled> tiled(isBlocks(f) ? new Tiled(image) : nullptr);
        Target target(256, 128, RGBA32F);
        begin(target);
        GX2SetPixelTexture(tiled ? &tiled->texture : &image.texture, 1);
        GX2SetPixelSampler(&linear[2], 1);
        drawImage(target, coordinates, lookupGroup);
        target.save(std::string("fmts-filter-") + f.name + (n ? "-any" : "-pairs"));
        restart();
    }
}

static void anySpecials(Image &image, const AnyFormat &f) {
    // Floats of any kind, half of them infinite, not a number, 0 with a sign or not, the largest or the smallest ones
    const GX2Surface &s = image.texture.surface;
    for (uint32_t y = 0; y < s.height; y++) for (uint32_t x = 0; x < s.width; x++) {
        uint8_t *p = (uint8_t*)s.image + (y * s.pitch + x) * f.bytes;
        const uint32_t numbers = rnd(4); // Whether there are only numbers near each other
        for (int k = 0, at = 0; k < f.channels; at += f.bits[k++]) {
            const int size = f.bits[k], powers = size == 32 ? 8 : 5, rest = size == 32 ? 23 : size == 16 ? 10 : size - 5;
            const uint32_t most = (1u << powers) - 1, any = rnd() >> 4 & ((1u << rest) - 1), pick = rnd(8);
            uint32_t v = (most / 2 - 3 + rnd(6)) << rest | any;
            if (pick == 0) v = 0;
            if (pick == 1 && !numbers) v = most << rest;
            if (pick == 2 && !numbers) v = most << rest | any;
            if (pick == 3) v = rnd(2) ? any : 1; // Too small to have all their bits
            if (pick == 4) v = (most - 1) << rest | (rnd(2) ? any : (1u << rest) - 1);
            if (size >= 16 && rnd(2)) v |= 1u << (size - 1);
            for (int i = 0; i < size; i++) {
                uint8_t &to = p[(at + i) >> 3];
                to = (to & ~(1 << ((at + i) & 7))) | ((v >> i & 1) << ((at + i) & 7));
            }
        }
    }
    DCFlushRange(s.image, s.imageSize);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, s.image, s.imageSize);
}

static void checkAnySpecials() {
    // Infinities and the like, filtered: every other row between two texels only, with all 64 steps
    std::vector<AnyFormat> formats(std::begin(anyFormats), std::end(anyFormats));
    formats.insert(formats.end(), std::begin(knownFormats), std::end(knownFormats));
    for (const AnyFormat &f : formats) {
        if (f.kind != FLOAT || (f.bits[0] != 32 && f.bits[0] > 16) || (f.channels > 1 && f.bits[1] == 8)) continue; // Not depths
        seed = gapSeeds + 0xCD110D00 + (&f - formats.data());
        Image image(128, 128, f.format), coordinates(256, 256, RGBA32F);
        anySpecials(image, f);
        for (int y = 0; y < 256; y++) for (int x = 0; x < 256; x++) {
            float *v = coordinates.floats(x, y);
            for (int k = 0; k < 2; k++) v[k] = (rnd(126) + 0.5f + rnd(64) / 64.0f) / 128;
            if (y & 1) v[y >> 1 & 1] = (rnd(126) + 0.5f) / 128;
        }
        coordinates.done();
        Target target(256, 256, RGBA32F);
        begin(target);
        GX2SetPixelTexture(&image.texture, 1);
        GX2SetPixelSampler(&linear[2], 1);
        drawImage(target, coordinates, lookupGroup);
        target.save(std::string("fmts-filter-") + f.name + "-special");
        restart();
    }
}

static void checkAnyBorders() {
    std::vector<AnyFormat> formats(std::begin(anyFormats), std::end(anyFormats));
    const int pages = moreFormats(5) ? 4 : 1; // With any order in all of them
    if (pages > 1) formats.insert(formats.end(), std::begin(knownFormats), std::end(knownFormats));
    for (const AnyFormat &f : formats) for (int compares = 0; compares < 2; compares++) for (int page = 0; page < pages; page++) {
        // Borders of any color without and with filtering, and channels in another order; then compared with a depth
        if (compares && f.format != GX2_SURFACE_FORMAT_FLOAT_X8_X24) continue; // The console doesn't compare the others
        const int number = &f - formats.data();
        seed = gapSeeds + 0xCD110200 + number + compares * 128 + page * 4096;
        Image image(16, 16, f.format);
        fillFiltered(image, f);
        std::unique_ptr<Tiled> tiled(isBlocks(f) ? new Tiled(image) : nullptr);
        GX2Texture &texture = tiled ? tiled->texture : image.texture;
        Target target(128, 128, isWhole(f) ? RGBA32UI : RGBA32F);
        startDraws(target, gapSeeds + 0xCD110300 + number + compares * 128 + page * 4096);
        bind(compares ? shadowGroup : texelGroup);
        for (int part = 0; part < 64; part++) {
            texture.compMap = compares || part < 40 ? 0x00010203 : part < 56 ? 0x03020100 : 0x02050004;
            if (moreFormats() && !compares && (part >= 40 || pages > 1)) for (int k = 0; k < 4; k++) texture.compMap = texture.compMap << 8 | rnd(6);
            GX2InitTextureRegs(&texture);
            GX2SetPixelTexture(&texture, 0);
            GX2Sampler s;
            GX2InitSampler(&s, GX2TexClampMode(compares ? 4 + rnd(4) : part & 7), GX2TexXYFilterMode(isWhole(f) ? 0 : part >> 3 & 1));
            GX2InitSamplerBorderType(&s, GX2_TEX_BORDER_TYPE_VARIABLE);
            if (compares) GX2InitSamplerDepthCompare(&s, GX2CompareFunction(part & 7));
            GX2SetPixelSampler(&s, 0);
            float c[4];
            for (float &v : c) v = isWhole(f) && rnd(2) ? bits(rnd() >> rnd(32)) : borderValue();
            waitGpu(); // The color changes at once, even for the draws before
            GX2SetPixelSamplerBorderColor(0, c[0], c[1], c[2], c[3]);
            const float x = (part & 7) * 16, y = (part >> 3) * 16, left = -1 - rnd(1025) / 1024.0f, top = -1 - rnd(1025) / 1024.0f;
            for (int k = 0; k < (compares ? 8 : 1); k++) {
                const float with = !compares ? 0 : k < 3 ? c[0] : f.kind == FLOAT && f.bits[0] == 24 ? float(rnd() >> 8) : rnd(4097) / 2048.0f - (f.kind == UNORM ? 0.5f : 1);
                const float high = compares ? 2 : 16, from[4] = { left, top + k * high / 8, with, 0 }, to[4] = { left + 4, top + (k + 1) * high / 8, with, 0 };
                rectangle(target, x, y + k * high, x + 16, y + (k + 1) * high, from, to);
            }
            draw();
        }
        target.save(std::string(compares ? "fmts-compare" : "fmts-border") + (page ? std::to_string(page) : "") + "-" + f.name);
        restart();
    }
}

static void checkAnyOrders() {
    // A pixel of the border for each order a texture's channels can be in, with 0 and 1 too. The last ones are drawn in another order,
    // to tell whether that matters
    std::vector<AnyFormat> formats(std::begin(anyFormats), std::end(anyFormats));
    formats.insert(formats.end(), std::begin(knownFormats), std::end(knownFormats));
    formats.push_back({ "d24s8", GX2_SURFACE_FORMAT_UNORM_R24_X8, UNORM, 4, 2, { 24, 8 }, false });
    formats.push_back({ "rgba8", RGBA8, UNORM, 4, 4, { 8, 8, 8, 8 }, false });
    formats.push_back({ "rgba8again", RGBA8, UNORM, 4, 4, { 8, 8, 8, 8 }, false });
    seed = gapSeeds + 0xCD110A00;
    for (const AnyFormat &f : formats) {
        Image image(16, 16, f.format);
        std::unique_ptr<Tiled> tiled(isBlocks(f) ? new Tiled(image) : nullptr);
        GX2Texture &texture = tiled ? tiled->texture : image.texture;
        Target target(64, 36, isWhole(f) ? RGBA32UI : RGBA32F);
        startDraws(target, 0);
        bind(texelGroup);
        GX2Sampler s;
        GX2InitSampler(&s, GX2_TEX_CLAMP_MODE_CLAMP_BORDER, GX2_TEX_XY_FILTER_MODE_POINT);
        GX2InitSamplerBorderType(&s, GX2_TEX_BORDER_TYPE_VARIABLE);
        GX2SetPixelSampler(&s, 0);
        waitGpu();
        float c[] = { 0.125f, 0.375f, 0.625f, 0.875f };
        if (moreFormats(5)) for (float &v : c) v = isWhole(f) && rnd(2) ? bits(rnd() >> rnd(32)) : borderValue();
        GX2SetPixelSamplerBorderColor(0, c[0], c[1], c[2], c[3]);
        for (uint32_t i = 0; i < 1296; i++) {
            const uint32_t n = &f == &formats.back() ? i * 577 % 1296 : i;
            texture.compMap = n / 216 << 24 | n / 36 % 6 << 16 | n / 6 % 6 << 8 | n % 6;
            GX2InitTextureRegs(&texture);
            GX2SetPixelTexture(&texture, 0);
            const float x = n % 36, y = n / 36, at[4] = { -3, -3, 0, 0 };
            rectangle(target, x, y, x + 1, y + 1, at, at);
            draw();
        }
        target.save(std::string("fmts-orders-") + f.name);
        restart();
    }
}

static float nearLevel(const AnyFormat &f, int k, int size) {
    // Any value for a target's channel, many right next to where they turn into the next one it has
    const int bits = f.bits[std::min(k, f.channels - 1)];
    if (f.kind == FLOAT) {
        if (rnd(8) == 0) { static const float some[] = { 0, -0.0f, INFINITY, -INFINITY, NAN, 65504, 65520, 1e-6f }; return some[rnd(8)]; }
        const int mantissas = bits == 32 ? 23 : bits == 16 ? 10 : bits - 5, e = int(rnd(44)) - 26;
        const float v = mantissa(e);
        if (rnd(2)) return rnd(2) ? -v : v;
        // Halfway between two, or a bit off
        const double whole = floor(ldexp(v, mantissas - e)), off = rnd(2) ? 0 : (int(rnd(3)) - 1) * ldexp(1, mantissas - 1 - int(rnd(23)));
        return float(ldexp(whole + 0.5 + off / 4096, e - mantissas) * (rnd(2) ? -1 : 1));
    }
    const uint32_t most = uint32_t((uint64_t(1) << (f.kind == SNORM ? bits - 1 : bits)) - 1);
    double at = (rnd(most) + 0.5) / most;
    static const double widths[] = { 0.25, 0.01, 0.001, 0.0001 };
    if (f.kind == SRGB && k < 3) at = at <= 0.04045 ? at / 12.92 : pow((at + 0.055) / 1.055, 2.4);
    at *= 1 + (int(rnd(2049)) - 1024) / 1024.0 * widths[rnd(size)] / (f.kind == SRGB ? 32 : at * most);
    if (rnd(32) == 0) at = rnd(2049) / 512.0 - 1.5; // Past both ends
    if (moreFormats() && f.kind == SRGB && k < 3 && rnd(8) == 0) at = rnd(100 * 256) / 256.0 / 32768; // The lowest levels aren't where the curve has them
    return float(f.kind == SNORM && rnd(2) ? -at : at);
}

static void anyColors(Image &image, const AnyFormat &f) {
    for (uint32_t y = 0; y < image.texture.surface.height; y++) for (uint32_t x = 0; x < image.texture.surface.width; x++) {
        float *v = image.floats(x, y);
        for (int k = 0; k < 4; k++) {
            if (!isWhole(f)) { v[k] = nearLevel(f, k, 4); continue; }
            // Numbers that fit and not, or the bits of floats
            const uint32_t any = rnd(), sign = rnd(2), size = rnd(33), pick = rnd(8);
            uint32_t n = size ? any >> (32 - size) : 0;
            if (sign) n = -n;
            if (!pick) n = bits(rnd(1025) / 256.0f - 1);
            memcpy(&v[k], &n, 4);
        }
    }
    if (isWhole(f)) image.texture.surface.format = RGBA32F; // Only for its bytes to be swapped
    image.done();
    if (isWhole(f)) image.texture.surface.format = RGBA32UI;
}

static void blendedColors(Image &image, const AnyFormat &f, int special = 0) {
    for (uint32_t y = 0; y < image.texture.surface.height; y++) for (uint32_t x = 0; x < image.texture.surface.width; x++) {
        float *v = image.floats(x, y);
        const int size = special == 2 ? int(rnd(200)) - 100 : 0;
        for (int k = 0; k < 4; k++) {
            const bool wide = f.kind == FLOAT && (y & 1) && k < 3;
            v[k] = wide ? mantissa(int(rnd(12)) - 8) : rnd(4) ? rnd(256) / 255.0f : rnd(1 << 24) / 16777216.0f;
            if (f.kind == SNORM || f.kind == FLOAT) if (rnd(4) == 0) v[k] = -v[k];
            if (special == 2) {
                // Of any size, but not too far from each other, which is how much of the smaller ones counts
                const int e = f.bits[0] == 32 ? std::min(std::max(size + int(rnd(121)) - 60, -126), 127) : int(rnd(76)) - 40;
                v[k] = mantissa(e);
                if (rnd(2)) v[k] = -v[k];
                continue;
            }
            if (!special || rnd(4)) continue;
            static const float some[] = { 0, 1, INFINITY, NAN, 65504, 3e38f, 1e-40f, 2e-38f };
            v[k] = some[rnd(8)];
            if (rnd(2)) v[k] = -v[k];
        }
    }
    image.done();
}

static float nearEdge(bool within) {
    // What's taken from 1 to blend, where the rule for how it's cut changes, or a bit off by any amount
    static const float edges[] = { 0.5f, 0.25f, 0.75f, 1, 1.5f, 2, 3, 4, 5, 8, -0.5f, -1, -2, -3 };
    const float v = edges[rnd(4) ? (within ? 0 : rnd(2) * 6) : rnd(within ? 3 : 14)];
    const int off = int(rnd(2049)) - 1024, size = rnd(14);
    return rnd(4) ? v * (1 + ldexpf(off, -11 - size)) : v;
}

static void edgeColors(Image &image, const AnyFormat &f) {
    for (uint32_t y = 0; y < image.texture.surface.height; y++) for (uint32_t x = 0; x < image.texture.surface.width; x++) {
        float *v = image.floats(x, y);
        for (int k = 0; k < 4; k++) {
            const bool within = f.kind != FLOAT;
            v[k] = rnd(2) ? nearEdge(within) : mantissa(within ? -1 - int(rnd(12)) : int(rnd(f.bits[0] == 32 ? 60 : 24)) - (f.bits[0] == 32 ? 34 : 14));
            if (f.kind == SNORM || f.kind == FLOAT) if (rnd(4) == 0) v[k] = -v[k];
        }
    }
    image.done();
}

static float anyConstant() {
    // Of any size, or what isn't a number that can be multiplied
    static const float some[] = { 0, -0.0f, 1, -1, INFINITY, -INFINITY, NAN, 1e-40f };
    const uint32_t pick = rnd(16);
    const float v = pick < 2 ? some[rnd(8)] : pick < 8 ? nearEdge(false) : mantissa(pick < 14 ? int(rnd(8)) - 4 : int(rnd(80)) - 40);
    return rnd(2) ? -v : v;
}

static void anyBlends(Target &target, Image &above, bool inverses = false, bool constants = false) {
    // An image over a target, blended in another way in each of 64 parts. Most take a factor from 1 with inverses, or the constant,
    // which can be anything then
    bind(texelGroup);
    GX2SetPixelTexture(&above.texture, 0);
    GX2SetPixelSampler(&samplers[2], 0);
    for (int i = 0; i < 64; i++) {
        static const GX2BlendMode modes[] = { GX2_BLEND_MODE_ZERO, GX2_BLEND_MODE_ONE, GX2_BLEND_MODE_SRC_COLOR, GX2_BLEND_MODE_INV_SRC_COLOR,
            GX2_BLEND_MODE_SRC_ALPHA, GX2_BLEND_MODE_INV_SRC_ALPHA, GX2_BLEND_MODE_DST_ALPHA, GX2_BLEND_MODE_INV_DST_ALPHA, GX2_BLEND_MODE_DST_COLOR,
            GX2_BLEND_MODE_INV_DST_COLOR, GX2_BLEND_MODE_BLEND_FACTOR, GX2_BLEND_MODE_INV_BLEND_FACTOR };
        static const GX2BlendCombineMode ways[] = { GX2_BLEND_COMBINE_MODE_ADD, GX2_BLEND_COMBINE_MODE_SUB, GX2_BLEND_COMBINE_MODE_REV_SUB,
            GX2_BLEND_COMBINE_MODE_MIN, GX2_BLEND_COMBINE_MODE_MAX };
        GX2BlendMode m[4];
        for (GX2BlendMode &mode : m) mode = modes[inverses && rnd(4) ? 3 + rnd(5) * 2 : rnd(12)];
        const GX2BlendCombineMode a = ways[rnd(inverses ? 3 : 5)], b = ways[rnd(inverses ? 3 : 5)];
        float c[4];
        for (float &v : c) v = constants ? anyConstant() : inverses && rnd(2) ? nearEdge(true) : rnd(257) / 256.0f;
        if (constants) m[rnd(2)] = m[2 + rnd(2)] = modes[10 + rnd(2)];
        GX2SetBlendConstantColor(c[0], c[1], c[2], c[3]);
        GX2SetBlendControl(GX2_RENDER_TARGET_0, m[0], m[1], a, rnd(2), m[2], m[3], b);
        const float x = i & 7, y = i >> 3, from[4] = { x / 8, y / 8, 0, 0 }, to[4] = { (x + 1) / 8, (y + 1) / 8, 0, 0 };
        rectangle(target, x * 32, y * 32, x * 32 + 32, y * 32 + 32, from, to);
        draw();
    }
}

static void checkAnyInverses(const AnyFormat &f, int number) {
    // Blended with factors that are one minus another, mostly right next to where the rule for them changes
    for (int page = 0; page < (f.kind == FLOAT ? 4 : 1); page++) {
        seed = gapSeeds + 0xCD110B00 + number + page * 64;
        Image below(256, 256, RGBA32F), above(256, 256, RGBA32F);
        edgeColors(below, f);
        edgeColors(above, f);
        Target target(256, 256, f.format, GX2_AA_MODE1X, true);
        begin(target);
        clear(target);
        drawImage(target, below, texelGroup);
        GX2SetColorControl(GX2_LOGIC_OP_COPY, 1, FALSE, TRUE);
        anyBlends(target, above, true);
        GX2SetBlendControl(GX2_RENDER_TARGET_0, GX2_BLEND_MODE_ONE, GX2_BLEND_MODE_ZERO, GX2_BLEND_COMBINE_MODE_ADD, FALSE, GX2_BLEND_MODE_ONE, GX2_BLEND_MODE_ZERO,
            GX2_BLEND_COMBINE_MODE_ADD);
        rows(target, "fmts-inverse" + std::to_string(page) + "-" + f.name);
    }
}

static void checkAnyConstants(const AnyFormat &f, int number) {
    seed = gapSeeds + 0xCD110C00 + number;
    Image below(256, 256, RGBA32F), above(256, 256, RGBA32F);
    blendedColors(below, f);
    blendedColors(above, f);
    Target target(256, 256, f.format, GX2_AA_MODE1X, true);
    begin(target);
    clear(target);
    drawImage(target, below, texelGroup);
    GX2SetColorControl(GX2_LOGIC_OP_COPY, 1, FALSE, TRUE);
    anyBlends(target, above, false, true);
    GX2SetBlendControl(GX2_RENDER_TARGET_0, GX2_BLEND_MODE_ONE, GX2_BLEND_MODE_ZERO, GX2_BLEND_COMBINE_MODE_ADD, FALSE, GX2_BLEND_MODE_ONE, GX2_BLEND_MODE_ZERO,
        GX2_BLEND_COMBINE_MODE_ADD);
    rows(target, std::string("fmts-constant-") + f.name);
}

static void checkAnyTargets(const AnyFormat &f, int number) {
    const uint32_t bytes = f.bytes;
    auto save = [&](Target &target, const std::string &kind) { target.save("fmts-" + kind + "-" + f.name); };
    auto words = [&](Target &target, std::vector<uint8_t> &to, int x, int y) {
        const uint8_t *p = (const uint8_t*)target.buffer.surface.image + (y * target.buffer.surface.pitch + x) * bytes;
        to.insert(to.end(), p, p + bytes);
    };
    if (strcmp(f.name, "r32f") && strcmp(f.name, "rg32f") && strcmp(f.name, "rgba32f")) {
        // Drawn as they are
        seed = gapSeeds + 0xCD110400 + number;
        Image input(256, 256, isWhole(f) ? RGBA32UI : RGBA32F);
        anyColors(input, f);
        Target target(256, 256, f.format);
        begin(target);
        clear(target);
        drawImage(target, input, texelGroup);
        save(target, "write");
        restart();
    }
    {
        // Cleared
        std::vector<uint8_t> list;
        seed = gapSeeds + 0xCD110500 + number;
        Target target(64, 64, f.format);
        for (int i = 0; i < 32; i++) {
            float c[4];
            for (int k = 0; k < 4; k++) c[k] = !isWhole(f) ? nearLevel(f, k, 3) : i < 16 ? float(int(rnd(600)) - 150) : bits(rnd() >> rnd(32));
            begin(target);
            GX2ClearColor(&target.buffer, c[0], c[1], c[2], c[3]);
            target.finish();
            words(target, list, 7, 5);
        }
        GX2SetContextState(state);
        record(std::string("fmts-clear-") + f.name, list.data(), list.size());
    }
    if (isWhole(f)) return;
    for (int kind = 0; kind < (f.kind != FLOAT || !moreFormats() ? 3 : moreFormats(4) ? 5 : 4); kind++) {
        // Blended by alpha, added, and then in any way, also with infinities and the like, and any size
        seed = gapSeeds + 0xCD110600 + number * 4 + kind;
        Image below(256, 256, RGBA32F), above(256, 256, RGBA32F);
        if (kind > 2) seed = gapSeeds + 0xCD110800 + number + (kind - 3) * 64;
        blendedColors(below, f, std::max(kind - 2, 0));
        blendedColors(above, f, std::max(kind - 2, 0));
        // In tiles: with less than 32 bits a pixel, the console loses some of what's blended in rows
        Target target(256, 256, f.format, GX2_AA_MODE1X, true);
        begin(target);
        clear(target);
        drawImage(target, below, texelGroup);
        GX2SetColorControl(GX2_LOGIC_OP_COPY, 1, FALSE, TRUE);
        if (kind < 2) {
            GX2SetBlendControl(GX2_RENDER_TARGET_0, kind ? GX2_BLEND_MODE_ONE : GX2_BLEND_MODE_SRC_ALPHA, kind ? GX2_BLEND_MODE_ONE : GX2_BLEND_MODE_INV_SRC_ALPHA,
                GX2_BLEND_COMBINE_MODE_ADD, FALSE, GX2_BLEND_MODE_ONE, GX2_BLEND_MODE_ZERO, GX2_BLEND_COMBINE_MODE_ADD);
            drawImage(target, above, texelGroup);
        }
        else {
            anyBlends(target, above);
        }
        GX2SetBlendControl(GX2_RENDER_TARGET_0, GX2_BLEND_MODE_ONE, GX2_BLEND_MODE_ZERO, GX2_BLEND_COMBINE_MODE_ADD, FALSE, GX2_BLEND_MODE_ONE, GX2_BLEND_MODE_ZERO,
            GX2_BLEND_COMBINE_MODE_ADD);
        rows(target, std::string("fmts-") + (kind == 0 ? "alpha" : kind == 1 ? "added" : kind == 2 ? "blend" : kind == 3 ? "special" : "wide") + "-" + f.name);
    }
}

static void checkAnyResolves(const AnyFormat &f, int number) {
    for (int n = 0; n < (f.kind != FLOAT || !moreFormats() ? 2 : moreFormats(4) ? 6 : 4); n++) {
        // Averaged from samples that each have their own color, which can be infinite and the like in the third and fourth, and
        // of any size in the last
        const int two = n & 1;
        seed = gapSeeds + (n < 2 ? 0xCD110700 : 0xCD110900) + number * 2 + two + (n > 3 ? 64 : 0);
        Target target(256, 256, f.format, two ? GX2_AA_MODE2X : GX2_AA_MODE4X);
        std::vector<std::unique_ptr<Image>> images;
        begin(target);
        clear(target);
        for (int i = 0; i < (two ? 2 : 4); i++) {
            images.emplace_back(new Image(256, 256, RGBA32F));
            blendedColors(*images.back(), f, n / 2);
            const uint8_t mask = 1 << i;
            GX2SetAAMask(mask, mask, mask, mask);
            drawImage(target, *images.back(), texelGroup);
        }
        GX2SetAAMask(0xFF, 0xFF, 0xFF, 0xFF);
        rows(target, std::string("fmts-") + (n > 3 ? "wide" : n > 1 ? "odd" : "resolve") + (two ? "2-" : "4-") + f.name);
    }
}

static void checkAnyFormats(uint32_t seeds = 0) {
    gapSeeds = seeds;
    for (int i = 0; i < 3; i++)
        GX2InitSampler(&linear[i], i == 0 ? GX2_TEX_CLAMP_MODE_WRAP : i == 1 ? GX2_TEX_CLAMP_MODE_MIRROR : GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_XY_FILTER_MODE_LINEAR);
    if (!shadowGroup.vertexShader) loadShader(shadowGroup, check_shadow_gsh);
    if (!moreFormats(5)) checkFormatTexels();
    if (!moreFormats(5)) checkAnyFilters();
    checkAnyBorders();
    if (moreFormats(4)) checkAnyOrders();
    // What's drawn to, then what's the least sure to work, with the largest formats last
    std::vector<const AnyFormat*> drawn;
    for (const AnyFormat &f : anyFormats) if (f.drawn) drawn.push_back(&f);
    for (const AnyFormat &f : knownFormats) drawn.push_back(&f);
    if (moreFormats(6)) {
        checkAnySpecials();
        for (size_t i = 0; i < drawn.size(); i++) if (!isWhole(*drawn[i])) checkAnyConstants(*drawn[i], i);
        checkAnyConstants({ "rgba8", RGBA8, UNORM, 4, 4, { 8, 8, 8, 8 }, true }, drawn.size());
    }
    if (moreFormats(5)) {
        // Only the rules that nothing had tested with values they weren't made from
        for (size_t i = 0; i < drawn.size(); i++) if (!isWhole(*drawn[i])) checkAnyInverses(*drawn[i], i);
        for (size_t i = 0; i < drawn.size(); i++) if (drawn[i]->kind == FLOAT) checkAnyTargets(*drawn[i], i);
        gapSeeds = 0;
        return;
    }
    for (size_t i = 0; i < drawn.size(); i++) checkAnyTargets(*drawn[i], i);
    for (size_t i = 0; i < drawn.size(); i++) if (!isWhole(*drawn[i])) checkAnyResolves(*drawn[i], i);
    gapSeeds = 0;
}

static void setup() {
    state = (GX2ContextState*)memalign(GX2_CONTEXT_STATE_ALIGNMENT, sizeof(GX2ContextState));
    GX2SetupContextStateEx(state, TRUE);
    GX2SetContextState(state);
    vertices = (Corner*)memalign(GX2_VERTEX_BUFFER_ALIGNMENT, MAX_VERTICES * sizeof(Corner));
    loadShader(valueGroup, check_value_gsh);
    loadShader(texelGroup, check_texel_gsh);
    loadShader(lookupGroup, check_lookup_gsh);
    loadShader(aluGroups[0], check_alu1_gsh);
    loadShader(aluGroups[1], check_alu2_gsh);
    loadShader(aluGroups[2], check_alu3_gsh);
    static const GX2TexClampMode modes[] = { GX2_TEX_CLAMP_MODE_WRAP, GX2_TEX_CLAMP_MODE_MIRROR, GX2_TEX_CLAMP_MODE_CLAMP };
    for (int i = 0; i < 3; i++) GX2InitSampler(&samplers[i], modes[i], GX2_TEX_XY_FILTER_MODE_POINT);
}

// The text on both screens is a texture drawn over all of them, with 6x8 letters
static const int TEXT_W = 320, TEXT_H = 180;
static Image *canvas;
static std::vector<std::string> lines;

static void drawText() {
    if (!canvas) canvas = new Image(TEXT_W, TEXT_H, RGBA8);
    for (int y = 0; y < TEXT_H; y++) for (int x = 0; x < TEXT_W; x++) canvas->word(x, y) = 0x101828FF;
    for (size_t l = 0; l < lines.size(); l++) for (size_t i = 0; i < lines[l].size() && i < 50; i++) {
        int c = toupper(lines[l][i]);
        if (c < 32 || c > 90) c = '?';
        for (int x = 0; x < 5; x++) for (int y = 0; y < 8; y++)
            if ((font[c - 32][x] >> y) & 1) canvas->word(12 + i * 6 + x, 16 + l * 12 + y) = 0xFFFFFFFF;
    }
    canvas->done();
}

// Builds to look into one group of checks have its name in CHECK_ONLY
#ifndef CHECK_ONLY
#define CHECK_ONLY
#endif
#define TEXT_OF(name) #name
#define TEXT_IN(name) TEXT_OF(name)
static const char *const ONLY = TEXT_IN(CHECK_ONLY);

#include "check_guess.h"

static void runAll(const std::string &rom, const std::string &group) {
    size_t colon = group.find(':');
    std::string only = group.substr(0, colon);
    int onlyMode = (colon == std::string::npos) ? -1 : atoi(group.c_str() + colon + 1);
    if (!goesOn) remove(outPath.c_str());
    auto asked = [&](const char *name) { return only.empty() || ("+" + only + "+").find(std::string("+") + name + "+") != std::string::npos; }; // Can be a few
    auto wanted = [&](const char *name) { return asked(name) && attempt(name); }; // One that hung the GPU isn't started again
    onGpu([&] {
        Hold hold;
        setup();
        if (wanted("math")) checkMath();
        if (wanted("tables")) checkTables();
        if (wanted("texels")) checkTexels();
        if (wanted("formats")) checkFormats();
        if (wanted("blending")) checkBlending();
        if (wanted("lookups")) checkLookups();
        if (wanted("shapes")) checkShapes();
        if (wanted("samples")) checkSamples();
    });
#ifdef GUEST_GPU
    if (only == "text") onGpu([&] {
        // What the app's screens look like
        lines = { "MAELLE GPU CHECK", "", "RUNNING, NOTHING TO DO", "", "SCENE-4X-MS-TILED-12-GPU", "", "0123456789 CHECKS DONE",
            "RESULTS: WIIU/APPS/MAELLE/GPUCHECK/RESULTS.BIN" };
        drawText();
        Target target(512, 512, RGBA8);
        begin(target);
        drawImage(target, *canvas, texelGroup);
        target.save("text");
    });
#endif
    if (wanted("vertices")) onGpu([] {
        Hold hold;
        checkVertices();
    });
    auto allModes = [&](int first, int last, bool frames) {
        // Each one's scale, anti-aliasing and whether it's tiled; "scenes:3" only runs the fourth, to run them at the same time
        static const int modes[][3] = {
#ifdef CHECK_NATIVE // For Cemu 2.6, which doesn't get past the first high-res frame, in Maelle neither, and shorter runs
            { 1, 0, 0 }, { 1, 1, 0 },
#else
            { 1, 0, 0 }, { 2, 0, 1 }, { 3, 0, 1 }, { 4, 0, 1 }, { 1, 1, 0 }, { 2, 1, 1 }, { 3, 1, 1 }, { 4, 1, 1 },
            { 2, 0, 0 }, { 2, 1, 0 }, // As captures and the shaders without tiles use it
#endif
        };
        for (int i = 0; i < int(std::size(modes)); i++)
            if (onlyMode < 0 || onlyMode == i) checkScenes(rom, modes[i][0], modes[i][1], modes[i][2], first, last, frames);
    };
    if (wanted("scenes")) allModes(1, FIRST_SCENES, false);
    if ((asked("ties") || (asked("blind") && onlyMode <= 0)) && attempt("ties")) onGpu([] {
        Hold hold;
        blendTies(false, 0xC3000011, "blend-ties");
        blendTies(true, 0xC3000011, "blend-ties");
    });
    if (wanted("blind")) { // Made after the simulator's rules
        allModes(FIRST_SCENES + 1, SECOND_SCENES, false);
        allModes(1, 99, true);
    }
    if (wanted("blind2")) { // And after those found from the first ones
        if (onlyMode <= 0) onGpu([] {
            Hold hold;
            checkHalves();
            checkEqual();
            blendTies(false, 0xC7000021, "blend-near");
            blendTies(true, 0xC7000021, "blend-near");
        });
        allModes(SECOND_SCENES + 1, SCENES, false);
        allModes(1, 99, true);
    }
    if (wanted("screens")) onGpu([] {
        Hold hold;
        checkScreens();
    });
    // Made after the rules for the ones above. "app:3" only draws the fourth, and so on
    const bool app = wanted("app");
    for (int i = 0; app && i < 1000; i++) {
        if (onlyMode >= 0 && i != onlyMode) continue;
        bool there = false;
        onGpu([&] {
            Hold hold;
            char number[8];
            snprintf(number, sizeof(number), "%02d", i + 1);
            there = replayScreen(number);
        });
        if (!there) break;
    }
    if (wanted("depths")) onGpu([] {
        Hold hold;
        checkDepths();
    });
    if (wanted("setup")) onGpu([] {
        Hold hold;
        checkSetup();
    });
    if (wanted("calls")) onGpu([] {
        Hold hold;
        checkCalls();
    });
    if (wanted("more")) onGpu([] {
        Hold hold;
        checkMore();
    });
    if (wanted("more2")) onGpu([] { // Made after the rules that the ones in there are drawn with
        Hold hold;
        checkAnyShapes(8, 32);
    });
    if (wanted("more3")) onGpu([] { // And these after what those changed
        Hold hold;
        checkAnyShapes(32, 80);
    });
    if (wanted("more4")) onGpu([] { // And so on
        Hold hold;
        checkAnyShapes(80, 128);
    });
    if (wanted("gaps")) onGpu([] {
        Hold hold;
        checkGaps();
    });
    if (wanted("gaps2")) onGpu([] { // Made after the rules that the ones in there told
        Hold hold;
        checkGaps(0x10000);
    });
    if (wanted("gaps3")) onGpu([] { // And of those, just the ones that changed them
        Hold hold;
        checkGaps(0x20000);
    });
    if (wanted("gaps4")) onGpu([] { // And so on
        Hold hold;
        checkGaps(0x30000);
    });
    if (wanted("fmts")) onGpu([] {
        Hold hold;
        checkAnyFormats();
    });
    if (wanted("fmts2")) onGpu([] { // Made after the rules that the ones in there told
        Hold hold;
        checkAnyFormats(0x10000);
    });
    if (wanted("fmts3")) onGpu([] {
        Hold hold;
        checkAnyFormats(0x20000);
    });
    if (wanted("fmts4")) onGpu([] {
        Hold hold;
        checkAnyFormats(0x30000);
    });
    if (wanted("fmts5")) onGpu([] { // The last rules from there again
        Hold hold;
        checkAnyFormats(0x40000);
    });
    if (wanted("fmts6")) onGpu([] { // And blend constants of any size, and infinities filtered
        Hold hold;
        checkAnyFormats(0x50000);
    });
    if (wanted("fetches")) onGpu([] {
        Hold hold;
        checkFetchShaders();
        checkAnyFetches(0);
    });
    if (wanted("fetches2")) onGpu([] { // Other values and offsets, made after the rules for the ones before
        Hold hold;
        checkAnyFetches(1);
        checkFirstRegister();
    });
    if (wanted("depths2")) onGpu([] { // Buffers of other formats, and made into textures
        Hold hold;
        checkAnyDepths();
    });
    if (wanted("repeats")) onGpu([] { // Textures of any size
        Hold hold;
        checkRepeats();
    });
    if (wanted("layers")) onGpu([] { // Slices, faces and planes
        Hold hold;
        checkLayers();
        checkPlanes();
    });
    if (wanted("compute")) onGpu([] { // What's set for compute shaders
        Hold hold;
        checkCompute();
    });
    if (wanted("levels")) onGpu([] { // Mipmaps and how samplers use them
        Hold hold;
        checkSamplerWords();
        checkLevels(0);
        checkLevelSums(0);
    });
    if (wanted("asks")) onGpu([] { // What those didn't tell
        Hold hold;
        askLevels();
        askCubes();
        askRegisters();
        askFlat();
    });
    if (wanted("streams")) onGpu([] { // Vertices written to memory
        Hold hold;
        checkStreams();
        askStreams();
    });
    if (wanted("geometry")) onGpu([] { // Geometry shaders
        Hold hold;
        checkGiven();
        checkGeometry();
        checkGeometrySettings();
    });
    if (wanted("tess")) onGpu([] { // Tessellation, only to look at
        Hold hold;
        checkTessellation();
    });
    if (wanted("splits")) onGpu([] { // What it makes, vertex by vertex
        Hold hold;
        checkSplits();
    });
    if (asked("sides")) onGpu([] { // And with levels for each side. Last because they're the likeliest to stop the GPU
        Hold hold;
        // Lines before anything else: GX2's fetch shader for them uses predicates that others leave, and never sets them itself
#ifndef GUEST_GPU
        setPredicates();
#endif
        if (attempt("sides-own-lines")) checkOwnRegisters(true);
        if (attempt("sides-pictures-lines")) checkSidePictures(true);
        if (attempt("sides-own")) checkOwnRegisters(false);
        checkSides(false);
        checkSides(true);
        if (attempt("sides-pictures")) checkSidePictures(false);
        checkQuadStrips();
        checkFullSplits();
    });
    if (asked("rest")) onGpu([] { // What's rarely used
        Hold hold;
        checkSizes();
        checkQueries();
        checkRectangles();
        checkRectangleStreams();
        checkExpanded();
        checkGiven(false);
        checkGiven(true);
        checkExports();
        checkPixelExports();
        checkComputed(CHECK_SEEDS);
        checkStates();
    });
    if (asked("flows")) onGpu([] { // Shaders with loops and branches
        Hold hold;
        checkLeaves();
        checkFlows(CHECK_SEEDS, false);
        checkGivenAmounts(CHECK_SEEDS);
        checkRounds(CHECK_SEEDS);
        checkFlows(CHECK_SEEDS, true);
    });
    if (asked("flows")) onGpu([] { Hold hold; checkEmpty(CHECK_SEEDS); });
    if (group == "freezes") onGpu([] { Hold hold; askFreezes(); }); // Only when asked for, since it stops the GPU
    if (asked("guess")) onGpu([] { // What was only guessed
        Hold hold;
        checkCubeEdges();
        checkRepeated();
        checkTwoStreams();
        checkOwnSlices();
        checkInnerNumbers();
        checkSettings();
        askKilled();
        askAddresses();
        askSurfaces();
        askSpecialDraws();
        checkPlaces();
        askSamples();
        askDepthColors();
        askStrips();
        askQueue();
        askGroups();
        askPacks();
        askLong();
        askContinues();
        askLoops();
#ifndef GUEST_GPU
        askWritten();
#endif
    });
    record("end", "", 0);
}

#ifdef GUEST_GPU
static void onGpu(const std::function<void()> &work) { work(); }
static void progress(const std::string &what) { printf("%s\n", what.c_str()); fflush(stdout); }
static void stop(const std::string &text) { fprintf(stderr, "%s\n", text.c_str()); _Exit(1); }

int main(int argc, char **argv) {
    // check <scenes ROM> <results> <expected, or -> [one group of checks, or - for all] [folder with frames from games]
    if (argc < 4) stop("check <scenes ROM> <results> <expected, or -> [group, or -] [frames]");
    outPath = argv[2];
    framesFolder = argc > 5 ? argv[5] : "";
    loadExpected(argv[3]);
    initGpu3D();
    runAll(argv[1], argc > 4 && strcmp(argv[4], "-") ? argv[4] : ONLY);
    printf("%d records, %d differ, %u blocks\n", records, recordsDiffer, blocksDiffer);
    fflush(stdout);
    _Exit(0);
}
#else
FILE *openHangReport(const char *reason) {
    FILE *file = fopen((outPath + ".hang.txt").c_str(), "a");
    if (file) fprintf(file, "%s\n", reason);
    return file;
}

static void show() {
    // Called with nothing else drawing
    drawText();
    static Corner *corners = (Corner*)memalign(GX2_VERTEX_BUFFER_ALIGNMENT, 4 * sizeof(Corner));
    static const float places[4][4] = { { -1, 1, 0, 0 }, { 1, 1, 1, 0 }, { 1, -1, 1, 1 }, { -1, -1, 0, 1 } };
    for (int i = 0; i < 4; i++) corners[i] = { { places[i][0], places[i][1], 0, 1 }, { places[i][2], places[i][3], 0, 0 } };
    DCFlushRange(corners, 4 * sizeof(Corner));
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, corners, 4 * sizeof(Corner));
    WHBGfxBeginRender();
    for (int screen = 0; screen < 2; screen++) {
        if (screen) WHBGfxBeginRenderDRC();
        else WHBGfxBeginRenderTV();
        WHBGfxClearColor(0, 0, 0, 1);
        bind(texelGroup);
        GX2SetDepthOnlyControl(FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS);
        GX2SetPixelTexture(&canvas->texture, 0);
        GX2SetPixelSampler(&samplers[2], 0);
        GX2SetAttribBuffer(0, 4 * sizeof(Corner), sizeof(Corner), corners);
        GX2DrawEx(GX2_PRIMITIVE_MODE_QUADS, 4, 0, 1);
        if (screen) WHBGfxFinishRenderDRC();
        else WHBGfxFinishRenderTV();
    }
    WHBGfxFinishRender();
    GX2SetContextState(state);
}

static std::mutex workMutex;
static std::condition_variable workCond;
static const std::function<void()> *work;
static OSThread *gpuThread, *runThread;
static std::atomic<uint32_t> alive; // Counts up as things get done, for the watchdog
static std::atomic<bool> stopped, screensWork, showsHere, wantsShow;
static std::vector<std::string> lastWords; // What the screens say at the end, set before stopped

static int runGpu(int, void*) {
    std::unique_lock<std::mutex> lock(workMutex);
    while (true) {
        workCond.wait(lock, [] { return work; });
        lock.unlock();
        (*work)();
        lock.lock();
        work = nullptr;
        workCond.notify_all();
    }
}

static void onGpu(const std::function<void()> &task) {
    if (OSGetCurrentThread() == gpuThread) return task();
    std::unique_lock<std::mutex> lock(workMutex);
    workCond.wait(lock, [] { return !work; });
    work = &task;
    workCond.notify_all();
    workCond.wait(lock, [&] { return work != &task; });
}

static void progress(const std::string &what) {
    // At most a few times a second, since showing it waits for the screens
    static OSTime last;
    alive++;
    if (OSGetSystemTime() - last < OSTime(OSMillisecondsToTicks(500))) return;
    last = OSGetSystemTime();
    onGpu([&] {
        Hold hold;
        lines = { "MAELLE GPU CHECK", "", "RUNNING, NOTHING TO DO", "", what, "", std::to_string(records) + " CHECKS DONE",
            std::to_string(recordsDiffer) + " DIFFER FROM THE SIMULATOR", "", "IF THIS STOPS FOR A MINUTE, RESTART THE",
            "CONSOLE AND OPEN THE APP AGAIN: IT GOES ON" };
        show();
    });
}

static void end(const std::vector<std::string> &text, bool show) {
    // Leave the rest to the main thread, and never go on
    lastWords = text;
    screensWork = show;
    stopped = true;
    while (true) OSSleepTicks(OSMillisecondsToTicks(1000));
}

static void report(const std::string &text) {
    if (FILE *file = fopen((outPath + ".stopped.txt").c_str(), "a")) {
        fprintf(file, "%s after %d checks\n", text.c_str(), records);
        fclose(file);
    }
}

static void stop(const std::string &text) {
    report(text);
    // The thread that shows things is this one when the GPU's or a check's own work failed, so nothing more is shown then
    end({ "MAELLE GPU CHECK", "", "STOPPED: " + text, "", "WHAT'S DONE IS SAVED. PRESS HOME TO QUIT" },
        OSGetCurrentThread() != gpuThread && state);
    abort();
}

static void worksAgain() {
    // After a reset. This is the thread that shows things, and the main one can close the app from here on, also if this stops as well
    report("THE GPU STOPPED AND WORKS AGAIN");
    screensWork = false;
    lines = { "MAELLE GPU CHECK", "", "A TEST STOPPED THE GPU, BUT IT WORKS AGAIN", "", "PRESS HOME, CLOSE THE APP AND OPEN IT AGAIN:", "IT GOES ON WITH WHAT'S NEXT" };
    showsHere = true;
    stopped = true;
    while (true) {
        // Only when the main thread asks: nothing can be drawn while it lets the HOME Menu in
        if (wantsShow) { show(); wantsShow = false; }
        OSSleepTicks(OSMillisecondsToTicks(5));
    }
}

#ifndef STUCK_MS
#define STUCK_MS 60000
#endif

static int watch(int, void*) {
    // When nothing got done for a minute, write where every thread is
    uint32_t last = 0;
    OSTime since = OSGetSystemTime();
    while (!stopped) {
        OSSleepTicks(OSMillisecondsToTicks(500));
        if (alive != last) {
            last = alive;
            since = OSGetSystemTime();
        }
        else if (OSGetSystemTime() - since > OSTime(OSMillisecondsToTicks(STUCK_MS))) {
            report("STUCK FOR A MINUTE");
            if (FILE *file = fopen((outPath + ".stopped.txt").c_str(), "a")) {
                OSThread *thread = gpuThread;
                while (thread->activeLink.prev) thread = thread->activeLink.prev;
                for (; thread; thread = thread->activeLink.next) {
                    fprintf(file, "%s%s entry %08X at %08X from %08X, state %d, priority %d, calls", thread == gpuThread ? "graphics " :
                        thread == runThread ? "emulation " : "", thread->name ? thread->name : "", (uint32_t)thread->entryPoint,
                        thread->context.srr0, thread->context.lr, thread->state, (int)thread->priority);
                    uint32_t *frame = (uint32_t*)thread->context.gpr[1];
                    for (int i = 0; i < 12 && frame > thread->stackEnd && frame < thread->stackStart; i++) {
                        fprintf(file, " %08X", frame[1]);
                        frame = (uint32_t*)frame[0];
                    }
                    // The mutex it waits for; wut has no names for what's in it, but one word is the thread that holds it
                    if (uint32_t *mutex = (uint32_t*)thread->fastMutex) {
                        fprintf(file, ", thread %p waits for mutex %p:", thread, mutex);
                        for (uint32_t i = 0; i < sizeof(OSFastMutex) / 4; i++) fprintf(file, " %08X", mutex[i]);
                    }
                    else fprintf(file, ", thread %p", thread);
                    fprintf(file, "\n");
                }
                fclose(file);
            }
            break;
        }
    }
    return 0;
}

static void copyFile(const std::string &from, const std::string &to) {
    FILE *in = fopen(from.c_str(), "rb"), *out = fopen(to.c_str(), "wb");
    static uint8_t buffer[65536];
    if (!in || !out) stop("CAN'T COPY " + to);
    for (size_t n; (n = fread(buffer, 1, sizeof(buffer), in)) > 0;) fwrite(buffer, 1, n, out);
    fclose(in);
    fclose(out);
}

static int run(int, void*) {
    OSTime start = OSGetSystemTime();
    folder = WHBGetSdCardMountPath();
    for (const char *name : { "/wiiu", "/apps", "/maelle", "/gpucheck" }) {
        folder += name;
        mkdir(folder.c_str(), 0777);
    }
    outPath = folder + "/results.bin";
    loadExpected("/vol/content/expected.bin");
    loadTried();
    if (!goesOn) for (const char *name : { ".stopped.txt", ".hang.txt" }) remove((outPath + name).c_str());
    framesFolder = "/vol/content/frames";
    if (!haveExpected) stop("NO EXPECTED RESULTS IN THE APP");
    copyFile("/vol/content/scenes.nds", folder + "/scenes.nds");
    onGpu(initGpu3D);
    if (!Gpu3DRenderer::hardware) stop("THE 3D RENDERER DIDN'T START");
    runAll(folder + "/scenes.nds", ONLY);
    remove(triedPath().c_str());
    end({ "MAELLE GPU CHECK", "", "DONE IN " + std::to_string(int(OSTicksToSeconds(OSGetSystemTime() - start))) + " SECONDS", "",
        std::to_string(records) + " CHECKS, " + std::to_string(recordsDiffer) + " DIFFER FROM THE SIMULATOR",
        std::to_string(blocksDiffer) + " KB DIFFER, " + std::to_string(blocksKept) + " KB SAVED", "",
        "RESULTS: WIIU/APPS/MAELLE/GPUCHECK/RESULTS.BIN", "", "PRESS HOME TO QUIT" }, true);
    return 0;
}

int main() {
    WHBProcInit();
    WHBMountSdCard();
    int priority = OSGetThreadPriority(OSGetCurrentThread());
    gpuThread = WorkerThread::createThread(runGpu, nullptr, 0x100000, priority, OS_THREAD_ATTRIB_AFFINITY_CPU2);
    onGpu([] { WHBGfxInit(); });
    // The emulation is a little behind this thread, which only waits
    runThread = WorkerThread::createThread(run, nullptr, 0x100000, priority + 1, OS_THREAD_ATTRIB_AFFINITY_CPU1);
    WorkerThread::createThread(watch, nullptr, 0x10000, 10, OS_THREAD_ATTRIB_AFFINITY_CPU0);
    while (!stopped) OSSleepTicks(OSMillisecondsToTicks(50));

    // Show how it ended until the app is closed; the system's messages have to be read on this thread
    while (WHBProcIsRunning()) {
        if (screensWork) onGpu([] {
            Hold hold;
            lines = lastWords;
            show();
        });
        else if (showsHere) {
            wantsShow = true;
            for (int i = 0; i < 200 && wantsShow; i++) OSSleepTicks(OSMillisecondsToTicks(5));
        }
        else OSSleepTicks(OSMillisecondsToTicks(50));
    }
    if (screensWork) onGpu(WHBGfxShutdown);
    WHBProcShutdown();
    _Exit(0);
}
#endif
