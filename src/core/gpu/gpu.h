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

#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <condition_variable>
#include <thread>

#include "gpu_2d.h"
#include "../worker_thread.h"
#include <mutex>
#include <queue>
#include <vector>

#include "../defines.h"
#include "../atomic.h"

// On Wii U, check that fast 2D drawing copies keep the framebuffer they were given, and stop with the details if not,
// to catch a rare crash where one was overwritten; it costs a pointer check per scanline
#ifndef NO_FAST2D_CHECK
#define FAST2D_CHECK
#endif

class Core;

// A capture's high-res 3D frame, for pixels another screen shows from it, which getFrame hands over with bit 27 set
// on them; for a capture of engine A's output, only pixels that showed 3D there are, which source has with bit 26
// Engine A can show it too, scaled or rotated by an affine background: those pixels have bit 29 instead, and all came
// from pixels that showed 3D, so each reads the high-res frame where its line's entry in lines puts it; with bit 28
// too, a pixel blends that over the high-res 3D frame in place of its 2D pixel
struct CaptureOut {
    bool tiled = false;
    uint32_t *hiRes = nullptr; // Freed with freeHiRes3D, like source
    int shift = 0; // How many DS pixels across the high-res frame is read
    uint16_t fade = 0; // The master brightness of the screen showing it, see Gpu::fadeLevel
    uint32_t *source = nullptr; // The frame engine A's output was in, or null if every pixel came from 3D
    int sourceHalf = 0; // Which half of the source frame has engine A's lines: 0 for the top
    bool shown = false; // Whether the other screen has pixels with bit 27
    bool affine = false; // Whether engine A's screen has pixels with bit 29
    int affineHalf = 0; // Which half of the frame has engine A's lines then
    std::vector<CaptureLine> lines; // Only affine captures carry scanline parameters
#ifdef CAPTURE_DUMP
    uint32_t dumpReason = 0; // Debug: which conditions handing over a capture had for the frame, see markHiResCapture
#endif
};

class Gpu {
    friend class Core;
public:
    Gpu(Core *core);
    ~Gpu();

    void init();
    void enterGbaMode();
    void saveState(FILE *file);
    void loadState(FILE *file, uint32_t version);

    bool frameReady() const { return ready.load(); }
    bool getFrame(uint32_t *out, bool gbaCrop, uint32_t **hiRes3D = nullptr, int *screens3D = nullptr,
        uint32_t **packed = nullptr, int *shift3D = nullptr, CaptureOut *captured = nullptr);
    uint32_t frameNumber = 0; // Frames finished, counting ones that weren't queued, to number frames
    uint32_t lastFrameId = 0; // The number of the frame getFrame last gave
    bool acceptsTiled3D = false; // Only the GX2 frontend consumes tiled frames
    bool lastHiResTiled = false;
    uint16_t lastFade3D = 0; // The master brightness the last frame's high-res 3D is shown with, see fadeLevel
#ifdef FRAME_LOG_WALK
    std::atomic<uint32_t> walkFrame{~0u}; // Frames since the last state load, which walk builds hold Up through
#endif
    uint16_t lastBlend3D = 0; // The blend factors of its pixels with bit 28, EVA in the low byte and EVB in the high one
    bool lastUnder3D = false; // Whether it has pixels with bit 24, which blended 3D over 2D
    bool lastHiResOnGpu = false; // The last high-res frame is ready for texture sampling without a CPU flush
    bool frontendGhosting = false; // Whether the caller averages frames itself for ghosting, so getFrame doesn't
    int frontendUpscale = -1; // Whether getFrame upscales frames, or -1 to do it with high-res 3D
    // A tiled frame carries its own native packed image for scanlines and thumbnails.
    static constexpr int maxHiResPixels = 256 * 192 * 4 * 4;
    static uint32_t *nativeImage(uint32_t *frame) { return frame + maxHiResPixels; }
    uint32_t *newHiRes3D();

