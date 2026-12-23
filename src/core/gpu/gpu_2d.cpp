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

#include <cstring>
#include "../core.h"
#include "../emu_profile.h"

// Master brightness has two modes and 16 nonzero factors. Share the same rows
// between both engines and the VRAM display path, which uses only even levels.
static const uint8_t *fadeLevels(uint16_t fade) {
    struct Table {
        uint8_t rows[32][64] = {};
        constexpr Table() {
            for (int i = 0; i < 32; i++)
                for (int level = 0; level < 64; level++)
                    rows[i][level] = Gpu::fadeLevel(level, (i < 16 ? 0x4000 : 0x8000) | ((i & 15) + 1));
        }
    };
    static constexpr Table table;
    return table.rows[((fade >> 11) & 16) + (fade & 31) - 1];
}

Gpu2D::Gpu2D(Core *core, bool engine): core(core), engine(engine) {
    // Set up 2D GPU engine A or B
    bgVramAddr = 0x6000000 + engine * 0x200000;
    objVramAddr = 0x6400000 + engine * 0x200000;
    palette = core->memory.palette + engine * 0x400;
    oam = core->memory.oam + engine * 0x400;
    extPalettes = engine ? core->memory.engBExtPal : core->memory.engAExtPal;
}

void Gpu2D::saveState(FILE *file) {
    // Write state data to the file
    fwrite(winHFlip, sizeof(bool), sizeof(winHFlip) / sizeof(bool), file);
    fwrite(winVFlag, sizeof(bool), sizeof(winVFlag) / sizeof(bool), file);
    fwrite(&dispCnt, sizeof(dispCnt), 1, file);
    fwrite(bgCnt, 2, sizeof(bgCnt) / 2, file);
    fwrite(bgHOfs, 2, sizeof(bgHOfs) / 2, file);
    fwrite(bgVOfs, 2, sizeof(bgVOfs) / 2, file);
    fwrite(bgPA, 2, sizeof(bgPA) / 2, file);
    fwrite(bgPB, 2, sizeof(bgPB) / 2, file);
    fwrite(bgPC, 2, sizeof(bgPC) / 2, file);
    fwrite(bgPD, 2, sizeof(bgPD) / 2, file);
    fwrite(bgX, 4, sizeof(bgX) / 4, file);
    fwrite(bgY, 4, sizeof(bgY) / 4, file);
    fwrite(winX1, 2, sizeof(winX1) / 2, file);
    fwrite(winX2, 2, sizeof(winX2) / 2, file);
    fwrite(winY1, 2, sizeof(winY1) / 2, file);
    fwrite(winY2, 2, sizeof(winY2) / 2, file);
    fwrite(&winIn, sizeof(winIn), 1, file);
    fwrite(&winOut, sizeof(winOut), 1, file);
    fwrite(&bldCnt, sizeof(bldCnt), 1, file);
    fwrite(&mosaic, sizeof(mosaic), 1, file);
    fwrite(&bldAlpha, sizeof(bldAlpha), 1, file);
    fwrite(&bldY, sizeof(bldY), 1, file);
    fwrite(&masterBright, sizeof(masterBright), 1, file);
}

void Gpu2D::loadState(FILE *file, uint32_t) {
    // Read state data from the file
    fread(winHFlip, sizeof(bool), sizeof(winHFlip) / sizeof(bool), file);
    fread(winVFlag, sizeof(bool), sizeof(winVFlag) / sizeof(bool), file);
    fread(&dispCnt, sizeof(dispCnt), 1, file);
    fread(bgCnt, 2, sizeof(bgCnt) / 2, file);
    fread(bgHOfs, 2, sizeof(bgHOfs) / 2, file);
    fread(bgVOfs, 2, sizeof(bgVOfs) / 2, file);
    fread(bgPA, 2, sizeof(bgPA) / 2, file);
    fread(bgPB, 2, sizeof(bgPB) / 2, file);
    fread(bgPC, 2, sizeof(bgPC) / 2, file);
    fread(bgPD, 2, sizeof(bgPD) / 2, file);
    fread(bgX, 4, sizeof(bgX) / 4, file);
    fread(bgY, 4, sizeof(bgY) / 4, file);
    fread(winX1, 2, sizeof(winX1) / 2, file);
    fread(winX2, 2, sizeof(winX2) / 2, file);
    fread(winY1, 2, sizeof(winY1) / 2, file);
    fread(winY2, 2, sizeof(winY2) / 2, file);
    fread(&winIn, sizeof(winIn), 1, file);
    fread(&winOut, sizeof(winOut), 1, file);
    fread(&bldCnt, sizeof(bldCnt), 1, file);
    fread(&mosaic, sizeof(mosaic), 1, file);
    fread(&bldAlpha, sizeof(bldAlpha), 1, file);
    fread(&bldY, sizeof(bldY), 1, file);
    fread(&masterBright, sizeof(masterBright), 1, file);
}

uint32_t Gpu2D::rgb5ToRgb6(uint32_t color) {
    // Convert an RGB5 value to an RGB6 value (the way the 2D engine does it)
    // Also keep the extra bits because some of them are used to keep track of stuff
    uint8_t r = ((color << 1) & 0x3E);
    uint8_t g = ((color >> 4) & 0x3E);
    uint8_t b = ((color >> 9) & 0x3E);
    return (color & 0xFFFC0000) | (b << 12) | (g << 6) | r;
}

void Gpu2D::reloadRegisters() {
    // Reload internal registers at the start of a frame
    internalX[0] = bgX[0];
    internalX[1] = bgX[1];
    internalY[0] = bgY[0];
    internalY[1] = bgY[1];
}

void Gpu2D::updateWindows(int line) {
    // Enable or disable vertical window areas at the set scanlines
    for (int i = 0; i < 2; i++) {
        if (line == winY2[i])
            winVFlag[i] = false;
        else if (line == winY1[i])
            winVFlag[i] = true;
    }
}

void Gpu2D::copyRegisters(const Gpu2D &other) {
    // Take the registers and the internal state they affect from another copy of the engine
    memcpy(internalX, other.internalX, sizeof(internalX));
    memcpy(internalY, other.internalY, sizeof(internalY));
    memcpy(winHFlip, other.winHFlip, sizeof(winHFlip));
    memcpy(winVFlag, other.winVFlag, sizeof(winVFlag));
    dispCnt = other.dispCnt;
    memcpy(bgCnt, other.bgCnt, sizeof(bgCnt));
    memcpy(bgHOfs, other.bgHOfs, sizeof(bgHOfs));
    memcpy(bgVOfs, other.bgVOfs, sizeof(bgVOfs));
    memcpy(bgPA, other.bgPA, sizeof(bgPA));
    memcpy(bgPB, other.bgPB, sizeof(bgPB));
    memcpy(bgPC, other.bgPC, sizeof(bgPC));
    memcpy(bgPD, other.bgPD, sizeof(bgPD));
    memcpy(bgX, other.bgX, sizeof(bgX));
    memcpy(bgY, other.bgY, sizeof(bgY));
    memcpy(winX1, other.winX1, sizeof(winX1));
    memcpy(winX2, other.winX2, sizeof(winX2));
    memcpy(winY1, other.winY1, sizeof(winY1));
    memcpy(winY2, other.winY2, sizeof(winY2));
    winIn = other.winIn;
    winOut = other.winOut;
    bldCnt = other.bldCnt;
    mosaic = other.mosaic;
    bldAlpha = other.bldAlpha;
    bldY = other.bldY;
    masterBright = other.masterBright;
}

void Gpu2D::copyOam() {
    // Take the engine's OAM as it is now, and read from this copy from then on
    memcpy(ownOam, core->memory.oam + engine * 0x400, sizeof(ownOam));
    oam = ownOam;
}

void Gpu2D::replay(const Gpu2DEntry &entry) {
    // Apply a register write that was made to another copy of the engine
    switch (entry.type) {
    case Gpu2DEntry::DISPCNT: return writeDispCnt(entry.mask, entry.value);
    case Gpu2DEntry::BGCNT: return writeBgCnt(entry.index, entry.mask, entry.value);
    case Gpu2DEntry::BGHOFS: return writeBgHOfs(entry.index, entry.mask, entry.value);
    case Gpu2DEntry::BGVOFS: return writeBgVOfs(entry.index, entry.mask, entry.value);
    case Gpu2DEntry::BGPA: return writeBgPA(entry.index, entry.mask, entry.value);
    case Gpu2DEntry::BGPB: return writeBgPB(entry.index, entry.mask, entry.value);
    case Gpu2DEntry::BGPC: return writeBgPC(entry.index, entry.mask, entry.value);
    case Gpu2DEntry::BGPD: return writeBgPD(entry.index, entry.mask, entry.value);
    case Gpu2DEntry::BGX: return writeBgX(entry.index, entry.mask, entry.value);
    case Gpu2DEntry::BGY: return writeBgY(entry.index, entry.mask, entry.value);
    case Gpu2DEntry::WINH: return writeWinH(entry.index, entry.mask, entry.value);
    case Gpu2DEntry::WINV: return writeWinV(entry.index, entry.mask, entry.value);
    case Gpu2DEntry::WININ: return writeWinIn(entry.mask, entry.value);
    case Gpu2DEntry::WINOUT: return writeWinOut(entry.mask, entry.value);
    case Gpu2DEntry::MOSAIC: return writeMosaic(entry.mask, entry.value);
    case Gpu2DEntry::BLDCNT: return writeBldCnt(entry.mask, entry.value);
    case Gpu2DEntry::BLDALPHA: return writeBldAlpha(entry.mask, entry.value);
    case Gpu2DEntry::BLDY: return writeBldY(entry.value);
    case Gpu2DEntry::MASTER_BRIGHT: return writeMasterBright(entry.mask, entry.value);
    case Gpu2DEntry::OAM:
        switch (entry.index) {
            case 1: return writeLsb<uint8_t>(&ownOam[entry.mask], entry.value);
            case 2: return writeLsb<uint16_t>(&ownOam[entry.mask], entry.value);
            default: return writeLsb<uint32_t>(&ownOam[entry.mask], entry.value);
        }
    default: return;
    }
}

