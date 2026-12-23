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
#include <atomic>
#include <functional>
#include <cstring>
#include <new>
#include <chrono>
#include <cmath>
#include <ctime>
#include <dirent.h>
#include <sys/stat.h>

#include "console_ui.h"
#include "../../core/hle/cheat_database.h"
#include "screen_frame.h"
#include "manual_view.h"
#include "version.h"
#include <coreinit/cache.h>
#include <coreinit/core.h>
#include <coreinit/dynload.h>
#include <coreinit/memory.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <coreinit/userconfig.h>
#include <vpad/input.h>

// The emulator runs on its own thread, bound to the core that can run generated code
static OSThread *emuThread = nullptr;
#include "../nds_icon.h"
#include "wuhb.h"
#include "rom_tags.h"
#include "../../core/settings.h"
#include "../../core/file_lock.h"
#include "../../core/heartbeat.h"
#include "../../core/worker_thread.h"
#include "../../core/emu_profile.h"
#include "../../core/frame_capture.h"
#ifdef ROM_TEST
#include "../../core/rom_test.h"
#endif
#include "gpu3d_wiiu.h"
#include "../../core/memory/rom_heap.h"

#ifdef PROFILE_SAMPLER
#include "sampler.h"
#endif
#if defined(PROFILE_EMU) && defined(HEARTBEAT)
#include "frame_trace.h"
#endif
#ifdef FRAME_LOG
#include "frame_log.h"
#endif
#ifdef AUDIO_CAPTURE
static uint32_t audioMarks = 0;
#endif

#define SCALEH(x, h) (((x) * (h)) / 720)
#define SCALE(x) SCALEH(x, menuHeight)

extern uint8_t _binary_src_ui_console_images_file_dark_bmp_start;
extern uint8_t _binary_src_ui_console_images_file_light_bmp_start;
extern uint8_t _binary_src_ui_console_images_folder_dark_bmp_start;
extern uint8_t _binary_src_ui_console_images_folder_light_bmp_start;
extern uint8_t _binary_src_ui_console_images_font_bmp_start;
extern uint8_t _binary_src_ui_console_images_pointer_bmp_start;
extern const uint8_t forwarder_rpx[], forwarder_rpx_end[];
extern const uint8_t icon_tga_gz[], icon_tga_gz_end[];

void *ConsoleUI::fileTextures[2];
void *ConsoleUI::folderTextures[2];
void *ConsoleUI::pointerTexture;
void *ConsoleUI::fontTexture;
void *ConsoleUI::fontAtlas;
void *ConsoleUI::circleTexture;
MenuFont ConsoleUI::menuFont;

const uint32_t *ConsoleUI::palette;
uint32_t ConsoleUI::uiWidth, ConsoleUI::uiHeight;
uint32_t ConsoleUI::menuHeight, ConsoleUI::menuTop;
uint32_t ConsoleUI::lineHeight;
bool ConsoleUI::touchMode;

Core *ConsoleUI::core;
bool ConsoleUI::running;
std::string ConsoleUI::ndsPath, ConsoleUI::gbaPath;
std::string ConsoleUI::basePath, ConsoleUI::curPath, ConsoleUI::defaultFolder, ConsoleUI::lastRom;

alignas(4096) uint32_t ConsoleUI::framebuffer[256 * 192 * 8];
ScreenLayout ConsoleUI::layout;
bool ConsoleUI::gbaMode;
bool ConsoleUI::screenShift;
uint32_t *ConsoleUI::hiResData;
void *ConsoleUI::hiResTexture;
void *ConsoleUI::blankHiRes;
int ConsoleUI::hiResScreens;
int ConsoleUI::hiResShift;
CaptureOut ConsoleUI::captureData;
void *ConsoleUI::hiResCaptureTexture;
void *ConsoleUI::captureSourceTexture;
void *ConsoleUI::allSource3D;
uint32_t *ConsoleUI::packedData;
uint32_t *ConsoleUI::gbaPackedData;
void *ConsoleUI::composed[2];
void *ConsoleUI::composedLast[2];
bool ConsoleUI::screensComposed;
bool ConsoleUI::composedHigh;
uint32_t *ConsoleUI::screenFrame = ConsoleUI::framebuffer;
uint32_t *ConsoleUI::lastFrame;
void *ConsoleUI::drawLastScreen;
int ConsoleUI::drawDisplays = 3;
bool ConsoleUI::drawSharp;
bool ConsoleUI::drawGrid;
bool ConsoleUI::changed;
bool ConsoleUI::blankScreens;
// The emulator thread hands the UI a frame boundary for a pending resolution change.
static std::atomic<bool> resizeReady{false};
// Keep frame notifications separate from the save thread, which holds the UI mutex during writes.
static std::mutex frameMutex;
static std::condition_variable frameCond;
static bool holdFrames;
static std::atomic<bool> frameRequested{false};
static std::atomic<bool> startingUp{false};

static void signalFrame() {
    // Serialize with the check before sleeping. The GPU already published the frame at V-blank.
    std::lock_guard<std::mutex> guard(frameMutex);
    frameCond.notify_one();
}

static void waitForFrame(Gpu &gpu, int timeout) {
    // Register before rechecking readiness under the mutex so a frame can't arrive unnoticed.
    frameRequested.store(true);
    std::unique_lock<std::mutex> lock(frameMutex);
    frameCond.wait_for(lock, std::chrono::milliseconds(timeout), [&] {
        return gpu.frameReady() || resizeReady.load();
    });
    frameRequested.store(false);
}

ScreenLayout *ConsoleUI::gamepadLayout;

std::thread *ConsoleUI::coreThread;
WorkerThread *ConsoleUI::saveThread;
std::condition_variable ConsoleUI::cond;
std::mutex ConsoleUI::mutex;

int ConsoleUI::fpsLimiterBackup = 0;
uint32_t ConsoleUI::gameKeys = 0;
std::atomic<uint32_t> ConsoleUI::keysBlocked(0);
std::atomic<uint32_t> ConsoleUI::keysTaken(0);
uint32_t ConsoleUI::slot2Taken = 0;
std::mutex ConsoleUI::displayMutex;
std::condition_variable ConsoleUI::displayCond;
int ConsoleUI::displayTicks = 0;
static uint32_t lastRefresh;
static bool phaseActive;

static void waitForInputPhase(uint32_t tick) {
    // Sample input later in the refresh once we're keeping up. Late frames use up this time themselves.
    uint32_t offset = OSMillisecondsToTicks(8);
    uint32_t elapsed = uint32_t(OSGetSystemTick() - tick);
    if (elapsed < offset) OSSleepTicks(offset - elapsed);
}

#ifdef STATE_DEBUG
// State debugging: snapshots of the state that decides whether the CPUs run go to statelog.txt, before saving a state,
// right after loading one, every 30 frames for 10 seconds after that, and when both CPUs stay halted without waking
// for 2 seconds, which also writes every thread's state to hang.txt; the emulator thread makes them at the end of
// frames, where the state is consistent, and the UI thread writes them
static std::mutex debugMutex;
static std::vector<std::string> debugPending;
static bool debugThreads = false;
static std::atomic<int> debugAfterLoad(0);
static uint32_t debugWakes[2] = {}, debugStuckFrames = 0;

static void debugWrite(const std::string &text) {
    {
        std::lock_guard<FileLock> fileGuard(fileLock());
        if (FILE *file = fopen((Settings::basePath + "/statelog.txt").c_str(), "a")) {
            fputs(text.c_str(), file);
            fclose(file);
        }
    }
}

static void debugFrameEnd(Core *core) {
    std::vector<std::string> snapshots;
    int left = debugAfterLoad.load();
    if (left > 0) {
        if (left % 30 == 0)
            snapshots.push_back(core->debugSnapshot(("after load, " + std::to_string(600 - left) + " frames in").c_str()));
        debugAfterLoad.store(left - 1);
    }
    uint32_t wakes[] = { core->interpreter[0].wakes, core->interpreter[1].wakes };
    bool halted = core->interpreter[0].halted && core->interpreter[1].halted;
    if (halted && wakes[0] == debugWakes[0] && wakes[1] == debugWakes[1]) {
        if (++debugStuckFrames == 120)
            snapshots.push_back(core->debugSnapshot("frozen: both CPUs halted without waking for 120 frames"));
    }
    else {
        if (debugStuckFrames >= 120)
            snapshots.push_back(core->debugSnapshot(("woke up after " + std::to_string(debugStuckFrames) + " frames").c_str()));
        debugStuckFrames = 0;
    }
    debugWakes[0] = wakes[0];
    debugWakes[1] = wakes[1];
    if (snapshots.empty()) return;
    std::lock_guard<std::mutex> guard(debugMutex);
    for (std::string &snapshot : snapshots) debugPending.push_back(snapshot);
    if (debugStuckFrames == 120) debugThreads = true;
}
#endif
int ConsoleUI::showFpsCounter = 0;
int ConsoleUI::selectLastRom = 1;
int ConsoleUI::menuTheme = 0;
int ConsoleUI::frameColor = 1;
int ConsoleUI::gameLanguage = 0;
std::string ConsoleUI::nickname;
int ConsoleUI::micInput = 1;
int ConsoleUI::stickPointer = 0;
float ConsoleUI::pointerX = 128, ConsoleUI::pointerY = 96;
std::chrono::steady_clock::time_point ConsoleUI::pointerHide;
std::string ConsoleUI::notice;
std::chrono::steady_clock::time_point ConsoleUI::noticeEnd;
void *ConsoleUI::frameTextures[2];
ScreenFrame::LightPatch ConsoleUI::lightPatches[2][ScreenFrame::LIGHT_COUNT];
int ConsoleUI::lightsShown[2][3] = { { -1, -1, -1 }, { -1, -1, -1 } };
int ConsoleUI::keyBinds[] = {};
int ConsoleUI::keyCombos[] = {};
int ConsoleUI::keyLayout = 0;

const uint32_t ConsoleUI::themeColors[] = {
    0xFF2D2D2D, 0xFFFFFFFF, 0xFF4B4B4B, 0xFF232323, 0xFFE1B955, 0xFFC8FF00, 0xFFA2A2A2, // Dark
    0xFFEBEBEB, 0xFF2D2D2D, 0xFFCDCDCD, 0xFFFFFFFF, 0xFFD2D732, 0xFFF05032, 0xFF727272 // Light
};

const uint8_t ConsoleUI::charWidths[] = {
    11, 9, 11, 20, 18, 28, 24, 7, 12, 12,
    14, 24, 9, 12, 9, 16, 21, 21, 21, 21,
    21, 21, 21, 21, 21, 21, 9, 9, 26, 24,
    26, 18, 28, 24, 21, 24, 26, 20, 20, 27,
    23, 9, 17, 21, 16, 31, 27, 29, 19, 29,
    20, 18, 21, 26, 24, 37, 21, 21, 24, 12,
    16, 12, 18, 16, 9, 20, 21, 18, 21, 20,
    10, 20, 20, 8, 12, 19, 9, 30, 20, 21,
    21, 21, 12, 16, 12, 20, 17, 29, 17, 17,
    16, 9, 8, 9, 12, 40, 40, 40, 40, 40,
    46, 46, 40, 40
};

void ConsoleUI::drawRectangle(float x, float y, float w, float h, uint32_t color) {
    // Draw a rectangle using a blank texture
    static uint32_t data = 0xFFFFFFFF;
    static void *texture = createTexture(&data, 1, 1);
    drawTexture(texture, 0, 0, 1, 1, x, y + menuTop, w, h, false, 0, color);
}

void ConsoleUI::drawString(std::string string, float x, float y, float size, uint32_t color, bool alignRight) {
    // Set the initial offset based on alignment, in units of a 48-pixel cell
    float offset = alignRight ? -stringWidth(string) : 0;
    int pixels = int(size + 0.5f);
    float baseline = std::round(y + size * 36 / 48) + menuTop;

    // Move along a string and draw each character, with the button symbols from the bitmap font and everything else
    // from the system font, or ASCII from the bitmap font if the system font couldn't be loaded
    uint32_t last = 0;
    for (size_t i = 0; i < string.size();) {
        uint32_t c = MenuFont::next(string, i);
        if ((c >= 0x7F && c <= 0x87) || (!menuFont.loaded() && c >= 0x20 && c < 0x7F)) {
            float tx = 48.0f * ((c - 32) % 10);
            float ty = 48.0f * ((c - 32) / 10);
            drawTexture(fontTexture, tx, ty, 47, 47, x + offset * size / 48, y + menuTop, size, size, true, 0, color);
            offset += charWidths[c - 32];
            last = 0;
            continue;
        }
        if (c < 0x20 || !menuFont.loaded()) continue;

        // Draw a letter on whole pixels at the size it was drawn at, so it's as sharp as it can be
        if (last) offset += menuFont.kerning(last, c);
        const MenuFont::Glyph &glyph = menuFont.glyph(c, pixels);
        if (glyph.w)
            drawTexture(fontAtlas, glyph.x, glyph.y, glyph.w, glyph.h, std::round(x + offset * size / 48) + glyph.left,
                baseline + glyph.top, glyph.w, glyph.h, true, 0, color);
        offset += menuFont.advance(c);
        last = c;
    }
}

void ConsoleUI::drawPill(float x, float y, float w, float h, uint32_t color) {
    // Draw a rectangle with round ends, from the halves of a circle and a rectangle between them
    float r = h / 2;
    drawTexture(circleTexture, 0, 0, 32, 64, x, y + menuTop, r, h, true, 0, color);
    drawTexture(circleTexture, 32, 0, 32, 64, x + w - r, y + menuTop, r, h, true, 0, color);
    drawRectangle(x + r, y, w - 2 * r, h, color);
}

void ConsoleUI::fillAudioBuffer(uint32_t *buffer, int count, int rate) {
    HB_INC(HB_AUDIO);
    // Fill the buffer with the last played sample if not running
    static uint32_t lastSample = 0;
    if (!running) {
        for (int i = 0; i < count; i++)
            buffer[i] = lastSample;
        return;
    }

    // Fill the buffer with resampled output from the core
    int scaled = count * 32768 / rate;
    uint32_t *original = core->spu.getSamples(scaled);
#ifdef FRAME_LOG
    FrameLog::audioBuffer(core->spu.ringDry, core->spu.ringFill);
#endif
    lastSample = original[scaled - 1];
    for (int i = 0; i < count; i++)
        buffer[i] = original[i * scaled / count];
#ifdef AUDIO_CAPTURE
    FrameLog::audioOutput(buffer, count);
#endif
    delete[] original;
}

uint32_t ConsoleUI::getInputPress() {
    // Scan for newly-pressed buttons
    static uint32_t buttons = 0;
    uint32_t held = getInputHeld();
    uint32_t pressed = held & ~buttons;
    buttons = held;

    // Forget the game's buttons that are released while it's stopped
    if (!running) gameKeys &= held;
    return pressed;
}

void *ConsoleUI::bmpToTexture(uint8_t *bmp) {
    // Allocate data based on bitmap measurements
    int width = U8TO32(bmp, 0x12);
    int height = U8TO32(bmp, 0x16);
    uint32_t *data = new uint32_t[width * height];

    // Convert the bitmap to RGBA8 texture data
    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x++) {
            uint8_t *color = &bmp[0x46 + (((height - y - 1) * width + x) << 2)];
            data[y * width + x] = (color[3] << 24) | (color[0] << 16) | (color[1] << 8) | color[2];
        }
    }

    // Create a texture from the data
    void *texture = createTexture(data, width, height);
    delete[] data;
    return texture;
}

std::string ConsoleUI::fitString(std::string string, int width) {
    // Cut a string short with an ellipsis if it's wider than the given width in font units
    if (stringWidth(string) <= width) return string;
    width -= stringWidth("...");
    while (!string.empty() && stringWidth(string) > width) {
        // Take off a whole UTF-8 character at a time
        while (string.size() > 1 && (string.back() & 0xC0) == 0x80) string.pop_back();
        string.pop_back();
    }
    while (!string.empty() && string.back() == ' ') string.pop_back();
    return string + "...";
}

int ConsoleUI::stringWidth(const std::string &string) {
    // Add the widths of each character in a string, in units of a 48-pixel cell, the same way they're drawn
    float width = 0;
    uint32_t last = 0;
    for (size_t i = 0; i < string.size();) {
        uint32_t c = MenuFont::next(string, i);
        if ((c >= 0x7F && c <= 0x87) || (!menuFont.loaded() && c >= 0x20 && c < 0x7F)) {
            width += charWidths[c - 32];
            last = 0;
            continue;
        }
        if (c < 0x20 || !menuFont.loaded()) continue;
        if (last) width += menuFont.kerning(last, c);
        width += menuFont.advance(c);
        last = c;
    }
    return int(width + 0.5f);
}

static uint32_t cafeLanguage();

void ConsoleUI::initialize(int width, int height, std::string root, std::string prefix) {
    // Read the system language now, so loading a game doesn't have to (see cafeLanguage)
    cafeLanguage();

    // Initialize bitmap textures
    fileTextures[0] = bmpToTexture(&_binary_src_ui_console_images_file_dark_bmp_start);
    fileTextures[1] = bmpToTexture(&_binary_src_ui_console_images_file_light_bmp_start);
    folderTextures[0] = bmpToTexture(&_binary_src_ui_console_images_folder_dark_bmp_start);
    folderTextures[1] = bmpToTexture(&_binary_src_ui_console_images_folder_light_bmp_start);
    fontTexture = bmpToTexture(&_binary_src_ui_console_images_font_bmp_start);

    // Make a smooth white circle for the ends of pills
    {
        uint32_t circle[64 * 64];
        for (int y = 0; y < 64; y++) {
            for (int x = 0; x < 64; x++) {
                float dx = x + 0.5f - 32, dy = y + 0.5f - 32;
                float a = std::max(0.0f, std::min(1.0f, 32 - std::sqrt(dx * dx + dy * dy) + 0.5f));
                circle[y * 64 + x] = (uint32_t(a * 255) << 24) | 0xFFFFFF;
            }
        }
        circleTexture = createTexture(circle, 64, 64);
    }

    // Load the system font for menu text, with an empty atlas for its letters
    void *fontData = nullptr;
    uint32_t fontSize = 0;
    if (OSGetSharedData(OS_SHAREDDATATYPE_FONT_STANDARD, 0, &fontData, &fontSize) && fontData) {
        uint32_t *empty = new uint32_t[MenuFont::ATLAS_WIDTH * MenuFont::ATLAS_HEIGHT]();
        fontAtlas = createTexture(empty, MenuFont::ATLAS_WIDTH, MenuFont::ATLAS_HEIGHT);
        delete[] empty;
        if (fontAtlas) {
            auto upload = [](void*, const uint32_t *data, int x, int y, int w, int h) {
                writeTexture(fontAtlas, data, x, y, w, h);
            };
            if (!menuFont.load((const uint8_t*)fontData, fontSize, upload, nullptr))
                LOG_WARN("Failed to read the system font, using the bitmap font\n");
        }
    }
    pointerTexture = bmpToTexture(&_binary_src_ui_console_images_pointer_bmp_start);

    // Set the default input bindings
    for (int i = 0; i < INPUT_MAX; i++)
        keyBinds[i] = defaultKeys[i];

    // Define the platform settings
    std::vector<Setting> platformSettings = {
        Setting("showFpsCounter", &showFpsCounter, false),
        Setting("selectLastRom", &selectLastRom, false),
        Setting("menuTheme", &menuTheme, false),
        Setting("screenFrame", &frameColor, false, true),
        Setting("gameLanguage", &gameLanguage, false, true),
        Setting("nickname", &nickname, true),
        Setting("syncId", &syncId, true),
        Setting("micInput", &micInput, false, true),
        Setting("stickPointer", &stickPointer, false, true),
        Setting("defaultFolder", &defaultFolder, true),
        Setting("lastRom", &lastRom, true),
        Setting("keyA", &keyBinds[INPUT_A], false, true),
        Setting("keyB", &keyBinds[INPUT_B], false, true),
        Setting("keySelect", &keyBinds[INPUT_SELECT], false, true),
        Setting("keyStart", &keyBinds[INPUT_START], false, true),
        Setting("keyRight", &keyBinds[INPUT_RIGHT], false, true),
        Setting("keyLeft", &keyBinds[INPUT_LEFT], false, true),
        Setting("keyUp", &keyBinds[INPUT_UP], false, true),
        Setting("keyDown", &keyBinds[INPUT_DOWN], false, true),
        Setting("keyR", &keyBinds[INPUT_R], false, true),
        Setting("keyL", &keyBinds[INPUT_L], false, true),
        Setting("keyX", &keyBinds[INPUT_X], false, true),
        Setting("keyY", &keyBinds[INPUT_Y], false, true),
        Setting("keyMenu", &keyBinds[INPUT_MENU], false, true),
        Setting("keyFastHold", &keyBinds[INPUT_FAST_HOLD], false, true),
        Setting("keyFastToggle", &keyBinds[INPUT_FAST_TOGG], false, true),
        Setting("keyScreenSwap", &keyBinds[INPUT_SCRN_SWAP], false, true),
        Setting("keyRotateCw", &keyBinds[INPUT_ROTATE_CW], false, true),
        Setting("keyRotateCcw", &keyBinds[INPUT_ROTATE_CCW], false, true),
        Setting("keyQuickSave", &keyBinds[INPUT_QUICK_SAVE], false, true),
        Setting("keyQuickLoad", &keyBinds[INPUT_QUICK_LOAD], false, true),
        Setting("keyNewState", &keyBinds[INPUT_NEW_STATE], false, true),
        Setting("keyStateList", &keyBinds[INPUT_STATE_LIST], false, true),
        Setting("keyMicBlow", &keyBinds[INPUT_MIC_BLOW], false, true),
        Setting("keyPointerTouch", &keyBinds[INPUT_POINTER_TOUCH], false, true),
        Setting("keySunUp", &keyBinds[INPUT_SUN_UP], false, true),
        Setting("keySunDown", &keyBinds[INPUT_SUN_DOWN], false, true),
        Setting("keyMenuCombo", &keyCombos[INPUT_MENU - INPUT_MENU], false, true),
        Setting("keyFastHoldCombo", &keyCombos[INPUT_FAST_HOLD - INPUT_MENU], false, true),
        Setting("keyFastToggleCombo", &keyCombos[INPUT_FAST_TOGG - INPUT_MENU], false, true),
        Setting("keyScreenSwapCombo", &keyCombos[INPUT_SCRN_SWAP - INPUT_MENU], false, true),
        Setting("keyRotateCwCombo", &keyCombos[INPUT_ROTATE_CW - INPUT_MENU], false, true),
        Setting("keyRotateCcwCombo", &keyCombos[INPUT_ROTATE_CCW - INPUT_MENU], false, true),
        Setting("keyQuickSaveCombo", &keyCombos[INPUT_QUICK_SAVE - INPUT_MENU], false, true),
        Setting("keyQuickLoadCombo", &keyCombos[INPUT_QUICK_LOAD - INPUT_MENU], false, true),
        Setting("keyNewStateCombo", &keyCombos[INPUT_NEW_STATE - INPUT_MENU], false, true),
        Setting("keyStateListCombo", &keyCombos[INPUT_STATE_LIST - INPUT_MENU], false, true),
        Setting("keyMicBlowCombo", &keyCombos[INPUT_MIC_BLOW - INPUT_MENU], false, true),
        Setting("keyPointerTouchCombo", &keyCombos[INPUT_POINTER_TOUCH - INPUT_MENU], false, true),
        Setting("keySunUpCombo", &keyCombos[INPUT_SUN_UP - INPUT_MENU], false, true),
        Setting("keySunDownCombo", &keyCombos[INPUT_SUN_DOWN - INPUT_MENU], false, true),
        Setting("keyLayout", &keyLayout, false),
        Setting("keyGuitarGreen", &keyBinds[INPUT_GUITAR_GREEN], false, true),
        Setting("keyGuitarRed", &keyBinds[INPUT_GUITAR_RED], false, true),
        Setting("keyGuitarYellow", &keyBinds[INPUT_GUITAR_YELLOW], false, true),
        Setting("keyGuitarBlue", &keyBinds[INPUT_GUITAR_BLUE], false, true)
    };
    for (int i = 0; i < 13; i++)
        platformSettings.push_back(Setting("keyPiano" + std::to_string(i), &keyBinds[INPUT_PIANO_C + i], false, true));

    // Add the platform settings
    ScreenLayout::addSettings();
    Settings::add(platformSettings);

    // Load settings or set additional defaults
    if (!Settings::load(prefix)) {
        ScreenLayout::screenArrangement = 4;
        keyLayout = 1;
        Settings::save();
    }

    // Move bindings left as they were by default, with L and R opening the menu and ZL and ZR as the DS's L and R,
    // to the new defaults, with L and R as the DS's and the menu on the HOME button
    if (keyLayout < 1) {
        if (keyBinds[INPUT_MENU] == int(defaultKeys[INPUT_L] | defaultKeys[INPUT_R]) &&
                (keyBinds[INPUT_L] | keyBinds[INPUT_R]) == int(oldTriggerKeys)) {
            keyBinds[INPUT_MENU] = defaultKeys[INPUT_MENU];
            keyBinds[INPUT_L] = defaultKeys[INPUT_L];
            keyBinds[INPUT_R] = defaultKeys[INPUT_R];
        }
        keyLayout = 1;
        Settings::save();
    }

    // Settings that aren't in the menu can't be left in a bad state by an old settings file
    Settings::emulateAudio = 1;
    Settings::audio16Bit = 1;
    Settings::gpuOverlap = 1;

    // Initialize some values
    palette = &themeColors[menuTheme * 7];
    uiWidth = width;
    uiHeight = height;

    // The menus are laid out for 16:9, so a narrower display shows them whole and centered, with bars above and below
    menuHeight = std::min(height, width * 9 / 16);
    menuTop = (height - menuHeight) / 2;
    lineHeight = height / 480;
    basePath = curPath = root;
    changed = true;

    // Start in the default folder if it's set and still there
    struct stat folder;
    if (defaultFolder.rfind(root, 0) == 0 && !stat(defaultFolder.c_str(), &folder) && S_ISDIR(folder.st_mode))
        curPath = defaultFolder;
}

