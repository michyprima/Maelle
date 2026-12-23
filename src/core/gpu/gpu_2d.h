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
#include <cstdio>
#include <thread>

#include "../worker_thread.h"

class Core;

// Where an affine background read a display capture on a scanline, in 256ths of a DS pixel: its first pixel read at x and
// y, and each pixel across moves the place read by pa and pc, as each line down does by pb and pd
struct CaptureLine {
    int32_t x = 0, y = 0;
    int16_t pa = 0, pb = 0, pc = 0, pd = 0;
    bool used = false; // Whether the line showed any of the capture's 3D
};

// A register write or a scanline to draw, for a drawing copy of an engine to replay in fast 2D mode
struct Gpu2DEntry {
    enum Type : uint8_t {
        DISPCNT, BGCNT, BGHOFS, BGVOFS, BGPA, BGPB, BGPC, BGPD, BGX, BGY, WINH, WINV,
        WININ, WINOUT, MOSAIC, BLDCNT, BLDALPHA, BLDY, MASTER_BRIGHT, OAM, LINE
    };

    Type type;
    uint8_t index; // The background or window, for OAM the write's size, or for scanlines, whether the display capture takes it
    uint32_t mask; // For OAM, the offset in the engine's OAM; for scanlines, the display capture settings at its start
    uint32_t value; // For scanlines, which one
};

// A queue of entries from the emulator thread to one drawing thread
class Gpu2DQueue {
public:
    void push(const Gpu2DEntry &entry) {
        // Wait for room if the drawing thread is far behind
        uint32_t end = tail.load(std::memory_order_relaxed);
        SpinWait spin;
        while (end - head.load(std::memory_order_acquire) >= SIZE) {
            EP_START_EMU(wait);
            spin.pause();
            EP_ADD_EMU(EP_QUEUE2D, wait);
        }
        entries[end % SIZE] = entry;
        tail.store(end + 1, std::memory_order_release);
    }

    bool pop(Gpu2DEntry &entry) {
        uint32_t start = head.load(std::memory_order_relaxed);
        if (start == tail.load(std::memory_order_acquire)) return false;
        entry = entries[start % SIZE];
        head.store(start + 1, std::memory_order_release);
        return true;
    }

    bool empty() { return head.load(std::memory_order_acquire) == tail.load(std::memory_order_acquire); }

private:
    static const uint32_t SIZE = 4096;
    Gpu2DEntry entries[SIZE];
    std::atomic<uint32_t> head{0}, tail{0};
};

class Gpu2D {
public:
    Gpu2D(Core *core, bool engine);
    void saveState(FILE *file);
    void loadState(FILE *file, uint32_t version);

    void reloadRegisters();
    void updateWindows(int line);
    void drawGbaScanline(int line);
    void drawScanline(int line);
    void drawScanline(int line, uint32_t capCnt);

    // In fast 2D mode, register writes are also sent to a drawing copy, which is synced at the start of each frame
    void setQueue(Gpu2DQueue *queue) { this->queue = queue; }
    void copyRegisters(const Gpu2D &other);
    void replay(const Gpu2DEntry &entry);

    // OAM can change between scanlines, as games show more objects by rewriting it as the screen is drawn, so a drawing
    // copy reads its own OAM, taken at the start of each frame and kept up to date by the writes made during it
    void copyOam();
    void writeOam(uint32_t offset, uint8_t size, uint32_t value) {
        if (queue) queue->push({ Gpu2DEntry::OAM, size, offset, value });
    }

    uint32_t *getFramebuffer() { return framebuffer; }
    int get3DShift() { return frameShiftSet ? frameShift3D : 0; }
    uint16_t getFrameFade() { return frameFade; }
    uint16_t get3DFade() { return frameFade ? frameFade : markBright; }
    bool brightens3D() { return markBright; }
    uint16_t getFrameBlend() { return frameBlend; }
    bool hasFrameBlends() { return frameBlends; }
    bool hasFrameUnders() { return frameUnders; }
    bool hasBlendLine(int line) { return blendLines[line]; }
    void setBlendPlane(uint32_t *plane) { blendPlane = plane; }
    uint32_t *getBlendPlane() { return blendPlane; }
    int getVramLines() { return vramLines; }
    const uint8_t *getVramDisplay() { return vramDisplay; }
    bool hasCaptureLines() { return frameCaptures; }
    const CaptureLine *getCaptureLines() { return captureLines; }
    void setFramebuffer(uint32_t *buffer) { framebuffer = buffer ? buffer : ownFramebuffer; }
    uint32_t *getRawLine() { return layers[0]; }