void Gpu2D::drawGbaScanline(int line) {
    // Clear layers with the backdrop (first palette index)
    uint32_t backdrop = U8TO16(palette, 0) & ~BIT(15);
    for (int i = 0; i < 240; i++) layers[0][i] = backdrop;
    memcpy(layers[1], layers[0], 240 * sizeof(uint32_t));
    memset(priorities, 4, sizeof(priorities));
    memset(blendBits, 5, sizeof(blendBits));

    // Draw the object window first if enabled, since it affects which layers are drawn
    if (dispCnt & BIT(15)) {
        memset(objWindow, 0, sizeof(objWindow));
        if (dispCnt & BIT(12)) drawObjects<1>(line, true);
    }

    // Work out which layers the windows enable for each pixel, if windows are enabled
    if (dispCnt & 0xE000)
        calcWinMasks(line, 240);

    // Draw the objects
    if (dispCnt & BIT(12))
        drawObjects<1>(line, false);

    // Draw the background layers depending on the BG mode
    switch (uint8_t mode = (dispCnt & 0x7)) {
    case 0:
        if (dispCnt & BIT(11)) drawText<1>(3, line);
        if (dispCnt & BIT(10)) drawText<1>(2, line);
        if (dispCnt & BIT(9)) drawText<1>(1, line);
        if (dispCnt & BIT(8)) drawText<1>(0, line);
        break;

    case 1:
        if (dispCnt & BIT(10)) drawAffine<1>(2, line);
        if (dispCnt & BIT(9)) drawText<1>(1, line);
        if (dispCnt & BIT(8)) drawText<1>(0, line);
        break;

    case 2:
        if (dispCnt & BIT(11)) drawAffine<1>(3, line);
        if (dispCnt & BIT(10)) drawAffine<1>(2, line);
        break;

    case 3: case 4: case 5:
        if (dispCnt & BIT(10)) drawExtendedGba(2, line);
        break;

    default:
        LOG_CRIT("Unknown GBA BG mode: %d\n", mode);
        break;
    }

    // Blend the layers to form the final image
    for (int mode = (bldCnt >> 6) & 0x3, i = 0; i < 240; i++) {
        // Check if blending can/should be performed
        if (layers[0][i] & BIT(25)) { // Semi-transparent pixel
            // Force alpha blending if possible, otherwise allow brightness blending or do nothing
            if (bldCnt & BIT(8 + blendBits[1][i])) // Below pixel is blendable
                goto alpha;
            else if (mode < 2 || !(bldCnt & BIT(blendBits[0][i])))
                continue;
        }
        else if (mode == 0 || !(bldCnt & BIT(blendBits[0][i])) || (mode == 1 && !(bldCnt & BIT(8 + blendBits[1][i])))) {
            // Do nothing if blending is disabled or not possible
            continue;
        }

        // Skip blending if the pixel is in the bounds of a window that has it disabled
        if ((dispCnt & 0xE000) && !(winMasks[i] & BIT(5)))
            continue;

        // Apply blending, using 15-bit colors in GBA mode
        switch (mode) {
        case 1: // Alpha blending
        alpha: {
            uint8_t eva = std::min((bldAlpha >> 0) & 0x1F, 16);
            uint8_t evb = std::min((bldAlpha >> 8) & 0x1F, 16);
            uint8_t r = std::min((((layers[0][i] >> 0) & 0x1F) * eva + ((layers[1][i] >> 0) & 0x1F) * evb) / 16, 31U);
            uint8_t g = std::min((((layers[0][i] >> 5) & 0x1F) * eva + ((layers[1][i] >> 5) & 0x1F) * evb) / 16, 31U);
            uint8_t b = std::min((((layers[0][i] >> 10) & 0x1F) * eva + ((layers[1][i] >> 10) & 0x1F) * evb) / 16, 31U);
            layers[0][i] = (b << 10) | (g << 5) | r;
            continue;
        }

        case 2: // Brightness increase
            if (bldY) {
                uint8_t r = (layers[0][i] >> 0) & 0x1F; r += (31 - r) * bldY / 16;
                uint8_t g = (layers[0][i] >> 5) & 0x1F; g += (31 - g) * bldY / 16;
                uint8_t b = (layers[0][i] >> 10) & 0x1F; b += (31 - b) * bldY / 16;
                layers[0][i] = (b << 10) | (g << 5) | r;
            }
            continue;

        case 3: // Brightness decrease
            if (bldY) {
                uint8_t r = (layers[0][i] >> 0) & 0x1F; r -= r * bldY / 16;
                uint8_t g = (layers[0][i] >> 5) & 0x1F; g -= g * bldY / 16;
                uint8_t b = (layers[0][i] >> 10) & 0x1F; b -= b * bldY / 16;
                layers[0][i] = (b << 10) | (g << 5) | r;
            }
            continue;
        }
    }

    // Copy the final image to the framebuffer
    memcpy(&framebuffer[line * 256], layers[0], 240 * sizeof(uint32_t));
}

void Gpu2D::drawScanline(int line) {
    drawScanline(line, core->gpu.readDispCapCnt());
}

void Gpu2D::drawScanline(int line, uint32_t capCnt) {
    // Get the master brightness as its mode and a factor up to 16, or 0 if it doesn't change anything
    uint16_t fade = 0;
    if (uint16_t mode = masterBright & 0xC000; mode == 0x4000 || mode == 0x8000)
        if (uint16_t factor = std::min(masterBright & 0x1F, 16)) fade = mode | factor;

    // Get the alpha blending factors, up to 16, which mark pixels blended over 3D when they're the frame's
    uint16_t blend = std::min(bldAlpha & 0x1F, 16) | (std::min((bldAlpha >> 8) & 0x1F, 16) << 8);

    // Get the brightness BLDCNT gives the 3D layer (BG0) as a first target, in master brightness's form, or 0 for none
    uint16_t bright = 0;
    if (uint16_t mode = (bldCnt >> 6) & 0x3; mode >= 2 && (bldCnt & BIT(0)) && bldY)
        bright = (mode == 2 ? 0x4000 : 0x8000) | bldY;

    if (line == 0) {
        vramLines = 0;
        frameShiftSet = false;
        frameFade = fade;
        frameBlend = blend;
        frameBright = bright;
        markBright = (engine == 0 && !fade && core->gpu3DRenderer.getScale() > 1) ? bright : 0;
        if (frameBlends) {
            memset(blendLines, 0, sizeof(blendLines));
            frameBlends = false;
        }
        frameUnders = false;
        if (frameCaptures) {
            for (CaptureLine &entry : captureLines)
                entry.used = false;
            frameCaptures = false;
        }
    }
    markPlane = (engine == 0 && fade == frameFade && core->gpu3DRenderer.getScale() > 1);
    markBlends = markPlane && blend == frameBlend;
    lineBright = bright;

    // Build the layers unless nothing would see them, when the display shows something else and engine A's
    // display capture doesn't take them
    if (((dispCnt >> 16) & 0x3) == 1 || (engine == 0 && !(capCnt & BIT(24)) && ((capCnt >> 29) & 0x3) != 1))
        drawLayers(line);
    else
        skipLayers();

    EP_START_EMU(out);

    if (((dispCnt >> 16) & 3) != 2) vramDisplay = nullptr;
    // Copy the final image to the framebuffer
    switch ((dispCnt >> 16) & 0x3) { // Display mode
    case 0: // Display off
        // Fill the display with white, without the bits that mark 3D pixels
        std::fill_n(&framebuffer[line * 256], 256, 0x3FFFF);
        break;

    case 1: { // Layers
        // Claim the destination's cache blocks without reading them from memory first, since they're fully overwritten
        uint32_t *dst = &framebuffer[line * 256];
        if (!((uintptr_t)dst & 31))
            for (int i = 0; i < 256; i += 8)
                claimBlock(&dst[i]);
        memcpy(dst, layers[0], 256 * sizeof(uint32_t));

        // High-res 3D replaces 3D pixels with the high-res frame moved by the frame's 3D scroll, which is wrong for a
        // line scrolled differently, so its 3D pixels are shown as plain ones at the DS's resolution instead
        if (nativeLine3D) {
            for (int i = 0; i < 256; i++)
                if (dst[i] & BIT(26)) dst[i] &= 0x3FFFF;
        }
        else if (lineBlends) {
            // Blending marked the pixels that put 2D over 3D, with their 2D pixels in the line's row of blendPlane
            blendLines[line] = true;
            frameBlends = true;
        }
        break;
    }

    case 2: { // VRAM display
        // Draw raw bitmap data from a VRAM block, reading it directly if it's mapped
        // A line is 512 bytes, so it never crosses a 4KB page
        uint32_t addr = 0x6800000 + ((dispCnt >> 1) & 0x60000) + line * 256 * 2;
        uint32_t *dst = &framebuffer[line * 256];
        if (!((uintptr_t)dst & 31))
            for (int i = 0; i < 256; i += 8)
                claimBlock(&dst[i]);
        const uint8_t *src = core->memory.getReadPtr(0, addr);
        // VRAM display shows an older image while capturing the layers drawn now. The display
        // doesn't use the blend plane, so keep the capture's actual 3D marks there for both screens.
        if (!line) vramDisplay = src;
        if (vramDisplay && (!markPlane || !blendPlane || src != vramDisplay + line * 512 ||
                (capCnt & (BIT(24) | BIT(29) | BIT(30))) || !(capCnt & BIT(31))))
            vramDisplay = nullptr;
        const uint32_t *shown = core->gpu.vramSource(vramDisplay, line);
        if (vramDisplay) {
            uint32_t *source = blendPlane + line * 256;
            // Allocate the new row in cache while fetching the previous capture's marks.
            for (int i = 0; i < 256; i += 8) {
                if (shown) __builtin_prefetch(shown + i);
                if (!((uintptr_t)source & 31)) claimBlock(source + i);
            }
            if (nativeLine3D) memset(source, 0, 256 * sizeof(uint32_t));
            else memcpy(source, layers[0], 256 * sizeof(uint32_t));
        }
        if (shown) {
            // Validate against the unfaded RGB5 value in VRAM, then apply master brightness
            // in the same pass. Only the 32 even levels can occur after RGB5 expansion.
            const uint8_t *levels = fade ? fadeLevels(fade) : nullptr;
            for (int i = 0; i < 256; i++) {
                uint16_t color = readLsb<uint16_t>(&src[i * 2]);
                uint32_t pixel = rgb5ToRgb6(color);
                uint32_t mark = (shown[i] & 0x3EFBE) == pixel ? (shown[i] & BIT(26)) : 0;
                if (levels) pixel = (levels[(pixel >> 12) & 63] << 12) | (levels[(pixel >> 6) & 63] << 6) |
                    levels[pixel & 63];
                dst[i] = pixel | mark;
            }
            vramLines = line + 1;
            lineBlends = false;
            EP_ADD_EMU(EP_2D_OUT, out);
            return;
        }
        else if (src) {
            for (int i = 0; i < 256; i++)
                dst[i] = rgb5ToRgb6(readLsb<uint16_t>(&src[i * 2]));
        }
        else {
            for (int i = 0; i < 256; i++)
                dst[i] = rgb5ToRgb6(core->memory.read<uint16_t>(0, addr + i * 2));
        }
        break;
    }

    case 3: { // Main memory display
        // Draw the pixels the display FIFO gave the scanline
        const uint16_t *src = core->gpu.getFifoLine(line);
        uint32_t *dst = &framebuffer[line * 256];
        if (!((uintptr_t)dst & 31))
            for (int i = 0; i < 256; i += 8)
                claimBlock(&dst[i]);
        for (int i = 0; i < 256; i++)
            dst[i] = rgb5ToRgb6(src[i]);
        break;
    }
    }
    lineBlends = false;

    // Apply master brightness (DS-only, 18-bit), through a table of what each 6-bit level becomes
    // Pixels showing 3D or a captured 3D frame stay marked, and the high-res 3D drawn over them is faded the same way; that
    // takes one brightness for the whole frame, so on lines with another one they're shown at the DS's resolution instead
    uint32_t marks = (fade == frameFade) ? (BIT(24) | BIT(26) | BIT(27) | BIT(28) | BIT(29)) : 0;
    uint32_t *pixel = &framebuffer[line * 256];
    if (fade) {
        const uint8_t *levels = fadeLevels(fade);
        for (int i = 0; i < 256; i++)
            pixel[i] = (pixel[i] & marks) | (levels[(pixel[i] >> 12) & 0x3F] << 12) |
                (levels[(pixel[i] >> 6) & 0x3F] << 6) | levels[pixel[i] & 0x3F];
    }
    else if (!marks) {
        for (int i = 0; i < 256; i++)
            pixel[i] &= 0x3FFFF;
    }
    EP_ADD_EMU(EP_2D_OUT, out);
}

