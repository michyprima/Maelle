// Checks loading ROMs into RAM with the padding after their used part left for when it's read: what's loaded, that every read
// gives what's in the file, and that a restart keeps what was loaded. It changes the ROM it's given, so that has to be a copy
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <queue>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#define private public
#define protected public
#define main gameMain
#include "game.cpp"
#undef main
#undef protected
#undef private
static int fails = 0, checks = 0;
static char tag[64] = "";
#define EQ(a, b) do { checks++; auto x_ = (a); auto y_ = (b); if ((uint64_t)x_ != (uint64_t)y_) { fails++; printf("FAIL line %d [%s]: %s = 0x%llX, want 0x%llX\n", __LINE__, tag, #a, (long long)x_, (long long)y_); } } while (0)
static Core *c;
static const char *path;
static std::vector<uint8_t> file;

static void start(bool keep) {
    // Start a core like the console's frontend, handing over the ROM from the last one or dropping it
    if (c && keep) c->cartridgeNds.keepRom();
    delete c; c = nullptr;
    Cartridge::dropKeptRoms(keep ? path : "", "");
    try { c = new Core(path); } catch (CoreError e) { printf("core error %d\n", int(e)); exit(2); }
}

static void put(size_t offset, uint32_t value) {
    // Change a word of the ROM and its file
    for (int i = 0; i < 4; i++) file[offset + i] = value >> (i * 8);
    FILE *f = fopen(path, "r+b"); fseek(f, offset, SEEK_SET); fwrite(&file[offset], 1, 4, f); fclose(f);
}

static size_t loaded(size_t from, size_t to) {
    // Count the loaded blocks in part of the ROM
    size_t count = 0;
    for (size_t i = from / 0x4000; i * 0x4000 < to; i++) count += c->cartridgeNds.romBlocks[i].load() == 2;
    return count;
}

static bool same(size_t offset, size_t size) {
    // Check a read against the file, with 0xFFs past its end
    std::vector<uint8_t> data(size), want(size, 0xFF);
    c->cartridgeNds.readRom(offset, data.data(), size);
    if (offset < file.size()) memcpy(want.data(), &file[offset], std::min(size, file.size() - offset));
    return data == want;
}

static void waitLoad() { while (!c->cartridgeNds.romLoaded.load()) std::this_thread::yield(); }

int main(int argc, char **argv) {
    std::string files = argv[1];
    path = argv[2];
    Settings::load(".");
    Settings::ndsBios9Path = files + "/bios9.bin"; Settings::ndsBios7Path = files + "/bios7.bin"; Settings::ndsFirmPath = files + "/firmware.bin";
    Settings::dsiBios9Path = files + "/bios9i.bin"; Settings::dsiBios7Path = files + "/bios7i.bin"; Settings::dsiFirmPath = files + "/firmwarei.bin";
    Settings::dsiNandPath = "nand.bin"; Settings::jit = 0; Settings::directBoot = 1; Settings::savesFolder = 1;
    Settings::threaded2D = 0; Settings::threaded3D = 0; Settings::emulateAudio = 0; Settings::hardware3D = 0; Settings::fpsLimiter = 0;
    FILE *f = fopen(path, "rb"); fseek(f, 0, SEEK_END); file.resize(ftell(f)); fseek(f, 0, SEEK_SET);
    fread(file.data(), 1, file.size(), f); fclose(f);

    // Mark the padding, so reading it wrong can't look right
    size_t used = std::max(U8TO32(file, 0x80), (file[0x12] & 2) ? U8TO32(file, 0x210) : 0);
    if (used + 0x400000 > file.size()) { printf("error: the ROM needs at least 4 MB of padding\n"); return 2; }
    for (size_t i = (used + 3) & ~3; i + 4 <= file.size(); i += 0x1FFC) for (int j = 0; j < 4; j++) file[i + j] = (i * 2654435761u) >> (j * 8);
    f = fopen(path, "wb"); fwrite(file.data(), 1, file.size(), f); fclose(f);

    std::mt19937 random(1);
    for (int dsi = 0; dsi < 2; dsi++) for (int mode = 1; mode <= 2; mode++) {
        Settings::dsiMode = dsi; Settings::romInRam = mode;
        snprintf(tag, sizeof tag, "dsi %d mode %d", dsi, mode);
        start(false);
        CartridgeNds *cart = &c->cartridgeNds;

        // While streaming, reads anywhere come out right before it's loaded
        if (mode == 2) for (int i = 0; i < 200; i++) EQ(same(random() % file.size(), 1 + random() % 0x5000), true);
        else EQ(cart->romLoaded.load(), true);
        waitLoad();
        size_t end = cart->loadEnd, header = U8TO32(file, dsi && (file[0x12] & 2) ? 0x210 : 0x80);
        EQ(end >= header + 0x88 && end < header + 0x102000, true);
        EQ(loaded(0, end), end / 0x4000);
        if (mode == 1) EQ(loaded(end, file.size()), 0);
        EQ(cart->loadPercent.load(), 100);
        EQ(memcmp(cart->rom, file.data(), end), 0);

        // A read across the end of what's loaded, one of the last bytes, and one past the end of the ROM
        EQ(same(end - 0x100, 0x200), true);
        EQ(same(file.size() - 3, 3), true);
        EQ(same(file.size() - 0x100, 0x200), true);
        EQ(same(file.size() + 0x100, 0x200), true);
        if (mode == 1) EQ(loaded(end, file.size()), 5); // 64KB at the start, and the last block

        // A restart keeps the blocks that were loaded, and still loads the others from the file
        uint8_t *rom = cart->rom;
        size_t count = loaded(0, file.size());
        start(true); cart = &c->cartridgeNds;
        EQ(cart->rom == rom, true);
        EQ(loaded(0, file.size()), count);
        EQ(cart->loadPercent.load(), -1);
        for (int i = 0; i < 300; i++) EQ(same(end + random() % (file.size() - end), 1 + random() % 0x9000), true);
        EQ(cart->loadPercent.load(), -1);
        EQ(same(0, file.size()), true);
        EQ(loaded(0, file.size()), (file.size() + 0x3FFF) / 0x4000);

        // Restarting again with everything loaded, and right away many times over
        for (int i = 0; i < 5; i++) { start(true); EQ(c->cartridgeNds.rom == rom, true); }
        EQ(same(0, file.size()), true);
    }

    // Stopping while it's still loading
    Settings::dsiMode = 0; Settings::romInRam = 2;
    for (int i = 0; i < 20; i++) start(i & 1);

    // Sizes in the header that can't be right load everything, or leave the rest for reads
    Settings::romInRam = 1;
    uint32_t real = U8TO32(file, 0x80);
    for (uint32_t size : { 0u, 0xFFFFFFFFu, uint32_t(file.size()), 0x200u }) {
        snprintf(tag, sizeof tag, "used size %X", size);
        put(0x80, size);
        start(false);
        EQ(c->cartridgeNds.loadEnd, size == 0x200 ? 0x100000 : file.size());
        EQ(c->cartridgeNds.loadFile == nullptr, size != 0x200);
        EQ(same(0, file.size()), true);
        start(true);
        EQ(same(0, file.size()), true);
    }
    put(0x80, real);

    // Homebrew is loaded whole
    strcpy(tag, "homebrew");
    put(0xC, 0x23232323);
    start(false);
    EQ(c->cartridgeNds.loadEnd, file.size());
    EQ(same(0, file.size()), true);
    delete c;
    printf("%d checks, %d failed\n", checks, fails);
    fflush(stdout);
    _exit(fails != 0);
}