    static constexpr uint8_t fadeLevel(uint8_t level, uint16_t fade) {
        // Apply master brightness to a 6-bit color level, as its mode in the top 2 bits and a factor from 1 to 16, or 0
        // for none
        int factor = fade & 0x1F;
        return (fade & BIT(14)) ? (level + (63 - level) * factor / 16) : (level - level * factor / 16);
    }

    static uint32_t blendColor(uint32_t top, uint32_t below, uint16_t factors) {
        // Alpha blend two packed colors as the 2D engine does, with EVA in the low byte of the factors and EVB in the high
        uint32_t eva = factors & 0xFF, evb = factors >> 8, color = 0;
        for (int shift = 0; shift < 18; shift += 6)
            color |= std::min((((top >> shift) & 0x3F) * eva + ((below >> shift) & 0x3F) * evb) / 16, 63U) << shift;
        return color;
    }

    static uint32_t blend3DColor(uint32_t color3D, uint32_t below) {
        // Alpha blend a packed 3D color over a packed 2D one by the 3D color's alpha, as the 2D engine blends 3D pixels,
        // or give the 2D color where the 3D color has no alpha, as there's no 3D pixel there
        if (!(color3D & 0xFC0000)) return below;
        uint32_t eva = ((color3D >> 18) & 0x3F) + 1, evb = 64 - eva, color = 0;
        for (int shift = 0; shift < 18; shift += 6)
            color |= std::min((((color3D >> shift) & 0x3F) * eva + ((below >> shift) & 0x3F) * evb) / 64, 63U) << shift;
        return color;
    }

    uint32_t *takeBlendPlane() {
        // Take the last frame's plane of 2D pixels blended over its high-res 3D, on pixels with bit 28, as packed colors
        // with nothing above bit 17, freed with freeHiRes3D; it's laid out like the frame, and null when it has none
        uint32_t *plane = blendPlane;
        blendPlane = nullptr;
        return plane;
    }

    static uint32_t fadeColor(uint32_t color, uint16_t fade) {
        // Apply master brightness to a packed color, dropping its other bits
        return (fadeLevel((color >> 12) & 0x3F, fade) << 12) | (fadeLevel((color >> 6) & 0x3F, fade) << 6) |
            fadeLevel(color & 0x3F, fade);
    }

    static void freeHiRes3D(uint32_t *buffer);
    static size_t pooledFrameBytes(int &count); // Freed framebuffers kept for reuse, for the About screen
    static uint32_t *shareHiRes3D(uint32_t *buffer);
    static uint32_t rgb5ToRgb8(uint32_t color);
    static uint32_t rgb6ToRgb8(uint32_t color);
#ifdef CAPTURE_DUMP
    static int sharedUsed();
#endif

    // Get the 2D engine whose palette or VRAM an ARM9 address is in, as a bit for each, or 0 if it's in neither
    // LCDC VRAM counts as engine A's, since its VRAM display and display capture use it
    static uint8_t displayEngines(uint32_t address) {
        switch ((address >> 24) & 0xF) {
            case 0x5: return (address & 0x400) ? 2 : 1;
            case 0x6: return (((address >> 21) & 0x5) == 0x1) ? 2 : 1;
            default: return 0;
        }
    }

    void changeScale3D(int scale);
    void invalidate3D() { dirty3D |= BIT(0); }
    bool marksCapture() { return capture.mark; }

    const uint32_t *vramSource(const uint8_t *base, int line) {
        // Engine A can be displaying the bank it last wrote two captures ago.
        if (!base || base != older.base) return nullptr;
        return older.source + (older.sourceHalf * 192 + line) * 256;
    }

    bool affineCapture(const uint8_t *base, const uint32_t **source) {
        // For engine A: get whether a direct color bitmap starting at base in VRAM is the last capture, every scanline
        // where it went, and give the half of its source frame with engine A's lines, or null if every pixel was 3D
        if (!capture.mark || !capture.whole || !base || base != captures[capture.current ^ 1].rows[0]) return false;
        *source = capture.source ? &capture.source[capture.sourceHalf * 256 * 192] : nullptr;
        return true;
    }