void Gpu2D::drawLayers(int line) {
    EP_START_EMU(clear);
    nativeLine3D = false;
    // Clear layers with the backdrop (first palette index), 8 pixels at a time
    uint32_t backdrop = U8TO16(palette, 0) & ~BIT(15);
    for (int i = 0; i < 256; i += 8) {
        uint32_t *dst = &layers[0][i];
        dst[0] = dst[1] = dst[2] = dst[3] = dst[4] = dst[5] = dst[6] = dst[7] = backdrop;
    }
    // The second layer is only needed if blending can read it
    if (bldCnt & 0x3F00) memcpy(layers[1], layers[0], sizeof(layers[0]));
    memset(priorities, 4, sizeof(priorities));
    memset(blendBits, 5, sizeof(blendBits));

    EP_ADD_EMU(EP_2D_CLEAR, clear);
    EP_START_EMU(obj);

    // Draw the object window first if enabled, since it affects which layers are drawn
    if (dispCnt & BIT(15)) {
        memset(objWindow, 0, sizeof(objWindow));
        if (dispCnt & BIT(12)) drawObjects<0>(line, true);
    }

    // Work out which layers the windows enable for each pixel, if windows are enabled
    if (dispCnt & 0xE000)
        calcWinMasks(line, 256);

    // Draw the objects
    if (dispCnt & BIT(12))
        drawObjects<0>(line, false);

    EP_ADD_EMU(EP_2D_OBJ, obj);
    EP_START_EMU(bg);

    // Draw the background layers depending on the BG mode
    switch (uint8_t mode = (dispCnt & 0x7)) {
    case 0:
        if (dispCnt & BIT(11)) drawText<0>(3, line);
        if (dispCnt & BIT(10)) drawText<0>(2, line);
        if (dispCnt & BIT(9)) drawText<0>(1, line);
        if (dispCnt & BIT(8)) drawText<0>(0, line);
        break;

    case 1:
        if (dispCnt & BIT(11)) drawAffine<0>(3, line);
        if (dispCnt & BIT(10)) drawText<0>(2, line);
        if (dispCnt & BIT(9)) drawText<0>(1, line);
        if (dispCnt & BIT(8)) drawText<0>(0, line);
        break;

    case 2:
        if (dispCnt & BIT(11)) drawAffine<0>(3, line);
        if (dispCnt & BIT(10)) drawAffine<0>(2, line);
        if (dispCnt & BIT(9)) drawText<0>(1, line);
        if (dispCnt & BIT(8)) drawText<0>(0, line);
        break;

    case 3:
        if (dispCnt & BIT(11)) drawExtended(3, line);
        if (dispCnt & BIT(10)) drawText<0>(2, line);
        if (dispCnt & BIT(9)) drawText<0>(1, line);
        if (dispCnt & BIT(8)) drawText<0>(0, line);
        break;

    case 4:
        if (dispCnt & BIT(11)) drawExtended(3, line);
        if (dispCnt & BIT(10)) drawAffine<0>(2, line);
        if (dispCnt & BIT(9)) drawText<0>(1, line);
        if (dispCnt & BIT(8)) drawText<0>(0, line);
        break;

    case 5:
        if (dispCnt & BIT(11)) drawExtended(3, line);
        if (dispCnt & BIT(10)) drawExtended(2, line);
        if (dispCnt & BIT(9)) drawText<0>(1, line);
        if (dispCnt & BIT(8)) drawText<0>(0, line);
        break;

    case 6:
        if (dispCnt & BIT(10)) drawLarge(2, line);
        break;

    default:
        LOG_CRIT("Unknown engine %c BG mode: %d\n", (engine == 0) ? 'A' : 'B', mode);
        break;
    }

    EP_ADD_EMU(EP_2D_BG, bg);
    EP_START_EMU(blend);

    // Without a second target, alpha blending can't happen, so the final image is the top layer in 18-bit color
    // 3D pixels are already 18-bit, and other pixels are converted
    if (!(bldCnt & 0x3F00) && ((bldCnt >> 6) & 0x3) < 2) {
        for (int i = 0; i < 256; i++)
            if (!(layers[0][i] & BIT(26)))
                layers[0][i] = rgb5ToRgb6(layers[0][i]);
        EP_ADD_EMU(EP_2D_BLEND, blend);
        return;
    }

    // With high-res 3D, pixels that alpha blend 2D over 3D get bit 28, which display capture ignores, and their 2D pixel
    // goes in the line's row of blendPlane; a line whose 3D is scrolled unlike the frame's shows 3D at the DS's resolution
    // A 2D pixel showing a capture's 3D keeps its bit 29, so the capture's high-res frame can be blended instead of it
    uint32_t *blendRow = (markBlends && !nativeLine3D && blendPlane) ? &blendPlane[line * 256] : nullptr;
    // Pixels that alpha blend 3D over 2D by the 3D's alpha get bit 24 and their 2D pixel goes in the same row, so the
    // high-res 3D can be blended over it by its own alpha; that doesn't take the frame's blend factors, but needs a second
    // target and the 3D layer
    uint32_t *overRow = (markPlane && !nativeLine3D && blendPlane && (bldCnt & 0x3F00) && (dispCnt & 0x108) == 0x108) ?
        &blendPlane[line * 256] : nullptr;

    // On a frame whose high-res 3D is faded by BLDCNT's brightness, a line where every 3D pixel gets that brightness, with
    // no window, no second target 3D could blend with and no capture shown through a background, keeps the 3D pixels'
    // alpha and mark, see blendLayers; other lines lose their marks
    bool unmark = markBright && (lineBright != markBright || (dispCnt & 0xE000) || (bldCnt & 0x3F00) ||
        captureLines[line].used);
    bool keep3D = markBright && !unmark;

    // Blend the layers to form the final image, with the code keeping 3D pixels' marks through brightness or marking 3D
    // blended over 2D only where that's needed, so other lines run without it; keeping marks needs no second target
    if (keep3D)
        blendLayers<true, false>(blendRow, nullptr);
    else if (overRow)
        blendLayers<false, true>(blendRow, overRow);
    else
        blendLayers<false, false>(blendRow, nullptr);

    // Those lines' marked pixels would be faded by it too, so they show at the DS's resolution instead
    if (unmark) {
        for (int i = 0; i < 256; i++) {
            uint32_t pixel = layers[0][i];
            layers[0][i] = (pixel & BIT(26)) ? (pixel & 0x3FFFF) : (pixel & ~(BIT(24) | BIT(28) | BIT(29)));
        }
    }

    EP_ADD_EMU(EP_2D_BLEND, blend);
}

template <bool keep3D, bool under3D> void Gpu2D::blendLayers(uint32_t *blendRow, uint32_t *overRow) {
    // Blend engine A's or B's layers into the line's final 18-bit colors, see drawLayers; with keep3D, 3D pixels keep
    // their alpha and mark through brightness, through a mask that 2D pixels have none of the bits of here, and with
    // under3D, those blended over 2D by their alpha are marked with bit 24, with their 2D pixel in overRow, and keep its
    // bit 29 if it shows a capture's 3D
    const uint32_t keepMask = keep3D ? (0xFC0000 | BIT(26)) : 0;
    for (int mode = (bldCnt >> 6) & 0x3, i = 0; i < 256; i++) {
        // Check if blending can/should be performed
        if (layers[0][i] & BIT(26)) { // 3D pixel
            if (bldCnt & BIT(8 + blendBits[1][i])) { // Below pixel is blendable
                // Override the default blending rules and apply special alpha blending
                // If 3D alpha is max, skip blending; high-res 3D is transposed on these pixels
                uint8_t eva = ((layers[0][i] >> 18) & 0x3F) + 1;
                if (eva == 64) continue;
                uint32_t blend = rgb5ToRgb6(layers[1][i]);
                uint8_t evb = 64 - eva;
                uint8_t r = std::min((((layers[0][i] >> 0) & 0x3F) * eva + ((blend >> 0) & 0x3F) * evb) / 64, 63U);
                uint8_t g = std::min((((layers[0][i] >> 6) & 0x3F) * eva + ((blend >> 6) & 0x3F) * evb) / 64, 63U);
                uint8_t b = std::min((((layers[0][i] >> 12) & 0x3F) * eva + ((blend >> 12) & 0x3F) * evb) / 64, 63U);
                if (under3D) {
                    // Claim the row's cache blocks at its first marked pixel, as below
                    if (!lineBlends)
                        for (int j = 0; j < 256; j += 8)
                            claimBlock(&overRow[j]);
                    overRow[i] = blend & 0x3FFFF;
                    layers[0][i] = BIT(24) | (layers[1][i] & BIT(29)) | (b << 12) | (g << 6) | r;
                    lineBlends = frameUnders = true;
                    continue;
                }
                layers[0][i] = (b << 12) | (g << 6) | r;
                continue;
            }
            else if (mode < 2 || !(bldCnt & BIT(blendBits[0][i]))) {
                // Do nothing unless brightness blending is possible as a fallback
                continue;
            }
        }
        else {
            // Convert the pixel to 18-bit since it isn't an 18-bit 3D pixel
            layers[0][i] = rgb5ToRgb6(layers[0][i]);

            if (layers[0][i] & BIT(25)) { // Semi-transparent pixel
                // Force alpha blending if possible, otherwise allow brightness blending or do nothing
                if (bldCnt & BIT(8 + blendBits[1][i])) // Below pixel is blendable
                    goto alpha;
                else if (mode < 2 || !(bldCnt & BIT(blendBits[0][i])))
                    continue;
            }
            else if (mode == 0 || !(bldCnt & BIT(blendBits[0][i])) || (mode == 1 && !(bldCnt & BIT(8 + blendBits[1][i])))) {
                // Do nothing if blending is disabled or not possible
                continue;
            }
        }

        // Skip blending if the pixel is in the bounds of a window that has it disabled
        if ((dispCnt & 0xE000) && !(winMasks[i] & BIT(5)))
            continue;

        // Apply blending, using 18-bit colors in DS mode
        switch (mode) {
        case 1: // Alpha blending
        alpha: {
            uint32_t blend = (layers[1][i] & BIT(26)) ? layers[1][i] : rgb5ToRgb6(layers[1][i]);
            uint8_t eva = std::min((bldAlpha >> 0) & 0x1F, 16);
            uint8_t evb = std::min((bldAlpha >> 8) & 0x1F, 16);
            uint8_t r = std::min((((layers[0][i] >> 0) & 0x3F) * eva + ((blend >> 0) & 0x3F) * evb) / 16, 63U);
            uint8_t g = std::min((((layers[0][i] >> 6) & 0x3F) * eva + ((blend >> 6) & 0x3F) * evb) / 16, 63U);
            uint8_t b = std::min((((layers[0][i] >> 12) & 0x3F) * eva + ((blend >> 12) & 0x3F) * evb) / 16, 63U);
            if (blendRow && (layers[1][i] & BIT(26))) {
                // Claim the row's cache blocks at its first such pixel, since the plane is usually a new buffer and the
                // row's other pixels aren't read
                if (!lineBlends)
                    for (int j = 0; j < 256; j += 8)
                        claimBlock(&blendRow[j]);
                blendRow[i] = layers[0][i] & 0x3FFFF;
                layers[0][i] = BIT(28) | (layers[0][i] & BIT(29)) | (b << 12) | (g << 6) | r;
                lineBlends = true;
                continue;
            }
            layers[0][i] = (b << 12) | (g << 6) | r;
            continue;
        }

        case 2: // Brightness increase
            if (bldY) {
                uint8_t r = (layers[0][i] >> 0) & 0x3F; r += (63 - r) * bldY / 16;
                uint8_t g = (layers[0][i] >> 6) & 0x3F; g += (63 - g) * bldY / 16;
                uint8_t b = (layers[0][i] >> 12) & 0x3F; b += (63 - b) * bldY / 16;
                layers[0][i] = (layers[0][i] & keepMask) | (b << 12) | (g << 6) | r;
            }
            continue;

        case 3: // Brightness decrease
            if (bldY) {
                uint8_t r = (layers[0][i] >> 0) & 0x3F; r -= r * bldY / 16;
                uint8_t g = (layers[0][i] >> 6) & 0x3F; g -= g * bldY / 16;
                uint8_t b = (layers[0][i] >> 12) & 0x3F; b -= b * bldY / 16;
                layers[0][i] = (layers[0][i] & keepMask) | (b << 12) | (g << 6) | r;
            }
            continue;
        }
    }

}

