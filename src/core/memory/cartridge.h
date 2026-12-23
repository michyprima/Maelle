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

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "../defines.h"
#include "../worker_thread.h"
#include "../file_lock.h"

class Core;

enum NdsCmdMode {
    CMD_NONE = 0,
    CMD_HEADER,
    CMD_CHIP,
    CMD_SECURE,
    CMD_DATA,
    CMD_NAND_ID,
    CMD_NAND_STATUS,
    CMD_NAND_READ,
    CMD_NAND_WRITE
};

class Cartridge {
public:
    // How much of a ROM being loaded into RAM is loaded, from 0 to 100, or -1 if none is being loaded
    static std::atomic<int> loadPercent;
    static std::atomic<bool> cancelLoad; // Set to stop waiting for a ROM to fully load, which cancels creating the core
    static std::atomic<bool> ramFallback; // Set when a ROM couldn't be kept in RAM and is read from file instead

    // Set the save size a ROM gets when it's next loaded, which resizes its save file for good; -1 for none
    static void setLaunchSave(std::string path, int size) { launchSavePath = path; launchSaveSize = size; }

    // Free ROMs kept from a previous core, unless they're the ones about to be loaded
    static void dropKeptRoms(std::string ndsPath, std::string gbaPath);

    Cartridge(Core *core): core(core) {}
    ~Cartridge();

    bool setRom(std::string romPath, int romFd = -1, int saveFd = -1, int stateFd = -1, int cheatFd = -1);
    void writeSave();
    void keepRom();

    void trimRom();
    void resizeSave(int newSize, bool dirty = true);

    int getRomSize() { return romSize; }
    std::string getRomPath() { return romPath; }
    std::string getSavePath() { return savePath; }
    int getSaveSize() { return saveSize; }

protected:
    Core *core;

    FILE *romFile = nullptr;
    uint8_t *rom = nullptr, *save = nullptr;
    int romSize = 0, saveSize = -1;
    bool saveDirty = false;
    size_t romBufSize = 0;
    std::mutex mutex;

    // Saves too big to rewrite whenever they change are written to their file in 2KB pages, tracked with one bit each
    // Without any, the whole file is written; a stale file differs from the save in other ways too, after loading a state
    static const uint32_t SAVE_PAGE = 0x800;
    std::vector<uint32_t> dirtyPages;
    bool saveRewrite = false, saveStale = false;

    std::vector<uint32_t> saveSizes;
    uint32_t romMask = 0;

    virtual bool loadRom();
    void loadRomSection(size_t offset, size_t size);
    void setRomLoaded() { romLoaded.store(true, std::memory_order_release); }
    bool takeKeptRom();
    bool startRomLoad(size_t usedSize);
    void readRomFile(FILE *file, uint8_t *data, size_t offset, size_t size, size_t *position = nullptr);
    void waitRomLoad();
    void ensureLoaded(size_t offset, size_t size);

private:
    std::string romPath, savePath;
    int romFd = -1, saveFd = -1;

    // A loaded ROM handed over by the last core, so restarting doesn't read it from file again
    // NDS and GBA ROMs each have a place, and what a ROM looks like once loaded only depends on the DSi mode
    struct KeptRom {
        std::string path;
        uint8_t *data = nullptr;
        int size = 0;
        bool dsiMode = false, dldiPatched = false;
        std::atomic<uint8_t> *blocks = nullptr; // Which blocks are loaded, if the padding after loadEnd isn't all there
        size_t loadEnd = 0;
    };

    static KeptRom keptRoms[2];
    static std::string launchSavePath;
    static int launchSaveSize;
    static void freeKeptRom(KeptRom &kept);

    // Large chunks of a ROM file kept in memory, so that small streamed reads don't each go to the file
    // Chunks are filled in blocks: a block that's needed is read right away, while another thread loads the rest of
    // its chunk and the chunk after it, a few blocks per read, so a read that misses the cache doesn't stall for long
    static const uint32_t CHUNK_SIZE = 0x40000;
    static const uint32_t BLOCK_SIZE = 0x4000;
    static const int CHUNK_COUNT = 8;
    static const int PREFETCH_BLOCKS = 2;

    struct RomChunk {
        uint8_t *alloc = nullptr;
        uint8_t *data = nullptr;
        uint32_t index = -1;
        uint32_t lastUse = 0;
        uint16_t valid = 0; // Blocks that are loaded
        uint16_t reading = 0; // Blocks being loaded
    };

