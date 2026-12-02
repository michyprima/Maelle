// Checks reading cheat files and running Action Replay codes, following GBATEK and Nitro Hax's cheat engine
#include <unistd.h> // Before the core's headers, which replace ftruncate
#include <fstream>
#include <sstream>
#define main gameMain
#include "game.cpp"
#undef main
#include "hle/cheat_database.h"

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
static void word(std::string &data, uint32_t value) { for (int i = 0; i < 32; i += 8) data += char(value >> i); }
static void item(std::string &data, uint32_t flags, const std::string &name, const std::string &note) {
    word(data, flags);
    data += name + '\0' + note + '\0';
    while (data.size() & 3) data += '\0';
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

    // Other lines in a cheat are kept as notes, however long, and never run as code
    const std::string note = "# " + std::string(508, 'x') + " 02300000 00000001", noted = "[One]+\n" + note + "\nadd cafe\n02300000 0000270F\n\n";
    load(noted); OK(c->actionReplay.saveCheats()); load(noted);
    OK((c->actionReplay.cheats[0].notes == std::vector<std::string>{ note, "add cafe" })); OK(c->actionReplay.cheats[0].code.size() == 2);
    OK(c->actionReplay.saveCheats());
    { std::ifstream file(path); std::stringstream text; text << file.rdbuf(); OK(text.str() == noted); }

    // Text outside cheats is kept when saving, never run as code, and stays when the cheat before it is removed
    auto saved = [&]() {
        OK(c->actionReplay.saveCheats());
        std::ifstream file(path); std::stringstream text; text << file.rdbuf();
        return text.str();
    };
    const std::string top = "# Top\n\n# More\n\n", one = "[One]+\n02300000 0000270F\n\n", mid = "02300004 00000001\n\n\n# Mid\n\n";
    const std::string two = "[Two]-\n02300008 00000001\n\n", end = "# End\n\n", around = top + one + mid + two + end;
    load(around); OK(c->actionReplay.cheats.size() == 2 && c->actionReplay.cheats[0].code.size() == 2); OK(saved() == around);
    load(around); OK(saved() == around);
    c->actionReplay.removeCheat(1); OK(saved() == top + one + mid + end);
    c->actionReplay.removeCheat(0); OK(saved() == top + mid + end);
    load(top); OK(c->actionReplay.cheats.empty()); OK(saved() == top);
    load("\n\n" + one + "\n\n" + two); OK(saved() == one + two);

    // Turning on a cheat marked for only one from its category turns off the category's others, and nothing else, also
    // once the marks are saved and loaded, and marking one twice does nothing
    std::vector<ARCheat> &list = load("[A]+\n\n[B]-\n\n[C]+\n\n[D]+\n\n[E]-\n");
    list[0].setOnlyOne("Items "); list[1].setOnlyOne("Items "); list[1].setOnlyOne("Items"); list[2].setOnlyOne("Items 2");
    OK(list[1].notes.size() == 1);
    for (int i = 0; i < 2; i++) {
        auto on = [&](const char *names) {
            std::string result;
            for (ARCheat &cheat : list) if (cheat.enabled) result += cheat.name;
            return result == names;
        };
        c->actionReplay.enableCheat(1); OK(on(i ? "BCDE" : "BCD"));
        c->actionReplay.enableCheat(0); OK(on(i ? "ACDE" : "ACD"));
        c->actionReplay.enableCheat(4); OK(on("ACDE"));
        OK(c->actionReplay.saveCheats() && c->actionReplay.loadCheats() && list.size() == 5);
    }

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

    // The counter goes up once a frame, so every C5 code sees the same count and one that's skipped doesn't change it
    const std::string add = "D3000000 00000000\nD9000000 02300000\nD4000000 00000001\nD6000000 02300000\n";
    const std::string add2 = "D3000000 00000000\nD9000000 02300004\nD4000000 00000001\nD6000000 02300004\nD0000000 00000000\n";
    code("C5000000 00000003\n" + add, 8); OK(rd(0) == 2);
    code("C5000000 00050007\n" + add, 32); OK(rd(0) == 4);
    code("C5000000 00000001\n" + add + "D0000000 00000000\nC5000000 00000001\n" + add2, 8); OK(rd(0) == 4 && rd(4) == 4);
    code("52300008 00000001\nC5000000 00000000\nD0000000 00000000\nC5000000 00000001\n" + add, 8); OK(rd(0) == 4);

    // Nitro Hax's machine code is skipped, also inside an unmet condition and cut short
    for (const char *start : { "", "52300020 00000001\n" }) {
        code(std::string(start) + "C2000001 0000000C\n02300000 00000001\nD0000000 00000002\nD0000000 00000000\n02300004 00000001\n");
        OK(rd(0) == 0 && rd(4) == 1);
    }
    code("C2000000 00000080\n02300000 00000001\n"); OK(rd(0) == 0);

    // Parameter copies, also skipped, with a parameter that looks like a D0, and cut short, and memory copies
    code("E2300000 00000005\n44332211 88776655\n02300010 00000001\n");
    OK(rd(0) == 0x44332211 && rd(4) == 0x55 && rd(0x10) == 1);
    code("52300000 00000001\nE2300000 00000005\nD0000000 00000000\n02300014 00000001\nD0000000 00000000\n02300010 00000001\n");
    OK(rd(0) == 0 && rd(0x14) == 0 && rd(0x10) == 1);
    code("E2300000 00000040\n44332211 88776655\n"); OK(rd(0) == 0x44332211 && rd(4) == 0x88776655 && rd(8) == 0);
    code("02300000 12345678\nD3000000 02300000\nF2300010 00000004\n"); OK(rd(0x10) == 0x12345678);

    // The data register's operations, with shifts by their low byte
    const struct { const char *line; uint32_t result; } ops[] = {
        { "D4000000 00000010", 0x80000015 }, { "D4000001 00000012", 0x80000017 }, { "D4000002 80000004", 0x80000004 },
        { "D4000003 80000001", 0x00000004 }, { "D4000004 00000004", 0x00000050 }, { "D4000005 00000004", 0x08000000 },
        { "D4000006 00000004", 0x58000000 }, { "D4000006 00000020", 0x80000005 }, { "D4000007 00000004", 0xF8000000 },
        { "D4000007 00000040", 0xFFFFFFFF }, { "D4000008 00000003", 0x8000000F }, { "D4000004 00000020", 0 },
        { "D4000005 00000120", 0 }, { "D4000004 00000100", 0x80000005 }
    };
    for (auto &op : ops) {
        code("D5000000 80000005\n" + std::string(op.line) + "\nD6000000 02300000\n");
        OK(rd(0) == op.result);
    }

    // A cheat database with this ROM between two others, and a category, a cheat outside it, one without code and half a line
    char header[0x200];
    std::ifstream(rom, std::ios::binary).read(header, sizeof(header));
    uint32_t crc = ~0u;
    for (uint8_t byte : header) for (int i = 0; i < 8; i++) crc = (crc >> 1) ^ (((crc ^ (byte >> i)) & 1) ? 0xEDB88320 : 0);
    auto database = [&](const std::string &id, uint32_t sum) {
        std::string game = std::string("Game\0\0\0\0", 8);
        word(game, 0xF0000006);
        for (int i = 0; i < 8; i++) word(game, 0);
        item(game, 0x11000003, "Items", "Pick one");
        item(game, 5, "Star", "Press\nSelect"); word(game, 2); word(game, 0x02300000); word(game, 1);
        item(game, 3, "Text", ""); word(game, 0);
        item(game, 4, "Half", ""); word(game, 1); word(game, 0x02300000);
        item(game, 5, "Alone", ""); word(game, 2); word(game, 0x12300000); word(game, 2);
        item(game, 0x10000001, "Empty", "");
        std::string data = std::string("R4 CheatCode\0\1\0\0", 16) + std::string(0xF0, 0);
        uint32_t at = 0x100 + 4 * 16;
        data += "AAAA"; word(data, 0); word(data, at); word(data, 0);
        data += id; word(data, sum); word(data, at + 4); word(data, 0);
        data += "ZZZZ"; word(data, 0); word(data, at + 4 + game.size()); word(data, 0);
        return data + std::string(20, 0) + game + std::string(4, 0);
    };
    auto find = [&](const std::string &data, CheatDatabase &result) {
        std::ofstream("usrcheat.dat", std::ios::binary) << data;
        return result.load("usrcheat.dat", rom);
    };
    CheatDatabase db;
    const std::string id(&header[0xC], 4), good = database(id, crc);
    OK(find(good, db) == DATABASE_SUCCESS); OK(db.game == "Game"); OK(db.categories.size() == 2 && db.cheats.size() == 2);
    if (db.categories.size() == 2 && db.cheats.size() == 2) {
        OK(db.categories[0].name == "Items" && db.categories[0].note == "Pick one" && db.categories[0].single && !db.categories[1].single);
        OK(db.cheats[0].name == "Star" && db.cheats[0].note == "Press Select" && db.cheats[0].category == 0);
        OK((db.cheats[0].code == std::vector<uint32_t>{ 0x02300000, 1 }));
        OK(db.cheats[1].name == "Alone" && db.cheats[1].category == -1 && db.cheats[1].code[1] == 2);
    }
    OK(find(database(id, crc + 1), db) == DATABASE_OTHER_VERSION && db.cheats.size() == 2);
    OK(find(database("QQQQ", crc), db) == DATABASE_GAME_FAIL); OK(find("R4 CheatCode", db) == DATABASE_FORMAT_FAIL);
    OK(find(std::string(0x200, 'x'), db) == DATABASE_FORMAT_FAIL); OK(db.load("none.dat", rom) == DATABASE_FILE_FAIL);
    OK(db.load("usrcheat.dat", "none.nds") == DATABASE_GAME_FAIL);

    // One that's cut short or damaged anywhere never crashes
    for (size_t i = 0; i < good.size(); i++) {
        find(good.substr(0, i), db);
        std::string damaged = good;
        damaged[i] = 0xFF;
        find(damaged, db);
    }

    printf("%d of %d checks passed\n", checks - fails, checks);
    return fails != 0;
}