void Gpu2D::skipLayers() {
    // Move the reference points of affine backgrounds like drawing them would, since that's the only state
    // drawing the layers changes; each BG mode has a mask of which backgrounds are affine
    static const uint8_t affineBgs[] = { 0x0, 0x8, 0xC, 0x8, 0xC, 0xC, 0x4, 0x0 };
    uint8_t bgs = affineBgs[dispCnt & 0x7] & (dispCnt >> 8);
    for (int bg = 2; bg < 4; bg++) {
        if (!(bgs & BIT(bg))) continue;
        internalX[bg - 2] += bgPB[bg - 2];
        internalY[bg - 2] += bgPD[bg - 2];
    }
}

void Gpu2D::calcWinMasks(int, int width) {
    // Get the layers enabled for each pixel of a scanline, based on which window it's in, if any
    for (int x = 0; x < width; x++) {
        if ((dispCnt & BIT(13)) && winVFlag[0] && (x >= winX1[0] && x < winX2[0]) != winHFlip[0])
            winMasks[x] = winIn >> 0; // Window 0
        else if ((dispCnt & BIT(14)) && winVFlag[1] && (x >= winX1[1] && x < winX2[1]) != winHFlip[1])
            winMasks[x] = winIn >> 8; // Window 1
        else if ((dispCnt & BIT(15)) && objWindow[x])
            winMasks[x] = winOut >> 8; // Object window
        else
            winMasks[x] = winOut >> 0; // Outside of windows
    }
}

FORCE_INLINE void Gpu2D::drawBgPixel(int bg, int, int x, uint32_t pixel) {
    // Skip the pixel if it's in the bounds of a window that has its layer disabled
    if ((dispCnt & 0xE000) && !(winMasks[x] & BIT(bg)))
        return;

    // Draw the pixel to one of 2 layers, depending on priority, for later blending
    if ((bgCnt[bg] & 0x3) <= priorities[0][x]) { // Higher than topmost
        // Move the topmost pixel to the second topmost
        layers[1][x] = layers[0][x];
        priorities[1][x] = priorities[0][x];
        blendBits[1][x] = blendBits[0][x];

        // Update the topmost pixel
        layers[0][x] = pixel;
        priorities[0][x] = bgCnt[bg] & 0x3;
        blendBits[0][x] = bg;
    }
    else if ((bgCnt[bg] & 0x3) <= priorities[1][x]) { // Higher than second topmost
        // Update the second topmost pixel
        layers[1][x] = pixel;
        priorities[1][x] = bgCnt[bg] & 0x3;
        blendBits[1][x] = bg;
    }
}

FORCE_INLINE void Gpu2D::drawObjPixel(int, int x, uint32_t pixel, int8_t priority) {
    // Skip the pixel if it's in the bounds of a window that has objects disabled
    if ((dispCnt & 0xE000) && !(winMasks[x] & BIT(4)))
        return;

    // Draw a pixel to the top layer if the old one is transparent or lower priority
    // Objects are drawn first, and are treated as one layer, so they don't push pixels down
    if (!(layers[0][x] & BIT(15)) || priority < priorities[0][x]) {
        layers[0][x] = pixel;
        priorities[0][x] = priority;
        blendBits[0][x] = 4;
    }
}

template <bool windows, bool is3D, bool topOnly> void Gpu2D::insertBgLine(int bg, const uint32_t *pixels, int width, int step) {
    // Draw a line of background pixels to the 2 layers, keeping the layer settings and arrays in registers
    // Transparent pixels are 0, or have no alpha for 3D
    // If blending can't read the second layer, only the topmost one is kept
    int8_t priority = bgCnt[bg] & 0x3;
    uint32_t *layer0 = layers[0], *layer1 = layers[1];
    int8_t *priority0 = priorities[0], *priority1 = priorities[1];
    int8_t *blend0 = blendBits[0], *blend1 = blendBits[1];
    const uint8_t *masks = winMasks;
    for (int x = 0; x < width; x++) {
        uint32_t pixel = pixels[x * step];
        if (is3D ? !(pixel & 0xFC0000) : !pixel) continue;

        // Skip the pixel if it's in the bounds of a window that has its layer disabled
        if (windows && !(masks[x] & BIT(bg))) continue;

        // Draw the pixel to one of 2 layers, depending on priority, for later blending
        if (topOnly) {
            if (priority <= priority0[x]) {
                layer0[x] = pixel;
                priority0[x] = priority;
                blend0[x] = bg;
            }
        }
        else if (priority <= priority0[x]) { // Higher than topmost
            // Move the topmost pixel to the second topmost, and update the topmost pixel
            layer1[x] = layer0[x];
            priority1[x] = priority0[x];
            blend1[x] = blend0[x];
            layer0[x] = pixel;
            priority0[x] = priority;
            blend0[x] = bg;
        }
        else if (priority <= priority1[x]) { // Higher than second topmost
            // Update the second topmost pixel
            layer1[x] = pixel;
            priority1[x] = priority;
            blend1[x] = bg;
        }
    }
}

template <bool is3D> void Gpu2D::drawBgLine(int bg, const uint32_t *pixels, int width, int step) {
    // Draw a line of background pixels, with window checks only if windows are enabled
    // The second layer is only read by blending when a second target is enabled
    bool topOnly = !(bldCnt & 0x3F00);
    if (dispCnt & 0xE000)
        topOnly ? insertBgLine<true, is3D, true>(bg, pixels, width, step) : insertBgLine<true, is3D, false>(bg, pixels, width, step);
    else
        topOnly ? insertBgLine<false, is3D, true>(bg, pixels, width, step) : insertBgLine<false, is3D, false>(bg, pixels, width, step);
}

template <bool gbaMode> void Gpu2D::drawText(int bg, int line) {
    // If 3D is enabled, override BG0 in text mode
    if (!gbaMode && bg == 0 && (dispCnt & BIT(3))) {
        // In high-res 3D mode, the line can sample one pixel per DS column
        int step;
        uint32_t *pixels = core->gpu3DRenderer.getNativeLine(line, step);

        // The high-res frame is moved by the first scroll the frame's 3D lines have, as a signed offset; that's all
        // pixels can come from, since the rest of the 9-bit range is outside the 3D layer
        int scroll = bgHOfs[0] & 0x1FF;
        int offset = (scroll >= 256) ? (scroll - 512) : scroll;
        if (!frameShiftSet) {
            frameShift3D = offset;
            frameShiftSet = true;
        }
        else if (offset != frameShift3D) {
            nativeLine3D = true;
        }
        if (!scroll) {
            drawBgLine<true>(bg, pixels, 256, step);
            return;
        }

        // BG0HOFS scrolls the 3D layer, which is 256 pixels wide with nothing around it, so pixels scrolled in from
        // outside it are transparent (GBATEK; melonDS draws it the same way). Mario Kart DS slides its character
        // select karts in and out with it
        uint32_t scrolled[256];
        for (int x = 0; x < 256; x++) {
            int src = (x + scroll) & 0x1FF;
            scrolled[x] = (src < 256) ? pixels[src * step] : 0;
        }
        drawBgLine<true>(bg, scrolled, 256, 1);
        return;
    }

    // Get the base data addresses
    uint16_t cnt = bgCnt[bg];
    uint32_t tileBase = bgVramAddr + ((dispCnt >> 11) & 0x70000) + ((cnt << 3) & 0x0F800);
    uint32_t indexBase = bgVramAddr + ((dispCnt >> 8) & 0x70000) + ((cnt << 12) & 0x3C000);

    // Adjust the Y-coordinate within the background based on vertical mosaic
    int yOffset = (((cnt & BIT(6)) ? (line - (line % (((mosaic >> 4) & 0xF) + 1))) : line) + bgVOfs[bg]) & 0x1FF;
    tileBase += (yOffset & 0xF8) << 3;

    // If the Y-offset exceeds 256 and the background is 512 pixels tall, move to the next 256x256 section
    // If the background is 512 pixels wide, move 2 sections to skip the second X section
    if (yOffset >= 256 && (cnt & BIT(15)))
        tileBase += (cnt & BIT(14)) ? 0x1000 : 0x800;

    // Decode the tiles covering the line into a buffer, with 0 for transparent pixels
    // Each tile's 8 pixels are written whole, starting up to 7 pixels before the line, so the buffer is offset by 8
    uint32_t pixels[256 + 16];
    int scroll = bgHOfs[bg], fine = scroll & 0x7;
    int width = (gbaMode ? 240 : 256) + fine;
    Memory &memory = core->memory;
    if (cnt & BIT(7)) { // 8-bit
        // Set the extended palette slot if enabled; BG 0/1 can optionally use slot 2/3
        uint8_t *extPal = (dispCnt & BIT(30)) ? extPalettes[bg + (bg < 2 && (cnt & BIT(13))) * 2] : nullptr;
        for (int i = 0; i < width; i += 8) {
            // Move the tile address to the current tile
            int xOffset = (i + scroll) & 0x1FF;
            uint32_t tileAddr = tileBase + ((xOffset & 0xF8) >> 2);

            // If the X-offset exceeds 256 and the background is 512 pixels wide, move to the next 256x256 section
            if (xOffset >= 256 && (cnt & BIT(14)))
                tileAddr += 0x800;

            // Get the current tile and its palette
            uint16_t tile = memory.read<uint16_t>(gbaMode, tileAddr);
            uint8_t *pal = extPal ? &extPal[(tile >> 3) & 0x1E00] : palette;

            // Get the palette indices for the current line of the tile, flipped vertically if enabled
            uint32_t indexAddr = indexBase + (tile & 0x3FF) * 64 + ((tile & BIT(11)) ? (7 - (yOffset & 7)) : (yOffset & 7)) * 8;
            uint64_t indices = memory.read<uint32_t>(gbaMode, indexAddr) |
                ((uint64_t)memory.read<uint32_t>(gbaMode, indexAddr + 4) << 32);

            // Decode the current line of the tile, flipped horizontally if enabled
            uint32_t *dst = &pixels[8 + i - fine];
            if (!indices) {
                for (int x = 0; x < 8; x++) dst[x] = 0;
                continue;
            }
            for (int j = 0; j < 8; j++, indices >>= 8) {
                uint32_t index = indices & 0xFF;
                dst[(tile & BIT(10)) ? (7 - j) : j] = index ? (U8TO16(pal, index * 2) | BIT(15)) : 0;
            }
        }
    }
    else { // 4-bit
        for (int i = 0; i < width; i += 8) {
            // Move the tile address to the current tile
            int xOffset = (i + scroll) & 0x1FF;
            uint32_t tileAddr = tileBase + ((xOffset & 0xF8) >> 2);

            // If the X-offset exceeds 256 and the background is 512 pixels wide, move to the next 256x256 section
            if (xOffset >= 256 && (cnt & BIT(14)))
                tileAddr += 0x800;

            // Get the current tile
            uint16_t tile = memory.read<uint16_t>(gbaMode, tileAddr);

            // Get the tile's palette
            // In 4-bit mode, the tile can select from multiple 16-color palettes
            uint8_t *pal = &palette[(tile & 0xF000) >> 7];

            // Get the palette indices for the current line of the tile, flipped vertically if enabled
            uint32_t indexAddr = indexBase + (tile & 0x3FF) * 32 + ((tile & BIT(11)) ? (7 - (yOffset & 7)) : (yOffset & 7)) * 4;
            uint32_t indices = memory.read<uint32_t>(gbaMode, indexAddr);

            // Decode the current line of the tile, flipped horizontally if enabled
            uint32_t *dst = &pixels[8 + i - fine];
            if (!indices) {
                for (int x = 0; x < 8; x++) dst[x] = 0;
                continue;
            }
            for (int j = 0; j < 8; j++, indices >>= 4) {
                uint32_t index = indices & 0xF;
                dst[(tile & BIT(10)) ? (7 - j) : j] = index ? (U8TO16(pal, index * 2) | BIT(15)) : 0;
            }
        }
    }

    // Draw the decoded line
    drawBgLine<false>(bg, &pixels[8], gbaMode ? 240 : 256, 1);
}

