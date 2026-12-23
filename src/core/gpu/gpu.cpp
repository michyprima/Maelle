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

#include <algorithm>
#include <cstring>
#include <malloc.h>
#include <coreinit/cache.h>
#include <mutex>

#include "../core.h"

#ifdef FAST2D_CHECK
#include <coreinit/debug.h>
#include <coreinit/internal.h>
#endif
#include "../emu_profile.h"
#include "../frame_capture.h"

// Framebuffers freed by the frontend, kept for reuse since a few are made every frame; allocating and freeing such
// large blocks all the time fragments the heap until they no longer fit
static std::mutex poolMutex;
static uint32_t *pool[8];
static int poolCount = 0;

// A high-res slot can pass straight from one GPU frame to the next. Drop old heap
// contents once and flush CPU-produced frames before handing them to the queue.
static constexpr size_t hiResPixels = Gpu::maxHiResPixels + 256 * 192;
static uint32_t *allocateFramebuffer(size_t count) {
    auto *buffer = (uint32_t*)memalign(0x1000, count * sizeof(uint32_t));
    if (buffer && count == hiResPixels) DCInvalidateRange(buffer, count * sizeof(uint32_t));
    return buffer;
}

// Allocate framebuffers for the frontend, aligned to cache blocks on Wii U so lines can be claimed without reading them
static uint32_t *newFramebuffer(size_t count) {
    {
        std::lock_guard<std::mutex> guard(poolMutex);
        for (int i = 0; i < poolCount; i++) {
            size_t size = malloc_usable_size(pool[i]);
            if (size < count * sizeof(uint32_t) || size > count * sizeof(uint32_t) + 64) continue;
            uint32_t *buffer = pool[i];
            pool[i] = pool[--poolCount];
            return buffer;
        }
    }
    return allocateFramebuffer(count);
}

// High-res 3D frames that have more than one holder, with how many extra each has, since frames without new 3D reuse
// the last high-res frame instead of copying it again
static std::mutex sharedMutex;
// Include the additional high-res frame and source held across alternating VRAM captures.
static std::pair<uint32_t*, int> shared[12];

#ifdef CAPTURE_DUMP
int Gpu::sharedUsed() {
    // Debug: how many entries of the table of shared frames are taken
    std::lock_guard<std::mutex> guard(sharedMutex);
    int used = 0;
    for (auto &entry : shared) used += entry.second > 0;
    return used;
}
#endif

static uint32_t *shareFramebuffer(uint32_t *buffer) {
    // Add a holder to a framebuffer, which is only freed once every holder has freed it, or return null if too many
    // framebuffers are shared already
    std::lock_guard<std::mutex> guard(sharedMutex);
    for (auto &entry : shared) {
        if (entry.first != buffer || !entry.second) continue;
        entry.second++;
        return buffer;
    }
    for (auto &entry : shared) {
        if (entry.second) continue;
        entry = { buffer, 1 };
        return buffer;
    }
    return nullptr;
}

static void freeFramebuffer(uint32_t *buffer) {
    if (!buffer) return;
    {
        // Only drop a holder if the framebuffer has others
        std::lock_guard<std::mutex> guard(sharedMutex);
        for (auto &entry : shared) {
            if (entry.first != buffer || !entry.second) continue;
            entry.second--;
            return;
        }
    }
    std::lock_guard<std::mutex> guard(poolMutex);
    if (poolCount < 8) {
        pool[poolCount++] = buffer;
        return;
    }
    free(buffer);
}

size_t Gpu::pooledFrameBytes(int &count) {
    std::lock_guard<std::mutex> guard(poolMutex);
    size_t bytes = 0;
    for (int i = 0; i < poolCount; i++) bytes += malloc_usable_size(pool[i]);
    count = poolCount;
    return bytes;
}

Gpu::Gpu(Core *core): core(core) {
    // Mark the thread as not drawing to start
    ready.store(false);
    running.store(false);
    drawing.store(0);
    drawingB.store(0);
    frameActive.store(false);
    captureDone.store(false);
}

Gpu::~Gpu() {
    // Clean up the threads and the engines' drawing copies
    stopThreads();
    for (Gpu2D *drawer : drawers)
        delete drawer;

    // Clean up any queued framebuffers
    freeFramebuffer(drawBuffer);
    freeFramebuffer(drawBlend);
    discardFrames();
}

void Gpu::changeScale3D(int scale) {
    // The frontend has stopped both frame production and consumption at V-blank.
    if (scale < 1 || scale > 4 || core->gpu3DRenderer.getScale() == scale) return;
    discardFrames();
    core->gpu3DRenderer.changeScale(scale);
    invalidate3D();
}

void Gpu::discardFrames() {
    ready.store(false);
    while (!framebuffers.empty()) {
        Buffers &buffers = framebuffers.front();
        freeFramebuffer(buffers.framebuffer);
        freeFramebuffer(buffers.hiRes3D);
        freeFramebuffer(buffers.captured.hiRes);
        freeFramebuffer(buffers.captured.source);
        freeFramebuffer(buffers.blend);
        framebuffers.pop();
    }
    freeFramebuffer(blendPlane);
    blendPlane = nullptr;
    dropCapture();
}

void Gpu::init() {
    // Set the new LCD initialization ready flags on DSi
    if (!core->dsiMode) return;
    dispStat[0] |= BIT(6);
    dispStat[1] |= BIT(6);
}

void Gpu::saveState(FILE *file) {
    // Write state data to the file
    fwrite(dispStat, 2, sizeof(dispStat) / 2, file);
    fwrite(&vCount, sizeof(vCount), 1, file);
    fwrite(&dispCapCnt, sizeof(dispCapCnt), 1, file);
    fwrite(&powCnt1, sizeof(powCnt1), 1, file);
    fwrite(dispFifo, 2, sizeof(dispFifo) / 2, file);
    fwrite(&fifoRead, sizeof(fifoRead), 1, file);
    fwrite(&fifoWrite, sizeof(fifoWrite), 1, file);
    fwrite(&runFifo, sizeof(runFifo), 1, file);
    fwrite(&fifoDmas, sizeof(fifoDmas), 1, file);
    fwrite(fifoLines[vCount < 192 ? vCount : 0], 2, 256, file);
}

void Gpu::loadState(FILE *file, uint32_t) {
    // Read state data from the file
    fread(dispStat, 2, sizeof(dispStat) / 2, file);
    fread(&vCount, sizeof(vCount), 1, file);
    fread(&dispCapCnt, sizeof(dispCapCnt), 1, file);
    fread(&powCnt1, sizeof(powCnt1), 1, file);
    fread(dispFifo, 2, sizeof(dispFifo) / 2, file);
    fread(&fifoRead, sizeof(fifoRead), 1, file);
    fread(&fifoWrite, sizeof(fifoWrite), 1, file);
    fread(&runFifo, sizeof(runFifo), 1, file);
    fread(&fifoDmas, sizeof(fifoDmas), 1, file);
    fread(fifoLines[vCount < 192 ? vCount : 0], 2, 256, file);

#ifdef FRAME_LOG_WALK
    walkFrame.store(0);
#endif
    // Lines before the loaded one aren't known, so take them as sent with the current display swap
    for (uint32_t &swaps: lineSwaps)
        swaps = (powCnt1 & BIT(15)) ? ~0 : 0;

    // Drop the 2D threads' frame, since the loaded scanline can be anywhere in it; sleeping threads would never take
    // the rest of a fast 2D frame, leaving the emulator waiting for them at V-blank
    // The rest of this frame is drawn here instead, and the threads start again with the next one
    stopThreads();
    frameActive.store(false);
    fastFrame = false;
    drawing.store(0);
    drawingB.store(0);
    for (int i = 0; i < 2; i++) {
        core->gpu2D[i].setQueue(nullptr);
        Gpu2DEntry entry;
        while (queues[i].pop(entry));
    }
}

uint32_t Gpu::rgb5ToRgb8(uint32_t color) {
    // Convert an RGB5 value to an RGB8 value, with RGB6 as an intermediate
    uint8_t r = (((color >> 0) & 0x1F) << 1) * 255 / 63;
    uint8_t g = (((color >> 5) & 0x1F) << 1) * 255 / 63;
    uint8_t b = (((color >> 10) & 0x1F) << 1) * 255 / 63;
    return (0xFF << 24) | (b << 16) | (g << 8) | r;
}

// Each 6-bit channel value scaled to 8 bits, looked up since the scaling divides
struct Rgb6Table {
    uint8_t values[64];
    constexpr Rgb6Table(): values() {
        for (int i = 0; i < 64; i++)
            values[i] = i * 255 / 63;
    }
};
static constexpr Rgb6Table rgb6Table;