void ConsoleUI::updateLayout(ScreenLayout *gamepad) {
    // Check if GBA mode changed
    if (gbaMode != (core->gbaMode && ScreenLayout::gbaCrop)) {
        gbaMode = !gbaMode;
        changed = true;
    }

    // Update the screen layout if it changed
    if (changed) {
        // Leave room for the frames' hinges, which go on the side of a single screen away from the other one, like
        // updateFrames places them
        layout.frameHinge = (frameColor != 0);
        layout.singleIsBottom = !gbaMode && ScreenLayout::bottomFavoured();
        layout.update(uiWidth, uiHeight, gbaMode);
        if (gamepad) {
            gamepad->frameHinge = (frameColor != 0);
            gamepad->singleIsBottom = gbaMode || ScreenLayout::gamepadBottom();
            gamepad->update(gamepad->winWidth, gamepad->winHeight, gbaMode);
            updateFrames(gamepad);
        }
        changed = false;
    }
}

void ConsoleUI::mainLoop(MenuTouch (*specialTouch)(), ScreenLayout *touchLayout) {
    // Keep frame textures between iterations, and only recreate them when the frame changes
    void *gbaTexture = nullptr, *topTexture = nullptr, *botTexture = nullptr;
    void *lastTopTexture = nullptr, *lastBotTexture = nullptr, *lastGbaTexture = nullptr;
    bool texShift = false, texGba = false;
    bool texPacked = false; // Whether the top and bottom textures use the packed frame
    bool gbaTexPacked = false; // Whether the GBA texture uses the packed GBA frame
    bool homeHeld = false; // Whether the HOME button was pressed in the game and hasn't done anything yet
    std::chrono::steady_clock::time_point homeStart;
    int stateHotkey = -1; // A hotkey that saves or loads a state, done once a frame with its notice is shown

    while (running) {
        if (resizeReady.load()) {
            std::lock_guard<std::mutex> guard(mutex);
            core->gpu.changeScale3D(Settings::scale3D());
            // The surfaces are shared between scales. Don't blend with their previous layout.
            composed[0] = composed[1] = composedLast[0] = composedLast[1] = nullptr;
            blankScreens = true;
            resizeReady.store(false);
            cond.notify_all();
        }
        updateLayout(touchLayout);

        // Update the framebuffer and start rendering
        // On Wii U, frames always come at native size, and the GPU builds the DS screens from them, converting their
        // colors, at the selected 3D resolution, drawing it over them, else at the DS's size; it builds the
        // cropped GBA screen the same way, at its own size. Ghosting averages frames with the last ones
        int scale3D = core->gpu3DRenderer.getScale();
        bool hiRes3D = scale3D > 1 && !gbaMode;
        bool compose = !gbaMode;
        bool composeHigh = scale3D > 1;
#ifdef FRAME_CAPTURE
        bool composeGba = false; // Captures record the GBA frames the CPU converted
#else
        bool composeGba = gbaMode;
#endif
        bool shift = false;
        bool ghost = Settings::screenGhost;
        screenShift = shift;
        core->gpu.frontendUpscale = shift;
        core->gpu.frontendGhosting = ghost;
        HB_SET(HB_UI_STAGE, 1);
        HB_TIMER(hbGetFrame);
        uint32_t *hiRes = nullptr;
        CaptureOut captured;
        int screens3D = 0;
        int shift3D = 0;
        bool alternate = ghost && !compose && !composeGba; // Screens built on the GPU keep their last ones themselves
        uint32_t *out = (alternate && screenFrame == framebuffer) ? &framebuffer[256 * 192 * 4] : framebuffer;
        HB_TIMER(hbConvert);
        // When the GPU builds the screens, it converts the frames' colors too, so they're taken packed
        uint32_t *packed = nullptr;
#ifdef FRAME_CAPTURE
        uint32_t **takePacked = nullptr; // Captures record the frames the CPU converted
#else
        uint32_t **takePacked = (compose || composeGba) ? &packed : nullptr;
#endif
        // A duplicate swap can occupy the refresh needed by the next frame. Leave the last image
        // on screen while the queue is empty, before taking GX2. Bound the wait to keep input live.
        bool synced = Settings::syncToDisplay && !Settings::frameskip && !gbaMode;
        if ((synced || (holdFrames && hiRes3D)) && Settings::fpsLimiter && !blankScreens && !core->gpu.frameReady())
            waitForFrame(core->gpu, synced ? (startingUp.load() ? 32 : 10) : 100);
        bool newFrame = core->gpu.getFrame(out, gbaMode, hiRes3D ? &hiRes : nullptr, &screens3D, takePacked, &shift3D,
            &captured);
        uint32_t *blendPlane = (newFrame && hiRes) ? core->gpu.takeBlendPlane() : nullptr;

        // Show a new game's screens black until its first frame, instead of the last game's screens; the black frame
        // replaces the last one like a new frame would, without 3D or packed pixels
        bool blank = blankScreens && !newFrame;
        if (blankScreens && newFrame) blankScreens = false;
        if (blank) {
            std::fill(std::begin(framebuffer), std::end(framebuffer), 0xFF000000); // Opaque black, as the core makes it
            out = framebuffer;
        }
        HB_ADD_US(HB_UI_CONVERT_US, hbConvert);
#ifdef FRAME_LOG
        FrameLog::uiFrame(newFrame ? core->gpu.lastFrameId : 0);
#endif
        if (newFrame || blank) {
            lastFrame = (alternate && !blank) ? screenFrame : nullptr;
            screenFrame = out;
        }
        if (!alternate) {
            screenFrame = framebuffer;
            lastFrame = nullptr;
        }
        bool update = newFrame || blank || shift != texShift || gbaMode != texGba || (texPacked && !compose);
#ifdef HEARTBEAT
        // Count frames the UI skipped over, and UI frames that had no new frame to show
        static uint32_t lastId = 0;
        if (newFrame) {
            uint32_t id = core->gpu.lastFrameId;
            if (id > lastId + 1 && id - lastId < 1000) HB_ADD(HB_UI_SKIPPED, id - lastId - 1);
            lastId = id;
        }
        else {
            HB_INC(HB_UI_REPEATS);
        }
#endif
#ifdef STATE_DEBUG
        {
            // Write the snapshots the emulator thread made, and every thread's state when it froze
            std::vector<std::string> snapshots;
            bool threads;
            {
                std::lock_guard<std::mutex> guard(debugMutex);
                snapshots.swap(debugPending);
                threads = debugThreads;
                debugThreads = false;
            }
            for (std::string &snapshot : snapshots) debugWrite(snapshot);
            if (threads)
                if (FILE *file = openHangReport("State debug: both CPUs halted without waking for 120 frames"))
                    fclose(file);
        }
#endif
#ifdef FRAME_CAPTURE
        // Record the screens as the UI got them, and write the capture to capture.bin once it's done, with a header
        // of the format, frame count, first frame and sizes, then the frames and the 3D frames
        static uint32_t uiFrame = 0;
        uiFrame++;
        if (newFrame && !shift) {
            if (FrameCapture::Frame *capture = FrameCapture::slot(core->gpu.lastFrameId)) {
                memcpy(capture->ui, framebuffer, sizeof(capture->ui));
                capture->uiFrame = uiFrame;
                if (hiRes) {
                    // The debug capture format stores a 2x layer regardless of the selected scale.
                    if (scale3D == 2) memcpy(capture->hiRes3D, hiRes, sizeof(capture->hiRes3D));
                    else for (int y = 0; y < 384; y++)
                        for (int x = 0; x < 512; x++)
                            capture->hiRes3D[y * 512 + x] = hiRes[(y * scale3D / 2) * 256 * scale3D + x * scale3D / 2];
                    capture->hiResScreens = screens3D;
                    capture->hiResShift = shift3D;
                }
            }
        }
        if (FrameCapture::state.load() == 1 && FrameCapture::stopFrame && FrameCapture::emuFrame >= FrameCapture::stopFrame)
            FrameCapture::state.store(2);
        if (FrameCapture::state.load() == 2) {
            {
                // Write the ring oldest first; the last few frames before the stop may not have reached the UI yet
                int count = FrameCapture::count;
                FrameCapture::firstFrame = FrameCapture::stopFrame - count;
                std::lock_guard<FileLock> fileGuard(fileLock());
                if (FILE *file = fopen((Settings::basePath + "/capture.bin").c_str(), "wb")) {
                    uint32_t header[] = { 0x4E434150, (uint32_t)count, FrameCapture::firstFrame,
                        (uint32_t)sizeof(FrameCapture::Frame), (uint32_t)FrameCapture::RENDERS, (uint32_t)sizeof(FrameCapture::Render) };
                    fwrite(header, sizeof(header), 1, file);
                    for (int i = 0; i < count; i++)
                        fwrite(&FrameCapture::frames[(FrameCapture::firstFrame + i) % count], sizeof(FrameCapture::Frame), 1, file);
                    fwrite(FrameCapture::renders, sizeof(FrameCapture::Render), FrameCapture::RENDERS, file);
                    fclose(file);
                }
                // The 3D frames' polygons and vertices go in a file of their own, after a header of the magic, how
                // many there are, each one's size and the sizes of a polygon and a vertex
                if (FrameCapture::snaps) {
                    if (FILE *file = fopen((Settings::basePath + "/capturepolys.bin").c_str(), "wb")) {
                        uint32_t header[] = { 0x504F4C59, (uint32_t)FrameCapture::SNAPS, (uint32_t)FrameCapture::snapBytes,
                            (uint32_t)sizeof(_Polygon), (uint32_t)sizeof(Vertex) };
                        fwrite(header, sizeof(header), 1, file);
                        fwrite(FrameCapture::snaps, FrameCapture::snapBytes, FrameCapture::SNAPS, file);
                        fclose(file);
                    }
                }
            }
            FrameCapture::written++;
            FrameCapture::state.store(3);
        }
#endif
        // Replace the high-res 3D frames with new ones, or drop them when they're not used
        if (newFrame || blank || !hiRes3D) {
            if (hiResTexture) destroyHiResTexture(hiResTexture);
            destroyHiResTexture(hiResCaptureTexture);
            destroyHiResTexture(captureSourceTexture);
            for (void *&texture : blendTextures) {
                destroyHiResTexture(texture);
                texture = nullptr;
            }
            Gpu::freeHiRes3D(hiResBlendData);
            hiResBlendData = blendPlane;
            hiResBlend = core->gpu.lastBlend3D;
            hiResUnder = core->gpu.lastUnder3D;
            uint32_t *lastHiRes = hiResData;
            Gpu::freeHiRes3D(hiResData);
            Gpu::freeHiRes3D(captureData.hiRes);
            Gpu::freeHiRes3D(captureData.source);
            hiResData = hiRes;
            hiResScreens = screens3D;
            hiResShift = shift3D;
            hiResFade = core->gpu.lastFade3D;
#ifdef CAPTURE_DUMP
            // Debug: log each frame's conditions for showing a capture through an affine background while one is kept
            if (captured.dumpReason & 2) {
                static FILE *zoomLog = nullptr;
                if (!zoomLog) zoomLog = fopen((Settings::basePath + "/zoomlog.txt").c_str(), "w");
                if (zoomLog) {
                    fprintf(zoomLog, "%u reason %08X affine %d shown %d hiRes %d tiled %d capTiled %d screens %d used %d\n",
                        core->gpu.lastFrameId, captured.dumpReason, captured.affine, captured.shown, hiRes != nullptr,
                        hiRes && core->gpu.lastHiResTiled, captured.tiled, screens3D, captured.affine && captured.lines[0].used);
                    fflush(zoomLog);
                }
            }
#endif
            hiResTiled = hiRes && core->gpu.lastHiResTiled;
            hiResTexture = hiResTiled ? createTiled3DTexture(hiRes, scale3D) :
                hiRes3D ? createHiResTexture(hiRes, !core->gpu.lastHiResOnGpu) : nullptr;
            // The 2D pixels blended over the 3D, on the screens it's on; the core wrote them, so they're flushed
            for (int i = 0; i < 2; i++) {
                if (hiResTexture && hiResBlendData && (hiResScreens & (1 << i)))
                    blendTextures[i] = createPackedTexture(&hiResBlendData[i * 256 * 192], 256, 192);
            }
            // A capture's frame is usually the last frame's 3D, flushed when it was shown, or this frame's, flushed just now
            // Its source is the last frame, which was flushed when it was shown too; engine A's half of it says which
            // pixels the capture had 3D on, or every pixel did when it has none
            hiResCaptureTexture = nullptr;
            if (hiRes3D && captured.hiRes)
                hiResCaptureTexture = captured.tiled ? createTiled3DTexture(captured.hiRes, scale3D) :
                    createHiResTexture(captured.hiRes, captured.hiRes != lastHiRes && captured.hiRes != hiRes);
            captureSourceTexture = !hiResCaptureTexture ? nullptr : !captured.source ? allSource3D :
                createPackedTexture(&captured.source[captured.sourceHalf * 256 * 192], 256, 192, captured.source != packedData);
            captureData = std::move(captured);
            if (hiResCaptureTexture && !captureSourceTexture) {
                // Without its source, the capture's pixels can't be told apart, so they're shown at the DS's resolution
                destroyHiResTexture(hiResCaptureTexture);
                hiResCaptureTexture = nullptr;
            }
        }
        HB_ADD_US(HB_UI_GETFRAME_US, hbGetFrame);
        if (update) HB_INC(HB_UI_NEW_FRAMES);
        HB_TIMER(hbTexture);
        texShift = shift;
        texGba = gbaMode;
        // Update the screen textures before starting the frame, since copying them doesn't need to hold up the GPU
        // renderer's access to the GPU; building high-res screens needs both, whichever are shown
        bool showTop = (ScreenLayout::arrangement() != 3 || !ScreenLayout::bottomFavoured());
        bool showBot = (ScreenLayout::arrangement() != 3 || ScreenLayout::bottomFavoured());
        screensComposed = compose;
        if (!gbaMode && gbaPackedData) {
            // Drop the last packed GBA frame once the cropped GBA screen isn't shown
            if (gbaTexture) destroyHiResTexture(gbaTexture);
            gbaTexture = nullptr;
            gbaTexPacked = false;
            Gpu::freeHiRes3D(gbaPackedData);
            gbaPackedData = nullptr;
        }
        if (gbaMode) {
            if (texPacked) {
                // Drop the DS screens' packed frame, which would otherwise make every frame count as changed
                if (topTexture) destroyHiResTexture(topTexture);
                if (botTexture) destroyHiResTexture(botTexture);
                topTexture = botTexture = nullptr;
                texPacked = false;
                Gpu::freeHiRes3D(packedData);
                packedData = nullptr;
            }

            // A packed frame is used in place, so its texture goes before it's freed, like the DS screens'
            uint32_t *lastPacked = gbaPackedData;
            if (newFrame || blank || !composeGba) gbaPackedData = newFrame ? packed : nullptr;
            if (gbaTexPacked && (update || !gbaPackedData)) {
                if (gbaTexture) destroyHiResTexture(gbaTexture);
                gbaTexture = nullptr;
            }
            if (lastPacked != gbaPackedData) Gpu::freeHiRes3D(lastPacked);
            gbaTexPacked = gbaPackedData;
            if (update || !gbaTexture) {
                if (gbaTexture) destroyTexture(gbaTexture);
                gbaTexture = gbaPackedData ? createPackedTexture(gbaPackedData, 256, 160) :
                    createTexture(&screenFrame[0], 240 << shift, 160 << shift);
            }
            if (update || !lastFrame) {
                if (lastGbaTexture) destroyTexture(lastGbaTexture);
                lastGbaTexture = lastFrame ? createTexture(&lastFrame[0], 240, 160) : nullptr;
            }
        }
        else {
            // A packed frame is used in place, so its textures go before it's freed, which the last frame's drawing
            // is done with; textures of packed frames are destroyed like high-res 3D ones
            uint32_t *lastPacked = packedData;
            if (newFrame || blank || !compose) packedData = newFrame ? packed : nullptr;
            if (texPacked && (update || !packedData)) {
                if (topTexture) destroyHiResTexture(topTexture);
                if (botTexture) destroyHiResTexture(botTexture);
                topTexture = botTexture = nullptr;
            }
            if (lastPacked != packedData) Gpu::freeHiRes3D(lastPacked);
            texPacked = packedData;
            if ((showTop || screensComposed) && (update || !topTexture)) {
                if (topTexture) destroyTexture(topTexture);
                topTexture = packedData ? createPackedTexture(&packedData[0], 256, 192) :
                    createTexture(&screenFrame[0], 256 << shift, 192 << shift);
            }
            if ((showBot || screensComposed) && (update || !botTexture)) {
                if (botTexture) destroyTexture(botTexture);
                botTexture = packedData ? createPackedTexture(&packedData[256 * 192], 256, 192) :
                    createTexture(&screenFrame[(256 * 192) << (shift * 2)], 256 << shift, 192 << shift);
            }
            if (update || !lastFrame) {
                if (lastTopTexture) destroyTexture(lastTopTexture);
                if (lastBotTexture) destroyTexture(lastBotTexture);
                lastTopTexture = (lastFrame && showTop) ? createTexture(&lastFrame[0], 256, 192) : nullptr;
                lastBotTexture = (lastFrame && showBot) ? createTexture(&lastFrame[256 * 192], 256, 192) : nullptr;
            }
        }

        HB_ADD_US(HB_UI_TEXTURE_US, hbTexture);
        HB_SET(HB_UI_STAGE, 2);
        HB_TIMER(hbDraw);
        startFrame(0, true);
        HB_SET(HB_UI_STAGE, 3);
        // Build the screens at the selected scale once for each new frame
        if (compose && (update || !composed[0] || composedHigh != composeHigh))
            composeScreens(topTexture, botTexture, hiResTexture, hiResScreens, hiResShift, texPacked, composeHigh,
                hiResCaptureTexture, captureData.shift, captureSourceTexture);
        if (composeGba && (update || !composed[0] || composedHigh))
            composeGbaScreen(gbaTexture, gbaTexPacked);
        if (blank) composedLast[0] = composedLast[1] = nullptr; // Ghosting doesn't blend in the last game's screens
#if defined(HEARTBEAT) && defined(GPU_TIMELINE)
        gpuLap(HB_UI_GPU_COMPOSE_US);
#endif

        // Draw the screen frames first, so the screens go over them
        if (frameTextures[0] || frameTextures[1]) {
            updateLights();
            drawFrames(frameTextures[0], frameTextures[1]);
#if defined(HEARTBEAT) && defined(GPU_TIMELINE)
            gpuLap(HB_UI_GPU_FRAMES_US);
#endif
        }

        // The sharp filter is drawn with the linear one, and the screens' texture coordinates moved; the LCD grid is
        // the sharp filter with gaps darkened between the DS pixels
        drawSharp = (Settings::screenFilter == 1 || Settings::screenFilter == 3);
        drawGrid = (Settings::screenFilter == 3);
        if (gbaMode) {
            // Draw the GBA screen, or the one built from it, with the last one for ghosting
            drawLastScreen = composeGba ? (ghost ? composedLast[0] : nullptr) : lastGbaTexture;
            drawTexture(composeGba ? composed[0] : gbaTexture, 0, 0, 240 << shift, 160 << shift, layout.topX,
                layout.topY, layout.topWidth, layout.topHeight, Settings::screenFilter, layout.rotation);
            drawLastScreen = nullptr;
        }
        else { // DS mode
            // Draw the DS screens, or the ones built from them, with the last ones for ghosting, in black with the lid closed
            uint32_t color = core->input.getLid() ? 0xFF000000 : 0xFFFFFFFF;
            int width = screensComposed ? (composedHigh ? 256 * scale3D : 256) : (256 << shift);
            int height = screensComposed ? (composedHigh ? 192 * scale3D : 192) : (192 << shift);
            if (showTop) {
                // Leave the top screen out on the GamePad if only the TV shows both
                if (ScreenLayout::bothOnTvOnly()) drawDisplays = 1;
                drawLastScreen = screensComposed ? (ghost ? composedLast[0] : nullptr) : lastTopTexture;
                drawTexture(screensComposed ? composed[0] : topTexture, 0, 0, width, height, layout.topX, layout.topY,
                    layout.topWidth, layout.topHeight, Settings::screenFilter, layout.rotation, color);
                drawDisplays = 3;
            }
            if (showBot) {
                drawLastScreen = screensComposed ? (ghost ? composedLast[1] : nullptr) : lastBotTexture;
                drawTexture(screensComposed ? composed[1] : botTexture, 0, 0, width, height, layout.botX, layout.botY,
                    layout.botWidth, layout.botHeight, Settings::screenFilter, layout.rotation, color);
            }
            drawLastScreen = nullptr;
        }
        drawSharp = drawGrid = false;

        // Text over the game is placed on the whole display, since only the menus are kept to 16:9
        uint32_t savedHeight = menuHeight, savedTop = menuTop;
        menuHeight = uiHeight;
        menuTop = 0;

#ifdef DRC_DEBUG
        {
            // Show what's known about the GamePad's display, a line at a time
            std::string text = displayDebugText();
            for (size_t start = 0, line = 0; start < text.size(); line++) {
                size_t end = text.find('\n', start);
                if (end == std::string::npos) end = text.size();
                drawString(text.substr(start, end - start), SCALE(5), SCALE(48) + SCALE(26) * line, SCALE(24));
                start = end + 1;
            }
        }
#endif
#ifdef AUDIO_CAPTURE
        // Show how many times the audio capture was marked
        if (audioMarks) drawString("Marks: " + std::to_string(audioMarks), SCALE(5), SCALE(48), SCALE(36));
#endif

#ifdef FRAME_CAPTURE
        // Show how frame capture is going
        static const char *captureStates[] = { "Frame capture: not enough memory", "Recording: ZL + ZR + Y keeps the last frames",
            "Writing capture...", "Capture written to capture.bin, ZL + ZR + Y to record again" };
        drawString(std::string(captureStates[FrameCapture::state.load()]) + " (" + std::to_string(FrameCapture::count) +
            " frames, " + (FrameCapture::snaps ? "polygons, " : "no polygons, ") + std::to_string(FrameCapture::written) +
            " written)", SCALE(5), SCALE(48), SCALE(36));
#endif

        // Draw the FPS counter if enabled
        if (showFpsCounter) {
            // While a ROM is streamed into RAM, also show how much of it is loaded
            std::string text = std::to_string(core->fps) + " FPS";
#ifdef HEARTBEAT
            // Heartbeat builds also show how often the game swapped its 3D frame in the last second, which is how fast
            // it really runs: a game that can't keep up shows 60 FPS but fewer updates
            {
                static uint32_t lastSwaps = Heartbeat::values[HB_3D_SWAPS], updates = 0;
                static OSTime lastTime = OSGetSystemTime();
                OSTime now = OSGetSystemTime();
                if (OSTicksToMilliseconds(now - lastTime) >= 1000) {
                    uint32_t swaps = Heartbeat::values[HB_3D_SWAPS];
                    updates = uint32_t((swaps - lastSwaps) * 1000ull / OSTicksToMilliseconds(now - lastTime));
                    lastSwaps = swaps;
                    lastTime = now;
                }
                text += "  " + std::to_string(updates) + " UPD";
            }
#endif
            int percent = Cartridge::loadPercent.load();
            if (Settings::romInRam == 2 && percent >= 0 && percent < 100)
                text += "  ROM " + std::to_string(percent) + "%";
            drawString(text, SCALE(5), 0, SCALE(48));
        }

#if defined(PROFILE_EMU) && !defined(HEARTBEAT)
        // With PROFILE_EMU, show where the emulator thread spends its time, as a share of each second and per frame
        // Heartbeat builds log it instead, since drawing this much text slows the GPU enough to change the results
        if (showFpsCounter) {
            static uint64_t last[EP_COUNT];
            static OSTime lastTime = OSGetSystemTime();
            static std::string lines[10];
            OSTime now = OSGetSystemTime();
            if (OSTicksToMilliseconds(now - lastTime) >= 1000) {
                double wall = double(now - lastTime), frames = std::max(core->fps, 1);
                double pct[EP_COUNT], ms[EP_COUNT];
                for (int i = 0; i < EP_COUNT; i++) {
                    uint64_t t = EmuProfile::ticks[i];
                    pct[i] = (t - last[i]) * 100.0 / wall;
                    ms[i] = (t - last[i]) * 1000.0 / OSTimerClockSpeed / frames;
                    last[i] = t;
                }
                double arm9 = pct[EP_ARM9] + pct[EP_BOTH] - pct[EP_BOTH_ARM7];
                double arm7 = pct[EP_ARM7] + pct[EP_BOTH_ARM7];
                double arm9ms = ms[EP_ARM9] + ms[EP_BOTH] - ms[EP_BOTH_ARM7];
                double arm7ms = ms[EP_ARM7] + ms[EP_BOTH_ARM7];
                double other = 100 - pct[EP_ARM9] - pct[EP_ARM7] - pct[EP_BOTH] - pct[EP_TASKS];
                char text[128];
                snprintf(text, sizeof(text), "ARM9 %.0f%% %.1fms/f (alone %.0f%%, with ARM7 %.0f%%)", arm9, arm9ms,
                    pct[EP_ARM9], pct[EP_BOTH] - pct[EP_BOTH_ARM7]);
                lines[0] = text;
                snprintf(text, sizeof(text), "ARM7 %.0f%% %.1fms/f, tasks %.0f%% %.1fms/f, other %.0f%%",
                    arm7, arm7ms, pct[EP_TASKS], ms[EP_TASKS], other);
                lines[1] = text;
                snprintf(text, sizeof(text), "2D wait %.0f%% %.1fms/f, 2D draw %.0f%%, compile %.0f%%",
                    pct[EP_WAIT2D], ms[EP_WAIT2D], pct[EP_DRAW2D], pct[EP_COMPILE]);
                lines[2] = text;
                snprintf(text, sizeof(text), "3D join %.1fms/f, 2D join %.1fms/f, geometry %.1fms/f, audio %.1fms/f",
                    ms[EP_JOIN3D], ms[EP_JOIN2D], ms[EP_GEOM], ms[EP_SPU]);
                lines[3] = text;
                snprintf(text, sizeof(text), "Geometry ms/f: vertex %.1f (clip %.1f), matrix %.1f, texcoord %.1f, other %.1f, "
                    "FIFO writes %.1f, worker wait %.1f", ms[EP_GEOM_VTX], ms[EP_GEOM_CLIP], ms[EP_GEOM_MTX], ms[EP_GEOM_TEX],
                    ms[EP_GEOM_OTHER], ms[EP_GXFIFO], ms[EP_GEOM_SYNC]);
                lines[5] = text;
                static uint32_t lastCount[EC_COUNT];
                double lineCounts[EC_COUNT];
                for (int i = 0; i < EC_COUNT; i++) {
                    lineCounts[i] = (EmuProfile::counts[i] - lastCount[i]) / frames;
                    lastCount[i] = EmuProfile::counts[i];
                }
                snprintf(text, sizeof(text), "2D lines/f: emu A %.0f, emu B %.0f, thread B %.0f; 3D help %.1fms/f, "
                    "3D wait %.1fms/f, capture %.1fms/f", lineCounts[EC_LINES_EMU], lineCounts[EC_LINES_HALF],
                    lineCounts[EC_LINES_THREAD], ms[EP_3D_HELP], ms[EP_3D_WAIT], ms[EP_CAPTURE]);
                lines[6] = text;
                snprintf(text, sizeof(text), "2D ms/f: clear %.1f, objects %.1f, BGs %.1f, blend %.1f, output %.1f; "
                    "3D swap %.1f, frame copy %.1f", ms[EP_2D_CLEAR], ms[EP_2D_OBJ], ms[EP_2D_BG], ms[EP_2D_BLEND],
                    ms[EP_2D_OUT], ms[EP_SWAP3D], ms[EP_FRAMECOPY]);
                lines[7] = text;
                static uint64_t lastRender[4][RP_COUNT];
                double renderMs[RP_COUNT] = {};
                for (int t = 0; t < 4; t++) {
                    for (int i = 0; i < RP_COUNT; i++) {
                        renderMs[i] += (EmuProfile::renderTicks[t][i] - lastRender[t][i]) * 1000.0 / OSTimerClockSpeed / frames;
                        lastRender[t][i] = EmuProfile::renderTicks[t][i];
                    }
                }
                snprintf(text, sizeof(text), "3D threads ms/f (all threads): draw %.1f, finish %.1f, wait %.1f",
                    renderMs[RP_DRAW], renderMs[RP_FINISH], renderMs[RP_WAIT]);
                lines[8] = text;
                static uint64_t lastPixel[3][PX_COUNT];
                double pixelMs[PX_COUNT] = {};
                for (int c = 0; c < 3; c++) {
                    for (int i = 0; i < PX_COUNT; i++) {
                        pixelMs[i] += (EmuProfile::pixelTicks[c][i] - lastPixel[c][i]) * 1000.0 / OSTimerClockSpeed / frames;
                        lastPixel[c][i] = EmuProfile::pixelTicks[c][i];
                    }
                }
                snprintf(text, sizeof(text), "3D draw ms/f: clear %.1f, span setup %.1f, pixel depth %.1f, interp %.1f, texel %.1f, "
                    "write %.1f", pixelMs[PX_CLEAR], pixelMs[PX_SPAN], pixelMs[PX_DEPTH], pixelMs[PX_INTERP], pixelMs[PX_TEXEL],
                    pixelMs[PX_WRITE]);
                lines[9] = text;

                // List the most expensive scheduled tasks
                static const char *names[] = { "run", "reset", "cart9", "cart7", "dma9.0", "dma9.1", "dma9.2", "dma9.3",
                    "dma7.0", "dma7.1", "dma7.2", "dma7.3", "line256", "line355", "gba240", "gba308", "gx", "irq9",
                    "irq7", "spu", "gbaspu", "tm9.0", "tm9.1", "tm9.2", "tm9.3", "tm7.0", "tm7.1", "tm7.2", "tm7.3",
                    "wifi", "wifi2", "wifi3", "aes", "ndma9", "ndma7", "sd1", "sd2" };
                static uint64_t lastTask[64];
                double taskMs[MAX_TASKS];
                for (int i = 0; i < MAX_TASKS; i++) {
                    taskMs[i] = (EmuProfile::taskTicks[i] - lastTask[i]) * 1000.0 / OSTimerClockSpeed / frames;
                    lastTask[i] = EmuProfile::taskTicks[i];
                }
                std::string top;
                for (int j = 0; j < 5; j++) {
                    int best = std::max_element(taskMs, taskMs + MAX_TASKS) - taskMs;
                    snprintf(text, sizeof(text), "%s %.1f  ", names[best], taskMs[best]);
                    top += text;
                    taskMs[best] = -1;
                }
                lines[4] = "Tasks ms/f: " + top;
                lastTime = now;
            }
            for (int i = 0; i < 10; i++)
                drawString(lines[i], SCALE(5), SCALE(48) + SCALE(30) * i, SCALE(30));
        }
#endif
        // Say how to open the lid on the black screens while it's closed
        if (core->input.getLid() && !gbaMode && !core->gbaMode) drawLidText(touchLayout);

        // Draw the notice in a pill at the bottom, fading out over its last 300 ms
        std::chrono::duration<float> noticeLeft = noticeEnd - std::chrono::steady_clock::now();
        if (noticeLeft.count() <= 0) notice.clear();
        if (!notice.empty()) {
            float alpha = std::min(1.0f, noticeLeft.count() / 0.3f);
            float width = stringWidth(notice) * SCALE(32) / 48.0f + SCALE(48);
            drawPill((uiWidth - width) / 2, SCALE(636), width, SCALE(52), uint32_t(0xC0 * alpha) << 24);
            drawString(notice, (uiWidth - width) / 2 + SCALE(24), SCALE(645), SCALE(32),
                (uint32_t(0xFF * alpha) << 24) | 0xFFFFFF);
        }
        menuHeight = savedHeight;
        menuTop = savedTop;

        HB_SET(HB_UI_STAGE, 5);
        HB_INC(HB_UI_FRAMES);
        // Scan for key input
        uint32_t pressed = getInputPress();
        uint32_t held = getInputHeld();

        // Open the menu when the HOME button is released, or close or open the DS's lid once it's been held for a while
        if (pressed & homeKey) {
            homeHeld = true;
            homeStart = std::chrono::steady_clock::now();
        }
        bool openMenu = hotkeyPressed(INPUT_MENU, pressed, held);
        if (homeHeld && std::chrono::steady_clock::now() - homeStart >= std::chrono::milliseconds(700)) {
            homeHeld = false;
            if (!core->gbaMode) core->input.setLid(!core->input.getLid());
        }
        else if (homeHeld && !(held & homeKey)) {
            openMenu = true;
        }
        if (openMenu) homeHeld = false;
        uint32_t blocked = keysBlocked.load() | homeKey;
        pressed &= ~blocked;
        held &= ~blocked;

        // Give the GBA slot's accessory its input
        updateSlot2(pressed, held);

        // Move and draw the right stick's pointer, which takes the stick and its touch key from the game while it's on
        // The paddle controller has the stick instead
        bool pointerTouch = false;
        if (stickPointer && !gbaMode && core->slot2.getDevice() != SLOT2_PADDLE) {
            pointerTouch = updatePointer(held, touchLayout);
            pressed &= ~(pointerKeys | keyBinds[INPUT_POINTER_TOUCH]);
            held &= ~(pointerKeys | keyBinds[INPUT_POINTER_TOUCH]);
        }
        keysTaken.store(slot2Taken | ((stickPointer && !gbaMode && core->slot2.getDevice() != SLOT2_PADDLE) ?
            (pointerKeys | keyBinds[INPUT_POINTER_TOUCH]) : 0));
#ifdef AUDIO_CAPTURE
        // Mark the audio capture when L, R and Y are pressed
        uint32_t markCombo = keyBinds[INPUT_L] | keyBinds[INPUT_R] | keyBinds[INPUT_Y];
        static bool markHeld = false;
        if ((held & markCombo) == markCombo && !markHeld) {
            FrameLog::mark();
            audioMarks++;
        }
        markHeld = (held & markCombo) == markCombo;
#endif

#ifdef FRAME_CAPTURE
        // Record frames into a ring all the time, as many as fit; when L, R and Y are pressed, keep the last ones,
        // a few frames on so the frames shown when they were pressed are finished
        if (!FrameCapture::frames) {
            for (int n = FrameCapture::FRAMES; n >= 30 && !FrameCapture::frames; n -= 30) {
                FrameCapture::frames = new (std::nothrow) FrameCapture::Frame[n]();
                if (FrameCapture::frames) FrameCapture::count = n;
            }
            // The 3D frames' polygons too, if there's room after the frames
            FrameCapture::snapBytes = 12 + FrameCapture::SNAP_POLYGONS * sizeof(_Polygon) +
                FrameCapture::SNAP_VERTICES * sizeof(Vertex) + FrameCapture::SNAP_EXTRA;
            if (FrameCapture::frames)
                FrameCapture::snaps = new (std::nothrow) uint8_t[FrameCapture::SNAPS * FrameCapture::snapBytes]();
            if (FrameCapture::frames) FrameCapture::state.store(1);
        }
        uint32_t combo = keyBinds[INPUT_L] | keyBinds[INPUT_R] | keyBinds[INPUT_Y];
        static bool comboHeld = false;
        if ((held & combo) == combo && !comboHeld) {
            if (FrameCapture::state.load() == 1 && !FrameCapture::stopFrame) {
                FrameCapture::stopFrame = FrameCapture::emuFrame + 6;
            }
            else if (FrameCapture::state.load() == 3) {
                FrameCapture::stopFrame = 0;
                FrameCapture::state.store(1);
            }
        }
        comboHeld = (held & combo) == combo;
#endif

        // Send input to the core
        for (int i = INPUT_A; i < INPUT_MENU; i++) {
#ifdef FRAME_LOG_WALK
            if (i == INPUT_UP) continue; // The core holds Up itself
#endif
            if (pressed & keyBinds[i])
                core->input.pressKey(i);
            else if (!(held & keyBinds[i]))
                core->input.releaseKey(i);
        }
#ifdef FRAME_LOG
        // Time new presses of the keys games read from KEYINPUT, and when the game first read them
        static uint32_t lastPress = 0;
        if (core->input.pressCount != lastPress) {
            lastPress = core->input.pressCount;
            FrameLog::keyPress(core->input.pressKeys, core->input.pressFrame, core->input.pressTick);
        }
        static uint32_t lastRead = 0;
        if (core->input.readCount != lastRead) {
            lastRead = core->input.readCount;
            FrameLog::keyRead(core->input.readTick, core->input.readFrame);
        }
#endif

        // Scan for touch input, falling back to a special function if provided
        MenuTouch touch = getInputTouch();
        if (!touch.pressed && specialTouch)
            touch = (*specialTouch)();
#ifdef FRAME_LOG
        static bool lastPen = false;
        bool pen = touch.pressed || pointerTouch;
        if (pen && !lastPen) {
            FrameLog::keyPress(BIT(10), core->gpu.frameNumber);
            core->input.watchPen = true;
        }
        lastPen = pen;
#endif

        if (touch.pressed) {
            // Determine the touch position relative to the emulated touch screen
            ScreenLayout *sl = touchLayout ? touchLayout : &layout;
            int touchX = sl->getTouchX(SCALEH(touch.x, sl->winHeight), SCALEH(touch.y, sl->winHeight));
            int touchY = sl->getTouchY(SCALEH(touch.x, sl->winHeight), SCALEH(touch.y, sl->winHeight));

            // Send the touch coordinates to the core
            core->input.pressScreen();
            core->spi.setTouch(touchX, touchY);
        }
        else if (pointerTouch) {
            // Touch where the pointer is
            core->input.pressScreen();
            core->spi.setTouch(pointerX, pointerY);
        }
        else { // Released
            // Release the touch screen press
            core->input.releaseScreen();
            core->spi.clearTouch();
        }

        // Send microphone input to the core, which hears noise instead while blowing is held
        core->spi.setMicBlow(hotkeyHeld(INPUT_MIC_BLOW, held));
        if (micInput) {
            int16_t samples[1024];
            while (size_t count = getMicSamples(samples, 1024))
                core->spi.sendMicData(samples, count, micRate);
        }
        else {
            closeMic();
        }

        // Finish drawing
        HB_ADD_US(HB_UI_DRAW_US, hbDraw);
        HB_SET(HB_UI_STAGE, 4);
        HB_TIMER(hbEnd);
        endFrame();
        HB_ADD_US(HB_UI_END_US, hbEnd);
#ifdef FRAME_LOG
        FrameLog::swapped();
#endif

        // Restore the FPS limiter when pausing or releasing fast-forward hold
        if ((fpsLimiterBackup && openMenu) ||
            (uint32_t(fpsLimiterBackup - 1) < 0x100 && !hotkeyHeld(INPUT_FAST_HOLD, held))) {
            Settings::fpsLimiter = fpsLimiterBackup & 0xFF;
            fpsLimiterBackup = 0;
        }

        // Restart the emulator if the DSi asked to be reset, from the DSi menu with the RAM kept if that's what it asked for
        if (core->restartRequested.load()) {
            stopCore();
            core->keepResetRam();
            bool created = createCore();
            std::vector<uint8_t>().swap(Core::resetRam);
            if (created) startCore();
            else fileBrowser();
        }

        // Close the game when the system turns its power off, like the DS firmware after its settings are saved, and
        // go back to the file browser, where there's no game left to go back to
        if (core && core->powerOffRequested.load()) {
            closeCore();
            fileBrowser();
            continue;
        }

#ifdef FRAME_LOG_WALK
        // Walk builds load the quick state again 300 frames after each load, for five walks, so builds can be compared
        // on the same frames
        static int walks = 0;
        if (core && core->gpu.walkFrame.load() != ~0u && core->gpu.walkFrame.load() >= 300 && stateHotkey < 0) {
            core->gpu.walkFrame.store(~0u);
            if (++walks < 5) stateHotkey = INPUT_QUICK_LOAD;
        }
#endif
        // Handle pressing special hotkeys
        if (stateHotkey >= 0) {
            // Save or load a state now that the last frame shows its notice
            if (stateHotkey == INPUT_NEW_STATE)
                newStateHotkey();
            else
                quickHotkey(stateHotkey == INPUT_QUICK_LOAD);
            stateHotkey = -1;
        }
        else if (openMenu) {
            // Open the pause menu
            pauseMenu();
        }
        else if (hotkeyPressed(INPUT_FAST_HOLD, pressed, held)) {
            // Disable the FPS limiter
            if (Settings::fpsLimiter != 0) {
                fpsLimiterBackup = Settings::fpsLimiter;
                Settings::fpsLimiter = 0;
            }
        }
        else if (hotkeyPressed(INPUT_FAST_TOGG, pressed, held)) {
            // Toggle between disabling and restoring the FPS limiter
            if (Settings::fpsLimiter != 0) {
                fpsLimiterBackup = Settings::fpsLimiter | 0x100;
                Settings::fpsLimiter = 0;
            }
            else if (fpsLimiterBackup != 0) {
                Settings::fpsLimiter = fpsLimiterBackup & 0xFF;
                fpsLimiterBackup = 0;
            }
        }
        else if (hotkeyPressed(INPUT_SCRN_SWAP, pressed, held)) {
            // Toggle between favoring the top or bottom screen, keeping how much
            static const int swapped[] = { 1, 2, 1, 4, 3 };
            ScreenLayout::screenSizing = swapped[ScreenLayout::screenSizing % 5];
            changed = true;
        }
        else if (hotkeyPressed(INPUT_ROTATE_CW, pressed, held) || hotkeyPressed(INPUT_ROTATE_CCW, pressed, held)) {
            // Toggle between no rotation and the hotkey's rotation, for games that are held sideways only some of the
            // time and for software without its own settings like DSi menu titles
            int rotation = hotkeyPressed(INPUT_ROTATE_CW, pressed, held) ? 1 : 2;
            ScreenLayout::screenRotation = (ScreenLayout::screenRotation == rotation) ? 0 : rotation;
            changed = true;
        }
        else if (romLoaded() && hotkeyPressed(INPUT_QUICK_SAVE, pressed, held)) {
            stateHotkey = INPUT_QUICK_SAVE;
            showNotice("Saving state...", 1000);
        }
        else if (romLoaded() && hotkeyPressed(INPUT_QUICK_LOAD, pressed, held)) {
            stateHotkey = INPUT_QUICK_LOAD;
            showNotice("Loading state...", 1000);
        }
        else if (romLoaded() && hotkeyPressed(INPUT_NEW_STATE, pressed, held)) {
            stateHotkey = INPUT_NEW_STATE;
            showNotice("Saving state...", 1000);
        }
        else if (romLoaded() && hotkeyPressed(INPUT_STATE_LIST, pressed, held)) {
            // Open the list of states, and go back to the game whether one was saved or loaded or not
            stopCore();
            stateMenu();
            startCore();
        }
    }

    // Free the frame textures
    if (gbaTexture) gbaTexPacked ? destroyHiResTexture(gbaTexture) : destroyTexture(gbaTexture);
    Gpu::freeHiRes3D(gbaPackedData);
    gbaPackedData = nullptr;
    if (topTexture) texPacked ? destroyHiResTexture(topTexture) : destroyTexture(topTexture);
    if (botTexture) texPacked ? destroyHiResTexture(botTexture) : destroyTexture(botTexture);
    Gpu::freeHiRes3D(packedData);
    packedData = nullptr;
    if (lastTopTexture) destroyTexture(lastTopTexture);
    if (lastBotTexture) destroyTexture(lastBotTexture);
    if (lastGbaTexture) destroyTexture(lastGbaTexture);
    if (hiResTexture) destroyHiResTexture(hiResTexture);
    destroyHiResTexture(hiResCaptureTexture);
    destroyHiResTexture(captureSourceTexture);
    for (void *&texture : blendTextures) {
        destroyHiResTexture(texture);
        texture = nullptr;
    }
    Gpu::freeHiRes3D(hiResBlendData);
    hiResBlendData = nullptr;
    Gpu::freeHiRes3D(hiResData);
    Gpu::freeHiRes3D(captureData.hiRes);
    Gpu::freeHiRes3D(captureData.source);
    hiResTexture = nullptr;
    hiResCaptureTexture = captureSourceTexture = nullptr;
    hiResData = nullptr;
    captureData = CaptureOut();
    screenFrame = framebuffer;
    lastFrame = nullptr;
}

