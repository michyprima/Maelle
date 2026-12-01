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

#include <string>
#include <vector>

struct Setting {
    std::string name;
    void *value;
    bool isString;
    bool perGame; // Whether a game can have its own value, kept in its own file

    Setting(std::string name, void *value, bool isString, bool perGame = false):
        name(name), value(value), isString(isString), perGame(perGame) {}
};

class Settings {
public:
    static int directBoot;
    static int romInRam;
    static int fpsLimiter;
    static int frameskip;
    static int threaded2D;
    static int threaded3D;
    static int highRes3D;
    static int screenGhost;
    static int emulateAudio;
    static int audio16Bit;
    static int savesFolder;
    static int statesFolder;
    static int cheatsFolder;
    static int screenFilter;
    static int dsiMode;
    static int jit;
    static int fastTiming;
    static int hardware3D;
    static int fast2D;
    static int syncToDisplay;
    static int gpuAntiAlias;
    static int gpuOverlap;
    static int wifi; // Whether games can connect to the internet through an emulated access point
    static int slot2Device; // The accessory in the GBA slot when no GBA ROM is loaded, from Slot2Device
    static int sunlight; // How much light the solar sensor of Boktai carts sees, from 0 to 10

    // The threaded settings only choose for the software renderer, since the GPU renderer's setup relies on the threads
    static bool threads2D() { return threaded2D || hardware3D; }
    static bool worker3D() { return (threaded3D & 0xF) || hardware3D; }

    static std::string gbaBiosPath;
    static std::string ndsBios9Path;
    static std::string ndsBios7Path;
    static std::string ndsFirmPath;
    static std::string dsiBios9Path;
    static std::string dsiBios7Path;
    static std::string dsiFirmPath;
    static std::string dsiNandPath;
    static std::string sdImagePath;
    static std::string wfcDns; // The DNS server games use, which sends Nintendo WFC's servers to a revival service
    static const char *const defaultWfcDns; // WiiLink WFC's, whose login server accepts unpatched DS games
    static std::string basePath;

    static void add(std::vector<Setting> &settings);
    static bool load(std::string path = ".");
    static bool save();

    // While a game runs, the settings hold its values: the ones in its file over everyone's
    // Everyone's values for the settings a game can change are kept aside meanwhile, and saved to the main file
    // Changes made while playing, like swapping screens with a hotkey, go to the game's value if it has one, or
    // to everyone's otherwise, which is where they all went before games could have their own
    static void startGame(std::string path); // Load a game's file, which doesn't have to exist yet
    static void endGame(); // Go back to everyone's values
    static bool gameRunning() { return !gamePath.empty(); }

    // The settings menu can show and change everyone's values while a game runs, or the game's
    static void editGame(bool game);
    static bool editingGame() { return gameRunning() && editing; }
    static std::vector<std::string> snapshot();
    static void keepChanges(const std::vector<std::string> &before); // Give the game its own value for each change
    static bool ownValue(void *value); // Whether the game has its own value for a setting
    static void dropValue(void *value); // Go back to everyone's value for a setting

private:
    static std::vector<Setting> settings;
    static std::string gamePath;
    static bool editing;
    static std::vector<std::string> everyone; // Everyone's values for the settings a game can change
    static std::vector<std::string> gameValues;
    static std::vector<bool> gameHas;

    static std::string get(const Setting &setting);
    static void set(const Setting &setting, const std::string &value);
    static void sync();
    static void apply();
    Settings() {} // Private to prevent instantiation
};
