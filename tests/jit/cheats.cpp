// Checks reading cheat files and running Action Replay codes, following GBATEK and Nitro Hax's cheat engine
#include <unistd.h> // Before the core's headers, which replace ftruncate
#include <fstream>
#define main gameMain
#include "game.cpp"
#undef main

static int fails = 0, checks = 0;
#define OK(x) do { checks++; if (!(x)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #x); } } while (0)
static Core *c;
static std::string path;
static const uint32_t base = 0x2300000;
static uint32_t rd(uint32_t offset) { return c->memory.read<uint32_t>(1, base + offset); }
static void wr(uint32_t offset, uint32_t value) { c->memory.write<uint32_t>(1, base + offset, value); }
static std::vector<ARCheat> &load(const std::string &data) {
    std::ofstream(path, std::ios::binary) << data;
    OK(c->actionReplay.loadCheats());
    return c->actionReplay.cheats;
}
static void code(const std::string &lines, int frames = 1) {
    for (int i = 0; i < 0x100; i += 4) wr(i, 0);
    load("[Test]+\n" + lines + "\n");
    while (frames--) c->actionReplay.applyCheats();
}

int main(int argc, char **argv) {
    std::string files = argv[1], rom = argv[2];
    Settings::load(".");
    Settings::ndsBios9Path = files + "/bios9.bin"; Settings::ndsBios7Path = files + "/bios7.bin"; Settings::ndsFirmPath = files + "/firmware.bin";
    Settings::jit = 0; Settings::dsiMode = 0; Settings::directBoot = 1; Settings::savesFolder = 1; Settings::cheatsFolder = 1;
    Settings::threaded2D = 0; Settings::threaded3D = 0; Settings::emulateAudio = 0; Settings::fpsLimiter = 0;
    try { c = new Core(rom); } catch (CoreError e) { printf("core error %d\n", int(e)); return 2; }
    std::string stem = rom.substr(rom.rfind('/') + 1);
    path = "./cheats/" + stem.substr(0, stem.rfind('.')) + ".cht";

    // Files with either line ending, with or without empty lines between cheats, a byte order mark or a last line ending
    const std::string lf = "[One]+\n02300000 0000270F\n12300004 89ABCDEF\n\n[Two [x]]-\nD2000000 00000000\n";
    std::string crlf, tight = lf;
    for (char ch : lf) crlf += (ch == '\n') ? std::string("\r\n") : std::string(1, ch);
    tight.erase(tight.find("\n\n"), 1);
    for (const std::string &file : { lf, crlf, tight, "\xEF\xBB\xBF" + crlf, lf.substr(0, lf.size() - 1), "junk\n\n" + lf }) {
        std::vector<ARCheat> &list = load(file);
        OK(list.size() == 2);
        if (list.size() != 2) continue;
        OK(list[0].name == "One" && list[0].enabled);
        OK((list[0].code == std::vector<uint32_t>{ 0x2300000, 0x270F, 0x12300004, 0x89ABCDEF }));
        OK(list[1].name == "Two [x]" && !list[1].enabled);
        OK((list[1].code == std::vector<uint32_t>{ 0xD2000000, 0 }));
    }
    OK(load("").empty());
    OK(load("[").size() == 1);
    OK(load("[Empty]+").size() == 1 && c->actionReplay.cheats[0].enabled && c->actionReplay.cheats[0].name == "Empty");

    // Saving and loading again keeps everything
    load(crlf); OK(c->actionReplay.saveCheats()); OK(c->actionReplay.loadCheats());
    OK(c->actionReplay.cheats.size() == 2 && c->actionReplay.cheats[0].code.size() == 4 && !c->actionReplay.cheats[1].enabled);

    // Writes, and a disabled cheat
    code("02300000 12345678\n12300004 0000ABCD\n22300008 000000EF\n");
    OK(rd(0) == 0x12345678 && rd(4) == 0xABCD && rd(8) == 0xEF);
    wr(0, 0); load("[Off]-\n02300000 00000001\n"); c->actionReplay.applyCheats(); OK(rd(0) == 0);

    // Nested conditions; a skipped one isn't nested, so the first D0 ends the one outside it
    code("52300000 00000000\n52300000 00000001\n02300010 00000001\nD0000000 00000000\n02300014 00000001\nD0000000 00000000\n02300018 00000001\n");
    OK(rd(0x10) == 0 && rd(0x14) == 1 && rd(0x18) == 1);
    code("52300000 00000001\n52300000 00000000\n02300010 00000001\nD0000000 00000000\n02300014 00000001\nD0000000 00000000\n");
    OK(rd(0x10) == 0 && rd(0x14) == 1);

    // Loops run once more than their count, and a condition unmet in one pass doesn't skip the next ones
    for (const char *end : { "D1000000 00000000\n", "D2000000 00000000\n" }) {
        code("D5000000 00000007\nC0000000 00000003\nD6000000 02300000\n" + std::string(end));
        OK(rd(0) == 7 && rd(12) == 7 && rd(16) == 0);
        code("C0000000 00000002\nD9000000 02300020\nD4000000 00000001\nD6000000 02300020\nD3000000 00000000\n"
            "52300020 00000002\n02300024 00000001\nD0000000 00000000\n52300020 00000001\n02300028 00000001\n" + std::string(end));
        OK(rd(0x20) == 3 && rd(0x24) == 1 && rd(0x28) == 1);
    }

    // The counter keeps counting between frames, even when its code is skipped
    code("C5000000 00000003\nD3000000 00000000\nD9000000 02300000\nD4000000 00000001\nD6000000 02300000\n", 8);
    OK(rd(0) == 2);
    code("52300004 00000001\nC5000000 00000000\n02300000 00000001\n", 3); OK(rd(0) == 0);
    code("C5000000 0000000F\n02300000 00000001\n", 4); OK(rd(0) == 0); // 8 + 3 + 4 = 15
    c->actionReplay.applyCheats(); OK(rd(0) == 1);

    // Parameter copies, also skipped, with a parameter that looks like a D0, and cut short, and memory copies
    code("E2300000 00000005\n44332211 88776655\n02300010 00000001\n");
    OK(rd(0) == 0x44332211 && rd(4) == 0x55 && rd(0x10) == 1);
    code("52300000 00000001\nE2300000 00000005\nD0000000 00000000\n02300014 00000001\nD0000000 00000000\n02300010 00000001\n");
    OK(rd(0) == 0 && rd(0x14) == 0 && rd(0x10) == 1);
    code("E2300000 00000040\n44332211 88776655\n"); OK(rd(0) == 0x44332211 && rd(4) == 0x88776655 && rd(8) == 0);
    code("02300000 12345678\nD3000000 02300000\nF2300010 00000004\n"); OK(rd(0x10) == 0x12345678);

    printf("%d of %d checks passed\n", checks - fails, checks);
    return fails != 0;
}