bool ConsoleUI::hotkeyHeld(int input, uint32_t held) {
    // Hold a hotkey with any of its buttons, or with both buttons of its combo
    uint32_t combo = keyCombos[input - INPUT_MENU];
    return (held & keyBinds[input]) || (combo && (held & combo) == combo);
}

bool ConsoleUI::hotkeyPressed(int input, uint32_t pressed, uint32_t held) {
    // Press a hotkey with any of its buttons, or with its combo when the second button goes down
    uint32_t combo = keyCombos[input - INPUT_MENU];
    return (pressed & keyBinds[input]) || (combo && (pressed & combo) && (held & combo) == combo);
}

void ConsoleUI::updateSlot2(uint32_t &pressed, uint32_t &held) {
    // Change the sunlight Boktai carts see with its hotkeys
    if (hotkeyPressed(INPUT_SUN_UP, pressed, held)) Settings::sunlight = std::min(10, Settings::sunlight + 1);
    if (hotkeyPressed(INPUT_SUN_DOWN, pressed, held)) Settings::sunlight = std::max(0, Settings::sunlight - 1);

    // Rumble while the Rumble Pak or a GBA cart's motor does, and for 5 frames after, like a motor running down
    // WarioWare: Twisted buzzes its motor a frame at a time, too short for the GamePad's to spin up before it's stopped
    static int rumbleFrames = 0;
    if (core->slot2.takeRumble()) rumbleFrames = 6;
    else if (rumbleFrames > 0) rumbleFrames--;
    setRumble(rumbleFrames > 0);

    // Send the accessory's buttons, which are taken from the game while it's in, or turn the paddle with the right stick
    uint32_t taken = 0;
    switch (core->slot2.getDevice()) {
    case SLOT2_GUITAR: {
        uint8_t keys = 0;
        for (int i = 0; i < 4; i++) {
            if (held & keyBinds[INPUT_GUITAR_GREEN + i]) keys |= BIT(i);
            taken |= keyBinds[INPUT_GUITAR_GREEN + i];
        }
        core->slot2.setGuitarKeys(keys);
        break;
    }

    case SLOT2_PIANO: {
        uint16_t keys = 0;
        for (int i = 0; i < 13; i++) {
            if (held & keyBinds[INPUT_PIANO_C + i]) keys |= BIT(i);
            taken |= keyBinds[INPUT_PIANO_C + i];
        }
        core->slot2.setPianoKeys(keys);
        break;
    }

    case SLOT2_PADDLE: {
        // Turn faster the further the stick is pushed past a dead zone, clockwise to the right
        float x, y;
        getInputStick(x, y);
        if (fabsf(x) > 0.15f) {
            float push = (std::min(fabsf(x), 1.0f) - 0.15f) / 0.85f;
            core->slot2.turnPaddle((x > 0 ? 1 : -1) * int(1 + 31 * push * push));
        }
        taken = pointerKeys;
        break;
    }
    }
    pressed &= ~taken;
    held &= ~taken;
    slot2Taken = taken;
}

bool ConsoleUI::updatePointer(uint32_t held, ScreenLayout *gamepad) {
    // Move the pointer with the right stick past a dead zone, faster the further it's pushed
    // The stick moves it the way it looks on the display, so it's turned with the screens; with only one display
    // rotated, it follows the TV when that shows the touch screen, and the GamePad otherwise
    auto now = std::chrono::steady_clock::now();
    float x, y;
    getInputStick(x, y);
    float length = sqrtf(x * x + y * y);
    if (length > 0.15f) {
        float push = (std::min(length, 1.0f) - 0.15f) / 0.85f;
        float speed = 4.5f * push * push / length;
        float dx = x * speed, dy = -y * speed;
        bool tvTouch = !gamepad || ScreenLayout::arrangement() != 3 || ScreenLayout::bottomFavoured();
        switch (tvTouch ? layout.rotation : gamepad->rotation) {
            case 0: pointerX += dx; pointerY += dy; break; // None
            case 1: pointerX += dy; pointerY -= dx; break; // Clockwise
            default: pointerX -= dy; pointerY += dx; break; // Counter-clockwise
        }
        pointerX = std::max(0.0f, std::min(255.0f, pointerX));
        pointerY = std::max(0.0f, std::min(191.0f, pointerY));
    }

    // Touch for as long as the touch key is held, which drags if the pointer moves meanwhile
    // Show the pointer while it's used, and hide it once it's left alone for long enough unless it's always shown
    bool touching = hotkeyHeld(INPUT_POINTER_TOUCH, held);
    if (length > 0.15f || touching)
        pointerHide = now + std::chrono::seconds(stickPointer == 1 ? 15 : 30);
    if (stickPointer != 3 && now >= pointerHide)
        return touching;

    // Draw the hand with its fingertip on the pointer, on each display that shows the touch screen
    // Each display shows both screens, or one with single screen arrangement, the TV's as set by screen sizing
    ScreenLayout *layouts[] = { &layout, gamepad };
    for (int i = 0; i < 2; i++) {
        if (!layouts[i]) continue;
        if (ScreenLayout::arrangement() == 3 && ScreenLayout::bottomFavoured() == (i == 1)) continue;
        ScreenLayout &l = *layouts[i];
        float px, py;
        switch (l.rotation) {
            case 0: // None
                px = l.botX + (pointerX + 0.5f) * l.botWidth / 256;
                py = l.botY + (pointerY + 0.5f) * l.botHeight / 192;
                break;
            case 1: // Clockwise
                px = l.botX + (191.5f - pointerY) * l.botWidth / 192;
                py = l.botY + (pointerX + 0.5f) * l.botHeight / 256;
                break;
            default: // Counter-clockwise
                px = l.botX + (pointerY + 0.5f) * l.botWidth / 192;
                py = l.botY + (255.5f - pointerX) * l.botHeight / 256;
                break;
        }
        float size = std::min(l.botWidth, l.botHeight) * 0.13f;
        drawOverlay(pointerTexture, px - size * 0.188f, py - size * 0.047f, size, size, i == 1);
    }
    return touching;
}

void ConsoleUI::updateLights() {
    // Light up the display frames' lights by writing them into their textures, only when they change
    if (!core || (!frameTextures[0] && !frameTextures[1])) return;
    auto now = std::chrono::steady_clock::now();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    bool lit[ScreenFrame::LIGHT_COUNT] = {};

    // Light the wireless light while Wi-Fi is on, blinking it while the DS is sending, about 4 times a second like
    // the real light
    static uint32_t lastActivity = 0;
    static std::chrono::steady_clock::time_point lastActive;
    uint32_t activity = core->wifi.activity.load(std::memory_order_relaxed);
    if (activity != lastActivity) {
        lastActivity = activity;
        lastActive = now;
    }
    lit[ScreenFrame::LIGHT_WIRELESS] = Settings::wifi &&
        !(now - lastActive <= std::chrono::milliseconds(250) && ((ms / 125) & 1));

    // Show the GamePad's battery like a DSi's charge and power lights; its states are:
    // -1: disconnected (charge light off, power light blue)
    // 0: charging (charge light orange)
    // 1: charged, while still plugged in (charge light off)
    // 2: critical (power light blinking red, about once a second)
    // 3: low (power light red)
    // 4-5: partly charged (power light blue)
    // 6: fully charged (power light blue)
    int battery = getGamepadBattery();
    lit[ScreenFrame::LIGHT_CHARGE] = (battery == 0);
    lit[ScreenFrame::LIGHT_POWER] = (battery != 2 && battery != 3);
    lit[ScreenFrame::LIGHT_LOW_BATTERY] = (battery == 3 || (battery == 2 && !((ms / 500) & 1)));

    // Write each place's light into the frame if it changed, lit or unlit; each place has one light, except the
    // power light's, which is blue or red, and the unlit one comes from the light numbered like the place
    static const int places[ScreenFrame::LIGHT_COUNT] = { 0, 1, 2, 2 };
    int shown[3] = { -1, -1, -1 };
    for (int i = 0; i < ScreenFrame::LIGHT_COUNT; i++) {
        if (lit[i]) shown[places[i]] = i;
    }
    for (int i = 0; i < 2; i++) {
        if (!frameTextures[i]) continue;
        for (int place = 0; place < 3; place++) {
            if (shown[place] == lightsShown[i][place]) continue;
            lightsShown[i][place] = shown[place];
            const ScreenFrame::LightPatch &patch = lightPatches[i][(shown[place] < 0) ? place : shown[place]];
            if (patch.width) {
                writeTexture(frameTextures[i], (shown[place] < 0) ? patch.unlit.data() : patch.lit.data(), patch.x,
                    patch.y, patch.width, patch.height);
            }
        }
    }
}