    RomChunk chunks[CHUNK_COUNT];
    uint32_t chunkUses = 0;
    uint32_t prefetchWant[2] = { uint32_t(-1), uint32_t(-1) }; // The chunk last read from and the one after it
    int prefetchStart = 0; // The block after the last one read, where loading ahead in its chunk starts
    bool stopPrefetch = false;
    std::mutex chunkMutex;
    std::condition_variable chunkCond;
    WorkerThread *prefetchThread = nullptr;

    // One worker owns ROM file reads, prioritizing missing blocks requested by the emulator before preloading ahead
    // Reads of loaded blocks need no lock, and the file is closed once the entire ROM is loaded
    // The padding after a ROM's used part is only loaded if something reads it, so the worker then stays for that
    std::atomic<uint8_t> *romBlocks = nullptr; // For each block: 0 = not loaded, 1 = loading, 2 = loaded
    std::atomic<bool> romLoaded{false}, stopLoad{false}; // The ROM counts as loaded once it is up to loadEnd
    size_t loadEnd = 0; // Where loading ahead stops, at the start of a block or the end of the ROM
    size_t blocksLoaded = 0; // Only changed by the loading thread, once it's started
    static constexpr size_t LOAD_PIECE = 0x100000;
    static constexpr size_t STREAM_BLOCKS = PREFETCH_BLOCKS * 2;
    size_t loadWant = size_t(-1), loadWantEnd = 0;
    bool patchBlocks = false;
    size_t loadPosition = size_t(-1);
    std::mutex loadMutex;
    std::condition_variable loadCond, wantCond; // Signaled when blocks are loaded, and when the worker has work
    FILE *loadFile = nullptr;
    WorkerThread *loadThread = nullptr;
#ifdef ROM_LOAD_TEST
    uint64_t loadStart = 0;
#endif

    void writeSavePages();
    void loadRomBlocks(size_t first, size_t count);
    void runRomLoad();
    void runFullLoad();
    void stopRomLoad();
    void finishRomLoad();
    int findChunk(uint32_t index);
    int claimChunk(uint32_t index);
    void readBlocks(int slot, int first, int count, std::unique_lock<std::mutex> &lock);
    void runPrefetch();
};

class CartridgeNds: public Cartridge {
public:
    CartridgeNds(Core *core): Cartridge(core) {}
    void saveState(FILE *file);
    void loadState(FILE *file, uint32_t version);

    void directBoot();
    void powerReset();
    void readRom(uint32_t offset, uint8_t *data, uint32_t size);
    void bootDsiWare();
    void wordReady(bool cpu);
    void flushWord();
    bool burstReady() { return burstDone && (romCtrl[1] & BIT(23)); }
    bool wordNoted(uint32_t &time) { time = wordTime; return wordWaiting; } // The ARM9's next word, if only noted
    void resetCycles();

    uint32_t getChipId() { return chipId; }
    uint32_t getRomCode() { return romCode; }
    const uint8_t *getLogo() { return rom ? &rom[0xC0] : nullptr; } // The Nintendo logo in the header
    uint16_t readAuxSpiCnt(bool cpu) { return auxSpiCnt[cpu]; }
    uint8_t readAuxSpiData(bool cpu) { return auxSpiData[cpu]; }
    uint32_t readRomCtrl(bool cpu);
    uint32_t readRomDataIn(bool cpu);

    void writeRomDataIn(bool cpu, uint32_t mask, uint32_t value);
    void writeAuxSpiCnt(bool cpu, uint16_t mask, uint16_t value);
    void writeAuxSpiData(bool cpu, uint8_t value);
    void writeRomCtrl(bool cpu, uint32_t mask, uint32_t value);
    void writeRomCmdOutL(bool cpu, uint32_t mask, uint32_t value);
    void writeRomCmdOutH(bool cpu, uint32_t mask, uint32_t value);

private:
    uint32_t romCode = 0, chipId = 0x00001FC2, dsiBase = 0;
    bool dsiCart = false;
    bool romEncrypted = false;
    NdsCmdMode cmdMode = CMD_NONE;

    uint32_t encTable[0x412] = {};
    uint32_t encCode[3] = {};

