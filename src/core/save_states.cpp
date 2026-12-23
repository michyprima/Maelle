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

#include <algorithm>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include "core.h"
#include "file_lock.h"

const char *SaveStates::stateTag = "NOOD";
const uint32_t SaveStates::stateVersion = 27;

// States from older versions back to this one still load; what they lack gets the values it has after power-up
// To add to a component's state, bump stateVersion, write the new values in saveState, and in loadState read them only
// if the version is at least the new one, setting them as after power-up otherwise
const uint32_t SaveStates::oldestVersion = 23;

void SaveStates::setPath(std::string path, bool gba) {
    // Set the NDS or GBA state path
    (gba ? gbaPath : ndsPath) = path;
}

void SaveStates::setFd(int fd, bool gba) {
    // Set the NDS or GBA state descriptor
    (gba ? gbaFd : ndsFd) = fd;
}

FILE *SaveStates::openFile(const char *mode, const std::string &path) {
    // Open a listed state's file if given
    if (path != "") return fopen(path.c_str(), mode);

    // Open the NDS or GBA state file based on what's running
    if (gbaFd != -1 && (core->gbaMode || ndsFd == -1))
        return fdopen(dup(gbaFd), mode);
    else if (ndsFd != -1)
        return fdopen(dup(ndsFd), mode);
    else if (gbaPath != "" && (core->gbaMode || ndsPath == ""))
        return fopen(gbaPath.c_str(), mode);
    else if (ndsPath != "")
        return fopen(ndsPath.c_str(), mode);
    return nullptr;
}

StateResult SaveStates::checkState(const std::string &path) {
    std::lock_guard<FileLock> guard(fileLock());
    // Try to open the state file, if it exists
    FILE *file = openFile("rb", path);
    if (!file) return STATE_FILE_FAIL;
    fseek(file, 0, SEEK_END);
    uint32_t size = ftell(file);
    fseek(file, 0, SEEK_SET);
    if (size == 0) {
        fclose(file);
        return STATE_FILE_FAIL;
    }

    // Get header values from the file for comparison
    uint8_t tag[4];
    uint32_t version;
    fread(tag, sizeof(uint8_t), 4, file);
    fread(&version, sizeof(uint32_t), 1, file);

    // Get whether it was saved in DSi mode, which is the first thing after the header
    bool dsiMode = false;
    fread(&dsiMode, sizeof(dsiMode), 1, file);
    fclose(file);

    // Check if the format tag matches
    for (int i = 0; i < 4; i++)
        if (tag[i] != stateTag[i])
            return STATE_FORMAT_FAIL;

    // Check if the state version is one that can be loaded
    if (version < oldestVersion || version > stateVersion)
        return STATE_VERSION_FAIL;

    // Check if a listed state is from the mode that's running
    if (path != "" && dsiMode != core->dsiMode)
        return STATE_OTHER_MODE;
    return STATE_SUCCESS;
}