    uint32_t readDispCnt() { return dispCnt; }
    uint16_t readBgCnt(int bg) { return bgCnt[bg]; }
    uint16_t readWinIn() { return winIn; }
    uint16_t readWinOut() { return winOut; }
    uint16_t readBldCnt() { return bldCnt; }
    uint16_t readBldAlpha() { return bldAlpha; }
    uint16_t readMasterBright() { return masterBright; }

    void writeDispCnt(uint32_t mask, uint32_t value);
    void writeBgCnt(int bg, uint16_t mask, uint16_t value);
    void writeBgHOfs(int bg, uint16_t mask, uint16_t value);
    void writeBgVOfs(int bg, uint16_t mask, uint16_t value);
    void writeBgPA(int bg, uint16_t mask, uint16_t value);
    void writeBgPB(int bg, uint16_t mask, uint16_t value);
    void writeBgPC(int bg, uint16_t mask, uint16_t value);
    void writeBgPD(int bg, uint16_t mask, uint16_t value);
    void writeBgX(int bg, uint32_t mask, uint32_t value);
    void writeBgY(int bg, uint32_t mask, uint32_t value);
    void writeWinH(int win, uint16_t mask, uint16_t value);
    void writeWinV(int win, uint16_t mask, uint16_t value);
    void writeWinIn(uint16_t mask, uint16_t value);
    void writeWinOut(uint16_t mask, uint16_t value);
    void writeMosaic(uint16_t mask, uint16_t value);
    void writeBldCnt(uint16_t mask, uint16_t value);
    void writeBldAlpha(uint16_t mask, uint16_t value);
    void writeBldY(uint8_t value);
    void writeMasterBright(uint16_t mask, uint16_t value);

private:
    Core *core;
    bool engine;
    Gpu2DQueue *queue = nullptr;

    uint32_t bgVramAddr, objVramAddr;
    uint8_t *palette, *oam;
    uint8_t ownOam[0x400] = {};
    uint8_t **extPalettes;

    uint32_t ownFramebuffer[256 * 192] = {};
    uint32_t *framebuffer = ownFramebuffer;
    bool objWindow[256] = {};

    // Each object's first 2 attributes when its lines were last worked out, which pass draws it (0 for none, 1 for the
    // object window, 2 for the layers), and its first line and height on the screen; all zero attributes are an 8x8
    // object at the top, drawn with the layers
    uint32_t objAttrs[128] = {};
    uint8_t objPass[128] = { 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2,
        2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2,
        2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2,
        2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2 };
    int16_t objTop[128] = {};
    uint8_t objHeight[128] = { 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8,
        8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8,
        8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8,
        8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8 };

    uint32_t layers[2][256] = {};
    int8_t priorities[2][256] = {};
    int8_t blendBits[2][256] = {};
    uint8_t winMasks[256] = {};

    int internalX[2] = {};
    int internalY[2] = {};
    bool winHFlip[2] = {};
    bool winVFlag[2] = {};
    bool nativeLine3D = false; // Whether the line being drawn has the 3D layer scrolled unlike the frame's first
    int frameShift3D = 0; // The frame's 3D scroll, as a signed offset the high-res 3D frame is moved by
    bool frameShiftSet = false; // Whether a line of the frame has drawn 3D yet
    uint16_t frameFade = 0; // The master brightness of the frame's first line, which the high-res 3D is faded by