uint32_t *Gpu::newHiRes3D() {
    // All scales use the same pool slots. Only the active pixels are packed and flushed.
    return newFramebuffer(hiResPixels);
}

void Gpu::freeHiRes3D(uint32_t *buffer) {
    // Free a high-res 3D frame taken from getFrame
    freeFramebuffer(buffer);
}

uint32_t *Gpu::shareHiRes3D(uint32_t *buffer) {
    // Add a holder to a high-res 3D frame, which each holder frees, or return null if that's not possible
    return buffer ? shareFramebuffer(buffer) : nullptr;
}

uint32_t Gpu::rgb6ToRgb8(uint32_t color) {
    // Convert an RGB6 value to an RGB8 value
    uint8_t r = rgb6Table.values[(color >> 0) & 0x3F];
    uint8_t g = rgb6Table.values[(color >> 6) & 0x3F];
    uint8_t b = rgb6Table.values[(color >> 12) & 0x3F];
    return (0xFF << 24) | (b << 16) | (g << 8) | r;
}

uint16_t Gpu::rgb6ToRgb5(uint32_t color) {
    // Convert an RGB6 value to an RGB5 value
    uint8_t r = ((color >> 0) & 0x3F) / 2;
    uint8_t g = ((color >> 6) & 0x3F) / 2;
    uint8_t b = ((color >> 12) & 0x3F) / 2;
    return BIT(15) | (b << 10) | (g << 5) | r;
}

void Gpu::markHiResCapture(Buffers &buffers, bool mixed, bool swapped) {
    // Hand over the last capture's high-res frame if engine B showed it this frame, with the frame engine A's output
    // was in if it was captured from that, or if engine A showed it through an affine background, with where each of its
    // lines read it; that needs engine A's lines on one screen
    Gpu2D *engineA = fastFrame ? drawers[0] : &core->gpu2D[0];
    bool shown = marked.shown.load(std::memory_order_relaxed);
    bool affine = engineA->hasCaptureLines() && !mixed;
#ifdef CAPTURE_DUMP
    buffers.captured.dumpReason = (buffers.hiRes3D ? 1 : 0) | (capture.hiRes ? 2 : 0) | (shown ? 4 : 0) | (engineA->hasCaptureLines() ? 8 : 0) |
        (mixed ? 16 : 0) | (buffers.tiled ? 32 : 0) | (capture.tiled ? 64 : 0) | (capture.source ? 128 : 0) |
        (sharedUsed() << 8);
#endif
    if (buffers.hiRes3D && capture.hiRes && (shown || affine)) {
        uint32_t *source = capture.source ? shareFramebuffer(capture.source) : nullptr;
#ifdef CAPTURE_DUMP
        if (capture.source && !source) buffers.captured.dumpReason |= 1 << 17;
#endif
        if (!capture.source || source) {
            buffers.captured.hiRes = shareFramebuffer(capture.hiRes);
            buffers.captured.tiled = capture.tiled;
            buffers.captured.shift = capture.shift;
            buffers.captured.fade = (fastFrame ? drawers[1] : &core->gpu2D[1])->getFrameFade();
            buffers.captured.source = source;
            buffers.captured.sourceHalf = capture.sourceHalf;
            if (!buffers.captured.hiRes) {
                freeFramebuffer(source);
                buffers.captured.source = nullptr;
#ifdef CAPTURE_DUMP
                buffers.captured.dumpReason |= 1 << 16;
#endif
            }
            else {
                buffers.captured.shown = shown;
                buffers.captured.affine = affine;
                buffers.captured.affineHalf = swapped ? 0 : 1;
                if (affine) {
                    const CaptureLine *lines = engineA->getCaptureLines();
                    buffers.captured.lines.assign(lines, lines + 192);
                }
            }
        }
    }
    if (marked.shown.load(std::memory_order_relaxed))
        marked.shown.store(false, std::memory_order_relaxed);

    // Keep this frame's capture and its high-res 3D frame, if it captured anything that can have 3D; a capture of
    // engine A's output also keeps this frame, whose engine A lines say which pixels showed 3D, unless engine A's lines
    // went to both screens, or its 3D pixels kept their marks through BLDCNT's brightness, which the capture has
    CaptureFrame &frame = captures[capture.current];
    int tagged = engineA->getVramLines();
    if (frame.any) {
        bool whole = frame.rows[0] != nullptr;
        for (int y = 1; whole && y < 192; y++)
            whole = frame.rows[y] == frame.rows[0] + y * 512;

        // Solatorobo alternates two banks, displaying each just before overwriting it (#65).
        // Keep the new 3D frame for later, and give the frontend the one actually on display.
        const uint8_t *vram = engineA->getVramDisplay();
        bool alternating = vram && whole && vram == frame.rows[0] && !frame.from3D && !mixed &&
            buffers.hiRes3D && drawBlend && !engineA->brightens3D() && (powCnt1 & BIT(0));
        VramCapture next;
        if (alternating && capture.vram && capture.vram != vram) {
            next = { capture.vram, capture.hiRes, capture.source, capture.sourceHalf, capture.shift,
                capture.tiled, capture.onGpu };
        }
        else {
            freeFramebuffer(capture.hiRes);
            freeFramebuffer(capture.source);
        }
        capture.hiRes = capture.source = nullptr;
        capture.vram = nullptr;
        capture.sourceHalf = swapped ? 0 : 1;
        if (alternating) {
            capture.source = drawBlend;
            drawBlend = nullptr;
            capture.sourceHalf = drawSwap ? 0 : 1;
            capture.vram = vram;
        }
        else if (!frame.from3D && buffers.hiRes3D && !mixed && !engineA->brightens3D())
            capture.source = shareFramebuffer(buffers.framebuffer);
        if (buffers.hiRes3D && (frame.from3D || capture.source))
            capture.hiRes = shareFramebuffer(buffers.hiRes3D);
        if (!capture.hiRes) {
            freeFramebuffer(capture.source);
            capture.source = nullptr;
            capture.vram = nullptr;
        }
        capture.tiled = buffers.tiled;
        capture.onGpu = buffers.hiResOnGpu;
        capture.shift = frame.from3D ? 0 : buffers.shift3D;
        capture.whole = whole;

        if (alternating && older.base == vram) {
            tagged = 0;
            freeFramebuffer(buffers.hiRes3D);
            buffers.hiRes3D = older.hiRes;
            buffers.tiled = older.tiled;
            buffers.hiResOnGpu = older.onGpu;
            buffers.shift3D = older.shift;
        }
        else freeFramebuffer(older.hiRes);
        freeFramebuffer(older.source);
        older = next;
        capture.current ^= 1;
        clearCapture(captures[capture.current]);
    }
    // A mode change or incomplete capture can invalidate the VRAM tags after the first
    // lines were drawn. Leave any later, ordinary 3D lines alone.
    for (int y = 0; y < tagged; y++) {
        bool top = lineSwaps[y >> 5] & BIT(y & 31);
        uint32_t *row = buffers.framebuffer + ((top ? 0 : 192) + y) * 256;
        for (int x = 0; x < 256; x++) row[x] &= ~BIT(26);
    }
    capture.mark = core->gpu3DRenderer.getScale() > 1 && capture.hiRes;
}

void Gpu::dropCapture() {
    // Forget the last capture and this frame's, so nothing is tagged until a frame with a high-res frame captures
    if (marked.shown.load(std::memory_order_relaxed))
        marked.shown.store(false, std::memory_order_relaxed);
    freeFramebuffer(capture.hiRes);
    freeFramebuffer(capture.source);
    capture.hiRes = capture.source = nullptr;
    capture.vram = nullptr;
    freeFramebuffer(older.hiRes);
    freeFramebuffer(older.source);
    older = {};
    capture.mark = false;
    capture.whole = false;
    clearCapture(captures[0]);
    clearCapture(captures[1]);
}

void Gpu::clearCapture(CaptureFrame &frame) {
    // Forget a frame's captured scanlines before it's written again
    if (!frame.any) return;
    memset(frame.rows, 0, sizeof(frame.rows));
    frame.any = false;
}

