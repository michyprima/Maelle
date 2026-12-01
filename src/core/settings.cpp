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

#include <sys/stat.h>
#include "core.h"
#include "file_lock.h"

int Settings::directBoot = 1;
int Settings::romInRam = 1;
int Settings::fpsLimiter = 1;
int Settings::frameskip = 0;
int Settings::threaded2D = 1;
int Settings::threaded3D = 2;
int Settings::highRes3D = 0;
int Settings::screenGhost = 0;
int Settings::emulateAudio = 1;
int Settings::audio16Bit = 1;
int Settings::savesFolder = 0;
int Settings::statesFolder = 1;
int Settings::cheatsFolder = 1;
int Settings::screenFilter = 1;
int Settings::dsiMode = 0;
int Settings::jit = 1;
int Settings::fastTiming = 1;
int Settings::hardware3D = 1;
int Settings::fast2D = 1;
int Settings::syncToDisplay = 1;
int Settings::gpuAntiAlias = 0;
int Settings::gpuOverlap = 1;
int Settings::wifi = 0;
int Settings::slot2Device = 0;
int Settings::sunlight = 5;

std::string Settings::gbaBiosPath = "gba_bios.bin";
std::string Settings::ndsBios9Path = "bios9.bin";
std::string Settings::ndsBios7Path = "bios7.bin";
std::string Settings::ndsFirmPath = "firmware.bin";
std::string Settings::dsiBios9Path = "bios9i.bin";
std::string Settings::dsiBios7Path = "bios7i.bin";
std::string Settings::dsiFirmPath = "firmwarei.bin";
std::string Settings::dsiNandPath = "nand.bin";
std::string Settings::sdImagePath = "sd.img";
const char *const Settings::defaultWfcDns = "167.235.229.36";
std::string Settings::wfcDns = defaultWfcDns;
std::string Settings::basePath = ".";
std::string Settings::gamePath;
bool Settings::editing = false;
std::vector<std::string> Settings::everyone;
std::vector<std::string> Settings::gameValues;
std::vector<bool> Settings::gameHas;

std::vector<Setting> Settings::settings = {
    Setting("directBoot", &directBoot, false, true),
    Setting("romInRam", &romInRam, false, true),
    Setting("fpsLimiter", &fpsLimiter, false, true),
    Setting("frameskip", &frameskip, false, true),
    Setting("threaded2D", &threaded2D, false, true),
    Setting("threaded3D", &threaded3D, false, true),
    Setting("highRes3D", &highRes3D, false, true),
    Setting("screenGhost", &screenGhost, false, true),
    Setting("emulateAudio", &emulateAudio, false),
    Setting("audio16Bit", &audio16Bit, false),
    Setting("savesFolder", &savesFolder, false),
    Setting("statesFolder", &statesFolder, false),
    Setting("cheatsFolder", &cheatsFolder, false),
    Setting("screenFilter", &screenFilter, false, true),
    Setting("dsiMode", &dsiMode, false, true),
    Setting("jit", &jit, false, true),
    Setting("fastTiming", &fastTiming, false, true),
    Setting("hardware3D", &hardware3D, false, true),
    Setting("fast2D", &fast2D, false, true),
    Setting("syncToDisplay", &syncToDisplay, false, true),
    Setting("gpuAntiAlias", &gpuAntiAlias, false, true),
    Setting("gpuOverlap", &gpuOverlap, false),
    Setting("wifi", &wifi, false, true),
    Setting("slot2Device", &slot2Device, false, true),
    Setting("sunlight", &sunlight, false, true),
    Setting("gbaBiosPath", &gbaBiosPath, true),
    Setting("ndsBios9Path", &ndsBios9Path, true),
    Setting("ndsBios7Path", &ndsBios7Path, true),
    Setting("ndsFirmPath", &ndsFirmPath, true),
    Setting("dsiBios9Path", &dsiBios9Path, true),
    Setting("dsiBios7Path", &dsiBios7Path, true),
    Setting("dsiFirmPath", &dsiFirmPath, true),
    Setting("dsiNandPath", &dsiNandPath, true),
    Setting("sdImagePath", &sdImagePath, true),
    Setting("wfcDns", &wfcDns, true)
};

void Settings::add(std::vector<Setting> &settings) {
    // Add additional settings to be loaded from the settings file
    Settings::settings.insert(Settings::settings.end(), settings.begin(), settings.end());
}

bool Settings::load(std::string path) {
    // Set the base path and ensure all folders exist
    mkdir((basePath = path).c_str() MKDIR_ARGS);
    mkdir((basePath + "/saves").c_str() MKDIR_ARGS);
    mkdir((basePath + "/states").c_str() MKDIR_ARGS);
    mkdir((basePath + "/cheats").c_str() MKDIR_ARGS);
    mkdir((basePath + "/bios").c_str() MKDIR_ARGS);

    // Open the settings file or set defaults if it doesn't exist, with system files in the bios folder
    FILE *file = fopen((basePath + "/maelle.ini").c_str(), "r");
    if (!file) {
        gbaBiosPath = basePath + "/bios/gba_bios.bin";
        ndsBios9Path = basePath + "/bios/bios9.bin";
        ndsBios7Path = basePath + "/bios/bios7.bin";
        ndsFirmPath = basePath + "/bios/firmware.bin";
        dsiBios9Path = basePath + "/bios/bios9i.bin";
        dsiBios7Path = basePath + "/bios/bios7i.bin";
        dsiFirmPath = basePath + "/bios/firmwarei.bin";
        dsiNandPath = basePath + "/bios/nand.bin";
        sdImagePath = basePath + "/sd.img";
        save();
        return false;
    }

    // Read each line of the settings file and load values from them
    char data[512];
    while (fgets(data, 512, file) != nullptr) {
        std::string line = data;
        size_t split = line.find('=');
        std::string name = line.substr(0, split);
        for (size_t i = 0; i < settings.size(); i++) {
            if (name != settings[i].name) continue;
            set(settings[i], line.substr(split + 1, line.size() - split - 2));
            break;
        }
    }

    // Close the file after reading it
    fclose(file);
    return true;
}

