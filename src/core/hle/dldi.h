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

class Core;

enum DldiFunc {
    DLDI_START = 0xF0000000,
    DLDI_INSERT,
    DLDI_READ,
    DLDI_WRITE,
    DLDI_CLEAR,
    DLDI_STOP
};

class Dldi {
public:
    Dldi(Core *core): core(core) {}
    ~Dldi();

    void patchRom(uint8_t *rom, uint32_t offset, uint32_t size);
    bool isPatched() { return patched; }
    void setPatched() { patched = true; }
    bool isHomebrew() const { return homebrew; }
    void setHomebrew(bool value) { homebrew = value; }

    int startup();
    int isInserted();
    int readSectors(bool arm7, uint32_t sector, uint32_t numSectors, uint32_t buf);
    int writeSectors(bool arm7, uint32_t sector, uint32_t numSectors, uint32_t buf);
    int clearStatus();
    int shutdown();

private:
    Core *core;
    std::atomic<bool> patched{false};
    bool homebrew = false;
    FILE *sdImage = nullptr;
};
