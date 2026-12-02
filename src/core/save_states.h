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

#include <cstdint>
#include <deque>
#include <string>
#include <vector>

class Core;

enum StateResult {
    STATE_SUCCESS,
    STATE_FILE_FAIL,
    STATE_FORMAT_FAIL,
    STATE_VERSION_FAIL,
    STATE_OTHER_MODE // Only for listed states, which load but switch between DS and DSi mode without all that starting in it does
};

// A picture kept at the end of a state's file, past what loading reads, with 3 bytes for each pixel
struct StateImage {
    int width = 0, height = 0;
    std::vector<uint8_t> pixels;
};

struct StateInfo {
    uint32_t size = 0; // The file's, with the picture
    bool dsiMode = false, gbaMode = false; // What was running when it was saved
};

class SaveStates {
public:
    SaveStates(Core *core): core(core) {}
    void setPath(std::string path, bool gba);
    void setFd(int fd, bool gba);

    // Without a path, these use the quick state
    StateResult checkState(const std::string &path = "");
    bool saveState(const std::string &path = "", const StateImage *image = nullptr);
    bool loadState(const std::string &path = "");

    // The game's other states are in a folder of its own beside the quick one, named by when they were saved
    std::vector<std::string> listStates(); // Their names without the extension, newest first
    std::string listedPath(const std::string &name);
    bool saveListed(const StateImage &image, const std::string &replaced = "");
    bool deleteListed(const std::string &name);
    std::string quickPath();
    static bool readImage(const std::string &path, StateImage &image, StateInfo &info);

    template <typename F> static void writeFifo(F &fifo, FILE *file);
    template <typename F> static void readFifo(F &fifo, FILE *file);

private:
    Core *core;
    std::string ndsPath, gbaPath;
    int ndsFd = -1, gbaFd = -1;

    static const char *stateTag;
    static const uint32_t stateVersion;
    static const uint32_t oldestVersion;

    FILE *openFile(const char *mode, const std::string &path = "");
    std::string stateFolder();
};

template <typename F> void SaveStates::writeFifo(F &fifo, FILE *file) {
    // Parse a FIFO and save its values
    uint32_t count = fifo.size();
    fwrite(&count, sizeof(count), 1, file);
    for (uint32_t i = 0; i < count; i++)
        fwrite(&fifo[i], sizeof(fifo[i]), 1, file);
}

template <typename F> void SaveStates::readFifo(F &fifo, FILE *file) {
    // Reset and reload a FIFO with saved values
    fifo.clear();
    uint32_t count; typename F::value_type value;
    fread(&count, sizeof(count), 1, file);
    for (uint32_t i = 0; i < count; i++) {
        fread(&value, sizeof(value), 1, file);
        fifo.push_back(value);
    }
}