bool Gpu::getFrame(uint32_t *out, bool gbaCrop, uint32_t **hiRes3D, int *screens3D, uint32_t **packed, int *shift3D,
        CaptureOut *captured) {
    // Check if a new frame is ready
    if (!ready.load())
        return false;
    if (packed) *packed = nullptr;

    // Get the next queued buffers
    Buffers &buffers = framebuffers.front();
    lastFrameId = buffers.id;
    lastHiResOnGpu = buffers.hiResOnGpu;
    lastHiResTiled = buffers.tiled;
    lastFade3D = buffers.fade3D;
    lastBlend3D = buffers.blend3D;
    lastUnder3D = buffers.under3D;
    freeFramebuffer(blendPlane); // The last frame's, if the caller didn't take it
    blendPlane = nullptr;

    // When the caller takes high-res 3D frames to draw them itself, output native frames with 3D pixels marked
    int scale = std::max(2, core->gpu3DRenderer.getScale());
    bool upscale = (frontendUpscale >= 0) ? (frontendUpscale && !hiRes3D) :
        (core->gpu3DRenderer.getScale() > 1 && !hiRes3D);

    if (gbaCrop) {
        // Output the frame in RGB8 format, cropped for GBA, or hand over the 15-bit one for a caller that converts it
        // on the GPU, which frees it with freeHiRes3D
        if (packed) {
            *packed = buffers.framebuffer;
            buffers.framebuffer = nullptr;
        }
        else if (upscale) {
            // GBA doesn't have 3D, but draw the screen upscaled for consistency
            for (int y = 0; y < 160; y++) {
                uint32_t *line = &out[y * 240 * scale * scale];
                for (int x = 0; x < 240; x++)
                    std::fill_n(line + x * scale, scale, rgb5ToRgb8(buffers.framebuffer[y * 256 + x]));
                for (int i = 1; i < scale; i++) memcpy(line + i * 240 * scale, line, 240 * scale * sizeof(uint32_t));
            }
        }
        else {
            // Draw to a native resolution buffer
            for (int y = 0; y < 160; y++)
                for (int x = 0; x < 240; x++)
                    out[y * 240 + x] = rgb5ToRgb8(buffers.framebuffer[y * 256 + x]);
        }
    }
    else if (core->gbaMode) {
        int offset = (powCnt1 & BIT(15)) ? 0 : (256 * 192); // Display swap
        uint32_t base = 0x6800000 + gbaBlock * 0x20000;
        gbaBlock = !gbaBlock;

        // The DS draws the GBA screen by capturing it to alternating VRAM blocks and then displaying that
        // While not used officially, it's possible to copy images into VRAM before entering GBA mode to use as a border
        // Output the GBA frame, centered, with the current VRAM border around it
        if (packed) {
            // Hand over both screens in the 2D engine's packed format for a caller that converts them on the GPU, with
            // the 5-bit colors doubled to 6 bits, which the conversion to RGB8 does too
            uint32_t *frame = newFramebuffer(256 * 192 * 2);
            for (int y = 0; y < 192; y++) {
                for (int x = 0; x < 256; x++) {
                    uint32_t color = (x >= 8 && x < 248 && y >= 16 && y < 176) ? buffers.framebuffer[(y - 16) * 256 +
                        x - 8] : core->memory.read<uint16_t>(0, base + (y * 256 + x) * 2);
                    frame[offset + y * 256 + x] = ((color & 0x1F) << 1) | ((color & 0x3E0) << 2) |
                        ((color & 0x7C00) << 3);
                }
            }

            // Clear the secondary display
            memset(&frame[256 * 192 - offset], 0, 256 * 192 * sizeof(uint32_t));
            *packed = frame;
        }
        else if (upscale) {
            // GBA doesn't have 3D, but draw the screen upscaled for consistency
            for (int y = 0; y < 192; y++) {
                uint32_t *line = &out[offset * scale * scale + y * 256 * scale * scale];
                for (int x = 0; x < 256; x++)
                    std::fill_n(line + x * scale, scale, rgb5ToRgb8((x >= 8 && x < 248 && y >= 16 && y < 176) ? buffers.
                        framebuffer[(y - 16) * 256 + x - 8] : core->memory.read<uint16_t>(0, base + (y * 256 + x) * 2)));
                for (int i = 1; i < scale; i++) memcpy(line + i * 256 * scale, line, 256 * scale * sizeof(uint32_t));
            }

            // Clear the secondary display
            memset(&out[(256 * 192 - offset) * scale * scale], 0, 256 * 192 * scale * scale * sizeof(uint32_t));
        }
        else {
            // Draw to a native resolution buffer
            for (int y = 0; y < 192; y++)
                for (int x = 0; x < 256; x++)
                    out[offset + y * 256 + x] = rgb5ToRgb8((x >= 8 && x < 248 && y >= 16 && y < 176) ? buffers.
                        framebuffer[(y - 16) * 256 + x - 8] : core->memory.read<uint16_t>(0, base + (y * 256 + x) * 2));

            // Clear the secondary display
            memset(&out[256 * 192 - offset], 0, 256 * 192 * sizeof(uint32_t));
        }
    }
    else {
        // Output the full frame in RGB8 format, or hand over the packed one for a caller that converts it on the GPU,
        // which frees it with freeHiRes3D
        if (packed) {
            *packed = buffers.framebuffer;
            buffers.framebuffer = nullptr;
        }
        else if (upscale) {
            // Expand native pixels and replace visible 3D with the corresponding scaled samples.
            const CaptureOut &cap = buffers.captured;
            int width = 256 * scale;
            for (int y = 0; y < 192 * 2; y++) {
                int row = (y % 192) * 256;
                // Engine A showing a capture through an affine background reads each high-res pixel where the background
                // would read it if it were a pixel of its own, scaled up in 256ths of a DS pixel
                const CaptureLine *affine = cap.affine ? &cap.lines[y % 192] : nullptr;
                bool affineLine = affine && cap.hiRes && y / 192 == cap.affineHalf && affine->used;
                auto readCapture = [&](int x, int dx, int dy) -> uint32_t {
                    int u = (affine->x + affine->pa * x) * scale + affine->pa * dx + affine->pb * dy;
                    int v = (affine->y + affine->pc * x) * scale + affine->pc * dx + affine->pd * dy;
                    int hx = (u >> 8) + cap.shift * scale;
                    int hy = std::min(std::max(v >> 8, 0), 192 * scale - 1);
                    return (hx >= 0 && hx < width) ? cap.hiRes[hy * width + hx] : 0;
                };
                for (int x = 0; x < 256; x++) {
                    uint32_t value = buffers.framebuffer[y * 256 + x];
                    if (affineLine && (value & BIT(29)) && !(value & (BIT(24) | BIT(28)))) {
                        uint32_t *dst = &out[(y * width + x) * scale];
                        for (int dy = 0; dy < scale; dy++) {
                            for (int dx = 0; dx < scale; dx++) {
                                uint32_t sample = readCapture(x, dx, dy);
                                dst[dy * width + dx] = rgb6ToRgb8(!(sample & 0xFC0000) ? value :
                                    buffers.fade3D ? fadeColor(sample, buffers.fade3D) : sample);
                            }
                        }
                        continue;
                    }
                    bool capture = !(value & BIT(26)) && (value & BIT(27)) && cap.hiRes &&
                        (!cap.source || (cap.source[cap.sourceHalf * 256 * 192 + row + x] & BIT(26)));
                    int src = x + (capture ? cap.shift : buffers.shift3D);
                    // A pixel that blended 2D over 3D blends its 2D pixel over the high-res 3D instead, and one that blended 3D
                    // over 2D blends the high-res 3D over its 2D pixel by each high-res pixel's alpha, or shows the 2D
                    // pixel where there's no 3D
                    bool blend = (value & BIT(28)) && buffers.blend;
                    bool under = (value & BIT(24)) && buffers.blend;
                    uint32_t top = (blend || under) ? buffers.blend[y * 256 + x] : 0;
                    // Its 2D pixel may show a capture's 3D, read as above
                    bool blendCapture = (blend || under) && affineLine && (value & BIT(29));
                    const uint32_t *pixels = capture ? cap.hiRes : (value & BIT(26)) || blend || under ? buffers.hiRes3D : nullptr;
                    uint16_t fade = capture ? cap.fade : buffers.fade3D;
                    if (src < 0 || src >= 256) pixels = nullptr;
                    if (pixels) pixels += row * scale * scale + src * scale;
                    uint32_t *dst = &out[(y * width + x) * scale];
                    for (int dy = 0; dy < scale; dy++) {
                        for (int dx = 0; dx < scale; dx++) {
                            int i = dy * width + dx;
                            uint32_t sample = pixels ? pixels[i] : 0;
                            uint32_t over = top;
                            if (blendCapture) {
                                uint32_t captured = readCapture(x, dx, dy);
                                if (captured & 0xFC0000) over = captured & 0x3FFFF;
                            }
                            if (blend && (sample & 0xFC0000)) sample = blendColor(over, sample, buffers.blend3D) | 0xFC0000;
                            if (under && pixels) sample = blend3DColor(sample, over) | 0xFC0000;
                            dst[i] = rgb6ToRgb8(!(sample & 0xFC0000) ? value : fade ? fadeColor(sample, fade) : sample);
                        }
                    }
                }
            }
        }
        else if (hiRes3D) {
            // Draw to a native resolution buffer, with alpha cleared where pixels show 3D, or a captured 3D frame if
            // the caller takes its high-res frame too
            // Claim the output's cache blocks without reading them from memory first, since they're fully overwritten
            bool claim = !((uintptr_t)out & 31);
            const CaptureOut &cap = buffers.captured;
            bool capture = captured && cap.hiRes;
            const uint32_t *source = cap.source ? &cap.source[cap.sourceHalf * 256 * 192] : nullptr;
            for (int i = 0; i < 256 * 192 * 2; i++) {
                if (claim && !(i & 7)) claimBlock(&out[i]);
                uint32_t value = buffers.framebuffer[i];
                bool is3D = (value & BIT(26)) || (capture && (value & BIT(27)) &&
                    (!source || (source[i % (256 * 192)] & BIT(26))));
                out[i] = rgb6ToRgb8(value) & (is3D ? 0x00FFFFFF : 0xFFFFFFFF);
            }
        }
        else {
            // Draw to a native resolution buffer
            for (int i = 0; i < 256 * 192 * 2; i++)
                out[i] = rgb6ToRgb8(buffers.framebuffer[i]);
        }
    }

    // Free the used buffers, handing over the high-res 3D frame if the caller takes it
    freeFramebuffer(buffers.framebuffer);
    if (hiRes3D) {
        *hiRes3D = buffers.hiRes3D;
        if (screens3D) *screens3D = buffers.screens3D;
        if (shift3D) *shift3D = buffers.shift3D;
        blendPlane = buffers.blend;
    }
    else {
        freeFramebuffer(buffers.hiRes3D);
        freeFramebuffer(buffers.blend);
    }
    if (hiRes3D && captured) {
        *captured = std::move(buffers.captured);
    }
    else {
        freeFramebuffer(buffers.captured.hiRes);
        freeFramebuffer(buffers.captured.source);
    }

    if (Settings::screenGhost && !frontendGhosting && !(packed && *packed)) {
        // Get the size of the output framebuffer
        static uint32_t prev[256 * 192 * 8];
        uint32_t width = (gbaCrop ? 240 : 256) << upscale;
        uint32_t height = (gbaCrop ? 160 : (192 * 2)) << upscale;
        uint32_t size = width * height;

        // Blend output with the previous frame if ghosting is enabled
        for (uint32_t i = 0; i < size; i++) {
            uint8_t r = (((prev[i] >> 0) & 0xFF) + ((out[i] >> 0) & 0xFF)) >> 1;
            uint8_t g = (((prev[i] >> 8) & 0xFF) + ((out[i] >> 8) & 0xFF)) >> 1;
            uint8_t b = (((prev[i] >> 16) & 0xFF) + ((out[i] >> 16) & 0xFF)) >> 1;
            prev[i] = out[i];
            out[i] = 0xFF000000 | (b << 16) | (g << 8) | r;
        }
    }

    // Remove the frame from the queue
    mutex.lock();
    framebuffers.pop();
    ready.store(!framebuffers.empty());
    mutex.unlock();
    return true;
}