    // With high-res 3D and no master brightness, engine A's 3D pixels that BLDCNT brightens or darkens keep their 3D mark,
    // and the high-res 3D is faded the same way instead, as master brightness does it; that takes one brightness for the
    // whole frame, so on such a frame 3D pixels that get another one, or none, are left at the DS's resolution
    uint16_t frameBright = 0; // The brightness the frame's first line gives 3D pixels, in master brightness's form
    uint16_t lineBright = 0; // The line being drawn's
    uint16_t markBright = 0; // The brightness 3D pixels keep their marks with this frame, or 0 if none do

    // With high-res 3D, engine A's pixels that alpha blend a 2D pixel over 3D keep their native color, marked with bit 28,
    // and the 2D pixel goes in a plane of its own, so the frontend can blend it over the high-res 3D instead; that takes
    // one pair of blend factors for the whole frame, so lines with others are left at the DS's resolution
    bool markBlends = false; // Whether the line being drawn marks such pixels
    bool markPlane = false; // Whether it can mark pixels with a 2D pixel in the plane at all, with any blend factors
    bool lineBlends = false; // Whether it has any yet
    uint16_t frameBlend = 0; // The frame's first line's blend factors, EVA in the low byte and EVB in the high one
    bool frameBlends = false; // Whether any line of the frame has marked pixels
    bool frameUnders = false; // Whether any of them blended 3D over 2D, with bit 24
    bool blendLines[192] = {}; // The lines that have them, whose 2D pixels are in blendPlane
    uint32_t *blendPlane = nullptr; // Where the 2D pixels of each line go, as packed colors, or null for none

    // With high-res 3D, engine A's pixels that show the last display capture's 3D through an affine background are marked
    // with bit 29, and each line with them keeps where the background read the capture, see CaptureOut
    int vramLines = 0; // Initial lines tagged with the older capture's 3D marks
    const uint8_t *vramDisplay = nullptr; // A whole VRAM display whose capture source is in blendPlane
    bool frameCaptures = false; // Whether any line of the frame has them
    CaptureLine captureLines[192];

    uint32_t dispCnt = 0;
    uint16_t bgCnt[4] = {};
    uint16_t bgHOfs[4] = {};
    uint16_t bgVOfs[4] = {};
    // The rotation and scaling parameters start as the identity like on hardware, which homebrew can rely on
    int16_t bgPA[2] = { 0x100, 0x100 };
    int16_t bgPB[2] = {};
    int16_t bgPC[2] = {};
    int16_t bgPD[2] = { 0x100, 0x100 };
    int32_t bgX[2] = {};
    int32_t bgY[2] = {};
    uint16_t winX1[2] = {};
    uint16_t winX2[2] = {};
    uint16_t winY1[2] = {};
    uint16_t winY2[2] = {};
    uint16_t winIn = 0;
    uint16_t winOut = 0;
    uint16_t bldCnt = 0;
    uint16_t mosaic = 0;
    uint16_t bldAlpha = 0;
    uint8_t bldY = 0;
    uint16_t masterBright = 0;

    static uint32_t rgb5ToRgb6(uint32_t color);

    void drawLayers(int line);
    template <bool keep3D, bool under3D> NO_INLINE void blendLayers(uint32_t *blendRow, uint32_t *overRow);
    void skipLayers();
    void calcWinMasks(int line, int width);
    void drawBgPixel(int bg, int line, int x, uint32_t pixel);
    void drawObjPixel(int line, int x, uint32_t pixel, int8_t priority);
    template <bool windows, bool is3D, bool topOnly> void insertBgLine(int bg, const uint32_t *pixels, int width, int step);
    template <bool is3D> void drawBgLine(int bg, const uint32_t *pixels, int width, int step);

    template <bool gbaMode> void drawText(int bg, int line);
    template <bool gbaMode> void drawAffine(int bg, int line);
    void drawExtended(int bg, int line);
    bool affineCapture(int bg, int line, uint32_t dataBase, int sizeX, const uint32_t **captured);
    void noteCaptureLine(int bg, int line);
    void endExtended(int bg);
    void drawExtendedGba(int bg, int line);
    void drawLarge(int bg, int line);
    template <bool gbaMode> void drawObjects(int line, bool window);
};