template <bool gbaMode> void Gpu2D::drawAffine(int bg, int line) {
    // Calculate the base data addresses
    uint32_t tileBase = bgVramAddr + ((bgCnt[bg] << 3) & 0x0F800) + ((dispCnt >> 11) & 0x70000);
    uint32_t indexBase = bgVramAddr + ((bgCnt[bg] << 12) & 0x3C000) + ((dispCnt >> 8) & 0x70000);

    // Set the initial rotscale coordinates
    int rotscaleX = internalX[bg - 2] - bgPA[bg - 2];
    int rotscaleY = internalY[bg - 2] - bgPC[bg - 2];

    // Get the background size
    int size = 128 << ((bgCnt[bg] & 0xC000) >> 14);

    // Draw a line
    for (int i = 0; i < (gbaMode ? 240 : 256); i++) {
        // Increment the rotscaled coordinates and remove the fraction
        int x = (rotscaleX += bgPA[bg - 2]) >> 8;
        int y = (rotscaleY += bgPC[bg - 2]) >> 8;

        // Handle display area overflow
        if (bg < 2 || (bgCnt[bg] & BIT(13))) { // Wraparound
            x &= size - 1;
            y &= size - 1;
        }
        else if (x < 0 || x >= size || y < 0 || y >= size) { // Transparent
            continue;
        }

        // Read the current tile
        uint32_t tileAddr = tileBase + (y / 8) * (size / 8) + (x / 8);
        uint8_t tile = core->memory.read<uint8_t>(gbaMode, tileAddr);

        // Read the palette index for the current pixel of the tile
        uint32_t indexAddr = indexBase + tile * 64 + (y & 7) * 8 + (x & 7);
        uint8_t index = core->memory.read<uint8_t>(gbaMode, indexAddr);

        // Draw a pixel if it isn't transparent
        if (index)
            drawBgPixel(bg, line, i, U8TO16(palette, index * 2) | BIT(15));
    }

    // Increment the internal registers at the end of the scanline
    internalX[bg - 2] += bgPB[bg - 2];
    internalY[bg - 2] += bgPD[bg - 2];
}

void Gpu2D::drawExtended(int bg, int line) {
    // Set the initial rotscale coordinates
    int rotscaleX = internalX[bg - 2] - bgPA[bg - 2];
    int rotscaleY = internalY[bg - 2] - bgPC[bg - 2];

    if (bgCnt[bg] & BIT(7)) { // Bitmap
        // Calculate the base data address
        uint32_t dataBase = bgVramAddr + ((bgCnt[bg] << 6) & 0x7C000);

        // Get the bitmap size
        static const uint16_t sizes[] = { 128, 128, 256, 256, 512, 256, 512, 512 };
        const uint16_t *size = &sizes[((bgCnt[bg] >> 13) & 0x6)];
        const uint16_t sizeX = size[0];
        const uint16_t sizeY = size[1];

        // Every pixel of a bitmap in unmapped VRAM reads as 0, which is transparent, so it can be skipped
        if (core->memory.vramUnmapped9(dataBase, sizeX * sizeY * ((bgCnt[bg] & BIT(2)) ? 2 : 1))) {
            // Nothing to draw
        }
        else if (bgPA[bg - 2] == 0x100 && bgPC[bg - 2] == 0) {
            // Without rotation or scaling, X moves by a whole pixel each time and Y stays the same, so a row's pixels
            // are next to each other and are read 2 or 4 at a time, giving the same pixels as the loops below
            int x = internalX[bg - 2] >> 8;
            int y = internalY[bg - 2] >> 8;
            bool wrap = bgCnt[bg] & BIT(13);
            if (wrap)
                y &= sizeY - 1;
            else if (y < 0 || y >= sizeY)
                return endExtended(bg);
            uint32_t rowBase = dataBase + y * sizeX * ((bgCnt[bg] & BIT(2)) ? 2 : 1);
            uint32_t word = 0;
            int wordX = -1; // The first pixel of the word that was read last

            // With high-res 3D, engine B showing a row where the last display capture put this scanline, unscrolled,
            // shows that capture's 3D, so its pixels are tagged to be drawn from the capture's high-res frame
            uint32_t tag = 0;
            if (engine == 1 && core->gpu.marksCapture() && x == 0 && (bgCnt[bg] & BIT(2)))
                tag = core->gpu.captureTag(line, 0, core->memory.getReadPtr(0, rowBase));

            // Engine A showing the last capture, from any place, shows its 3D where its pixels had 3D
            const uint32_t *captured = nullptr;
            if (affineCapture(bg, line, dataBase, sizeX, &captured) && y < 192) {
                bool any = false;
                for (int i = 0; i < 256; i++, x++) {
                    int px = wrap ? (x & (sizeX - 1)) : x;
                    if (px < 0 || px >= sizeX) continue;
                    uint16_t pixel = core->memory.read<uint16_t>(0, rowBase + px * 2);
                    if (!(pixel & BIT(15))) continue;
                    bool is3D = !captured || (captured[y * 256 + px] & BIT(26));
                    any |= is3D;
                    drawBgPixel(bg, line, i, pixel | (is3D ? BIT(29) : 0));
                }
                if (any) noteCaptureLine(bg, line);
            }
            else if (bgCnt[bg] & BIT(2)) { // Direct color bitmap
                for (int i = 0; i < 256; i++, x++) {
                    int px = wrap ? (x & (sizeX - 1)) : x;
                    if (px < 0 || px >= sizeX) continue;
                    if ((px & ~1) != wordX) {
                        wordX = px & ~1;
                        word = core->memory.read<uint32_t>(0, rowBase + wordX * 2);
                    }
                    uint16_t pixel = word >> ((px & 1) * 16);
                    if (pixel & BIT(15))
                        drawBgPixel(bg, line, i, pixel | tag);
                }
            }
            else { // 256 color bitmap
                for (int i = 0; i < 256; i++, x++) {
                    int px = wrap ? (x & (sizeX - 1)) : x;
                    if (px < 0 || px >= sizeX) continue;
                    if ((px & ~3) != wordX) {
                        wordX = px & ~3;
                        word = core->memory.read<uint32_t>(0, rowBase + wordX);
                    }
                    if (uint8_t index = word >> ((px & 3) * 8))
                        drawBgPixel(bg, line, i, U8TO16(palette, index * 2) | BIT(15));
                }
            }
        }
        else if (const uint32_t *captured = nullptr; affineCapture(bg, line, dataBase, sizeX, &captured)) {
            // Engine A showing the last capture scaled or rotated shows its 3D where its pixels had 3D, which is only the
            // captured scanlines, the first 192 of the bitmap
            bool any = false;
            bool wrap = bgCnt[bg] & BIT(13);
            if (bgPC[bg - 2] == 0) {
                // Without rotation the line reads one row of the bitmap, so that row's checks are made once, and each
                // pixel takes its 3D mark from the same row of the source, moving bit 26 up to bit 29
                int y = rotscaleY >> 8;
                if (wrap) y &= sizeY - 1;
                if (!wrap && (y < 0 || y >= sizeY)) {
                    rotscaleX += bgPA[bg - 2] * 256;
                }
                else {
                    const uint32_t *row = (y < 192 && captured) ? &captured[y * 256] : nullptr;
                    uint32_t all = (y < 192 && !captured) ? BIT(29) : 0;
                    uint32_t rowBase = dataBase + y * sizeX * 2;
                    uint32_t marks = 0;
                    for (int i = 0; i < 256; i++) {
                        int x = (rotscaleX += bgPA[bg - 2]) >> 8;
                        if (wrap)
                            x &= sizeX - 1;
                        else if (x < 0 || x >= sizeX)
                            continue;
                        uint16_t pixel = core->memory.read<uint16_t>(0, rowBase + x * 2);
                        if (!(pixel & BIT(15))) continue;
                        uint32_t mark = row ? (row[x] & BIT(26)) << 3 : all;
                        marks |= mark;
                        drawBgPixel(bg, line, i, pixel | mark);
                    }
                    any = marks;
                }
            }
            else for (int i = 0; i < 256; i++) {
                int x = (rotscaleX += bgPA[bg - 2]) >> 8;
                int y = (rotscaleY += bgPC[bg - 2]) >> 8;
                if (wrap) {
                    x &= sizeX - 1;
                    y &= sizeY - 1;
                }
                else if (x < 0 || x >= sizeX || y < 0 || y >= sizeY) {
                    continue;
                }
                uint16_t pixel = core->memory.read<uint16_t>(0, dataBase + (y * sizeX + x) * 2);
                if (!(pixel & BIT(15))) continue;
                bool is3D = y < 192 && (!captured || (captured[y * 256 + x] & BIT(26)));
                any |= is3D;
                drawBgPixel(bg, line, i, pixel | (is3D ? BIT(29) : 0));
            }
            if (any) noteCaptureLine(bg, line);
        }
        else if (bgCnt[bg] & BIT(2)) { // Direct color bitmap
            // Draw a line
            for (int i = 0; i < 256; i++) {
                // Increment the rotscaled coordinates and remove the fraction
                int x = (rotscaleX += bgPA[bg - 2]) >> 8;
                int y = (rotscaleY += bgPC[bg - 2]) >> 8;

                // Handle display area overflow
                if (bgCnt[bg] & BIT(13)) { // Wraparound
                    x &= sizeX - 1;
                    y &= sizeY - 1;
                }
                else if (x < 0 || x >= sizeX || y < 0 || y >= sizeY) { // Transparent
                    continue;
                }

                // Draw a pixel if it isn't transparent
                uint16_t pixel = core->memory.read<uint16_t>(0, dataBase + (y * sizeX + x) * 2);
                if (pixel & BIT(15))
                    drawBgPixel(bg, line, i, pixel);
            }
        }
        else { // 256 color bitmap
            // Draw a line
            for (int i = 0; i < 256; i++) {
                // Increment the rotscaled coordinates and remove the fraction
                int x = (rotscaleX += bgPA[bg - 2]) >> 8;
                int y = (rotscaleY += bgPC[bg - 2]) >> 8;

                // Handle display area overflow
                if (bgCnt[bg] & BIT(13)) { // Wraparound
                    x &= sizeX - 1;
                    y &= sizeY - 1;
                }
                else if (x < 0 || x >= sizeX || y < 0 || y >= sizeY) { // Transparent
                    continue;
                }

                // Read the palette index for the current pixel
                uint8_t index = core->memory.read<uint8_t>(0, dataBase + y * sizeX + x);

                // Draw a pixel if it isn't transparent
                if (index)
                    drawBgPixel(bg, line, i, U8TO16(palette, index * 2) | BIT(15));
            }
        }
    }
    else { // Extended affine
        // Calculate the base data addresses
        uint32_t tileBase = bgVramAddr + ((bgCnt[bg] << 3) & 0x0F800) + ((dispCnt >> 11) & 0x70000);
        uint32_t indexBase = bgVramAddr + ((bgCnt[bg] << 12) & 0x3C000) + ((dispCnt >> 8) & 0x70000);

        // Get the bitmap size
        size_t size = 128 << ((bgCnt[bg] >> 14) & 0x3);

        // Use the standard palette by default
        uint8_t *pal = palette;

        // Without rotation or scaling, X moves by a whole pixel each time and Y stays the same, so each tile's row is
        // read once, the way text backgrounds are, giving the same pixels as the loop below
        if (bgPA[bg - 2] == 0x100 && bgPC[bg - 2] == 0) {
            int x = internalX[bg - 2] >> 8;
            int y = internalY[bg - 2] >> 8;
            bool wrap = bgCnt[bg] & BIT(13);
            if (wrap)
                y &= size - 1;
            else if (y < 0 || size_t(y) >= size)
                return endExtended(bg);

            for (int i = 0; i < 256;) {
                // Skip pixels outside the layer
                int tx = wrap ? ((x + i) & (size - 1)) : (x + i);
                if (!wrap && (tx < 0 || size_t(tx) >= size)) {
                    i++;
                    continue;
                }

                // Read the current tile, which covers the pixels up to its right edge
                int run = std::min(8 - (tx & 7), 256 - i);
                uint16_t tile = core->memory.read<uint16_t>(0, tileBase + ((y / 8) * (size / 8) + (tx / 8)) * 2);
                if (dispCnt & BIT(30)) {
                    if (!extPalettes[bg]) {
                        i += run;
                        continue;
                    }
                    pal = &extPalettes[bg][(tile >> 3) & 0x1E00];
                }

                // Read the tile's row of palette indices, flipped vertically if enabled, and draw its pixels
                uint32_t indexAddr = indexBase + (tile & 0x3FF) * 64 + (((tile & BIT(11)) ? (7 - y) : y) & 7) * 8;
                uint64_t indices = core->memory.read<uint32_t>(0, indexAddr) |
                    ((uint64_t)core->memory.read<uint32_t>(0, indexAddr + 4) << 32);
                for (int j = 0; j < run; j++) {
                    int column = ((tile & BIT(10)) ? (7 - tx - j) : (tx + j)) & 7;
                    if (uint8_t index = indices >> (column * 8))
                        drawBgPixel(bg, line, i + j, U8TO16(pal, index * 2) | BIT(15));
                }
                i += run;
            }
            return endExtended(bg);
        }

        // Turned a quarter, X stays the same along the line and only Y moves, like Bowser's Inside Story's Giant Battles
        // with the DS held sideways, so the tile and its palette are only looked up again when Y reaches another tile,
        // giving the same pixels as the loop below
        if (bgPA[bg - 2] == 0) {
            bool wrap = bgCnt[bg] & BIT(13);
            int x = rotscaleX >> 8;
            if (wrap)
                x &= size - 1;
            else if (x < 0 || size_t(x) >= size)
                return endExtended(bg);
            int lastRow = INT32_MIN; // The tile row read last, in source pixels / 8
            uint32_t rowAddr = 0; // The tile's address for the pixel's column, before the row within the tile
            bool flipY = false, skip = false;

            for (int i = 0; i < 256; i++) {
                int y = (rotscaleY += bgPC[bg - 2]) >> 8;
                if (wrap)
                    y &= size - 1;
                else if (y < 0 || size_t(y) >= size)
                    continue;

                // Read the tile when the line moves into another one
                if ((y >> 3) != lastRow) {
                    lastRow = y >> 3;
                    uint16_t tile = core->memory.read<uint16_t>(0, tileBase + ((y / 8) * (size / 8) + (x / 8)) * 2);
                    skip = false;
                    if (dispCnt & BIT(30)) {
                        if (!extPalettes[bg]) { skip = true; continue; }
                        pal = &extPalettes[bg][(tile >> 3) & 0x1E00];
                    }
                    flipY = tile & BIT(11);
                    rowAddr = indexBase + (tile & 0x3FF) * 64 + (((tile & BIT(10)) ? (7 - x) : x) & 7);
                }
                if (skip) continue;

                // Read the palette index for the pixel and draw it if it isn't transparent
                uint8_t index = core->memory.read<uint8_t>(0, rowAddr + ((flipY ? (7 - y) : y) & 7) * 8);
                if (index)
                    drawBgPixel(bg, line, i, U8TO16(pal, index * 2) | BIT(15));
            }
            return endExtended(bg);
        }

        // Draw a line of the layer
        for (int i = 0; i < 256; i++) {
            // Increment the rotscaled coordinates and remove the fraction
            int x = (rotscaleX += bgPA[bg - 2]) >> 8;
            int y = (rotscaleY += bgPC[bg - 2]) >> 8;

            // Handle display area overflow
            if (bgCnt[bg] & BIT(13)) { // Wraparound
                x &= size - 1;
                y &= size - 1;
            }
            else if (x < 0 || size_t(x) >= size || y < 0 || size_t(y) >= size) { // Transparent
                continue;
            }

            // Read the current tile
            uint32_t tileAddr = tileBase + ((y / 8) * (size / 8) + (x / 8)) * 2;
            uint16_t tile = core->memory.read<uint16_t>(0, tileAddr);

            // Switch to an extended palette selected by the tile if enabled
            if (dispCnt & BIT(30)) {
                if (!extPalettes[bg]) continue;
                pal = &extPalettes[bg][(tile >> 3) & 0x1E00];
            }

            // Read the palette index for the current pixel
            uint32_t indexAddr = indexBase + (tile & 0x3FF) * 64 + // Tile offset
                (((tile & BIT(11)) ? (7 - y) : y) & 7) * 8 + // Vertical offset, flipped if enabled
                (((tile & BIT(10)) ? (7 - x) : x) & 7); // Horizontal offset, flipped if enabled
            uint8_t index = core->memory.read<uint8_t>(0, indexAddr);

            // Draw the pixel if it isn't transparent
            if (index)
                drawBgPixel(bg, line, i, U8TO16(pal, index * 2) | BIT(15));
        }
    }

    endExtended(bg);
}