bool SaveStates::saveState(const std::string &path, const StateImage *image) {
    std::lock_guard<FileLock> guard(fileLock());
    // Open the state file and write the header
    FILE *file = openFile("wb", path);
    if (!file) return false;
    fwrite(stateTag, sizeof(uint8_t), 4, file);
    fwrite(&stateVersion, sizeof(uint32_t), 1, file);

    // Save the state of every component, with a noted word from the DS cart as a scheduled task like it used to be
    core->cartridgeNds.flushWord();
    core->saveState(file);
    core->aes.saveState(file);
    core->cartridgeGba.saveState(file);
    core->cartridgeNds.saveState(file);
    core->cp15.saveState(file);
    core->divSqrt.saveState(file);
    core->dma[0].saveState(file);
    core->dma[1].saveState(file);
    core->gpu.saveState(file);
    core->gpu2D[0].saveState(file);
    core->gpu2D[1].saveState(file);
    core->gpu3D.saveState(file);
    core->gpu3DRenderer.saveState(file);
    core->hleBios[0].saveState(file);
    core->hleBios[1].saveState(file);
    core->hleBios[2].saveState(file);
    core->i2c.saveState(file);
    core->interpreter[0].saveState(file);
    core->interpreter[1].saveState(file);
    core->input.saveState(file);
    core->ipc.saveState(file);
    core->memory.saveState(file);
    core->ndma[0].saveState(file);
    core->ndma[1].saveState(file);
    core->rtc.saveState(file);
    core->sdMmc.saveState(file);
    core->sdio.saveState(file);
    core->dsiWifi.saveState(file);
    core->dsiMic.saveState(file);
    core->dsiGpio.saveState(file);
    core->dsiCamera.saveState(file);
    core->dsiDsp.saveState(file);
    core->spi.saveState(file);
    core->spu.saveState(file);
    core->timers[0].saveState(file);
    core->timers[1].saveState(file);
    core->wifi.saveState(file);
    core->slot2.saveState(file);
    core->gbaSerial.saveState(file);

    // Write the picture if given, with its size and a tag at the very end, which loading never gets to
    if (image) {
        uint8_t footer[] = { uint8_t(image->width >> 8), uint8_t(image->width), uint8_t(image->height >> 8),
            uint8_t(image->height), 'S', 'H', 'O', 'T' };
        fwrite(image->pixels.data(), 1, image->pixels.size(), file);
        fwrite(footer, 1, sizeof(footer), file);
    }

    // Report a write that failed, such as with a full SD card
    bool failed = ferror(file);
    return !fclose(file) && !failed;
}

bool SaveStates::loadState(const std::string &path) {
    std::lock_guard<FileLock> guard(fileLock());
    // Open the state file and read past the header, keeping the version that components read their state for
    FILE *file = openFile("rb", path);
    if (!file) return false;
    uint32_t version;
    fseek(file, 4, SEEK_SET);
    fread(&version, sizeof(uint32_t), 1, file);

    // Drop compiled code, since memory is about to change underneath it
    core->jit.reset();
    core->jit7.reset();

    // Load the state of every component
    core->loadState(file, version);
    core->aes.loadState(file, version);
    core->cartridgeGba.loadState(file, version);
    core->cartridgeNds.loadState(file, version);
    core->cp15.loadState(file, version);
    core->divSqrt.loadState(file, version);
    core->dma[0].loadState(file, version);
    core->dma[1].loadState(file, version);
    core->gpu.loadState(file, version);
    core->gpu2D[0].loadState(file, version);
    core->gpu2D[1].loadState(file, version);
    core->gpu3D.loadState(file, version);
    core->gpu3DRenderer.loadState(file, version);
    core->hleBios[0].loadState(file, version);
    core->hleBios[1].loadState(file, version);
    core->hleBios[2].loadState(file, version);
    core->i2c.loadState(file, version);
    core->interpreter[0].loadState(file, version);
    core->interpreter[1].loadState(file, version);
    core->input.loadState(file, version);
    core->ipc.loadState(file, version);
    core->memory.loadState(file, version);
    core->ndma[0].loadState(file, version);
    core->ndma[1].loadState(file, version);
    core->rtc.loadState(file, version);
    core->sdMmc.loadState(file, version);
    core->sdio.loadState(file, version);
    core->dsiWifi.loadState(file, version);
    core->dsiMic.loadState(file, version);
    core->dsiGpio.loadState(file, version);
    core->dsiCamera.loadState(file, version);
    core->dsiDsp.loadState(file, version);
    core->spi.loadState(file, version);
    core->spu.loadState(file, version);
    core->timers[0].loadState(file, version);
    core->timers[1].loadState(file, version);
    core->wifi.loadState(file, version);
    core->slot2.loadState(file, version);
    core->gbaSerial.loadState(file, version);
    fclose(file);

    // Pick which CPUs run again now that their halt states are loaded; the core picked it before loading them, from
    // the halt states before the load, which could leave CPUs that should run stopped until something halted one
    core->updateRun();
    return true;
}

std::string SaveStates::quickPath() {
    // Get the path of the quick state based on what's running, like openFile does
    return (gbaPath != "" && (core->gbaMode || ndsPath == "")) ? gbaPath : ndsPath;
}