void Gpu::gbaScanline240() {
    if (vCount < 160) {
        if (thread) {
            // Wait for the thread to finish the scanline
            SpinWait spin;
            while (drawing.load() != 0)
                spin.pause();
        }
        else if (frames == 0) {
            // Draw the current scanline
            core->gpu2D[0].drawGbaScanline(vCount);
        }

        // Trigger H-blank DMA transfers for visible scanlines
        core->dma[1].trigger(2);
    }

    // Set the H-blank flag
    dispStat[1] |= BIT(1);

    // Trigger an H-blank IRQ if enabled
    if (dispStat[1] & BIT(4))
        core->interpreter[1].sendInterrupt(1);

    // Reschedule the task for the next scanline
    core->schedule(GBA_SCANLINE240, 308 * 4);
}

void Gpu::gbaScanline308() {
    // Clear the H-blank flag
    dispStat[1] &= ~BIT(1);

    // Move to the next scanline
    switch (++vCount) {
    case 160: // End of visible scanlines
        // Stop the thread now that the frame has been drawn
        if (thread) {
            running.store(false);
            thread->join();
            delete thread;
            thread = nullptr;
        }

        core->input.update();
        core->dsiGpio.update();

        // Set the V-blank flag
        dispStat[1] |= BIT(0);

        // Trigger a V-blank IRQ if enabled
        if (dispStat[1] & BIT(3))
            core->interpreter[1].sendInterrupt(0);

        // Trigger V-blank DMA transfers
        core->dma[1].trigger(1);

        // Allow up to 2 framebuffers to be queued, to preserve frame pacing if emulation runs ahead
        if (frames == 0 && framebuffers.size() < 2) {
            // Copy the completed sub-framebuffer to a new framebuffer
            Buffers buffers;
            buffers.id = frameNumber;
            buffers.framebuffer = newFramebuffer(256 * 160);
            memcpy(buffers.framebuffer, core->gpu2D[0].getFramebuffer(), 256 * 160 * sizeof(uint32_t));

            // Add the frame to the queue
            mutex.lock();
            framebuffers.push(std::move(buffers));
            ready.store(true);
            mutex.unlock();
        }
        frameNumber++;

        // Update the frame count to skip frames when non-zero
        if (frames++ >= Settings::frameskip)
            frames = 0;

        // Stop execution here in case the frontend needs to do things
        core->endFrame();
        break;

    case 227: // Last scanline
        // Clear the V-blank flag
        dispStat[1] &= ~BIT(0);
        break;

    case 228: // End of frame
        // Start the next frame
        vCount = 0;
        core->gpu2D[0].reloadRegisters();

        // Start the 2D thread if enabled
        if (Settings::threads2D() && frames == 0 && !thread) {
            running.store(true);
            thread = new WorkerThread(&Gpu::drawGbaThreaded, this);
        }
        break;
    }

    // Update window flags for the next scanline
    core->gpu2D[0].updateWindows(vCount);

    // Signal that the next scanline should start drawing
    if (vCount < 160 && thread)
        drawing.store(1);

    // Check if the current scanline matches the V-counter
    if (vCount == (dispStat[1] >> 8)) {
        // Set the V-counter flag
        dispStat[1] |= BIT(2);

        // Trigger a V-counter IRQ if enabled
        if (dispStat[1] & BIT(5))
            core->interpreter[1].sendInterrupt(2);
    }
    else if (dispStat[1] & BIT(2)) {
        // Clear the V-counter flag on the next line
        dispStat[1] &= ~BIT(2);
    }

    // Reschedule the task for the next scanline
    core->schedule(GBA_SCANLINE308, 308 * 4);
}