void ConsoleUI::updateFrames(ScreenLayout *gamepad) {
    // Work out what each display shows, which is one screen each when split or with the GBA screen, or both otherwise
    // A split display shows the same half of the system as its screen, and GBA mode splits them like the top and bottom
    ScreenFrame::Screen screens[2][2];
    ScreenLayout *layouts[] = { &layout, gamepad };
    int tvCount = (gbaMode || ScreenLayout::arrangement() == 3) ? 1 : 2;
    const int counts[] = { tvCount, ScreenLayout::bothOnTvOnly() ? 1 : tvCount };
    for (int i = 0; i < 2; i++) {
        ScreenLayout &l = *layouts[i];
        bool bottom = (counts[i] == 2) ? false : gbaMode ? (i == 1) :
            (i == 1) ? ScreenLayout::gamepadBottom() : ScreenLayout::bottomFavoured();
        screens[i][0] = { float(l.topX), float(l.topY), float(l.topWidth), float(l.topHeight), bottom };
        screens[i][1] = { float(l.botX), float(l.botY), float(l.botWidth), float(l.botHeight), true };
    }

    // Only draw them again if something changed, since this also runs for changes that don't affect them
    // Their lights don't count, since they're written into them
    static float last[1 + 2 * 2 * 5];
    float next[1 + 2 * 2 * 5] = { float(frameColor) };
    for (int i = 0; i < 4; i++) {
        const ScreenFrame::Screen &screen = screens[i / 2][i & 1];
        const float values[] = { screen.x, screen.y, screen.width, screen.height, float(screen.bottom + counts[i / 2] * 2) };
        memcpy(&next[1 + i * 5], values, sizeof(values));
    }
    if (!memcmp(last, next, sizeof(next))) return;
    memcpy(last, next, sizeof(next));

    for (int i = 0; i < 2; i++) {
        releaseTexture(frameTextures[i]);
        frameTextures[i] = nullptr;
    }
    for (int i = 0; i < 6; i++)
        lightsShown[i / 3][i % 3] = -1;
    if (!frameColor) return;

    // Draw each display's frame in memory, leaving black bars if there isn't enough for it
#ifdef FRAME_ART_TEST
    uint64_t start = OSGetSystemTime();
#endif
    for (int i = 0; i < 2; i++) {
        int width = (i == 0) ? uiWidth : 854, height = (i == 0) ? uiHeight : 480;
        uint32_t *pixels = new (std::nothrow) uint32_t[width * height];
        if (!pixels) continue;
        // Like the real system's one hinge, the lights go under the top screen, so a display that only shows the bottom
        // screen has none
        bool top = (counts[i] == 2 || !screens[i][0].bottom);
        ScreenFrame::draw(pixels, width, height, frameColor - 1, screens[i], counts[i], top, lightPatches[i],
            &_binary_src_ui_console_images_font_bmp_start, charWidths);
        frameTextures[i] = createTexture(pixels, width, height);
        delete[] pixels;
    }
#ifdef FRAME_ART_TEST
    // Log how long that took
    {
        std::lock_guard<FileLock> fileGuard(fileLock());
        if (FILE *log = fopen((Settings::basePath + "/frameart.txt").c_str(), "a")) {
            fprintf(log, "Color %d, %dx%d, %d screens: %.1f ms\n", frameColor, uiWidth, uiHeight, tvCount,
                OSTicksToMicroseconds(OSGetSystemTime() - start) / 1000.0);
            fclose(log);
        }
    }
#endif
}

static bool isGbRom(std::string name) {
    // Check for a Game Boy ROM, which runs in GBA mode in MiGoomba, built into the app
    std::string ext = name.substr(std::min(name.rfind('.'), name.size()));
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    return ext == ".gb" || ext == ".gbc";
}

// The running game's name in its settings file, and the settings that only take effect when it starts, as it started
static std::string gameCode;
static std::vector<std::pair<int*, const char*>> startSettings;
static std::vector<int> startValues;

static std::string gameSettingsCode(const std::string &ndsPath, const std::string &gbaPath) {
    // Name a game by its code from the ROM header: an NDS ROM's if one is loaded, or the GBA ROM's, or a Game Boy
    // ROM's title, which is all its header has; homebrew without a real code goes by its file name instead
    std::string path = ndsPath.empty() ? gbaPath : ndsPath;
    if (path.empty()) return "";
    uint8_t header[0x150] = {};
    size_t length = 0;
    {
        std::lock_guard<FileLock> guard(fileLock());
        if (FILE *rom = fopen(path.c_str(), "rb")) {
            length = fread(header, 1, sizeof(header), rom);
            fclose(rom);
        }
    }

    // Game codes are 4 letters and digits, at 0x0C in an NDS header and 0xAC in a GBA one (GBATEK)
    std::string system, code;
    auto read = [&](size_t offset, size_t size, bool title) {
        for (size_t i = offset; i < offset + size && i < length && header[i]; i++) {
            char c = header[i];
            if (!(isalnum((unsigned char)c) || (title && c >= 0x20 && c < 0x7F))) {
                code.clear();
                return;
            }
            code += c;
        }
    };
    if (!ndsPath.empty()) {
        system = "NDS";
        read(0x0C, 4, false);
    }
    else if (isGbRom(gbaPath)) {
        // The title is 16 characters, or 15 on Game Boy Color carts, which use the last byte for their flag (Pan Docs)
        system = "GB";
        read(0x134, (header[0x143] & 0x80) ? 15 : 16, true);
    }
    else {
        system = "GBA";
        read(0xAC, 4, false);
    }
    if ((system != "GB" && code.size() != 4) || code.empty()) {
        size_t start = path.rfind('/') + 1;
        code = path.substr(start, path.rfind('.') - start);
    }

    // Keep the name to characters every file system takes
    for (char &c : code)
        if (strchr("/\\:*?\"<>|", c) || c < 0x20) c = '_';
    while (!code.empty() && (code.back() == ' ' || code.back() == '.')) code.pop_back();
    return system + "-" + code;
}

int ConsoleUI::setPath(std::string path, bool remember) {
    // Remember a ROM that boots as the last one, writing the settings before the game starts, so it isn't already
    // playing while they're written to the SD card
    auto start = [&] {
        if (remember) {
            lastRom = path;
            Settings::save();
        }
        startCore();
    };

    // Set the ROM path if the extension matches
    if (path.find(".nds", path.length() - 4) != std::string::npos) { // NDS ROM
        // If a GBA path is set, allow clearing it
        if (gbaPath != "") {
            if (!message("Loading NDS ROM", "Load the previous GBA ROM alongside this ROM?", 1, "Yes", "No"))
                gbaPath = "";
        }

        // Set the NDS ROM path
        ndsPath = path;

#ifdef JIT_SELFTEST
        // Test the JIT against the interpreter instead of playing
        jitSelfTest();
        ndsPath = "";
        return 1;
#endif
#ifdef ROM_TEST
        // Run tests/rom's ROM instead of playing
        romTest();
        ndsPath = "";
        return 1;
#endif

        // Attempt to boot the core with the set ROMs
        if (createCore()) {
            start();
            return 2;
        }

        // Clear the NDS ROM path if booting failed
        ndsPath = "";
        return 1;
    }
    else if (path.find(".gba", path.length() - 4) != std::string::npos || isGbRom(path)) { // GBA or GB ROM
        // If an NDS path is set, allow clearing it; a GB ROM only runs in GBA mode, so it always clears it
        if (isGbRom(path)) {
            ndsPath = "";
        }
        else if (ndsPath != "") {
            if (!message("Loading GBA ROM", "Load the previous NDS ROM alongside this ROM?", 1, "Yes", "No"))
                ndsPath = "";
        }

        // Set the GBA ROM path
        gbaPath = path;

        // Attempt to boot the core with the set ROMs
        if (createCore()) {
            start();
            return 2;
        }

        // Clear the GBA ROM path if booting failed
        gbaPath = "";
        return 1;
    }
    return 0;
}

bool ConsoleUI::startRom(const std::string &path) {
    // Start a ROM without the file browser, returning whether it started
    // The browser's last ROM is left alone, since this one wasn't chosen there
    struct stat file;
    bool found;
    {
        std::lock_guard<FileLock> guard(fileLock());
        found = !stat(path.c_str(), &file) && S_ISREG(file.st_mode);
    }
    if (!found) {
        message("Error Loading ROM", "This ROM isn't on the SD card:\n" + wrapText(path.substr(basePath.size())));
        return false;
    }

    // Open the browser in the ROM's folder from now on, also if the ROM doesn't start
    curPath = path.substr(0, path.rfind('/'));
    switch (setPath(path)) {
    case 0: // Not a ROM
        message("Error Loading ROM", "This file isn't a ROM that Maelle can run:\n" +
            wrapText(path.substr(basePath.size())));
        return false;
    case 1: // ROM failed to load, with the reason already shown
        return false;
    default:
        return true;
    }
}

uint32_t ConsoleUI::menu(std::string title, std::vector<MenuItem> &items,
    int &index, std::string actionX, std::string actionPlus, std::string labelA, std::string actionY,
    uint32_t hiddenKeys, const std::vector<std::string> *tabs, int *tab, const std::vector<std::string> *choices, int *choice,
    bool actionYMarked, std::string actionMinus, const std::string *pill, bool pillOn, std::string pillAction) {
    // Define the action strings
    if (actionMinus != "") actionMinus = "\x87 " + actionMinus + "     ";
    if (actionY != "") actionY = "\x7F " + actionY + "     ";
    if (actionPlus != "") actionPlus = "\x83 " + actionPlus + "     ";
    if (actionX != "") actionX = "\x82 " + actionX + "     ";
    std::string actionB = (labelA != "") ? "\x81 Back     " : "\x81 Back";
    std::string actionA = (labelA != "") ? "\x80 " + labelA : "";

    // Calculate touch bounds for the action buttons, with Back reaching the edge if it's the last one
    int boundsAB = 1218 - (stringWidth(actionA) + 2.5f * stringWidth(" ")) * 34 / 48;
    int boundsBX = boundsAB - stringWidth(actionB) * 34 / 48;
    if (labelA == "") boundsAB = 1280;
    int boundsX = boundsBX - stringWidth(actionX) * 34 / 48;
    int boundsY = boundsX - stringWidth(actionY) * 34 / 48;
    int boundsMinus = boundsY - stringWidth(actionMinus) * 34 / 48; // A - action comes after the + one
    int boundsPlus = boundsMinus - stringWidth(actionPlus) * 34 / 48;

    // Lay out the tab names in place of the title, with L and R switching between them
    std::string actionTabs = tabs ? "\x84 Previous     \x85 Next     " : "";

    // A Y action for marked items comes first, before the tab actions, and only shows while a marked item is selected
    int minusEnd = boundsY, yStart = boundsY, yEnd = boundsX;
    if (actionYMarked) {
        minusEnd = boundsX;
        boundsMinus = boundsX - stringWidth(actionMinus) * 34 / 48;
        boundsPlus = boundsMinus - stringWidth(actionPlus) * 34 / 48;
        yEnd = boundsPlus - stringWidth(actionTabs) * 34 / 48;
        yStart = yEnd - stringWidth(actionY) * 34 / 48;
    }
    bool showY = false;
    std::vector<int> tabBounds;
    if (tabs) {
        int x = 72;
        for (std::string name : *tabs) {
            tabBounds.push_back(x);
            x += stringWidth(name) * 38 / 48 + 44;
        }
        tabBounds.push_back(x);
    }

    // Lay out a switch between choices in the top right corner, as a pill with a part for each, if there is one,
    // ending with the + symbol, since the caller takes + as the button that flips it
    const float switchSize = 28, switchPad = 20, switchTop = 30, switchHeight = 44;
    const float switchIcon = stringWidth("\x83") * switchSize / 48 + switchPad;
    std::vector<float> switchBounds;
    if (choices) {
        float x = 1250 - switchIcon; // Ending with the line under it
        for (const std::string &name : *choices)
            x -= stringWidth(name) * switchSize / 48 + 2 * switchPad;
        for (const std::string &name : *choices) {
            switchBounds.push_back(x);
            x += stringWidth(name) * switchSize / 48 + 2 * switchPad;
        }
        switchBounds.push_back(x);
    }

    // Lay out a pill in the same place instead, for a caller with something to show there, like the file browser's
    // folder: a pill like the switch's, holding a smaller one with the text, filled with the accent color when it's on,
    // and while it's off, the Y symbol and what Y does after it, since Y is the caller's button for turning it on. Text
    // too wide for the room after the title loses its start, since a folder's end says the most, with the room for Y's
    // hint kept either way so the text doesn't change
    std::string pillText, pillHint = "\x7F" + (pillAction.empty() ? "" : " " + pillAction);
    const float pillHintGap = 12; // Between the inner pill and the Y symbol
    float pillHintWidth = pillHintGap + stringWidth(pillHint) * switchSize / 48 + switchPad;
    float pillLeft = 0, pillRight = 1250; // The inner pill's ends, while the outer one ends at 1250
    if (pill) {
        if (!pillOn) pillRight -= pillHintWidth;
        float room = 1250 - pillHintWidth - 2 * switchPad - (72 + stringWidth(title) * 42 / 48 + 40);
        pillText = *pill;
        if (stringWidth(pillText) * switchSize / 48 > room) {
            while (!pillText.empty() && stringWidth("..." + pillText) * switchSize / 48 > room) {
                // Take off a whole UTF-8 character at a time
                pillText.erase(0, 1);
                while (!pillText.empty() && (pillText[0] & 0xC0) == 0x80) pillText.erase(0, 1);
            }
            pillText = "..." + pillText;
        }
        pillLeft = pillRight - 2 * switchPad - stringWidth(pillText) * switchSize / 48;
    }

    // The chosen part is filled with the accent color, with the darker of the background and text colors on it
    auto luma = [](uint32_t c) { return (c & 0xFF) * 3 + ((c >> 8) & 0xFF) * 6 + ((c >> 16) & 0xFF); };

    // Define variables for button input
    uint32_t heldKey = 0;
    int heldStep = 0;
    bool scroll = false;
    std::chrono::steady_clock::time_point timeHeld;

    // Define variables for touch input
    int touchIndex = 0;
    bool touchStarted = false;
    bool touchScroll = false;
    MenuTouch touchStart(false, 0, 0);

    // Ensure a header isn't selected
    index += items.empty() ? 0 : items[index].header;
    int min = items.empty() ? 0 : items[0].header;

    // A list starting with a header starts right under the title, since a header has room above its text, which makes
    // room for another row if they're slightly shorter, ending as far above the bottom bar as other lists do
    bool fill = !items.empty() && items[0].header;
    int top = fill ? 88 : 124, rows = fill ? 8 : 7, rowHeight = fill ? 66 : 70;

    // A list with second lines, like games with their publishers, has 6 taller rows ending about where 7 rows do
    if (!fill && std::any_of(items.begin(), items.end(), [](const MenuItem &item) { return !item.tags.empty(); })) {
        rows = 6;
        rowHeight = 82;
    }

    // A list of save states has 4 rows tall enough for their pictures
    bool shots = std::any_of(items.begin(), items.end(), [](const MenuItem &item) { return item.shot; });
    if (shots) {
        rows = 4;
        rowHeight = 126;
    }

    // While scrolling, the selection stays on this row, around the middle
    const int middle = shots ? 1 : 3;

    while (true) {
        // Draw the borders
        startFrame(palette[0]);
        if (tabs) {
            // Draw the tab names, marking the current one with a bar
            for (int i = 0; i < (int)tabs->size(); i++)
                drawString((*tabs)[i], SCALE(tabBounds[i]), SCALE(34), SCALE(38), palette[i == *tab ? 1 : 6]);
            drawRectangle(SCALE(tabBounds[*tab] - 4), SCALE(82), SCALE(tabBounds[*tab + 1] - tabBounds[*tab] - 36),
                SCALE(6), palette[4]);
        }
        else {
            drawString(title, SCALE(72), SCALE(30), SCALE(42), palette[1]);
        }
        if (choices) {
            float left = switchBounds.front(), right = switchBounds.back() + switchIcon;
            drawPill(SCALE(left), SCALE(switchTop), SCALE(right - left), SCALE(switchHeight), palette[2]);
            drawString("\x83", SCALE(switchBounds.back() + switchPad * 0.25f),
                SCALE(switchTop + switchHeight / 2 - switchSize / 2), SCALE(switchSize), palette[1]);
            uint32_t onAccent = (luma(palette[0]) < luma(palette[1])) ? palette[0] : palette[1];
            for (int i = 0; i < (int)choices->size(); i++) {
                float x = switchBounds[i], w = switchBounds[i + 1] - x;
                if (i == *choice)
                    drawPill(SCALE(x + 3), SCALE(switchTop + 3), SCALE(w - 6), SCALE(switchHeight - 6), palette[4]);
                drawString((*choices)[i], SCALE(x + switchPad), SCALE(switchTop + switchHeight / 2 + switchSize * 25 / 96
                    - switchSize * 36 / 48), SCALE(switchSize), (i == *choice) ? onAccent : palette[1]);
            }
        }
        if (pill) {
            uint32_t onAccent = (luma(palette[0]) < luma(palette[1])) ? palette[0] : palette[1];
            drawPill(SCALE(pillLeft), SCALE(switchTop), SCALE(1250 - pillLeft), SCALE(switchHeight), palette[2]);
            drawPill(SCALE(pillLeft + 3), SCALE(switchTop + 3), SCALE(pillRight - pillLeft - 6), SCALE(switchHeight - 6),
                pillOn ? palette[4] : palette[3]);
            if (!pillOn)
                drawString(pillHint, SCALE(pillRight + pillHintGap), SCALE(switchTop + switchHeight / 2 - switchSize / 2),
                    SCALE(switchSize), palette[1]);
            drawString(pillText, SCALE(pillLeft + switchPad), SCALE(switchTop + switchHeight / 2 + switchSize * 25 / 96
                - switchSize * 36 / 48), SCALE(switchSize), pillOn ? onAccent : palette[1]);
        }
        drawRectangle(SCALE(30), SCALE(88), SCALE(1220), lineHeight, palette[1]);
        drawRectangle(SCALE(30), SCALE(648), SCALE(1220), lineHeight, palette[1]);
        // Dev builds also show when they were built, on a second line
        if (MAELLE_DEV) {
            drawString(MAELLE_VERSION, SCALE(72), SCALE(655), SCALE(28), palette[1]);
            drawString(MAELLE_BUILT, SCALE(72), SCALE(685), SCALE(28), palette[1]);
        }
        else {
            drawString(MAELLE_VERSION, SCALE(72), SCALE(667), SCALE(34), palette[1]);
        }
        showY = actionY != "" && (!actionYMarked || (!touchMode && !items.empty() && items[index].marked));
        drawString(actionYMarked ? ((showY ? actionY : "") + actionTabs + actionPlus + actionMinus + actionX + actionB + actionA) :
            (actionTabs + actionPlus + actionMinus + actionY + actionX + actionB + actionA), SCALE(1218), SCALE(667), SCALE(34),
            palette[1], true);

        // Scan for key input
        uint32_t pressed = getInputPress();
        uint32_t held = getInputHeld();

        // Move the selection by a step, clamped to the list and skipping headers in the step's direction
        auto move = [&](int step) {
            if (items.empty()) return;
            int dir = (step < 0) ? -1 : 1;
            int next = std::max(min, std::min<int>(items.size() - 1, index + step));
            if (items[next].header) next += (next + dir >= min && next + dir < (int)items.size()) ? dir : -dir;
            index = next;
        };

        // Handle directional input presses, with up and down moving one item and left and right a whole page
        const uint32_t dirKeys[] = { defaultKeys[INPUT_UP], defaultKeys[INPUT_DOWN],
            defaultKeys[INPUT_LEFT], defaultKeys[INPUT_RIGHT] };
        const int dirSteps[] = { -1, 1, -rows, rows };
        for (int i = 0; i < 4; i++) {
            if (!(pressed & dirKeys[i]) || (pressed & dirKeys[i ^ 1])) continue;

            // Disable touch mode or move the selection box, wrapping around from either end on a fresh press
            if (touchMode) {
                touchMode = false;
                if (!items.empty()) index += items[index].header * ((dirSteps[i] < 0) ? -1 : 1);
            }
            else if (dirSteps[i] < 0 && index == min) {
                move(items.size());
            }
            else if (dirSteps[i] > 0 && !items.empty() && size_t(index) == items.size() - 1) {
                index = min;
            }
            else {
                move(dirSteps[i]);
            }

            // Remember when the input started
            heldKey = dirKeys[i];
            heldStep = dirSteps[i];
            scroll = false;
            timeHeld = std::chrono::steady_clock::now();
        }

        // Switch tabs with the shoulder buttons, which are the DS's L and R in games, returning nothing pressed so the
        // caller lists the new tab's items
        if (tabs && (pressed & (VPAD_BUTTON_L | VPAD_BUTTON_R))) {
            int count = tabs->size();
            *tab = (*tab + ((pressed & VPAD_BUTTON_R) ? 1 : count - 1)) % count;
            touchMode = false;
            return 0;
        }

        // Return button presses so they can be handled externally
        if (((pressed & defaultKeys[INPUT_A]) && !touchMode) || (pressed & defaultKeys[INPUT_B]) || (actionX != ""
            && (pressed & defaultKeys[INPUT_X])) || (actionPlus != "" && (pressed & defaultKeys[INPUT_START])) ||
            (showY && (pressed & defaultKeys[INPUT_Y])) || (pill && (pressed & defaultKeys[INPUT_Y])) ||
            (actionMinus != "" && (pressed & defaultKeys[INPUT_SELECT])) || (pressed & hiddenKeys)) {
            touchMode = false;
            return pressed;
        }

        // Disable touch mode before allowing A presses so the selector is visible
        if ((pressed & defaultKeys[INPUT_A]) && touchMode) {
            touchMode = false;
            index += items.empty() ? 0 : items[index].header;
        }

        // Cancel directional input if it was released
        if (heldKey && !(held & heldKey)) {
            heldKey = 0;
            scroll = false;
        }

        // Scroll continuously while a directional input is held
        if (heldKey && ((heldStep < 0) ? (index > min) : (size_t(index) < items.size() - 1))) {
            // When the input starts, wait a bit before scrolling
            std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - timeHeld;
            if (!scroll && elapsed.count() > 0.5f)
                scroll = true;

            // Scroll by the held step at a fixed time interval
            if (scroll && elapsed.count() > 0.1f) {
                move(heldStep);
                timeHeld = std::chrono::steady_clock::now();
            }
        }

        // Scan for touch input
        MenuTouch touch = getInputTouch();

        // Handle touch input
        if (touch.pressed) {
            // Remember where a touch started
            if (!touchStarted) {
                touchStart = touch;
                touchStarted = true;
                touchScroll = false;
                touchMode = true;
            }

            // Handle touch scrolling
            if (touchScroll) {
                // Scroll the list based on how far it's been dragged
                int newIndex = touchIndex + (touchStart.y - touch.y) / rowHeight;
                if ((int)items.size() > rows && newIndex != touchIndex)
                    index = std::max(middle, std::min<int>(items.size() - rows + middle, newIndex));
            }
            else if (touch.x > touchStart.x + 25 || touch.x < touchStart.x - 25
                || touch.y > touchStart.y + 25 || touch.y < touchStart.y - 25) {
                // Start scrolling from the current index if a touch is dragged
                touchScroll = true;
                touchIndex = std::max(middle, std::min<int>(items.size() - rows + middle, index));
            }
        }
        else { // Released
            // Press Y for the caller if the pill was tapped
            if (pill && touchStarted && !touchScroll && touchStart.y < 88 && touchStart.x >= pillLeft) {
                touchStarted = false;
                return defaultKeys[INPUT_Y];
            }

            // Choose a part of the switch if it was tapped, returning nothing pressed so the caller sees the change
            if (choices && touchStarted && !touchScroll && touchStart.y < 88) {
                // The + symbol moves to the next part
                if (touchStart.x >= switchBounds.back() && touchStart.x < switchBounds.back() + switchIcon) {
                    *choice = (*choice + 1) % choices->size();
                    touchStarted = false;
                    return 0;
                }
                for (int i = 0; i < (int)choices->size(); i++) {
                    if (touchStart.x >= switchBounds[i] && touchStart.x < switchBounds[i + 1]) {
                        *choice = i;
                        touchStarted = false;
                        return 0;
                    }
                }
            }

            // Switch to a tab if its name was tapped
            if (tabs && touchStarted && !touchScroll && touchStart.y < 88) {
                for (int i = 0; i < (int)tabs->size(); i++) {
                    if (touchStart.x >= tabBounds[i] - 22 && touchStart.x < tabBounds[i + 1] - 22) {
                        *tab = i;
                        touchStarted = false;
                        return 0;
                    }
                }
            }

            // Simulate a button press if its action text was tapped
            if (!touchScroll && touchStart.y >= 650) {
                if (touchStart.x >= boundsBX && touchStart.x < boundsAB)
                    return defaultKeys[INPUT_B];
                else if (touchStart.x >= boundsX && touchStart.x < boundsBX)
                    return defaultKeys[INPUT_X];
                else if (showY && touchStart.x >= yStart && touchStart.x < yEnd)
                    return defaultKeys[INPUT_Y];
                else if (touchStart.x >= boundsPlus && touchStart.x < boundsMinus)
                    return defaultKeys[INPUT_START];
                else if (actionMinus != "" && touchStart.x >= boundsMinus && touchStart.x < minusEnd)
                    return defaultKeys[INPUT_SELECT];
            }
            touchStarted = false;
        }

        // Draw the first item separator, which a list starting with a header doesn't need
        if (items.size() > 0 && !items[0].header)
            drawRectangle(SCALE(90), SCALE(top), SCALE(1100), lineHeight, palette[2]);

        // Draw the list items
        int size = std::min<int>(rows, items.size());
        for (int i = 0, offset; i < size; i++) {
            // Determine the scroll offset
            if (index <= middle || (int)items.size() <= rows)
                offset = i;
            else if (index > (int)items.size() - rows + middle)
                offset = items.size() - rows + i;
            else
                offset = i + index - middle;

            // Simulate an A press on a selection if it was tapped
            if (!items[offset].header && (!touchStarted && !touchScroll && touchStart.x >= 90 &&
                touchStart.x < 1190 && touchStart.y >= top + i * rowHeight && touchStart.y < top + (i + 1) * rowHeight)) {
                index = offset;
                return defaultKeys[INPUT_A];
            }

            // Draw UI elements around the list items
            if (!touchMode && offset == index) {
                // Draw a box behind the selected item if not in touch mode
                drawRectangle(SCALE(90), SCALE(top + 1 + i * rowHeight), SCALE(1100), SCALE(rowHeight - 1), palette[3]);
                drawRectangle(SCALE(89), SCALE(top - 3 + i * rowHeight), SCALE(1103), SCALE(5), palette[4]);
                drawRectangle(SCALE(89), SCALE(top - 3 + (i + 1) * rowHeight), SCALE(1103), SCALE(5), palette[4]);
                drawRectangle(SCALE(88), SCALE(top - 2 + i * rowHeight), SCALE(5), SCALE(rowHeight + 3), palette[4]);
                drawRectangle(SCALE(1188), SCALE(top - 2 + i * rowHeight), SCALE(5), SCALE(rowHeight + 3), palette[4]);
            }
            else if (items[offset].separator) {
                // Draw separators between the items
                drawRectangle(SCALE(90), SCALE(top + (i + 1) * rowHeight), SCALE(1100), lineHeight, palette[2]);
            }

            // Draw a header item's name and skip the rest
            if (items[offset].header) {
                drawString(items[offset].name, SCALE(105), SCALE(top + rowHeight - 34 + i * rowHeight), SCALE(28), palette[6]);
                continue;
            }

            // Read what an item shows from its file the first time it's on screen, so rows always appear complete
            if (items[offset].load) {
                std::function<void(MenuItem&)> load;
                load.swap(items[offset].load);
                load(items[offset]);
            }

            // Draw a save state's picture, with the DS's screens side by side, and its name after it
            int x = (items[offset].iconSize > 0) ? 184 : 105;
            if (shots) {
                drawShot(items[offset], x, top + (rowHeight - 108) / 2 + i * rowHeight, 108);
                x += 2 * 144 + 4 + 24;
            }

            // Draw the current item's name, with its tags under it as pills if it has any
            int tagTop = top + i * rowHeight + (shots ? 22 : 0); // Centered in the taller rows of save states
            if (items[offset].tags.empty() && !shots) {
                drawString(items[offset].name, SCALE(x), SCALE(top + (rowHeight - 38) / 2 + i * rowHeight), SCALE(38), palette[1]);
            }
            else {
                drawString(fitString(items[offset].name, (1175 - x) * 48 / 38), SCALE(x), SCALE(tagTop + (shots ? 1 : 6)),
                    SCALE(38), palette[1]);

                // Pills are the separator color with text halfway between the item text and grey, centred 59 down, or
                // further from the name for save states
                const float size = 20, height = 23, pad = 9, gap = 6;
                float center = tagTop + (shots ? 64 : 59), px = x;
                uint32_t textColor = 0xFF000000;
                for (int k = 0; k < 24; k += 8)
                    textColor |= ((((palette[1] >> k) & 0xFF) + ((palette[6] >> k) & 0xFF)) / 2) << k;
                for (const std::string &tag : items[offset].tags) {
                    float w = stringWidth(tag) * size / 48 + 2 * pad;
                    if (px + w > 1175) break;
                    drawPill(SCALE(px), SCALE(center - height / 2), SCALE(w), SCALE(height), palette[2]);
                    drawString(tag, SCALE(px + pad), SCALE(center + size * 12.5f / 48 - size * 36 / 48), SCALE(size), textColor);
                    px += w + gap;
                }
            }

            // Draw the current item's icon if it has one
            if (items[offset].iconSize > 0)
                drawTexture(items[offset].iconTex, 0, 0, items[offset].iconSize,
                    items[offset].iconSize, SCALE(105), SCALE(top + (rowHeight - 64) / 2 + i * rowHeight) + menuTop, SCALE(64), SCALE(64));

            // Draw the current item's setting if it has one, with a dot before it if it's marked
            if (items[offset].setting != "")
                drawString(items[offset].setting, SCALE(1175), SCALE(top + (rowHeight - 32) / 2 + i * rowHeight), SCALE(32), palette[5], true);
            if (items[offset].marked) {
                float x = 1175 - stringWidth(items[offset].setting) * 32.0f / 48 - 26;
                drawPill(SCALE(x), SCALE(top + (rowHeight - 14) / 2 + i * rowHeight), SCALE(14), SCALE(14), palette[4]);
            }
        }

        // Finish drawing
        endFrame();
    }
}