std::string SaveStates::stateFolder() {
    // Get the folder for the running game's listed states, which is the quick state's path without its extension
    std::string path = quickPath();
    size_t slash = path.find_last_of("/\\"), dot = path.rfind('.');
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) path.resize(dot);

    // FAT folder names can't end with dots or spaces
    while (!path.empty() && (path.back() == '.' || path.back() == ' ')) path.pop_back();
    return path;
}

std::string SaveStates::listedPath(const std::string &name) {
    return stateFolder() + "/" + name + ".noo";
}

std::vector<std::string> SaveStates::listStates() {
    // List the files named by a date and time, as saveListed names them
    std::vector<std::string> names;
    std::string folder = stateFolder();
    if (folder.empty()) return names;
    {
        std::lock_guard<FileLock> guard(fileLock());
        DIR *dir = opendir(folder.c_str());
        if (!dir) return names;
        while (dirent *entry = readdir(dir)) {
            static const char *format = "0000-00-00 00-00-00.noo";
            std::string name = entry->d_name;
            bool match = (name.size() == strlen(format));
            for (size_t i = 0; match && i < name.size(); i++)
                match = (format[i] == '0') ? (name[i] >= '0' && name[i] <= '9') : (name[i] == format[i]);
            if (match) names.push_back(name.substr(0, name.size() - 4));
        }
        closedir(dir);
    }

    // The names sort by time, unlike the files' own dates, which change when they're copied
    std::sort(names.rbegin(), names.rend());
    return names;
}

bool SaveStates::saveListed(const StateImage &image, const std::string &replaced) {
    std::lock_guard<FileLock> guard(fileLock());
    std::string folder = stateFolder();
    if (folder.empty()) return false;
    mkdir(folder.c_str(), 0777);

    // Name the state by the current time, moving on if a state from the same second is there
    std::string path;
    struct stat existing;
    std::time_t now = std::time(nullptr);
    do {
        char name[64];
        std::strftime(name, sizeof(name), "%Y-%m-%d %H-%M-%S", std::localtime(&now));
        path = listedPath(name);
        now++;
    }
    while (stat(path.c_str(), &existing) == 0);

    // Don't leave half a state behind, and only give up a replaced one once the new one is written
    bool success = saveState(path, &image);
    if (!success) {
        remove(path.c_str());
        rmdir(folder.c_str());
    }
    else if (replaced != "") {
        remove(listedPath(replaced).c_str());
    }
    return success;
}

bool SaveStates::deleteListed(const std::string &name) {
    // Delete a state, and the game's folder if that was the last one, since only an empty folder can be removed
    std::lock_guard<FileLock> guard(fileLock());
    bool success = !remove(listedPath(name).c_str());
    rmdir(stateFolder().c_str());
    return success;
}

bool SaveStates::readImage(const std::string &path, StateImage &image, StateInfo &info) {
    // Get a state's size and modes, and its picture if it has one
    std::lock_guard<FileLock> guard(fileLock());
    info = StateInfo();
    FILE *file = fopen(path.c_str(), "rb");
    if (!file) return false;

    // The modes come first after the header, as Core::saveState writes them
    uint8_t header[10] = {};
    fread(header, 1, sizeof(header), file);
    info.dsiMode = header[8];
    info.gbaMode = header[9];
    fseek(file, 0, SEEK_END);
    uint32_t fileSize = info.size = ftell(file);
    uint8_t footer[8] = {};
    bool success = fileSize > sizeof(footer) && !fseek(file, fileSize - sizeof(footer), SEEK_SET) &&
        fread(footer, 1, sizeof(footer), file) == sizeof(footer) && !memcmp(&footer[4], "SHOT", 4);
    if (success) {
        image.width = (footer[0] << 8) | footer[1];
        image.height = (footer[2] << 8) | footer[3];
        size_t size = image.width * image.height * 3;
        success = size > 0 && image.width <= 512 && image.height <= 768 && size + sizeof(footer) < fileSize;
        if (success) {
            image.pixels.resize(size);
            success = !fseek(file, fileSize - sizeof(footer) - size, SEEK_SET) &&
                fread(image.pixels.data(), 1, size, file) == size;
        }
    }
    fclose(file);
    return success;
}
