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
#include <cstdio>
#include <string>
#include <vector>

struct DatabaseCheat {
    std::string name, note;
    std::vector<uint32_t> code;
    int category = -1; // In the categories list, or -1 for none
};

struct DatabaseCategory {
    std::string name, note;
    bool single = false; // Whether only one of its cheats should be on at a time
};

enum DatabaseResult {
    DATABASE_SUCCESS,
    DATABASE_OTHER_VERSION, // Cheats were found for the game code, but not for this exact ROM
    DATABASE_GAME_FAIL,
    DATABASE_FORMAT_FAIL,
    DATABASE_FILE_FAIL
};

// Reads a DS game's Action Replay codes from a usrcheat.dat, the cheat database made for R4 flashcarts
class CheatDatabase {
public:
    std::string game; // The game's name in the database
    std::vector<DatabaseCategory> categories;
    std::vector<DatabaseCheat> cheats;

    DatabaseResult load(const std::string &path, const std::string &romPath);

private:
    bool parse(const std::vector<uint8_t> &data);
};