float ConsoleUI::drawShot(const MenuItem &item, float x, float y, float h, bool draw) {
    // Draw a save state's picture at a height, with the DS's screens side by side, returning how wide it is
    if (!item.shotTex) return 0;
    int screens = (item.shotHeight > item.shotWidth) ? 2 : 1;
    float tw = item.shotWidth, th = item.shotHeight / screens, w = h * tw / th;
    for (int i = 0; i < screens && draw; i++) {
        // Keep filtering from reaching into the other screen
        drawTexture(item.shotTex, 0.5f, i * th + 0.5f, tw - 1, th - 1, SCALE(x + i * (w + 4)), SCALE(y) + menuTop,
            SCALE(w), SCALE(h));
    }
    return screens * w + (screens - 1) * 4;
}

uint32_t ConsoleUI::message(std::string title, std::string text, int type, std::string labelA, std::string labelB,
    const MenuItem *shot) {
    // Define the action strings
    std::string actionB = "\x81 " + labelB + "     ";
    std::string actionA = "\x80 " + labelA;

    // Calculate touch bounds for the action buttons
    int boundsA = 1218 + (2.5f * stringWidth(" ")) * 34 / 48;
    int boundsAB = 1218 - (stringWidth(actionA) + 2.5f * stringWidth(" ")) * 34 / 48;
    int boundsB = boundsAB - stringWidth(actionB) * 34 / 48;

    // Define variables for touch input
    bool touchStarted = false;
    bool touchScroll = false;
    MenuTouch touchStart(false, 0, 0);
    uint32_t input = 0;

    while (true) {
        // Draw the borders
        startFrame(palette[0]);
        drawString(title, SCALE(72), SCALE(30), SCALE(42), palette[1]);
        drawRectangle(SCALE(30), SCALE(88), SCALE(1220), lineHeight, palette[1]);
        drawRectangle(SCALE(30), SCALE(648), SCALE(1220), lineHeight, palette[1]);
        if (type < 2) drawString((type ? actionB : "") + actionA, SCALE(1218), SCALE(667), SCALE(34), palette[1], true);

        // Draw each line of text, separated by newline characters
        for (int i = 0, j = 0, y = 0; size_t(j) != std::string::npos; y += 38) {
            j = text.find("\n", i);
            drawString(text.substr(i, j - i), SCALE(90), SCALE(124 + y), SCALE(38), palette[1]);
            i = j + 1;
        }

        // Draw a save state's picture centered in the room under the text, if given
        if (shot) {
            const float height = 288, end = 124 + 38 * (1 + std::count(text.begin(), text.end(), '\n'));
            drawShot(*shot, 640 - drawShot(*shot, 0, 0, height, false) / 2, end + (648 - end - height) / 2, height);
        }

        // Scan for key input
        uint32_t pressed = getInputPress();

        // Dismiss the message and return the result if an action is pressed
        // Input records up to two buttons pressed together, and returns them once they're all released
        if (type == 2) {
            for (int i = 0; i < 32; i++)
                if ((pressed & BIT(i)) && !(input & (input - 1))) input |= BIT(i);
            if (input && !(getInputHeld() & input))
                return input;
        }
        else if (pressed & defaultKeys[INPUT_A]) // Default
            return 1;
        else if ((pressed & defaultKeys[INPUT_B]) && type == 1) // Cancel
            return 0;

        // Scan for touch input
        MenuTouch touch = getInputTouch();

        // Handle touch input
        if (touch.pressed) {
            // Remember where a touch started
            if (!touchStarted) {
                touchStart = touch;
                touchStarted = true;
                touchScroll = false;
                touchMode = true;
            }

            // Track if a touch starts dragging instead of tapping
            if (touch.x > touchStart.x + 25 || touch.x < touchStart.x - 25 ||
                touch.y > touchStart.y + 25 || touch.y < touchStart.y - 25)
                touchScroll = true;
        }
        else { // Released
            // Simulate a button press if its action text was tapped
            if (!touchScroll && touchStart.y >= 650) {
                if (touchStart.x >= boundsAB && touchStart.x < boundsA && type < 2)
                    return 1;
                else if (touchStart.x >= boundsB && touchStart.x < boundsAB && type == 1)
                    return 0;
            }
            touchStarted = false;
        }

        // Finish drawing
        endFrame();
    }
}

static std::string utf16To8(const std::u16string &text);

void ConsoleUI::bannerTitle(const std::u16string &banner, std::string &name, std::vector<std::string> &tags) {
    // Split a DS banner title into lines, which are the game's name, any subtitle, and the publisher last
    std::vector<std::string> lines;
    std::string text;
    for (char16_t c : banner) {
        // Keep printable characters and line breaks, with the DS's other spaces as plain spaces
        if (c == 0xA0 || c == 0x3000) c = ' ';
        if (c == '\n' || c >= 0x20) text += utf16To8(std::u16string(1, c));
    }
    text += "\n";
    for (size_t start = 0, end; (end = text.find('\n', start)) != std::string::npos; start = end + 1) {
        std::string line = text.substr(start, end - start);
        size_t first = line.find_first_not_of(' ');
        if (first == std::string::npos) continue;
        lines.push_back(line.substr(first, line.find_last_not_of(' ') - first + 1));
    }

    // Show the name with any subtitle joined to it on the first line and the publisher on the second, keeping the name
    // given if there's no title
    if (lines.empty()) return;
    name = lines[0];
    for (size_t i = 1; i + 1 < lines.size(); i++)
        name += " " + lines[i];
    if (lines.size() > 1) tags.push_back(lines.back());
}

bool ConsoleUI::fileBrowser() {
    // Return whether the browser was closed for good, or false if going back to a paused game's menu
    // The last ROM started is selected if it's in the folder the browser opens in, only at startup or every time
    static bool startup = true;
    int index = 0;
    bool selectLast = (startup && selectLastRom == 1) || selectLastRom == 2;
    startup = false;
    std::string selectFolder; // The folder just left by going back, selected in its parent
    while (true) {
        // Open the current directory to list files from, keeping other file access out until the list is built, like
        // a ROM still loading in the background
        std::vector<MenuItem> files;
        std::unique_lock<FileLock> listLock(fileLock());
        DIR *dir = opendir(curPath.c_str());
        dirent *entry;

        // Build a list of directories and ROMs
        while (dir && (entry = readdir(dir))) {
            // Get information on a file
            std::string name = entry->d_name;
            std::string subpath = curPath + "/" + name;
            struct stat substat;
            stat(subpath.c_str(), &substat);

            // Add a list entry if appropriate
            std::string stem = name.substr(0, name.rfind('.'));
            if (S_ISDIR(substat.st_mode)) {
                // Add a directory with a generic icon to the list
                files.push_back(MenuItem(name, "", folderTextures[menuTheme], 64));
            }
            else if (name.find(".nds", name.length() - 4) != std::string::npos) {
                // Add an NDS ROM with its decoded icon and its banner's title to the list, or its file name without one
                NdsIcon icon(subpath);
                void *texture = createTexture(icon.getIcon(), 32, 32);
                files.push_back(MenuItem(stem, "", texture, 32));
                // Tag it with its publisher, region, whether it's for the DSi, and its revision if it isn't the first
                std::vector<std::string> &tags = files.back().tags;
                bannerTitle(icon.getTitle(), files.back().name, tags);
                const std::string &code = icon.getGameCode();
                std::string region = (code.size() == 4 && code != "####") ? RomTags::region(code[3]) : "";
                if (!region.empty()) tags.push_back(region);
                // DSi titles are told apart by the kind in their title ID (GBATEK, DSiBrew)
                uint32_t kind = icon.getTitleKind();
                if (kind == 0x00030004) tags.push_back("DSiWare");
                else if (kind == 0x00030005 || kind == 0x0003000F || kind == 0x00030015 || kind == 0x00030017)
                    tags.push_back("DSi System");
                else if (icon.getUnitCode() == 3) tags.push_back("DSi");
                else if (icon.getUnitCode() == 2) tags.push_back("DSi Enhanced");
                if (code[0] == 'I') tags.push_back("Infrared"); // A game code starting with I has it (GBATEK)
                if (icon.getRevision()) tags.push_back("Rev " + std::to_string(icon.getRevision()));
                if (code != "####" && std::all_of(code.begin(), code.end(), [](char c) { return c >= 0x20 && c < 0x7F; }))
                    tags.push_back(code);
                tags.push_back(RomTags::size(substat.st_size));
            }
            else if (name.find(".gba", name.length() - 4) != std::string::npos || isGbRom(name)) {
                // Add a GBA or GB ROM with a generic icon to the list, named by its file, tagged from its header
                files.push_back(MenuItem(stem, "", fileTextures[menuTheme], 64));
                uint8_t header[0x150] = {};
                size_t length = 0;
                if (FILE *rom = fopen(subpath.c_str(), "rb")) {
                    length = fread(header, 1, sizeof(header), rom);
                    fclose(rom);
                }
                files.back().tags = isGbRom(name) ? RomTags::gb(header, length) : RomTags::gba(header, length);
                files.back().tags.push_back(RomTags::size(substat.st_size));
            }
            else {
                continue;
            }
            files.back().file = name;
        }

        // Sort folders first and then games by the names shown, ignoring case
        auto lower = [](std::string text) {
            std::transform(text.begin(), text.end(), text.begin(), ::tolower);
            return text;
        };
        std::sort(files.begin(), files.end(), [&](const MenuItem &a, const MenuItem &b) {
            bool folderA = (a.iconTex == folderTextures[menuTheme]), folderB = (b.iconTex == folderTextures[menuTheme]);
            if (folderA != folderB) return folderA;
            std::string nameA = lower(a.name), nameB = lower(b.name);
            return (nameA != nameB) ? (nameA < nameB) : (a.file < b.file);
        });
        if (dir) closedir(dir);
        listLock.unlock();
        if (selectLast) {
            for (int i = 0; i < (int)files.size(); i++)
                if (curPath + "/" + files[i].file == lastRom) index = i;
            selectLast = false;
        }
        if (!selectFolder.empty()) {
            for (int i = 0; i < (int)files.size(); i++)
                if (files[i].file == selectFolder && files[i].iconTex == folderTextures[menuTheme]) index = i;
            selectFolder.clear();
        }

        // Create the file browser menu
        // The folder shown in the top right is filled in when it's the one the browser starts in, which Y makes it
        std::string folder = curPath.substr(basePath.size());
        if (folder.empty()) folder = "/";
        bool isDefault = (curPath == defaultFolder) || (curPath == basePath && defaultFolder.empty());
        uint32_t pressed = menu("Maelle", files, index, "Settings", "Exit", "OK", "", 0, nullptr, nullptr, nullptr,
            nullptr, false, "Options", &folder, isDefault, "Set Default");

        // Open the launch options, and launch what was chosen; a selected NDS or GBA ROM adds its own options, while
        // booting the system firmware is always offered, even on a folder or in an empty one
        bool launch = (pressed & defaultKeys[INPUT_A]);
        if (pressed & defaultKeys[INPUT_SELECT]) {
            std::string name = files.empty() ? "" : files[index].file;
            bool gba = (name.find(".gba", name.length() - std::min<size_t>(name.length(), 4)) != std::string::npos);
            bool nds = (name.find(".nds", name.length() - std::min<size_t>(name.length(), 4)) != std::string::npos);
            bool folder = files.empty() || files[index].iconTex == folderTextures[menuTheme];
            int saveSize = launchOptions(gba, gba || nds, folder ? "" : (curPath + "/" + name),
                folder ? nullptr : &files[index]);
            if (saveSize == LAUNCH_FIRMWARE) {
                // Boot the firmware with no cartridge inserted, keeping the browser where it was if that fails
                ndsPath = "";
                gbaPath = "";
                if (createCore()) {
                    startCore();
                    return true;
                }
                continue;
            }
            if (saveSize >= 0) {
                Cartridge::setLaunchSave(curPath + "/" + name, saveSize);
                launch = true;
            }
        }

        // Handle menu input
        if (launch) {
            // Navigate to the selected file if any exist
            if (files.empty()) continue;
            curPath += "/" + files[index].file;
            index = 0;

            // Try to set a ROM path, with any launch option only applying to this attempt
            int result = setPath(curPath, true);
            Cartridge::setLaunchSave("", -1);
            switch (result) {
            case 1: // ROM failed to load
                // Remove the ROM from the path and continue browsing
                curPath = curPath.substr(0, curPath.rfind("/"));
                index = 0;
            case 0: // ROM not selected
                continue;

            case 2: // ROM loaded
                // Close the file browser in the ROM's folder; setPath already saved the ROM as the last one
                curPath = curPath.substr(0, curPath.rfind("/"));
                return true;
            }
        }
        else if (pressed & defaultKeys[INPUT_B]) {
            // Navigate to the previous directory, or back to the pause menu from the top if a game is paused
            if (curPath != basePath) {
                selectFolder = curPath.substr(curPath.rfind("/") + 1);
                curPath = curPath.substr(0, curPath.rfind("/"));
                index = 0;
            }
            else if (core) {
                return false;
            }
        }
        else if (pressed & defaultKeys[INPUT_X]) {
            // Open the settings menu
            settingsMenu();
        }
        else if (pressed & defaultKeys[INPUT_START]) {
            // Close the file browser
            return true;
        }
        else if (pressed & defaultKeys[INPUT_Y]) {
            // Start in this folder from now on
            defaultFolder = curPath;
            Settings::save();
            std::string shown = curPath.substr(basePath.size());
            message("Default Folder", "The file browser will now start in:\n" + (shown.empty() ? "/" : shown));
        }
    }
}

static std::u16string utf8To16(const std::string &text) {
    // Convert UTF-8 to UTF-16, for characters that fit in one UTF-16 unit like the DS's
    // Anything longer becomes a question mark
    std::u16string result;
    for (size_t i = 0; i < text.size();) {
        uint8_t c = text[i];
        int extra = (c >= 0xF0) ? 3 : (c >= 0xE0) ? 2 : (c >= 0xC0) ? 1 : 0;
        uint32_t value = c & (0x7F >> (extra + (extra > 0)));
        for (int j = 1; j <= extra && i + j < text.size(); j++)
            value = (value << 6) | (text[i + j] & 0x3F);
        result += (extra < 3) ? char16_t(value) : u'?';
        i += extra + 1;
    }
    return result;
}

static std::string utf16To8(const std::u16string &text) {
    // Convert UTF-16 to UTF-8, for characters that fit in one UTF-16 unit like the DS's
    std::string result;
    for (char16_t c : text) {
        if (c < 0x80) {
            result += char(c);
        }
        else if (c < 0x800) {
            result += char(0xC0 | (c >> 6));
            result += char(0x80 | (c & 0x3F));
        }
        else {
            result += char(0xE0 | (c >> 12));
            result += char(0x80 | ((c >> 6) & 0x3F));
            result += char(0x80 | (c & 0x3F));
        }
    }
    return result;
}

static std::string menuText(const std::u16string &text) {
    // Show text in the menu font, which has the system font's letters, leaving out control characters
    std::u16string shown;
    for (char16_t c : text)
        if (c >= 32) shown += c;
    return utf16To8(shown);
}

static uint32_t readCafeLanguage() {
    // Read the Wii U's language, which numbers the ones shared with the DS the same way
    alignas(0x40) uint32_t value = LG_ENGLISH;
    alignas(0x40) UCSysConfig config = { "cafe.language", 0x777, UC_DATATYPE_UNSIGNED_INT, 0, sizeof(value), &value };
    UCHandle handle = UCOpen();
    if (handle >= 0) {
        if (UCReadSysConfig(handle, 1, &config) != 0) value = LG_ENGLISH;
        UCClose(handle);
    }
    return value;
}

static uint32_t cafeLanguage() {
    // The language can't change while Maelle runs, so it's read once, when the UI starts: the read goes through the
    // system (and any plugin hooking it), and on 2026-12-14 one stalled the UI for over 6 seconds loading a game
    static const uint32_t value = readCafeLanguage();
    return value;
}