void Gpu::scanline256() {
    if (vCount < 192) {
        // Note which screen each engine's line was sent to, since games can swap the screens partway through a frame,
        // as Phantom Hourglass does to slide its map from one screen to the other
        if (powCnt1 & BIT(15))
            lineSwaps[vCount >> 5] |= BIT(vCount & 31);
        else
            lineSwaps[vCount >> 5] &= ~BIT(vCount & 31);

        if (thread && !fastFrame) {
            // Finish each engine's scanline, drawing it here if its thread hasn't started it, or waiting for it
            // Engine B comes first, since its thread shares a core and is more likely to be behind
            for (int engine = 1; engine >= 0; engine--) {
                Atomic32<int> &state = engine ? drawingB : drawing;
                int expected = 1;
                if (state.compare_exchange_strong(expected, 3)) {
                    EP_START(draw);
                    core->gpu2D[engine].drawScanline(vCount);
                    state.store(0);
                    EP_ADD(EP_DRAW2D, draw);
                    EP_INC(engine ? EC_LINES_HALF : EC_LINES_EMU);
                    HB_INC(engine ? HB_2D_EMU_LINES_B : HB_2D_EMU_LINES_A);
                }
                else {
                    EP_START(wait);
                    HB_SET(HB_EMU_WAIT, 2);
                    SpinWait spin;
                    while (state.load() != 0)
                        spin.pause();
                    HB_SET(HB_EMU_WAIT, 0);
                    EP_ADD(EP_WAIT2D, wait);
                }
            }
        }
        else if (!thread && frames == 0) {
            // Draw the current scanlines
            core->gpu2D[0].drawScanline(vCount);
            core->gpu2D[1].drawScanline(vCount);
        }

        // In fast 2D mode, the threads draw behind the emulator, so an H-blank DMA into palette or VRAM would also change
        // scanlines they haven't drawn yet; wait for the engines it writes to finish this scanline first
        // Golden Sun: Dark Dawn's title screen shows a bitmap on engine B by copying each scanline to the same VRAM row
        // Rather than only waiting, the emulator draws the engine's queued lines itself whenever no thread has them,
        // since on frames with 3D one thread can be waiting for the 3D while the other's core is busy with the GPU
        if (thread && fastFrame) {
            uint8_t engines = core->dma[0].displayEngines(2) | core->ndma[0].displayEngines(0x7);
            for (int i = 0; i < 2; i++) {
                if (!(engines & BIT(i))) continue;
                EP_START(wait);
                HB_SET(HB_EMU_WAIT, 2);
                SpinWait spin;
                while (linesDone[i].load() <= vCount) {
                    if (drawerLocks[i].try_lock()) {
                        while (linesDone[i].load() <= vCount && fastEntry(i));
                        drawerLocks[i].unlock();
                        continue;
                    }
                    spin.pause();
                }
                HB_SET(HB_EMU_WAIT, 0);
                EP_ADD(EP_WAIT2D, wait);
            }
        }

        // Trigger H-blank DMA transfers for visible scanlines (ARM9 only)
        core->dma[0].trigger(2);
        core->ndma[0].trigger(0x7);

        // Start a display capture at the beginning of the frame if one was requested
        if (vCount == 0 && (dispCapCnt & BIT(31))) {
            displayCapture = true;
            captureFrames = 3;
        }

        // Perform a display capture, unless engine A's thread already did with the same settings
        // In fast 2D mode, the thread always does it when it draws the scanline
        if (displayCapture) {
            EP_START(capture);
            if (!thread || (!fastFrame && (!captureDone.load() || captureCnt != dispCapCnt)))
                captureLine(dispCapCnt, vCount, core->gpu2D[0].getRawLine(), false);

            // End the display capture after its last scanline, from the heights of the capture sizes
            static const uint16_t heights[] = { 128, 64, 128, 192 };
            if (vCount + 1 == heights[(dispCapCnt >> 20) & 0x3]) {
                displayCapture = false;
                dispCapCnt &= ~BIT(31);
            }
            EP_ADD(EP_CAPTURE, capture);
        }
    }

    // Draw 3D scanlines 48 lines in advance, if the current 3D is dirty
    // This is also when a hardware renderer starts a frame; starting at the buffer swap instead would miss 3D settings
    // that games change during V-blank
    // If the 3D parameters haven't changed since the last frame, there's no need to draw it again
    // Bit 0 of the dirty variable represents invalidation, and bit 1 represents a frame currently drawing
    if (frames == 0 && dirty3D && (core->gpu2D[0].readDispCnt() & BIT(3)) && ((vCount + 48) % 263) < 192) {
        if (vCount == 215) dirty3D = BIT(1);
        core->gpu3DRenderer.drawScanline((vCount + 48) % 263);
        if (vCount == 143) dirty3D &= ~BIT(1);
    }

    for (int i = 0; i < 2; i++) {
        // Set the H-blank flag
        dispStat[i] |= BIT(1);

        // Trigger an H-blank IRQ if enabled
        if (dispStat[i] & BIT(4))
            core->interpreter[i].sendInterrupt(1);
    }

    // Reschedule the task for the next scanline
    core->schedule(NDS_SCANLINE256, 355 * 6);
}