    uint32_t captureTag(int line, int x, const uint8_t *row) {
        // Get the tag for engine B pixels from a run of VRAM starting at row, drawn from X across this scanline, if it's
        // where the last capture put this scanline's pixels from there on; the high-res frame shows those pixels
        const uint8_t *captured = captures[capture.current ^ 1].rows[line];
        if (!row || !captured || uintptr_t(row) != uintptr_t(captured) + x * 2) return 0;
        if (!marked.shown.load(std::memory_order_relaxed))
            marked.shown.store(true, std::memory_order_relaxed);
        return BIT(27);
    }

    void gbaScanline240();
    void gbaScanline308();
    void scanline256();
    void scanline355();

    uint16_t readDispStat(bool cpu) { return dispStat[cpu]; }
    uint16_t readVCount() { return vCount; }
    uint32_t readDispCapCnt() { return dispCapCnt; }
    uint16_t readPowCnt1() { return powCnt1; }
    const uint16_t *getFifoLine(int line) { return fifoLines[line]; }

    void writeDispStat(bool cpu, uint16_t mask, uint16_t value);
    void writeDispCapCnt(uint32_t mask, uint32_t value);
    void writeDispMmemFifo(uint32_t mask, uint32_t value);
    void pushDispFifo(uint16_t value);
    void writePowCnt1(uint16_t mask, uint16_t value);

private:
    Core *core;

    struct Buffers {
        uint32_t *framebuffer = nullptr;
        uint32_t *hiRes3D = nullptr;
        bool hiResOnGpu = false;
        bool tiled = false;
        int screens3D = 0; // The screens engine A's lines went to, so the high-res 3D goes over them: bit 0 for the top
        uint16_t fade3D = 0; // Engine A's master brightness, which the 3D pixels have but the high-res 3D frame doesn't
        uint32_t *blend = nullptr; // The 2D pixels engine A blended over 3D on pixels with bit 28, laid out like the frame
        uint16_t blend3D = 0; // Their blend factors, see lastBlend3D
        bool under3D = false; // Whether it has pixels with bit 24, whose 2D pixels are in it too
        int shift3D = 0; // How many DS pixels across the high-res 3D frame is read, for a scrolled 3D layer
        CaptureOut captured; // The high-res 3D of a capture the other screen shows, on pixels with bit 27
        uint32_t id = 0; // The frame's number
    };

    std::queue<Buffers> framebuffers;
    uint32_t *drawBuffer = nullptr;
    uint32_t *blendPlane = nullptr; // The last frame's plane of blended 2D pixels, until the caller takes it
    uint32_t *drawBlend = nullptr; // The plane engine A writes them into while drawing into drawBuffer, laid out like it
    bool drawSwap = false;
    uint32_t lineSwaps[6] = {}; // The display swap each visible line was sent out with, since it can change mid-frame
    std::atomic<bool> ready;
    std::mutex mutex;

    std::atomic<bool> running;
    Atomic32<int> drawing;
    WorkerThread *thread = nullptr;

    // On NDS, engine B has a thread of its own, so the engines are drawn in parallel
    // The threads are kept between frames, sleeping while no frame is being drawn
    Atomic32<int> drawingB;
    WorkerThread *threadB = nullptr;
    std::atomic<bool> frameActive;

    // The display capture settings for engine A's thread to capture the current scanline with, or 0 if not captured
    uint32_t captureCnt = 0;
    std::atomic<bool> captureDone;

    // In fast 2D mode, the threads draw with copies of the engines, replaying register writes behind the emulator
    // instead of keeping in step with it, so video memory can be read later than it should be
    bool fastFrame = false;
    Gpu2D *drawers[2] = {};
#ifdef FAST2D_CHECK
    uint32_t *fastTargets[2] = {}; // What each drawing copy's framebuffer should be this frame
    Gpu2DEntry recentEntries[2][8] = {};
    int recentPos[2] = {};
#endif
    Gpu2DQueue queues[2];
    std::mutex drawerLocks[2];
    std::atomic<int> linesDone[2];
    std::mutex frameMutex;
    std::condition_variable frameCond;