void ConsoleUI::settingsMenu() {
    // Define possible values for settings
    const std::vector<std::string> toggle = { "Off", "On" };
    const std::vector<std::string> theme = { "Dark", "Light" };
    const std::vector<std::string> selectLast = { "Off", "Only on First Start", "On" };
    const std::vector<std::string> saveLocation = { "Next to ROM", "Saves Folder" };
    const std::vector<std::string> frames = { "None", "1 Frame", "2 Frames", "3 Frames", "4 Frames", "5 Frames" };
    const std::vector<std::string> threads = { "Disabled", "1 Thread", "2 Threads" };
    const std::vector<std::string> position = { "Center", "Top", "Bottom", "Left", "Right" };
    const std::vector<std::string> rotation = { "None", "Clockwise", "Counter-Clockwise" };
    const std::vector<std::string> rotateOn = { "Both", "TV Only", "GamePad Only" };
    const std::vector<std::string> rotateCamera = { "Off", "Crop", "Black Bars" };
    const std::vector<std::string> arrangement = { "Automatic", "Vertical", "Horizontal", "Single Screen",
        "TV + GamePad (Horizontal)", "TV + GamePad (Vertical)", "Horizontal (TV Only)", "Vertical (TV Only)" };
    const std::vector<std::string> sizing = { "Even", "Enlarge Top", "Enlarge Bottom", "Lean Top", "Lean Bottom" };
    const std::vector<std::string> gap = { "None", "Quarter", "Half", "Full" };
    const std::vector<std::string> filter = { "Nearest", "Sharp", "Linear", "LCD Grid" };
    const std::vector<std::string> aspect = { "Default", "16:10", "16:9", "18:9" };
    std::vector<std::string> frame = { "Off" };
    frame.insert(frame.end(), ScreenFrame::colorNames, ScreenFrame::colorNames + ScreenFrame::COLOR_COUNT);
    const std::vector<std::string> resolution = { "Off", "2x", "3x", "4x (Slower)" };
    const std::vector<std::string> antiAlias = { "DS-Style", "Multisample (Slower)", "Off" };
    const std::vector<std::string> romIn = { "Off", "On", "Streaming" };
    const std::vector<std::string> arm9Speed = { "Auto", "Full (Slower)" };
    const std::vector<std::string> dsiMode = { "Off", "On (Slower)" };
    const std::vector<std::string> language = { "System Language", "Japanese", "English", "French", "German",
        "Italian", "Spanish" };
    const std::vector<std::string> mic = { "Off", "GamePad" };
    const std::vector<std::string> pointer = { "Off", "On (Hide After 15s)", "On (Hide After 30s)", "On (Always)" };
    const std::vector<std::string> accessory = { "None", "Rumble Pak", "Memory Expansion Pak", "Guitar Grip",
        "Easy Piano", "Paddle Controller", "Solar Sensor (Boktai)" };
    const std::vector<std::string> sunlight = { "0 (Dark)", "1", "2", "3", "4", "5", "6", "7", "8", "9", "10 (Bright)" };
    if (Settings::slot2Device >= (int)accessory.size()) Settings::slot2Device = 0;
    Settings::sunlight = std::min(10, std::max(0, Settings::sunlight));
    Settings::highRes3D = Settings::scale3D() - 1;
    if (Settings::gpuAntiAlias >= (int)antiAlias.size()) Settings::gpuAntiAlias = 0;

    // Define names for the bindable inputs
    const char *inputNames[INPUT_MAX] = {
        "A Button", "B Button", "Select Button", "Start Button",
        "Right Button", "Left Button", "Up Button", "Down Button",
        "R Button", "L Button", "X Button", "Y Button", "Menu Button",
        "Fast Forward Hold", "Fast Forward Toggle", "Screen Swap Toggle",
        "Rotate Clockwise", "Rotate Counter-Clockwise",
        "Quick Save", "Quick Load", "New Save State", "Save States",
        "Blow into Mic", "Pointer Touch",
        "Sunlight Up", "Sunlight Down", "Green Fret", "Red Fret", "Yellow Fret", "Blue Fret",
        "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B", "High C"
    };

    // List the inputs under headers, which are -1
    std::vector<int> inputRows = { -1 };
    for (int i = INPUT_A; i <= INPUT_Y; i++) inputRows.push_back(i);
    inputRows.push_back(-1);
    for (int i = INPUT_MENU; i <= INPUT_SUN_DOWN; i++) inputRows.push_back(i);
    inputRows.push_back(-1);
    for (int i = INPUT_GUITAR_GREEN; i <= INPUT_GUITAR_BLUE; i++) inputRows.push_back(i);
    inputRows.push_back(-1);
    for (int i = INPUT_PIANO_C; i <= INPUT_PIANO_HIGH_C; i++) inputRows.push_back(i);
    const char *inputHeaders[] = { "Buttons", "Hotkeys", "Guitar Grip", "Easy Piano" };

    // The Mii name is shown for the nickname when it isn't set
    std::u16string miiName = getMiiName();

    // Split the settings into tabs, remembering the last one opened and where each was left
    enum { TAB_EMULATION, TAB_GRAPHICS, TAB_SCREEN, TAB_CONSOLE, TAB_CONTROLS, TAB_MAELLE, TAB_COUNT };
    const std::vector<std::string> tabs = { "Emulation", "Graphics", "Screen", "Console", "Controls", "Maelle" };
    static int tab = TAB_EMULATION;
    int indices[TAB_COUNT] = {};

    // While a game runs, the settings can be changed for everyone or for just that game, remembering which was last
    static bool forGame = false;
    const std::vector<std::string> modes = { "All Games", "This Game" };
    Settings::editGame(forGame);

    while (true) {
        // Create a list of settings and current values, remembering what each one changes
        std::vector<MenuItem> settings;
        std::vector<std::pair<int*, int>> values;
        std::vector<const std::vector<std::string>*> choiceLists;
        auto header = [&](const char *name) {
            settings.push_back(MenuItem(name, true));
            values.push_back({ nullptr, 0 });
        };
        auto add = [&](const char *name, int &value, const std::vector<std::string> &choices) {
            settings.push_back(MenuItem(name, choices[value % choices.size()]));
            settings.back().marked = Settings::editingGame() && Settings::ownValue(&value);
            values.push_back({ &value, (int)choices.size() });
            choiceLists.resize(settings.size() - 1);
            choiceLists.push_back(&choices);
        };
        int nicknameIndex = -1, dnsIndex = -1, syncIndex = -1, manualIndex = -1, aboutIndex = -1;

        switch (tab) {
        case TAB_EMULATION:
            add("Skip Frames", Settings::frameskip, frames);
            add("JIT", Settings::jit, toggle);
            add("Fast CPU Timing", Settings::fastTiming, toggle);
            add("DSi Mode", Settings::dsiMode, dsiMode);
            add("Direct Boot", Settings::directBoot, toggle);
            add("FPS Limiter", Settings::fpsLimiter, toggle);
            add("Sync to Display", Settings::syncToDisplay, toggle);
            add("Keep ROM in RAM", Settings::romInRam, romIn);
            add("ARM9 Speed", Settings::arm9Speed, arm9Speed);
            break;

        case TAB_GRAPHICS:
            add("GPU 3D Renderer", Settings::hardware3D, toggle);
            if (!Settings::hardware3D) {
                // These only do something for the software renderer
                add("Threaded 2D", Settings::threaded2D, toggle);
                add("Threaded 3D", Settings::threaded3D, threads);
            }
            add("Fast 2D Threads", Settings::fast2D, toggle);
            add("High-Resolution 3D", Settings::highRes3D, resolution);
            add("GPU 3D Anti-Aliasing", Settings::gpuAntiAlias, antiAlias);
            add("Simulate Ghosting", Settings::screenGhost, toggle);
            break;

        case TAB_SCREEN:
            add("Screen Position", ScreenLayout::screenPosition, position);
            add("Screen Rotation", ScreenLayout::screenRotation, rotation);
            add("Rotate On", ScreenLayout::rotateDisplays, rotateOn);
            add("Rotate Camera", ScreenLayout::rotateCamera, rotateCamera);
            add("Screen Arrangement", ScreenLayout::screenArrangement, arrangement);
            add("Screen Sizing", ScreenLayout::screenSizing, sizing);
            add("Screen Gap", ScreenLayout::screenGap, gap);
            add("Screen Filter", Settings::screenFilter, filter);
            add("Aspect Ratio", ScreenLayout::aspectRatio, aspect);
            add("Integer Scale", ScreenLayout::integerScale, toggle);
            add("GBA Crop", ScreenLayout::gbaCrop, toggle);
            add("Screen Frame", frameColor, frame);
            break;

        case TAB_CONSOLE:
            header("User");
            add("Game Language", gameLanguage, language);
            nicknameIndex = settings.size();
            settings.push_back(MenuItem("Nickname", nickname.empty() ?
                (miiName.empty() ? "Mii Name" : "Mii Name (" + menuText(miiName) + ")") :
                menuText(utf8To16(nickname))));
            values.push_back({ nullptr, 0 });

            header("Input");
            add("Microphone", micInput, mic);
            add("Right Stick Pointer", stickPointer, pointer);

            // The accessory is put in when a game starts, so changing it takes a restart
            header("GBA Slot");
            add("Accessory", Settings::slot2Device, accessory);
            add("Sunlight", Settings::sunlight, sunlight);

            header("Wi-Fi");
            add("Wi-Fi", Settings::wifi, toggle);
            if (Settings::wifi) {
                // The DNS server only matters with Wi-Fi on
                dnsIndex = settings.size();
                settings.push_back(MenuItem("DNS Server", Settings::wfcDns));
                values.push_back({ nullptr, 0 });
            }
            break;

        case TAB_CONTROLS:
            for (size_t r = 0, h = 0; r < inputRows.size(); r++) {
                if (inputRows[r] < 0) {
                    header(inputHeaders[h++]);
                    continue;
                }

                // Add the input names with commas (up to 8 entries) and a hotkey's combo, or the word none
                std::string binding;
                for (int j = 0, k = -1; j < 32 && k < 8; j++) {
                    if (!(keyBinds[inputRows[r]] & (1 << j))) continue;
                    if (binding != "") binding += ", ";
                    binding += (++k < 8) ? keyNames[j] : "...";
                }
                if (isHotkey(inputRows[r]) && keyCombos[inputRows[r] - INPUT_MENU]) {
                    uint32_t combo = keyCombos[inputRows[r] - INPUT_MENU];
                    if (binding != "") binding += ", ";
                    binding += std::string(keyNames[__builtin_ctz(combo)]) + " + " +
                        keyNames[31 - __builtin_clz(combo)];
                }
                settings.push_back(MenuItem(inputNames[inputRows[r]], binding == "" ? "None" : binding));
                settings.back().marked = Settings::editingGame() && (Settings::ownValue(&keyBinds[inputRows[r]]) ||
                    (isHotkey(inputRows[r]) && Settings::ownValue(&keyCombos[inputRows[r] - INPUT_MENU])));
                values.push_back({ nullptr, 0 });
            }
            break;

        case TAB_MAELLE:
            add("Menu Theme", menuTheme, theme);
            add("Show FPS Counter", showFpsCounter, toggle);
            add("Select Last ROM", selectLastRom, selectLast);
            add("Save Location", Settings::savesFolder, saveLocation);
            syncIndex = settings.size();
            settings.push_back(MenuItem("Sync Saves with DSi"));
            values.push_back({ nullptr, 0 });
            manualIndex = settings.size();
            settings.push_back(MenuItem("Manual"));
            values.push_back({ nullptr, 0 });
            aboutIndex = settings.size();
            settings.push_back(MenuItem("About Maelle"));
            values.push_back({ nullptr, 0 });
            break;
        }

        // Create the settings menu, keeping the selection in the list if rows were hidden
        int shown = tab;
        int &index = indices[shown];
        index = std::min<int>(index, settings.size() - 1);
        // The tabs a game can change have a switch between everyone's settings and the game's in the corner
        bool switchable = Settings::gameRunning() && shown != TAB_MAELLE;
        bool gameTab = switchable && forGame;
        int mode = forGame;
        uint32_t pressed = menu("Settings", settings, index, (shown == TAB_CONTROLS) ? "Clear" : "", "", "OK",
            gameTab ? "Use All Games" : "", switchable ? defaultKeys[INPUT_START] : 0, &tabs, &tab,
            switchable ? &modes : nullptr, &mode, true);
        int input = (shown == TAB_CONTROLS) ? inputRows[index] : -1;

        // Changes made for this game become its own values, after handling the input
        std::vector<std::string> before = Settings::snapshot();

        // Handle menu input
        if (mode != forGame || (switchable && (pressed & defaultKeys[INPUT_START]))) {
            // Switch between changing everyone's settings and the game's, which shows the other's values
            forGame = !forGame;
            Settings::editGame(forGame);
            continue;
        }
        else if ((pressed & defaultKeys[INPUT_Y]) && gameTab) {
            // Go back to everyone's value for the chosen setting
            if (values[index].first) {
                Settings::dropValue(values[index].first);
            }
            else if (input >= 0) {
                Settings::dropValue(&keyBinds[input]);
                if (isHotkey(input)) Settings::dropValue(&keyCombos[input - INPUT_MENU]);
            }
            continue;
        }
        else if (pressed & defaultKeys[INPUT_A]) {
            // Change the chosen setting to its next value, or let a tap pick from a list when there are more than two;
            // the menu leaves touch mode on only when a tap chose the item
            int *value = values[index].first;
            if (value == &Settings::savesFolder) {
                // Saves aren't moved, so warn each time that the ones in the other place won't be loaded
                const std::string folder = "the saves folder (sd:/wiiu/apps/maelle/saves)";
                if (message("Save Location", wrapText("Saves will be kept " + (*value ? "next to each ROM" :
                    "in " + folder) + ".\n\nExisting saves in " + (*value ? folder : "the ROMs' folders") +
                    " won't be loaded, and games without a save in the new place will start without one. Nothing is "
                    "moved or deleted: to keep your progress, move the save files yourself.\n\n"
                    "Do you want to change it?"), 1))
                    *value = !*value;
            }
            else if (value && touchMode && values[index].second > 2) {
                const std::vector<std::string> &choices = *choiceLists[index];
                std::vector<MenuItem> items;
                for (int i = 0; i < (int)choices.size(); i++)
                    items.push_back(MenuItem(choices[i], (i == *value % values[index].second) ? "\x86" : ""));
                int choice = *value % values[index].second;
                if (menu(settings[index].name, items, choice, "", "", "OK") & defaultKeys[INPUT_A])
                    *value = choice;
            }
            else if (value) {
                *value = (*value + 1) % values[index].second;
            }
            else if (input >= 0) {
                // Show a binding message and bind the pressed input, or two pressed together as a hotkey's combo
                uint32_t keys = message(std::string("Remap ") + inputNames[input], isHotkey(input) ?
                    "Press an input to add it as a binding,\nor two together to set them as a combo." :
                    "Press an input to add it as a binding.", 2);
                if (isHotkey(input) && (keys & (keys - 1)))
                    keyCombos[input - INPUT_MENU] = keys;
                else
                    keyBinds[input] |= keys;
            }
            else if (index == nicknameIndex) {
                // Edit the nickname with the system keyboard, following the Mii name if left empty or matching it
                std::u16string text = nickname.empty() ? miiName : utf8To16(nickname);
                if (editText(text, 10, cafeLanguage()))
                    nickname = (text.empty() || text == miiName) ? "" : utf16To8(text);
            }
            else if (index == dnsIndex) {
                // Edit the DNS server's address with the number pad, keeping the old one if the new one isn't valid
                // and going back to the default if left empty
                std::u16string text = utf8To16(Settings::wfcDns);
                if (editText(text, 15, cafeLanguage(), true)) {
                    std::string address = utf16To8(text);
                    unsigned int parts[4];
                    char end;
                    if (address.empty())
                        Settings::wfcDns = Settings::defaultWfcDns;
                    else if (sscanf(address.c_str(), "%u.%u.%u.%u%c", &parts[0], &parts[1], &parts[2], &parts[3],
                            &end) == 4 && parts[0] < 256 && parts[1] < 256 && parts[2] < 256 && parts[3] < 256)
                        Settings::wfcDns = std::to_string(parts[0]) + "." + std::to_string(parts[1]) + "." +
                            std::to_string(parts[2]) + "." + std::to_string(parts[3]);
                }
            }
            else if (index == syncIndex) {
                syncMenu();
            }
            else if (index == manualIndex) {
                manualMenu();
            }
            else if (index == aboutIndex) {
                aboutMenu();
            }

            // Update the palette when changing themes
            palette = &themeColors[menuTheme * 7];
        }
        else if (pressed & defaultKeys[INPUT_B]) {
            // Close the settings menu, with the game's values back in place if everyone's were shown
            Settings::editGame(true);
            changed = true;
            Settings::save();

            // Say which changes wait for the game to start again
            if (core) {
                std::string names;
                for (size_t i = 0; i < startSettings.size(); i++) {
                    if (*startSettings[i].first == startValues[i]) continue;
                    if (!names.empty()) names += ", ";
                    names += startSettings[i].second;
                }
                if (!names.empty())
                    message("Restart Needed", "These changes take effect the next time the game starts:\n" + names);
            }
            return;
        }
        else if ((pressed & defaultKeys[INPUT_X]) && input >= 0) {
            // Clear an input binding
            keyBinds[input] = 0;
            if (isHotkey(input)) keyCombos[input - INPUT_MENU] = 0;
        }
        Settings::keepChanges(before);
    }
}

void ConsoleUI::aboutMenu() {
    // List who made this and what it's based on, staying until backing out
    std::vector<MenuItem> items = {
        MenuItem("Maelle", true),
        MenuItem("Version", MAELLE_VERSION),
        MenuItem("Built", MAELLE_BUILT),
        MenuItem("Manual", manualVersion),
        MenuItem("Based on", "NooDS by Hydr8gon"),
        MenuItem("License", "GNU GPL v3 or later"),
        MenuItem("Memory Use"),
        MenuItem("Authors", true),
        MenuItem("michyprima", "Maelle"),
        MenuItem("Hydr8gon", "NooDS"),
        MenuItem("NooDS Contributors", true),
        MenuItem("Nadia Holmquist Pedersen"),
        MenuItem("Kaua Azevedo"),
        MenuItem("Adrian Siekierka"),
        MenuItem("Belle Aerni"),
        MenuItem("Gran PC"),
        MenuItem("Matteo Rizzo"),
        MenuItem("Built With", true),
        MenuItem("Wii U toolchain", "devkitPro and wut"),
        MenuItem("Audio", "SDL2"),
        MenuItem("Wi-Fi Network", "libslirp (BSD license)"),
        MenuItem("DSP", "Teakra (MIT license)"),
        MenuItem("AAC Audio", "FAAD2 (GPL)"),
        MenuItem("Game Boy", "MiGoomba (Goomba Color)"),
        MenuItem("References", true),
        MenuItem("GBATEK", "DS and GBA hardware"),
        MenuItem("melonDS Blog", "3D quirks"),
        MenuItem("melonDS", "Wi-Fi access point and DSP"),
        MenuItem("DraStic BIOS", "DS HLE BIOS"),
        MenuItem("Cult of GBA BIOS", "GBA HLE BIOS"),
        MenuItem("Links", true),
        MenuItem("Maelle", "github.com/michyprima/Maelle"),
        MenuItem("NooDS", "github.com/Hydr8gon/NooDS"),
        MenuItem("", true),
        MenuItem("Dedicato alla mia nipotina")
    };
    // Leave the gap and the dedication at the end without lines under them
    items[items.size() - 2].separator = items.back().separator = false;
    int index = 0;
    while (true) {
        uint32_t pressed = menu("About", items, index, "", "", "");
        if (pressed & defaultKeys[INPUT_B]) return;
        if ((pressed & defaultKeys[INPUT_A]) && items[index].name == "Memory Use") memoryMenu();
    }
}

void ConsoleUI::memoryMenu() {
    // Show where the memory went, from counts that are already kept, read once when the screen opens; the heap is the
    // one malloc grows up from the bottom of and ROMs kept in RAM fill from the top
    auto mb = [](size_t bytes) {
        char text[32];
        snprintf(text, sizeof(text), "%.1f MB", bytes / (1024.0 * 1024.0));
        return std::string(text);
    };
    RomHeapInfo heap = romHeapInfo();
    Gpu3DMemory gpu = gpu3DMemory();
    int frames = 0;
    size_t frameBytes = Gpu::pooledFrameBytes(frames);
    std::vector<MenuItem> items = {
        MenuItem("Heap", true),
        MenuItem("Size", mb(heap.heap)),
        MenuItem("Used by Maelle", mb(heap.mallocUsed) + " of " + mb(heap.mallocTaken) + " taken"),
        MenuItem("ROMs Kept in RAM", heap.romCount ? mb(heap.roms) + " (" + std::to_string(heap.romCount) + ")" : "None"),
        MenuItem("Room for a ROM", mb(heap.roomForRom)),
        MenuItem("GPU 3D", true),
        MenuItem("Render Targets", mb(gpu.targets) + (gpu.targetsMem1 ? " (" + mb(gpu.targetsMem1) + " in MEM1)" : "")),
        MenuItem("Multisample Targets", gpu.multisample ? mb(gpu.multisample) : "Not made yet"),
        MenuItem("Textures", mb(gpu.textures) + " (" + std::to_string(gpu.textureCount) + ")"),
        MenuItem("Texture Pool", gpu.poolLimit ? mb(gpu.pooled) + " of " + mb(gpu.poolLimit) : "Not sized yet"),
        MenuItem("Screens", true),
        MenuItem("Screen Targets", mb(screenTargetBytes())),
        MenuItem("Frames Kept for Reuse", mb(frameBytes) + " (" + std::to_string(frames) + ")"),
        MenuItem("Software 3D Buffers", !core ? "No game running" :
            core->gpu3DRenderer.softwareMemory() ? mb(core->gpu3DRenderer.softwareMemory()) : "Not used")
    };
    int index = 0;
    while (!(menu("Memory Use", items, index, "", "", "") & defaultKeys[INPUT_B]));
}

static const char *stateWarning = "Saving and "
    "loading states is dangerous and can lead to data loss.\nStates are also not guaranteed to "
    "be compatible across emulator versions.\nPlease rely on in-game saving to keep your progress, "
    "and back up .sav files\nbefore using this feature. Do you want to save the current state?";

static std::string stateError(StateResult result) {
    // Say why a state can't be loaded
    switch (result) {
    case STATE_FORMAT_FAIL:
        return "The state file doesn't have a valid format.";
    case STATE_VERSION_FAIL:
        return "The state file isn't compatible with this version of Maelle.";
    default:
        return "The state file doesn't exist or couldn't be opened.";
    }
}

void ConsoleUI::showNotice(const std::string &text, int milliseconds) {
    // Show text over the game for a while, or stop showing it if empty
    notice = text;
    noticeEnd = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
}

void ConsoleUI::showBusy(const std::string &text) {
    // Show centered text in place of a menu, which stays on screen while a state is saved or loaded
    startFrame(palette[0]);
    drawString(text, SCALE(640) - stringWidth(text) * SCALE(42) / 96, SCALE(340), SCALE(42), palette[1]);
    endFrame();
}

void ConsoleUI::loadState(const std::string &path) {
    // Load a listed state, or the quick one without a path, while the core is stopped
    if (core->saveStates.loadState(path))
        showNotice("State loaded", 2000);
#ifdef STATE_DEBUG
    debugWrite(core->debugSnapshot("right after loading a state"));
    debugAfterLoad.store(600);
#endif
}

void ConsoleUI::quickHotkey(bool restore) {
    // Save or load the quick state without confirming, unless there's none yet or it can't be loaded
    stopCore();
    showNotice("", 0);
    StateResult result = core->saveStates.checkState();
    if (restore) {
        if (result == STATE_SUCCESS)
            loadState();
        else
            message("Error", stateError(result));
    }
    else if (result != STATE_FILE_FAIL || message("Quick Save", stateWarning, 1)) {
        if (result == STATE_FILE_FAIL) showBusy("Saving state...");
        if (!saveQuick())
            message("Error", "The state couldn't be saved. The SD card might be full.");
    }
    startCore();
}

StateImage ConsoleUI::captureScreens() {
    // Make a picture of the last frame shown at the DS's size, with the DS's screens one above the other; the GPU is done
    // with it, since ending a UI frame waits for what was submitted, and the core's later frames are in other buffers
    int width = gbaMode ? 240 : 256, height = gbaMode ? 160 : 384;
    uint32_t *packed = gbaMode ? gbaPackedData : packedData;
    uint32_t *hiRes = gbaMode ? nullptr : hiResData;

    // The GPU can have written these frames, so drop any of them the CPU's cache has from before
    if (packed) DCFlushRange(packed, 256 * height * sizeof(uint32_t));
    int scale3D = core->gpu3DRenderer.getScale();
    if (hiRes && hiResTiled) {
        hiRes = Gpu::nativeImage(hiRes);
        scale3D = 1;
    }
    if (hiRes) DCFlushRange(hiRes, 256 * 192 * scale3D * scale3D * sizeof(uint32_t));

    auto pixel = [&](int x, int y) -> uint32_t {
        // Get a pixel with red in the low byte, converting packed ones like the screen shaders do
        if (!packed) return screenFrame[y * width + x];
        uint32_t value = packed[y * 256 + x];
        if (gbaMode) return Gpu::rgb5ToRgb8(value);
        int src = x + hiResShift;
        if (hiRes && (hiResScreens & (1 << (y / 192))) && (value & BIT(26)) && src >= 0 && src < 256) {
            uint32_t value2 = hiRes[((y % 192) * 256 * scale3D + src) * scale3D];
            if (value2 & 0xFC0000) value = Gpu::fadeColor(value2, hiResFade);
        }
        return Gpu::rgb6ToRgb8(value);
    };

    StateImage image;
    image.width = width;
    image.height = height;
    image.pixels.reserve(width * height * 3);
    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x++) {
            uint32_t color = pixel(x, y);
            for (int k = 0; k < 24; k += 8)
                image.pixels.push_back(color >> k);
        }
    }
    return image;
}

static std::string stateAge(const std::string &name) {
    // Say how long ago a listed state was saved, rounded down, or nothing if its date is in the future
    std::tm date = {};
    if (sscanf(name.c_str(), "%d-%d-%d %d-%d-%d", &date.tm_year, &date.tm_mon, &date.tm_mday, &date.tm_hour,
            &date.tm_min, &date.tm_sec) != 6) return "";
    date.tm_year -= 1900;
    date.tm_mon--;
    date.tm_isdst = -1;
    int64_t seconds = std::difftime(std::time(nullptr), std::mktime(&date));
    if (seconds < 0) return "";
    if (seconds < 60) return "Just now";

    // Months have 30 days here, so the last days of a year stay at 11
    int minutes = seconds / 60, hours = minutes / 60, days = hours / 24, count;
    const char *unit;
    if (minutes < 60) count = minutes, unit = "minute";
    else if (hours < 24) count = hours, unit = "hour";
    else if (days < 30) count = days, unit = "day";
    else if (days < 365) count = std::min(11, days / 30), unit = "month";
    else count = days / 365, unit = "year";
    return std::to_string(count) + " " + unit + (count == 1 ? " ago" : "s ago");
}

void ConsoleUI::readShot(MenuItem &item, const std::string &path) {
    // Fill in an item's tags and picture from a state's file
    StateImage image;
    StateInfo info;
    bool found = SaveStates::readImage(path, image, info);
    StateResult result = core->saveStates.checkState(path);
    if (result == STATE_SUCCESS || result == STATE_OTHER_MODE)
        item.tags.push_back(info.gbaMode ? "GBA" : info.dsiMode ? "DSi" : "DS");
    else
        item.tags.push_back("Incompatible");
    item.tags.push_back(RomTags::size(info.size));
    if (!found) return;
    std::vector<uint32_t> data(image.width * image.height);
    for (size_t i = 0; i < data.size(); i++)
        data[i] = 0xFF000000 | (image.pixels[i * 3 + 2] << 16) | (image.pixels[i * 3 + 1] << 8) | image.pixels[i * 3];
    item.shotTex = createTexture(data.data(), image.width, image.height);
    item.shotWidth = image.width;
    item.shotHeight = image.height;
}

uint32_t ConsoleUI::quickMessage(std::string title, std::string text) {
    // Ask for a confirmation with the quick state's picture, which ones from older versions don't have
    MenuItem item("");
    readShot(item, core->saveStates.quickPath());
    uint32_t result = message(title, text, 1, "OK", "Back", &item);
    releaseTexture(item.shotTex);
    return result;
}

bool ConsoleUI::saveQuick() {
    // Save the quick state with a picture
#ifdef STATE_DEBUG
    debugWrite(core->debugSnapshot("before saving a state"));
#endif
    StateImage image = captureScreens();
    if (!core->saveStates.saveState("", &image)) return false;
    showNotice("State saved", 2000);
    return true;
}

bool ConsoleUI::warnFirstState() {
    // Warn before saving a game's first state, quick ones included, returning whether to go on
    if (!core->saveStates.listStates().empty() || core->saveStates.checkState() != STATE_FILE_FAIL) return true;
    if (!message("Save State", stateWarning, 1)) return false;
    showBusy("Saving state...");
    return true;
}

bool ConsoleUI::saveListed(const std::string &replaced) {
    // Save a listed state with a picture, in place of another one if given, or show an error
#ifdef STATE_DEBUG
    debugWrite(core->debugSnapshot("before saving a state"));
#endif
    if (core->saveStates.saveListed(captureScreens(), replaced)) {
        showNotice("State saved", 2000);
        return true;
    }
    message("Error", "The state couldn't be saved. The SD card might be full.");
    return false;
}

void ConsoleUI::newStateHotkey() {
    // Save a new listed state without opening the list
    stopCore();
    showNotice("", 0);
    if (warnFirstState()) saveListed();
    startCore();
}

bool ConsoleUI::stateMenu() {
    // Show the game's states other than the quick one, returning whether one was saved or loaded
    int index = 0;
    while (true) {
        // List the states by their dates, reading the tags and pictures as they're shown
        std::vector<std::string> names = core->saveStates.listStates();
        std::vector<MenuItem> items;
        std::vector<std::string> labels; // What messages call them, over two lines
        for (const std::string &name : names) {
            // Show how long ago it was saved with the date under it, or only the date if the clock makes that unknown
            // The date's time has colons, which file names can't have
            std::string date = name.substr(0, 13) + ":" + name.substr(14, 2) + ":" + name.substr(17);
            std::string age = stateAge(name);
            items.push_back(MenuItem(age.empty() ? date : age));
            if (!age.empty()) items.back().tags.push_back(date);
            labels.push_back(age.empty() ? ("\n" + date) : (((age == "Just now") ? "just now" : age) + "\n(" + date + ")"));
            items.back().shot = true;
            items.back().load = [name](MenuItem &item) { readShot(item, core->saveStates.listedPath(name)); };
        }
        index = std::max(0, std::min<int>(index, items.size() - 1));

        // Handle input until the list changes
        bool listChanged = false, done = false, back = false;
        while (!listChanged && !done && !back) {
            uint32_t pressed = menu("Save States", items, index, items.empty() ? "" : "Delete", "New State",
                items.empty() ? "" : "Load", items.empty() ? "" : "Overwrite");
            if (!items.empty() && items[index].load && !(pressed & (defaultKeys[INPUT_B] | defaultKeys[INPUT_START]))) {
                // Read the chosen state's picture for the messages if the list didn't get to it yet
                std::function<void(MenuItem&)> load;
                load.swap(items[index].load);
                load(items[index]);
            }
            if (pressed & defaultKeys[INPUT_B]) {
                back = true;
            }
            else if (pressed & defaultKeys[INPUT_START]) {
                // Save a new state
                if (!warnFirstState()) continue;
                showBusy("Saving state...");
                done = saveListed();
            }
            else if (items.empty()) {
                continue;
            }
            else if (pressed & defaultKeys[INPUT_Y]) {
                // Replace the chosen state if confirmed
                if (!message("Overwrite State", "Do you want to overwrite the state from " + labels[index] +
                    " with the current state? This can't be undone!", 1, "OK", "Back", &items[index]))
                    continue;
                showBusy("Saving state...");
                done = saveListed(names[index]);
            }
            else if (pressed & defaultKeys[INPUT_X]) {
                // Delete the chosen state if confirmed
                if (!message("Delete State", "Do you want to delete the state from " + labels[index] +
                    "? This can't be undone!", 1, "OK", "Back", &items[index]))
                    continue;
                if (core->saveStates.deleteListed(names[index]))
                    listChanged = true;
                else
                    message("Error", "The state couldn't be deleted.");
            }
            else if (pressed & defaultKeys[INPUT_A]) {
                // Load the chosen state if it can be and it's confirmed, with a warning if it's from the other mode
                std::string path = core->saveStates.listedPath(names[index]);
                StateResult result = core->saveStates.checkState(path);
                if (result != STATE_SUCCESS && result != STATE_OTHER_MODE) {
                    message("Error", stateError(result));
                    continue;
                }
                std::string warning;
                if (result == STATE_OTHER_MODE)
                    warning = std::string("This state was saved in ") + (core->dsiMode ? "DS" : "DSi") + " mode, and the "
                        "game is running in " + (core->dsiMode ? "DSi" : "DS") + " mode.\nIt may not work properly.\n\n";
                if (!message("Load State", warning + "Do you want to load the state from " + labels[index] +
                    " and lose the current state? This can't be undone!", 1, "OK", "Back", &items[index]))
                    continue;
                showBusy("Loading state...");
                loadState(path);
                done = true;
            }
        }

        // Free the pictures before listing the states again or closing the menu
        for (MenuItem &item : items) releaseTexture(item.shotTex);
        if (!listChanged) return done;
    }
}

