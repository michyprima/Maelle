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

#pragma once

#include <cstdint>
#include <cstdio>

class Core;

class Timers {
public:
    Timers(Core *core, bool arm7): core(core), arm7(arm7) {}
    void saveState(FILE *file);
    void loadState(FILE *file, uint32_t version);

    void resetCycles();
    void overflow(int timer);

    uint16_t readTmCntH(int timer) { return tmCntH[timer]; }
    uint16_t readTmCntL(int timer);

    void writeTmCntL(int timer, uint16_t mask, uint16_t value);
    void writeTmCntH(int timer, uint16_t mask, uint16_t value);

private:
    Core *core;
    bool arm7;

    uint16_t timers[4] = {};
    uint8_t shifts[4] = {};
    uint32_t endCycles[4] = {};

    uint16_t tmCntL[4] = {};
    uint16_t tmCntH[4] = {};

    // Whether a timer is running on the scheduler, instead of counting the previous timer's overflows
    bool scheduled(int timer) { return (tmCntH[timer] & BIT(7)) && (timer == 0 || !(tmCntH[timer] & BIT(2))); }
    void reload(int timer);
    uint16_t counter(int timer);
};
