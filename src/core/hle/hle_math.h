/*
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

#include <cstdint>

class Core;

// Finds copies of common math routines in ARM9 code, which Interpreter::hleMath runs natively
namespace HleMath {
    // An undefined instruction that stands for a routine in compiled blocks, with its number in the low bits
    const uint32_t OPCODE = 0xE7F000F0;

    int find(Core *core, uint32_t address);
    uint32_t size(int id);
}