void Gpu::scanline355() {
    // Trigger NDMA transfers synced to the start of display lines, which run from line 2 to 193
    if (vCount >= 1 && vCount < 193)
        core->ndma[0].trigger(0x8);

    // Move to the next scanline
#if defined(PROFILE_EMU) && defined(HEARTBEAT)
    if (vCount < 192) EmuProfile::emuLine[vCount + 1] = std::min<uint32_t>(EmuProfile::sinceFrameStart(OSGetSystemTick()), 0xFFFF);
#endif
    switch (++vCount) {
    case 192: // End of visible scanlines
        core->input.update();
        core->dsiGpio.update();
#if defined(PROFILE_EMU) && defined(HEARTBEAT)
        EmuProfile::reachedEnd = EmuProfile::sinceFrameStart(OSGetSystemTick());
#endif
        // In fast 2D mode, stop sending register writes and wait for the threads to finish the frame
        if (thread && fastFrame) {
            HB_TIMER(hbJoin);
            for (int i = 0; i < 2; i++) {
                EP_START(join);
                core->gpu2D[i].setQueue(nullptr);
                SpinWait spin;
                while (linesDone[i].load() < 192 || !queues[i].empty())
                    spin.pause();
                EP_ADD(i ? EP_JOIN2D_B : EP_JOIN2D_A, join);
            }
            HB_ADD_US(HB_2D_JOIN_US, hbJoin);
        }

        // Let the threads sleep now that the frame has been drawn
        frameActive.store(false);

        for (int i = 0; i < 2; i++) {
            // Set the V-blank flag
            dispStat[i] |= BIT(0);

            // Trigger a V-blank IRQ if enabled
            if (dispStat[i] & BIT(3))
                core->interpreter[i].sendInterrupt(0);

            // Trigger V-blank DMA transfers
            core->dma[i].trigger(1);
            core->ndma[i].trigger(0x6);
        }

        // Empty the display FIFO and stop the DMAs that fill it, which have to be started again for the next frame
        fifoRead = fifoWrite = 0;
        core->dma[0].stop(4);

        // Swap the buffers of the 3D engine if needed
        if (core->gpu3D.shouldSwap()) {
            EP_START(swap);
            core->gpu3D.swapBuffers();
            EP_ADD(EP_SWAP3D, swap);
        }

        // Allow up to 2 framebuffers to be queued, to preserve frame pacing if emulation runs ahead
        if (frames == 0 && framebuffers.size() < 2) {
            EP_START(frameCopy);
            Buffers buffers;
            // Each line goes to the screens by the display swap it was sent out with; check for lines that differ from
            // the first, so a frame with one swap all through is handled whole
            uint32_t first = (lineSwaps[0] & BIT(0)) ? ~0 : 0;
            bool mixed = false;
            for (uint32_t swaps: lineSwaps)
                mixed |= (swaps != first);
            bool swapped = first;
            uint32_t *drawnFrame = drawBuffer;
            if (drawBuffer) {
                // Use the buffer the engines drew into, fixing the screen order of lines sent with the other display swap
                buffers.framebuffer = drawBuffer;
                drawBuffer = nullptr;
                if (!(powCnt1 & BIT(0))) { // LCDs disabled
                    memset(buffers.framebuffer, 0, 256 * 192 * 2 * sizeof(uint32_t));
                }
                else if (mixed) {
                    for (int y = 0; y < 192; y++) {
                        uint32_t *line = &buffers.framebuffer[y * 256];
                        if (bool(lineSwaps[y >> 5] & BIT(y & 31)) != drawSwap)
                            std::swap_ranges(line, &line[256], &line[256 * 192]);
                    }
                }
                else if (swapped != drawSwap) {
                    std::swap_ranges(buffers.framebuffer, &buffers.framebuffer[256 * 192], &buffers.framebuffer[256 * 192]);
                }
            }
            else {
                // Copy the completed sub-framebuffers to a new framebuffer, each line by the display swap it was sent with
                buffers.framebuffer = newFramebuffer(256 * 192 * 2);
                if (powCnt1 & BIT(0)) { // LCDs enabled
                    for (int y = 0; y < 192; y++) {
                        bool swap = mixed ? bool(lineSwaps[y >> 5] & BIT(y & 31)) : swapped;
                        memcpy(&buffers.framebuffer[(swap ? 0 : 256 * 192) + y * 256],
                            &core->gpu2D[0].getFramebuffer()[y * 256], 256 * sizeof(uint32_t));
                        memcpy(&buffers.framebuffer[(swap ? 256 * 192 : 0) + y * 256],
                            &core->gpu2D[1].getFramebuffer()[y * 256], 256 * sizeof(uint32_t));
                    }
                }
                else {
                    memset(buffers.framebuffer, 0, 256 * 192 * 2 * sizeof(uint32_t));
                }
            }

            // Queue the upscaled 3D output if enabled
            if (core->gpu3DRenderer.getScale() > 1 && (core->gpu2D[0].readDispCnt() & BIT(3))) {
                HB_TIMER(hbHiRes);
                EP_START(hiRes);
                // Share the GPU's packed output, copying only for software or an incompatible surface.
                buffers.hiRes3D = core->gpu3DRenderer.shareHardwareFrame(buffers.tiled);
                buffers.hiResOnGpu = buffers.hiRes3D != nullptr;
                if (!buffers.hiRes3D) {
                    int scale = core->gpu3DRenderer.getScale();
                    buffers.hiRes3D = newHiRes3D();
                    uint32_t *frame = core->gpu3DRenderer.getLine(0);
                    core->gpu3DRenderer.forgetHardwareRows(0, 192 * scale);
                    // Before anything is drawn there's only a blank line, so the frame is transparent
                    size_t bytes = 256 * 192 * scale * scale * sizeof(uint32_t);
                    if (buffers.hiRes3D && core->gpu3DRenderer.hasFrame()) {
                        memcpy(buffers.hiRes3D, frame, bytes);
                        DCFlushRange(buffers.hiRes3D, bytes);
                    }
                    else if (buffers.hiRes3D) {
                        memset(buffers.hiRes3D, 0, bytes);
                        DCFlushRange(buffers.hiRes3D, bytes);
                    }
                }
                // BG0HOFS scrolls the 3D layer, so the high-res frame is read moved by the scroll the 2D engine drew it
                // with, as DS pixels; copying it moved here instead cost the console ~7.8 ms a frame
                Gpu2D *engineA = fastFrame ? drawers[0] : &core->gpu2D[0];
                buffers.fade3D = engineA->get3DFade();
                buffers.shift3D = engineA->get3DShift();
                // Hand over the plane of 2D pixels engine A blended over 3D, moving the rows of lines sent with another
                // display swap than the one it drew with, like their lines were; it has them only when engine A drew
                // this frame into drawBuffer
                if (buffers.hiRes3D && engineA->hasFrameBlends() && drawBlend && buffers.framebuffer == drawnFrame) {
                    if (mixed || swapped != drawSwap) {
                        for (int y = 0; y < 192; y++) {
                            bool swap = bool(lineSwaps[y >> 5] & BIT(y & 31));
                            if (swap != drawSwap && engineA->hasBlendLine(y))
                                memcpy(&drawBlend[(swap ? 0 : 256 * 192) + y * 256], &drawBlend[(swap ? 256 * 192 : 0) + y * 256],
                                    256 * sizeof(uint32_t));
                        }
                    }
                    buffers.blend = drawBlend;
                    buffers.blend3D = engineA->getFrameBlend();
                    buffers.under3D = engineA->hasFrameUnders();
                    drawBlend = nullptr;
                }
                HB_ADD_US(HB_EMU_HIRES_US, hbHiRes);
                EP_ADD(EP_HIRES, hiRes);
                // Engine A's lines, with the 3D, are on the top screen with display swap, and on both if it changed
                buffers.screens3D = mixed ? 3 : swapped ? 1 : 2;
            }
            markHiResCapture(buffers, mixed, swapped);

            buffers.id = frameNumber;
#ifdef FRAME_CAPTURE
            // Record both screens as the 2D engine finished them
            if (FrameCapture::Frame *capture = FrameCapture::slot(FrameCapture::emuFrame)) {
                capture->emuFrame = FrameCapture::emuFrame;
                memcpy(capture->screens, buffers.framebuffer, sizeof(capture->screens));
            }
#endif

            // Add the frame to the queue
            mutex.lock();
            framebuffers.push(std::move(buffers));
            ready.store(true);
            mutex.unlock();
            EP_ADD(EP_FRAMECOPY, frameCopy);
        }
        else if (captures[capture.current].any) {
            // A frame that wasn't queued has no high-res frame taken, since taking one can wait on the GPU, so its
            // capture can't be shown in high-res; the next frame shows it at the DS's resolution instead
            dropCapture();
        }
        else if (marked.shown.load(std::memory_order_relaxed)) {
            // A frame that didn't capture keeps the last capture, for a game that shows one capture for many frames
            marked.shown.store(false, std::memory_order_relaxed);
        }

        frameNumber++;
#ifdef FRAME_CAPTURE
        FrameCapture::emuFrame++;
#endif
#ifdef FRAME_LOG_WALK
        // Hold Up through frames 10-239 after each state load, at the same emulated time every time
        if (uint32_t walk = walkFrame.load(); walk != ~0u) {
            if (walk == 10) core->input.pressKey(6);
            if (walk == 240) core->input.releaseKey(6);
            walkFrame.store(walk + 1);
        }
#endif

        // Drop the drawn buffer if the frame wasn't queued, and let the engines draw into their own buffers again
        freeFramebuffer(drawBuffer);
        drawBuffer = nullptr;
        core->gpu2D[0].setFramebuffer(nullptr);
        core->gpu2D[0].setBlendPlane(nullptr);
        core->gpu2D[1].setFramebuffer(nullptr);

        // Update the frame count to skip frames when non-zero
        // Games that show 3D on both screens draw it on one each frame and capture it to show on the other, which a
        // skipped frame leaves black or garbled, since its 2D and 3D aren't drawn; so frames aren't skipped while the
        // game captures, nor for 3 frames after its last capture, which covers games capturing every other frame
        if (frames++ >= Settings::frameskip || captureFrames)
            frames = 0;
        if (captureFrames) captureFrames--;

        // Apply cheats and stop execution in case the frontend needs to do things
        core->actionReplay.applyCheats();
        core->endFrame();
        break;

    case 262: // Last scanline
        // Clear the V-blank flags
        dispStat[0] &= ~BIT(0);
        dispStat[1] &= ~BIT(0);
        break;

#if defined(PROFILE_EMU) && defined(HEARTBEAT)
    case 96:
        // Note how far the 2D threads got by the middle of the frame
        EmuProfile::reachedMiddle = EmuProfile::sinceFrameStart(OSGetSystemTick());
        EmuProfile::draw2D[0].atMiddle = linesDone[0].load();
        EmuProfile::draw2D[1].atMiddle = linesDone[1].load();
        break;
#endif

    case 263: // End of frame
#if defined(PROFILE_EMU) && defined(HEARTBEAT)
        EmuProfile::frameStart = OSGetSystemTick();
        EmuProfile::draw2D[0] = EmuProfile::draw2D[1] = {};
#endif
        // Start the next frame
        vCount = 0;
        core->gpu2D[0].reloadRegisters();
        core->gpu2D[1].reloadRegisters();

        // Run the display FIFO this frame if it's shown or captured; on a real DS, nothing triggers its DMAs otherwise,
        // and DMAs started after this don't transfer until the next frame
        runFifo = usesFifo();
        fifoDmas = core->dma[0].armed(4);

        // Draw the frame straight into a buffer for the frontend if it won't be skipped, saving a copy at V-blank
        // Each engine gets the half it's expected to be shown in, based on the current display swap
        if (frames == 0 && !drawBuffer) {
            drawBuffer = newFramebuffer(256 * 192 * 2);
            drawSwap = (powCnt1 & BIT(15));
            core->gpu2D[0].setFramebuffer(&drawBuffer[drawSwap ? 0 : (256 * 192)]);
            core->gpu2D[1].setFramebuffer(&drawBuffer[drawSwap ? (256 * 192) : 0]);

            // With high-res 3D, engine A writes the 2D pixels it blends over 3D straight into a plane laid out like the
            // frame, which is kept for the next frame unless this one hands it over
            if (core->gpu3DRenderer.getScale() > 1) {
                if (!drawBlend) drawBlend = newFramebuffer(256 * 192 * 2);
            }
            else if (drawBlend) {
                freeFramebuffer(drawBlend);
                drawBlend = nullptr;
            }
            core->gpu2D[0].setBlendPlane(drawBlend ? &drawBlend[drawSwap ? 0 : (256 * 192)] : nullptr);
        }

        // Start the 2D threads if enabled, one per engine, on different cores where threads can be placed
        // Engine A's thread has core 0 to itself, since it also does display captures and waits on 3D
        // Otherwise stop them, since they're kept between frames
        EP_START(start);
        if (Settings::threads2D() && frames == 0) {
            if (!thread) {
                running.store(true);
                thread = new WorkerThread(WorkerThread::CORE_0, &Gpu::drawThreaded, this, 0);
                threadB = new WorkerThread(WorkerThread::CORE_2, &Gpu::drawThreaded, this, 1);
            }

            // In fast 2D mode, sync the drawing copies and send them register writes until the frame ends
            if ((fastFrame = Settings::fast2D)) {
                for (int i = 0; i < 2; i++) {
                    if (!drawers[i]) drawers[i] = new Gpu2D(core, i);
                    drawers[i]->copyRegisters(core->gpu2D[i]);
                    drawers[i]->copyOam();
                    drawers[i]->setFramebuffer(core->gpu2D[i].getFramebuffer());
                    drawers[i]->setBlendPlane(core->gpu2D[i].getBlendPlane());
#ifdef FAST2D_CHECK
                    fastTargets[i] = drawers[i]->getFramebuffer();
#endif
                    linesDone[i].store(0);
                    core->gpu2D[i].setQueue(&queues[i]);
                }
            }
            std::lock_guard<std::mutex> guard(frameMutex);
            frameActive.store(true);
            frameCond.notify_all();
        }
        else if (thread) {
            stopThreads();
        }
        EP_ADD(EP_JOIN2D, start);
        break;
    }

    // Take the scanline's pixels from the display FIFO before anything draws it
    if (vCount < 192 && runFifo)
        runFifoLine(vCount);

    // Update window flags for the next scanline
    core->gpu2D[0].updateWindows(vCount);
    core->gpu2D[1].updateWindows(vCount);

    // Signal that the next scanline should start drawing, along with the display capture settings if it's captured
    // The capture is checked again at H-blank, in case its settings changed
    // In fast 2D mode, the scanline is sent to the threads with the capture settings, since they draw behind
    if (vCount < 192 && thread) {
        bool capturing = displayCapture || (vCount == 0 && (dispCapCnt & BIT(31)));
        if (fastFrame) {
            for (int i = 0; i < 2; i++)
                queues[i].push({ Gpu2DEntry::LINE, uint8_t(i == 0 && capturing), dispCapCnt, uint32_t(vCount) });
        }
        else {
            captureCnt = capturing ? dispCapCnt : 0;
            captureDone.store(false);
            drawing.store(1);
            drawingB.store(1);
        }
    }

    for (int i = 0; i < 2; i++) {
        // Check if the current scanline matches the V-counter
        if (vCount == ((dispStat[i] >> 8) | ((dispStat[i] & BIT(7)) << 1))) {
            // Set the V-counter flag
            dispStat[i] |= BIT(2);

            // Trigger a V-counter IRQ if enabled
            if (dispStat[i] & BIT(5))
                core->interpreter[i].sendInterrupt(2);
        }
        else if (dispStat[i] & BIT(2)) {
            // Clear the V-counter flag on the next line
            dispStat[i] &= ~BIT(2);
        }

        // Clear the H-blank flag
        dispStat[i] &= ~BIT(1);
    }

    // Reschedule the task for the next scanline
    core->schedule(NDS_SCANLINE355, 355 * 6);
}

