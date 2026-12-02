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
#include <mutex>
#include <string>
#include <vector>

class Core;

struct ARCheat {
    std::string name;
    std::vector<uint32_t> code;
    std::vector<std::string> notes; // Other lines in the file, like what the cheat does
    bool enabled = false;

    void setOnlyOne(const std::string &category);
};

class ActionReplay {
public:
    std::vector<ARCheat> cheats;

    ActionReplay(Core *core): core(core) {}
    void setPath(std::string path);
    void setFd(int fd);

    bool loadCheats();
    bool saveCheats();
    void enableCheat(size_t index);
    void applyCheats();

private:
    Core *core;
    std::mutex mutex;
    std::string path;
    int fd = -1;
    uint32_t counter = 0; // Used by C5 codes, and kept between frames so they can count them

    FILE *openFile(const char *mode);
};