bool Gpu2D::affineCapture(int bg, int line, uint32_t dataBase, int sizeX, const uint32_t **captured) {
    // With high-res 3D, check whether engine A's direct color bitmap background is the last display capture, as it was
    // captured, and give the half of the capture's source frame with engine A's lines, which has bit 26 on 3D pixels, or
    // null if every pixel was 3D; a line can only keep one place it was read from
    return engine == 0 && (bgCnt[bg] & BIT(2)) && sizeX == 256 && core->gpu.marksCapture() && !captureLines[line].used &&
        core->gpu.affineCapture(core->memory.getReadPtr(0, dataBase), captured);
}

void Gpu2D::noteCaptureLine(int bg, int line) {
    // Keep where an affine background read the capture on this line, before its reference point moves to the next one
    CaptureLine &entry = captureLines[line];
    entry.x = internalX[bg - 2];
    entry.y = internalY[bg - 2];
    entry.pa = bgPA[bg - 2];
    entry.pb = bgPB[bg - 2];
    entry.pc = bgPC[bg - 2];
    entry.pd = bgPD[bg - 2];
    entry.used = true;
    frameCaptures = true;
}

void Gpu2D::endExtended(int bg) {
    // Increment the internal registers at the end of the scanline
    internalX[bg - 2] += bgPB[bg - 2];
    internalY[bg - 2] += bgPD[bg - 2];
}

void Gpu2D::drawExtendedGba(int bg, int line) {
    // Calculate the base data address
    // Modes 4 and 5 have two bitmaps that can be selected with DISPCNT bit 4
    uint8_t mode = dispCnt & 0x7;
    uint32_t dataBase = bgVramAddr + ((bgCnt[bg] << 3) & 0xF800) +
        ((mode > 3 && (dispCnt & BIT(4))) ? 0xA000 : 0);

    // Set the initial rotscale coordinates
    int rotscaleX = internalX[bg - 2] - bgPA[bg - 2];
    int rotscaleY = internalY[bg - 2] - bgPC[bg - 2];

    if (mode == 4) { // 256 color bitmap
        // Draw a line of the layer
        for (int i = 0; i < 240; i++) {
            // Increment the rotscaled coordinates and remove the fraction
            int x = (rotscaleX += bgPA[bg - 2]) >> 8;
            int y = (rotscaleY += bgPC[bg - 2]) >> 8;

            // Don't draw anything on display area overflow
            if (x < 0 || x >= 240 || y < 0 || y >= 160)
                continue;

            // Draw a pixel if it has a non-transparent palette index
            if (uint8_t index = core->memory.read<uint8_t>(1, dataBase + y * 240 + x))
                drawBgPixel(bg, line, i, U8TO16(palette, index * 2) | BIT(15));
        }
    }
    else { // Direct color bitmap
        // Get the bitmap size
        uint8_t sizeX = (mode == 5) ? 160 : 240;
        uint8_t sizeY = (mode == 5) ? 128 : 160;

        // Draw a line of the layer
        for (int i = 0; i < 240; i++) {
            // Increment the rotscaled coordinates and remove the fraction
            int x = (rotscaleX += bgPA[bg - 2]) >> 8;
            int y = (rotscaleY += bgPC[bg - 2]) >> 8;

            // Don't draw anything on display area overflow
            if (x < 0 || x >= sizeX || y < 0 || y >= sizeY)
                continue;

            // Draw a pixel, ignoring transparency
            uint16_t pixel = core->memory.read<uint16_t>(1, dataBase + (y * sizeX + x) * 2);
            drawBgPixel(bg, line, i, pixel | BIT(15));
        }
    }

    // Increment the internal registers at the end of the scanline
    internalX[bg - 2] += bgPB[bg - 2];
    internalY[bg - 2] += bgPD[bg - 2];
}

void Gpu2D::drawLarge(int bg, int line) {
    // Set the initial rotscale coordinates
    int rotscaleX = internalX[bg - 2] - bgPA[bg - 2];
    int rotscaleY = internalY[bg - 2] - bgPC[bg - 2];

    // Get the bitmap size
    int sizeX = ((bgCnt[bg] >> 14) & 0x3) ? 1024 : 512;
    int sizeY = ((bgCnt[bg] >> 14) & 0x3) ? 512 : 1024;

    // Draw a line of the layer
    for (int i = 0; i < 256; i++) {
        // Increment the rotscaled coordinates and remove the fraction
        int x = (rotscaleX += bgPA[bg - 2]) >> 8;
        int y = (rotscaleY += bgPC[bg - 2]) >> 8;

        // Handle display area overflow
        if (bgCnt[bg] & BIT(13)) { // Wraparound
            x &= sizeX - 1;
            y &= sizeY - 1;
        }
        else if (x < 0 || x >= sizeX || y < 0 || y >= sizeY) { // Transparent
            continue;
        }

        // A full large bitmap requires 512KB of VRAM, but engine B can only use 128KB
        // For engine B, wrap the 128KB bitmap 4 times to cover the full area
        if (engine == 1)
            y &= (sizeY / 4) - 1;

        // Read the palette index for the current pixel
        uint8_t index = core->memory.read<uint8_t>(0, bgVramAddr + y * sizeX + x);

        // Draw a pixel if it isn't transparent
        if (index)
            drawBgPixel(bg, line, i, U8TO16(palette, index * 2) | BIT(15));
    }

    // Increment the internal registers at the end of the scanline
    internalX[bg - 2] += bgPB[bg - 2];
    internalY[bg - 2] += bgPD[bg - 2];
}

// Object widths and heights by shape and size
static const uint8_t objSizes[] = {
    8, 8, 16, 16, 32, 32, 64, 64, // Square
    16, 8, 32, 8, 32, 16, 64, 32, // Horizontal
    8, 16, 8, 32, 16, 32, 32, 64, // Vertical
    0, 0, 0, 0, 0, 0, 0, 0 // Prohibited
};