    uint32_t romAddrReal[2] = {}, romAddrVirt[2] = {};
    uint16_t blockSize[2] = {}, readCount[2] = {};
    uint32_t wordCycles[2] = {};

    // The ARM9's next word, when it's only noted when it'll be ready instead of being scheduled
    bool wordWaiting = false;
    uint32_t wordTime = 0;

    // Words of the current burst for an ARM7 DMA; they only last until its transfer ends, so they aren't saved in states
    static const uint8_t BURST_WORDS = 16;
    uint8_t burstLeft = 0, burstDone = 0;
    void scheduleWord(bool cpu, uint32_t delay = 0);
    void checkWord();
    void growFlashSave(uint32_t address);
    void deselectAuxSpi(bool cpu);
    void settleFirstWrite(bool cpu);
    void replaySaveWrite(bool cpu, int count);
    uint8_t readSaveStatus();
    bool isWriteProtected(uint32_t address);
    bool encrypted[2] = {}, dsiKey[2] = {};

    uint8_t auxCommand[2] = {};
    uint32_t auxAddress[2] = {};
    uint32_t auxWriteCount[2] = {};

    uint16_t auxSpiCnt[2] = {};
    uint8_t auxSpiData[2] = {};
    bool writeEnable = false;
    bool halfKbGuess = false;
    bool evenSaveRead = false, oddSaveRead = false;
    uint8_t guessWrite[18] = {};
    uint8_t writeProtect = 0;
    uint32_t romCtrl[2] = {};
    uint64_t romCmdOut[2] = {};
    uint8_t staleTransfer = 0; // CPUs reading from the ROM since before a state loaded, see loadState

    // NAND cards keep saves on the ROM chip, in a part that has to be selected 128KB at a time
    // A window of 0 selects the ROM, and a write address of 0 means nothing is being written
    static const uint32_t NAND_END = 0x7A00000;
    uint32_t nandBase = 0, nandWritable = 0, nandWindow = 0, nandRead = 0, nandWrite = 0;
    uint32_t nandWritePos = 0, nandWriteLen = 0;
    uint8_t nandStatus = 0x20;
    uint8_t nandBuffer[0x800] = {};
    uint8_t nandId[0x30] = {};

    bool nandCommand(uint64_t command);
    void commitNand();
    void nextWord(bool cpu);
    void loadTransfer(bool cpu);

    virtual bool loadRom();
    void loadNdsCode(bool arm7);
    void loadDsiCode(bool arm7);

    uint64_t encrypt64(uint64_t value);
    uint64_t decrypt64(uint64_t value);
    void initKeycode(int level, bool dsi = false);
    void applyKeycode();
};

class CartridgeGba: public Cartridge {
public:
    // Set the GBA program that Game Boy ROMs (.gb, .gbc) run in, which is loaded ahead of them; none if not set
    static void setGbEmulator(const uint8_t *data, size_t size) { gbEmulator = data; gbEmulatorSize = size; }

    CartridgeGba(Core *core): Cartridge(core) {}
    void saveState(FILE *file);
    void loadState(FILE *file, uint32_t version);

    uint8_t *getRom(uint32_t address);
    bool isEeprom(uint32_t address);

    uint8_t eepromRead();
    void eepromWrite(uint8_t value);

    uint8_t sramRead(uint32_t address);
    void sramWrite(uint32_t address, uint8_t value);

private:
    uint8_t eepromCount = 0;
    uint16_t eepromCmd = 0;
    uint64_t eepromData = 0;
    bool eepromDone = false;

    uint8_t flashCmd = 0;
    bool bankSwap = false;
    bool flashErase = false;

    static const uint8_t *gbEmulator;
    static size_t gbEmulatorSize;
    bool gbRom = false; // A Game Boy ROM running in the GB emulator, which gets plain SRAM

    bool findString(std::string string);
    bool loadGbRom();
    void allocPages();
    virtual bool loadRom();
};

FORCE_INLINE uint8_t *CartridgeGba::getRom(uint32_t address) {
    return ((address &= romMask) < uint32_t(romSize)) ? &rom[address] : nullptr;
}

FORCE_INLINE bool CartridgeGba::isEeprom(uint32_t address) {
    return (saveSize == -1 || saveSize == 0x200 || saveSize == 0x2000) && (romSize <= 0x1000000 || address >= 0x0DFFFF00);
}