std::string ConsoleUI::wrapText(const std::string &text) {
    // Break text into lines that fit in a message, and leave out what doesn't fit under them
    const int width = 1100 * 48 / 38;
    std::string result, line, word;
    int lines = 1;
    for (size_t i = 0; i <= text.size(); i++) {
        if (i < text.size() && text[i] != ' ' && text[i] != '\n') {
            word += text[i];
            continue;
        }
        if (!line.empty() && stringWidth(line + " " + word) > width) {
            if (++lines > 13) return result + fitString(line + " " + word, width);
            result += line + "\n";
            line.clear();
        }
        line += (line.empty() ? "" : " ") + word;
        word.clear();
        if (i < text.size() && text[i] == '\n') {
            if (++lines > 13) return result + fitString(line, width);
            result += line + "\n";
            line.clear();
        }
    }
    return result + fitString(line, width);
}

void ConsoleUI::cheatMenu() {
    // Show the DS game's cheats, reading them again in case their file was changed since the game started
    if (ndsPath.empty()) {
        message("Cheats", "Cheats only work in DS games.");
        return;
    }
    ActionReplay &replay = core->actionReplay;
    replay.loadCheats();
    if (replay.cheats.empty()) cheatDatabaseMenu();

    int index = 0;
    while (!replay.cheats.empty()) {
        // List the cheats and whether they're on
        std::vector<MenuItem> items;
        for (const ARCheat &cheat : replay.cheats)
            items.push_back(MenuItem(fitString(cheat.name, 960 * 48 / 38), cheat.enabled ? "On" : "Off"));
        index = std::min<int>(index, items.size() - 1);
        uint32_t pressed = menu("Cheats", items, index, "Delete", "Add", "OK", "Info");
        ARCheat &cheat = replay.cheats[index];

        if (pressed & defaultKeys[INPUT_B]) {
            return;
        }
        else if (pressed & defaultKeys[INPUT_START]) {
            // Add cheats from the database
            cheatDatabaseMenu();
            continue;
        }
        else if (pressed & defaultKeys[INPUT_Y]) {
            // Show the cheat's whole name and its notes, which the database's start with a # for
            std::string text = cheat.name + "\n";
            for (const std::string &note : cheat.notes)
                text += "\n" + note.substr(std::min(note.find_first_not_of("# "), note.size()));
            message("Cheat Info", wrapText(text));
            continue;
        }
        else if (pressed & defaultKeys[INPUT_X]) {
            // Delete the cheat if confirmed
            if (!message("Delete Cheat", wrapText("Do you want to delete this cheat?\n\n" + cheat.name), 1))
                continue;
            replay.removeCheat(index);
        }
        else if (pressed & defaultKeys[INPUT_A]) {
            // Turn the cheat on or off, which can turn off others from its category
            if (cheat.enabled) cheat.enabled = false;
            else replay.enableCheat(index);
        }
        else {
            continue;
        }

        // Keep the change in the cheat file
        if (!replay.saveCheats())
            message("Error", "The cheats couldn't be saved. The SD card might be full.");
    }
}

void ConsoleUI::cheatDatabaseMenu() {
    // Read the game's cheats from the database
    showBusy("Reading cheats...");
    CheatDatabase database;
    switch (database.load(Settings::basePath + "/cheats/usrcheat.dat", ndsPath)) {
    case DATABASE_FILE_FAIL:
        message("Add Cheats", wrapText("There isn't a cheat database on the SD card. Put a usrcheat.dat in "
            "wiiu/apps/maelle/cheats to choose from its cheats here.\n\nCheats can also be written in a .cht file with the "
            "ROM's name in the same folder."));
        return;
    case DATABASE_FORMAT_FAIL:
        message("Error", "The usrcheat.dat file doesn't have a valid format.");
        return;
    case DATABASE_GAME_FAIL:
        message("Add Cheats", "The cheat database doesn't have any cheats for this game.");
        return;
    case DATABASE_OTHER_VERSION:
        if (!message("Add Cheats", wrapText("The cheat database doesn't have this exact version of the game, only:\n" +
            database.game + "\n\nIts cheats might not work, or crash the game. Do you want to see them anyway?"), 1))
            return;
        break;
    case DATABASE_SUCCESS:
        break;
    }

    // Cheats are added with their category's name before their own, since many only make sense with it
    ActionReplay &replay = core->actionReplay;
    auto fullName = [&](const DatabaseCheat &cheat) {
        return (cheat.category < 0) ? cheat.name : (database.categories[cheat.category].name + ": " + cheat.name);
    };
    auto find = [&](const DatabaseCheat &cheat) {
        std::string name = fullName(cheat);
        return std::find_if(replay.cheats.begin(), replay.cheats.end(),
            [&](const ARCheat &added) { return added.name == name && added.code == cheat.code; });
    };

    // Show the categories and the cheats outside them, or a category's cheats
    std::function<void(int)> show = [&](int category) {
        struct Entry { int category, cheat; }; // The one that isn't shown is -1
        std::vector<Entry> entries;
        std::vector<MenuItem> items;
        for (int i = 0, last = -1; i < (int)database.cheats.size(); i++) {
            const DatabaseCheat &cheat = database.cheats[i];
            if (cheat.category == category)
                entries.push_back({ -1, i });
            else if (category < 0 && cheat.category != last)
                entries.push_back({ cheat.category, -1 });
            else
                continue;
            last = cheat.category;
            items.push_back(MenuItem(fitString((entries.back().cheat < 0) ? database.categories[cheat.category].name :
                cheat.name, 960 * 48 / 38)));
        }

        int index = 0;
        while (true) {
            // Mark the cheats that are already added, and the categories to open
            for (size_t i = 0; i < entries.size(); i++)
                items[i].setting = (entries[i].cheat < 0) ? ">" :
                    (find(database.cheats[entries[i].cheat]) != replay.cheats.end()) ? "Added" : "";
            uint32_t pressed = menu((category < 0) ? "Add Cheats" : fitString(database.categories[category].name,
                1130 * 48 / 42), items, index, "", "", "OK", "Info");
            const Entry &entry = entries[index];

            if (pressed & defaultKeys[INPUT_B]) {
                return;
            }
            else if (pressed & defaultKeys[INPUT_Y]) {
                // Show the whole name and the note
                message("Cheat Info", wrapText((entry.cheat < 0) ? (database.categories[entry.category].name + "\n\n" +
                    database.categories[entry.category].note) : (database.cheats[entry.cheat].name + "\n\n" +
                    database.cheats[entry.cheat].note)));
            }
            else if ((pressed & defaultKeys[INPUT_A]) && entry.cheat < 0) {
                show(entry.category);
            }
            else if (pressed & defaultKeys[INPUT_A]) {
                // Remove the cheat if it's added already, or else add it, turned on
                const DatabaseCheat &chosen = database.cheats[entry.cheat];
                auto added = find(chosen);
                if (added != replay.cheats.end()) {
                    replay.removeCheat(added - replay.cheats.begin());
                }
                else {
                    ARCheat cheat;
                    cheat.name = fullName(chosen);
                    cheat.code = chosen.code;
                    if (!chosen.note.empty()) cheat.notes.push_back("# " + chosen.note);
                    replay.cheats.push_back(cheat);

                    // Mark the category's cheats if only one should be on, with any added before they were marked
                    if (category >= 0 && database.categories[category].single) {
                        for (const DatabaseCheat &other : database.cheats) {
                            if (other.category != category) continue;
                            auto marked = find(other);
                            if (marked != replay.cheats.end()) marked->setOnlyOne(database.categories[category].name);
                        }
                    }
                    replay.enableCheat(replay.cheats.size() - 1);
                }
                if (!replay.saveCheats())
                    message("Error", "The cheats couldn't be saved. The SD card might be full.");
            }
        }
    };
    show(-1);
}

void ConsoleUI::drawLidText(ScreenLayout *gamepad) {
    // Draw the text in the larger screen of each display, or the top one if they're the same size
    // The gamepad's layout is in its own pixels, which are scaled to the TV's like drawTexture expects
    static const std::string lines[] = { "Lid closed", "Hold HOME to open" };
    ScreenLayout *layouts[] = { &layout, gamepad };
    for (int i = 0; i < 2; i++) {
        if (!layouts[i]) continue;
        ScreenLayout &l = *layouts[i];
        float scale = !i ? 1 : (uiWidth * 9 / 16 < uiHeight) ? (uiHeight / 480.0f) : (uiWidth / 854.0f);
        bool bottom = (ScreenLayout::arrangement() != 3 && l.botWidth > l.topWidth);
        float x = (bottom ? l.botX : l.topX) * scale, y = (bottom ? l.botY : l.topY) * scale;
        float w = (bottom ? l.botWidth : l.topWidth) * scale, h = (bottom ? l.botHeight : l.topHeight) * scale;

        // Use a size halfway between the notices' and the largest that fits well in the screen
        float fit = std::min(h / 9, w * 0.8f * 48 / stringWidth(lines[1]));
        float size = (std::min<float>(SCALE(32), fit) + fit) / 2;
        drawDisplays = 1 << i;
        for (int j = 0; j < 2; j++)
            drawString(lines[j], x + (w - stringWidth(lines[j]) * size / 48) / 2, y + h / 2 + (j - 1) * size * 1.2f, size);
    }
    drawDisplays = 3;
}

void ConsoleUI::pauseMenu() {
    // Pause the emulator
    stopCore();

    // Define the pause menu list, with what each row does, leaving out states and cheats when the system firmware was
    // booted without a ROM, since they belong to a game
    std::vector<MenuItem> items;
    std::vector<int> actions;
    auto add = [&](const char *name, int action) {
        items.push_back(MenuItem(name));
        actions.push_back(action);
    };
    add("Resume", 0);
    add("Restart", 1);
    add("File Browser", 2);
    if (romLoaded()) {
        add("Quick Save", 3);
        add("Quick Load", 4);
        add("Save States", 5);
        add("Cheats", 6);
    }
#if defined(PROFILE_EMU) || defined(PROFILE_SAMPLER)
    add("3D Benchmark", 7);
#endif
#ifdef PROFILE_SAMPLER
    add("CPU Samples", 8);
#endif

    int index = 0;
    while (true) {
        // Create the pause menu
        uint32_t pressed = menu("Maelle", items, index, "Settings", "Exit");

        // Handle menu input
        if (pressed & defaultKeys[INPUT_A]) {
            // Handle the selected item
            switch (actions[index]) {
            case 0: // Resume
                // Return to the emulator
                startCore();
                return;

            case 1: // Restart
                // Restart and return to the emulator if confirmed
                if (!message("Restart", "Do you want to restart the game? Any unsaved progress will be lost.", 1))
                    break;
                if (createCore()) startCore();
                else fileBrowser();
                return;

            case 2: // File Browser
                // Open the file browser and close the pause menu, unless going back to it
                if (fileBrowser()) return;
                break;

            case 3: // Quick Save
                // Show a confirmation message, with extra information if a state file doesn't exist yet
                if (core->saveStates.checkState() == STATE_FILE_FAIL ? !message("Quick Save", stateWarning, 1) :
                    !quickMessage("Quick Save", "Do you want to overwrite the saved state with the current state? "
                    "This can't be undone!"))
                    break;

                // Save the state and return to emulation if confirmed
                showBusy("Saving state...");
                if (!saveQuick())
                    message("Error", "The state couldn't be saved. The SD card might be full.");
                startCore();
                return;

            case 4: { // Quick Load
                // Show a confirmation message, or an error if something went wrong
                StateResult result = core->saveStates.checkState();
                if (result != STATE_SUCCESS) {
                    message("Error", stateError(result));
                    break;
                }
                if (!quickMessage("Quick Load", "Do you want to load the saved state and "
                    "lose the current state? This can't be undone!"))
                    break;

                // Load the state and return to emulation if confirmed
                showBusy("Loading state...");
                loadState();
                startCore();
                return;
            }

            case 5: // Save States
                // Open the list of states, and return to emulation if one was saved or loaded
                if (!stateMenu()) break;
                startCore();
                return;

            case 6: // Cheats
                // Open the list of cheats, which take effect once the game goes on
                cheatMenu();
                break;

#if defined(PROFILE_EMU) || defined(PROFILE_SAMPLER)
            case 7: { // 3D Benchmark
                // Re-render the paused frame's 3D with one thread on core 1, which nothing else uses while paused
                // With the sampler, it records where rendering spends its time, shown under CPU Samples afterwards
                struct Bench { Core *core; double ms; uint64_t px[PX_COUNT]; } bench = { core, 0, {} };
                WorkerThread::Entry entry = [](int, void *argv) -> int {
                    Bench *b = (Bench*)argv;
                    int saved = Settings::threaded3D;
                    Settings::threaded3D = 0;
#ifdef PROFILE_EMU
                    uint64_t before[PX_COUNT];
                    memcpy(before, EmuProfile::pixelTicks[1], sizeof(before));
#endif
#ifdef PROFILE_SAMPLER
                    Sampler::start();
                    const int frames = 100;
#else
                    const int frames = 20;
#endif
                    OSTime start = OSGetSystemTime();
                    for (int n = 0; n < frames; n++)
                        for (int line = 0; line < 192; line++)
                            b->core->gpu3DRenderer.drawScanline(line);
                    b->ms = OSTicksToMicroseconds(OSGetSystemTime() - start) / (frames * 1000.0);
#ifdef PROFILE_SAMPLER
                    Sampler::stop();
#endif
#ifdef PROFILE_EMU
                    for (int i = 0; i < PX_COUNT; i++)
                        b->px[i] = (EmuProfile::pixelTicks[1][i] - before[i]) / (frames / 20);
#endif
                    Settings::threaded3D = saved;
                    return 0;
                };
                if (OSThread *thread = WorkerThread::createThread(entry, &bench, 0x10000, 16, OS_THREAD_ATTRIB_AFFINITY_CPU1))
                    OSJoinThread(thread, nullptr);

                // Show the time per frame, and how it splits into drawing phases
                char text[256];
#ifdef PROFILE_EMU
                double ms[PX_COUNT];
                for (int i = 0; i < PX_COUNT; i++)
                    ms[i] = bench.px[i] * 1000.0 / OSTimerClockSpeed / 20;
                snprintf(text, sizeof(text), "%.2f ms per frame with one thread\nclear %.2f, span setup %.2f, pixel depth %.2f\n"
                    "interp %.2f, texel %.2f, write %.2f", bench.ms, ms[PX_CLEAR], ms[PX_SPAN], ms[PX_DEPTH], ms[PX_INTERP],
                    ms[PX_TEXEL], ms[PX_WRITE]);
#else
                snprintf(text, sizeof(text), "%.2f ms per frame with one thread\nSee CPU Samples for where the time went",
                    bench.ms);
#endif
                message("3D Benchmark", text);
                break;
            }
#endif
#ifdef PROFILE_SAMPLER
            case Sampler::MENU_INDEX: { // CPU Samples
                // Show where the emulator's core spent its time since emulation last resumed
                // The details are on a second page, shown after the first is dismissed
                // Both pages are also added to a file, which is easier to read than the screen
                std::string pages[] = { Sampler::report(0), Sampler::report(1) };
                {
                    std::lock_guard<FileLock> fileGuard(fileLock());
                    if (FILE *file = fopen((Settings::basePath + "/samples.txt").c_str(), "a")) {
                        fprintf(file, "%s\n%s\n\n", pages[0].c_str(), pages[1].c_str());
                        fclose(file);
                    }
                    Sampler::saveBuckets((Settings::basePath + "/samplebuckets.txt").c_str());
                }
                if (message("CPU Samples", pages[0]))
                    message("CPU Samples: details", pages[1]);
                break;
            }
#endif
            }
        }
        else if (pressed & defaultKeys[INPUT_B]) {
            // Return to the emulator
            startCore();
            return;
        }
        else if (pressed & defaultKeys[INPUT_START]) {
            // Close the pause menu with the emulator stopped, which ends the main loop
            return;
        }
        else if (pressed & defaultKeys[INPUT_X]) {
            // Open the settings menu, going to the file browser if syncing saves closed the game
            settingsMenu();
            if (!core) {
                fileBrowser();
                return;
            }
        }
    }
}

int ConsoleUI::launchOptions(bool gba, bool rom, const std::string &forward, const MenuItem *item) {
    // Show what can be launched, returning the save size to run a ROM with, LAUNCH_FIRMWARE to boot the system
    // firmware without a cartridge, or -1 to go back without launching
    std::vector<MenuItem> items;
    if (rom) items.push_back(MenuItem("Run with Save Type..."));
    items.push_back(MenuItem("Boot System Firmware"));
    if (item) items.push_back(MenuItem("Create Forwarder"));
    int index = 0;
    while (true) {
        uint32_t pressed = menu("Launch Options", items, index);
        if (pressed & defaultKeys[INPUT_B])
            return -1;
        if (pressed & defaultKeys[INPUT_A]) {
            if (index == int(rom))
                return LAUNCH_FIRMWARE;
            if (index > int(rom)) {
                createForwarder(forward, *item);
                continue;
            }
            int saveSize = saveTypeMenu(gba);
            if (saveSize >= 0) return saveSize;
        }
    }
}

static std::string appPath() {
    // Get where Maelle was started from on the SD card from Aroma, if it's not a temporary file sent from a PC
    OSDynLoad_Module module;
    int (*getPath)(char*, uint32_t) = nullptr;
    char path[0x280] = {};
    std::string result;
    if (OSDynLoad_Acquire("homebrew_rpx_loader", &module) == OS_DYNLOAD_OK) {
        if (OSDynLoad_FindExport(module, OS_DYNLOAD_EXPORT_FUNC, "RL_GetPathOfRunningExecutable", (void**)&getPath) ==
                OS_DYNLOAD_OK && getPath(path, sizeof(path) - 1) == 0)
            result = path;
        OSDynLoad_Release(module);
    }
    std::string name = result.substr(result.rfind('/') + 1);
    return (name.empty() || name.rfind("temp", 0) == 0) ? "wiiu/apps/maelle.wuhb" : result;
}

void ConsoleUI::createForwarder(const std::string &path, const MenuItem &item) {
    // Make an app for the Wii U menu that starts Maelle with a ROM, named by the ROM's file with a suffix so it can't
    // replace another app; the menu ignores files starting with a dot or an underscore
    std::string stem = path.substr(path.rfind('/') + 1);
    stem = stem.substr(0, stem.rfind('.'));
    stem.erase(0, std::min(stem.find_first_not_of("._ "), stem.size()));
    std::string file = "/wiiu/apps/" + Wuhb::shorten(stem, 100) + " - Maelle.wuhb", target = basePath + file;
    struct stat info;
    bool exists;
    {
        std::lock_guard<FileLock> guard(fileLock());
        exists = !stat(target.c_str(), &info);
    }
    std::string question = exists ? "Replace the forwarder on the Wii U menu for this game?\n" :
        "Add this game to the Wii U menu?\n";
    if (!message("Create Forwarder", question + wrapText(item.name) +
            "\n\nIt stops working if the ROM or Maelle is moved or renamed.", 1))
        return;

    // Use an NDS ROM's icon and publisher, or Maelle's for the others, which have none
    std::vector<Wuhb::File> meta;
    std::string author = "Maelle";
    Wuhb::File icon = { "iconTex.tga.gz", std::vector<uint8_t>(icon_tga_gz, icon_tga_gz_end) };
    if (path.ends_with(".nds")) {
        std::lock_guard<FileLock> guard(fileLock());
        NdsIcon banner(path);
        if (!banner.getTitle().empty()) {
            std::string name;
            std::vector<std::string> tags;
            bannerTitle(banner.getTitle(), name, tags);
            if (!tags.empty()) author = tags[0];
            icon = { "iconTex.tga", Wuhb::iconTga(banner.getIcon()) };
        }
    }
    meta.push_back({ "meta.ini", Wuhb::metaIni(item.name, author) });
    meta.push_back(icon);
    std::string paths = appPath() + "\n" + path.substr(basePath.size() + 1) + "\n";
    std::vector<uint8_t> bundle = Wuhb::build({
        { "code", { { "root.rpx", std::vector<uint8_t>(forwarder_rpx, forwarder_rpx_end) } } },
        { "meta", meta },
        { "content", { { "forwarder.txt", std::vector<uint8_t>(paths.begin(), paths.end()) } } }
    });

    // Write it to another file first, so a forwarder being replaced is kept if that fails
    bool written = false;
    {
        std::lock_guard<FileLock> guard(fileLock());
        std::string temp = target + ".tmp";
        if (FILE *out = fopen(temp.c_str(), "wb")) {
            written = (fwrite(bundle.data(), 1, bundle.size(), out) == bundle.size());
            written = !fclose(out) && written;
            if (written && exists) remove(target.c_str());
            written = written && !rename(temp.c_str(), target.c_str());
            if (!written) remove(temp.c_str());
        }
    }
    if (written)
        message("Create Forwarder", "The game will be on the Wii U menu after closing Maelle.\n\n"
            "To remove it, delete this file:\n" + wrapText("sd:" + file));
    else
        message("Create Forwarder", "The forwarder couldn't be written. Make sure the SD card isn't full or locked.");
}

int ConsoleUI::saveTypeMenu(bool gba) {
    // Build a save type list for the ROM's system
    static const std::vector<std::pair<const char*, int>> gbaTypes = {
        { "None", 0x00000 }, { "EEPROM 0.5KB", 0x00200 }, { "EEPROM 8KB", 0x02000 },
        { "SRAM 32KB", 0x08000 }, { "FLASH 64KB", 0x10000 }, { "FLASH 128KB", 0x20000 }
    };
    static const std::vector<std::pair<const char*, int>> ndsTypes = {
        { "None", 0x000000 }, { "EEPROM 0.5KB", 0x000200 }, { "EEPROM 8KB", 0x002000 }, { "EEPROM 64KB", 0x010000 },
        { "EEPROM 128KB", 0x020000 }, { "FRAM 32KB", 0x008000 }, { "FLASH 256KB", 0x040000 },
        { "FLASH 512KB", 0x080000 }, { "FLASH 1024KB", 0x100000 }, { "FLASH 8192KB", 0x800000 }
    };
    const std::vector<std::pair<const char*, int>> &types = gba ? gbaTypes : ndsTypes;
    std::vector<MenuItem> items;
    for (size_t i = 0; i < types.size(); i++)
        items.push_back(MenuItem(types[i].first));

    int index = 0;
    while (true) {
        // Create the save type menu
        uint32_t pressed = menu("Save Type", items, index);

        // Handle menu input
        if (pressed & defaultKeys[INPUT_A]) {
            // Confirm the change because doing this accidentally could be bad, since it resizes the save file for good
            if (message("Changing Save Type", "Are you sure? This may result in data loss!", 1))
                return types[index].second;
        }
        else if (pressed & defaultKeys[INPUT_B]) {
            // Close the save type menu
            return -1;
        }
    }
}

