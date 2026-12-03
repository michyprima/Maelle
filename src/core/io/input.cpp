/*
    Copyright 2019-2026 Hydr8gon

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

#ifdef FRAME_LOG
#include <coreinit/time.h>
#endif

#include "../core.h"

void Input::saveState(FILE *file) {
    // Write state data to the file
    fwrite(keyCnt, 2, sizeof(keyCnt) / 2, file);
    fwrite(&lastKeys, sizeof(lastKeys), 1, file);
}

void Input::loadState(FILE *file, uint32_t) {
    // Read state data from the file
    fread(keyCnt, 2, sizeof(keyCnt) / 2, file);
    fread(&lastKeys, sizeof(lastKeys), 1, file);

    // Loading opens the lid, which is seen as closed until the next update if the game was asleep, so it wakes up
    lidWanted.store(false);
    lidClosed = core->interpreter[1].halted & BIT(2);
}

void Input::update() {
    // Close or open the lid; opening it sends the ARM7 an interrupt (GBATEK, DS Keypad), and the GBA doesn't have one
    bool lid = lidWanted.load() && !core->gbaMode;
    if (lidClosed && !lid && !core->gbaMode) core->interpreter[1].sendInterrupt(22);
    lidClosed = lid;

    // Send keypad interrupts for key changes, once per frame since the frontend changes keys from another thread
    uint16_t keys = this->keys();
    if (keys == lastKeys) return;
    for (int i = 0; i < 2; i++) {
        if (~keyCnt[i] & BIT(14)) continue;

        // Interrupts are sent when the condition becomes true: all keys held for AND, any key held for OR
        uint16_t mask = keyCnt[i] & 0x03FF, before = lastKeys & mask, after = keys & mask;
        bool wasMet = (keyCnt[i] & BIT(15)) ? (before == 0) : (before != mask);
        bool isMet = (keyCnt[i] & BIT(15)) ? (after == 0) : (after != mask);
        if (!wasMet && isMet) core->interpreter[i].sendInterrupt(12);
    }
    lastKeys = keys;
}

#ifdef FRAME_LOG
void Input::noteKeyRead() {
    // Note when the game first read a watched key as pressed, and the frame that could first show it
    readTick = OSGetSystemTick();
    readFrame = core->gpu.frameNumber;
    watchKeys = 0;
    watchPen = false;
    __sync_synchronize();
    readCount = readCount + 1;
}
#endif

void Input::writeKeyCnt(int cpu, uint16_t mask, uint16_t value) {
    // Write to one of the KEYCNT registers
    mask &= 0xC3FF;
    keyCnt[cpu] = (keyCnt[cpu] & ~mask) | (value & mask);
}

void Input::pressKey(int key) {
    // Clear key bits to indicate presses
    if (key < 10) // A, B, select, start, right, left, up, down, R, L
        keyInput &= ~BIT(key);
    else if (key < 12) // X, Y
        extKeyIn &= ~BIT(key - 10);
}

void Input::releaseKey(int key) {
    // Set key bits to indicate releases
    if (key < 10) // A, B, select, start, right, left, up, down, R, L
        keyInput |= BIT(key);
    else if (key < 12) // X, Y
        extKeyIn |= BIT(key - 10);
}

void Input::pressScreen() {
    // Clear the pen down bit to indicate a touch press
    extKeyIn &= ~BIT(6);
}

void Input::releaseScreen() {
    // Set the pen down bit to indicate a touch release
    extKeyIn |= BIT(6);
}
