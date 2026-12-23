/*
    Copyright 2019-2026 Hydr8gon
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


#include <coreinit/cache.h>
#include <coreinit/debug.h>
#include <coreinit/internal.h>
#include <coreinit/memdefaultheap.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <gx2/clear.h>
#include <gx2/context.h>
#include <gx2/draw.h>
#include <gx2/event.h>
#include <gx2/mem.h>
#include <gx2/registers.h>
#include <gx2/sampler.h>
#include <gx2/shaders.h>
#include <gx2/state.h>
#include <gx2/surface.h>
#include <gx2/texture.h>
#include <whb/gfx.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <malloc.h>
#include <thread>
#include <unordered_map>
#include <vector>

#include "gpu3d_wiiu.h"
#if defined(PROFILE_EMU) && defined(HEARTBEAT)
#include "frame_trace.h"
#endif
#include "../../core/core.h"
#include "../../core/heartbeat.h"
#include "../../core/frame_capture.h"

// The GPU 3D renderer's step and frame, which hang reports include: 1 = waiting, 2 = building, 3 = locking GX2,
// 4 = drawing, 5 = handing over scanlines, 6 = submitting, 7 = waiting for the GPU, 8 = timed out
volatile uint32_t gpu3dStage, gpu3dFrames;
char gpu3dDraw[512];
#define GPU_STAGE(stage) do { gpu3dStage = (stage); HB_SET(HB_GPU_STAGE, stage); } while (0)
#include "../../core/settings.h"
#include "../../core/worker_thread.h"
#include "../../core/file_lock.h"
#include "../../core/memory/rom_heap.h"

extern const uint8_t gpu3d_color_gsh[], gpu3d_modulate_gsh[], gpu3d_decal_gsh[], gpu3d_modtrans_gsh[], gpu3d_edge_gsh[],
    gpu3d_fog_gsh[], gpu3d_aa_gsh[], gpu3d_toon_gsh[], gpu3d_pack_gsh[], gpu3d_clear_gsh[], gpu3d_fill_gsh[], gpu3d_copy_gsh[],
    gpu3d_toontrans_gsh[], gpu3d_rows_gsh[], gpu3d_band_modulate_gsh[], gpu3d_band_modtrans_gsh[],
    gpu3d_band_decal_gsh[], gpu3d_band_toon_gsh[], gpu3d_band_toontrans_gsh[], gpu3d_mark_gsh[];

extern const uint8_t gpu3d_depth_color_gsh[], gpu3d_depth_modulate_gsh[],
    gpu3d_depth_band_modulate_gsh[], gpu3d_depth_fill_gsh[],
    gpu3d_aa_tiled_gsh[], gpu3d_lite_modulate_gsh[], gpu3d_lite_band_modulate_gsh[],
    gpu3d_ms_attr_gsh[], gpu3d_ms_band_attr_gsh[];

std::mutex gx2Mutex;

// WHB's MEM1 heap allocator, in libwut but not its headers
extern "C" void *GfxHeapAllocMEM1(uint32_t size, uint32_t alignment);

namespace {

// The vertex layout the shaders read: clip-space position, texture coordinates and color
const GX2ChannelMask NO_CHANNELS = (GX2ChannelMask)0;

struct alignas(32) GpuVertex {
    float pos[4];
    float tex[4]; // Texture coordinates, then the distances to 2 of the triangle's edges for anti-aliasing
    float color[4];
    float attrib[4]; // Polygon ID times 4 plus flags (1 = solid pixel, 2 = fog), the distance to the third edge, and two
                     // values for the depth
    float bounds[4]; // The lowest S and T texels the polygon can read, then the highest, for high-res 3D
    float far[4]; // The position again with the far end of the equal depth test's margin, for its second test
};

// Vertices fill 3 whole cache blocks in the 64-byte aligned vertex buffer, so they can be claimed before being written
static_assert(sizeof(GpuVertex) == 96, "GpuVertex must fill 3 cache blocks");

// Copy a vertex 8 bytes at a time with floating-point loads and stores, which move the bits unchanged; assigning one
// calls memcpy, which copies a word at a time
FORCE_INLINE void copyVertex(GpuVertex &out, const GpuVertex &in) {
    typedef double __attribute__((__may_alias__)) Pair;
    const Pair *from = (const Pair*)&in;
    Pair *to = (Pair*)&out;
    to[0] = from[0]; to[1] = from[1]; to[2] = from[2]; to[3] = from[3]; to[4] = from[4]; to[5] = from[5];
    to[6] = from[6]; to[7] = from[7]; to[8] = from[8]; to[9] = from[9]; to[10] = from[10]; to[11] = from[11];
}

// A quad over part of a polygon's row, for polygons drawn a row at a time; gpu3d_rows.vsh makes its 4 corners from it,
// so the CPU writes one of these instead of 4 vertices. It holds the software renderer's span as it is, in integers,
// since converting integers to floats is slow on the CPU, and the shader works out the values at the corners from them
struct alignas(32) RowRecord {
    uint32_t z[2], w[2]; // The span's depth and W at its start and end, as getSpan gives them; W isn't used
    uint32_t rg[4]; // Red at the start and end, then green
    uint32_t bs[4]; // Blue, then S
    uint32_t tx[4]; // T, then where the span's values start and end (x1 and x4)
    int32_t place[4]; // The quad's first and last X, its row and W
    float bounds[4]; // The lowest S and T texels the polygon can read, then the highest
    float misc[4]; // Alpha, the ID and flags, and the edge coverage value at the quad's first and last X
    uint32_t unused[4];
};
static_assert(sizeof(RowRecord) == 128, "RowRecord must fill 4 cache blocks");


// Color levels as the shaders take them, looked up since converting an integer to a float goes through memory. Colors
// are interpolated at 9 bits, as the software renderer has them (a 6-bit level c is 8c + 7, or 0), and a 9-bit value v
// goes in the 8-bit color buffer as (v - 0.5) / 510, which rounds to v / 2 less a fraction: gpu3d_pack.psh's dividing
// by 4 and rounding down then gives v / 8 rounded down, as the DS does
static inline float colorLevel9(float v) { return (v - 0.5f) * (1.0f / 510.0f); }
struct ColorLevels {
    float levels[64];
    constexpr ColorLevels(): levels() {
        for (int i = 1; i < 64; i++) levels[i] = float(i * 8 + 7 - 0.5f) * (1.0f / 510.0f);
    }
};
constexpr ColorLevels COLOR_LEVELS;

// Unknown textures keep both passes and the alpha test. Opaque texels can
// coexist with transparent ones, so skipping the test needs a separate flag.
constexpr uint8_t HAS_OPAQUE = 1, HAS_PARTIAL = 2, ALL_OPAQUE = 4;
constexpr uint8_t UNKNOWN_ALPHA = HAS_OPAQUE | HAS_PARTIAL;

// A run of triangles drawn with the same state
struct GpuDraw {
    int shader; // 0 = vertex color, 1 = modulate, 2 = decal, 7 = toon or highlight
    GX2Texture *texture; // Null for untextured polygons
    int sampler;
    uint8_t alphaKinds;
    bool translucent;
    bool depthEqual;
    bool depthWrite;
    bool solid;
    uint8_t stencil; // The polygon ID, with the translucent flag for translucent polygons
    uint8_t shadow; // 0 for normal polygons, 1 for shadow masks, 2 for shadows
    bool clearMask; // Whether this starts a group of shadow masks, which clears the shadow bits first
    bool split; // Whether pixels can be opaque or translucent, so they're drawn separately to follow different rules
    bool lines; // Whether this draws the edges of wireframe polygons as lines, instead of triangles
    bool quads; // Whether this draws polygons a row at a time as quads, 4 vertices each instead of 6 for 2 triangles
    bool rows; // Whether this draws polygons a row at a time from row records, its first and count counting those

    GX2PrimitiveMode primitive() const {
        return lines ? GX2_PRIMITIVE_MODE_LINES : quads ? GX2_PRIMITIVE_MODE_QUADS : GX2_PRIMITIVE_MODE_TRIANGLES;
    }
    bool noFog; // Whether this is translucent without fog, which turns fog off for the pixels it's drawn over
    bool band; // Whether this draws polygons cut into bands, whose shaders work out texture coordinates like the DS's rows
    uint32_t first, count;
};

// Draw a range of vertices, skipping empty ranges, since the GPU hangs on a draw of no vertices until the system resets
// it a second later, and the system then hangs on the way back to the Wii U menu
static void drawVertices(GX2PrimitiveMode primitive, uint32_t count, uint32_t first) {
    if (count) GX2DrawEx(primitive, count, first, 1);
}

// A polygon's vertices as floats, for working out creases and cutting bands: position, Z, W, texture coordinates in
// texels and color levels (0 to 63) as the vertex conversion has them, then 1/W, the texture coordinates and colors over
// W and the reciprocal of each edge's height (edge k goes from vertex k to the next, 0 for horizontal ones), which the
// crease scores fill in
struct PolygonFloats {
    float x[10], y[10], z[10], w[10], s[10], t[10], c[3][10];
    float q[10], sq[10], tq[10], cq[3][10], invHeight[10];
};

// Score how far a polygon's triangles would leave its texture from where the DS draws it, for each vertex the fan of
// triangles could start from, and return the best start
// A polygon's texture coordinates only follow one perspective mapping if they're flat across it, which they don't always
// are: Mario Kart's Sky Garden floor has quads whose 4th corner is tens of texels from where the other 3 would put it.
// The DS fills polygons a row at a time between their left and right edges, so the texture bends smoothly across them,
// while each GPU triangle follows its own mapping, leaving a crease along the diagonals between them that moves with the
// camera. Each start gives other diagonals, scored by how far their middles, where creases are about their widest, are
// from the DS's rows, in texels; polygons that follow one mapping score about 0 with any start
// Vertex colors crease the same way, which shows where a polygon has a corner much darker than the others, like the
// edges of Phantom Hourglass's dungeon paths; they count an eighth of a texel per color level. Without them, such a
// polygon switched between bands and triangles as its texture crossed the limit while the camera moved, and its shading
// changed by up to 15 levels each time
static constexpr float COLOR_CREASE_SCALE = 1.0f / 8;
static int fanScores(int size, PolygonFloats &p, float (&score)[10]) {
    for (int k = 0; k < size; k++) {
        p.q[k] = 1.0f / p.w[k];
        p.sq[k] = p.s[k] * p.q[k];
        p.tq[k] = p.t[k] * p.q[k];
        for (int c = 0; c < 3; c++)
            p.cq[c][k] = p.c[c][k] * p.q[k];
    }
    for (int e = 0; e < size; e++) {
        int d = (e + 1 < size) ? e + 1 : 0;
        p.invHeight[e] = (p.y[d] != p.y[e]) ? 1.0f / (p.y[d] - p.y[e]) : 0.0f;
    }

    // How far a diagonal's middle is from where the DS's rows would put it; along an edge or across a row, 1/W and the
    // coordinates over W change linearly on the screen. The difference of two fractions is taken over their common
    // denominator, which needs one division instead of two
    auto mismatch = [&](int a, int b) {
        float mx = (p.x[a] + p.x[b]) * 0.5f, my = (p.y[a] + p.y[b]) * 0.5f;
        float lx = 1e9f, rx = -1e9f, l[6] = {}, r[6] = {};
        int le = -1, re = -1;
        float lf = 0, rf = 0;
        for (int e = 0; e < size; e++) {
            int c = e, d = (e + 1 < size) ? e + 1 : 0;
            if (!p.invHeight[e] || my < std::min(p.y[c], p.y[d]) || my >= std::max(p.y[c], p.y[d])) continue;
            float f = (my - p.y[c]) * p.invHeight[e], ex = p.x[c] + (p.x[d] - p.x[c]) * f;
            if (ex < lx) {
                lx = ex;
                le = e;
                lf = f;
            }
            if (ex > rx) {
                rx = ex;
                re = e;
                rf = f;
            }
        }
        if (rx < lx) return 1e9f;
        auto along = [&](float (&v)[6], int e, float f) {
            int c = e, d = (e + 1 < size) ? e + 1 : 0;
            v[0] = p.q[c] + (p.q[d] - p.q[c]) * f;
            v[1] = p.sq[c] + (p.sq[d] - p.sq[c]) * f;
            v[2] = p.tq[c] + (p.tq[d] - p.tq[c]) * f;
            for (int k = 0; k < 3; k++)
                v[3 + k] = p.cq[k][c] + (p.cq[k][d] - p.cq[k][c]) * f;
        };
        along(l, le, lf);
        along(r, re, rf);
        float f = (rx > lx) ? (mx - lx) / (rx - lx) : 0.0f;
        float rq = l[0] + (r[0] - l[0]) * f, rs = l[1] + (r[1] - l[1]) * f, rt = l[2] + (r[2] - l[2]) * f;
        float dq = p.q[a] + p.q[b], over = 1.0f / (dq * rq);
        float ds = ((p.sq[a] + p.sq[b]) * rq - rs * dq) * over, dt = ((p.tq[a] + p.tq[b]) * rq - rt * dq) * over;
        float worst = std::max(fabsf(ds), fabsf(dt));
        for (int k = 0; k < 3; k++) {
            float rc = l[3 + k] + (r[3 + k] - l[3 + k]) * f;
            float dc = ((p.cq[k][a] + p.cq[k][b]) * rq - rc * dq) * over;
            worst = std::max(worst, fabsf(dc) * COLOR_CREASE_SCALE);
        }
        return worst;
    };

    // Score each start by its worst diagonal, working each diagonal out once
    float diagonal[10][10];
    for (int a = 0; a < size; a++)
        for (int b = a + 2; b < size && b - a < size - 1; b++)
            diagonal[a][b] = diagonal[b][a] = mismatch(a, b);
    int best = 0;
    for (int f = 0; f < size; f++) {
        score[f] = 0;
        for (int k = 2; k < size - 1; k++)
            score[f] = std::max(score[f], diagonal[f][(f + k < size) ? f + k : f + k - size]);
        if (score[f] < score[best]) best = f;
    }
    return best;
}

// MEM1, the GPU's 32MB of embedded memory, is much faster to draw into than MEM2, where the rest of the heap is; at 4x,
// Pokémon Black 2's overworld took 12.9 ms of GPU time with the busiest targets in MEM2 and 9.2 ms with them in MEM1.
// WHB keeps MEM1 as a heap for the TV's and GamePad's buffers and sets it up again each time the foreground comes back,
// so the targets there are reserved again then, see acquireForeground

// The targets reserved in MEM1, in the order they were, to reserve again in that order when the foreground comes back
struct Mem1Block {
    void *image;
    uint32_t size, alignment;
};
static std::vector<Mem1Block> mem1Blocks;

static bool isMem1Image(const void *image) {
    for (const Mem1Block &block : mem1Blocks)
        if (block.image == image) return true;
    return false;
}

static void *allocMem1(uint32_t size, uint32_t alignment) {
    // Take it from the heap's tail, away from WHB's buffers at the head; a negative alignment does that, and WHB passes
    // it on as is, only raising alignments below 4
    return GfxHeapAllocMEM1(size, uint32_t(-int32_t(alignment)));
}

// GX2 descriptors for one scale. Only the largest layout owns memory.
struct RenderTargets {
    GX2ColorBuffer colorBuffer{};
    GX2ColorBuffer attribBuffer; // Per-pixel attributes of solid polygons, for edge marking and fog
    GX2Texture attribTexture; // The attributes again, for the edge marking pass to read
    // The attributes in 16 bits each, which is faster when edge marking doesn't need more; a frame uses one or the other,
    // so it shares the full attributes' storage unless the alignment doesn't allow it (ownsCompact)
    GX2ColorBuffer attribCompact;
    bool ownsCompact = false;
    GX2Texture attribCompactTexture;
    GX2ColorBuffer crackDepth{}; // Depth only, sharing the compact buffer's storage
    GX2Texture crackDepthTexture{};
    GX2Texture colorTexture; // The colors again, for the anti-aliasing pass to read
    // The same textures covering only the top-left area that native frames use, so passes reading neighbors past the
    // frame's right and bottom edges get its last pixels, like high-res frames get theirs, not what's left beyond them
    GX2Texture attribTextureNative, attribCompactTextureNative, colorTextureNative;
    GX2ColorBuffer packedBuffer; // Linear output for native frames and the fallback if a pooled target doesn't fit
    GX2Texture packedTexture; // The packed frame again, for copying high-res frames down
    GX2ColorBuffer nativeBuffer; // High-res frames' packed pixels that the CPU reads, at the DS's resolution
    GX2DepthBuffer depthBuffer;

    GX2ColorBuffer msaaColor{}; // Multisampled buffers, which anti-aliasing draws the polygons into and averages down
    GX2ColorBuffer msaaAttribs{}; // Never kept, but render targets drawn together have to be multisampled alike
    GX2DepthBuffer msaaDepth{};
    GX2Surface resolved{}; // Intermediate resolve for frames without a pooled tiled target

    bool init(int scale, const RenderTargets *storage);
    bool initMultisampling(const RenderTargets *storage);
    void freeMultisampling() {
        for (auto *surface : { &msaaColor.surface, &msaaAttribs.surface, &msaaDepth.surface, &resolved })
            free(surface->image);
        free(msaaColor.aaBuffer);
        free(msaaAttribs.aaBuffer);
    }
    void release() {
        // MEM1 goes with WHB's heap
        for (auto *surface : { &colorBuffer.surface, &attribBuffer.surface, &attribCompact.surface,
                &packedBuffer.surface, &nativeBuffer.surface, &depthBuffer.surface })
            if ((surface != &attribCompact.surface || ownsCompact) && !isMem1Image(surface->image))
                free(surface->image);
    }

    // Every surface here, for pointing those at an image elsewhere
    std::vector<GX2Surface*> surfaces() {
        return { &colorBuffer.surface, &attribBuffer.surface, &attribTexture.surface, &attribCompact.surface,
            &attribCompactTexture.surface, &crackDepth.surface, &crackDepthTexture.surface, &colorTexture.surface,
            &attribTextureNative.surface, &attribCompactTextureNative.surface, &colorTextureNative.surface,
            &packedBuffer.surface, &packedTexture.surface, &nativeBuffer.surface, &depthBuffer.surface,
            &msaaColor.surface, &msaaAttribs.surface, &msaaDepth.surface, &resolved };
    }
};

class Gpu3DWiiU: public Gpu3DHardware {
public:
    bool init();
    ~Gpu3DWiiU() override {
        if (preparedStamp) GX2WaitTimeStamp(preparedStamp);
        if (msaaState == 1) views[2].freeMultisampling();
        views[2].release();
    }
    void render(Gpu3DRenderer *renderer) override;

private:
    static const int MAX_VERTICES = 2048 * 8 * 3;
    static const int STRIP_ROWS = 2048; // The most rows polygons are drawn in a frame, see renderFrame
    static const int MAX_ROW_QUADS = STRIP_ROWS * 3; // With anti-aliasing like the DS, a row can take 3 quads
    static const int QUAD = MAX_VERTICES; // Where the screen quad is, after the polygons
    static const int CHUNK_POLYGONS = 256; // How many polygons a frame needs to be sent in pieces
    static const uint32_t FIRST_CHUNK_VERTICES = 768, CHUNK_VERTICES = 1536; // How many vertices go in each piece
    // How far short of half a pixel vertices are moved; on long edges, a bigger distance also takes in pixels that are
    // really outside the polygon, whose texture coordinates can then fall on the next part of the texture
    static constexpr float EDGE_BIAS = 1.0f / 256;
    // Vertices go to the rasterizer half a step of a 1/256-pixel grid further than that. Positions there are exactly on
    // the grid, and the divide by W can leave one a hair short, which the rasterizer appears to truncate a whole step;
    // two polygons that meet on a 45-degree edge, whose pixel centers lie exactly on it, but split it at different
    // points (bands do) then leave those pixels to neither, as on Golden Sun: Dark Dawn's title. Half a step further,
    // corners still snap to the same place, but reliably; it's only for the positions, not the shaders' edge math
    static constexpr float SNAP_SHIFT = 1.0f / 512;
    static const uint32_t MAX_EDGE_INDICES = 2048 * 10 * 2; // Enough for every edge of the most polygons

    WHBGfxShaderGroup groups[13];
    WHBGfxShaderGroup depthColor{}, depthMod[2]{}, depthFill{}, tiledAA{}, liteMod[2]{}, msAttr[2]{};
    // The textured shaders for polygons cut into bands, indexed like groups: modulate, decal, translucent modulate, and
    // toon or highlight shading and its translucent version at 7 and 12
    WHBGfxShaderGroup bandGroups[13];
    WHBGfxShaderGroup markGroup; // Position only, for drawing crack edges into the stencil
    WHBGfxShaderGroup farGroup; // The vertex color shaders with positions from the far end of the equal test's margin
    WHBGfxShaderGroup rowGroup; // The vertex shader that makes quads from row records, used with the other pixel shaders
    GX2Sampler samplers[9];
    GX2ContextState *state = nullptr;
    GX2Texture edgeTexture; // The 8 edge colors, with how much they're blended in as alpha
    GX2Texture toonTexture; // The 32 toon colors, for toon and highlight shading
    GX2Texture clearColorTexture, clearDepthTexture; // The rear-plane bitmap's colors, and its depths and fog flags
    uint8_t clearImages[2][256 * 256 * 2] = {}; // The bitmap as last converted, to only convert rows that change
    bool clearConverted = false;
    GX2Texture whiteTexture; // A white texel, for toon and highlight polygons without a texture
    GX2Texture fogTexture; // The fog density for each depth / 0x200, from 0 to 128
    uint8_t fogSettings[35] = {}; // The fog table, offset and shift the densities were made from
    RenderTargets views[3]{}; // 2x (also native), 3x and 4x share the largest view's images
    int msaaState = 0; // 0 until the multisampled buffers are first needed, then 1 if they were made or -1 if not
    // Only the renderer uses the multisampled targets. All three views share their storage.
    struct MsaaClear {
        int scale;
        uint32_t color;
        float depth;
        uint8_t stencil;

        bool operator==(const MsaaClear &other) const {
            return scale == other.scale && color == other.color && depth == other.depth && stencil == other.stencil;
        }
    } prepared{};
    OSTime preparedStamp = 0;
    GpuVertex *vertices = nullptr;
    RowRecord *rowRecords = nullptr;
    float (*rowCorners)[4] = nullptr; // Which end and whether the bottom, for each corner of a row record's quad
    uint16_t *edgeIndices = nullptr; // The vertices of solid polygons' edges, for finding cracks between polygons
    // The edges of polygons with full alpha whose textures have translucent texels, which edge marking needs too
    uint16_t *ownEdgeIndices = nullptr;

    // Textures no longer used are kept by size to be decoded into again, instead of freed and allocated; up to a quarter of
    // the memory malloc has left when a game's first frame is drawn, after its ROM has taken its share, so games that change
    // textures all the time rarely need a new one, while the memory a busy scene leaves behind is still there for anything else
    std::unordered_map<uint32_t, std::vector<GX2Texture*>> pool;
    uint32_t poolBytes = 0, poolLimit = 0;
    bool poolSized = false;

    // Decoded textures are kept between frames, and decoded again when the data they came from changes
    uint8_t lastAlphaKinds = UNKNOWN_ALPHA;
    struct CachedTexture {
        uint8_t alphaKinds = UNKNOWN_ALPHA;
        GX2Texture *texture;
        uint64_t texelHash, paletteHash;
        uint32_t frame;
        uint32_t texelChanges, paletteChanges; // Texture and palette mapping changes when its data was last checked
        std::vector<uint16_t> bases; // The palette bases a compressed texture's blocks pick
    };
    std::unordered_map<uint64_t, CachedTexture> textures;

    // Texel hashes are shared by every palette a texture is used with, since some games draw one texture with dozens
    struct TexelHash {
        uint64_t hash;
        uint32_t frame;
        uint32_t texelChanges; // Texture mapping changes when the data was hashed
        std::vector<uint16_t> bases;
    };
    std::unordered_map<uint64_t, TexelHash> texelHashes;

    // Palette hashes are shared the same way by every texture using a palette, except compressed ones, whose blocks pick
    // parts of it; some games draw hundreds of textures with one 256-color palette and remap palettes every frame
    struct PaletteHash {
        uint64_t hash;
        uint32_t frame;
        uint32_t paletteChanges; // Palette mapping changes when the data was hashed
    };
    std::unordered_map<uint32_t, PaletteHash> paletteHashes;

    // Palette formats' color tables are shared the same way, by palette address, format and transparent0, and worked out
    // again only when the palette's hash changes: a game fading its palettes, like Bowser's Inside Story's flashes, has
    // every texture decoded each frame, and a 256-color table took 4 times as long as an 8x8 texture's texels
    struct PaletteTable {
        uint64_t hash;
        uint32_t frame;
        bool valid;
        uint32_t table[256];
    };
    std::unordered_map<uint32_t, PaletteTable> paletteTables;
    static const int EXPIRE_SLICES = 16; // How many frames it takes to look at every cached texture and hash for expiry
    int expireSlice = 0;
    std::vector<uint64_t> expired;
    std::vector<GX2Texture*> updated;
    std::vector<GpuDraw> draws;
    uint32_t frameCount = 0;
    uint64_t lastTextureKey = 0; // The last texture polygons used this frame; no key is 0, since textures have a format
    GX2Texture *lastTexture = nullptr;

    std::mutex mutex;
    std::condition_variable cond;
    Gpu3DRenderer *job = nullptr;
    std::atomic<bool> busy;
#ifdef GPU_CRC
    uint32_t jobFrame = 0; // The emulated frame a job was handed over in
    std::vector<uint32_t> crcs; // Records of frame, hash, polygon count and 3D display control, to write to gpucrc.bin
#endif

    static int threadEntry(int argc, void *argv);
    void run();
    void renderFrame(Gpu3DRenderer *renderer);
    GX2Texture *getTexture(Gpu3DRenderer *renderer, _Polygon *polygon, bool checkOpacity);
    GX2Texture *lookUpTexture(Gpu3DRenderer *renderer, _Polygon *polygon, uint64_t key, bool checkOpacity);
    GX2Texture *newTexture(_Polygon *polygon);
    void releaseTexture(GX2Texture *texture);
    void freeTextures();
public:
    void dropTextures();
    void releaseForeground();
    void acquireForeground();
    const GX2Texture &colorLayout(int scale) const { return views[scale - 2].colorTexture; }
    Gpu3DMemory memory();
};

Gpu3DMemory Gpu3DWiiU::memory() {
    // Add up what's already known about each allocation, once the last frame is done with the textures
    while (busy.load()) std::this_thread::yield();
    Gpu3DMemory info;
    const RenderTargets &view = views[2];
    for (const GX2Surface *surface : { &view.colorBuffer.surface, &view.attribBuffer.surface, &view.attribCompact.surface,
            &view.packedBuffer.surface, &view.nativeBuffer.surface, &view.depthBuffer.surface }) {
        if (surface == &view.attribCompact.surface && !view.ownsCompact) continue;
        info.targets += surface->imageSize;
        if (isMem1Image(surface->image)) info.targetsMem1 += surface->imageSize;
    }
    if (msaaState == 1) {
        for (const GX2Surface *surface : { &view.msaaColor.surface, &view.msaaAttribs.surface, &view.msaaDepth.surface,
                &view.resolved })
            info.multisample += surface->imageSize;
        info.multisample += view.msaaColor.aaSize;
    }
    for (auto &entry : textures) {
        if (!entry.second.texture) continue;
        info.textures += entry.second.texture->surface.imageSize;
        info.textureCount++;
    }
    info.pooled = poolBytes;
    info.poolLimit = poolLimit;
    return info;
}

bool Gpu3DWiiU::init() {
    // Load the shaders, which share one vertex shader and its layout
    const uint8_t *shaders[] = { gpu3d_color_gsh, gpu3d_modulate_gsh, gpu3d_decal_gsh, gpu3d_modtrans_gsh, gpu3d_edge_gsh,
        gpu3d_fog_gsh, gpu3d_aa_gsh, gpu3d_toon_gsh, gpu3d_pack_gsh, gpu3d_clear_gsh, gpu3d_fill_gsh, gpu3d_copy_gsh,
        gpu3d_toontrans_gsh };
    for (int i = 0; i < int(sizeof(shaders) / sizeof(shaders[0])); i++) {
        if (!WHBGfxLoadGFDShaderGroup(&groups[i], 0, shaders[i])) return false;
        WHBGfxInitShaderAttribute(&groups[i], "position", 0, offsetof(GpuVertex, pos), GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
        WHBGfxInitShaderAttribute(&groups[i], "tex_coords", 0, offsetof(GpuVertex, tex), GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
        WHBGfxInitShaderAttribute(&groups[i], "vtx_color", 0, offsetof(GpuVertex, color), GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
        WHBGfxInitShaderAttribute(&groups[i], "vtx_attr", 0, offsetof(GpuVertex, attrib), GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
        WHBGfxInitShaderAttribute(&groups[i], "tex_bounds", 0, offsetof(GpuVertex, bounds), GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
        if (!WHBGfxInitFetchShader(&groups[i])) return false;

        // The assembler can only enable the red channel of a second output, so enable all of them here
        if (i < 4 || i == 7 || i == 9 || i == 10 || i == 12) groups[i].pixelShader->regs.cb_shader_mask = 0xFF;
        if (i == 4) groups[i].pixelShader->regs.cb_shader_mask = 0x1F; // Edge marking only changes the coverage, in red
    }
    if (!WHBGfxLoadGFDShaderGroup(&markGroup, 0, gpu3d_mark_gsh)) return false;
    WHBGfxInitShaderAttribute(&markGroup, "position", 0, offsetof(GpuVertex, pos), GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
    if (!WHBGfxInitFetchShader(&markGroup)) return false;
    if (!WHBGfxLoadGFDShaderGroup(&farGroup, 0, gpu3d_color_gsh)) return false;
    WHBGfxInitShaderAttribute(&farGroup, "position", 0, offsetof(GpuVertex, far), GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
    WHBGfxInitShaderAttribute(&farGroup, "tex_coords", 0, offsetof(GpuVertex, tex), GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
    WHBGfxInitShaderAttribute(&farGroup, "vtx_color", 0, offsetof(GpuVertex, color), GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
    WHBGfxInitShaderAttribute(&farGroup, "vtx_attr", 0, offsetof(GpuVertex, attrib), GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
    WHBGfxInitShaderAttribute(&farGroup, "tex_bounds", 0, offsetof(GpuVertex, bounds), GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
    if (!WHBGfxInitFetchShader(&farGroup)) return false;
    farGroup.pixelShader->regs.cb_shader_mask = 0xFF;

    // The row shader reads its corners from a buffer of 4 vertices, and the records once for each instance, one a quad
    if (!WHBGfxLoadGFDShaderGroup(&rowGroup, 0, gpu3d_rows_gsh)) return false;
    WHBGfxInitShaderAttribute(&rowGroup, "corner", 1, 0, GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
    // The integers are fetched as they are, which wut has no name for, and the shader converts them
    const GX2AttribFormat ints = GX2AttribFormat(GX2_ATTRIB_FLAG_INTEGER | GX2_ATTRIB_TYPE_32_32_32_32);
    WHBGfxInitShaderAttribute(&rowGroup, "row_z", 2, offsetof(RowRecord, z), ints);
    WHBGfxInitShaderAttribute(&rowGroup, "row_rg", 2, offsetof(RowRecord, rg), ints);
    WHBGfxInitShaderAttribute(&rowGroup, "row_bs", 2, offsetof(RowRecord, bs), ints);
    WHBGfxInitShaderAttribute(&rowGroup, "row_tx", 2, offsetof(RowRecord, tx), ints);
    WHBGfxInitShaderAttribute(&rowGroup, "row_place", 2, offsetof(RowRecord, place), ints);
    WHBGfxInitShaderAttribute(&rowGroup, "row_bounds", 2, offsetof(RowRecord, bounds), GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
    WHBGfxInitShaderAttribute(&rowGroup, "row_misc", 2, offsetof(RowRecord, misc), GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
    for (uint32_t i = 1; i < rowGroup.numAttributes; i++) {
        rowGroup.attributes[i].type = GX2_ATTRIB_INDEX_PER_INSTANCE;
        rowGroup.attributes[i].aluDivisor = 1;
        // All 4 components, like the float ones; libwhb doesn't know the integer format, and would give 0, 0, 0, 1
        rowGroup.attributes[i].mask = rowGroup.attributes[0].mask;
    }
    if (!WHBGfxInitFetchShader(&rowGroup)) return false;

    // Polygons cut into bands keep the values their shaders work texture coordinates out from in the texture bounds and
    // far position, which they don't otherwise use
    const uint8_t *bandShaders[13] = {};
    bandShaders[1] = gpu3d_band_modulate_gsh;
    bandShaders[2] = gpu3d_band_decal_gsh;
    bandShaders[3] = gpu3d_band_modtrans_gsh;
    bandShaders[7] = gpu3d_band_toon_gsh;
    bandShaders[12] = gpu3d_band_toontrans_gsh;
    for (int i = 0; i < 13; i++) {
        if (!bandShaders[i]) continue;
        if (!WHBGfxLoadGFDShaderGroup(&bandGroups[i], 0, bandShaders[i])) return false;
        WHBGfxInitShaderAttribute(&bandGroups[i], "position", 0, offsetof(GpuVertex, pos), GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
        WHBGfxInitShaderAttribute(&bandGroups[i], "tex_coords", 0, offsetof(GpuVertex, tex), GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
        WHBGfxInitShaderAttribute(&bandGroups[i], "vtx_color", 0, offsetof(GpuVertex, color), GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
        WHBGfxInitShaderAttribute(&bandGroups[i], "vtx_attr", 0, offsetof(GpuVertex, attrib), GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
        WHBGfxInitShaderAttribute(&bandGroups[i], "band_coords", 0, offsetof(GpuVertex, bounds), GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
        WHBGfxInitShaderAttribute(&bandGroups[i], "band_q", 0, offsetof(GpuVertex, far), GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32);
        if (!WHBGfxInitFetchShader(&bandGroups[i])) return false;
        bandGroups[i].pixelShader->regs.cb_shader_mask = 0xFF;
    }

    // These pixel shaders share the ordinary groups' vertex and fetch shaders.
    if (!WHBGfxLoadGFDShaderGroup(&depthColor, 0, gpu3d_depth_color_gsh) ||
        !WHBGfxLoadGFDShaderGroup(&depthMod[0], 0, gpu3d_depth_modulate_gsh) ||
        !WHBGfxLoadGFDShaderGroup(&depthMod[1], 0, gpu3d_depth_band_modulate_gsh) ||
        !WHBGfxLoadGFDShaderGroup(&tiledAA, 0, gpu3d_aa_tiled_gsh) ||
        !WHBGfxLoadGFDShaderGroup(&depthFill, 0, gpu3d_depth_fill_gsh) ||
        !WHBGfxLoadGFDShaderGroup(&liteMod[0], 0, gpu3d_lite_modulate_gsh) ||
        !WHBGfxLoadGFDShaderGroup(&liteMod[1], 0, gpu3d_lite_band_modulate_gsh) ||
        !WHBGfxLoadGFDShaderGroup(&msAttr[0], 0, gpu3d_ms_attr_gsh) ||
        !WHBGfxLoadGFDShaderGroup(&msAttr[1], 0, gpu3d_ms_band_attr_gsh)) return false;
    for (auto *g : { &depthColor, &depthMod[0], &depthMod[1] })
        g->pixelShader->regs.cb_shader_mask = 0x1F;
    for (auto &g : msAttr)
        g.pixelShader->regs.cb_shader_mask = 0xFF;

    // Set up nearest-neighbor samplers for each combination of clamping, repeating and flipping
    static const GX2TexClampMode modes[] = { GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_CLAMP_MODE_WRAP, GX2_TEX_CLAMP_MODE_MIRROR };
    for (int i = 0; i < 9; i++) {
        GX2InitSampler(&samplers[i], GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_XY_FILTER_MODE_POINT);
        GX2InitSamplerClamping(&samplers[i], modes[i % 3], modes[i / 3], GX2_TEX_CLAMP_MODE_CLAMP);
    }

    // Reserve the images before a ROM or its texture cache can fragment the heap.
    for (int i = 2; i >= 0; i--)
        if (!views[i].init(i + 2, i == 2 ? nullptr : &views[2])) return false;

    // Create the toon color texture and a white one, which are small textures like the edge colors
    auto smallTexture = [](GX2Texture &texture, uint32_t width, uint32_t height = 1,
            GX2SurfaceFormat format = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8, uint32_t compMap = 0x00010203) {
        memset(&texture, 0, sizeof(texture));
        texture.surface.dim = GX2_SURFACE_DIM_TEXTURE_2D;
        texture.surface.width = width;
        texture.surface.height = height;
        texture.surface.depth = 1;
        texture.surface.mipLevels = 1;
        texture.surface.format = format;
        texture.surface.aa = GX2_AA_MODE1X;
        texture.surface.use = GX2_SURFACE_USE_TEXTURE;
        texture.surface.tileMode = GX2_TILE_MODE_LINEAR_ALIGNED;
        texture.viewNumSlices = 1;
        texture.compMap = compMap;
        GX2CalcSurfaceSizeAndAlignment(&texture.surface);
        GX2InitTextureRegs(&texture);
        texture.surface.image = MEMAllocFromDefaultHeapEx(texture.surface.imageSize, texture.surface.alignment);
        return texture.surface.image != nullptr;
    };
    if (!smallTexture(toonTexture, 32) || !smallTexture(whiteTexture, 1)) return false;

    // Create textures for the rear-plane bitmap, which has 256x256 colors, and depths with fog flags
    if (!smallTexture(clearColorTexture, 256, 256) ||
            !smallTexture(clearDepthTexture, 256, 256, GX2_SURFACE_FORMAT_FLOAT_R32_G32, 0x00010405))
        return false;
    *(uint32_t*)whiteTexture.surface.image = 0xFFFFFFFF;
    DCFlushRange(whiteTexture.surface.image, whiteTexture.surface.imageSize);

    // Create the edge color texture
    memset(&edgeTexture, 0, sizeof(edgeTexture));
    edgeTexture.surface.dim = GX2_SURFACE_DIM_TEXTURE_2D;
    edgeTexture.surface.width = 8;
    edgeTexture.surface.height = 1;
    edgeTexture.surface.depth = 1;
    edgeTexture.surface.mipLevels = 1;
    edgeTexture.surface.format = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8;
    edgeTexture.surface.aa = GX2_AA_MODE1X;
    edgeTexture.surface.use = GX2_SURFACE_USE_TEXTURE;
    edgeTexture.surface.tileMode = GX2_TILE_MODE_LINEAR_ALIGNED;
    edgeTexture.viewNumSlices = 1;
    edgeTexture.compMap = 0x00010203;
    GX2CalcSurfaceSizeAndAlignment(&edgeTexture.surface);
    GX2InitTextureRegs(&edgeTexture);
    edgeTexture.surface.image = MEMAllocFromDefaultHeapEx(edgeTexture.surface.imageSize, edgeTexture.surface.alignment);

    // Create the fog density texture, with an entry for each of the 0x8000 depth steps
    memset(&fogTexture, 0, sizeof(fogTexture));
    fogTexture.surface.dim = GX2_SURFACE_DIM_TEXTURE_2D;
    fogTexture.surface.width = 256;
    fogTexture.surface.height = 128;
    fogTexture.surface.depth = 1;
    fogTexture.surface.mipLevels = 1;
    fogTexture.surface.format = GX2_SURFACE_FORMAT_UNORM_R8;
    fogTexture.surface.aa = GX2_AA_MODE1X;
    fogTexture.surface.use = GX2_SURFACE_USE_TEXTURE;
    fogTexture.surface.tileMode = GX2_TILE_MODE_LINEAR_ALIGNED;
    fogTexture.viewNumSlices = 1;
    fogTexture.compMap = 0x00040405;
    GX2CalcSurfaceSizeAndAlignment(&fogTexture.surface);
    GX2InitTextureRegs(&fogTexture);
    fogTexture.surface.image = MEMAllocFromDefaultHeapEx(fogTexture.surface.imageSize, fogTexture.surface.alignment);
    fogSettings[34] = 0xFF; // Not a valid shift, so the densities are made the first time

    // Allocate the vertex buffer and a context state of its own, so the UI's state isn't disturbed
    // There's room for a screen-sized quad at the end, for edge marking, fog, and clearing shadow marks
    vertices = (GpuVertex*)MEMAllocFromDefaultHeapEx((MAX_VERTICES + 6) * sizeof(GpuVertex), GX2_VERTEX_BUFFER_ALIGNMENT);
    rowRecords = (RowRecord*)MEMAllocFromDefaultHeapEx(MAX_ROW_QUADS * sizeof(RowRecord), GX2_VERTEX_BUFFER_ALIGNMENT);
    rowCorners = (float(*)[4])MEMAllocFromDefaultHeapEx(4 * sizeof(float[4]), GX2_VERTEX_BUFFER_ALIGNMENT);
    if (!vertices || !rowRecords || !rowCorners) return false;
    // Going around the quad from the top left, like the vertices of quads drawn from vertices
    static const float corners[4][4] = { { 0, 0, 0, 0 }, { 0, 1, 0, 0 }, { 1, 1, 0, 0 }, { 1, 0, 0, 0 } };
    memcpy(rowCorners, corners, sizeof(corners));
    DCFlushRange(rowCorners, sizeof(corners));
    edgeIndices = (uint16_t*)MEMAllocFromDefaultHeapEx(MAX_EDGE_INDICES * sizeof(uint16_t), GX2_INDEX_BUFFER_ALIGNMENT);
    ownEdgeIndices = (uint16_t*)MEMAllocFromDefaultHeapEx(MAX_EDGE_INDICES * sizeof(uint16_t), GX2_INDEX_BUFFER_ALIGNMENT);
    if (!edgeIndices || !ownEdgeIndices) return false;
    state = (GX2ContextState*)MEMAllocFromDefaultHeapEx(sizeof(GX2ContextState), GX2_CONTEXT_STATE_ALIGNMENT);
    if (!edgeTexture.surface.image || !fogTexture.surface.image || !state) return false;
    GX2SetupContextStateEx(state, TRUE);

    // Render on a thread on the UI's core, which has to be the one that uses GX2, with priority over the UI
    busy.store(false);
    return WorkerThread::createThread(threadEntry, (void*)this, 0x10000, OSGetThreadPriority(OSGetCurrentThread()) - 1,
        OS_THREAD_ATTRIB_AFFINITY_CPU2) != nullptr;
}

int Gpu3DWiiU::threadEntry(int, void *argv) {
#if defined(PROFILE_EMU) && defined(HEARTBEAT)
    FrameTrace::startRenderer();
#endif
    ((Gpu3DWiiU*)argv)->run();
#if defined(PROFILE_EMU) && defined(HEARTBEAT)
    FrameTrace::stopRenderer();
#endif
    return 0;
}

bool RenderTargets::init(int scale, const RenderTargets *storage) {
    // Create the color buffer, tiled since the GPU draws to tiled surfaces much faster, clears included; dump builds
    // keep the render targets linear so the CPU can read them
#ifdef GPU_DUMP
    const GX2TileMode targetTiling = GX2_TILE_MODE_LINEAR_ALIGNED;
#else
    const GX2TileMode targetTiling = GX2_TILE_MODE_DEFAULT;
#endif
    memset(&colorBuffer, 0, sizeof(colorBuffer));
    colorBuffer.surface.dim = GX2_SURFACE_DIM_TEXTURE_2D;
    colorBuffer.surface.width = 256 * scale;
    colorBuffer.surface.height = 192 * scale;
    colorBuffer.surface.depth = 1;
    colorBuffer.surface.mipLevels = 1;
    colorBuffer.surface.format = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8;
    colorBuffer.surface.aa = GX2_AA_MODE1X;
    colorBuffer.surface.use = (GX2SurfaceUse)(GX2_SURFACE_USE_COLOR_BUFFER | GX2_SURFACE_USE_TEXTURE);
    colorBuffer.surface.tileMode = targetTiling;
    colorBuffer.viewNumSlices = 1;
    GX2CalcSurfaceSizeAndAlignment(&colorBuffer.surface);
    GX2InitColorBufferRegs(&colorBuffer);
    if (!bindTargetImage(colorBuffer.surface, storage ? &storage->colorBuffer.surface : nullptr, true)) return false;

    // Create a float buffer for the attributes, written as a second render target
    // Each pixel has the ID and flags, and the depth the DS would compare, which the shaders get by dividing the last 2
    // attributes: W interpolates to itself across the screen, and Z times W over W interpolates to Z
    memset(&attribBuffer, 0, sizeof(attribBuffer));
    attribBuffer.surface = colorBuffer.surface;
    attribBuffer.surface.format = GX2_SURFACE_FORMAT_FLOAT_R32_G32;
    attribBuffer.surface.use = (GX2SurfaceUse)(GX2_SURFACE_USE_COLOR_BUFFER | GX2_SURFACE_USE_TEXTURE);
    attribBuffer.surface.image = nullptr;
    attribBuffer.surface.tileMode = targetTiling;
    attribBuffer.surface.swizzle = 0;
    attribBuffer.viewNumSlices = 1;
    GX2CalcSurfaceSizeAndAlignment(&attribBuffer.surface);
    GX2InitColorBufferRegs(&attribBuffer);
    if (!bindTargetImage(attribBuffer.surface, storage ? &storage->attribBuffer.surface : nullptr, true)) return false;
    memset(&attribTexture, 0, sizeof(attribTexture));
    attribTexture.surface = attribBuffer.surface;
    attribTexture.surface.use = GX2_SURFACE_USE_TEXTURE;
    attribTexture.viewNumSlices = 1;
    attribTexture.compMap = 0x00010405;
    GX2InitTextureRegs(&attribTexture);

    // Create another attributes buffer with half the bits, for frames without edge marking; drawing to it takes
    // noticeably less time in high-res, and fog and anti-aliasing work with its precision
    memset(&attribCompact, 0, sizeof(attribCompact));
    attribCompact.surface = colorBuffer.surface;
    attribCompact.surface.format = GX2_SURFACE_FORMAT_UNORM_R16_G16;
    attribCompact.surface.use = (GX2SurfaceUse)(GX2_SURFACE_USE_COLOR_BUFFER | GX2_SURFACE_USE_TEXTURE);
    attribCompact.surface.image = nullptr;
    attribCompact.surface.tileMode = targetTiling;
    attribCompact.surface.swizzle = 0;
    attribCompact.viewNumSlices = 1;
    GX2CalcSurfaceSizeAndAlignment(&attribCompact.surface);
    GX2InitColorBufferRegs(&attribCompact);
    if (storage) {
        if (!bindTargetImage(attribCompact.surface, &storage->attribCompact.surface)) return false;
    }
    else if (!bindTargetImage(attribCompact.surface, &attribBuffer.surface)) {
        if (!bindTargetImage(attribCompact.surface, nullptr)) return false;
        ownsCompact = true;
    }
    memset(&attribCompactTexture, 0, sizeof(attribCompactTexture));
    attribCompactTexture.surface = attribCompact.surface;
    attribCompactTexture.surface.use = GX2_SURFACE_USE_TEXTURE;
    attribCompactTexture.viewNumSlices = 1;
    attribCompactTexture.compMap = 0x00010405;
    GX2InitTextureRegs(&attribCompactTexture);

    // Depth-only crack filling reuses the compact attribute storage at each resolution.
    crackDepth.surface = attribCompact.surface;
    crackDepth.surface.format = GX2_SURFACE_FORMAT_UNORM_R16;
    crackDepth.surface.image = nullptr;
    crackDepth.surface.tileMode = targetTiling;
    crackDepth.surface.swizzle = 0;
    crackDepth.viewNumSlices = 1;
    GX2CalcSurfaceSizeAndAlignment(&crackDepth.surface);
    GX2InitColorBufferRegs(&crackDepth);
    if (bindTargetImage(crackDepth.surface, &attribCompact.surface)) {
        crackDepthTexture.surface = crackDepth.surface;
        crackDepthTexture.surface.use = GX2_SURFACE_USE_TEXTURE;
        crackDepthTexture.viewNumSlices = 1;
        crackDepthTexture.compMap = 0x00040405;
        GX2InitTextureRegs(&crackDepthTexture);
    }

    // Let the colors be read as a texture too, and create the linear layout for packed frames
    memset(&colorTexture, 0, sizeof(colorTexture));
    colorTexture.surface = colorBuffer.surface;
    colorTexture.surface.use = GX2_SURFACE_USE_TEXTURE;
    colorTexture.viewNumSlices = 1;
    colorTexture.compMap = 0x00010203;
    GX2InitTextureRegs(&colorTexture);
    GX2Texture *fullViews[] = { &attribTexture, &attribCompactTexture, &colorTexture };
    GX2Texture *nativeViews[] = { &attribTextureNative, &attribCompactTextureNative, &colorTextureNative };
    for (int i = 0; i < 3; i++) {
        *nativeViews[i] = *fullViews[i];
        nativeViews[i]->surface.width = 256;
        nativeViews[i]->surface.height = 192;
        GX2InitTextureRegs(nativeViews[i]);
    }
    memset(&packedBuffer, 0, sizeof(packedBuffer));
    packedBuffer.surface = colorBuffer.surface;
    packedBuffer.surface.use = (GX2SurfaceUse)(GX2_SURFACE_USE_COLOR_BUFFER | GX2_SURFACE_USE_TEXTURE);
    packedBuffer.surface.image = nullptr;
    packedBuffer.surface.tileMode = GX2_TILE_MODE_LINEAR_ALIGNED;
    packedBuffer.surface.swizzle = 0;
    packedBuffer.viewNumSlices = 1;
    GX2CalcSurfaceSizeAndAlignment(&packedBuffer.surface);
    GX2InitColorBufferRegs(&packedBuffer);
    if (!bindTargetImage(packedBuffer.surface, storage ? &storage->packedBuffer.surface : nullptr)) return false;
    memset(&packedTexture, 0, sizeof(packedTexture));
    packedTexture.surface = packedBuffer.surface;
    packedTexture.surface.use = GX2_SURFACE_USE_TEXTURE;
    packedTexture.viewNumSlices = 1;
    packedTexture.compMap = 0x00010203;
    GX2InitTextureRegs(&packedTexture);

    // Create a linear buffer for high-res frames copied down to the DS's resolution, since the CPU only reads every
    // other pixel of every other row, and reading those from the packed frame misses the cache twice as often
    memset(&nativeBuffer, 0, sizeof(nativeBuffer));
    nativeBuffer.surface = packedBuffer.surface;
    nativeBuffer.surface.width = 256;
    nativeBuffer.surface.height = 192;
    nativeBuffer.surface.use = GX2_SURFACE_USE_COLOR_BUFFER;
    nativeBuffer.surface.image = nullptr;
    GX2CalcSurfaceSizeAndAlignment(&nativeBuffer.surface);
    GX2InitColorBufferRegs(&nativeBuffer);
    if (!bindTargetImage(nativeBuffer.surface, storage ? &storage->nativeBuffer.surface : nullptr)) return false;

    memset(&depthBuffer, 0, sizeof(depthBuffer));
    depthBuffer.surface.dim = GX2_SURFACE_DIM_TEXTURE_2D;
    depthBuffer.surface.width = 256 * scale;
    depthBuffer.surface.height = 192 * scale;
    depthBuffer.surface.depth = 1;
    depthBuffer.surface.mipLevels = 1;
    // The depth is 24-bit fixed point with 8-bit stencil, which matches the DS's Z-buffer precision
    // Stencil doesn't seem to work with the 32-bit float format, and the 24-bit float one loses too much precision
    // with W-buffering, which is handled by scaling depths into a good range each frame
    depthBuffer.surface.format = GX2_SURFACE_FORMAT_UNORM_R24_X8;
    depthBuffer.surface.aa = GX2_AA_MODE1X;
    depthBuffer.surface.use = GX2_SURFACE_USE_DEPTH_BUFFER;
    depthBuffer.surface.tileMode = GX2_TILE_MODE_DEFAULT;
    depthBuffer.viewNumSlices = 1;
    depthBuffer.depthClear = 1.0f;
    GX2CalcSurfaceSizeAndAlignment(&depthBuffer.surface);
    GX2InitDepthBufferRegs(&depthBuffer);
    if (!bindTargetImage(depthBuffer.surface, storage ? &storage->depthBuffer.surface : nullptr, true)) return false;

    return true;
}

bool RenderTargets::initMultisampling(const RenderTargets *storage) {
    // Create the multisampled buffers for anti-aliasing, with 4 samples per pixel; color buffers also need an
    // auxiliary buffer, which starts out filled with the value that marks it as cleared
    auto multisample = [](GX2ColorBuffer &buffer, const GX2Surface &like, const GX2ColorBuffer *owner) {
        memset(&buffer, 0, sizeof(buffer));
        buffer.surface = like;
        buffer.surface.aa = GX2_AA_MODE4X;
        buffer.surface.use = GX2_SURFACE_USE_COLOR_BUFFER;
        buffer.surface.tileMode = GX2_TILE_MODE_DEFAULT;
        buffer.surface.image = nullptr;
        buffer.viewNumSlices = 1;
        GX2CalcSurfaceSizeAndAlignment(&buffer.surface);
        uint32_t size, alignment;
        GX2CalcColorBufferAuxInfo(&buffer, &size, &alignment);
        if (!bindTargetImage(buffer.surface, owner ? &owner->surface : nullptr)) return false;
        buffer.aaSize = size;
        if (owner) {
            if (size > owner->aaSize || (uintptr_t(owner->aaBuffer) & (alignment - 1))) return false;
            buffer.aaBuffer = owner->aaBuffer;
        }
        else {
            buffer.aaBuffer = memalign(alignment, size);
            if (!buffer.aaBuffer) return false;
            memset(buffer.aaBuffer, 0xCC, size);
            DCFlushRange(buffer.aaBuffer, size);
        }
        GX2InitColorBufferRegs(&buffer);
        return true;
    };
    memset(&msaaDepth, 0, sizeof(msaaDepth));
    msaaDepth.surface = depthBuffer.surface;
    msaaDepth.surface.aa = GX2_AA_MODE4X;
    msaaDepth.surface.image = nullptr;
    msaaDepth.viewNumSlices = 1;
    msaaDepth.depthClear = 1.0f;
    GX2CalcSurfaceSizeAndAlignment(&msaaDepth.surface);
    GX2InitDepthBufferRegs(&msaaDepth);
    if (!bindTargetImage(msaaDepth.surface, storage ? &storage->msaaDepth.surface : nullptr)) return false;
    memset(&resolved, 0, sizeof(resolved));
    resolved = colorBuffer.surface;
    resolved.tileMode = GX2_TILE_MODE_DEFAULT;
    resolved.image = nullptr;
    GX2CalcSurfaceSizeAndAlignment(&resolved);
    if (!bindTargetImage(resolved, storage ? &storage->resolved : nullptr)) return false;
    return multisample(msaaColor, colorBuffer.surface, storage ? &storage->msaaColor : nullptr) &&
        multisample(msaaAttribs, attribBuffer.surface, storage ? &storage->msaaAttribs : nullptr);
}

void Gpu3DWiiU::render(Gpu3DRenderer *renderer) {
    // Wait for the last frame to finish in case it was skipped, and then hand over the next one
    HB_TIMER(hbWait);
    while (busy.load()) std::this_thread::yield();
    HB_ADD_US(HB_EMU_3D_WAIT_US, hbWait);
    std::lock_guard<std::mutex> guard(mutex);
    busy.store(true);
    job = renderer;
#ifdef GPU_CRC
    jobFrame = renderer->getCore()->gpu.frameNumber;
#endif
    cond.notify_one();
}

void Gpu3DWiiU::run() {
    // Render frames as they're handed over
    while (true) {
        GPU_STAGE(1);
        std::unique_lock<std::mutex> lock(mutex);
        cond.wait(lock, [&] { return job != nullptr; });
        Gpu3DRenderer *renderer = job;
        job = nullptr;
        lock.unlock();
        renderFrame(renderer);
        gpu3dFrames = gpu3dFrames + 1;
        HB_INC(HB_GPU_FRAMES);
        busy.store(false);
    }
}

void Gpu3DWiiU::freeTextures() {
    // Let go of textures that haven't been used for a couple of seconds, which the GPU has finished with
    // Each frame looks at a sixteenth of each table's buckets, so walking scenes of hundreds of small textures, like
    // Bowser's Inside Story's sprites drawn with 3D, takes a small, even time each frame instead of walking all of them every frame
    HB_TICK_TIMER(hbExpire);
    expireSlice = (expireSlice + 1) % EXPIRE_SLICES;
    auto expire = [&](auto &table, auto release) {
        size_t buckets = table.bucket_count();
        size_t first = buckets * expireSlice / EXPIRE_SLICES, last = buckets * (expireSlice + 1) / EXPIRE_SLICES;
        expired.clear();
        for (size_t b = first; b < last; b++)
            for (auto it = table.begin(b); it != table.end(b); it++)
                if (frameCount - it->second.frame > 120) expired.push_back(it->first);
        for (uint64_t key: expired) {
            auto it = table.find(key);
            release(it->second);
            table.erase(it);
        }
    };
    expire(textures, [&](CachedTexture &cached) { if (cached.texture) releaseTexture(cached.texture); });
    expire(texelHashes, [](TexelHash&) {});
    expire(paletteHashes, [](PaletteHash&) {});
    expire(paletteTables, [](PaletteTable&) {});

    // Size the pool once a game is running; finding malloc's free memory walks all its free blocks, which is slow
#ifndef GPU_NO_TEXTURE_POOL
    // Debug builds can leave it out, to time creating and freeing textures
    if (!poolSized) {
        poolLimit = std::min<size_t>(freeHeapBytes() / 4, UINT32_MAX);
        poolSized = true;
    }
#endif
    HB_ADD_TICKS(HB_GPU_TEX_EXPIRE_US, hbExpire);
#ifdef HEARTBEAT
    uint32_t bytes = 0;
    for (auto &entry: textures)
        if (entry.second.texture) bytes += entry.second.texture->surface.imageSize;
    HB_SET(HB_GPU_TEXTURES, textures.size());
    HB_SET(HB_GPU_TEXTURE_KB, bytes >> 10);
    HB_SET(HB_GPU_TEX_POOL_KB, poolBytes >> 10);
    HB_SET(HB_GPU_TEX_POOL_LIMIT_KB, poolLimit >> 10);
#endif
}

GX2Texture *Gpu3DWiiU::newTexture(_Polygon *polygon) {
    // Reuse a texture of the size from the pool if there is one
    auto it = pool.find((polygon->sizeS << 16) | polygon->sizeT);
    if (it != pool.end() && !it->second.empty()) {
        GX2Texture *texture = it->second.back();
        it->second.pop_back();
        poolBytes -= texture->surface.imageSize;
        HB_INC(HB_GPU_TEX_POOLED);
        return texture;
    }

    // Otherwise create one
    HB_TICK_TIMER(hbSetup);
    GX2Texture *texture = new GX2Texture;
    memset(texture, 0, sizeof(GX2Texture));
    texture->surface.dim = GX2_SURFACE_DIM_TEXTURE_2D;
    texture->surface.width = polygon->sizeS;
    texture->surface.height = polygon->sizeT;
    texture->surface.depth = 1;
    texture->surface.mipLevels = 1;
    texture->surface.format = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8;
    texture->surface.aa = GX2_AA_MODE1X;
    texture->surface.use = GX2_SURFACE_USE_TEXTURE;
    texture->surface.tileMode = GX2_TILE_MODE_LINEAR_ALIGNED;
    texture->viewNumSlices = 1;
    texture->compMap = 0x00010203;
    GX2CalcSurfaceSizeAndAlignment(&texture->surface);
    GX2InitTextureRegs(texture);
    HB_ADD_TICKS(HB_GPU_TEX_SETUP_US, hbSetup);

    // Textures come from malloc's memory, like the ROM, so the pool can be sized from what's left of it
    HB_TICK_TIMER(hbAlloc);
    texture->surface.image = memalign(texture->surface.alignment, texture->surface.imageSize);
    HB_ADD_TICKS(HB_GPU_TEX_ALLOC_US, hbAlloc);
    if (!texture->surface.image) {
        delete texture;
        return nullptr;
    }
    HB_INC(HB_GPU_TEX_ALLOCS);
    return texture;
}

void Gpu3DWiiU::releaseTexture(GX2Texture *texture) {
    // Put a texture no longer used in the pool, or free it if that's full
    if (poolBytes + texture->surface.imageSize <= poolLimit) {
        pool[(texture->surface.width << 16) | texture->surface.height].push_back(texture);
        poolBytes += texture->surface.imageSize;
        return;
    }
    free(texture->surface.image);
    delete texture;
    HB_INC(HB_GPU_TEX_FREES);
}

void Gpu3DWiiU::dropTextures() {
    // Free every texture when a game is closed, so their memory is there for the next game's ROM; nothing is drawing,
    // since there's no core, and the GPU finished with each frame before it was handed back
    while (busy.load()) std::this_thread::yield();
    if (preparedStamp) GX2WaitTimeStamp(preparedStamp);
    preparedStamp = 0;
    for (auto &entry: textures) {
        if (entry.second.texture) {
            free(entry.second.texture->surface.image);
            delete entry.second.texture;
        }
    }
    textures.clear();
    texelHashes.clear();
    paletteHashes.clear();
    paletteTables.clear();
    for (auto &sizes: pool) {
        for (GX2Texture *texture: sizes.second) {
            free(texture->surface.image);
            delete texture;
        }
    }
    pool.clear();
    poolBytes = 0;
    poolSized = false;
    lastTextureKey = 0;
    lastTexture = nullptr;
}

void Gpu3DWiiU::releaseForeground() {
    // The system takes MEM1 back while the foreground is away, so let the GPU finish everything drawing into targets
    // there; the core is stopped, so no new frame comes
    while (busy.load()) std::this_thread::yield();
    std::lock_guard<std::mutex> guard(gx2Mutex);
    GX2DrawDone();
}

void Gpu3DWiiU::acquireForeground() {
    // WHB set its MEM1 heap up again the same way, so reserving the same blocks in the same order should give the same
    // places; if one lands elsewhere, or doesn't fit, point the targets there or at new memory in MEM2. What the targets
    // held is gone, but each frame draws them again from the start
    for (auto it = mem1Blocks.begin(); it != mem1Blocks.end();) {
        void *old = it->image;
        void *image = allocMem1(it->size, it->alignment);
        bool inMem1 = image != nullptr;
        if (!image) {
            image = memalign(it->alignment, it->size);
            if (!image) OSFatal("Maelle: no memory left for the GPU 3D renderer's targets.");
            DCFlushRange(image, it->size);
        }
        if (image != old) {
            for (RenderTargets &view : views)
                for (GX2Surface *surface : view.surfaces())
                    if (surface->image == old) surface->image = image;
        }
        if (inMem1) {
            it->image = image;
            ++it;
        }
        else it = mem1Blocks.erase(it);
    }
}

GX2Texture *Gpu3DWiiU::getTexture(Gpu3DRenderer *renderer, _Polygon *polygon, bool checkOpacity) {
    // Look up the texture by everything that affects how it decodes; sizes are powers of 2 from 8 to 1024
    uint64_t key = polygon->textureAddr | (uint64_t(polygon->paletteAddr) << 19) |
        (uint64_t(__builtin_ctz(polygon->sizeS) - 3) << 36) | (uint64_t(__builtin_ctz(polygon->sizeT) - 3) << 39) |
        (uint64_t(polygon->textureFmt) << 42) | (uint64_t(polygon->transparent0) << 45);

    // Polygons in a row often share a texture, so the lookup is only needed when it changes
    if (key != lastTextureKey) {
        lastTexture = lookUpTexture(renderer, polygon, key, checkOpacity);
        lastTextureKey = key;
    }
    return lastTexture;
}

GX2Texture *Gpu3DWiiU::lookUpTexture(Gpu3DRenderer *renderer, _Polygon *polygon, uint64_t key, bool checkOpacity) {
    CachedTexture &cached = textures[key];
    lastAlphaKinds = cached.alphaKinds;
    if (cached.texture && cached.frame == frameCount) return cached.texture;

    // Check the texture once per frame, which only takes hashing its data if the texture or palette mappings changed, and
    // keep the decoded copy if the data is the same; the counts are read first, so a change during this gets checked next
    // frame. Texels are only hashed again after a texture mapping change, which also covers compressed textures' block
    // data, read with their palettes
    cached.frame = frameCount;
    Memory &memory = renderer->getCore()->memory;
    uint32_t texelChanges = memory.textureMapChanges, paletteChanges = memory.paletteMapChanges;
    bool texelsChanged = !cached.texture || cached.texelChanges != texelChanges;
    if (!texelsChanged && cached.paletteChanges == paletteChanges) return cached.texture;
    HB_TICK_TIMER(hbHash);
    cached.texelChanges = texelChanges;
    cached.paletteChanges = paletteChanges;
    uint64_t texelHash = cached.texelHash;
    if (texelsChanged) {
        // The data is hashed once per mapping change, by texture address, size and format, whatever the palette
        uint64_t texelKey = key & ~(uint64_t(0x1FFFF) << 19) & ~(uint64_t(1) << 45);
        TexelHash &shared = texelHashes[texelKey];
        if (shared.frame == 0 || shared.texelChanges != texelChanges) {
            shared.hash = renderer->hashTexture(polygon, false, shared.bases);
            shared.texelChanges = texelChanges;
        }
        shared.frame = frameCount;
        texelHash = shared.hash;
        cached.bases = shared.bases;
    }
    uint64_t paletteHash;
    if (polygon->textureFmt == 5) {
        paletteHash = renderer->hashTexture(polygon, true, cached.bases);
    }
    else {
        // Other formats hash the palette by its address and the format's size alone
        PaletteHash &shared = paletteHashes[polygon->paletteAddr | (polygon->textureFmt << 17)];
        if (shared.frame == 0 || shared.paletteChanges != paletteChanges) {
            shared.hash = renderer->hashTexture(polygon, true, cached.bases);
            shared.paletteChanges = paletteChanges;
        }
        shared.frame = frameCount;
        paletteHash = shared.hash;
    }
    HB_ADD_TICKS(HB_GPU_TEX_HASH_US, hbHash);
    if (cached.texture && cached.texelHash == texelHash && cached.paletteHash == paletteHash) return cached.texture;
    cached.texelHash = texelHash;
    cached.paletteHash = paletteHash;

    // Get a texture the first time, from the pool or new
    GX2Texture *texture = cached.texture;
    if (!texture) {
        if (!(texture = newTexture(polygon))) {
            textures.erase(key);
            return nullptr;
        }
        cached.texture = texture;
    }

    // Decode the texture into it, with rows at its pitch, through its palette's shared color table if it has one
    HB_TICK_TIMER(hbDecode);
    PaletteTable *table = nullptr;
    uint8_t fmt = polygon->textureFmt;
    if (fmt != 0 && fmt != 5 && fmt != 7) {
        table = &paletteTables[polygon->paletteAddr | (fmt << 17) | (polygon->transparent0 << 20)];
        if (!table->valid || table->hash != paletteHash) {
            renderer->decodePaletteTable(polygon, table->table);
            table->hash = paletteHash;
            table->valid = true;
        }
        table->frame = frameCount;
    }
    renderer->decodeTexture(polygon, (uint32_t*)texture->surface.image, texture->surface.pitch, table ? table->table : nullptr);
    // Only the two formats with indexed alpha can need separate opaque and translucent passes.
    // Inspect the decoded image once, stopping as soon as both passes are known to be needed.
    // Textures decoded at native resolution keep both passes available after a scale change.
    lastAlphaKinds = cached.alphaKinds = UNKNOWN_ALPHA;
    if ((fmt == 1 || fmt == 6) && renderer->getScale() > 1) {
        unsigned kinds = 0;
        for (int y = 0; y < polygon->sizeT && kinds != (HAS_OPAQUE | HAS_PARTIAL); ++y) {
            const uint32_t *row = (const uint32_t*)texture->surface.image + y * texture->surface.pitch;
            for (int x = 0; x < polygon->sizeS; ++x) {
                uint8_t alpha = row[x] & 0xFF;
                if (alpha) kinds |= alpha == 255 ? HAS_OPAQUE : HAS_PARTIAL;
                if (kinds == (HAS_OPAQUE | HAS_PARTIAL)) break;
            }
        }
        lastAlphaKinds = cached.alphaKinds = kinds;
    }
    else if (checkOpacity) {
        // Texture and palette slots can be unmapped. Verify opacity on the decoded
        // texels and cache it with the image, ignoring padding at the end of rows.
        uint32_t mask = ~0u;
        for (int y = 0; y < polygon->sizeT && (mask & 0xFF) == 0xFF; ++y) {
            const uint32_t *row = (const uint32_t*)texture->surface.image + y * texture->surface.pitch;
            for (int x = 0; x < polygon->sizeS; x += 8) {
                uint32_t a = row[x] & row[x + 1] & row[x + 2] & row[x + 3];
                uint32_t b = row[x + 4] & row[x + 5] & row[x + 6] & row[x + 7];
                mask &= a & b;
            }
        }
        if ((mask & 0xFF) == 0xFF) lastAlphaKinds = cached.alphaKinds = HAS_OPAQUE | ALL_OPAQUE;
    }
    HB_ADD_TICKS(HB_GPU_TEX_DECODE_US, hbDecode);
    HB_INC(HB_GPU_TEX_DECODES);

    // If the mappings changed while it was hashed and decoded, the two may have read different data, so make the next
    // check decode it again rather than keep a decode that might not match its hash, and the table be worked out again
    if (memory.textureMapChanges != texelChanges || memory.paletteMapChanges != paletteChanges) {
        cached.paletteHash = ~cached.paletteHash;
        if (table) table->valid = false;
    }

    // Invalidating it adds a GPU command, so that waits until the frame is drawn while holding GX2
    updated.push_back(texture);
    return texture;
}

void Gpu3DWiiU::renderFrame(Gpu3DRenderer *renderer) {
    Gpu3D &gpu3D = renderer->getCore()->gpu3D;
    _Polygon *polygons = gpu3D.polygonsOut;
    Vertex *verts = gpu3D.verticesOut;
    int polygonCount = gpu3D.polygonCountOut;
    uint16_t disp3DCnt = renderer->readDisp3DCnt();
    bool texturing = disp3DCnt & BIT(0), blending = disp3DCnt & BIT(3);
    bool wBuffer = polygonCount && polygons[0].wBuffer;
    HB_SET(HB_GPU_BUILD_POLYS, polygonCount);
    GPU_STAGE(2);
    HB_SET(HB_GPU_DISP3DCNT, disp3DCnt);
    HB_TIMER(hbBuild);
    frameCount++;
    lastTextureKey = 0;

    int scale3D = renderer->getScale();
    RenderTargets &view = views[std::max(2, scale3D) - 2];
    int width = 256 * scale3D, height = 192 * scale3D;
    float xScale = 1.0f / (128 * scale3D), yScale = 1.0f / (96 * scale3D);
    freeTextures();
    updated.clear();
    draws.clear();

    // Anti-aliasing is done like the DS by default, from how much of each edge pixel its polygon covers, or optionally
    // by multisampling
    bool dsAntiAlias = (disp3DCnt & BIT(4)) && Settings::gpuAntiAlias == 0;

    // Build the triangles, with solid polygons first and then translucent ones, in order like the software renderer
    // W-buffered depth is 1/W, which interpolates linearly across the screen like Z, so the GPU compares it exactly;
    // it's reversed so precision is best up close, and compared with greater instead of less
    // It's scaled by the smallest W so the closest polygon is at 1, using the whole range of the depth buffer
    float minW = 0x7FFFFFFF;
    if (wBuffer) {
        for (int i = 0; i < polygonCount; i++)
            for (int j = 0; j < polygons[i].size; j++)
                if (verts[polygons[i].vertices + j].w > 0)
                    minW = std::min(minW, float(verts[polygons[i].vertices + j].w));
    }

    // Edge marking, fog and anti-aliasing like the DS are done on the GPU after the polygons, from the attributes of
    // solid pixels
    bool gpuEdges = disp3DCnt & BIT(5);
    bool fog = disp3DCnt & BIT(7);

    // With anti-aliasing or edge marking, the DS draws the edges of polygons fully, covering more than the GPU does, so
    // it hides the gaps that rounding vertices to pixels leaves between polygons; those gaps are filled after drawing
#ifdef GPU_NO_CRACK_FILL
    // Debug builds can leave this out, to compare how long frames take without it
    bool fillCracks = false;
#else
    bool fillCracks = disp3DCnt & (BIT(4) | BIT(5));
#endif
    uint32_t edgeCount = 0;
    // Edge marking only marks pixels on polygons' outlines, like the DS, which sets an edge flag only there; a polygon
    // whose outline couldn't be listed leaves the old way on, which marks any solid pixel next to another ID
    uint32_t ownEdgeCount = 0;
    bool edgesFull = false;
    int stripRows = 0; // How many rows polygons have been drawn in this frame, which is limited to keep frames quick
    bool writeAttribs = gpuEdges || fog || dsAntiAlias || fillCracks;

    // Pixels are dropped if their alpha is 0, or with the alpha test, if their 5-bit alpha isn't greater than the
    // reference value; the GPU's alphas are 6-bit ones out of 63, so the cutoff is between the 6-bit values
    float alphaMin = (disp3DCnt & BIT(2)) ? (renderer->getAlphaTestRef() * 2 + 1.5f) / 63 : 0.0f;

    // Make the buffers for anti-aliasing by multisampling the first time it's enabled
    // With it, the polygons are first drawn multisampled and averaged down, and then again without color for the
    // attributes, since polygon IDs and depths can't be averaged; this isn't how the DS does it, but it smooths the
    // same edges, and more
    if (Settings::gpuAntiAlias == 1 && !msaaState) {
        msaaState = 1;
        for (int i = 2; i >= 0; i--) {
            if (views[i].initMultisampling(i == 2 ? nullptr : &views[2])) continue;
            views[2].freeMultisampling();
            msaaState = -1;
            break;
        }
    }
    bool msaa = (msaaState == 1) && Settings::gpuAntiAlias == 1 && (disp3DCnt & BIT(4));

    // Without edge marking, the attributes fit in 16 bits each: the ID and flags are scaled down, biased so they never
    // round below a whole number, and the depth is scaled down, or for W, which varies a lot more, its log is; the
    // shaders that write them get the encoding, and the ones that read them get how to undo it
    bool compact = writeAttribs && !gpuEdges && !msaa;
    GX2ColorBuffer &attribTarget1 = compact ? view.attribCompact : view.attribBuffer;
    GX2Texture &attribFull = scale3D > 1 ? view.attribTexture : view.attribTextureNative;
    // Keep the tiled colors alive for the UI. The linear native copy travels
    // with them so the CPU can still read a displayed frame after the next draw.
    GX2ColorBuffer frameColor = view.colorBuffer, frameNative = view.nativeBuffer;
    GX2Texture colorRead = scale3D > 1 ? view.colorTexture : view.colorTextureNative;
    uint32_t *target = renderer->getHardwareTarget();
    bool tiled = false, fastDraws = false;
#if !defined(GPU_CRC) && !defined(GPU_DUMP) && !defined(FRAME_CAPTURE)
    // Compact attributes can round coverage below zero. Keep the packed shader's
    // rounding in that case, since writing RGBA8 first would clamp it too early.
    bool tiledAAReady = !dsAntiAlias || (gpuEdges && !compact);
    if (scale3D > 1 && target && tiledAAReady &&
            frameColor.surface.imageSize <= Gpu::maxHiResPixels * sizeof(uint32_t) &&
            frameNative.surface.pitch == 256 && frameNative.surface.imageSize <= 256 * 192 * sizeof(uint32_t) &&
            !((uintptr_t)target & (frameColor.surface.alignment - 1)) &&
            !((uintptr_t)Gpu::nativeImage(target) & (frameNative.surface.alignment - 1)) &&
            renderer->reserveTiledTarget()) {
        tiled = true;
        // DS AA reads the original colors while writing the pooled image.
        if (!dsAntiAlias) frameColor.surface.image = colorRead.surface.image = target;
        frameNative.surface.image = Gpu::nativeImage(target);
    }
    // The packed DS AA path can use the same draw optimizations.
    fastDraws = tiled || (scale3D > 1 && dsAntiAlias);
#endif
    GX2Texture &attribRead = compact ? (scale3D > 1 ? view.attribCompactTexture : view.attribCompactTextureNative) : attribFull;
    float attribEncode[8] = { 1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };
    if (compact) {
        attribEncode[0] = 1.0f / 256;
        attribEncode[1] = 1.0f / 65535;
        attribEncode[2] = 1.0f / 0x1000000;
        attribEncode[3] = 1.0f / 32;
        attribEncode[4] = wBuffer ? 1.0f : 0.0f;
    }

    // Get the clear values; the clear color is 5-bit with a 5-bit alpha
    uint32_t clear = renderer->getClearColor();
    float clearR = ((clear >> 0) & 0x1F) / 31.0f, clearG = ((clear >> 5) & 0x1F) / 31.0f;
    float clearB = ((clear >> 10) & 0x1F) / 31.0f, clearA = ((clear >> 16) & 0x1F) / 31.0f;
    uint16_t clearDepth = renderer->getClearDepth();
    float depthClear = wBuffer ? 0.0f : (clearDepth == 0x7FFF) ? 1.0f : float(clearDepth << 9) / 0x1000000;
    uint32_t clearAttrib = ((clear & BIT(15)) >> 2) | ((clear & 0x3F000000) >> 18) | ((clear & 0x3F000000) >> 24) | (0x3F << 15);
    int32_t clearDepthValue = (clearDepth == 0x7FFF) ? 0xFFFFFF : (clearDepth << 9);
    float clearIdValue = float(clearAttrib & 0x3F) * 4 + ((clearAttrib & BIT(13)) ? 2 : 0);
    float clearDepthAttrib = clearDepthValue;
    if (compact) {
        clearIdValue = clearIdValue * attribEncode[0] + attribEncode[1];
        clearDepthAttrib = wBuffer ? (log2f(std::max(clearDepthAttrib, 1.0f)) / 32) : (clearDepthAttrib / 0x1000000);
    }

    // Set the toon colors, which toon and highlight shading look up by red level
    {
        uint32_t *texels = (uint32_t*)toonTexture.surface.image;
        for (int i = 0; i < 32; i++) {
            uint16_t color = renderer->getToon(i);
            texels[i] = ((((color >> 0) & 0x1F) * 255 / 31) << 24) | ((((color >> 5) & 0x1F) * 255 / 31) << 16) |
                ((((color >> 10) & 0x1F) * 255 / 31) << 8) | 0xFF;
        }
    }
    float toonMode[] = { (disp3DCnt & BIT(1)) ? 1.0f : 0.0f, (disp3DCnt & BIT(1)) ? 0.0f : 1.0f, 0, 0 };

    bool bitmap = disp3DCnt & BIT(14), clearChanged = false;

    // Translucent pixels over untouched clear pixels are written unblended when the clear alpha is 0; with the rear-plane
    // bitmap, the clear pixels' depths differ, so that's left out
    bool clearUnblended = !((clear >> 16) & 0x1F) && !bitmap;

    // With strict depth tests, opaque pixels change the clear depth and translucent pixels set the translucent
    // flag. Start bit 7 set and clear it on every successful write. This saves the draw that finds untouched
    // pixels before each translucent batch. Shadows and equal-depth draws need that bit for their own marks,
    // so check the whole list before sending the first chunk.
    auto translucentPolygon = [](const _Polygon &p) {
        return (p.alpha && p.alpha < 0x3F) || p.textureFmt == 1 || p.textureFmt == 6;
    };
    // A translucent texel can expose the inside of a different polygon under its own outline, or write
    // depth over that polygon's edge. Keep outline ownership with the solid ID in those frames. Adding
    // 256 leaves the low flags and fractional coverage intact for crack filling, fog and anti-aliasing.
    bool mixedEdges = false, translucentDepth = false;
    for (int i = 0; gpuEdges && i < polygonCount; i++) {
        const _Polygon &p = polygons[i];
        if (!translucentPolygon(p)) continue;
        if (p.transNewDepth) {
            mixedEdges = translucentDepth = true;
            break;
        }
        if (p.alpha == 0x3F && p.mode != 3) mixedEdges = true;
    }
    attribEncode[5] = mixedEdges ? 256.0f : 0.0f;
    // With MAX alpha blending over a transparent clear, full alpha identifies solid pixels.
    // Only use this for ordinary modulated or untextured draws. Wireframes with indexed alpha
    // aren't split into two draws and can leave full alpha without setting the solid flag.
    // DS AA needs both coverage and depth, even without edge marking.
    bool depthEligible = !dsAntiAlias && fillCracks && compact && view.crackDepth.surface.image;
    bool trackClear = false;
    if (fastDraws && !msaa && clearUnblended && blending && (wBuffer || clearDepth == 0x7FFF)) {
        for (int i = 0; i < polygonCount; ++i) {
            const _Polygon &p = polygons[i];
            if (p.mode == 3 || p.depthTestEqual) {
                trackClear = false;
                break;
            }
            if (p.mode == 2 || (p.mode == 1 && texturing && p.textureFmt) || (!p.alpha && translucentPolygon(p)))
                depthEligible = false;
            trackClear |= translucentPolygon(p);
        }
    }
    if (bitmap) {
        // Convert the rear-plane bitmap from texture slots 2 and 3: colors are opaque or transparent by bit 15, and
        // depths are expanded like the clear depth, with the fog flag in bit 15
        // Only rows that changed since they were last converted are converted again, which usually is none
        uint8_t *colors = renderer->getCore()->memory.tex3D[2], *depths = renderer->getCore()->memory.tex3D[3];
        uint32_t *colorTexels = (uint32_t*)clearColorTexture.surface.image;
        float *depthTexels = (float*)clearDepthTexture.surface.image;
        static const uint8_t blank[512] = {};
        for (int y = 0; y < 256; y++) {
            const uint8_t *colorRow = colors ? &colors[y * 512] : blank, *depthRow = depths ? &depths[y * 512] : blank;
            if (clearConverted && !memcmp(colorRow, &clearImages[0][y * 512], 512) &&
                    !memcmp(depthRow, &clearImages[1][y * 512], 512))
                continue;
            memcpy(&clearImages[0][y * 512], colorRow, 512);
            memcpy(&clearImages[1][y * 512], depthRow, 512);
            clearChanged = true;
            for (int x = 0; x < 256; x++) {
                uint16_t c = U8TO16(colorRow, x * 2), d = U8TO16(depthRow, x * 2);
                colorTexels[y * clearColorTexture.surface.pitch + x] = ((((c >> 0) & 0x1F) * 255 / 31) << 24) |
                    ((((c >> 5) & 0x1F) * 255 / 31) << 16) | ((((c >> 10) & 0x1F) * 255 / 31) << 8) | ((c & BIT(15)) ? 0xFF : 0);
                float *texel = &depthTexels[(y * clearDepthTexture.surface.pitch + x) * 2];
                texel[0] = ((d & 0x7FFF) == 0x7FFF) ? 0xFFFFFF : ((d & 0x7FFF) << 9);
                texel[1] = (d & BIT(15)) ? 1.0f : 0.0f;
            }
        }
        clearConverted = true;
    }

    if (gpuEdges) {
        // Set the edge colors, blended in halfway with anti-aliasing, which softens marked edges. The DS blends them with
        // what's behind, which its anti-aliasing pass does here, so they're written whole for that. The other modes
        // don't have that pass, and blend them with the edge's own polygon instead
        uint32_t *texels = (uint32_t*)edgeTexture.surface.image;
        for (int i = 0; i < 8; i++) {
            uint16_t color = renderer->getEdgeColor(i);
            texels[i] = ((((color >> 0) & 0x1F) * 255 / 31) << 24) | ((((color >> 5) & 0x1F) * 255 / 31) << 16) |
                ((((color >> 10) & 0x1F) * 255 / 31) << 8) | (((disp3DCnt & BIT(4)) && !dsAntiAlias) ? 0x80 : 0xFF);
        }
    }

    bool fogUpdated = false;
    if (fog) {
        // Make the fog densities again if their settings changed, with the renderer's formula for each depth step
        uint8_t settings[35];
        for (int i = 0; i < 32; i++)
            settings[i] = renderer->getFogTable(i);
        uint16_t fogOffset = renderer->getFogOffset();
        settings[32] = fogOffset >> 8;
        settings[33] = fogOffset & 0xFF;
        settings[34] = (disp3DCnt >> 8) & 0xF;
        if (memcmp(settings, fogSettings, sizeof(settings))) {
            memcpy(fogSettings, settings, sizeof(settings));
            int fogStep = 0x400 >> settings[34];
            uint8_t *texels = (uint8_t*)fogTexture.surface.image;
            for (int d = 0; d < 0x8000; d++) {
                int32_t offset = d - fogOffset;
                int n = (fogStep > 0) ? (offset / fogStep - 1) : ((offset > 0) ? 31 : 0);
                uint8_t density;
                if (n >= 31) {
                    density = settings[31];
                }
                else if (n < 0 || fogStep == 0) {
                    density = settings[0];
                }
                else {
                    int m = offset % fogStep;
                    density = (m >= 0) ? ((settings[n + 1] * m + settings[n] * (fogStep - m)) / fogStep) : settings[0];
                }
                texels[(d >> 8) * fogTexture.surface.pitch + (d & 0xFF)] = (density == 127) ? 128 : density;
            }
            fogUpdated = true;
        }
    }

    // Add a quad covering the screen after the room for polygons, for edge marking, fog, anti-aliasing, and clearing
    // shadow marks; it passes the coordinates of each pixel and its left and right, then down and up neighbors in the
    // textures of the frame's size
    static const float corners[6][2] = { { 0, 0 }, { 1, 0 }, { 0, 1 }, { 1, 0 }, { 1, 1 }, { 0, 1 } };
    for (int i = 0; i < 6; i++) {
        float u = corners[i][0], v = corners[i][1];
        GpuVertex &out = vertices[QUAD + i];
        out = { { u * 2 - 1, 1 - v * 2, 0, 1 }, { u, v }, { u + 1.0f / width, v, u - 1.0f / width, v },
            { u, v + 1.0f / height, u, v - 1.0f / height }, {}, {} };
    }

    uint32_t count = 0; // Vertices built
    uint32_t rowCount = 0; // Row records built
    float rowParams[] = { xScale, yScale, 0.5f - EDGE_BIAS, EDGE_BIAS, -1.0f, 1000.0f, 1.0f / 512, 1.0f / 32,
        wBuffer ? 1.0f : 0.0f, minW, 1.0f / 0x1000000, 1.0f / 16, 1.0f / 1020, 0, 0, 0 };

    // How the polygons are drawn to the color, attributes and depth buffers for a pass, set up after clearing them
    GX2ChannelMask colorMask = GX2_CHANNEL_MASK_RGBA;
    bool attribs = writeAttribs;

    // The state plain draws last set, which later plain draws only send again where it differs
    struct BoundState {
        bool valid;
        WHBGfxShaderGroup *vertexGroup, *pixelGroup;
        GX2Texture *texture;
        int sampler;
        uint32_t texWidth, texHeight;
        bool toon, translucent, depthWrite;
        GX2CompareFunction func, stencilFunc;
        uint8_t stencil;
        GX2ChannelMask colorMask, attribMask;
    } bound = {};

    // Strict depth rejects a second visit to full-alpha texels. A transparent
    // clear also needs the stencil bit that tracks untouched pixels.
    bool fastSplit = fastDraws && !msaa && blending && !fog && (trackClear || !clearUnblended);
    bool depthOnly = fastSplit && trackClear && depthEligible;
    // Full alpha passes every DS reference except 31.
    bool opaquePass = fastDraws && alphaMin < 1.0f;
    bool marksDirty = false;
    bool alphaDisabled = false;
    bool clearedMS = false;
    bool solidMSAttribs = false;
    const uint8_t clearStencil = ((clear >> 24) & 0x3F) | (trackClear ? 0x80 : 0);
    GX2ChannelMask depthMask = depthOnly ? GX2_CHANNEL_MASK_R : GX2_CHANNEL_MASK_G;
    auto setupPass = [&](int pass) {
        bound.valid = false;
        alphaDisabled = false;
        marksDirty = trackClear;
        GX2ColorBuffer &target = pass ? frameColor : view.msaaColor;
        GX2ColorBuffer &attribTarget = depthOnly ? view.crackDepth : pass ? attribTarget1 : view.msaaAttribs;
        GX2DepthBuffer &depthTarget = pass ? view.depthBuffer : view.msaaDepth;
        colorMask = (pass == 0 || !msaa) ? GX2_CHANNEL_MASK_RGBA : NO_CHANNELS;
        attribs = writeAttribs && pass == 1;
        GX2SetContextState(state);
        if (colorMask && !bitmap && (pass || !clearedMS))
            GX2ClearColor(&target, clearR, clearG, clearB, clearA);
        // The depth-only fill compares depths only when the center and both vertical
        // neighbors are solid. All three have written depth, so the clear value is unused.
        if (attribs && !bitmap && !depthOnly)
            GX2ClearColor(&attribTarget, clearIdValue, clearDepthAttrib, 0, 0);
        if (pass || !clearedMS)
            GX2ClearDepthStencilEx(&depthTarget, depthClear, clearStencil, GX2_CLEAR_FLAGS_BOTH);
        GX2SetContextState(state);
        GX2SetColorBuffer(&target, GX2_RENDER_TARGET_0);
        GX2SetColorBuffer(&attribTarget, GX2_RENDER_TARGET_1);
        GX2SetDepthBuffer(&depthTarget);
        GX2SetViewport(0, 0, width, height, 0, 1);
        GX2SetScissor(0, 0, width, height);
        GX2SetRasterizerClipControlHalfZ(TRUE, FALSE, TRUE);
        GX2SetCullOnlyControl(GX2_FRONT_FACE_CCW, FALSE, FALSE);
        GX2SetLineWidth(1.0f);
        GX2SetAlphaTest(TRUE, GX2_COMPARE_FUNC_GREATER, alphaMin);
        GX2SetBlendControl(GX2_RENDER_TARGET_0, GX2_BLEND_MODE_SRC_ALPHA, GX2_BLEND_MODE_INV_SRC_ALPHA,
            GX2_BLEND_COMBINE_MODE_ADD, TRUE, GX2_BLEND_MODE_ONE, GX2_BLEND_MODE_ONE, GX2_BLEND_COMBINE_MODE_MAX);
        GX2SetAttribBuffer(0, (QUAD + 6) * sizeof(GpuVertex), sizeof(GpuVertex), vertices);
        GX2SetAttribBuffer(1, 4 * sizeof(float[4]), sizeof(float[4]), rowCorners);
        GX2SetPixelUniformReg(8, 8, attribEncode);

        if (bitmap) {
            // Draw the rear-plane bitmap over the cleared buffers, with its depths written by the shader; the stencil
            // keeps the clear polygon ID it was cleared to
            WHBGfxShaderGroup &group = groups[9];
            GX2SetFetchShader(&group.fetchShader);
            GX2SetVertexShader(group.vertexShader);
            GX2SetPixelShader(group.pixelShader);
            GX2SetPixelTexture(&clearColorTexture, 0);
            GX2SetPixelSampler(&samplers[4], 0);
            GX2SetPixelTexture(&clearDepthTexture, 1);
            GX2SetPixelSampler(&samplers[4], 1);
            uint16_t offset = renderer->getClearImageOffset();
#ifdef FRAME_CAPTURE
            FrameCapture::render(renderer->captureId).clearImageOffset = offset | 0x10000;
#endif
            // Pixel centers are half a pixel past whole numbers, so rounding them down is safe from small errors
            float params[] = { 256, 192, 0, 0, float(offset & 0xFF) + 0.5f,
                float(offset >> 8) + 0.5f, float(clearAttrib & 0x3F) * 4, wBuffer ? 1.0f : 0.0f };
            GX2SetPixelUniformReg(0, 8, params);
            float depthScale[] = { 1.0f / 0x1000000, minW, 0, 0 };
            GX2SetPixelUniformReg(16, 4, depthScale);
            GX2SetDepthStencilControl(TRUE, TRUE, GX2_COMPARE_FUNC_ALWAYS, FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS,
                GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP, GX2_COMPARE_FUNC_ALWAYS,
                GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP);
            GX2SetAlphaTest(FALSE, GX2_COMPARE_FUNC_ALWAYS, 0.0f);
            GX2SetColorControl(GX2_LOGIC_OP_COPY, 0x00, FALSE, TRUE);
            GX2SetTargetChannelMasks(colorMask, attribs ? GX2_CHANNEL_MASK_RGBA : NO_CHANNELS, NO_CHANNELS, NO_CHANNELS,
                NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS);
            GX2DrawEx(GX2_PRIMITIVE_MODE_TRIANGLES, 6, QUAD, 1);
            GX2SetAlphaTest(TRUE, GX2_COMPARE_FUNC_GREATER, alphaMin);
        }
    };

    auto pixelShader = [&](WHBGfxShaderGroup &group, const GpuDraw &draw) {
        if (solidMSAttribs) return msAttr[draw.band].pixelShader;
        // The multisampled pass only exports colors. Keep the discard shader on split draws.
        if (msaa && tiled && !attribs && draw.shader == 1 && &group == &(draw.band ? bandGroups : groups)[1])
            return liteMod[draw.band].pixelShader;
        if (!depthOnly) return group.pixelShader;
        if (!draw.shader) return depthColor.pixelShader;
        return depthMod[draw.band].pixelShader;
    };

    // Set a group's shaders for a draw, which takes its vertex shader from the row shader if it's drawn from row records
    auto setShaders = [&](WHBGfxShaderGroup &group, const GpuDraw &draw) {
        WHBGfxShaderGroup &vertex = draw.rows ? rowGroup : group;
        GX2SetFetchShader(&vertex.fetchShader);
        GX2SetVertexShader(vertex.vertexShader);
        GX2SetPixelShader(pixelShader(group, draw));
        if (draw.rows) GX2SetVertexUniformReg(0, 16, rowParams);
    };

#if defined(HEARTBEAT) && defined(GPU_TIMELINE)
    OSTime hbStart = 0;
    uint32_t hbMainSubmitted = 0;
    auto hbUs = [&]() { return (uint32_t)OSTicksToMicroseconds(OSGetSystemTime() - hbStart); };
    // Wait for the GPU to finish a pass, adding the time since the last one to its slot
    OSTime hbLapStart = 0;
    auto hbLap = [&](HeartbeatSlot slot) {
        // Wait by polling the retired timestamp, since GX2DrawDone never returns after the GPU recovers from a hang,
        // and report parts the GPU took over 250 ms on with the last draw sent
        GX2Flush();
        OSTime submitted = GX2GetLastSubmittedTimeStamp();
        hbMainSubmitted = hbUs();
        while (GX2GetRetiredTimeStamp() < submitted)
            OSSleepTicks(OSMicrosecondsToTicks(20));
        OSTime now = OSGetSystemTime();
        static int stalls = 0;
        if (OSTicksToMilliseconds(now - hbLapStart) > 250 && stalls < 16) {
            stalls++;
            char message[64];
            __os_snprintf(message, sizeof(message), "GPU stalled %u ms in frame %u",
                (uint32_t)OSTicksToMilliseconds(now - hbLapStart), frameCount);
            if (FILE *file = openHangReport(message)) fclose(file);
            now = OSGetSystemTime();
        }
        uint32_t elapsed = OSTicksToMicroseconds(now - hbLapStart);
        HB_ADD(slot, elapsed);
        if (slot >= HB_GPU_DRAW_COLOR_US && slot < HB_GPU_VTX_COLOR)
            HB_ADD(HB_GPU_PASS_POLY_US, elapsed);
        hbLapStart = now;
    };
    auto hbDrawLap = [&](HeartbeatSlot slot, uint32_t vertices) {
        hbLap(slot);
        HB_ADD(HB_GPU_VTX_COLOR + (slot - HB_GPU_DRAW_COLOR_US), vertices);
    };
#define HB_DRAW_LAP(slot, vertices) hbDrawLap(slot, vertices)
#define HB_LAP(slot) hbLap(slot)
#else
#define HB_DRAW_LAP(slot, vertices) do {} while (0)
#define HB_LAP(slot) do {} while (0)
#endif

    // Draw a draw's vertices, or its row records, each an instance of a 4-corner quad; draws of nothing are skipped
    auto drawDraw = [&](const GpuDraw &draw, [[maybe_unused]] HeartbeatSlot slot = HB_COUNT) {
        if (!draw.rows) {
            drawVertices(draw.primitive(), draw.count, draw.first);
        }
        else if (draw.count) {
            GX2SetAttribBuffer(2, draw.count * sizeof(RowRecord), sizeof(RowRecord), &rowRecords[draw.first]);
            GX2DrawEx(GX2_PRIMITIVE_MODE_QUADS, 4, 0, draw.count);
        }
#if defined(HEARTBEAT) && defined(GPU_TIMELINE)
        // Time each actual draw. A single batch can run several shaders and stencil passes.
        if (draw.count && slot != HB_COUNT)
            HB_DRAW_LAP(slot, draw.rows ? draw.count * 4 : draw.count);
#endif
    };

    // Set the shaders and textures for a group of triangles
    auto bindDraw = [&](GpuDraw &draw) {
        setShaders((draw.band ? bandGroups : groups)[draw.shader], draw);
        if (draw.texture) {
            // The shaders take texture coordinates in texels, and are given the size of a texel
            float texelSize[] = { 1.0f / draw.texture->surface.width, 1.0f / draw.texture->surface.height, 0, 0 };
            GX2SetPixelTexture(draw.texture, 0);
            GX2SetPixelSampler(&samplers[draw.sampler], 0);
            GX2SetPixelUniformReg(0, 4, texelSize);
        }
        if (draw.shader == 7) {
            // Toon and highlight shading also get the toon colors and which of them it is
            GX2SetPixelTexture(&toonTexture, 1);
            GX2SetPixelSampler(&samplers[0], 1);
            GX2SetPixelUniformReg(4, 4, toonMode);
        }
    };

    // Mark the pixels where a draw of shadow masks fails the depth test, which is where shadows are drawn
    auto markMasks = [&](GpuDraw &draw) {
        GX2CompareFunction func = wBuffer ? (draw.depthEqual ? GX2_COMPARE_FUNC_GEQUAL : GX2_COMPARE_FUNC_GREATER) :
            (draw.depthEqual ? GX2_COMPARE_FUNC_LEQUAL : GX2_COMPARE_FUNC_LESS);
        GX2SetDepthStencilControl(TRUE, FALSE, func, TRUE, FALSE,
            GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_REPLACE,
            GX2_STENCIL_FUNCTION_KEEP, GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_KEEP,
            GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP);
        GX2SetStencilMask(0x80, 0x80, 0x80, 0x80, 0x80, 0x80);
        GX2SetAlphaTest(FALSE, GX2_COMPARE_FUNC_ALWAYS, 0.0f);
        GX2SetTargetChannelMasks(NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS,
            NO_CHANNELS, NO_CHANNELS, NO_CHANNELS);
        drawDraw(draw, HB_GPU_DRAW_MASK_US);
        GX2SetAlphaTest(TRUE, GX2_COMPARE_FUNC_GREATER, alphaMin);
    };

    // Shadows remove marks to follow the DS's rules for their own ID, which it keeps in the attributes instead, so the
    // draws of the current group of masks are kept to mark again for a shadow with another ID
    size_t masksFirst = 0, masksEnd = 0;
    int lastShadowId = -1;
    // Whether polygons with the equal depth test changed the marks since the current group of masks made them
    bool marksLost = false;

    // After clearing bit 7, only the mask geometry can set it until an
    // equal-depth or unblended draw borrows the bit. Shadows only remove marks.
    // With color and depth writes off and the depth test set to ALWAYS, replay
    // short groups to erase their marks without touching the rest of the screen.
    auto eraseMasks = [&]() {
        if (!fastDraws || trackClear || marksLost || masksFirst >= masksEnd || masksEnd - masksFirst > 4)
            return false;
        uint32_t total = 0;
        for (size_t i = masksFirst; i < masksEnd; ++i) {
            const GpuDraw &mask = draws[i];
            total += mask.count;
            if (mask.shadow != 1 || mask.rows || mask.lines || mask.quads || total > 192) return false;
        }
        for (size_t i = masksFirst; i < masksEnd; ++i)
            drawDraw(draws[i], HB_GPU_DRAW_MASK_CLEAR_US);
        return true;
    };

    // Clear the stencil's top bit over the whole screen
    auto clearAllMarks = [&]() {
        WHBGfxShaderGroup &group = groups[0];
        GX2SetFetchShader(&group.fetchShader);
        GX2SetVertexShader(group.vertexShader);
        GX2SetPixelShader(group.pixelShader);
        GX2SetDepthStencilControl(TRUE, FALSE, GX2_COMPARE_FUNC_ALWAYS, TRUE, FALSE,
            GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_REPLACE, GX2_STENCIL_FUNCTION_KEEP,
            GX2_STENCIL_FUNCTION_KEEP, GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_KEEP,
            GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP);
        GX2SetStencilMask(0x80, 0x80, 0, 0x80, 0x80, 0);
        GX2SetAlphaTest(FALSE, GX2_COMPARE_FUNC_ALWAYS, 0.0f);
        GX2SetTargetChannelMasks(NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS,
            NO_CHANNELS, NO_CHANNELS, NO_CHANNELS);
        GX2DrawEx(GX2_PRIMITIVE_MODE_TRIANGLES, 6, QUAD, 1);
        HB_DRAW_LAP(HB_GPU_DRAW_MASK_CLEAR_US, 6);
        GX2SetAlphaTest(TRUE, GX2_COMPARE_FUNC_GREATER, alphaMin);
    };

    // Draw a group of triangles
    auto submitDraw = [&](GpuDraw &draw) {
        HeartbeatSlot shaderSlot = draw.shader == 7 ? HB_GPU_DRAW_TOON_US : draw.shader == 2 ? HB_GPU_DRAW_DECAL_US :
            draw.shader == 1 ? HB_GPU_DRAW_MODULATE_US : HB_GPU_DRAW_COLOR_US;
#if defined(HEARTBEAT) && defined(GPU_TIMELINE)
        // Describe the draw before sending it, with its vertices' ranges, so a hang report shows the one the GPU is stuck on
        {
            float lo[8], hi[8];
            for (int c = 0; c < 8; c++) { lo[c] = 1e30f; hi[c] = -1e30f; }
            for (uint32_t v = draw.first; !draw.rows && v < draw.first + draw.count && v < MAX_VERTICES; v++) {
                GpuVertex &vtx = vertices[v];
                float p[8] = { vtx.pos[0] / vtx.pos[3], vtx.pos[1] / vtx.pos[3], vtx.pos[3], vtx.tex[0], vtx.tex[1],
                    vtx.tex[2], vtx.bounds[0], vtx.bounds[2] };
                for (int c = 0; c < 8; c++) { lo[c] = std::min(lo[c], p[c]); hi[c] = std::max(hi[c], p[c]); }
            }
            auto ci = [](float f) { return std::isfinite(f) ? int(std::max(-2e9f, std::min(2e9f, f))) : -1; };
            GX2Texture *t = draw.texture;
            __os_snprintf(gpu3dDraw, sizeof(gpu3dDraw), "draw %d of %d: shader %d prim %d first %u count %u translucent %d "
                "shadow %d split %d sampler %d | texture %08X image %08X %ux%u pitch %u size %u align %u format %X tile %d "
                "| x %d..%d y %d..%d w %d..%d s %d..%d t %d..%d d %d..%d bounds %d..%d (x1000)",
                int(&draw - draws.data()), int(draws.size()), draw.shader, int(draw.primitive()), draw.first, draw.count,
                draw.translucent, draw.shadow, draw.split, draw.sampler, (unsigned)(uintptr_t)t, t ? (unsigned)(uintptr_t)t->surface.image : 0,
                t ? t->surface.width : 0, t ? t->surface.height : 0, t ? t->surface.pitch : 0,
                t ? t->surface.imageSize : 0, t ? t->surface.alignment : 0, t ? (unsigned)t->surface.format : 0,
                t ? (int)t->surface.tileMode : 0, ci(lo[0] * 1000), ci(hi[0] * 1000), ci(lo[1] * 1000),
                ci(hi[1] * 1000), ci(lo[2]), ci(hi[2]), ci(lo[3] * 1000), ci(hi[3] * 1000), ci(lo[4] * 1000),
                ci(hi[4] * 1000), ci(lo[5] * 1000), ci(hi[5] * 1000), ci(lo[6] * 1000), ci(hi[7] * 1000));
        }
#endif
        GX2CompareFunction func = wBuffer ? (draw.depthEqual ? GX2_COMPARE_FUNC_GEQUAL : GX2_COMPARE_FUNC_GREATER) :
            (draw.depthEqual ? GX2_COMPARE_FUNC_LEQUAL : GX2_COMPARE_FUNC_LESS);

        // The equal depth test passes within a margin either way: the vertices are placed at its near end, tested to
        // be no farther than the depth, and also carry its far end, tested first to set the stencil's top bit over
        // the polygon where the depth isn't past it and clear it elsewhere; the draw then only goes where it's set,
        // clearing it where it draws. The bits left over only matter to shadows, which then make their marks again
        bool equalMarks = draw.depthEqual && !draw.shadow;

        // Only full-alpha polygons with no transparent texels can bypass the alpha
        // test. Restore it before any split or translucent pass.
        bool opaque = opaquePass && draw.solid && !draw.shadow && !equalMarks && draw.shader <= 1 &&
            (!draw.texture || (draw.alphaKinds & ALL_OPAQUE));
        if (opaque != alphaDisabled) {
            GX2SetAlphaTest(!opaque, GX2_COMPARE_FUNC_GREATER, alphaMin);
            alphaDisabled = opaque;
        }

        // The pass clear already reset bit 7 unless a previous draw used it.
        bool needReset = !fastDraws || marksDirty;
        marksDirty |= draw.shadow || equalMarks || (clearUnblended && draw.translucent);

        // Most draws take the plain path below, and in scenes of many small textured polygons, like Bowser's Inside
        // Story's sprites drawn with 3D, a run of them often differs only in texture, so only the state that differs
        // from what's set is sent; any other path forgets what's set, as do a new pass and taking GX2 again
        if (!equalMarks && !draw.shadow && !draw.split && !(draw.translucent && clearUnblended)) {
            WHBGfxShaderGroup *pixelGroup = &(draw.band ? bandGroups : groups)[draw.shader];
            WHBGfxShaderGroup *vertexGroup = draw.rows ? &rowGroup : pixelGroup;
            GX2ChannelMask attribMask = !attribs ? NO_CHANNELS : draw.solid ? GX2_CHANNEL_MASK_RGBA :
                draw.depthWrite ? depthMask : NO_CHANNELS;
            GX2CompareFunction stencilFunc = draw.solid ? GX2_COMPARE_FUNC_ALWAYS : GX2_COMPARE_FUNC_NOT_EQUAL;
            bool all = !bound.valid;
            // Constants are sent again with new shaders too, in case setting those changes them
            bool shaders = all || bound.vertexGroup != vertexGroup || bound.pixelGroup != pixelGroup;
            if (shaders) {
                GX2SetFetchShader(&vertexGroup->fetchShader);
                GX2SetVertexShader(vertexGroup->vertexShader);
                GX2SetPixelShader(pixelShader(*pixelGroup, draw));
                if (draw.rows) GX2SetVertexUniformReg(0, 16, rowParams);
                bound.vertexGroup = vertexGroup;
                bound.pixelGroup = pixelGroup;
            }
            if (draw.texture) {
                if (all || bound.texture != draw.texture) {
                    GX2SetPixelTexture(draw.texture, 0);
                    bound.texture = draw.texture;
                }
                if (all || bound.sampler != draw.sampler) {
                    GX2SetPixelSampler(&samplers[draw.sampler], 0);
                    bound.sampler = draw.sampler;
                }
                if (shaders || bound.texWidth != draw.texture->surface.width ||
                        bound.texHeight != draw.texture->surface.height) {
                    float texelSize[] = { 1.0f / draw.texture->surface.width, 1.0f / draw.texture->surface.height, 0, 0 };
                    GX2SetPixelUniformReg(0, 4, texelSize);
                    bound.texWidth = draw.texture->surface.width;
                    bound.texHeight = draw.texture->surface.height;
                }
            }
            if (draw.shader == 7 && (shaders || !bound.toon)) {
                GX2SetPixelTexture(&toonTexture, 1);
                GX2SetPixelSampler(&samplers[0], 1);
                GX2SetPixelUniformReg(4, 4, toonMode);
                bound.toon = true;
            }
            if (all || bound.translucent != draw.translucent) {
                GX2SetColorControl(GX2_LOGIC_OP_COPY, draw.translucent ? 0x01 : 0x00, FALSE, TRUE);
                bound.translucent = draw.translucent;
            }
            if (all || bound.depthWrite != draw.depthWrite || bound.func != func || bound.stencilFunc != stencilFunc) {
                GX2SetDepthStencilControl(TRUE, draw.depthWrite, func, !solidMSAttribs, FALSE, stencilFunc,
                    GX2_STENCIL_FUNCTION_REPLACE, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP,
                    GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP,
                    GX2_STENCIL_FUNCTION_KEEP);
                bound.depthWrite = draw.depthWrite;
                bound.func = func;
                bound.stencilFunc = stencilFunc;
            }
            if (!solidMSAttribs && (all || bound.stencil != draw.stencil)) {
                uint8_t write = trackClear ? 0xFF : 0x7F;
                GX2SetStencilMask(0x7F, write, draw.stencil, 0x7F, write, draw.stencil);
                bound.stencil = draw.stencil;
            }
            if (all || bound.colorMask != colorMask || bound.attribMask != attribMask) {
                GX2SetTargetChannelMasks(colorMask, attribMask, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS,
                    NO_CHANNELS, NO_CHANNELS);
                bound.colorMask = colorMask;
                bound.attribMask = attribMask;
            }
            bound.valid = true;
            drawDraw(draw, shaderSlot);
            return;
        }
        bound.valid = false;

        if (equalMarks) {
            if (masksEnd) marksLost = true;
            GX2SetFetchShader(&farGroup.fetchShader);
            GX2SetVertexShader(farGroup.vertexShader);
            GX2SetPixelShader(farGroup.pixelShader);
            // Translucent pixels aren't drawn over ones from the same ID, so those aren't marked
            bool idTest = !draw.solid && !draw.split;
            GX2SetDepthStencilControl(TRUE, FALSE, wBuffer ? GX2_COMPARE_FUNC_LEQUAL : GX2_COMPARE_FUNC_GEQUAL, TRUE,
                FALSE, idTest ? GX2_COMPARE_FUNC_NOT_EQUAL : GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_REPLACE,
                GX2_STENCIL_FUNCTION_ZERO, GX2_STENCIL_FUNCTION_ZERO, GX2_COMPARE_FUNC_ALWAYS,
                GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP);
            GX2SetStencilMask(0x7F, 0x80, draw.stencil | 0x80, 0x7F, 0x80, draw.stencil | 0x80);
            GX2SetAlphaTest(FALSE, GX2_COMPARE_FUNC_ALWAYS, 0.0f);
            GX2SetTargetChannelMasks(NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS,
                NO_CHANNELS, NO_CHANNELS, NO_CHANNELS);
            drawDraw(draw, HB_GPU_DRAW_EQUAL_US);
            GX2SetAlphaTest(TRUE, GX2_COMPARE_FUNC_GREATER, alphaMin);
        }
        bindDraw(draw);
        // With marks, the stencil test passes where the top bit is set, which the reference has clear
        GX2CompareFunction stencilFunc = equalMarks ? GX2_COMPARE_FUNC_NOT_EQUAL :
            draw.solid ? GX2_COMPARE_FUNC_ALWAYS : GX2_COMPARE_FUNC_NOT_EQUAL;
        uint8_t stencilTest = equalMarks ? 0x80 : 0x7F, stencilWrite = (equalMarks || trackClear) ? 0xFF : 0x7F;
        GX2SetColorControl(GX2_LOGIC_OP_COPY, draw.translucent ? 0x01 : 0x00, FALSE, TRUE);

        // The stencil buffer's low bits track the polygon ID of each pixel, with a flag if it was translucent,
        // since translucent pixels aren't drawn over ones from the same ID; the top bit marks where shadow masks
        // were hidden, which is where shadows are drawn
        if (draw.shadow == 1) {
            if (draw.clearMask) {
                if (needReset) {
                    GX2SetDepthStencilControl(TRUE, FALSE, GX2_COMPARE_FUNC_ALWAYS, TRUE, FALSE,
                        GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_REPLACE, GX2_STENCIL_FUNCTION_KEEP,
                        GX2_STENCIL_FUNCTION_KEEP, GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_KEEP,
                        GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP);
                    GX2SetStencilMask(0x80, 0x80, 0, 0x80, 0x80, 0);
                    GX2SetAlphaTest(FALSE, GX2_COMPARE_FUNC_ALWAYS, 0.0f);
                    GX2SetTargetChannelMasks(NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS,
                        NO_CHANNELS, NO_CHANNELS, NO_CHANNELS);
                    if (!eraseMasks()) {
                        GX2DrawEx(GX2_PRIMITIVE_MODE_TRIANGLES, 6, QUAD, 1);
                        HB_DRAW_LAP(HB_GPU_DRAW_MASK_CLEAR_US, 6);
                    }
                }
                masksFirst = &draw - draws.data();
                lastShadowId = -1;
                marksLost = false;
            }

            // Masks draw nothing, but mark the pixels where they fail the depth test
            masksEnd = &draw - draws.data() + 1;
            markMasks(draw);
            return;
        }
        if (draw.shadow == 2) {
            // A shadow with another ID than the last one in the group is drawn where the masks marked, like on the DS,
            // so the marks the last one removed are made again
            int id = draw.stencil & 0x3F;
            if ((lastShadowId >= 0 && lastShadowId != id) || marksLost) {
                if (marksLost) clearAllMarks();
                for (size_t i = masksFirst; i < masksEnd; i++) {
                    bindDraw(draws[i]);
                    markMasks(draws[i]);
                }
                bindDraw(draw);
            }
            lastShadowId = id;
            marksLost = false;

            // Shadows aren't drawn over pixels with their own ID, so first remove the marks under those
            GX2SetDepthStencilControl(TRUE, FALSE, GX2_COMPARE_FUNC_ALWAYS, TRUE, FALSE,
                GX2_COMPARE_FUNC_EQUAL, GX2_STENCIL_FUNCTION_REPLACE, GX2_STENCIL_FUNCTION_KEEP,
                GX2_STENCIL_FUNCTION_KEEP, GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_KEEP,
                GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP);
            GX2SetStencilMask(0x3F, 0x80, draw.stencil & 0x3F, 0x3F, 0x80, draw.stencil & 0x3F);
            GX2SetAlphaTest(FALSE, GX2_COMPARE_FUNC_ALWAYS, 0.0f);
            GX2SetTargetChannelMasks(NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS,
                NO_CHANNELS, NO_CHANNELS, NO_CHANNELS);
            drawDraw(draw, HB_GPU_DRAW_MASK_US);
            GX2SetAlphaTest(TRUE, GX2_COMPARE_FUNC_GREATER, alphaMin);

            // Then draw them where the marks are left, like translucent pixels, removing the marks they draw over;
            // polygons with the same ID in a draw can overlap, like the faces of Mario Kart's shadow volumes, and the
            // DS draws each pixel once, since translucent pixels aren't drawn over ones with their own ID
            // The reference has no mark, so it passes where the mark differs from it and writes it cleared
            GX2SetDepthStencilControl(TRUE, draw.depthWrite, func, TRUE, FALSE,
                GX2_COMPARE_FUNC_NOT_EQUAL, GX2_STENCIL_FUNCTION_REPLACE, GX2_STENCIL_FUNCTION_KEEP,
                GX2_STENCIL_FUNCTION_KEEP, GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_KEEP,
                GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP);
            GX2SetStencilMask(0x80, 0xFF, draw.stencil & 0x7F, 0x80, 0xFF, draw.stencil & 0x7F);
            GX2SetTargetChannelMasks(colorMask, (attribs && draw.depthWrite) ? GX2_CHANNEL_MASK_G : NO_CHANNELS,
                NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS);
            drawDraw(draw, HB_GPU_DRAW_SHADOW_US);
            return;
        }
        bool simpleSplit = fastSplit && draw.split && draw.shader == 1 && !draw.depthEqual;
        if (draw.split && (!simpleSplit || (draw.alphaKinds & HAS_OPAQUE))) {
            // Draw opaque pixels first. The translucent pass excludes them by depth or shader discard.
            // Only modulated textures and toon or highlight shading can give both, since they multiply the texture's
            // alpha by the polygon's, while decal uses the polygon's alpha
            GX2SetAlphaTest(TRUE, GX2_COMPARE_FUNC_GREATER, std::max(0.99f, alphaMin));
            GX2SetDepthStencilControl(TRUE, TRUE, func, TRUE, FALSE,
                equalMarks ? GX2_COMPARE_FUNC_NOT_EQUAL : GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_REPLACE,
                GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP, GX2_COMPARE_FUNC_ALWAYS,
                GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP);
            GX2SetStencilMask(stencilTest, stencilWrite, draw.stencil & 0x3F, stencilTest, stencilWrite, draw.stencil & 0x3F);
            GX2SetTargetChannelMasks(colorMask, attribs ? GX2_CHANNEL_MASK_RGBA : NO_CHANNELS,
                NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS);
            drawDraw(draw, shaderSlot);
            GX2SetAlphaTest(TRUE, GX2_COMPARE_FUNC_GREATER, alphaMin);
            if (draw.shader != 1 && draw.shader != 7) return;
            if (equalMarks) {
                // Translucent pixels aren't drawn over ones from the same ID, which the marks can't test with, so
                // the marks over those are cleared first
                setShaders(groups[0], draw);
                GX2SetDepthStencilControl(FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS, TRUE, FALSE,
                    GX2_COMPARE_FUNC_EQUAL, GX2_STENCIL_FUNCTION_REPLACE, GX2_STENCIL_FUNCTION_REPLACE,
                    GX2_STENCIL_FUNCTION_KEEP, GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_KEEP,
                    GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP);
                GX2SetStencilMask(0x7F, 0x80, draw.stencil, 0x7F, 0x80, draw.stencil);
                GX2SetAlphaTest(FALSE, GX2_COMPARE_FUNC_ALWAYS, 0.0f);
                GX2SetTargetChannelMasks(NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS,
                    NO_CHANNELS, NO_CHANNELS, NO_CHANNELS);
                drawDraw(draw, HB_GPU_DRAW_EQUAL_US);
                GX2SetAlphaTest(TRUE, GX2_COMPARE_FUNC_GREATER, alphaMin);
            }
            if (!simpleSplit) setShaders((draw.band ? bandGroups : groups)[draw.shader == 7 ? 12 : 3], draw);
        }
        if (simpleSplit) {
            // With a strict depth test an opaque sample cannot pass twice. It either wrote its
            // depth or already failed against a closer sample. Keep the same shader without a
            // discard, and omit the second output entirely for draws that don't write depth.
            if (!(draw.alphaKinds & HAS_PARTIAL)) return;
            if (!draw.depthWrite) GX2SetPixelShader(liteMod[draw.band].pixelShader);
        }
        if (draw.translucent && !equalMarks && clearUnblended) {
            // The DS writes translucent pixels over transparent ones without blending. Blending with the clear
            // color would darken them, as it did to the sky in Bowser's Inside Story.
            if (!trackClear) {
                // Mark pixels still at clear depth without the translucent flag by drawing at clear depth.
                // Shadow masks use the same bit, and where a shadow skips pixels of its own ID their marks stay, so the bit
                // is cleared under the rest of the polygon first; Spirit Tracks' train, whose shadow has the train's ID,
                // otherwise got its sparkles drawn unblended over it, with their alpha near 0, which showed as black squares
                if (masksEnd) marksLost = true;
                GX2SetViewport(0, 0, width, height, depthClear, depthClear);
                GX2SetDepthStencilControl(TRUE, FALSE, GX2_COMPARE_FUNC_EQUAL, TRUE, FALSE, GX2_COMPARE_FUNC_EQUAL,
                    GX2_STENCIL_FUNCTION_REPLACE, GX2_STENCIL_FUNCTION_ZERO, GX2_STENCIL_FUNCTION_ZERO,
                    GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP,
                    GX2_STENCIL_FUNCTION_KEEP);
                GX2SetStencilMask(0x40, 0x80, 0x80, 0x40, 0x80, 0x80); // No translucent flag; set the top bit
                GX2SetTargetChannelMasks(NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS,
                    NO_CHANNELS, NO_CHANNELS, NO_CHANNELS);
                drawDraw(draw, HB_GPU_DRAW_ALPHA_MARK_US);
                GX2SetViewport(0, 0, width, height, 0, 1);
            }

            // Draw unblended where bit 7 is set, clearing it. The ID written here stops the blended draw
            // below from drawing the same pixels again.
            GX2SetColorControl(GX2_LOGIC_OP_COPY, 0x00, FALSE, TRUE);
            GX2SetDepthStencilControl(TRUE, draw.depthWrite, func, TRUE, FALSE, GX2_COMPARE_FUNC_NOT_EQUAL,
                GX2_STENCIL_FUNCTION_REPLACE, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP,
                GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP,
                GX2_STENCIL_FUNCTION_KEEP);
            GX2SetStencilMask(0x80, 0xFF, draw.stencil, 0x80, 0xFF, draw.stencil);
            GX2SetTargetChannelMasks(colorMask, (attribs && draw.depthWrite) ? depthMask : NO_CHANNELS,
                NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS);
            drawDraw(draw, HB_GPU_DRAW_UNBLENDED_US);
            GX2SetColorControl(GX2_LOGIC_OP_COPY, 0x01, FALSE, TRUE);
        }
        GX2SetDepthStencilControl(TRUE, draw.depthWrite, func, TRUE, FALSE, stencilFunc, GX2_STENCIL_FUNCTION_REPLACE,
            GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP, GX2_COMPARE_FUNC_ALWAYS,
            GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP);
        GX2SetStencilMask(stencilTest, stencilWrite, draw.stencil, stencilTest, stencilWrite, draw.stencil);
        // Only solid pixels set all the attributes, since translucent ones keep the solid polygon's ID underneath, but
        // translucent ones that write depth set it there too, which fog uses: Mario Kart's translucent road would
        // otherwise be fogged by the sky's depth behind it
        GX2SetTargetChannelMasks(colorMask, !attribs ? NO_CHANNELS : draw.solid ? GX2_CHANNEL_MASK_RGBA :
            draw.depthWrite ? depthMask : NO_CHANNELS,
            NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS);
        drawDraw(draw, draw.split ? (draw.shader == 7 ? HB_GPU_DRAW_TOONTRANS_US : HB_GPU_DRAW_MODTRANS_US) : shaderSlot);
    };

    // On heavy frames, the polygons built so far are sent in pieces while the rest are built, so the GPU draws them
    // in the meantime; GX2 is only taken if it's free, and the context state is set again each time, since the UI can
    // draw in between; draws that were sent can't be extended
    // With large targets even a short polygon list can cover the screen. Start
    // the clears and first draws early enough to overlap building that list.
    bool large = scale3D >= 3;
    uint32_t firstChunk = large ? FIRST_CHUNK_VERTICES / 4 : FIRST_CHUNK_VERTICES;
    bool chunked = Settings::gpuOverlap && !msaa && polygonCount >= (large ? CHUNK_POLYGONS / 4 : CHUNK_POLYGONS);
#ifdef GPU_DUMP
    chunked = false;
#endif
    bool started = false;
    size_t sentDraws = 0, sentTextures = 0;
    uint32_t sentVertices = 0, sentRows = 0;
    std::unique_lock<std::mutex> guard(gx2Mutex, std::defer_lock);
    HB_TIMER(hbDraw);
    // Start the frame on the GPU once GX2 is held, making what the CPU wrote so far visible to it; this adds GPU
    // commands, so it has to be done with GX2 held
    auto startFrame = [&]() {
#ifdef HEARTBEAT
        hbDraw = std::chrono::steady_clock::now();
#endif
#if defined(HEARTBEAT) && defined(GPU_TIMELINE)
        // Time each part of the frame on the GPU by waiting for it to go idle between them, which serializes the frame
        // with the UI's drawing, but shows exactly where the GPU's time goes
        hbStart = OSGetSystemTime();
        GX2DrawDone();
        Heartbeat::values[HB_GPU_PRIOR_US] += hbUs();
        hbLapStart = OSGetSystemTime();
#endif
        if (gpuEdges)
            GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, edgeTexture.surface.image, edgeTexture.surface.imageSize);
        GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, toonTexture.surface.image, toonTexture.surface.imageSize);
        if (clearChanged) {
            GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, clearColorTexture.surface.image, clearColorTexture.surface.imageSize);
            GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, clearDepthTexture.surface.image, clearDepthTexture.surface.imageSize);
        }
        if (fogUpdated)
            GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, fogTexture.surface.image, fogTexture.surface.imageSize);
        GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, &vertices[QUAD], 6 * sizeof(GpuVertex));
        GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, rowCorners, 4 * sizeof(float[4]));
        started = true;
    };
    auto showBuilt = [&]() {
        for (; sentTextures < updated.size(); sentTextures++)
            GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, updated[sentTextures]->surface.image,
                updated[sentTextures]->surface.imageSize);
        if (count > sentVertices)
            GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, &vertices[sentVertices],
                (count - sentVertices) * sizeof(GpuVertex));
        sentVertices = count;
        if (rowCount > sentRows)
            GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, &rowRecords[sentRows],
                (rowCount - sentRows) * sizeof(RowRecord));
        sentRows = rowCount;
    };
    // Process disjoint groups of rows after geometry and crack filling.
    // The CPU can draw the first rows while the GPU finishes the rest.
    const bool streamRows = Settings::gpuOverlap && tiled && dsAntiAlias && gpuEdges &&
        !compact && !msaa && !bitmap && !fog && polygonCount > 0;

    // Restrict changes to ordinary, depth-writing solids within the current
    // submission. The draw list itself stays in DS order for masks and edges.
    auto submitRange = [&](size_t first, size_t end) {
        // A W-buffer reverses the depth comparison. Keep its original order.
        const bool orderMSAA = tiled && msaa && gpuEdges && !bitmap && !fog;
        if (wBuffer || (!streamRows && !orderMSAA)) {
            for (size_t i = first; i < end; ++i) submitDraw(draws[i]);
            return;
        }
        // Submit nearer surfaces first so the depth test can reject hidden pixels.
        // Bound the insertion sort cost even for a long run of solid polygons.
        struct Item { size_t index; float low, high; };
        constexpr size_t capacity = 64;
        Item queue[capacity];
        size_t used = 0;
        auto drain = [&]() {
            for (size_t j = 0; j < used; ++j) submitDraw(draws[queue[j].index]);
            used = 0;
        };
        for (size_t i = first; i < end; ++i) {
            const GpuDraw &d = draws[i];
            if (!d.solid || d.translucent || !d.depthWrite || d.depthEqual ||
                    d.shadow || d.clearMask || d.split || d.rows || d.quads || d.lines || !d.count) {
                drain();
                submitDraw(draws[i]);
                continue;
            }
            if (used == capacity) drain();
            Item item = {i, 1.0f, 0.0f};
            for (uint32_t j = d.first; j < d.first + d.count; ++j) {
                const float *p = vertices[j].pos;
                if (!(p[3] > 0 && p[2] >= 0 && p[2] <= p[3])) {
                    item.low = 0;
                    item.high = 1;
                    break;
                }
                float z = p[2] / p[3];
                item.low = std::min(item.low, z);
                item.high = std::max(item.high, z);
            }
            // Keep overlapping and equal-depth draws in submission order.
            // Also leave a 512-unit guard in DS Z for rasterization rounding.
            size_t pos = used++;
            while (pos && item.high + 512.0f / 16777216.0f < queue[pos - 1].low) {
                queue[pos] = queue[pos - 1];
                --pos;
            }
            queue[pos] = item;
        }
        drain();
    };
    auto sendBuilt = [&]() {
        // GX2 may have been used by others since the last draws were sent
        bound.valid = false;
        showBuilt();
        submitRange(sentDraws, draws.size());
        sentDraws = draws.size();
    };
    auto sendChunk = [&]() {
#if defined(HEARTBEAT) && defined(GPU_TIMELINE)
        // Draw all polygons at once after building, so their GPU time can be told apart from the rest
        return;
#endif
        if (!guard.try_lock()) return;
        if (!started) {
            startFrame();
            setupPass(1);
        }
        else {
            GX2SetContextState(state);
        }
        sendBuilt();
        GX2Flush();
        guard.unlock();
    };

#if !defined(HEARTBEAT) || !defined(GPU_TIMELINE)
    // Try the previous frame's prediction first. A miss can still overlap the clear with
    // building the draw list, or fall back to setupPass if the UI holds GX2.
    const MsaaClear clearValues{scale3D, clear, depthClear, clearStencil};
    bool canClearEarly = Settings::gpuOverlap && tiled && msaa && !bitmap && polygonCount > 0;
    bool preclear = canClearEarly && !Settings::frameskip;
    clearedMS = preclear && preparedStamp && prepared == clearValues;
    auto clearMS = [&] {
        GX2SetContextState(state);
        GX2ClearColor(&view.msaaColor, clearR, clearG, clearB, clearA);
        GX2ClearDepthStencilEx(&view.msaaDepth, depthClear, clearStencil, GX2_CLEAR_FLAGS_BOTH);
        GX2Flush();
    };
    if (canClearEarly && !clearedMS && guard.try_lock()) {
        clearMS();
        clearedMS = true;
        guard.unlock();
    }
#endif
    HB_ADD_US(HB_GPU_PRELOOP_US, hbBuild);
    bool inMasks = false;
#ifdef GPU_DUMP
    std::vector<uint32_t> dumpMap; // Pairs of polygon index and first vertex
#endif
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < polygonCount; i++) {
            _Polygon *polygon = &polygons[i];
            // Wireframe polygons have alpha 0, and their edges are drawn solid
            bool wireframe = (polygon->alpha == 0);
            bool translucent = translucentPolygon(*polygon);
            if (translucent != (pass == 1)) continue;
            if (polygon->size < 3) continue;
            if (count + (wireframe ? (polygon->size * 2) : ((polygon->size - 2) * 3)) > MAX_VERTICES) break;

            // Pick the shader and texture; toon and highlight polygons use a white texel if they aren't textured
            GpuDraw draw = {};
            bool textured = texturing && polygon->textureFmt != 0;
            HB_TICK_TIMER(hbTexture);
            draw.texture = textured ? getTexture(renderer, polygon, opaquePass && !translucent) : nullptr;
            HB_ADD_TICKS(HB_GPU_TEXTURE_US, hbTexture);
            HB_TICK_TIMER(hbSetup);
            draw.lines = wireframe;
            draw.shader = !draw.texture ? 0 : (polygon->mode == 1 || polygon->mode == 3) ? 2 : 1;
            if (polygon->mode == 2) {
                draw.shader = 7;
                if (!draw.texture) draw.texture = &whiteTexture;
            }
            draw.sampler = (polygon->repeatS ? (polygon->flipS ? 2 : 1) : 0) + (polygon->repeatT ? (polygon->flipT ? 2 : 1) : 0) * 3;
            draw.translucent = translucent && blending;
            draw.depthEqual = polygon->depthTestEqual;
            draw.depthWrite = !translucent || polygon->transNewDepth;
            // Pixels are translucent if their final alpha isn't full, which is all of them for translucent polygons,
            // while full-alpha polygons with translucent textures can also give opaque pixels, which act like solid ones
            draw.solid = !translucent;
            draw.stencil = translucent ? (0x40 | polygon->id) : polygon->id;
            draw.split = translucent && polygon->alpha == 0x3F;
            // A split draw writes the solid ID and distances only where the texture is opaque.
            bool distances = (dsAntiAlias && draw.solid) || (mixedEdges && (draw.solid || draw.split));
            draw.alphaKinds = draw.texture ? lastAlphaKinds : UNKNOWN_ALPHA;
            draw.noFog = translucent && !polygon->fog;

            // Shadow polygons with ID 0 are masks, which only mark where they're hidden; the first in a row clears
            // the marks of the last group, and their color doesn't matter
            if (polygon->mode == 3) {
                draw.shadow = polygon->id ? 2 : 1;
                draw.split = false;
                draw.noFog = false;
                if (draw.shadow == 1) {
                    draw.texture = nullptr;
                    draw.shader = 0;
                    draw.depthWrite = false;
                    draw.clearMask = !inMasks;
                }
            }
            inMasks = (draw.shadow == 1);
            draw.first = count;
#ifdef GPU_DUMP
            dumpMap.push_back(i);
            dumpMap.push_back(count);
#endif

            // Get a polygon vertex, swapping back the last 2 of unclipped quad strip polygons, which are swapped
            auto vertex = [&](int k) -> Vertex& {
                if (polygon->crossed && k >= 2) k ^= 1;
                return verts[polygon->vertices + k];
            };

            // The DS samples pixels at their top-left corners while the GPU uses their centers, so vertices move half
            // a pixel to line them up, but just short of that, so pixels exactly on an edge are drawn or skipped like
            // on the DS; texture coordinates move back by the same amount, using how they change across the polygon
            float shiftS = 0, shiftT = 0;
            // The DS works out texture coordinates along the left and right edges of each row, then across the row
            // between its first and last whole pixels; on a slanted edge those aren't where the edge really is, and
            // with about a texel per pixel, as for sprites drawn with 3D, the GPU's triangles read the next texel along
            // the edge in places. Flat polygons with a slanted edge are drawn a row at a time instead, with the
            // software renderer's own values for each row. Moving a row's end by up to a pixel moves its texels by up to
            // how much they change across a pixel, so this is only done where that's 0.4 texels or more, as for sprites,
            // and not where textures are much smaller than drawn, which could only show neighbors along edges anyway;
            // past a budget of rows a frame, the rest are drawn as triangles too. Only quads are, like sprites: the
            // triangles of models drawn without perspective are flat too, but their edges are mostly shared, and
            // there can be so many that drawing them a row at a time slowed New Super Mario Bros.' intro to about 52 fps
            // Most are drawn from row records, which the row shader makes quads from; polygons with the equal depth test
            // also need positions at the far end of its margin, and shadows are drawn in passes with marks, so those
            // keep writing vertices, as do debug builds that save the vertices the GPU was given
            bool strips = false, sized = false, records = !draw.depthEqual && !draw.shadow;
#ifdef GPU_DUMP
            records = false;
#endif
            if (textured && polygon->size >= 4) {
                Vertex &a = vertex(0), &b = vertex(1), &c = vertex(2);
                float bx = b.x - a.x, by = b.y - a.y, cx = c.x - a.x, cy = c.y - a.y;
                float bs = (b.s - a.s) / 16.0f, bt = (b.t - a.t) / 16.0f, cs = (c.s - a.s) / 16.0f, ct = (c.t - a.t) / 16.0f;
                if (float det = bx * cy - cx * by) {
                    shiftS = EDGE_BIAS * ((bs * cy - cs * by) + (cs * bx - bs * cx)) / det;
                    shiftT = EDGE_BIAS * ((bt * cy - ct * by) + (ct * bx - bt * cx)) / det;

                    // From 0.4 texels a pixel across rows, in either coordinate, to 1.5 texels a native pixel in both
                    float ds = fabsf(bs * cy - cs * by), dt = fabsf(bt * cy - ct * by), area = fabsf(det);
                    float limit = 1.5f / scale3D * area;
                    sized = std::max(ds, dt) >= 0.4f * area && ds <= limit && dt <= limit;
                }

                // Only flat polygons have linear rows; rows are counted here to see that they fit
                int top = vertex(0).y, bottom = top;
                bool flat = true, slanted = false;
                for (int k = 0; k < polygon->size; k++) {
                    Vertex &v = vertex(k), &n = vertex((k + 1) % polygon->size);
                    flat &= (v.w == a.w);
                    slanted |= (v.x != n.x && v.y != n.y);
                    top = std::min<int>(top, v.y);
                    bottom = std::max<int>(bottom, v.y);
                }
                // At high resolution, flat polygons keep their texture within the texels the DS reads, which the band
                // shaders below can't, so a flat polygon whose triangles would crease its texture is drawn a row at a
                // time too, however many texels a pixel it has. Plasma's lightning in Pokemon Black 2 is drawn with quads
                // narrowing to a pixel or two at one end, whose triangles were a thin line along the bolt and one with
                // the texture far from where the DS's rows put it
                if (scale3D > 1 && flat && slanted && !sized) {
                    int left = vertex(0).x, right = left;
                    for (int k = 1; k < polygon->size; k++) {
                        left = std::min<int>(left, vertex(k).x);
                        right = std::max<int>(right, vertex(k).x);
                    }
                    if (std::max(right - left, bottom - top) >= (8 * scale3D)) {
                        PolygonFloats pf;
                        for (int k = 0; k < polygon->size; k++) {
                            Vertex &v = vertex(k);
                            pf.x[k] = float(v.x);
                            pf.y[k] = float(v.y);
                            pf.w[k] = (v.w > 0) ? float(v.w) : 1.0f;
                            pf.s[k] = v.s / 16.0f;
                            pf.t[k] = v.t / 16.0f;
                            for (int c = 0; c < 3; c++)
                                pf.c[c][k] = float((v.color >> (c * 6)) & 0x3F);
                        }
                        float score[10];
                        sized = score[fanScores(polygon->size, pf, score)] > 0.125f;
                    }
                }

                // Edge marking and DS anti-aliasing can take separate quads for both ends and the middle.
                int rows = bottom - top + 1;
                int quads = distances ? 3 : 1;
#ifdef GPU_NO_STRIPS
                // Debug builds can leave this out, to compare how long frames take without it
                strips = false;
#else
                strips = !wireframe && flat && slanted && sized && stripRows + rows <= STRIP_ROWS &&
                    (records ? (rowCount + rows * quads <= MAX_ROW_QUADS) : (count + rows * quads * 4 <= MAX_VERTICES));
#endif
                if (strips) stripRows += rows;
            }
            draw.rows = strips && records;
            draw.quads = strips && !records;
            if (draw.rows) draw.first = rowCount;

            // At high resolution, flat polygons only read the texels their native pixels would, so the pixels in
            // between don't show texels the DS never draws, like the next image in a texture atlas
            int32_t texBounds[4];
            float bounds[4] = { -1e9f, -1e9f, 1e9f, 1e9f };
            if (textured && renderer->textureBounds(polygon, scale3D, texBounds))
                for (int b = 0; b < 4; b++) bounds[b] = float(texBounds[b]);

            // Convert a polygon vertex for the shaders, with texture coordinates in texels
            // Wireframe edges are opaque; toon and highlight colors come from the shader, by the red level
            float alpha = wireframe ? 1.0f : (polygon->alpha / 63.0f);
            auto place = [&](GpuVertex &out, float x, float y, float z, float w) {
                // The DS passes the equal depth test within a margin on both sides, which shadows and other decals on
                // the ground rely on, since their depth isn't exactly the ground's; those polygons are drawn that much
                // closer, and also placed that much farther, to mark first where the depth isn't past the far end
                float depth;
                if (polygon->depthTestEqual) {
                    depth = wBuffer ? (minW / std::max(w - 0xFF, minW)) : (std::max(z - 0x200, 0.0f) / 0x1000000);
                    float far = wBuffer ? (minW / (w + 0xFF)) : (std::min(z + 0x200, float(0x1000000)) / 0x1000000);
                    out.far[0] = ((x + 0.5f - EDGE_BIAS + SNAP_SHIFT) * xScale - 1) * w;
                    out.far[1] = (1 - (y + 0.5f - EDGE_BIAS + SNAP_SHIFT) * yScale) * w;
                    out.far[2] = far * w;
                    out.far[3] = w;
                }
                else {
                    depth = wBuffer ? (minW / w) : (z / 0x1000000);
                }
                out.pos[0] = ((x + 0.5f - EDGE_BIAS + SNAP_SHIFT) * xScale - 1) * w;
                out.pos[1] = (1 - (y + 0.5f - EDGE_BIAS + SNAP_SHIFT) * yScale) * w;
                out.pos[2] = depth * w;
                out.pos[3] = w;
                out.attrib[2] = wBuffer ? 1.0f : w;
                out.attrib[3] = wBuffer ? w : z * w;
            };
            // The floats are kept for working out creases and bands, since converting integers is slow on the CPU
            PolygonFloats pf;
            auto convert = [&](GpuVertex &out, int k) {
                Vertex &v = vertex(k);
                float x = float(v.x), y = float(v.y), z = float(v.z), w = (v.w > 0) ? float(v.w) : 1.0f;
                float s = v.s / 16.0f, t = v.t / 16.0f;
                pf.x[k] = x;
                pf.y[k] = y;
                pf.z[k] = z;
                pf.w[k] = w;
                pf.s[k] = s;
                pf.t[k] = t;
                pf.c[0][k] = float((v.color >> 0) & 0x3F);
                pf.c[1][k] = float((v.color >> 6) & 0x3F);
                pf.c[2][k] = float((v.color >> 12) & 0x3F);
                place(out, x, y, z, w);
                out.tex[0] = s - shiftS;
                out.tex[1] = t - shiftT;
                out.color[0] = COLOR_LEVELS.levels[(v.color >> 0) & 0x3F];
                out.color[1] = COLOR_LEVELS.levels[(v.color >> 6) & 0x3F];
                out.color[2] = COLOR_LEVELS.levels[(v.color >> 12) & 0x3F];
                out.color[3] = alpha;
                out.attrib[0] = polygon->id * 4 + 1 + (polygon->fog ? 2 : 0);
                out.attrib[1] = 0.0f;
                memcpy(out.bounds, bounds, sizeof(bounds));
            };

            // Add the polygon as a fan of triangles
            // For edge marking and anti-aliasing, each vertex gets its distance to each of the triangle's edges that are edges of
            // the polygon, measured across rows for mostly horizontal edges and across columns for others like the DS
            // does, and from the pixel center; inner edges are far away, so the nearest one gives the coverage
            // They're interpolated with perspective like the other values, which is close enough within a pixel
            HB_ADD_TICKS(HB_GPU_SETUP_US, hbSetup);
            HB_TICK_TIMER(hbVertex);
            GpuVertex converted[10]; // Each polygon vertex is converted once, since the fan shares one
            for (int k = 0; k < polygon->size; k++)
                convert(converted[k], k);
            HB_ADD_TICKS(HB_GPU_VERTEX_US, hbVertex);
            HB_TICK_TIMER(hbFan);

            // Wireframe polygons are drawn as lines along their edges instead, which aren't anti-aliased
            for (int k = 0; wireframe && k < polygon->size; k++) {
                for (int c = 0; c < 2; c++) {
                    GpuVertex &out = vertices[count++];
                    copyVertex(out, converted[(k + c) % polygon->size]);
                    out.tex[2] = out.tex[3] = out.attrib[1] = 0.5f; // Fully covered, all outline
                }
            }
            // Textured polygons whose triangles would crease the texture by more than an eighth of a texel, or their
            // vertex colors by more than a level, are cut into bands, which their shaders draw like the DS's rows
            // (colors still change across each band's triangles, which keeps them within a few levels); those whose
            // shaders can't start the fan from the
            // vertex whose diagonals crease the least instead, see fanScores. Polygons under 8 native pixels on both
            // sides are left as they are: a crease can only bend the texture inside them, and on a Mario Kart starting
            // grid they're about a third of the polygons that would be checked and cut
            int start = 0;
            bool band = false;
            bool large = false;
            if (textured && !wireframe && !strips && polygon->size >= 4) {
                int minX = vertex(0).x, maxX = minX, minY = vertex(0).y, maxY = minY;
                for (int k = 1; k < polygon->size; k++) {
                    Vertex &v = vertex(k);
                    minX = std::min<int>(minX, v.x);
                    maxX = std::max<int>(maxX, v.x);
                    minY = std::min<int>(minY, v.y);
                    maxY = std::max<int>(maxY, v.y);
                }
                large = std::max(maxX - minX, maxY - minY) >= (8 * scale3D);

                // A parallelogram with the same W at every corner, whose texture coordinates and colors follow one
                // mapping across it, has no crease to score: its diagonals' middles are where the DS's rows put them,
                // within rounding (under 0.01 texels in 2 million random ones, against the 0.125 limit). Sprites drawn
                // with 3D are mostly these, like the ~1,000 tiles of Bowser's Inside Story's scenes as Bowser
                if (large && polygon->size == 4) {
                    Vertex &a = vertex(0), &b = vertex(1), &c = vertex(2), &d = vertex(3);
                    auto level = [](uint32_t color, int shift) {
                        int c = (color >> shift) & 0x3F;
                        return c ? c * 8 + 7 : 0; // As colors are interpolated, at 9 bits
                    };
                    bool affine = a.w == b.w && a.w == c.w && a.w == d.w &&
                        a.x + c.x == b.x + d.x && a.y + c.y == b.y + d.y && a.s + c.s == b.s + d.s &&
                        a.t + c.t == b.t + d.t;
                    for (int shiftC = 0; affine && shiftC < 18; shiftC += 6)
                        affine = level(a.color, shiftC) + level(c.color, shiftC) == level(b.color, shiftC) +
                            level(d.color, shiftC);
                    if (affine) large = false;
                }
            }
            if (large) {
                float score[10];
                int best = fanScores(polygon->size, pf, score);
                if (score[0] > 0.125f) {
                    band = draw.shader != 0 && !draw.shadow && !polygon->depthTestEqual && bounds[0] == -1e9f &&
                        count + (polygon->size - 1) * 6 <= MAX_VERTICES;
                    if (!band && score[best] + 0.125f < score[0]) start = best;
                }
            }
            draw.band = band;

            // Cut a polygon into bands at the rows of its vertices, so each band has one left edge and one right edge,
            // like the DS's rows between two vertices. Inside a band, the distances to the two edges and the edges'
            // texture coordinates over W and 1/W on each row all change linearly across the screen, so the GPU's
            // triangles carry them exactly, and the band shaders work out the texture coordinates from them as the DS
            // does across a row. They're multiplied by the vertex's W, since the GPU divides interpolated values by the
            // interpolated 1/W, which cancels out in the shaders' own division
            if (band) {
                int n = polygon->size;
                const float *px = pf.x, *py = pf.y, *pz = pf.z, *pq = pf.q, *ps = pf.sq, *pt = pf.tq;

                // Each vertex's next one, instead of taking remainders, since dividing integers is slow on the CPU
                int next[10];
                for (int k = 0; k < n; k++)
                    next[k] = (k + 1 < n) ? k + 1 : 0;

                // The rows of the vertices, in order, each once
                float rows[10];
                int rowsUsed = 0;
                for (int k = 0; k < n; k++) {
                    int r = 0;
                    while (r < rowsUsed && rows[r] < py[k]) r++;
                    if (r < rowsUsed && rows[r] == py[k]) continue;
                    memmove(&rows[r + 1], &rows[r], (rowsUsed - r) * sizeof(float));
                    rows[r] = py[k];
                    rowsUsed++;
                }

                // The horizontal edge on a row, if there's one
                auto flatEdge = [&](float y) {
                    for (int e = 0; e < n; e++)
                        if (py[e] == y && py[next[e]] == y && px[e] != px[next[e]]) return e;
                    return -1;
                };

                // Each edge's line for the distances from it, worked out once: along its major axis, with the polygon on
                // the positive side, or no sign if that can't be told
                float lineK[10], lineC[10], lineSign[10];
                bool lineX[10];
                for (int e = 0; distances && e < n; e++) {
                    int a = e, b = next[e];
                    float dx = px[b] - px[a], dy = py[b] - py[a];
                    lineSign[e] = 0;
                    if (!dx && !dy) continue;
                    bool xMajor = lineX[e] = fabsf(dx) > fabsf(dy);
                    float k = lineK[e] = xMajor ? (dy / dx) : (dx / dy);
                    float c0 = lineC[e] = xMajor ? (k * px[a] - py[a]) : (k * py[a] - px[a]);
                    float side = 0;
                    for (int o = 2; o < n && !side; o++) {
                        int v = (a + o < n) ? a + o : a + o - n;
                        float ox = px[v], oy = py[v];
                        side = xMajor ? (oy - k * ox + c0) : (ox - k * oy + c0);
                    }
                    lineSign[e] = (side > 0) ? 1.0f : (side < 0) ? -1.0f : 0.0f;
                }
                auto edgeDistance = [&](int e, float x, float y) {
                    if (!lineSign[e]) return 1000.0f;
                    float ax = x + 0.5f - EDGE_BIAS, ay = y + 0.5f - EDGE_BIAS;
                    return (lineX[e] ? (ay - lineK[e] * ax + lineC[e]) : (ax - lineK[e] * ay + lineC[e])) * lineSign[e];
                };

                // A point on an edge at a row, with how far along the edge it is; points at the edge's ends are its
                // vertices exactly, so a band that narrows to a point has the same X on both sides
                struct EdgePoint { float x, q, s, t, f; };
                auto edgePoint = [&](int e, float y) -> EdgePoint {
                    int a = e, b = next[e];
                    if (y == py[a]) return { px[a], pq[a], ps[a], pt[a], 0.0f };
                    if (y == py[b]) return { px[b], pq[b], ps[b], pt[b], 1.0f };
                    float f = (y - py[a]) * pf.invHeight[e];
                    return { px[a] + (px[b] - px[a]) * f, pq[a] + (pq[b] - pq[a]) * f, ps[a] + (ps[b] - ps[a]) * f,
                        pt[a] + (pt[b] - pt[a]) * f, f };
                };

                // Find each band's left and right edges halfway down it
                int leftEdge[10], rightEdge[10];
                for (int i = 0; i + 1 < rowsUsed; i++) {
                    float middle = (rows[i] + rows[i + 1]) * 0.5f, leftX = 1e9f, rightX = -1e9f;
                    leftEdge[i] = rightEdge[i] = -1;
                    for (int e = 0; e < n; e++) {
                        int a = e, b = next[e];
                        if (!pf.invHeight[e] || middle < std::min(py[a], py[b]) || middle > std::max(py[a], py[b])) continue;
                        float x = px[a] + (px[b] - px[a]) * (middle - py[a]) * pf.invHeight[e];
                        if (x < leftX) { leftX = x; leftEdge[i] = e; }
                        if (x > rightX) { rightX = x; rightEdge[i] = e; }
                    }
                }

                // Make a row's left and right corners on two edges; everything changes along an edge like on the DS, Z
                // linearly and the rest with perspective
                auto makeRow = [&](GpuVertex (&out)[2], EdgePoint (&points)[2], float y, int leftE, int rightE) {
                    int edges[2] = { leftE, rightE };
                    for (int side = 0; side < 2; side++)
                        points[side] = edgePoint(edges[side], y);
                    const EdgePoint &l = points[0], &r = points[1];
                    for (int side = 0; side < 2; side++) {
                        int a = edges[side], b = next[a];
                        const EdgePoint &p = points[side];
                        GpuVertex &v = out[side];
                        float w = 1.0f / p.q, g = p.f * pq[b] * w;
                        copyVertex(v, converted[a]);
                        place(v, p.x, y, pz[a] + (pz[b] - pz[a]) * p.f, w);
                        for (int c = 0; c < 3; c++)
                            v.color[c] = converted[a].color[c] + (converted[b].color[c] - converted[a].color[c]) * g;
                        v.tex[0] = (p.x - l.x) * w;
                        v.tex[1] = (r.x - p.x) * w;
                        v.bounds[0] = l.s * w;
                        v.bounds[1] = r.s * w;
                        v.bounds[2] = l.t * w;
                        v.bounds[3] = r.t * w;
                        v.far[0] = r.q * w;
                        v.far[1] = l.q * w;
                        v.far[2] = v.far[3] = 0.0f;
                    }
                };
                auto samePoint = [](const EdgePoint &a, const EdgePoint &b) {
                    return a.x == b.x && a.q == b.q && a.s == b.s && a.t == b.t;
                };

                // Make each row's corners once, on the edges of the band below it, or of the band above it for the last
                // row or when the band below has no width; a band shares the corners of the row it ends on when they
                // were made on its own edges, or when its edges give the same points there, which they do unless
                // rounding crossed them
                GpuVertex rowCorner[10][2];
                EdgePoint rowPoint[10][2];
                int rowFrom[10];
                auto usable = [&](int i) { return i >= 0 && i + 1 < rowsUsed && leftEdge[i] >= 0 && leftEdge[i] != rightEdge[i]; };
                for (int i = 0; i < rowsUsed; i++) {
                    int from = usable(i) ? i : usable(i - 1) ? i - 1 : -1;
                    if (from < 0) continue;
                    makeRow(rowCorner[i], rowPoint[i], rows[i], leftEdge[from], rightEdge[from]);
                    rowFrom[i] = from;
                }

                uint16_t *bandList = !fillCracks ? nullptr : draw.solid ? edgeIndices :
                    (gpuEdges && draw.split) ? ownEdgeIndices : nullptr;
                uint32_t &bandCount = (bandList == edgeIndices) ? edgeCount : ownEdgeCount;
                bool crackEdges = bandList && bandCount + n * 4 <= MAX_EDGE_INDICES;
                if (bandList && !crackEdges) edgesFull = true;
                for (int i = 0; i + 1 < rowsUsed; i++) {
                    int left = leftEdge[i], right = rightEdge[i];
                    if (!usable(i)) continue;
                    float top = rows[i], bottom = rows[i + 1];

                    // The band's corners: top left, top right, bottom right and bottom left; the bottom ones are made
                    // apart when the next row's don't match its edges
                    GpuVertex ownBottom[2];
                    EdgePoint ownPoints[2];
                    const GpuVertex *bottomCorner = rowCorner[i + 1];
                    const EdgePoint *bottomPoints = rowPoint[i + 1];
                    bool sameEdges = (leftEdge[rowFrom[i + 1]] == left && rightEdge[rowFrom[i + 1]] == right);
                    if (!sameEdges && (!samePoint(edgePoint(left, bottom), rowPoint[i + 1][0]) ||
                            !samePoint(edgePoint(right, bottom), rowPoint[i + 1][1]))) {
                        makeRow(ownBottom, ownPoints, bottom, left, right);
                        bottomCorner = ownBottom;
                        bottomPoints = ownPoints;
                    }
                    const GpuVertex *corners[4] = { &rowCorner[i][0], &rowCorner[i][1], &bottomCorner[1], &bottomCorner[0] };
                    float cx[4] = { rowPoint[i][0].x, rowPoint[i][1].x, bottomPoints[1].x, bottomPoints[0].x };
                    float cy[4] = { top, top, bottom, bottom };

                    // Each corner lists the polygon edges it's on: left, right, and the polygon's own top or bottom edge
                    // if it's horizontal; a triangle side is on a polygon edge if both its corners are
                    bool topPoint = (cx[0] == cx[1]), bottomPoint = (cx[3] == cx[2]);
                    int topEdge = (i == 0 && !topPoint) ? flatEdge(top) : -1;
                    int bottomEdge = (i + 2 == rowsUsed && !bottomPoint) ? flatEdge(bottom) : -1;
                    int on[4] = { 1 | (topPoint ? 2 : 0) | ((topEdge >= 0) ? 4 : 0), 2 | (topPoint ? 1 : 0) | ((topEdge >= 0) ? 4 : 0),
                        2 | (bottomPoint ? 1 : 0) | ((bottomEdge >= 0) ? 8 : 0), 1 | (bottomPoint ? 2 : 0) | ((bottomEdge >= 0) ? 8 : 0) };
                    int edgeOf[4] = { left, right, topEdge, bottomEdge };

                    // Draw the band as 2 triangles, or 1 where it narrows to a point
                    int tris[2][3], triCount = 0, at[4] = { -1, -1, -1, -1 };
                    if (!topPoint) { tris[triCount][0] = 0; tris[triCount][1] = 1; tris[triCount][2] = 2; triCount++; }
                    if (!bottomPoint || topPoint) { tris[triCount][0] = 0; tris[triCount][1] = 2; tris[triCount][2] = 3; triCount++; }
                    for (int k = 0; k < triCount; k++) {
                        int *tri = tris[k];
                        float dist[3][3];
                        for (int e = 0; e < 3; e++) {
                            // The side opposite each corner, measured from each corner
                            static const int after[3] = { 1, 2, 0 }, before[3] = { 2, 0, 1 };
                            int u = tri[after[e]], v = tri[before[e]], shared = on[u] & on[v], edge = -1;
                            for (int bit = 0; bit < 4 && edge < 0; bit++)
                                if (shared & (1 << bit)) edge = edgeOf[bit];
                            for (int c = 0; c < 3; c++)
                                dist[c][e] = !distances ? 0.0f : (edge >= 0) ? edgeDistance(edge, cx[tri[c]], cy[tri[c]]) : 1000.0f;
                        }
                        for (int c = 0; c < 3; c++) {
                            GpuVertex &out = vertices[count];
                            claimBlock(&out);
                            claimBlock(&out.color);
                            claimBlock(&out.bounds);
                            copyVertex(out, *corners[tri[c]]);
                            out.tex[2] = dist[c][0];
                            out.tex[3] = dist[c][1];
                            out.attrib[1] = dist[c][2];
                            if (at[tri[c]] < 0) at[tri[c]] = count;
                            count++;
                        }
                    }

                    // List the band's sides on the polygon's outline for filling cracks, where a band that narrows to a
                    // point only has one of the corners there
                    if (crackEdges) {
                        auto addEdge = [&](int u, int v) {
                            if (topPoint && u == 1) u = 0;
                            if (topPoint && v == 1) v = 0;
                            if (bottomPoint && u == 3) u = 2;
                            if (bottomPoint && v == 3) v = 2;
                            if (at[u] < 0 || at[v] < 0 || at[u] == at[v]) return;
                            bandList[bandCount++] = at[u];
                            bandList[bandCount++] = at[v];
                        };
                        addEdge(0, 3);
                        if (!topPoint || !bottomPoint) addEdge(1, 2);
                        if (topEdge >= 0) addEdge(0, 1);
                        if (bottomEdge >= 0) addEdge(3, 2);
                    }
                }
            }

            for (int j = 1; !wireframe && !strips && !band && j + 1 < polygon->size; j++) {
                int tri[3] = { start, (start + j) % polygon->size, (start + j + 1) % polygon->size };
                float dist[3][3] = {};
                if (distances) {
                    bool outer[3] = { true, j + 2 == polygon->size, j == 1 }; // The edges opposite each vertex
                    for (int e = 0; e < 3; e++) {
                        // Write the edge's distance as a line along its major axis, with the vertex opposite on the
                        // positive side; it only needs one division
                        Vertex &a = vertex(tri[(e + 1) % 3]), &b = vertex(tri[(e + 2) % 3]), &o = vertex(tri[e]);
                        float dx = b.x - a.x, dy = b.y - a.y;
                        bool xMajor = fabsf(dx) > fabsf(dy);
                        if (!outer[e] || (!dx && !dy)) {
                            dist[0][e] = dist[1][e] = dist[2][e] = 1000.0f;
                            continue;
                        }
                        float k = xMajor ? (dy / dx) : (dx / dy);
                        float c0 = xMajor ? (k * a.x - a.y) : (k * a.y - a.x);
                        auto across = [&](float x, float y) { return xMajor ? (y - k * x + c0) : (x - k * y + c0); };
                        float side = across(o.x, o.y);
                        if (!side) {
                            dist[0][e] = dist[1][e] = dist[2][e] = 1000.0f;
                            continue;
                        }
                        float sign = (side > 0) ? 1.0f : -1.0f;
                        for (int c = 0; c < 3; c++) {
                            Vertex &v = vertex(tri[c]);
                            dist[c][e] = across(v.x + 0.5f - EDGE_BIAS, v.y + 0.5f - EDGE_BIAS) * sign;
                        }
                    }
                }
                for (int c = 0; c < 3; c++) {
                    // Claim the vertex's cache blocks first, so writing it doesn't read the old contents from memory
                    GpuVertex &out = vertices[count++];
                    claimBlock(&out);
                    claimBlock(&out.color);
                    claimBlock(&out.bounds);
                    copyVertex(out, converted[tri[c]]);
                    out.tex[2] = dist[c][0];
                    out.tex[3] = dist[c][1];
                    out.attrib[1] = dist[c][2];
                }
            }

            // Draw a polygon a row at a time, each row from where the software renderer's span starts to where it ends,
            // with the values it has at those ends; within a row they change linearly, so the GPU interpolates them
            // exactly. Texture coordinates are brought just past where the DS's rounding down would put them, so the
            // shader's rounding gives the same texels. Their edges aren't filled for cracks, which the DS's full spans
            // with anti-aliasing or edge marking don't leave anyway
            // With anti-aliasing like the DS, the edge pixels at each end of a row get the DS's coverage, which changes
            // linearly across them; it goes in the first edge distance, as the coverage minus half a pixel
            if (strips) {
                int top = 192 * scale3D, bottom = 0;
                for (int k = 0; k < polygon->size; k++) {
                    top = std::min<int>(top, vertex(k).y);
                    bottom = std::max<int>(bottom, vertex(k).y);
                }
                if (top == bottom) bottom++;
                top = std::max(top, 0);
                bottom = std::min(bottom, 192 * scale3D);
                bool blended = translucent && (disp3DCnt & BIT(3));
                float w = (vertex(0).w > 0) ? float(vertex(0).w) : 1.0f;
                int32_t wInt = (vertex(0).w > 0) ? vertex(0).w : 1;

                // The DS's spans and the GPU's triangles round slanted edges differently, so where a polygon drawn a row
                // at a time meets one drawn as triangles, a pixel on their edge could be left to neither. Translucent
                // polygons have no crack filling to cover that, so it showed as dark dots in the halo around Pokemon
                // Black 2's medals. Their rows are widened to also take the pixels the GPU would give the polygon's
                // triangles, which leave no gaps; the edges' slopes for that are worked out once
                float slope[10];
                for (int k = 0; blended && k < polygon->size; k++) {
                    Vertex &a = vertex(k), &b = vertex((k + 1 < polygon->size) ? k + 1 : 0);
                    slope[k] = (a.y != b.y) ? float(b.x - a.x) / (b.y - a.y) : 0.0f;
                }

                for (int line = top; line < bottom; line++) {
                    Span span;
                    HB_TICK_TIMER(hbSpan);
                    renderer->getSpan(line, i, span);
                    HB_ADD_TICKS(HB_GPU_SPAN_US, hbSpan);
                    int x1 = span.x1, x2 = span.x2, x3 = span.x3, x4 = span.x4;
                    int left = blended ? x1 : span.x1e, right = std::min<int>(blended ? x4 : span.x4e, 256 * scale3D);
                    bool widened = false;
                    if (blended) {
                        // Find the pixels whose sample points, a little right of and below their corners, are inside
                        const float at = EDGE_BIAS - SNAP_SHIFT;
                        float first = 1e9f, last = -1e9f;
                        for (int k = 0; k < polygon->size; k++) {
                            Vertex &a = vertex(k), &b = vertex((k + 1 < polygon->size) ? k + 1 : 0);
                            if ((a.y <= line) == (b.y <= line)) continue;
                            float x = a.x + slope[k] * (line + at - a.y);
                            first = std::min(first, x);
                            last = std::max(last, x);
                        }
                        auto roundUp = [](float x) { int i = int(x); return i + (float(i) < x); };
                        if (first <= last) {
                            int from = std::max(roundUp(first - at), 0);
                            int to = std::min(roundUp(last - at), 256 * scale3D);
                            if (from < to && (from < left || to > right)) {
                                left = std::min(left, from);
                                right = std::max(right, to);
                                widened = true;
                            }
                        }
                    }
                    if (right <= left) continue;

                    // Get the values at a point along the row, as the DS works them out before rounding down
                    auto value = [&](const uint32_t (&ends)[2], float x) {
                        float a = int32_t(ends[0]), b = int32_t(ends[1]);
                        return (x4 > x1) ? (a + (b - a) * (x - x1) / (x4 - x1)) : a;
                    };
                    float margin = 1.0f / 512 - 1.0f / (32 * std::max(x4 - x1, 1));

                    // Pixels outside the DS's span repeat the texels at its ends, instead of reading past them
                    float rowBounds[4];
                    memcpy(rowBounds, bounds, sizeof(rowBounds));
                    for (int c = 0; widened && c < 2; c++) {
                        const uint32_t (&ends)[2] = c ? span.te : span.se;
                        float a = floorf(value(ends, x1) / 16), b = floorf(value(ends, std::max(x4 - 1, x1)) / 16);
                        rowBounds[c] = std::max(bounds[c], std::min(std::min(a, b), bounds[c + 2]));
                        rowBounds[c + 2] = std::min(bounds[c + 2], std::max(std::max(a, b), bounds[c]));
                    }

                    // Add a quad over part of the row, with the edge coverage changing linearly between 2 points, or
                    // full coverage without them
                    auto addQuad = [&](int from, int to, float ca, float va, float cb, float vb) {
                        if (to <= from) return;
                        auto edge = [&](float x) {
                            if (!distances) return 1000.0f;
                            float cover = (cb > ca) ? (va + (vb - va) * (x - ca) / (cb - ca)) : va;
                            return cover / 63 - 0.5f;
                        };

                        // A row record only needs where the quad is and its edge coverage at each end, claiming its
                        // cache blocks before writing it
                        if (draw.rows) {
                            RowRecord &out = rowRecords[rowCount++];
                            claimBlock(&out.z);
                            claimBlock(&out.bs);
                            claimBlock(&out.place);
                            claimBlock(&out.misc);
                            memcpy(out.z, span.ze, sizeof(uint32_t) * 14); // ze, we, re, ge, be, se and te, in order
                            // Colors as twice the 9-bit value less 1, which the shader's 1/1020 makes colorLevel9's
                            for (int c = 0; c < 4; c++) out.rg[c] = out.rg[c] * 2 - 1;
                            out.bs[0] = out.bs[0] * 2 - 1;
                            out.bs[1] = out.bs[1] * 2 - 1;
                            out.tx[2] = x1;
                            out.tx[3] = x4;
                            out.place[0] = from;
                            out.place[1] = to;
                            out.place[2] = line;
                            out.place[3] = wInt;
                            memcpy(out.bounds, rowBounds, sizeof(out.bounds));
                            out.misc[0] = converted[0].color[3];
                            out.misc[1] = converted[0].attrib[0];
                            out.misc[2] = edge(from - EDGE_BIAS);
                            out.misc[3] = edge(to - EDGE_BIAS);
                            return;
                        }

                        // Add it as a quad, going around it from the top left, claiming the vertices' cache blocks before
                        // writing them
                        GpuVertex *out = &vertices[count];
                        for (int c = 0; c < 4; c++) {
                            claimBlock(&out[c]);
                            claimBlock(&out[c].color);
                            claimBlock(&out[c].bounds);
                        }
                        count += 4;

                        // Make the corners at each end: a bottom corner only differs from the top one in its Y, so each
                        // end's values are worked out once, and the top corner is copied down with its Y placed again
                        for (int end = 0; end < 2; end++) {
                            float x = end ? to : from;
                            float at = x - EDGE_BIAS; // Where the DS samples for the GPU pixel centers
                            float z = value(span.ze, at);
                            GpuVertex &upper = out[end ? 3 : 0], &lower = out[end ? 2 : 1];
                            copyVertex(upper, converted[0]);
                            memcpy(upper.bounds, rowBounds, sizeof(rowBounds));
                            place(upper, x, float(line), z, w);
                            upper.tex[0] = value(span.se, at) / 16 - margin;
                            upper.tex[1] = value(span.te, at) / 16 - margin;
                            upper.tex[2] = edge(at);
                            upper.tex[3] = upper.attrib[1] = 1000.0f;
                            upper.color[0] = colorLevel9(value(span.re, at));
                            upper.color[1] = colorLevel9(value(span.ge, at));
                            upper.color[2] = colorLevel9(value(span.be, at));
                            copyVertex(lower, upper);
                            place(lower, x, float(line + 1), z, w);
                        }
                    };

                    // The DS flags both ends of a row and the entire first and last rows as edges,
                    // even where coverage is full.
                    if (!distances) {
                        addQuad(left, right, 0, 0, 0, 0);
                        continue;
                    }
                    // Fully covered edge pixels can join the middle when their flags agree.
                    int middle = std::max(left, std::min(x2 + 1, right)), end = std::max(middle, std::min(x3, right));
                    bool leftFull = (span.x1a == 0x3F && span.x2a == 0x3F), rightFull = (span.x3a == 0x3F && span.x4a == 0x3F);
                    if (mixedEdges && !span.horizontal) leftFull = rightFull = false;
                    int from = leftFull ? left : middle, to = rightFull ? right : end;
                    if (!leftFull) addQuad(left, middle, x1, span.x1a, x2, span.x2a);
                    addQuad(from, to, 0, span.horizontal ? 63 : 1000 * 63, 0, 0);
                    if (!rightFull) addQuad(end, right, x3, span.x3a, x4, span.x4a);
                }
            }

            HB_ADD_TICKS(HB_GPU_FAN_US, hbFan);

            // List the polygon's edges, using the fan's vertices: the first triangle has the first 3 polygon vertices,
            // and the last vertex of each later one is the next polygon vertex
            uint16_t *fanList = (!fillCracks || wireframe || strips || band) ? nullptr : draw.solid ? edgeIndices :
                (gpuEdges && draw.split) ? ownEdgeIndices : nullptr;
            uint32_t &fanCount = (fanList == edgeIndices) ? edgeCount : ownEdgeCount;
            if (fanList && fanCount + polygon->size * 2 <= MAX_EDGE_INDICES) {
                auto fanVertex = [&](int k) { return draw.first + ((k < 2) ? k : ((k - 2) * 3 + 2)); };
                for (int k = 0; k < polygon->size; k++) {
                    fanList[fanCount++] = fanVertex(k);
                    fanList[fanCount++] = fanVertex((k + 1) % polygon->size);
                }
            }
            else if (fanList) edgesFull = true;

            // Merge the triangles into the last draw if the state is the same; a polygon that added none, like one
            // drawn a row at a time whose rows were all empty, adds no draw, unless it starts a group of shadow masks,
            // which still clears the marks
            draw.count = (draw.rows ? rowCount : count) - draw.first;
            if (!draw.count && !draw.clearMask) continue;
            GpuDraw *last = draws.empty() ? nullptr : &draws.back();
            if (last && last->shader == draw.shader && last->texture == draw.texture && last->sampler == draw.sampler &&
                    last->translucent == draw.translucent && last->depthEqual == draw.depthEqual &&
                    last->depthWrite == draw.depthWrite && last->stencil == draw.stencil && last->split == draw.split &&
                    last->shadow == draw.shadow && !draw.clearMask && last->lines == draw.lines &&
                    last->quads == draw.quads && last->rows == draw.rows && last->noFog == draw.noFog &&
                    last->band == draw.band &&
                    last->first + last->count == draw.first && draws.size() > sentDraws)
                last->count += draw.count;
            else
                draws.push_back(draw);
            if (chunked && count - sentVertices + (rowCount - sentRows) * 4 >= (started ? CHUNK_VERTICES : firstChunk)) {
                HB_TICK_TIMER(hbSend);
                sendChunk();
                HB_ADD_TICKS(HB_GPU_SEND_US, hbSend);
            }
        }
    }
    HB_TIMER(hbPostLoop);

    // Every texture and the rear-plane bitmap have been read, so the emulator can change texture mappings again
    renderer->hardwareReadsDone();

    // Wait for the GPU, but show an error screen if it stops responding, which would otherwise freeze silently
    auto waitForGpu = [&](OSTime submitted) {
        OSTime start = OSGetSystemTime();
        while (GX2GetRetiredTimeStamp() < submitted) {
            if (OSTicksToMilliseconds(OSGetSystemTime() - start) > 2000) {
                GPU_STAGE(8);
#ifdef HEARTBEAT
                // Heartbeat builds keep waiting instead of stopping the system, so the log shows the GPU stuck
                OSSleepTicks(OSMillisecondsToTicks(10));
                continue;
#endif
                // Display the timeout without depending on C runtime locks or working file access
                char message[256];
                __os_snprintf(message, sizeof(message), "The GPU stopped responding to the GPU 3D renderer\n"
                    "Frame %u: %u draws, %u vertices, 3D display control %04X, anti-aliasing setting %d",
                    frameCount, (uint32_t)draws.size(), count, disp3DCnt, Settings::gpuAntiAlias);
                // Write it to the hang report first, with the frame's draws, since the error screen might not show
                // with the GPU stuck
                if (FILE *file = openHangReport(message)) {
                    fprintf(file, "multisample %d, edges %d, fog %d, DS anti-aliasing %d, attributes %d, compact %d, "
                        "high-res %d, overlapped %d, alpha cutoff %f\n", msaa, gpuEdges, fog, dsAntiAlias, writeAttribs,
                        compact, scale3D, chunked, alphaMin);
                    for (GpuDraw &draw : draws)
                        fprintf(file, "shader %d texture %ux%u sampler %d translucent %d depthEqual %d depthWrite %d solid %d "
                            "stencil %02X shadow %d clearMask %d split %d rows %d first %u count %u\n", draw.shader,
                            draw.texture ? draw.texture->surface.width : 0, draw.texture ? draw.texture->surface.height : 0,
                            draw.sampler, draw.translucent, draw.depthEqual, draw.depthWrite, draw.solid, draw.stencil,
                            draw.shadow, draw.clearMask, draw.split, draw.rows, draw.first, draw.count);
                    fclose(file);
                }
                OSFatal(message);
            }
            OSSleepTicks(OSMicrosecondsToTicks(100));
        }
#ifdef SLOW_GPU_REPORT
        // Report frames the GPU took over 250 ms to finish, with each draw's vertex range, to find what stalls it
        uint32_t waited = OSTicksToMilliseconds(OSGetSystemTime() - start);
        static int reports = 0;
        if (waited > 250 && reports < 8) {
            reports++;
            char message[256];
            __os_snprintf(message, sizeof(message), "Slow GPU frame %u: waited %u ms, %u draws, %u vertices, "
                "3D display control %04X", frameCount, waited, (uint32_t)draws.size(), count, disp3DCnt);
            if (FILE *file = openHangReport(message)) {
                fprintf(file, "multisample %d, edges %d, fog %d, DS anti-aliasing %d, high-res %d, overlapped %d, "
                    "textures updated %u, cached %u\n", msaa, gpuEdges, fog, dsAntiAlias, scale3D, chunked,
                    (uint32_t)updated.size(), (uint32_t)textures.size());
                for (GpuDraw &draw : draws) {
                    float lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f };
                    uint32_t bad = 0;
                    for (uint32_t v = draw.first; v < draw.first + draw.count && v < MAX_VERTICES; v++) {
                        float *pos = vertices[v].pos;
                        float p[3] = { pos[0] / pos[3], pos[1] / pos[3], pos[3] };
                        for (int c = 0; c < 3; c++) {
                            if (!std::isfinite(p[c]) || fabsf(p[c]) > 1e6f) bad++;
                            lo[c] = std::min(lo[c], p[c]);
                            hi[c] = std::max(hi[c], p[c]);
                        }
                    }
                    fprintf(file, "shader %d texture %ux%u %p sampler %d prim %d translucent %d shadow %d split %d "
                        "first %u count %u | x %g..%g y %g..%g w %g..%g bad %u\n", draw.shader,
                        draw.texture ? draw.texture->surface.width : 0, draw.texture ? draw.texture->surface.height : 0,
                        draw.texture ? draw.texture->surface.image : nullptr, draw.sampler, (int)draw.primitive(),
                        draw.translucent, draw.shadow, draw.split, draw.first, draw.count,
                        lo[0], hi[0], lo[1], hi[1], lo[2], hi[2], bad);
                }
                fclose(file);
            }
        }
#endif
    };

    bool packed = false; // Whether the finished frame has been packed as the 2D engine's 3D pixels yet
    // Pack straight into the UI's pooled frame when its layout matches GX2. Keep the
    // permanent allocation intact for native rendering and incompatible pitches.
    GX2ColorBuffer output = view.packedBuffer;
    GX2Texture outputTexture = view.packedTexture;
    if (!tiled && target && output.surface.pitch == unsigned(width) &&
            output.surface.imageSize == width * height * sizeof(uint32_t) &&
            !((uintptr_t)target & (output.surface.alignment - 1))) {
        // The pool hands out clean slots, even after a software frame.
        output.surface.image = outputTexture.surface.image = target;
    }
    constexpr int bands = 3, rowsPerBand = 192 / bands;
    OSTime bandStamp[bands - 1] = {};
    bool native = false; // Whether the high-res frame was copied down to the DS's resolution
    {
        // Draw the frame while holding GX2, setting this context's state up again after clearing
        HB_ADD_US(HB_GPU_POSTLOOP_US, hbPostLoop);
        HB_ADD_US(HB_GPU_BUILD_US, hbBuild);
        GPU_STAGE(3);
        HB_TIMER(hbLock);
        guard.lock();
        HB_ADD_US(HB_GPU_LOCK_US, hbLock);
        GPU_STAGE(4);

        // Make what the CPU wrote visible to the GPU and draw the polygons, or the rest of them if some were sent
        if (!started) {
            startFrame();
            showBuilt();
            for (int pass = msaa ? 0 : 1; pass < 2; pass++) {
                if (pass == 1 && msaa && !writeAttribs) break;
                setupPass(pass);
                HB_LAP(HB_GPU_PASS_CLEAR_US);
                size_t end = draws.size();
                if (msaa && tiled && pass == 1) {
                    // The single-sample pass starts with fresh stencil. Once the last
                    // depth or attribute writer has run, stencil changes alone are unused.
                    masksFirst = masksEnd = 0;
                    lastShadowId = -1;
                    marksLost = false;
                    while (end && !draws[end - 1].depthWrite && !draws[end - 1].split) --end;

                    // If only solid modulated triangles remain, no draw reads stencil IDs.
                    // Edge marking starts with bit 7 clear. Keep texture alpha for cutouts.
                    solidMSAttribs = !mixedEdges && !bitmap && end &&
                        std::all_of(draws.begin(), draws.begin() + end, [](const GpuDraw &d) {
                            return d.shader == 1 && d.solid && d.depthWrite && !d.translucent && !d.shadow &&
                                !d.depthEqual && !d.split && !d.rows && !d.quads && !d.lines;
                        });
                }
                submitRange(0, end);
                solidMSAttribs = false;

                // Resolve directly into the pooled tiled surface when available.
                if (pass == 0) {
                    if (tiled)
                        GX2ResolveAAColorBuffer(&view.msaaColor, &frameColor.surface, 0, 0);
                    else {
                        GX2ResolveAAColorBuffer(&view.msaaColor, &view.resolved, 0, 0);
                        GX2CopySurface(&view.resolved, 0, 0, &frameColor.surface, 0, 0);
                    }
                    GX2SetContextState(state);
                    HB_LAP(HB_GPU_PASS_MSAA_US);
                }
            }
        }
        else {
            GX2SetContextState(state);
            sendBuilt();
        }
        HB_ADD(HB_GPU_DRAWS, draws.size());
        HB_ADD(HB_GPU_VERTICES, count);
#if defined(HEARTBEAT) && defined(GPU_TIMELINE)
        Heartbeat::values[HB_GPU_MAIN_SUBMIT_US] += hbMainSubmitted;
        Heartbeat::values[HB_GPU_MAIN_DONE_US] += hbUs();
        if (msaa) HB_INC(HB_GPU_MSAA_FRAMES);
        if (height > 192) HB_INC(HB_GPU_HIRES_FRAMES);
#endif

        if (edgeCount) {
            // Mark the pixels along solid polygons' edges in the stencil's top bit, after clearing what shadows left
            // Lines are wider than a pixel so they surely reach cracks, which the fill below still checks for
            GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, edgeIndices, edgeCount * sizeof(uint16_t));
            WHBGfxShaderGroup &mark = markGroup;
            GX2SetFetchShader(&mark.fetchShader);
            GX2SetVertexShader(mark.vertexShader);
            GX2SetPixelShader(mark.pixelShader);
            GX2SetDepthStencilControl(TRUE, FALSE, GX2_COMPARE_FUNC_ALWAYS, TRUE, FALSE,
                GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_REPLACE, GX2_STENCIL_FUNCTION_KEEP,
                GX2_STENCIL_FUNCTION_KEEP, GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_KEEP,
                GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP);
            GX2SetStencilMask(0x80, 0x80, 0, 0x80, 0x80, 0);
            GX2SetAlphaTest(FALSE, GX2_COMPARE_FUNC_ALWAYS, 0.0f);
            GX2SetTargetChannelMasks(NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS,
                NO_CHANNELS, NO_CHANNELS);
            // When tracking untouched pixels the top two bits are 10 on clear,
            // 00 on solid and 01 on translucent pixels. Once the last polygon has
            // drawn, 11 uniquely marks an edge without a full-screen reset.
            uint8_t markMask = depthOnly ? 0xC0 : 0x80;
            if (!depthOnly && marksDirty && !eraseMasks())
                GX2DrawEx(GX2_PRIMITIVE_MODE_TRIANGLES, 6, QUAD, 1);
            GX2SetStencilMask(markMask, markMask, markMask, markMask, markMask, markMask);
            // Only edges in front of what was drawn mark pixels: a crack shows what's behind the polygons around it,
            // while a pixel drawn by a polygon whose own edge passes there, like the background through a hole in a
            // texture, isn't one. Edges are moved a little farther than they are, by less than the fill below needs a
            // gap to be, so an edge over its own polygon fails: Z by 1/1024 of its range, and W-buffer depths, which are
            // the nearest W over W, by 1/16 of themselves. The viewport maps depths like OpenGL, the 0 to 1 range to
            // the middle of its near and far plus or minus half their difference, so the usual 0 and 1 store depth / 2
            // + 1/2, and these ranges add to that
            GX2SetDepthStencilControl(TRUE, FALSE, wBuffer ? GX2_COMPARE_FUNC_GREATER : GX2_COMPARE_FUNC_LESS, TRUE,
                FALSE, GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_REPLACE, GX2_STENCIL_FUNCTION_KEEP,
                GX2_STENCIL_FUNCTION_KEEP, GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_KEEP,
                GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP);
            if (wBuffer)
                GX2SetViewport(0, 0, width, height, 1.0f / 32, 1.0f - 1.0f / 32);
            else
                GX2SetViewport(0, 0, width, height, 1.0f / 2048, 1.0f + 1.0f / 2048);
            GX2SetLineWidth(2.0f);
            GX2DrawIndexedEx(GX2_PRIMITIVE_MODE_LINES, edgeCount, GX2_INDEX_TYPE_U16, edgeIndices, 0, 1);
            GX2SetViewport(0, 0, width, height, 0, 1);
            HB_LAP(HB_GPU_PASS_MARK_US);

            // Fill the marked pixels that are cracks from a neighbor, in both the colors and the attributes, so edge
            // marking and anti-aliasing don't treat them as edges; only cracks are written, which nothing else reads
            GX2Invalidate((GX2InvalidateMode)(GX2_INVALIDATE_MODE_COLOR_BUFFER | GX2_INVALIDATE_MODE_TEXTURE),
                frameColor.surface.image, frameColor.surface.imageSize);
            GX2Surface &attributes = depthOnly ? view.crackDepth.surface : attribTarget1.surface;
            GX2Invalidate((GX2InvalidateMode)(GX2_INVALIDATE_MODE_COLOR_BUFFER | GX2_INVALIDATE_MODE_TEXTURE),
                attributes.image, attributes.imageSize);
            WHBGfxShaderGroup &group = groups[10];
            GX2SetFetchShader(&group.fetchShader);
            GX2SetVertexShader(group.vertexShader);
            GX2SetPixelShader(depthOnly ? depthFill.pixelShader : group.pixelShader);
            GX2SetPixelTexture(depthOnly ? &view.crackDepthTexture : &attribRead, 0);
            GX2SetPixelSampler(&samplers[0], 0);
            GX2SetPixelTexture(&colorRead, 1);
            GX2SetPixelSampler(&samplers[0], 1);
            // How much farther than both neighbors up and down makes a pixel a gap: W by a ratio, which adds to its log,
            // and Z by an amount; a W ratio of 1/16 more, like the edges' margin above, since what shows through a gap at
            // the far end of Spirit Tracks' opening tunnel is only about 1/7 farther
            float scale[] = { depthOnly ? 0.99f : compact ? 256.0f : 1.0f, (wBuffer && !compact) ? 1.0625f : 1.0f,
                !wBuffer ? (compact ? float(0x10000) / 0x1000000 : 0x10000) : (compact ? log2f(1.0625f) / 32 : 0.0f), 0 };
            GX2SetPixelUniformReg(0, 4, scale);
            GX2SetDepthStencilControl(FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS, TRUE, FALSE,
                GX2_COMPARE_FUNC_EQUAL, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP,
                GX2_STENCIL_FUNCTION_KEEP, GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_KEEP,
                GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP);
            GX2SetStencilMask(markMask, 0, markMask, markMask, 0, markMask);
            GX2SetColorControl(GX2_LOGIC_OP_COPY, 0x00, FALSE, TRUE);
            GX2SetTargetChannelMasks(GX2_CHANNEL_MASK_RGBA, depthOnly ? NO_CHANNELS : GX2_CHANNEL_MASK_RGBA,
                NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS);
            GX2DrawEx(GX2_PRIMITIVE_MODE_TRIANGLES, 6, QUAD, 1);
            HB_LAP(HB_GPU_PASS_FILL_US);
        }

        // Stencil limits the expensive neighbor samples to candidate outlines. With translucent
        // polygons the final depth can hide a valid outline under e.g. steam in Solatorobo (#65).
        // Let the solid pixel's own edge distance decide in that case, even if another line overlaps.
        GX2CompareFunction outlineTest = translucentDepth ? GX2_COMPARE_FUNC_ALWAYS :
            (wBuffer ? GX2_COMPARE_FUNC_GEQUAL : GX2_COMPARE_FUNC_LEQUAL);
        bool ownEdges = gpuEdges && fillCracks && !edgesFull;
        if (ownEdges) {
            clearAllMarks();
            WHBGfxShaderGroup &mark = markGroup;
            GX2SetFetchShader(&mark.fetchShader);
            GX2SetVertexShader(mark.vertexShader);
            GX2SetPixelShader(mark.pixelShader);
            GX2SetDepthStencilControl(TRUE, FALSE, outlineTest, TRUE,
                FALSE, GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_REPLACE, GX2_STENCIL_FUNCTION_KEEP,
                GX2_STENCIL_FUNCTION_KEEP, GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_KEEP,
                GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP);
            GX2SetStencilMask(0x80, 0x80, 0x80, 0x80, 0x80, 0x80);
            GX2SetAlphaTest(FALSE, GX2_COMPARE_FUNC_ALWAYS, 0.0f);
            GX2SetTargetChannelMasks(NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS,
                NO_CHANNELS, NO_CHANNELS);
            // Nearer by more than the cracks' margin is farther: W-buffer depths by 1/8 of themselves and Z by 1/256 of
            // its range, so steep polygons' edges still pass over the pixels next to them
            if (wBuffer)
                GX2SetViewport(0, 0, width, height, -1.0f / 16, 1.0f + 1.0f / 16);
            else
                GX2SetViewport(0, 0, width, height, -1.0f / 512, 1.0f - 1.0f / 512);
            GX2SetLineWidth(2.0f);
            if (edgeCount)
                GX2DrawIndexedEx(GX2_PRIMITIVE_MODE_LINES, edgeCount, GX2_INDEX_TYPE_U16, edgeIndices, 0, 1);
            if (ownEdgeCount) {
                GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, ownEdgeIndices, ownEdgeCount * sizeof(uint16_t));
                GX2DrawIndexedEx(GX2_PRIMITIVE_MODE_LINES, ownEdgeCount, GX2_INDEX_TYPE_U16, ownEdgeIndices, 0, 1);
            }
            GX2SetViewport(0, 0, width, height, 0, 1);

            // Polygons without a listed outline are marked whole as candidates
            GX2SetAlphaTest(TRUE, GX2_COMPARE_FUNC_GREATER, alphaMin);
            for (GpuDraw &draw : draws) {
                if (!(draw.solid || draw.split) || !(draw.rows || draw.quads || draw.lines) || draw.shadow) continue;
                bindDraw(draw);
                drawDraw(draw);
            }
            HB_LAP(HB_GPU_PASS_OUTLINE_US);
        }

        auto finishRows = [&](int first, int end) {
            if (streamRows) {
                // AA reads one row beyond its bottom edge. Mark that row now
                // and skip it next time, so each edge color is blended once.
                int top = first * scale3D + (first != 0);
                int bottom = end * scale3D + (end != 192);
                GX2SetColorBuffer(&frameColor, GX2_RENDER_TARGET_0);
                GX2SetViewport(0, 0, width, height, 0, 1);
                GX2SetScissor(0, top, width, bottom - top);
            }
            if (gpuEdges) {
                // Mark edges with a pass over the screen, once the attributes are written out where it can read them
                // Marked pixels get the edge color blended in, and other pixels are dropped
                if (first == 0)
                    GX2Invalidate((GX2InvalidateMode)(GX2_INVALIDATE_MODE_COLOR_BUFFER | GX2_INVALIDATE_MODE_TEXTURE),
                        view.attribBuffer.surface.image, view.attribBuffer.surface.imageSize);
                WHBGfxShaderGroup &group = groups[4];
                GX2SetFetchShader(&group.fetchShader);
                GX2SetVertexShader(group.vertexShader);
                GX2SetPixelShader(group.pixelShader);
                GX2SetPixelTexture(&attribFull, 0);
                GX2SetPixelSampler(&samplers[0], 0);
                GX2SetPixelTexture(&edgeTexture, 1);
                GX2SetPixelSampler(&samplers[0], 1);

                // A neighbor has to be further by a margin, since the GPU's depths for surfaces that touch can differ
                // slightly where the DS's are equal; W values are relative, while Z values crowd near the far end, so
                // those get a small fixed margin like the DS's depth test for equal values
                float margin[] = { wBuffer ? (1.0f + 1.0f / 256) : 1.0f, wBuffer ? 0.0f : 0x200, 0, 0 };
                GX2SetPixelUniformReg(0, 4, margin);
                // Only pixels on polygons' outlines, marked above, can be edges
                GX2SetDepthStencilControl(FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS, ownEdges, FALSE, GX2_COMPARE_FUNC_EQUAL,
                    GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP, GX2_COMPARE_FUNC_ALWAYS,
                    GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP);
                GX2SetStencilMask(0x80, 0, 0x80, 0x80, 0, 0x80);
                GX2SetAlphaTest(FALSE, GX2_COMPARE_FUNC_ALWAYS, 0.0f);
                GX2SetColorControl(GX2_LOGIC_OP_COPY, 0x01, FALSE, TRUE);
                // Marked pixels get a mark in place of their coverage too, for anti-aliasing to blend them halfway with
                // what's behind, and to not take them as what's behind others, which left dark dots next to them.
                // This pass reads those as it writes them, but only the ID, flags and depth, which stay the same
                GX2SetColorBuffer(&attribTarget1, GX2_RENDER_TARGET_1);
                GX2SetTargetChannelMasks(GX2_CHANNEL_MASK_RGBA, dsAntiAlias ? GX2_CHANNEL_MASK_R : NO_CHANNELS,
                    NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS);
                GX2DrawEx(GX2_PRIMITIVE_MODE_TRIANGLES, 6, QUAD, 1);
                HB_LAP(HB_GPU_PASS_EDGE_US);
            }

            // The DS keeps the fog flag of a pixel only while translucent polygons drawn over it have fog too, but the
            // attributes only have the solid polygon's flag; translucent polygons without fog are drawn again to mark their
            // pixels in the stencil's top bit, which the fog pass skips. They're tested against the final depths, which
            // differs from the DS only if a closer translucent polygon that writes depth was drawn over them later
            bool noFogMarks = fog && std::any_of(draws.begin(), draws.end(), [](const GpuDraw &d) { return d.noFog; });
            if (noFogMarks) {
                WHBGfxShaderGroup &mark = groups[0];
                GX2SetFetchShader(&mark.fetchShader);
                GX2SetVertexShader(mark.vertexShader);
                GX2SetPixelShader(mark.pixelShader);
                GX2SetDepthStencilControl(TRUE, FALSE, GX2_COMPARE_FUNC_ALWAYS, TRUE, FALSE,
                    GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_REPLACE, GX2_STENCIL_FUNCTION_KEEP,
                    GX2_STENCIL_FUNCTION_KEEP, GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_KEEP,
                    GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP);
                GX2SetStencilMask(0x80, 0x80, 0, 0x80, 0x80, 0);
                GX2SetAlphaTest(FALSE, GX2_COMPARE_FUNC_ALWAYS, 0.0f);
                GX2SetTargetChannelMasks(NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS,
                    NO_CHANNELS, NO_CHANNELS);
                GX2DrawEx(GX2_PRIMITIVE_MODE_TRIANGLES, 6, QUAD, 1);

                // Pixels the polygons left out for their alpha are left out again by the alpha test, and ones that wrote
                // their depth pass with it equal
                GX2SetDepthStencilControl(TRUE, FALSE, wBuffer ? GX2_COMPARE_FUNC_GEQUAL : GX2_COMPARE_FUNC_LEQUAL, TRUE,
                    FALSE, GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_REPLACE, GX2_STENCIL_FUNCTION_KEEP,
                    GX2_STENCIL_FUNCTION_KEEP, GX2_COMPARE_FUNC_ALWAYS, GX2_STENCIL_FUNCTION_KEEP,
                    GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP);
                GX2SetStencilMask(0x80, 0x80, 0x80, 0x80, 0x80, 0x80);
                GX2SetAlphaTest(TRUE, GX2_COMPARE_FUNC_GREATER, alphaMin);
                for (GpuDraw &draw : draws) {
                    if (!draw.noFog) continue;
                    bindDraw(draw);
                    drawDraw(draw);
                }
                HB_LAP(HB_GPU_PASS_FOG_US);
            }

            if (fog) {
                // Mix in the fog color by each pixel's density, given in every channel of the output, while the blend
                // factor holds the fog color; it only changes the alpha if set to
                if (!gpuEdges)
                    GX2Invalidate((GX2InvalidateMode)(GX2_INVALIDATE_MODE_COLOR_BUFFER | GX2_INVALIDATE_MODE_TEXTURE),
                        attribTarget1.surface.image, attribTarget1.surface.imageSize);
                WHBGfxShaderGroup &group = groups[5];
                GX2SetFetchShader(&group.fetchShader);
                GX2SetVertexShader(group.vertexShader);
                GX2SetPixelShader(group.pixelShader);
                GX2SetPixelTexture(&attribRead, 0);
                GX2SetPixelSampler(&samplers[0], 0);
                GX2SetPixelTexture(&fogTexture, 1);
                GX2SetPixelSampler(&samplers[0], 1);
                // Undo the attributes' encoding: the scale of the ID and flags to give a quarter of them, and how to get the
                // depth over 0x200
                float decode[] = { compact ? (wBuffer ? 0.0f : 0x1000000 / 0x200) : 1.0f / 0x200, (compact && wBuffer) ? 1.0f : 0.0f,
                    32.0f, compact ? 64.0f : 0.25f };
                GX2SetPixelUniformReg(0, 4, decode);
                uint32_t fogColor = renderer->getFogColor();
                GX2SetBlendConstantColor(((fogColor >> 0) & 0x1F) / 31.0f, ((fogColor >> 5) & 0x1F) / 31.0f,
                    ((fogColor >> 10) & 0x1F) / 31.0f, ((fogColor >> 16) & 0x1F) / 31.0f);
                GX2SetBlendControl(GX2_RENDER_TARGET_0, GX2_BLEND_MODE_BLEND_FACTOR, GX2_BLEND_MODE_INV_SRC_COLOR,
                    GX2_BLEND_COMBINE_MODE_ADD, TRUE, GX2_BLEND_MODE_BLEND_FACTOR, GX2_BLEND_MODE_INV_SRC_ALPHA,
                    GX2_BLEND_COMBINE_MODE_ADD);
                // Pixels marked as having lost their fog are skipped
                GX2SetDepthStencilControl(FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS, noFogMarks, FALSE, GX2_COMPARE_FUNC_EQUAL,
                    GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP, GX2_COMPARE_FUNC_ALWAYS,
                    GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP);
                GX2SetStencilMask(0x80, 0, 0, 0x80, 0, 0);
                GX2SetAlphaTest(FALSE, GX2_COMPARE_FUNC_ALWAYS, 0.0f);
                GX2SetColorControl(GX2_LOGIC_OP_COPY, 0x01, FALSE, TRUE);
                GX2SetTargetChannelMasks((disp3DCnt & BIT(6)) ? GX2_CHANNEL_MASK_A : GX2_CHANNEL_MASK_RGBA, NO_CHANNELS,
                    NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS);
                GX2DrawEx(GX2_PRIMITIVE_MODE_TRIANGLES, 6, QUAD, 1);
                HB_LAP(HB_GPU_PASS_FOG_US);
            }

            if (dsAntiAlias && !msaa) {
                // Blend partly covered pixels after edge marking and fog. Write to a separate
                // surface so every neighbor lookup still sees the original colors.
                GX2Invalidate((GX2InvalidateMode)(GX2_INVALIDATE_MODE_COLOR_BUFFER | GX2_INVALIDATE_MODE_TEXTURE),
                    frameColor.surface.image, frameColor.surface.imageSize);
                if (gpuEdges || !fog)
                    GX2Invalidate((GX2InvalidateMode)(GX2_INVALIDATE_MODE_COLOR_BUFFER | GX2_INVALIDATE_MODE_TEXTURE),
                        attribTarget1.surface.image, attribTarget1.surface.imageSize);
                packed = !tiled;
                if (tiled) {
                    output = view.colorBuffer;
                    output.surface.image = target;
                }
                GX2SetColorBuffer(&output, GX2_RENDER_TARGET_0);
                if (streamRows) GX2SetScissor(0, first * scale3D, width, (end - first) * scale3D);
                WHBGfxShaderGroup &group = groups[6];
                GX2SetFetchShader(&group.fetchShader);
                GX2SetVertexShader(group.vertexShader);
                GX2SetPixelShader(tiled ? tiledAA.pixelShader : group.pixelShader);
                GX2SetPixelTexture(&attribRead, 0);
                GX2SetPixelSampler(&samplers[0], 0);
                GX2SetPixelTexture(&colorRead, 1);
                GX2SetPixelSampler(&samplers[0], 1);
                // Encoded depths compare the same way with the margin encoded too, which adds to the log of W
                float margin[] = { wBuffer ? (1.0f + 1.0f / 256) : 1.0f, wBuffer ? 0.0f : 0x200, 0, 0, compact ? 256.0f : 1.0f, 0, 0, 0 };
                if (compact) {
                    margin[0] = 1.0f;
                    margin[1] = wBuffer ? (log2f(1.0f + 1.0f / 256) / 32) : (float(0x200) / 0x1000000);
                }
                GX2SetPixelUniformReg(0, 8, margin);
                GX2SetDepthStencilControl(FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS, FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS,
                    GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP, GX2_COMPARE_FUNC_ALWAYS,
                    GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP);
                GX2SetAlphaTest(FALSE, GX2_COMPARE_FUNC_ALWAYS, 0.0f);
                GX2SetColorControl(GX2_LOGIC_OP_COPY, 0x00, FALSE, TRUE);
                GX2SetTargetChannelMasks(GX2_CHANNEL_MASK_RGBA, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS,
                    NO_CHANNELS, NO_CHANNELS);
                GX2DrawEx(GX2_PRIMITIVE_MODE_TRIANGLES, 6, QUAD, 1);
                if (tiled) colorRead.surface.image = target;
                HB_LAP(HB_GPU_PASS_AA_US);
            }

            // Pack the finished colors as the 2D engine's 3D pixels, so the CPU only has to copy them
            if (!packed && !tiled) {
                GX2Invalidate((GX2InvalidateMode)(GX2_INVALIDATE_MODE_COLOR_BUFFER | GX2_INVALIDATE_MODE_TEXTURE),
                    frameColor.surface.image, frameColor.surface.imageSize);
                GX2SetColorBuffer(&output, GX2_RENDER_TARGET_0);
                WHBGfxShaderGroup &group = groups[8];
                GX2SetFetchShader(&group.fetchShader);
                GX2SetVertexShader(group.vertexShader);
                GX2SetPixelShader(group.pixelShader);
                GX2SetPixelTexture(&colorRead, 0);
                GX2SetPixelSampler(&samplers[0], 0);
                GX2SetDepthStencilControl(FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS, FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS,
                    GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP, GX2_COMPARE_FUNC_ALWAYS,
                    GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP);
                GX2SetAlphaTest(FALSE, GX2_COMPARE_FUNC_ALWAYS, 0.0f);
                GX2SetColorControl(GX2_LOGIC_OP_COPY, 0x00, FALSE, TRUE);
                GX2SetTargetChannelMasks(GX2_CHANNEL_MASK_RGBA, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS,
                    NO_CHANNELS, NO_CHANNELS);
                GX2DrawEx(GX2_PRIMITIVE_MODE_TRIANGLES, 6, QUAD, 1);
            }

            // Copy high-res frames down to the DS's resolution for the CPU, taking the top-left sample
            native = (height > 192 && frameNative.surface.pitch == 256);
            if (native) {
                GX2Texture &source = tiled ? colorRead : outputTexture;
                GX2Invalidate((GX2InvalidateMode)(GX2_INVALIDATE_MODE_COLOR_BUFFER | GX2_INVALIDATE_MODE_TEXTURE),
                    source.surface.image, source.surface.imageSize);
                GX2SetColorBuffer(&frameNative, GX2_RENDER_TARGET_0);
                // Both paths take the top-left sample. Only the copy shader already
                // subtracts 1/4 of a DS pixel. The pack shader takes unmodified UVs.
                float offset = (tiled ? 0.5f : 0.25f) - 0.5f / scale3D;
                GX2SetViewport(offset, offset, 256, 192, 0, 1);
                GX2SetScissor(0, first, 256, end - first);
                WHBGfxShaderGroup &group = groups[tiled ? 8 : 11];
                GX2SetFetchShader(&group.fetchShader);
                GX2SetVertexShader(group.vertexShader);
                GX2SetPixelShader(group.pixelShader);
                GX2SetPixelTexture(&source, 0);
                GX2SetPixelSampler(&samplers[0], 0);
                GX2SetDepthStencilControl(FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS, FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS,
                    GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP, GX2_COMPARE_FUNC_ALWAYS,
                    GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP, GX2_STENCIL_FUNCTION_KEEP);
                GX2SetAlphaTest(FALSE, GX2_COMPARE_FUNC_ALWAYS, 0.0f);
                GX2SetColorControl(GX2_LOGIC_OP_COPY, 0x00, FALSE, TRUE);
                GX2SetTargetChannelMasks(GX2_CHANNEL_MASK_RGBA, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS,
                    NO_CHANNELS, NO_CHANNELS);
                GX2DrawEx(GX2_PRIMITIVE_MODE_TRIANGLES, 6, QUAD, 1);
                GX2Invalidate(GX2_INVALIDATE_MODE_COLOR_BUFFER, frameNative.surface.image, frameNative.surface.imageSize);
            }
        };
        if (streamRows) {
            for (int i = 0; i < bands; ++i) {
                // Read the original colors for every band, including the
                // previous row, never the AA output from the previous band.
                colorRead.surface.image = frameColor.surface.image;
                finishRows(i * rowsPerBand, (i + 1) * rowsPerBand);
                if (i + 1 < bands) {
                    GX2Flush();
                    bandStamp[i] = GX2GetLastSubmittedTimeStamp();
                }
            }
        }
        else finishRows(0, 192);

        // Write out the packed frame, then let the UI submit while the GPU finishes this frame
        GPU_STAGE(6);
        // The native copy already made the output visible to texture sampling, including the UI.
        if (!native)
            GX2Invalidate((GX2InvalidateMode)(GX2_INVALIDATE_MODE_COLOR_BUFFER | GX2_INVALIDATE_MODE_TEXTURE),
                output.surface.image, output.surface.imageSize);
        GX2Flush();
        OSTime submitted = GX2GetLastSubmittedTimeStamp();

#if defined(HEARTBEAT) && defined(GPU_TIMELINE)
        Heartbeat::values[HB_GPU_SUBMIT_US] += hbUs();
        hbLap(HB_GPU_PASS_PACK_US);
#endif
        guard.unlock();
        GPU_STAGE(7);
        if (streamRows) {
            uint32_t *pixels = (uint32_t*)frameNative.surface.image;
            renderer->setHardwareBuffer(nullptr);
            renderer->setHardwareNative(pixels);
            for (int i = 0; i < bands - 1; ++i) {
                waitForGpu(bandStamp[i]);
                DCInvalidateRange(pixels + i * rowsPerBand * 256, rowsPerBand * 256 * sizeof(uint32_t));
                renderer->hardwareNativeRows((i + 1) * rowsPerBand);
            }
        }
        waitForGpu(submitted);
        HB_ADD_US(HB_GPU_DRAW_US, hbDraw);
#if !defined(HEARTBEAT) || !defined(GPU_TIMELINE)
        // The previous clear has retired even if this frame didn't use it. Only queue a new
        // one when the UI hasn't submitted since our draw and isn't building its own frame.
        // Flush separately so the emulator can use the completed frame immediately.
        preparedStamp = 0;
        if (preclear && guard.try_lock()) {
            if (GX2GetLastSubmittedTimeStamp() == submitted) {
                clearMS();
                prepared = clearValues;
                preparedStamp = GX2GetLastSubmittedTimeStamp();
            }
            guard.unlock();
        }
#endif
#ifdef FRAME_CAPTURE
        FrameCapture::render(renderer->captureId).endTime = OSGetSystemTime();
#endif
    }

#ifdef GPU_DUMP
    // Debug builds also draw dumped frames in software, before marking any scanline done so the frame can't change
    std::vector<uint32_t> software;
    if (frameCount % 15 == 0) {
        software.resize(width * height);
        renderer->softwareFrame(software.data());
    }
#endif

    // The scanlines are already packed in the renderer's format, so let the 2D engine read them where they are,
    // since copying them was slow with every read missing the cache; they're only drawn over by the next frame,
    // which starts after the 2D engine is done with this one
    GPU_STAGE(5);
    HB_TIMER(hbConvert);
    // The pooled target has no dirty CPU lines. Only the native copy is read by the CPU
    // on the direct path, except in builds that inspect the full output.
#if !defined(GPU_CRC) && !defined(GPU_DUMP) && !defined(FRAME_CAPTURE)
    if (!tiled && (!native || output.surface.image != target))
#endif
        DCInvalidateRange(output.surface.image, output.surface.imageSize);
    bool direct = (output.surface.pitch == unsigned(256 * std::max(2, scale3D)));
    if (streamRows) {
        // Earlier rows are already in use. Leave their cache lines alone.
        uint32_t *pixels = (uint32_t*)frameNative.surface.image;
        DCInvalidateRange(pixels + (192 - rowsPerBand) * 256, rowsPerBand * 256 * sizeof(uint32_t));
    }
    else {
        renderer->setHardwareBuffer(!tiled && direct ? (uint32_t*)output.surface.image : nullptr);
        if (native)
            DCInvalidateRange(frameNative.surface.image, frameNative.surface.imageSize);
        renderer->setHardwareNative(((tiled || direct) && native) ? (uint32_t*)frameNative.surface.image : nullptr);
    }
    if (!tiled && !direct) {
        for (int y = 0; y < height; y++)
            if (uint32_t *line = renderer->hardwareLine(y))
                memcpy(line, (uint32_t*)output.surface.image + y * output.surface.pitch, width * sizeof(uint32_t));
    }
    HB_ADD_US(HB_GPU_CONVERT_US, hbConvert);

#ifdef GPU_CRC
    // Check builds hash every finished frame, all of its packed pixels at whatever resolution, to compare the GPU's
    // output between builds frame by frame; the records are written out every 256 frames
    {
        uint32_t hash = 0x811C9DC5;
        for (int y = 0; y < height; y++) {
            const uint32_t *row = (uint32_t*)output.surface.image + y * output.surface.pitch;
            for (int x = 0; x < width; x++)
                hash = (hash ^ row[x]) * 0x01000193;
        }
        uint32_t record[] = { jobFrame, hash, uint32_t(polygonCount), disp3DCnt };
        crcs.insert(crcs.end(), record, record + 4);
        if (crcs.size() >= 256 * 4) {
            static bool started = false;
            std::lock_guard<FileLock> fileGuard(fileLock());
            if (FILE *file = fopen((Settings::basePath + "/gpucrc.bin").c_str(), started ? "ab" : "wb")) {
                fwrite(crcs.data(), 4, crcs.size(), file);
                fclose(file);
            }
            started = true;
            crcs.clear();
        }
    }
#endif

#ifdef GPU_DUMP
    // Debug builds save what the GPU was given and what it drew 4 times a second, cycling through 20 files
    // They also redraw the solid polygons untextured, colored by polygon index, to see which one won each pixel,
    // and save the textures as the GPU has them
    if (frameCount % 15 == 0) {
        std::vector<uint32_t> image((uint32_t*)view.colorBuffer.surface.image,
            (uint32_t*)view.colorBuffer.surface.image + view.colorBuffer.surface.pitch * height);
        std::vector<GpuVertex> original(vertices, vertices + count);
        for (size_t k = 0; k < dumpMap.size(); k += 2) {
            uint32_t end = (k + 2 < dumpMap.size()) ? dumpMap[k + 3] : count;
            for (uint32_t v = dumpMap[k + 1]; v < end; v++) {
                vertices[v].color[0] = (dumpMap[k] & 0xFF) / 255.0f;
                vertices[v].color[1] = (dumpMap[k] >> 8) / 255.0f;
                vertices[v].color[2] = 0.0f;
                vertices[v].color[3] = 1.0f;
            }
        }
        {
            std::lock_guard<std::mutex> guard(gx2Mutex);
            GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, vertices, count * sizeof(GpuVertex));
            GX2SetContextState(state);
            GX2ClearColor(&view.colorBuffer, 1.0f, 1.0f, 1.0f, 1.0f);
            GX2ClearDepthStencilEx(&view.depthBuffer, depthClear, 0, GX2_CLEAR_FLAGS_BOTH);
            GX2SetContextState(state);
            GX2SetColorBuffer(&view.colorBuffer, GX2_RENDER_TARGET_0);
            GX2SetDepthBuffer(&view.depthBuffer);
            GX2SetViewport(0, 0, width, height, 0, 1);
            GX2SetScissor(0, 0, width, height);
            GX2SetRasterizerClipControlHalfZ(TRUE, FALSE, TRUE);
            GX2SetCullOnlyControl(GX2_FRONT_FACE_CCW, FALSE, FALSE);
            GX2SetAlphaTest(FALSE, GX2_COMPARE_FUNC_GREATER, 0.0f);
            GX2SetColorControl(GX2_LOGIC_OP_COPY, 0x00, FALSE, TRUE);
            GX2SetTargetChannelMasks(GX2_CHANNEL_MASK_RGBA, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS, NO_CHANNELS,
                NO_CHANNELS, NO_CHANNELS);
            GX2SetAttribBuffer(0, count * sizeof(GpuVertex), sizeof(GpuVertex), vertices);
            WHBGfxShaderGroup &group = groups[0];
            GX2SetFetchShader(&group.fetchShader);
            GX2SetVertexShader(group.vertexShader);
            GX2SetPixelShader(group.pixelShader);
            for (GpuDraw &draw : draws) {
                if (!draw.solid || draw.shadow) continue;
                GX2CompareFunction func = wBuffer ? (draw.depthEqual ? GX2_COMPARE_FUNC_GEQUAL : GX2_COMPARE_FUNC_GREATER) :
                    (draw.depthEqual ? GX2_COMPARE_FUNC_LEQUAL : GX2_COMPARE_FUNC_LESS);
                GX2SetDepthOnlyControl(TRUE, draw.depthWrite, func);
                drawVertices(draw.primitive(), draw.count, draw.first);
            }
            GX2Invalidate(GX2_INVALIDATE_MODE_COLOR_BUFFER, view.colorBuffer.surface.image, view.colorBuffer.surface.imageSize);
            GX2DrawDone();
        }
        DCInvalidateRange(view.colorBuffer.surface.image, view.colorBuffer.surface.imageSize);

        std::string path = Settings::basePath + "/gpudump" + std::to_string((frameCount / 15) % 20) + ".bin";
        {
            std::lock_guard<FileLock> fileGuard(fileLock());
            if (FILE *file = fopen(path.c_str(), "wb")) {
                // Whole frames are saved, at twice the size with high-res 3D
                uint32_t header[] = { 0x47444D32, frameCount, count, (uint32_t)draws.size(), wBuffer, (uint32_t)dumpMap.size() / 2,
                    view.colorBuffer.surface.pitch, (uint32_t)sizeof(GpuDraw), (uint32_t)width, (uint32_t)height };
                fwrite(header, sizeof(header), 1, file);
                fwrite(draws.data(), sizeof(GpuDraw), draws.size(), file);
                fwrite(dumpMap.data(), 4, dumpMap.size(), file);
                fwrite(original.data(), sizeof(GpuVertex), count, file);
                fwrite(image.data(), 4, image.size(), file);
                fwrite(view.colorBuffer.surface.image, 4, view.colorBuffer.surface.pitch * height, file);
                fwrite(software.data(), 4, software.size(), file);
                fwrite(&disp3DCnt, 2, 1, file);
                fwrite(&disp3DCnt, 2, 1, file);
                for (int y = 0; y < height; y++)
                    fwrite((uint32_t*)output.surface.image + y * output.surface.pitch, 4, width, file);
                fwrite(view.attribBuffer.surface.image, 8, view.attribBuffer.surface.pitch * height, file);
                for (auto &entry : textures) {
                    GX2Texture *texture = entry.second.texture;
                    if (!texture || entry.second.frame != frameCount) continue;
                    DCInvalidateRange(texture->surface.image, texture->surface.imageSize);
                    uint32_t info[] = { (uint32_t)texture, texture->surface.width, texture->surface.height,
                        texture->surface.pitch, (uint32_t)entry.first, (uint32_t)(entry.first >> 32) };
                    fwrite(info, sizeof(info), 1, file);
                    for (uint32_t y = 0; y < texture->surface.height; y++)
                        fwrite((uint32_t*)texture->surface.image + y * texture->surface.pitch, 4, texture->surface.width, file);
                }
                fclose(file);
            }
            // The frame's polygons as the core made them, beside it, to replay the DS's rules for them: the count, then
            // for each its index, size, crossed flag, W shift, texture size, format and flags (repeat S and T, flip S
            // and T, W-buffer), and its vertices' x, y, z, w, s, t and color, all as big-endian words
            std::string polyPath = Settings::basePath + "/gpupoly" + std::to_string((frameCount / 15) % 20) + ".bin";
            if (FILE *file = fopen(polyPath.c_str(), "wb")) {
                std::vector<uint32_t> words = { (uint32_t)polygonCount };
                for (int i = 0; i < polygonCount; i++) {
                    _Polygon &p = polygons[i];
                    uint32_t flags = p.repeatS | (p.repeatT << 1) | (p.flipS << 2) | (p.flipT << 3) | (p.wBuffer << 4);
                    words.insert(words.end(), { (uint32_t)i, p.size, p.crossed, (uint32_t)(int32_t)p.wShift, p.sizeS,
                        p.sizeT, p.textureFmt, flags });
                    for (int k = 0; k < p.size; k++) {
                        Vertex &v = verts[p.vertices + k];
                        words.insert(words.end(), { (uint32_t)v.x, (uint32_t)v.y, (uint32_t)v.z, (uint32_t)v.w,
                            (uint32_t)(int32_t)v.s, (uint32_t)(int32_t)v.t, v.color });
                    }
                }
                fwrite(words.data(), 4, words.size(), file);
                fclose(file);
            }
        }
    }
#endif
    // Publish all rows after the GPU and any debug reads have finished.
    renderer->hardwareDone();
}

} // namespace

static Gpu3DWiiU *gpu3DWiiU = nullptr;

void initGpu3D() {
    // Make the GPU renderer available to the core if it could be set up
    Gpu3DWiiU *gpu3D = new Gpu3DWiiU();
    if (gpu3D->init())
        Gpu3DRenderer::hardware = gpu3DWiiU = gpu3D;
    else delete gpu3D;
}

GX2Texture *createTiled3DTexture(uint32_t *data, int scale) {
    // Match the exact pitch, tiling and swizzle used for this render target.
    auto *texture = new GX2Texture(gpu3DWiiU->colorLayout(scale));
    texture->surface.image = data;
    return texture;
}

Gpu3DMemory gpu3DMemory() {
    return gpu3DWiiU ? gpu3DWiiU->memory() : Gpu3DMemory();
}

void dropGpu3DTextures() {
    if (gpu3DWiiU) gpu3DWiiU->dropTextures();
}

void releaseGpu3DForeground() {
    if (gpu3DWiiU) gpu3DWiiU->releaseForeground();
}

void acquireGpu3DForeground() {
    if (gpu3DWiiU) gpu3DWiiU->acquireForeground();
}

bool bindTargetImage(GX2Surface &surface, const GX2Surface *storage, bool mem1) {
    if (!storage && mem1) {
        if (void *image = allocMem1(surface.imageSize, surface.alignment)) {
            mem1Blocks.push_back({ image, surface.imageSize, surface.alignment });
            surface.image = image;
            return true;
        }
    }
    if (storage) {
        if (surface.imageSize > storage->imageSize || (uintptr_t(storage->image) & (surface.alignment - 1)))
            return false;
        surface.image = storage->image;
    }
    else {
        // Use the same heap as the pooled frames, leaving the default heap for GX2 and system services.
        surface.image = memalign(surface.alignment, surface.imageSize);
        if (!surface.image) return false;
        DCFlushRange(surface.image, surface.imageSize);
    }
    return true;
}