template <bool gbaMode> void Gpu2D::drawObjects(int line, bool window) {
    // Loop through and draw the 128 sprites in OAM
    for (int i = 0; i < 128; i++) {
        // Skip objects that are disabled, are/aren't window type, or aren't on the line, by what their first 2 attributes
        // gave when they last changed, as worked out below
        uint32_t attrs = U8TO32(oam, i * 8);
        if (attrs != objAttrs[i]) {
            uint8_t byte = attrs >> 8;
            objAttrs[i] = attrs;
            objPass[i] = ((byte & 0x3) == 2) ? 0 : (((byte >> 2) & 0x3) == 2) ? 1 : 2;
            int top = attrs & 0xFF;
            objTop[i] = (top >= 192) ? (top - 256) : top;
            objHeight[i] = objSizes[((attrs >> 11) & 0x18) | ((attrs >> 29) & 0x6) | 1] << ((attrs & 0x300) == 0x300);
        }
        if (objPass[i] != (window ? 1 : 2) ||
                uint32_t(((attrs & BIT(12)) ? (line - (line % (((mosaic >> 12) & 0xF) + 1))) : line) - objTop[i]) >= objHeight[i])
            continue;

        // Get an object's 6 attribute bytes (the unused 2 bytes are for rotscale)
        uint16_t object[3] = { U8TO16(oam, i * 8 + 0), U8TO16(oam, i * 8 + 2), U8TO16(oam, i * 8 + 4) };

        // Get the object's dimensions based on its shape and size
        uint8_t type = (object[0] >> 10) & 0x3;
        const uint8_t *size = &objSizes[((object[0] >> 11) & 0x18) | ((object[1] >> 13) & 0x6)];
        const uint8_t width = size[0];
        const uint8_t height = size[1];

        // Double the object bounds for rotscale objects with the double size bit set
        bool shift = ((object[0] & 0x300) == 0x300);
        uint8_t width2 = width << shift;
        uint8_t height2 = height << shift;

        // Get the Y coordinate and wrap it around if it exceeds the screen bounds
        int y = object[0] & 0xFF;
        if (y >= 192) y -= 256;

        // Adjust the Y-coordinate within the sprite based on vertical mosaic
        int spriteY = ((object[0] & BIT(12)) ? (line - (line % (((mosaic >> 12) & 0xF) + 1))) : line) - y;
        if (spriteY < 0 || spriteY >= height2)
            continue;

        // Get the X coordinate and wrap it around if it exceeds the screen bounds
        int x = object[1] & 0x1FF;
        if (x >= 256) x -= 512;

        // Objects are higher priority than background layers, so the priority is given a little boost
        int8_t priority = ((object[2] >> 10) & 0x3) - 1;

        // Draw bitmap objects
        if (!gbaMode && type == 3) {
            uint32_t dataBase;
            int bitmapWidth;

            // Determine the address and width of the bitmap
            if (dispCnt & BIT(6)) { // 1D mapping
                dataBase = objVramAddr + (object[2] & 0x3FF) * ((dispCnt & BIT(22)) ? 256 : 128);
                bitmapWidth = width;
            }
            else { // 2D mapping
                uint8_t xMask = (dispCnt & BIT(5)) ? 0x1F : 0x0F;
                dataBase = objVramAddr + (object[2] & xMask) * 0x10 + (object[2] & 0x3FF & ~xMask) * 0x80;
                bitmapWidth = (dispCnt & BIT(5)) ? 256 : 128;
            }

            // Every pixel of a bitmap in unmapped VRAM reads as 0, which is transparent, so it can be skipped
            if (core->memory.vramUnmapped9(dataBase, height * bitmapWidth * 2))
                continue;

            if (object[0] & BIT(8)) { // Rotscale
                // Get the rotscale parameters
                int16_t params[4] = {
                    (int16_t)U8TO16(oam, ((object[1] >> 9) & 0x1F) * 0x20 + 0x06),
                    (int16_t)U8TO16(oam, ((object[1] >> 9) & 0x1F) * 0x20 + 0x0E),
                    (int16_t)U8TO16(oam, ((object[1] >> 9) & 0x1F) * 0x20 + 0x16),
                    (int16_t)U8TO16(oam, ((object[1] >> 9) & 0x1F) * 0x20 + 0x1E)
                };

                // Draw a line of the object
                for (int j = 0; j < width2; j++) {
                    int offset = x + j;
                    if (offset < 0 || offset >= (gbaMode ? 240 : 256)) continue;

                    // Calculate the rotscaled X coordinate relative to the object
                    int rotscaleX = ((params[0] * (j - width2 / 2) + params[1] * (spriteY - height2 / 2)) >> 8) + width / 2;
                    if (rotscaleX < 0 || rotscaleX >= width) continue;

                    // Calculate the rotscaled Y coordinate relative to the object
                    int rotscaleY = ((params[2] * (j - width2 / 2) + params[3] * (spriteY - height2 / 2)) >> 8) + height / 2;
                    if (rotscaleY < 0 || rotscaleY >= height) continue;

                    // Draw a pixel
                    uint16_t pixel = core->memory.read<uint16_t>(0, dataBase + (rotscaleY * bitmapWidth + rotscaleX) * 2);
                    if (pixel & BIT(15))
                        drawObjPixel(line, offset, pixel, priority);
                }
            }
            else {
                // Adjust the bitmap offset based on whether or not the sprite is vertically flipped
                dataBase += ((object[1] & BIT(13)) ? (height - spriteY - 1) : spriteY) * bitmapWidth * 2;

                // With high-res 3D, an engine B object row where the last display capture put this scanline's pixels
                // under it shows that capture's 3D, so its pixels are tagged to be drawn from the capture's high-res
                // frame, as for backgrounds
                uint32_t tag = 0;
                if (engine == 1 && core->gpu.marksCapture() && !(object[1] & BIT(12)))
                    tag = core->gpu.captureTag(line, x, core->memory.getReadPtr(0, dataBase));

                // Draw a line of the object, reading 2 pixels at a time and skipping pairs with nothing to draw
                uint32_t pair = 0;
                for (int j = 0; j < width; j++) {
                    if (!(j & 1)) {
                        pair = core->memory.read<uint32_t>(0, dataBase + j * 2);
                        if (!(pair & 0x80008000)) {
                            j++;
                            continue;
                        }
                    }

                    // Determine the horizontal pixel offset based on whether or not the sprite is horizontally flipped
                    int offset = (object[1] & BIT(12)) ? (x + width - j - 1) : (x + j);
                    if (offset < 0 || offset >= (gbaMode ? 240 : 256)) continue;

                    // Draw a pixel
                    uint16_t pixel = pair >> ((j & 1) * 16);
                    if (pixel & BIT(15))
                        drawObjPixel(line, offset, pixel | tag, priority);
                }
            }
            continue;
        }

        // Get the base tile address
        uint32_t tileBase;
        if (gbaMode) {
            tileBase = 0x6010000 + (object[2] & 0x3FF) * 32;
        }
        else {
            // On the DS, the boundary between tiles can be 32, 64, 128, or 256 bytes for 1D tile mapping
            uint16_t bound = (dispCnt & BIT(4)) ? (32 << ((dispCnt >> 20) & 0x3)) : 32;
            tileBase = objVramAddr + (object[2] & 0x3FF) * bound;
        }

        if (object[0] & BIT(8)) { // Rotscale
            // Get the rotscale parameters
            int16_t params[4] = {
                (int16_t)U8TO16(oam, ((object[1] >> 9) & 0x1F) * 0x20 + 0x06),
                (int16_t)U8TO16(oam, ((object[1] >> 9) & 0x1F) * 0x20 + 0x0E),
                (int16_t)U8TO16(oam, ((object[1] >> 9) & 0x1F) * 0x20 + 0x16),
                (int16_t)U8TO16(oam, ((object[1] >> 9) & 0x1F) * 0x20 + 0x1E)
            };

            if (object[0] & BIT(13)) { // 8-bit
                int mapWidth = (dispCnt & BIT(gbaMode ? 6 : 4)) ? width : 128;

                // Get the object's palette
                uint8_t *pal;
                if (dispCnt & BIT(31)) { // Extended palette
                    // In extended palette mode, the object can select from multiple 256-color palettes
                    if (!extPalettes[4]) continue;
                    pal = &extPalettes[4][(object[2] & 0xF000) >> 3];
                }
                else { // Standard palette
                    pal = &palette[0x200];
                }

                // Draw a line of the object
                for (int j = 0; j < width2; j++) {
                    int offset = x + j;
                    if (offset < 0 || offset >= (gbaMode ? 240 : 256)) continue;

                    // Calculate the rotscaled X coordinate relative to the object
                    int rotscaleX = ((params[0] * (j - width2 / 2) + params[1] * (spriteY - height2 / 2)) >> 8) + width / 2;
                    if (rotscaleX < 0 || rotscaleX >= width) continue;

                    // Calculate the rotscaled Y coordinate relative to the object
                    int rotscaleY = ((params[2] * (j - width2 / 2) + params[3] * (spriteY - height2 / 2)) >> 8) + height / 2;
                    if (rotscaleY < 0 || rotscaleY >= height) continue;

                    // Get the palette index for the current pixel
                    uint8_t index = core->memory.read<uint8_t>(gbaMode, tileBase +
                        ((rotscaleY / 8) * mapWidth + rotscaleY % 8) * 8 + (rotscaleX / 8) * 64 + rotscaleX % 8);

                    if (index && type == 2) { // Object window
                        // Mark object window pixels with an extra bit, and don't draw anything
                        objWindow[offset] = true;
                    }
                    else {
                        // Draw a pixel, marking semi-transparent pixels with an extra bit
                        if (index)
                            drawObjPixel(line, offset, ((type == 1) << 25) | BIT(15) | U8TO16(pal, index * 2), priority);

                        // Update the priority even if the pixel is transparent
                        // This is a quirky behavior of the GBA, but it seems to have been fixed on the DS
                        if (gbaMode && priority < priorities[0][offset] && blendBits[0][offset] == 4)
                            priorities[0][offset] = priority;
                    }
                }
            }
            else { // 4-bit
                int mapWidth = (dispCnt & BIT(gbaMode ? 6 : 4)) ? width : 256;

                // Get the object's palette
                // In 4-bit mode, the object can select from multiple 16-color palettes
                uint8_t *pal = &palette[0x200 + ((object[2] & 0xF000) >> 12) * 32];

                // Draw a line of the object
                for (int j = 0; j < width2; j++) {
                    int offset = x + j;
                    if (offset < 0 || offset >= (gbaMode ? 240 : 256)) continue;

                    // Calculate the rotscaled X coordinate relative to the object
                    int rotscaleX = ((params[0] * (j - width2 / 2) + params[1] * (spriteY - height2 / 2)) >> 8) + width / 2;
                    if (rotscaleX < 0 || rotscaleX >= width) continue;

                    // Calculate the rotscaled Y coordinate relative to the object
                    int rotscaleY = ((params[2] * (j - width2 / 2) + params[3] * (spriteY - height2 / 2)) >> 8) + height / 2;
                    if (rotscaleY < 0 || rotscaleY >= height) continue;

                    // Get the palette index for the current pixel
                    uint8_t index = core->memory.read<uint8_t>(gbaMode, tileBase +
                        ((rotscaleY / 8) * mapWidth + rotscaleY % 8) * 4 + (rotscaleX / 8) * 32 + (rotscaleX % 8) / 2);
                    index = (rotscaleX & 1) ? ((index & 0xF0) >> 4) : (index & 0x0F);

                    if (index && type == 2) { // Object window
                        // Mark object window pixels with an extra bit, and don't draw anything
                        objWindow[offset] = true;
                    }
                    else {
                        // Draw a pixel, marking semi-transparent pixels with an extra bit
                        if (index)
                            drawObjPixel(line, offset, ((type == 1) << 25) | BIT(15) | U8TO16(pal, index * 2), priority);

                        // Update the priority even if the pixel is transparent
                        // This is a quirky behavior of the GBA, but it seems to have been fixed on the DS
                        if (gbaMode && priority < priorities[0][offset] && blendBits[0][offset] == 4)
                            priorities[0][offset] = priority;
                    }
                }
            }
        }
        else if (object[0] & BIT(13)) { // 8-bit
            // Adjust the current tile to align with the current Y coordinate relative to the object
            int mapWidth = (dispCnt & BIT(gbaMode ? 6 : 4)) ? width : 128;
            if (object[1] & BIT(13)) // Vertical flip
                tileBase += (7 - (spriteY % 8) + ((height - 1 - spriteY) / 8) * mapWidth) * 8;
            else
                tileBase += ((spriteY % 8) + (spriteY / 8) * mapWidth) * 8;

            // Get the object's palette
            uint8_t *pal;
            if (dispCnt & BIT(31)) { // Extended palette
                // In extended palette mode, the object can select from multiple 256-color palettes
                if (!extPalettes[4]) continue;
                pal = &extPalettes[4][(object[2] & 0xF000) >> 3];
            }
            else { // Standard palette
                pal = &palette[0x200];
            }

            // Draw a line of the object, reading the palette indices of each tile's row at once
            uint64_t indices = 0;
            for (int j = 0; j < width; j++) {
                if (!(j & 7)) {
                    uint32_t indexAddr = tileBase + (j / 8) * 64;
                    indices = core->memory.read<uint32_t>(gbaMode, indexAddr) |
                        ((uint64_t)core->memory.read<uint32_t>(gbaMode, indexAddr + 4) << 32);

                    // On the DS, a row of transparent pixels changes nothing, so it can be skipped
                    if (!gbaMode && !indices) {
                        j += 7;
                        continue;
                    }
                }

                // Determine the horizontal pixel offset based on whether or not the sprite is horizontally flipped
                int offset = (object[1] & BIT(12)) ? (x + width - j - 1) : (x + j);
                if (offset < 0 || offset >= (gbaMode ? 240 : 256)) continue;

                // Get the palette index for the current pixel
                uint8_t index = indices >> ((j & 7) * 8);

                if (index && type == 2) { // Object window
                    // Mark object window pixels with an extra bit, and don't draw anything
                    objWindow[offset] = true;
                }
                else {
                    // Draw a pixel, marking semi-transparent pixels with an extra bit
                    if (index)
                        drawObjPixel(line, offset, ((type == 1) << 25) | BIT(15) | U8TO16(pal, index * 2), priority);

                    // Update the priority even if the pixel is transparent
                    // This is a quirky behavior of the GBA, but it seems to have been fixed on the DS
                    if (gbaMode && priority < priorities[0][offset] && blendBits[0][offset] == 4)
                        priorities[0][offset] = priority;
                }
            }
        }
        else { // 4-bit
            // Adjust the current tile to align with the current Y coordinate relative to the object
            int mapWidth = (dispCnt & BIT(gbaMode ? 6 : 4)) ? width : 256;
            if (object[1] & BIT(13)) // Vertical flip
                tileBase += (7 - (spriteY % 8) + ((height - 1 - spriteY) / 8) * mapWidth) * 4;
            else
                tileBase += ((spriteY % 8) + (spriteY / 8) * mapWidth) * 4;

            // Get the palette of the object
            // In 4-bit mode, the object can select from multiple 16-color palettes
            uint8_t *pal = &palette[0x200 + ((object[2] & 0xF000) >> 12) * 32];

            // Draw a line of the object, reading the palette indices of each tile's row at once
            uint32_t indices = 0;
            for (int j = 0; j < width; j++) {
                if (!(j & 7)) {
                    indices = core->memory.read<uint32_t>(gbaMode, tileBase + (j / 8) * 32);

                    // On the DS, a row of transparent pixels changes nothing, so it can be skipped
                    if (!gbaMode && !indices) {
                        j += 7;
                        continue;
                    }
                }

                // Determine the horizontal pixel offset based on whether or not the sprite is horizontally flipped
                int offset = (object[1] & BIT(12)) ? (x + width - j - 1) : (x + j);
                if (offset < 0 || offset >= (gbaMode ? 240 : 256)) continue;

                // Get the palette index for the current pixel
                uint8_t index = (indices >> ((j & 7) * 4)) & 0xF;

                if (index && type == 2) { // Object window
                    // Mark object window pixels with an extra bit, and don't draw anything
                    objWindow[offset] = true;
                }
                else {
                    // Draw a pixel, marking semi-transparent pixels with an extra bit
                    if (index)
                        drawObjPixel(line, offset, ((type == 1) << 25) | BIT(15) | U8TO16(pal, index * 2), priority);

                    // Update the priority even if the pixel is transparent
                    // This is a quirky behavior of the GBA, but it seems to have been fixed on the DS
                    if (gbaMode && priority < priorities[0][offset] && blendBits[0][offset] == 4)
                        priorities[0][offset] = priority;
                }
            }
        }
    }
}