void Gpu::drawGbaThreaded() {
    while (running.load()) {
        // Wait until the next scanline should start
        SpinWait spin;
        while (drawing.load() != 1) {
            if (!running.load()) return;
            spin.pause();
        }

        // Draw the current scanline
        core->gpu2D[0].drawGbaScanline(vCount);

        // Signal that the scanline is finished
        drawing.store(0);
    }
}

void Gpu::drawThreaded(int engine) {
    if (engine == 0) HB_SET_CORE(HB_2D_CORE);
    Atomic32<int> &state = engine ? drawingB : drawing;
    SpinWait spin;
    while (running.load()) {
        // Between frames, sleep until the next one starts instead of spinning
        if (!frameActive.load()) {
            std::unique_lock<std::mutex> lock(frameMutex);
            frameCond.wait(lock, [&] { return frameActive.load() || !running.load(); });
            spin.reset();
            continue;
        }

        // In fast 2D mode, replay what the emulator sent, drawing scanlines as they come up
        if (fastFrame) {
            if (fastStep(engine)) spin.reset(); else spin.pause();
            continue;
        }

        // Otherwise, wait until the next scanline should start, and claim it unless the emulator thread already did
        int expected = 1;
        if (!state.compare_exchange_weak(expected, 2)) {
            spin.pause();
            continue;
        }
        spin.reset();

        // Draw the engine's scanline, and for engine A, the display capture that uses it, then signal that it's finished
        HB_INC(HB_2D_LINES);
        core->gpu2D[engine].drawScanline(vCount);
        if (engine) EP_INC(EC_LINES_THREAD);
        else if (captureCnt) captureDone.store(captureLine(captureCnt, vCount, core->gpu2D[0].getRawLine(), true));
        state.store(0);

        // Engine A's thread also draws engine B's scanline if its thread hasn't started it, since that one shares a core
        // with the frontend and often falls behind
        expected = 1;
        if (engine == 0 && drawingB.compare_exchange_strong(expected, 2)) {
            HB_INC(HB_2D_LINES);
            core->gpu2D[1].drawScanline(vCount);
            EP_INC(EC_LINES_THREAD);
            drawingB.store(0);
        }
    }
}

bool Gpu::fastStep(int engine) {
    // Handle an entry for the thread's engine, or for the other one if it has nothing to do, since the other thread can
    // be held up by busier threads on its core; each engine's entries are handled by one thread at a time, in order
    for (int i = 0; i < 2; i++) {
        int target = engine ^ i;
        if (queues[target].empty() || !drawerLocks[target].try_lock()) continue;
        bool handled = fastEntry(target);
        drawerLocks[target].unlock();
        if (handled) return true;
    }
    return false;
}

bool Gpu::fastEntry(int engine) {
    // Replay the next register write sent to an engine, or draw the next scanline with its drawing copy
    Gpu2DEntry entry;
    if (!queues[engine].pop(entry)) return false;
    Gpu2D *drawer = drawers[engine];
#ifdef FAST2D_CHECK
    // Debug builds stop with the details as soon as a drawing copy's framebuffer changes or a bad scanline comes in
    recentEntries[engine][recentPos[engine]++ & 7] = entry;
    auto check = [&](const char *when) {
        if (drawer->getFramebuffer() == fastTargets[engine] && (entry.type != Gpu2DEntry::LINE || entry.value < 192))
            return;
        char message[768];
        int length = __os_snprintf(message, sizeof(message), "Fast 2D check failed %s, engine %d\n"
            "framebuffer %08X, expected %08X, drawer %08X, entry type %u index %u value %u\nRecent entries:",
            when, engine, (uint32_t)drawer->getFramebuffer(), (uint32_t)fastTargets[engine], (uint32_t)drawer,
            entry.type, entry.index, entry.value);
        for (int i = 0; i < 8; i++) {
            Gpu2DEntry &e = recentEntries[engine][(recentPos[engine] + i) & 7];
            length += __os_snprintf(message + length, sizeof(message) - length, "%s %u/%u/%08X/%u", (i % 4) ? "" : "\n",
                e.type, e.index, e.mask, e.value);
        }
        OSFatal(message);
    };
    check("before");
#endif
    if (entry.type != Gpu2DEntry::LINE) {
        drawer->replay(entry);
        return true;
    }

    // Draw the scanline with the display capture settings from its start, and capture it if needed
    // Captures that can't access VRAM directly off the emulator thread are skipped
    HB_INC(HB_2D_LINES);
#if defined(PROFILE_EMU) && defined(HEARTBEAT)
    uint32_t lineStart = OSGetSystemTick(), waitStart = Heartbeat::values[HB_3D_WAIT_US];
#endif
    drawer->updateWindows(entry.value);
    drawer->drawScanline(entry.value, entry.mask);
    if (entry.index) captureLine(entry.mask, entry.value, drawer->getRawLine(), true);
#if defined(PROFILE_EMU) && defined(HEARTBEAT)
    EmuProfile::drawn2D(engine, OSGetCoreId() != (engine ? 2 : 0), lineStart, Heartbeat::values[HB_3D_WAIT_US] - waitStart,
        entry.value);
#endif
#ifdef FAST2D_CHECK
    check("after");
#endif
    linesDone[engine].store(entry.value + 1);
    return true;
}

void Gpu::noteCapture(uint32_t cnt, int line, int width, const uint8_t *dst) {
    // With high-res 3D, keep where a captured scanline went in VRAM, so engine B can tell when it shows it; only
    // captures of source A alone, a whole line wide and written directly, are kept
    CaptureFrame &frame = captures[capture.current];
    bool sourceA = !(cnt & 0x60000000) || ((cnt & 0x40000000) && (cnt & 0x1F) >= 16 && !(cnt & 0x1F00));
    if (!sourceA || width != 256 || !dst) {
        frame.rows[line] = nullptr;
        return;
    }
    frame.rows[line] = dst;
    bool from3D = (cnt & BIT(24));
    if (frame.from3D != from3D) frame.from3D = from3D;
    if (!frame.any) frame.any = true;
}

