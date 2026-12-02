// Checks save states' files on a running DS game: the quick state, the listed ones beside it, their pictures, replacing and
// deleting them, and that a game goes on the same from either kind of state
#include <unistd.h> // Before the core's headers, which replace ftruncate
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#define main gameMain
#include "game.cpp"
#undef main

static int fails = 0, checks = 0;
#define OK(x) do { checks++; if (!(x)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #x); } } while (0)
static Core *c;
static void run(int frames) { while (frames--) do c->runCore(); while (!c->frameEnded.exchange(false)); }
static bool exists(const std::string &path) { struct stat s; return !stat(path.c_str(), &s); }
static void put(const std::string &path, const std::string &data) { std::ofstream(path, std::ios::binary) << data; }
static std::string get(const std::string &path) {
    std::ifstream file(path, std::ios::binary);
    std::stringstream data;
    data << file.rdbuf();
    return data.str();
}
static uint64_t ramHash() {
    uint64_t hash = 1469598103934665603ull;
    for (uint32_t a = 0x2000000; a < 0x2400000; a += 4)
        hash = (hash ^ c->memory.read<uint32_t>(0, a, false)) * 1099511628211ull;
    return hash;
}

int main(int argc, char **argv) {
    std::string files = argv[1], rom = argv[2];
    Settings::load(".");
    Settings::ndsBios9Path = files + "/bios9.bin"; Settings::ndsBios7Path = files + "/bios7.bin"; Settings::ndsFirmPath = files + "/firmware.bin";
    Settings::jit = 0; Settings::dsiMode = 0; Settings::directBoot = 1; Settings::savesFolder = 1; Settings::statesFolder = 1;
    Settings::threaded2D = 0; Settings::threaded3D = 0; Settings::emulateAudio = 0; Settings::fast2D = 0; Settings::highRes3D = 0; Settings::hardware3D = 0; Settings::fpsLimiter = 0;
    Rtc::fixedTime = 1767225600;
    try { c = new Core(rom); } catch (CoreError e) { printf("core error %d\n", int(e)); return 2; }
    SaveStates &s = c->saveStates;
    std::string stem = rom.substr(rom.rfind('/') + 1);
    stem = stem.substr(0, stem.rfind('.'));
    const std::string quick = "./states/" + stem + ".noo", dir = "./states/" + stem;
    run(400);

    // The quick state, which is never listed
    OK(s.checkState() == STATE_FILE_FAIL); OK(s.listStates().empty()); OK(!exists(dir));
    OK(s.saveState()); OK(s.checkState() == STATE_SUCCESS); OK(exists(quick)); OK(s.listStates().empty());
    OK(s.quickPath() == quick);
    std::string quickData = get(quick);

    // Listed states, even from the same second, hold the quick one's data with a picture after it, newest first
    StateImage image, read;
    StateInfo info;
    image.width = 256; image.height = 384;
    image.pixels.resize(256 * 384 * 3);
    for (size_t i = 0; i < image.pixels.size(); i++) image.pixels[i] = i * 7;
    for (int i = 0; i < 3; i++) OK(s.saveListed(image));
    std::vector<std::string> list = s.listStates();
    OK(list.size() == 3);
    if (list.size() != 3) return 1;
    OK(list[0] > list[1] && list[1] > list[2]);
    std::string data = get(s.listedPath(list[2]));
    OK(data.size() == quickData.size() + image.pixels.size() + 8); OK(!data.compare(0, quickData.size(), quickData));
    OK(SaveStates::readImage(s.listedPath(list[0]), read, info));
    OK(read.width == 256 && read.height == 384 && read.pixels == image.pixels);
    OK(info.size == data.size() && !info.dsiMode && !info.gbaMode);
    OK(!SaveStates::readImage(quick, read, info) && info.size == quickData.size());

    // The game goes on the same from a listed state and the quick one, with a picture or without
    OK(s.loadState(s.listedPath(list[2]))); run(60);
    uint64_t hash = ramHash();
    run(60);
    OK(s.loadState()); run(60); OK(ramHash() == hash);
    run(100); OK(ramHash() != hash);
    OK(s.loadState(s.listedPath(list[2]))); run(60); OK(ramHash() == hash);
    OK(s.loadState(s.listedPath(list[2]))); OK(s.saveState("", &image));
    OK(get(quick).size() == quickData.size() + image.pixels.size() + 8); OK(s.checkState() == STATE_SUCCESS);
    OK(SaveStates::readImage(quick, read, info) && read.pixels == image.pixels);
    OK(s.loadState()); run(60); OK(ramHash() == hash);
    OK(s.saveState()); OK(!SaveStates::readImage(quick, read, info));
    quickData = get(quick);

    // Only files named by a date are listed
    const std::string others[] = { dir + "/x.noo", dir + "/2026-12-02 13-12-05 copy.noo", dir + "/2026-12-02 13-12-05.sav" };
    for (const std::string &other : others) put(other, "x");
    OK(s.listStates() == list);

    // A file that isn't a state, and one from DSi mode, which only listed states tell apart
    put(dir + "/2020-01-01 00-00-00.noo", "not a save state");
    OK(s.listStates().back() == "2020-01-01 00-00-00");
    OK(s.checkState(s.listedPath("2020-01-01 00-00-00")) == STATE_FORMAT_FAIL);
    OK(s.deleteListed("2020-01-01 00-00-00"));
    std::string dsi = quickData;
    dsi[8] = 1;
    put(dir + "/2021-01-01 00-00-00.noo", dsi);
    OK(s.checkState(s.listedPath("2021-01-01 00-00-00")) == STATE_OTHER_MODE);
    SaveStates::readImage(s.listedPath("2021-01-01 00-00-00"), read, info);
    OK(info.dsiMode && !info.gbaMode); OK(s.deleteListed("2021-01-01 00-00-00"));

    // Replacing a state moves it to the top, and keeps the old one if the new one can't be written
    OK(s.saveListed(image, list[2]));
    std::vector<std::string> replaced = s.listStates();
    OK(replaced.size() == 3 && !exists(s.listedPath(list[2])) && replaced[0] > list[0]);
    chmod(dir.c_str(), 0555);
    OK(!s.saveListed(image, replaced[0])); OK(s.listStates() == replaced);
    chmod(dir.c_str(), 0755);

    // The folder goes with the last state, unless something else is in it, and the quick state stays
    for (const std::string &name : replaced) OK(s.deleteListed(name));
    OK(s.listStates().empty() && exists(dir)); OK(!s.deleteListed(replaced[0]));
    for (const std::string &other : others) unlink(other.c_str());
    OK(s.saveListed(image)); OK(s.deleteListed(s.listStates().at(0)));
    OK(!exists(dir)); OK(get(quick) == quickData);

    // Folder names can't end with dots, only the extension is dropped, and nothing is listed without a game
    s.setPath("./states/Game Jr..noo", false); OK(s.listedPath("a") == "./states/Game Jr/a.noo");
    s.setPath("./sta.tes/Game v1.2.noo", false); OK(s.listedPath("a") == "./sta.tes/Game v1.2/a.noo");
    s.setPath("", false); OK(!s.saveListed(image)); OK(s.listStates().empty());

    printf("%d of %d checks passed\n", checks - fails, checks);
    return fails != 0;
}