void Gpu2D::writeDispCnt(uint32_t mask, uint32_t value) {
    if (queue) queue->push({ Gpu2DEntry::DISPCNT, 0, mask, value });
    // Write to the DISPCNT register
    mask &= ((engine == 0) ? 0xFFFFFFFF : 0xC0B1FFF7);
    dispCnt = (dispCnt & ~mask) | (value & mask);
    if (core->gbaMode) dispCnt &= 0xFFFF;
}

void Gpu2D::writeBgCnt(int bg, uint16_t mask, uint16_t value) {
    if (queue) queue->push({ Gpu2DEntry::BGCNT, uint8_t(bg), mask, value });
    // Write to one of the BGCNT registers
    if (core->gbaMode && bg < 2) mask &= 0xDFFF;
    bgCnt[bg] = (bgCnt[bg] & ~mask) | (value & mask);
}

void Gpu2D::writeBgHOfs(int bg, uint16_t mask, uint16_t value) {
    if (queue) queue->push({ Gpu2DEntry::BGHOFS, uint8_t(bg), mask, value });
    // Write to one of the BGHOFS registers
    mask &= 0x01FF;
    bgHOfs[bg] = (bgHOfs[bg] & ~mask) | (value & mask);
}

void Gpu2D::writeBgVOfs(int bg, uint16_t mask, uint16_t value) {
    if (queue) queue->push({ Gpu2DEntry::BGVOFS, uint8_t(bg), mask, value });
    // Write to one of the BGVOFS registers
    mask &= 0x01FF;
    bgVOfs[bg] = (bgVOfs[bg] & ~mask) | (value & mask);
}

void Gpu2D::writeBgPA(int bg, uint16_t mask, uint16_t value) {
    if (queue) queue->push({ Gpu2DEntry::BGPA, uint8_t(bg), mask, value });
    // Write to one of the BGPA registers
    bgPA[bg - 2] = (bgPA[bg - 2] & ~mask) | (value & mask);
}

void Gpu2D::writeBgPB(int bg, uint16_t mask, uint16_t value) {
    if (queue) queue->push({ Gpu2DEntry::BGPB, uint8_t(bg), mask, value });
    // Write to one of the BGPB registers
    bgPB[bg - 2] = (bgPB[bg - 2] & ~mask) | (value & mask);
}

void Gpu2D::writeBgPC(int bg, uint16_t mask, uint16_t value) {
    if (queue) queue->push({ Gpu2DEntry::BGPC, uint8_t(bg), mask, value });
    // Write to one of the BGPC registers
    bgPC[bg - 2] = (bgPC[bg - 2] & ~mask) | (value & mask);
}

void Gpu2D::writeBgPD(int bg, uint16_t mask, uint16_t value) {
    if (queue) queue->push({ Gpu2DEntry::BGPD, uint8_t(bg), mask, value });
    // Write to one of the BGPD registers
    bgPD[bg - 2] = (bgPD[bg - 2] & ~mask) | (value & mask);
}

void Gpu2D::writeBgX(int bg, uint32_t mask, uint32_t value) {
    if (queue) queue->push({ Gpu2DEntry::BGX, uint8_t(bg), mask, value });
    // Write to one of the BGX registers
    mask &= 0x0FFFFFFF;
    bgX[bg - 2] = (bgX[bg - 2] & ~mask) | (value & mask);

    // Extend the sign to 32 bits
    if (bgX[bg - 2] & BIT(27)) bgX[bg - 2] |= 0xF0000000; else bgX[bg - 2] &= ~0xF0000000;

    // Reload the internal register
    internalX[bg - 2] = bgX[bg - 2];
}

void Gpu2D::writeBgY(int bg, uint32_t mask, uint32_t value) {
    if (queue) queue->push({ Gpu2DEntry::BGY, uint8_t(bg), mask, value });
    // Write to one of the BGY registers
    mask &= 0x0FFFFFFF;
    bgY[bg - 2] = (bgY[bg - 2] & ~mask) | (value & mask);

    // Extend the sign to 32 bits
    if (bgY[bg - 2] & BIT(27)) bgY[bg - 2] |= 0xF0000000; else bgY[bg - 2] &= ~0xF0000000;

    // Reload the internal register
    internalY[bg - 2] = bgY[bg - 2];
}


void Gpu2D::writeWinH(int win, uint16_t mask, uint16_t value) {
    if (queue) queue->push({ Gpu2DEntry::WINH, uint8_t(win), mask, value });
    // Write to one of the WINH registers
    if (mask & 0x00FF) winX2[win] = (value & 0x00FF) >> 0;
    if (mask & 0xFF00) winX1[win] = (value & 0xFF00) >> 8;

    // Invert the window if X1 exceeds X2
    if ((winHFlip[win] = (winX1[win] > winX2[win])))
        SWAP(winX1[win], winX2[win]);
}

void Gpu2D::writeWinV(int win, uint16_t mask, uint16_t value) {
    if (queue) queue->push({ Gpu2DEntry::WINV, uint8_t(win), mask, value });
    // Write to one of the WINV registers
    if (mask & 0x00FF) winY2[win] = (value & 0x00FF) >> 0;
    if (mask & 0xFF00) winY1[win] = (value & 0xFF00) >> 8;
}

void Gpu2D::writeWinIn(uint16_t mask, uint16_t value) {
    if (queue) queue->push({ Gpu2DEntry::WININ, 0, mask, value });
    // Write to the WININ register
    mask &= 0x3F3F;
    winIn = (winIn & ~mask) | (value & mask);
}

void Gpu2D::writeWinOut(uint16_t mask, uint16_t value) {
    if (queue) queue->push({ Gpu2DEntry::WINOUT, 0, mask, value });
    // Write to the WINOUT register
    mask &= 0x3F3F;
    winOut = (winOut & ~mask) | (value & mask);
}

void Gpu2D::writeMosaic(uint16_t mask, uint16_t value) {
    if (queue) queue->push({ Gpu2DEntry::MOSAIC, 0, mask, value });
    // Write to the MOSAIC register
    mosaic = (mosaic & ~mask) | (value & mask);
}

void Gpu2D::writeBldCnt(uint16_t mask, uint16_t value) {
    if (queue) queue->push({ Gpu2DEntry::BLDCNT, 0, mask, value });
    // Write to the BLDCNT register
    mask &= 0x3FFF;
    bldCnt = (bldCnt & ~mask) | (value & mask);
}

void Gpu2D::writeBldAlpha(uint16_t mask, uint16_t value) {
    if (queue) queue->push({ Gpu2DEntry::BLDALPHA, 0, mask, value });
    // Write to the BLDALPHA register
    mask &= 0x1F1F;
    bldAlpha = (bldAlpha & ~mask) | (value & mask);
}

void Gpu2D::writeBldY(uint8_t value) {
    if (queue) queue->push({ Gpu2DEntry::BLDY, 0, 0xFF, value });
    // Write to the BLDY register
    bldY = value & 0x1F;
    if (bldY > 16) bldY = 16;
}

void Gpu2D::writeMasterBright(uint16_t mask, uint16_t value) {
    if (queue) queue->push({ Gpu2DEntry::MASTER_BRIGHT, 0, mask, value });
    // Write to the MASTER_BRIGHT register
    mask &= 0xC01F;
    masterBright = (masterBright & ~mask) | (value & mask);
}