#ifdef JIT_SELFTEST
void ConsoleUI::jitSelfTest() {
    // Run the interpreter and the JIT side by side with settings that keep them deterministic
    // Frames are skipped so most of the time goes to CPU emulation, which is what's being compared
    // The user's settings are restored afterwards, so they aren't saved with the test values
    // The test uses the current CPU timing; compiled code checks for events after every instruction while testing,
    // like the interpreter, since fast timing would otherwise let it check less often
    // Nothing can press buttons during the test, so it has to boot the game directly or it would only wait in a menu
    int saved[] = { Settings::threaded2D, Settings::threaded3D, Settings::emulateAudio, Settings::frameskip, Settings::jit,
        Settings::hardware3D, Settings::directBoot, Settings::fpsLimiter, Settings::wifi, Settings::screenGhost };
    Jit::testing = true;
    Settings::threaded2D = 0;
    Settings::threaded3D = 0;
    Settings::hardware3D = 0;
    Settings::emulateAudio = 0;
    Settings::frameskip = 5;
    Settings::directBoot = 1;
    Settings::fpsLimiter = 0;
    Settings::wifi = 0;
    Settings::screenGhost = 0; // Ghosting blends with the last frame either core output, so the screens would differ
    Rtc::fixedTime = std::time(nullptr); // Both cores must read the same clock
    Core *cores[2] = {};
    try {
        Settings::jit = 0;
        cores[0] = new Core(ndsPath);
        Settings::jit = 1;
        cores[1] = new Core(ndsPath);
    }
    catch (CoreError e) {
        delete cores[0];
        cores[0] = cores[1] = nullptr;
    }
    auto restore = [&]() {
        Settings::threaded2D = saved[0];
        Settings::threaded3D = saved[1];
        Settings::emulateAudio = saved[2];
        Settings::frameskip = saved[3];
        Settings::jit = saved[4];
        Settings::hardware3D = saved[5];
        Settings::directBoot = saved[6];
        Settings::fpsLimiter = saved[7];
        Settings::wifi = saved[8];
        Settings::screenGhost = saved[9];
        Jit::testing = false;
        Rtc::fixedTime = 0;
    };
    if (!cores[1]) {
        restore();
        message("JIT Self-Test", "Couldn't load the game.");
        return;
    }
    Core &a = *cores[0], &b = *cores[1];
    std::string mode;

    // Note the start in the results file, so a test that never finished can be told apart from an old result
    std::string resultsPath = Settings::basePath + "/jittest.txt";
    {
        std::lock_guard<FileLock> fileGuard(fileLock());
        if (FILE *file = fopen(resultsPath.c_str(), "a")) {
            fprintf(file, "Started %s\n", ndsPath.c_str());
            fclose(file);
        }
    }

    // Compare CPU and scheduler state every time the cores stop, and the screens of every drawn frame
    cores[0]->gpu.frontendUpscale = cores[1]->gpu.frontendUpscale = 0;
    static uint32_t frameA[256 * 192 * 2], frameB[256 * 192 * 2];
    const int targetFrames = 15000;
    std::string result;
    double timeA = 0, timeB = 0;
    long steps = 0;
    std::atomic<long> frames(0);
    std::atomic<bool> stop(false), done(false);

    // Run the comparison on its own thread, which has to be on core 1 on Wii U to use generated code
    std::function<void()> work = [&]() {
        while (result == "" && !stop.load()) {
            auto t0 = std::chrono::steady_clock::now();
            a.runCore();
            auto t1 = std::chrono::steady_clock::now();
            b.runCore();
            auto t2 = std::chrono::steady_clock::now();
            timeA += std::chrono::duration<double>(t1 - t0).count();
            timeB += std::chrono::duration<double>(t2 - t1).count();
            steps++;

            bool readyA = a.gpu.getFrame(frameA, false);
            bool readyB = b.gpu.getFrame(frameB, false);
            if (readyA != readyB)
                result = "Frame timing differs";
            else if (readyA && memcmp(frameA, frameB, 256 * 192 * 2 * sizeof(uint32_t)))
                result = "Screens differ";
            else if (a.globalCycles != b.globalCycles)
                result = "Global cycles " + std::to_string(a.globalCycles) + " vs " + std::to_string(b.globalCycles);
            else if (a.events.size() != b.events.size())
                result = "Scheduler event count differs";
            if (readyA) frames += 6;
            for (size_t i = 0; result == "" && i < a.events.size(); i++)
                if (a.events[i].task != b.events[i].task || a.events[i].cycles != b.events[i].cycles)
                    result = "Scheduler event " + std::to_string(i) + " differs";
            for (int i = 0; result == "" && i < 2; i++) {
                std::string diff = a.interpreter[i].compare(b.interpreter[i]);
                if (diff != "") result = std::string(i ? "ARM7 " : "ARM9 ") + diff;
            }
            if (result != "") {
                char pcs[96];
                snprintf(pcs, sizeof(pcs), "\nARM9 PC %08X/%08X, ARM7 PC %08X/%08X", a.interpreter[0].getPC(),
                    b.interpreter[0].getPC(), a.interpreter[1].getPC(), b.interpreter[1].getPC());
                result = "MISMATCH after " + std::to_string(steps) + " stops, around frame " +
                    std::to_string(frames.load()) + ":\n" + result + pcs;
            }
            else if (frames.load() >= targetFrames) {
                result = "PASSED";
            }
        }
        if (result == "") result = "Stopped early";
        done.store(true);
    };
    WorkerThread::Entry entry = [](int, void *argv) -> int {
        (*(std::function<void()>*)argv)();
        return 0;
    };
    OSThread *testThread = WorkerThread::createThread(entry, &work, 0x100000,
        OSGetThreadPriority(OSGetCurrentThread()), OS_THREAD_ATTRIB_AFFINITY_CPU1);

    // Show progress twice a second, and stop if B is pressed
    while (!done.load()) {
        if (getInputPress() & defaultKeys[INPUT_B])
            stop.store(true);
        mode = std::string(!b.jit.enabled ? "JIT off" : (b.jit.isNative() ? "native code" : "portable executor")) +
            (Settings::fastTiming ? ", fast timing" : "");
        startFrame(palette[0]);
        drawString("JIT Self-Test (" + mode + ")", SCALE(72), SCALE(30), SCALE(42), palette[1]);
        drawString("Frame " + std::to_string(frames.load()) + " of " + std::to_string(targetFrames) +
            ", no differences so far", SCALE(90), SCALE(124), SCALE(38), palette[1]);
        drawString("Interpreter: " + std::to_string(int(timeA)) + " s, JIT: " + std::to_string(int(timeB)) + " s",
            SCALE(90), SCALE(162), SCALE(38), palette[1]);
        drawString("Press B to stop", SCALE(90), SCALE(238), SCALE(38), palette[1]);
        endFrame();
    }
    OSJoinThread(testThread, nullptr);
    mode = std::string(!b.jit.enabled ? "JIT off" : (b.jit.isNative() ? "native code" : "portable executor")) +
        (Settings::fastTiming ? ", fast timing" : "");

    // Show the result with the time each side took
    char times[128];
    snprintf(times, sizeof(times), "\n\nInterpreter: %.1f s\nJIT: %.1f s (%.0f%% of the interpreter's time)",
        timeA, timeB, timeA > 0 ? timeB * 100 / timeA : 0);
    {
        std::lock_guard<FileLock> fileGuard(fileLock());
        if (FILE *file = fopen(resultsPath.c_str(), "a")) {
            fprintf(file, "%s, %ld frames: %s%s\n\n", mode.c_str(), frames.load(), result.c_str(), times);
            fclose(file);
        }
    }
    delete cores[1];
    delete cores[0];
    restore();
    message("JIT Self-Test (" + mode + ")", result + times);
}
#endif

#ifdef ROM_TEST
void ConsoleUI::romTest() {
    // Run the ROM with the interpreter, then the JIT with each kind of CPU timing, with nothing else taking time
    // The ROM writes its results and times to one file, and what differs is found from that afterwards
    // The user's settings are restored afterwards, so they aren't saved with the test values
    int saved[] = { Settings::threaded2D, Settings::threaded3D, Settings::emulateAudio, Settings::frameskip, Settings::jit,
        Settings::hardware3D, Settings::fastTiming, Settings::directBoot, Settings::fpsLimiter };
    Settings::threaded2D = 0;
    Settings::threaded3D = 0;
    Settings::hardware3D = 0;
    Settings::emulateAudio = 0;
    Settings::frameskip = 5;
    Settings::directBoot = 1;
    Settings::fpsLimiter = 0;
    RomTest::path = Settings::basePath + "/romtest.txt";
    {
        std::lock_guard<FileLock> fileGuard(fileLock());
        remove(RomTest::path.c_str());
    }

    struct Run { const char *name; int jit, fast; } runs[] = { { "interpreter", 0, 0 }, { "jit fast", 1, 1 }, { "jit", 1, 0 } };
    std::string result;
    for (Run &run: runs) {
        Settings::jit = run.jit;
        Settings::fastTiming = run.fast;
        {
            std::lock_guard<FileLock> fileGuard(fileLock());
            if (FILE *file = fopen(RomTest::path.c_str(), "a")) {
                fprintf(file, "RUN %s\n", run.name);
                fclose(file);
            }
        }
        Core *core = nullptr;
        try {
            core = new Core(ndsPath);
        }
        catch (CoreError e) {
            result = "Couldn't load the ROM.";
            break;
        }
        RomTest::done = false;
        RomTest::progress = 0;
        std::atomic<bool> stop(false), finished(false);
        std::string mode = run.jit ? (core->jit.isNative() ? "native code" : "portable executor") : "interpreter";
        std::function<void()> work = [&]() {
            while (!RomTest::done && !stop.load())
                core->runCore();
            finished.store(true);
        };
        WorkerThread::Entry entry = [](int, void *argv) -> int {
            (*(std::function<void()>*)argv)();
            return 0;
        };
        OSThread *thread = WorkerThread::createThread(entry, &work, 0x100000,
            OSGetThreadPriority(OSGetCurrentThread()), OS_THREAD_ATTRIB_AFFINITY_CPU1);

        // Show progress, and stop if B is pressed or nothing moves for a long time, which would mean a hang
        auto moved = std::chrono::steady_clock::now();
        uint32_t last = 0;
        bool hung = false;
        while (!finished.load()) {
            if (getInputPress() & defaultKeys[INPUT_B])
                stop.store(true);
            if (RomTest::progress != last) {
                last = RomTest::progress;
                moved = std::chrono::steady_clock::now();
            }
            else if (std::chrono::steady_clock::now() - moved > std::chrono::seconds(60)) {
                hung = true;
                stop.store(true);
            }
            startFrame(palette[0]);
            drawString("ROM Test: " + std::string(run.name) + " (" + mode + ")", SCALE(72), SCALE(30), SCALE(42), palette[1]);
            drawString("Case " + std::to_string(last), SCALE(90), SCALE(124), SCALE(38), palette[1]);
            drawString("Press B to stop", SCALE(90), SCALE(238), SCALE(38), palette[1]);
            endFrame();
        }
        OSJoinThread(thread, nullptr);
        bool stopped = !RomTest::done;
        delete core;
        if (stopped) {
            result = hung ? (std::string("Stuck at case ") + std::to_string(last) + " in " + run.name) : "Stopped early";
            {
                std::lock_guard<FileLock> fileGuard(fileLock());
                if (FILE *file = fopen(RomTest::path.c_str(), "a")) {
                    fprintf(file, "STOPPED %s\n", result.c_str());
                    fclose(file);
                }
            }
            break;
        }
    }

    Settings::threaded2D = saved[0];
    Settings::threaded3D = saved[1];
    Settings::emulateAudio = saved[2];
    Settings::frameskip = saved[3];
    Settings::jit = saved[4];
    Settings::hardware3D = saved[5];
    Settings::fastTiming = saved[6];
    Settings::directBoot = saved[7];
    Settings::fpsLimiter = saved[8];

    // Compare what each run's cases left against the interpreter's, in the order they ran
    if (result == "") {
        std::vector<std::string> lines[3];
        char line[256];
        int run = -1, total = 0, differ[3] = {};
        {
            std::lock_guard<FileLock> fileGuard(fileLock());
            if (FILE *file = fopen(RomTest::path.c_str(), "r")) {
                while (fgets(line, sizeof(line), file)) {
                    if (!strncmp(line, "RUN ", 4)) run++;
                    else if (line[0] == 'C' && run >= 0 && run < 3) lines[run].push_back(line);
                }
                fclose(file);
            }
        }
        total = lines[0].size();
        for (int i = 1; i < 3; i++) {
            for (size_t j = 0; j < lines[0].size(); j++)
                if (j >= lines[i].size() || lines[i][j] != lines[0][j]) differ[i]++;
        }
        result = std::to_string(total) + " cases\nFast timing JIT: " + std::to_string(differ[1]) + " differ\nJIT: " +
            std::to_string(differ[2]) + " differ\n\nResults and times are in romtest.txt";
    }
    message("ROM Test", result);
}
#endif

static Language systemLanguage() {
    // Fall back to English for languages the DS doesn't have
    uint32_t value = cafeLanguage();
    return (value <= LG_SPANISH) ? Language(value) : LG_ENGLISH;
}

bool ConsoleUI::createCore() {
    // Load the game's own settings over everyone's, or go back to everyone's when booting without a game
    gameCode = gameSettingsCode(ndsPath, gbaPath);
    if (gameCode.empty())
        Settings::endGame();
    else
        Settings::startGame(Settings::basePath + "/configs/" + gameCode + ".ini");
    changed = true;

    // Remember the settings that only take effect now, to say when changing them waits for a restart
    startSettings = { { &Settings::dsiMode, "DSi Mode" }, { &Settings::directBoot, "Direct Boot" },
        { &Settings::jit, "JIT" }, { &Settings::romInRam, "Keep ROM in RAM" }, { &gameLanguage, "Game Language" },
        { &Settings::slot2Device, "Accessory" }, { &Settings::wifi, "Wi-Fi" },
        { &Settings::savesFolder, "Save Location" } };
    startValues.clear();
    for (auto &setting : startSettings)
        startValues.push_back(*setting.first);

    // Choose the language and nickname for games to see
    // If the Mii name can't be read, a firmware dump's own name is kept
    Spi::setLanguage(gameLanguage ? Language(gameLanguage - 1) : systemLanguage());
    Spi::setNickname(nickname.empty() ? getMiiName() : utf8To16(nickname));

    try {
        // Let a new core reuse ROMs that are already in memory, instead of reading them from file again
        if (core) {
            core->cartridgeNds.keepRom();
            core->cartridgeGba.keepRom();
            delete core;
        }
        core = nullptr;
        dropGpu3DTextures();
        if (!composeReady) throw ERROR_MEMORY;
        composed[0] = composed[1] = composedLast[0] = composedLast[1] = nullptr;
        Cartridge::dropKeptRoms(ndsPath, gbaPath);
        Cartridge::ramFallback.store(false);

        // Attempt to create the core
        if (Settings::romInRam == 1) {
            // Create the core on another thread when the whole ROM is loaded first, showing how far along it is
            std::atomic<bool> done(false);
            Cartridge::cancelLoad.store(false);
            Core *created = nullptr;
            CoreError error;
            bool failed = false;
            WorkerThread loader([&] {
                try {
                    created = new Core(ndsPath, gbaPath);
                }
                catch (CoreError e) {
                    error = e;
                    failed = true;
                }
                done.store(true);
            });
            while (!done.load()) {
                startFrame(palette[0]);
                drawString("Maelle", SCALE(72), SCALE(30), SCALE(42), palette[1]);
                drawRectangle(SCALE(30), SCALE(88), SCALE(1220), lineHeight, palette[1]);
                int percent = Cartridge::loadPercent.load();
                if (percent >= 0) {
                    // Show the title and percentage centered, with a full-width bar between them
                    std::string title = "Loading ROM";
                    std::string amount = std::to_string(std::min(percent, 100)) + "%";
                    drawString(title, SCALE(640) - stringWidth(title) * SCALE(42) / 96, SCALE(270), SCALE(42), palette[1]);
                    drawRectangle(SCALE(30), SCALE(340), SCALE(1220), SCALE(30), palette[2]);
                    drawRectangle(SCALE(30), SCALE(340), SCALE(1220 * std::min(percent, 100) / 100), SCALE(30), palette[4]);
                    drawString(amount, SCALE(640) - stringWidth(amount) * SCALE(38) / 96, SCALE(395), SCALE(38), palette[1]);
                    drawString("\x81 Cancel", SCALE(1218), SCALE(667), SCALE(34), palette[1], true);
                }
                endFrame();
                if (getInputPress() & defaultKeys[INPUT_B])
                    Cartridge::cancelLoad.store(true);
            }
            loader.join();
            if (failed) throw error;
            core = created;
        }
        else {
            core = new Core(ndsPath, gbaPath);
        }
        core->gpu.acceptsTiled3D = tiledReady;
        blankScreens = true;

        // Let the user know if the ROM is read from the SD card instead of RAM, which can stutter
        if (Cartridge::ramFallback.load())
            message("Keep ROM in RAM", "There isn't a free block of memory big enough to keep this ROM in RAM,\n"
                "so it will be read from the SD card instead, which can make the game stutter.\n"
                "Restarting Maelle before loading it should leave enough room.");
        return true;
    }
    catch (CoreError e) {
        // Inform the user of an error if loading wasn't successful
        std::string text;
        switch (e) {
        case ERROR_NDS_BIOS: // Missing NDS BIOS files
            text = "Make sure the path settings point to valid NDS BIOS files, or boot ROMs directly.\n"
                "You can modify path settings in the maelle.ini file.";
            message("Error Loading NDS BIOS", text);
            break;
        case ERROR_NDS_FIRM: // Non-bootable firmware file
            text = "Make sure the path settings point to a firmware file dumped from a pre-DSi console,"
                " or boot ROMs directly.\nYou can modify path settings in the maelle.ini file.";
            message("Error Loading NDS Firmware", text);
            break;
        case ERROR_DSI_BIOS: // Missing DSi BIOS files
            text = "Make sure the path settings point to valid DSi BIOS files, or turn off DSi mode.\n"
                "You can modify path settings in the maelle.ini file.";
            message("Error Loading DSi BIOS", text);
                break;
        case ERROR_DSI_FIRM: // Invalid DSi firmware file
            text = "Make sure the path settings point to a firmware file dumped from a DSi console,"
                " or turn off DSi mode.\nYou can modify path settings in the maelle.ini file.";
            message("Error Loading DSi Firmware", text);
            break;
        case ERROR_DSI_NAND: // Missing DSi NAND file
            text = "Make sure the path settings point to a valid DSi NAND file, or turn off DSi mode.\n"
                "You can modify path settings in the maelle.ini file.";
            message("Error Loading DSi NAND", text);
            break;
        case ERROR_ROM: // Unreadable ROM file
            text = "Make sure the ROM file is accessible and try again.";
            message("Error Loading ROM", text);
            break;
        case ERROR_MEMORY: // Not enough memory for the ROM
            text = "There isn't enough free memory to load this ROM.\nRestarting Maelle should free some up.";
            message("Error Loading ROM", text);
            break;
        case ERROR_CANCELLED: // Loading cancelled, which needs no message
            break;
        }

        // Throw out the incomplete core, going back to everyone's settings
        core = nullptr;
        Settings::endGame();
        return false;
    }
}

void ConsoleUI::startCore() {
    // Tell the threads to run if stopped
    if (running) return;

    // Lay the screens out and draw their frames before the game runs, since the frames are drawn on the CPU and take a
    // while; otherwise the game would already be playing sound while the menu is still shown
    updateLayout(gamepadLayout);
    holdFrames = !core->gbaMode && Settings::hardware3D && Gpu3DRenderer::hardware &&
        Settings::gpuAntiAlias == 1 && Settings::scale3D() > 1 && !Settings::frameskip;

    // Keep buttons pressed in a menu, like the one that closed it, from the game until they're released
    // Those held in the game since before it stopped stay held, like a direction during a quick save
    keysBlocked.store(getInputHeld() & ~(gameKeys | homeKey));
    if (Settings::syncToDisplay && Settings::fpsLimiter) core->spu.primeRing();
    startingUp.store(true);
    phaseActive = false;
    running = true;

    // Generated code only runs on core 1, and running threads can't be moved between cores, so create
    // the emulator thread there
    // The UI and helper threads stay off core 1, so the emulator has it to itself with or without the JIT
    // Only stay below the UI's priority if it's on the same core
    int priority = OSGetThreadPriority(OSGetCurrentThread());
    if (OSGetCoreId() == 1) priority = std::min(priority + 1, 31);
#ifdef PROFILE_SAMPLER
    WorkerThread::Entry entry = [](int argc, void *argv) -> int {
        Sampler::start();
        runCore();
        Sampler::stop();
        return 0;
    };
#elif defined(PROFILE_EMU) && defined(HEARTBEAT)
    WorkerThread::Entry entry = [](int, void *) -> int {
        FrameTrace::start();
        runCore();
        FrameTrace::stop();
        return 0;
    };
#else
    WorkerThread::Entry entry = [](int, void *) -> int { runCore(); return 0; };
#endif
    if ((emuThread = WorkerThread::createThread(entry, nullptr, 0x100000, priority, OS_THREAD_ATTRIB_AFFINITY_CPU1))) {
        saveThread = new WorkerThread(WorkerThread::CORE_2, checkSave);
        return;
    }

    // Start the threads
    coreThread = new std::thread(runCore);
    saveThread = new WorkerThread(WorkerThread::CORE_2, checkSave);
}

void ConsoleUI::closeCore() {
    // Stop and delete the core before the app exits, so its threads end, its save data is written and its files and
    // sockets are closed; the system can wait forever on what's left running otherwise
    stopCore();
    delete core;
    core = nullptr;
    Settings::endGame();
}

void ConsoleUI::stopNetwork() {
    // End the network thread of a stopped core, for exits where the rest of the core can't be deleted since threads
    // on cores 0 and 1 are suspended in the background
    if (core) core->wifi.stopNetwork();
    stopSync();
}

void ConsoleUI::stopCore() {
    // Don't keep rumbling while stopped
    setRumble(false);

    // Tell the threads to stop if running
    if (running) {
        std::lock_guard<std::mutex> guard(mutex);
        running = false;
        resizeReady.store(false);
        cond.notify_all();
    }
    else return;

    // Wait for the threads to stop
    if (emuThread) {
        OSJoinThread(emuThread, nullptr);
        emuThread = nullptr;
    }
    else
    {
        coreThread->join();
        delete coreThread;
    }
    saveThread->join();
    delete saveThread;

    // Write back the DSi's NAND and SD card writes that are still cached, since the app can be closed from the HOME menu
    // without the core being deleted
    core->sdMmc.flush();
}


void ConsoleUI::runCore() {
    // Run the emulator, waiting for the display after each frame when syncing to it
    // If the ARM9 Speed setting changed since the last time, apply it like a write to SCFG_CLK does
    static int arm9Speed = Settings::arm9Speed;
    if (arm9Speed != Settings::arm9Speed) {
        arm9Speed = Settings::arm9Speed;
        if (!core->gbaMode) {
            core->memory.updateDsiTiming();
            core->schedule(UPDATE_RUN, 0);
        }
    }
#ifdef FRAME_LOG
    FrameLog::emulatorStarted(core->cartridgeNds.getRomCode(), (Settings::arm9Speed ? BIT(0) : 0) |
        (core->memory.fastArm9() ? BIT(1) : 0));
#endif
    unsigned startupFrame = 0;
    bool previousQueued = false;
    uint32_t previousPoll = 0;
    bool resize = !core->gbaMode && core->gpu3DRenderer.getScale() != Settings::scale3D();
    while (running) {
        core->runCore();
        if (core->frameEnded.exchange(false)) {
            // A pause can happen mid-scanline. Finish the frame at the old scale, then
            // switch to the new layout while the UI and both 2D engines are idle.
            if (resize && core->gpu.readVCount() == 192) {
                std::unique_lock<std::mutex> lock(mutex);
                if (!running) break;
                resizeReady.store(true);
                if (holdFrames || frameRequested.load()) signalFrame();
                cond.wait(lock, [] { return !resizeReady.load(); });
                resize = false;
            }
            if (holdFrames || frameRequested.load()) signalFrame();
#ifdef STATE_DEBUG
            debugFrameEnd(core);
#endif
            EP_START(display);
            uint32_t finished = OSGetSystemTick();
            if (startupFrame <= 40) {
                startupFrame++;
                if (startupFrame > 40) startingUp.store(false);
            }
            waitForDisplay(startupFrame <= 40);
            // Two consecutive polls with a frame still queued can leave video a refresh behind.
            // Drain the backlog once while audio is priming, but only if emulation is keeping up.
            if ((startupFrame == 2 || startupFrame == 3) && Settings::syncToDisplay && Settings::fpsLimiter) {
                bool queued = core->gpu.frameReady() && !frameRequested.load();
                if (queued && previousQueued && core->spu.primingRing() && !core->spu.ringCatching() &&
                    uint32_t(finished - previousPoll) <= OSMicrosecondsToTicks(16680)) {
                    std::unique_lock<std::mutex> lock(displayMutex);
                    displayTicks = 0;
                    if (displayCond.wait_for(lock, std::chrono::milliseconds(24), [] { return displayTicks > 0; })) {
                        displayTicks--;
                        phaseActive = true;
                        uint32_t tick = lastRefresh;
                        lock.unlock();
                        waitForInputPhase(tick);
                    }
                }
                previousQueued = queued;
            }
#ifdef FRAME_LOG
            FrameLog::emulatorFrame(finished, core->gpu3D.polygonCountOut);
#endif
            previousPoll = OSGetSystemTick();
            earlyInput();
#ifdef FRAME_LOG
            FrameLog::inputCost(previousPoll);
#endif
            EP_ADD(EP_DISPLAY, display);
#if defined(PROFILE_EMU) && defined(HEARTBEAT)
            EmuProfile::recordFrame(core->gpu.frameNumber, core->spu.ringLevel(), core->spu.ringCatching());
#endif
        }
    }
}

void ConsoleUI::earlyInput() {
    // Give the game the keys as they are right before its frame, instead of after the UI draws, which games mostly
    // read just after; presses go in when they're new and releases whenever, like the UI does it
    uint32_t held = readInputEarly();
    uint32_t blocked = keysBlocked.load() & held;
    keysBlocked.store(blocked);
    held &= ~(blocked | homeKey);
    uint32_t pressed = held & ~gameKeys;
    gameKeys = held;
    uint32_t taken = keysTaken.load();
    pressed &= ~taken;
    held &= ~taken;
    for (int i = INPUT_A; i < INPUT_MENU; i++) {
#ifdef FRAME_LOG_WALK
        if (i == INPUT_UP) continue; // The core holds Up itself
#endif
        if (pressed & keyBinds[i])
            core->input.pressKey(i);
        else if (!(held & keyBinds[i]))
            core->input.releaseKey(i);
    }
#ifdef FRAME_LOG
    uint16_t newKeys = 0;
    for (int i = INPUT_A; i <= INPUT_L; i++)
        if (pressed & keyBinds[i]) newKeys |= BIT(i);
    if (newKeys) {
        core->input.pressTick = OSGetSystemTick();
        core->input.pressFrame = core->gpu.frameNumber;
        core->input.pressKeys = newKeys;
        core->input.watchKeys = newKeys & 0x3FF;
        __sync_synchronize();
        core->input.pressCount = core->input.pressCount + 1;
    }
#endif
}

void ConsoleUI::displayTick() {
    // Let the emulator run another frame, saving up at most 2, so it doesn't run ahead after falling behind
    std::lock_guard<std::mutex> guard(displayMutex);
    lastRefresh = OSGetSystemTick();
    if (displayTicks < 2) displayTicks++;
    displayCond.notify_one();
}

void ConsoleUI::waitForDisplay(bool startup) {
    // Wait for the next display refresh when syncing to it and not fast-forwarding, giving up after a while in case
    // refreshes stop being reported
    if (!Settings::syncToDisplay || !Settings::fpsLimiter) return;
    std::unique_lock<std::mutex> lock(displayMutex);

    // Slow opening frames can bank refreshes that would overflow the video queue as the core speeds up.
    if (startup && displayTicks > 1) displayTicks = 1;

    // Don't wait if slow frames left the audio buffer low, so the emulator makes up the time instead of the buffer
    // staying low for the next scene change
    if (core->spu.ringLow()) {
        displayTicks = 0;
        return;
    }
    bool waited = !displayTicks;
    displayCond.wait_for(lock, std::chrono::milliseconds(100), [] { return displayTicks > 0; });
    if (!displayTicks) return;
    displayTicks--;
    if (waited) phaseActive = true;
    if (!phaseActive || displayTicks) return;
    uint32_t tick = lastRefresh;
    lock.unlock();

    waitForInputPhase(tick);
}

void ConsoleUI::checkSave() {
    while (running) {
        // Check save files every few seconds and update them if changed
        std::unique_lock<std::mutex> lock(mutex);
        cond.wait_for(lock, std::chrono::seconds(3), [&]{ return !running; });
        core->cartridgeNds.writeSave();
        core->cartridgeGba.writeSave();
        core->spi.writeWfcSettings();
    }
}