    int frames = 0;
    int captureFrames = 0; // Frames left that are drawn even when skipping, after a display capture
    bool gbaBlock = true;
    bool displayCapture = false;
    uint8_t dirty3D = 0;

    uint16_t dispStat[2] = {};
    uint16_t vCount = 0;
    uint32_t dispCapCnt = 0;
    uint8_t blendTable[32 * 32];
    uint16_t blendFactors = 0xFFFF;
    uint16_t powCnt1 = 0;

    // The main memory display FIFO, a ring of 16 pixels that the display keeps reading from even if nothing new was
    // written, and the pixels it gave each visible scanline, which engine A shows in display mode 3 and can capture
    uint16_t dispFifo[16] = {};
    uint8_t fifoRead = 0;
    uint8_t fifoWrite = 0;
    bool runFifo = false;
    uint8_t fifoDmas = 0; // The DMA channels waiting for it when the frame started, the only ones it starts
    uint16_t fifoLines[192][256] = {};

    static uint16_t rgb6ToRgb5(uint32_t color);

    void drawGbaThreaded();
    void drawThreaded(int engine);
    void stopThreads();
    bool fastStep(int engine);
    bool fastEntry(int engine);
    bool captureLine(uint32_t cnt, int line, const uint32_t *rawLine, bool directOnly);
    void markHiResCapture(Buffers &buffers, bool mixed, bool swapped);
    void discardFrames();
    void dropCapture();
    void noteCapture(uint32_t cnt, int line, int width, const uint8_t *dst);
    bool usesFifo();
    void runFifoLine(int line);

    // With high-res 3D, games that show 3D on both screens draw it on one screen at a time, capturing it to show on the
    // other screen while the 3D engine draws the next; so captures don't show at native size there, each frame's
    // captured scanlines keep where they went in VRAM, and the high-res 3D frame of their frame is kept; engine B
    // pixels from those rows, shown where they were captured, show that high-res frame
    // These are last in the class so the rest keeps its place, and each part is written by one thread, padded apart so
    // the threads on other cores reading it don't lose their cached copies whenever another part is written
    struct CaptureFrame {
        const uint8_t *rows[192] = {}; // Where each scanline was captured to, written by the thread that captures
        bool from3D = false; // Whether the capture was of the 3D engine's output, or else engine A's
        bool any = false;
        uint8_t padding[64] = {};
    };
    uint8_t capturePadding[64] = {};
    CaptureFrame captures[2]; // The one being written this frame, then the last one, which engine B reads
    void clearCapture(CaptureFrame &frame);
    struct {
        bool mark = false; // Whether engine B tags pixels showing the last capture's 3D, see captureTag
        int current = 0; // The capture being written this frame; the other is the last one
        bool tiled = false;
        uint32_t *hiRes = nullptr; // The last capture's high-res 3D frame
        int shift = 0; // How many DS pixels across that frame is read
        uint32_t *source = nullptr; // For a capture of engine A's output, the frame with that output, or null for 3D
        int sourceHalf = 0; // Which half of that frame has engine A's lines
        bool whole = false; // Whether its 192 scanlines went one after another, so it's a 256x192 direct color bitmap
        const uint8_t *vram = nullptr; // Bank displayed while capturing engine A's layers into it
        bool onGpu = false;
        uint8_t padding[64] = {};
    } capture; // Written by the emulator at the end of each frame
    // With alternating banks, engine A reads its capture from two frames ago and B reads the last one.
    struct VramCapture {
        const uint8_t *base = nullptr;
        uint32_t *hiRes = nullptr, *source = nullptr;
        int sourceHalf = 0, shift = 0;
        bool tiled = false, onGpu = false;
    } older;
    struct {
        std::atomic<bool> shown{false}; // Whether engine B showed the last capture this frame
        uint8_t padding[64] = {};
    } marked; // Written by engine B's thread
};