bool Settings::save() {
    // Take in changes made while playing, so everyone's values are up to date
    if (gameRunning()) sync();

    std::lock_guard<FileLock> guard(fileLock());
    // Attempt to open the settings file
    FILE *file = fopen((basePath + "/maelle.ini").c_str(), "w");
    if (!file) return false;

    // Write each setting to the settings file, with everyone's values for the ones a running game can change
    for (size_t i = 0; i < settings.size(); i++) {
        std::string value = (gameRunning() && settings[i].perGame) ? everyone[i] : get(settings[i]);
        fprintf(file, "%s=%s\n", settings[i].name.c_str(), value.c_str());
    }

    // Close the file after writing it
    fclose(file);
    if (!gameRunning()) return true;

    // Write the game's own values to its file, or remove the file if it has none
    bool any = false;
    for (size_t i = 0; i < settings.size(); i++) any |= gameHas[i];
    if (!any) {
        remove(gamePath.c_str());
        return true;
    }
    mkdir(gamePath.substr(0, gamePath.rfind('/')).c_str() MKDIR_ARGS);
    if (!(file = fopen(gamePath.c_str(), "w"))) return false;
    for (size_t i = 0; i < settings.size(); i++)
        if (gameHas[i]) fprintf(file, "%s=%s\n", settings[i].name.c_str(), gameValues[i].c_str());
    fclose(file);
    return true;
}

std::string Settings::get(const Setting &setting) {
    return setting.isString ? *(std::string*)setting.value : std::to_string(*(int*)setting.value);
}

void Settings::set(const Setting &setting, const std::string &value) {
    // Numbers are only taken if they start with a digit, like settings files have always been read
    if (setting.isString)
        *(std::string*)setting.value = value;
    else if (value[0] >= '0' && value[0] <= '9')
        *(int*)setting.value = stoi(value);
}

void Settings::startGame(std::string path) {
    // Keep everyone's values aside, with the previous game's put away first
    endGame();
    everyone.assign(settings.size(), "");
    gameValues.assign(settings.size(), "");
    gameHas.assign(settings.size(), false);
    for (size_t i = 0; i < settings.size(); i++)
        if (settings[i].perGame) everyone[i] = get(settings[i]);
    gamePath = path;
    editing = true;

    // Read the game's own values, if it has a file
    {
        std::lock_guard<FileLock> guard(fileLock());
        if (FILE *file = fopen(path.c_str(), "r")) {
            char data[512];
            while (fgets(data, 512, file) != nullptr) {
                std::string line = data;
                size_t split = line.find('=');
                std::string name = line.substr(0, split);
                for (size_t i = 0; i < settings.size(); i++) {
                    if (name != settings[i].name || !settings[i].perGame) continue;
                    gameValues[i] = line.substr(split + 1, line.size() - split - 2);
                    gameHas[i] = true;
                    break;
                }
            }
            fclose(file);
        }
    }
    apply();
}

void Settings::endGame() {
    // Take in changes made while playing and go back to everyone's values
    if (!gameRunning()) return;
    sync();
    editing = false;
    apply();
    gamePath.clear();
}

void Settings::editGame(bool game) {
    // Switch between showing the game's values and everyone's, taking in changes made so far
    if (!gameRunning()) return;
    sync();
    editing = game;
    apply();
}

std::vector<std::string> Settings::snapshot() {
    std::vector<std::string> values;
    for (size_t i = 0; i < settings.size(); i++)
        values.push_back(get(settings[i]));
    return values;
}

void Settings::keepChanges(const std::vector<std::string> &before) {
    // Make each setting the game can change, which changed since the snapshot, the game's own
    if (!editingGame()) return;
    for (size_t i = 0; i < settings.size() && i < before.size(); i++) {
        if (!settings[i].perGame || get(settings[i]) == before[i]) continue;
        gameValues[i] = get(settings[i]);
        gameHas[i] = true;
    }
}

bool Settings::ownValue(void *value) {
    if (!gameRunning()) return false;
    for (size_t i = 0; i < settings.size(); i++)
        if (settings[i].value == value) return gameHas[i];
    return false;
}

void Settings::dropValue(void *value) {
    if (!gameRunning()) return;
    for (size_t i = 0; i < settings.size(); i++) {
        if (settings[i].value != value || !gameHas[i]) continue;
        gameHas[i] = false;
        set(settings[i], everyone[i]);
    }
}

void Settings::sync() {
    // Put the current values where they belong: the game's own while it's shown and has one, or everyone's
    for (size_t i = 0; i < settings.size(); i++) {
        if (!settings[i].perGame) continue;
        if (editing && gameHas[i])
            gameValues[i] = get(settings[i]);
        else
            everyone[i] = get(settings[i]);
    }
}

void Settings::apply() {
    // Set the values to everyone's, with the game's own on top while it's shown
    for (size_t i = 0; i < settings.size(); i++) {
        if (!settings[i].perGame) continue;
        set(settings[i], (editing && gameHas[i]) ? gameValues[i] : everyone[i]);
    }
}
