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

#include <atomic>
#include <cstdint>
#include <condition_variable>
#include <thread>

#include "gpu_2d.h"
#include "../worker_thread.h"
#include <mutex>
#include <queue>

#include "../defines.h"
#include "../atomic.h"

// On Wii U, check that fast 2D drawing copies keep the framebuffer they were given, and stop with the details if not,
// to catch a rare crash where one was overwritten; it costs a pointer check per scanline
#ifndef NO_FAST2D_CHECK
#define FAST2D_CHECK
#endif

class Core;

class Gpu {
    friend class Core;
public:
    Gpu(Core *core);
    ~Gpu();

    void init();
    void enterGbaMode();
    void saveState(FILE *file);
    void loadState(FILE *file, uint32_t version);

    bool getFrame(uint32_t *out, bool gbaCrop, uint32_t **hiRes3D = nullptr, int *screens3D = nullptr,
        uint32_t **packed = nullptr, int *shift3D = nullptr);
    uint32_t frameNumber = 0; // Frames finished, counting ones that weren't queued, to number frames
    uint32_t lastFrameId = 0; // The number of the frame getFrame last gave
    bool frontendGhosting = false; // Whether the caller averages frames itself for ghosting, so getFrame doesn't
    int frontendUpscale = -1; // Whether getFrame upscales frames, or -1 to do it with high-res 3D
    uint32_t *newHiRes3D();
    static void freeHiRes3D(uint32_t *buffer);
    static uint32_t *shareHiRes3D(uint32_t *buffer);
    static uint32_t rgb5ToRgb8(uint32_t color);
    static uint32_t rgb6ToRgb8(uint32_t color);
    void invalidate3D() { dirty3D |= BIT(0); }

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
        int screens3D = 0; // The screens engine A's lines went to, so the high-res 3D goes over them: bit 0 for the top
        int shift3D = 0; // How many DS pixels across the high-res 3D frame is read, for a scrolled 3D layer
        uint32_t id = 0; // The frame's number
    };

    std::queue<Buffers> framebuffers;
    uint32_t *drawBuffer = nullptr;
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
    bool usesFifo();
    void runFifoLine(int line);
};