bool Gpu::captureLine(uint32_t cnt, int line, const uint32_t *rawLine, bool directOnly) {
    // Capture a scanline with the given capture settings, from engine A's output that was just drawn
    // Off the emulator thread, VRAM can only be accessed directly, so it gives up if that's not possible

    // Determine the capture size
    static const uint16_t sizes[] = { 128, 128, 256, 64, 256, 128, 256, 192 };
    const uint16_t *size = &sizes[(cnt >> 19) & 0x6];
    const uint16_t width = size[0];

    // Get the VRAM destination address for the current scanline
    uint32_t base = 0x6800000 + ((cnt & 0x00030000) >> 16) * 0x20000;
    uint32_t writeOffset = ((cnt & 0x000C0000) >> 3) + line * width * 2;

    // Get direct pointers to a scanline's VRAM if it's mapped and within a page, or null to use memory accesses
    auto linePtr = [&](uint32_t offset, bool write) -> uint8_t* {
        offset &= 0x1FFFF;
        if ((offset & 0xFFF) + width * 2 > 0x1000) return nullptr;
        return write ? core->memory.getWritePtr(0, base + offset) : core->memory.getReadPtr(0, base + offset);
    };
    uint8_t *dst = linePtr(writeOffset, true);
    if (directOnly && !dst) return false;

    // Copy the source contents to memory as a 15-bit bitmap
    switch ((cnt & 0x60000000) >> 29) { // Capture source
    case 0: { // Source A
        // Choose from 2D engine A or the 3D engine
        // In high-res mode, sample one pixel per DS column when capturing 3D
        int step = 1;
        const uint32_t *source = (cnt & BIT(24)) ? core->gpu3DRenderer.getNativeLine(line, step) : rawLine;

        // Copy a scanline to memory
        for (int i = 0; i < width; i++) {
            uint16_t color = rgb6ToRgb5(source[i * step]);
            if (dst) writeLsb<uint16_t>(&dst[i * 2], color);
            else core->memory.write<uint16_t>(0, base + ((writeOffset + i * 2) & 0x1FFFF), color);
        }
        break;
    }

    case 1: { // Source B
        // Get the VRAM source address for the current scanline, or the display FIFO's pixels
        uint32_t readOffset = ((cnt & 0x0C000000) >> 11) + line * width * 2;
        const uint16_t *fifo = (cnt & BIT(25)) ? fifoLines[line] : nullptr;
        uint8_t *src = fifo ? nullptr : linePtr(readOffset, false);
        if (directOnly && !src && !fifo) return false;

        // Copy a scanline to memory
        for (int i = 0; i < width; i++) {
            uint16_t color = fifo ? fifo[i] : src ? readLsb<uint16_t>(&src[i * 2]) :
                core->memory.read<uint16_t>(0, base + ((readOffset + i * 2) & 0x1FFFF));
            if (dst) writeLsb<uint16_t>(&dst[i * 2], color);
            else core->memory.write<uint16_t>(0, base + ((writeOffset + i * 2) & 0x1FFFF), color);
        }
        break;
    }

    default: { // Blended
        // Choose from 2D engine A or the 3D engine
        // In high-res mode, sample one pixel per DS column when capturing 3D
        int step = 1;
        const uint32_t *source = (cnt & BIT(24)) ? core->gpu3DRenderer.getNativeLine(line, step) : rawLine;

        // Get the VRAM source address for the current scanline, or the display FIFO's pixels
        uint32_t readOffset = ((cnt & 0x0C000000) >> 11) + line * width * 2;
        const uint16_t *fifo = (cnt & BIT(25)) ? fifoLines[line] : nullptr;
        uint8_t *src = fifo ? nullptr : linePtr(readOffset, false);
        if (directOnly && !src && !fifo) return false;

        // Build a table of blended color channels for the current blending factors, indexed by the two sources
        uint8_t eva = std::min((cnt >> 0) & 0x1F, 16U);
        uint8_t evb = std::min((cnt >> 8) & 0x1F, 16U);
        if (blendFactors != ((eva << 8) | evb)) {
            blendFactors = (eva << 8) | evb;
            for (int c1 = 0; c1 < 32; c1++)
                for (int c2 = 0; c2 < 32; c2++)
                    blendTable[(c1 << 5) | c2] = std::min((c1 * eva + c2 * evb + 8) / 16, 31);
        }

        // Copy a scanline to memory
        for (int i = 0; i < width; i++) {
            // Get colors from the two sources
            uint16_t c1 = rgb6ToRgb5(source[i * step]);
            uint16_t c2 = fifo ? fifo[i] : src ? readLsb<uint16_t>(&src[i * 2]) :
                core->memory.read<uint16_t>(0, base + ((readOffset + i * 2) & 0x1FFFF));
            if (!(c2 & BIT(15))) c2 = 0;

            // Blend the color values
            uint8_t r = blendTable[((c1 << 5) & 0x3E0) | ((c2 >> 0) & 0x1F)];
            uint8_t g = blendTable[((c1 >> 0) & 0x3E0) | ((c2 >> 5) & 0x1F)];
            uint8_t b = blendTable[((c1 >> 5) & 0x3E0) | ((c2 >> 10) & 0x1F)];

            uint16_t color = BIT(15) | (b << 10) | (g << 5) | r;
            if (dst) writeLsb<uint16_t>(&dst[i * 2], color);
            else core->memory.write<uint16_t>(0, base + ((writeOffset + i * 2) & 0x1FFFF), color);
        }
        break;
    }}

    if (core->gpu3DRenderer.getScale() > 1) noteCapture(cnt, line, width, dst);
    return true;
}

bool Gpu::usesFifo() {
    // Check if engine A shows the display FIFO, or display capture takes it as source B
    if (((core->gpu2D[0].readDispCnt() >> 16) & 0x3) == 3) return true;
    return (dispCapCnt & BIT(25)) && ((dispCapCnt >> 29) & 0x3) != 0;
}

void Gpu::runFifoLine(int line) {
    // Give a scanline its pixels from the display FIFO, which the display reads one at a time, whatever was last written
    // to each place in the ring; DMA is requested every 8 pixels, and on a real DSi its writes land between reading
    // pixels 8n + 2 and 8n + 3
    // A real DS does this across the scanline, which only differs from doing it all at once if the CPU writes the FIFO
    // or changes its DMA during the scanline
    uint16_t *out = fifoLines[line];
    for (int x = 0, request = 0; x < 256; x++) {
        if (request < 32 && request * 8 <= x + 5) {
            core->dma[0].transferNow(4, fifoDmas);
            if (core->dsiMode) core->ndma[0].transferNow(0x9);
            request++;
        }
        out[x] = dispFifo[fifoRead];
        fifoRead = (fifoRead + 1) & 0xF;
    }
}

void Gpu::enterGbaMode() {
    // Stop the NDS 2D threads, since they're kept between frames but GBA mode has its own, and drop any frame in progress
    stopThreads();
    frameActive.store(false);
    fastFrame = false;
    drawing.store(0);
    drawingB.store(0);
    for (int i = 0; i < 2; i++)
        core->gpu2D[i].setQueue(nullptr);

    // Start a new frame if the scanline is past where GBA mode would ever start one
    if (vCount >= 228) {
        vCount = 0;
        core->gpu2D[0].reloadRegisters();
    }
}

void Gpu::stopThreads() {
    // Stop the 2D threads and wake them if they're sleeping, then wait for them to finish
    {
        std::lock_guard<std::mutex> guard(frameMutex);
        running.store(false);
        frameCond.notify_all();
    }
    for (WorkerThread **worker : { &thread, &threadB }) {
        if (!*worker) continue;
        (*worker)->join();
        delete *worker;
        *worker = nullptr;
    }
}

void Gpu::writeDispStat(bool cpu, uint16_t mask, uint16_t value) {
    // Write to one of the DISPSTAT registers
    mask &= 0xFFB8;
    dispStat[cpu] = (dispStat[cpu] & ~mask) | (value & mask);
}

void Gpu::writeDispCapCnt(uint32_t mask, uint32_t value) {
    // Write to the DISPCAPCNT register
    mask &= 0xEF3F1F1F;
    dispCapCnt = (dispCapCnt & ~mask) | (value & mask);
}

void Gpu::writeDispMmemFifo(uint32_t mask, uint32_t value) {
    // Write pixels to the display FIFO; a byte goes in both halves of a pixel, and writing the top byte moves on 2 pixels
    for (int i = 0; i < 2; i++) {
        uint16_t half = mask >> (i * 16);
        uint16_t data = value >> (i * 16);
        if (half == 0xFFFF)
            dispFifo[(fifoWrite + i) & 0xF] = data;
        else if (half & 0xFF)
            dispFifo[(fifoWrite + i) & 0xF] = (data & 0xFF) * 0x0101;
    }
    if (mask & 0xFF000000)
        fifoWrite = (fifoWrite + 2) & 0xF;
}

void Gpu::pushDispFifo(uint16_t value) {
    // Add a single pixel to the display FIFO, as DMA does with half-words
    dispFifo[fifoWrite] = value;
    fifoWrite = (fifoWrite + 1) & 0xF;
}

void Gpu::writePowCnt1(uint16_t mask, uint16_t value) {
    // Write to the POWCNT1 register
    mask &= 0x820F;
    powCnt1 = (powCnt1 & ~mask) | (value & mask);
}
