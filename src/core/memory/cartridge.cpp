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
#include <thread>
#include <new>

#include "../core.h"
#include "../file_lock.h"
#include "../heartbeat.h"
#include "rom_heap.h"

#include <malloc.h>
#ifdef ROM_LOAD_TEST
#include <coreinit/time.h>
#endif

std::atomic<int> Cartridge::loadPercent{-1};
std::atomic<bool> Cartridge::cancelLoad{false};
std::atomic<bool> Cartridge::ramFallback{false};
Cartridge::KeptRom Cartridge::keptRoms[2];
std::string Cartridge::launchSavePath;
int Cartridge::launchSaveSize = -1;
const uint8_t *CartridgeGba::gbEmulator = nullptr;
size_t CartridgeGba::gbEmulatorSize = 0;

static uint8_t *allocRom(size_t size) {
    // Reading from file into memory that's aligned for it is much faster on Wii U
#ifdef __WIIU__
    if (uint8_t *rom = allocTopRom(size)) return rom;
#endif
    return (uint8_t*)memalign(64, size);
}

static void freeRom(void *rom) {
    // Give memory back to where allocRom took it from
#ifdef __WIIU__
    if (freeTopRom(rom)) return;
#endif
    free(rom);
}

Cartridge::~Cartridge() {
    // Update the save file before exiting
    writeSave();

    // Stop loading the ROM into RAM
    if (loadThread && !romLoaded.load()) loadPercent.store(-1);
    stopRomLoad();
    if (loadFile) fclose(loadFile);
    delete[] romBlocks;

    // Stop loading ROM chunks ahead
    if (prefetchThread) {
        chunkMutex.lock();
        stopPrefetch = true;
        chunkMutex.unlock();
        chunkCond.notify_all();
        prefetchThread->join();
        delete prefetchThread;
    }

    // Free the ROM and save memory
    if (romFile) fclose(romFile);
    freeRom(rom);
    if (save) delete[] save;
    for (int i = 0; i < CHUNK_COUNT; i++)
        delete[] chunks[i].alloc;
}

bool Cartridge::setRom(std::string romPath, int romFd, int saveFd, int stateFd, int cheatFd) {
    // Derive file names with extensions based on instance ID
    std::string basePath = romPath.substr(0, romPath.rfind('.'));
    std::string savePath = basePath + (core->id ? (".sv" + std::to_string(core->id + 1)) : ".sav");
    std::string statePath = basePath + (core->id ? (".no" + std::to_string(core->id + 1)) : ".noo");
    std::string cheatPath = basePath + ".cht";

    // Relocate files to separate folders if enabled
    if (Settings::savesFolder)
        savePath = Settings::basePath + "/saves" + savePath.substr(savePath.find_last_of("/\\"));
    if (Settings::statesFolder)
        statePath = Settings::basePath + "/states" + statePath.substr(statePath.find_last_of("/\\"));
    if (Settings::cheatsFolder)
        cheatPath = Settings::basePath + "/cheats" + cheatPath.substr(cheatPath.find_last_of("/\\"));

    // Load files using paths or descriptors if provided
    bool gba = (this == &core->cartridgeGba);
    if (romFd == -1) this->romPath = romPath; else this->romFd = romFd;
    if (saveFd == -1) this->savePath = savePath; else this->saveFd = saveFd;
    (stateFd == -1) ? core->saveStates.setPath(statePath, gba) : core->saveStates.setFd(stateFd, gba);
    if (!gba) (cheatFd == -1) ? core->actionReplay.setPath(cheatPath) : core->actionReplay.setFd(cheatFd);
    if (!loadRom()) return false;

    // Apply a save size chosen for this launch, now that the ROM is loaded
    if (launchSaveSize >= 0 && romPath == launchSavePath && dirtyPages.empty())
        resizeSave(launchSaveSize);
    return true;
}

bool Cartridge::loadRom() {
    // Attempt to open a ROM file
    romFile = (romFd == -1) ? fopen(romPath.c_str(), "rb") : fdopen(dup(romFd), "rb");
    if (!romFile) return false;

    // Read without the standard library's buffering, which splits reads into small pieces that are each slow on
    // some systems; reads are already in large blocks that get cached
    setvbuf(romFile, nullptr, _IONBF, 0);
    fseek(romFile, 0, SEEK_END);
    romSize = ftell(romFile);
    fseek(romFile, 0, SEEK_SET);

    // Attempt to load the ROM's save into memory
    if (FILE *saveFile = (saveFd == -1) ? fopen(savePath.c_str(), "rb") : fdopen(dup(saveFd), "rb")) {
        fseek(saveFile, 0, SEEK_END);
        saveSize = ftell(saveFile);
        fseek(saveFile, 0, SEEK_SET);
        save = new uint8_t[saveSize];
        fread(save, sizeof(uint8_t), saveSize, saveFile);
        fclose(saveFile);
    }

    // Verify the save size; invalid sizes fall back to auto-detection
    for (size_t i = 0; i < saveSizes.size(); i++)
        if (uint32_t(saveSize) == saveSizes[i]) return true;
    saveSize = -1;
    return true;
}

void Cartridge::loadRomSection(size_t offset, size_t size) {
    // Make sure the ROM buffer can hold the section, keeping it between loads
    if (size > romBufSize) {
        freeRom(rom);
        rom = allocRom(size);
        romBufSize = rom ? size : 0;
        if (!rom) throw ERROR_MEMORY;
    }

    // Load the whole ROM directly, since caching it in chunks wouldn't help
    if (offset == 0 && size >= (size_t)romSize) {
        readRomFile(romFile, rom, 0, size);
        if (!core->dsiMode) core->dldi.patchRom(rom, offset, size);
        return;
    }

    // Start loading chunks ahead the first time a section is loaded
    if (!prefetchThread)
        prefetchThread = new WorkerThread(WorkerThread::CORE_2, &Cartridge::runPrefetch, this);

    // Copy the section from cached chunks, reading any missing blocks right away
    std::unique_lock<std::mutex> lock(chunkMutex);
    size_t pos = offset, end = offset + size;
    while (pos < end) {
        uint32_t index = pos / CHUNK_SIZE;
        int slot = findChunk(index);
        if (slot == -1 && (slot = claimChunk(index)) == -1) {
            // Fall back to reading the rest from the file if a chunk can't be allocated
            lock.unlock();
            readRomFile(romFile, &rom[pos - offset], pos, end - pos);
            if (!core->dsiMode) core->dldi.patchRom(&rom[pos - offset], pos, end - pos);
            return;
        }

        // Wait if the block is being loaded ahead, or read it along with the next few if not, looking up the chunk
        // again afterwards
        uint32_t start = pos - index * CHUNK_SIZE;
        int block = start / BLOCK_SIZE;
        if (!(chunks[slot].valid & BIT(block))) {
            HB_TIMER(hbMiss);
            if (chunks[slot].reading & BIT(block)) {
                chunkCond.wait(lock);
            }
            else {
                uint16_t missing = ~(chunks[slot].valid | chunks[slot].reading);
                int count = 1, blocks = CHUNK_SIZE / BLOCK_SIZE;
                while (count < PREFETCH_BLOCKS && block + count < blocks && (missing & BIT(block + count)))
                    count++;
                readBlocks(slot, block, count, lock);
            }
            HB_INC(HB_ROM_MISSES);
            HB_ADD_US(HB_ROM_WAIT_US, hbMiss);
            continue;
        }

        uint32_t count = std::min<size_t>(end - pos, (block + 1) * BLOCK_SIZE - start);
        memcpy(&rom[pos - offset], &chunks[slot].data[start], count);
        chunks[slot].lastUse = ++chunkUses;
        pos += count;
    }

    // Have the rest of the chunk after the last block read and the chunk after it loaded ahead
    uint32_t last = (end - 1) / CHUNK_SIZE;
    int next = (end - 1 - last * CHUNK_SIZE) / BLOCK_SIZE + 1;
    if (prefetchWant[0] != last || prefetchStart != next) {
        prefetchWant[0] = last;
        prefetchWant[1] = ((last + 1) * CHUNK_SIZE < (size_t)romSize) ? (last + 1) : -1;
        prefetchStart = next;
        lock.unlock();
        chunkCond.notify_all();
    }
}

void Cartridge::readRomFile(FILE *file, uint8_t *data, size_t offset, size_t size, size_t *position) {
    // Let other file access go first, since this is called block after block while a ROM loads, and taking the lock
    // right back each time would keep them waiting until it's all loaded
    while (fileLock().contended())
        std::this_thread::sleep_for(std::chrono::milliseconds(1));

    // Read data from the ROM file, with 0xFFs past the end
    std::lock_guard<FileLock> guard(fileLock());
    // The streaming worker owns its file and can continue sequential reads without seeking.
    if (!position || offset != *position)
        fseek(file, offset, SEEK_SET);
    size_t count = fread(data, sizeof(uint8_t), size, file);
    if (position) *position = count == size ? offset + count : size_t(-1);
    memset(&data[count], 0xFF, size - count);
}

int Cartridge::findChunk(uint32_t index) {
    // Find the slot holding a ROM chunk, or -1 if it isn't cached
    for (int i = 0; i < CHUNK_COUNT; i++)
        if (chunks[i].index == index) return i;
    return -1;
}

int Cartridge::claimChunk(uint32_t index) {
    // Give a ROM chunk the least recently used slot with no blocks being loaded, with no blocks loaded yet
    int slot = -1;
    for (int i = 0; i < CHUNK_COUNT; i++)
        if (!chunks[i].reading && (slot == -1 || chunks[i].lastUse < chunks[slot].lastUse)) slot = i;
    if (slot == -1) return -1;

    // Allocate chunk memory, with room for DLDI patches that run past the end
    // It's aligned to 64 bytes, which some systems need to read files straight into it
    RomChunk &chunk = chunks[slot];
    if (!chunk.alloc) {
        if (!(chunk.alloc = new (std::nothrow) uint8_t[CHUNK_SIZE + 0x100 + 0x3F]))
            return -1;
        chunk.data = (uint8_t*)(((uintptr_t)chunk.alloc + 0x3F) & ~0x3F);
    }
    chunk.index = index;
    chunk.valid = 0;
    chunk.lastUse = ++chunkUses;
    return slot;
}

void Cartridge::readBlocks(int slot, int first, int count, std::unique_lock<std::mutex> &lock) {
    // Load blocks of a chunk from file without holding the lock, so cached blocks can still be used
    RomChunk &chunk = chunks[slot];
    uint16_t mask = ((1 << count) - 1) << first;
    uint32_t start = first * BLOCK_SIZE;
    size_t offset = chunk.index * CHUNK_SIZE + start;
    bool prevValid = (first > 0 && (chunk.valid & BIT(first - 1)));
    chunk.reading |= mask;
    lock.unlock();
    readRomFile(romFile, &chunk.data[start], offset, count * BLOCK_SIZE);

    // Patch DLDI drivers, including any in the end of the block before that run into these
    if (!core->dsiMode) {
        uint32_t back = prevValid ? 0x100 : 0;
        core->dldi.patchRom(&chunk.data[start - back], offset - back, count * BLOCK_SIZE + back);
    }
    lock.lock();
    chunk.valid |= mask;
    chunk.reading &= ~mask;
    chunkCond.notify_all();
}

void Cartridge::runPrefetch() {
    // Load the rest of the chunk last read from and the one after it, a few blocks at a time
    std::unique_lock<std::mutex> lock(chunkMutex);
    while (!stopPrefetch) {
        bool loaded = false;
        for (int i = 0; i < 2; i++) {
            uint32_t index = prefetchWant[i];
            if (index == (uint32_t)-1) continue;
            int slot = findChunk(index);
            if (slot == -1 && (slot = claimChunk(index)) == -1) continue;

            // In the chunk last read from, only load the blocks after the last one read
            uint16_t missing = ~(chunks[slot].valid | chunks[slot].reading);
            if (i == 0) missing &= ~((1 << prefetchStart) - 1);
            if (!missing) continue;

            // Load the first run of missing blocks, then check again from the start in case what's wanted changed
            int first = __builtin_ctz(missing), count = 1, blocks = CHUNK_SIZE / BLOCK_SIZE;
            while (count < PREFETCH_BLOCKS && first + count < blocks && (missing & BIT(first + count)))
                count++;
            readBlocks(slot, first, count, lock);
            loaded = true;
            break;
        }
        if (!loaded) chunkCond.wait(lock);
    }
}

void Cartridge::stopRomLoad() {
    // Stop the loading thread, which can be waiting for something to read the ROM's padding
    if (!loadThread) return;
    {
        std::lock_guard<std::mutex> guard(loadMutex);
        stopLoad.store(true);
    }
    wantCond.notify_all();
    loadThread->join();
    delete loadThread;
    loadThread = nullptr;
}

bool Cartridge::startRomLoad(size_t usedSize) {
    // Allocate memory for the whole ROM, with room for DLDI patches that run past the end, and track its blocks
    size_t blocks = (romSize + BLOCK_SIZE - 1) / BLOCK_SIZE;
    freeRom(rom);
    rom = allocRom(romSize + 0x100);
    romBlocks = new (std::nothrow) std::atomic<uint8_t>[blocks];
    if (!rom || !romBlocks) {
        freeRom(rom);
        delete[] romBlocks;
        rom = nullptr;
        romBlocks = nullptr;
        return false;
    }
    romBufSize = romSize;
    for (size_t i = 0; i < blocks; i++)
        romBlocks[i].store(0);

    // Leave the padding after the used part to be loaded if it's read, with room for the signature Download Play games
    // have right after it; homebrew is loaded whole, since its DLDI drivers are patched as it's loaded
    patchBlocks = !core->dsiMode && core->dldi.isHomebrew();
    loadEnd = romSize;
    if (usedSize && usedSize < loadEnd && !core->dldi.isHomebrew())
        loadEnd = std::min(loadEnd, (usedSize + 0x1000 + LOAD_PIECE - 1) / LOAD_PIECE * LOAD_PIECE);

    // Hand the file over to loading, so the ROM is read from memory, and start loading it on another thread
    loadFile = romFile;
    romFile = nullptr;
    blocksLoaded = 0;
    loadPercent.store(0);
#ifdef ROM_LOAD_TEST
    loadStart = OSGetSystemTime();
#endif
    if (Settings::romInRam != 2) {
        loadThread = new WorkerThread(WorkerThread::CORE_2, &Cartridge::runFullLoad, this);
        return true;
    }

    // When streaming, the game starts right away, so load the start of the ROM, which has the header and secure area
    loadRomBlocks(0, std::min<size_t>(blocks, (0x8200 + BLOCK_SIZE - 1) / BLOCK_SIZE));
    loadThread = new WorkerThread(WorkerThread::CORE_2, &Cartridge::runRomLoad, this);
    return true;
}

void Cartridge::freeKeptRom(KeptRom &kept) {
    freeRom(kept.data);
    delete[] kept.blocks;
    kept.data = nullptr;
    kept.blocks = nullptr;
}

void Cartridge::dropKeptRoms(std::string ndsPath, std::string gbaPath) {
    // Free what won't be used, before anything new is loaded, so two ROMs are never in memory at once
    if (keptRoms[0].path != ndsPath || !Settings::romInRam) freeKeptRom(keptRoms[0]);
    if (keptRoms[1].path != gbaPath) freeKeptRom(keptRoms[1]);
}

void Cartridge::keepRom() {
    // Hand over a loaded ROM for the next core, with no loading progress left to show
    if (!rom || romFd != -1 || !romLoaded.load(std::memory_order_acquire)) return;
    KeptRom &kept = keptRoms[this == &core->cartridgeGba];
    freeKeptRom(kept);
    stopRomLoad();
    if (loadEnd < (size_t)romSize) {
        // Some of the padding may not be loaded, so hand over what is
        kept.blocks = romBlocks;
        kept.loadEnd = loadEnd;
        romBlocks = nullptr;
    }
    kept.path = romPath;
    kept.data = rom;
    kept.size = romSize;
    kept.dsiMode = core->dsiMode;
    kept.dldiPatched = core->dldi.isPatched();
    rom = nullptr;
    loadPercent.store(-1);
}

bool Cartridge::takeKeptRom() {
    // Use the ROM kept from the last core if it's this one, or free it to make room
    KeptRom &kept = keptRoms[this == &core->cartridgeGba];
    if (!kept.data) return false;
    if (romFd != -1 || kept.path != romPath || kept.size != romSize || kept.dsiMode != core->dsiMode) {
        freeKeptRom(kept);
        return false;
    }

    // Read from memory like a ROM that was just loaded into RAM, which needs the file no more
    freeRom(rom);
    rom = kept.data;
    romBufSize = romSize;
    kept.data = nullptr;
    if (kept.dldiPatched) core->dldi.setPatched();
    if (kept.blocks) {
        // Keep the file for the padding that isn't loaded yet
        romBlocks = kept.blocks;
        loadEnd = kept.loadEnd;
        kept.blocks = nullptr;
        loadFile = romFile;
        romFile = nullptr;
        setRomLoaded();
        loadThread = new WorkerThread(WorkerThread::CORE_2, &Cartridge::runRomLoad, this);
        return true;
    }
    {
        std::lock_guard<FileLock> guard(fileLock());
        fclose(romFile);
    }
    romFile = nullptr;
    setRomLoaded();
    return true;
}

void Cartridge::waitRomLoad() {
    // Wait for a ROM that's being loaded into RAM to be fully loaded, giving up if loading is cancelled
    // The loading thread is stopped when the cartridge is destroyed, as the core is thrown out
    SpinWait spin;
    while (romBlocks && !romLoaded.load(std::memory_order_acquire)) {
        if (cancelLoad.load()) throw ERROR_CANCELLED;
        spin.pause();
    }
}

void Cartridge::ensureLoaded(size_t offset, size_t size) {
    // Make sure part of a ROM that's being loaded into RAM is there, loading blocks that aren't from file
    // Once it's loaded, only the padding after its used part can be missing
    if (!romBlocks || (offset + size <= loadEnd && romLoaded.load(std::memory_order_acquire))) return;
    size_t end = std::min(offset + size, (size_t)romSize);
    for (size_t block = offset / BLOCK_SIZE; block * BLOCK_SIZE < end; block++) {
        if (romBlocks[block].load(std::memory_order_acquire) == 2) continue;
        HB_TIMER(hbMiss);
        HB_SET(HB_ROM_WAIT_BLOCK, block + 1);
        // Let the file's worker handle the miss too, sleeping until it publishes the completed block
        std::unique_lock<std::mutex> lock(loadMutex);
        loadWant = block;
        loadWantEnd = (end + BLOCK_SIZE - 1) / BLOCK_SIZE;
        wantCond.notify_all();
        loadCond.wait(lock, [&] { return romBlocks[block].load(std::memory_order_acquire) == 2; });
        loadWant = size_t(-1);
        HB_SET(HB_ROM_WAIT_BLOCK, 0);
        HB_INC(HB_ROM_MISSES);
        HB_ADD_US(HB_ROM_WAIT_US, hbMiss);
    }
}

void Cartridge::loadRomBlocks(size_t first, size_t count) {
    size_t start = first * BLOCK_SIZE;
    size_t size = std::min(count * BLOCK_SIZE, (size_t)romSize - start);
    if (!patchBlocks) {
        // Only unpublished blocks are claimed, so unpatched reads can go straight into the ROM.
        readRomFile(loadFile, &rom[start], start, size, &loadPosition);
    }
    else {
        // Patch privately so drivers crossing either boundary can't change already published blocks.
        alignas(64) uint8_t data[BLOCK_SIZE * STREAM_BLOCKS + 0x200];
        size_t back = first ? 0x100 : 0;
        readRomFile(loadFile, data, start - back, size + back + 0x100);
        core->dldi.patchRom(data, start - back, size + back);
        memcpy(&rom[start], &data[back], size);
    }
    for (size_t i = first; i < first + count; i++)
        romBlocks[i].store(2, std::memory_order_release);
    if (romLoaded.load(std::memory_order_relaxed)) return;
    size_t loadBlocks = (loadEnd + BLOCK_SIZE - 1) / BLOCK_SIZE;
    blocksLoaded += std::min(first + count, loadBlocks) - std::min(first, loadBlocks);
    loadPercent.store(blocksLoaded * 100 / loadBlocks);
}

void Cartridge::runRomLoad() {
    // Own all file reads after startup, loading urgent blocks before continuing the scan of the ROM's used part, and
    // then waiting for reads of the padding after it
    size_t blocks = (romSize + BLOCK_SIZE - 1) / BLOCK_SIZE;
    size_t loadBlocks = (loadEnd + BLOCK_SIZE - 1) / BLOCK_SIZE;
    for (size_t block = 0; !stopLoad.load();) {
        HB_SET(HB_ROM_LOAD_STAGE, 1);
        size_t first, count = 1;
        {
            std::unique_lock<std::mutex> lock(loadMutex);
            // Batch the requested range (e.g. the ARM9 binary), but keep background reads short so
            // a new request doesn't wait behind a large read. Homebrew patches need the small scratch buffer.
            bool urgent = loadWant < blocks && romBlocks[loadWant].load(std::memory_order_acquire) != 2;
            if (!urgent) {
                while (block < loadBlocks && romBlocks[block].load(std::memory_order_acquire) == 2) block++;
                if (block == loadBlocks) {
                    if (!romLoaded.load()) {
                        lock.unlock();
                        finishRomLoad();
                    }
                    else if (!stopLoad.load()) {
                        wantCond.wait(lock);
                    }
                    if (!loadFile) return;
                    continue;
                }
            }
            first = urgent ? loadWant : block;
            size_t limit = urgent && !patchBlocks ? LOAD_PIECE / BLOCK_SIZE : STREAM_BLOCKS;
            size_t end = std::min(first + limit, urgent ? loadWantEnd : loadBlocks);
            // Something that reads one part of the padding likely reads on, so load some more of it at once
            if (first >= loadBlocks) end = std::min(std::max(end, first + STREAM_BLOCKS), blocks);
            while (first + count < end && romBlocks[first + count].load(std::memory_order_acquire) == 0)
                count++;
            if (!urgent) block += count;
            for (size_t i = first; i < first + count; i++)
                romBlocks[i].store(1, std::memory_order_relaxed);
        }

        HB_SET(HB_ROM_LOAD_STAGE, 2);
        loadRomBlocks(first, count);
        // Pair notification with the waiter's mutex so a completed read can't lose its wakeup
        {
            std::lock_guard<std::mutex> guard(loadMutex);
            loadCond.notify_all();
        }
        HB_SET(HB_ROM_LOAD_BLOCK, block);
    }
}

void Cartridge::runFullLoad() {
    // Nothing reads the ROM until its used part is loaded, so read that straight into place, in pieces as large as
    // reading gets faster for while still being able to stop; patches, which are only for ROMs that are loaded whole,
    // can read and write a little past the end of the ROM
    const size_t romEnd = loadEnd, pieceSize = LOAD_PIECE, lookahead = 0x100;
    memset(&rom[romSize], 0xFF, lookahead);
    size_t scanned = 0;
    for (size_t pos = 0; pos < romEnd && !stopLoad.load(); pos += pieceSize) {
        HB_SET(HB_ROM_LOAD_STAGE, 2);
        size_t end = std::min(pos + pieceSize, romEnd);
        readRomFile(loadFile, &rom[pos], pos, end - pos, &loadPosition);

        // Patch what's been read, leaving the end for the next piece in case a driver continues there
        size_t patchEnd = (end == romEnd) ? end : end - lookahead;
        if (!core->dsiMode)
            core->dldi.patchRom(&rom[scanned], scanned, patchEnd - scanned);
        scanned = patchEnd;
        loadPercent.store(uint64_t(end) * 100 / romEnd);
        for (size_t i = pos / BLOCK_SIZE; i * BLOCK_SIZE < end; i++)
            romBlocks[i].store(2, std::memory_order_release);
        HB_SET(HB_ROM_LOAD_BLOCK, end / BLOCK_SIZE);
    }

    // Finish loading, and stay for reads of the padding if there is any
    runRomLoad();
}

void Cartridge::finishRomLoad() {
    // Every claimed read has completed on this worker, so no other thread can still be using the file, which is only
    // needed further if there's padding left to load
    HB_SET(HB_ROM_LOAD_STAGE, 5);
    if (loadEnd == (size_t)romSize) {
        std::lock_guard<FileLock> guard(fileLock());
        fclose(loadFile);
        loadFile = nullptr;
    }
    romLoaded.store(true, std::memory_order_release);
    HB_SET(HB_ROM_LOAD_STAGE, 6);
#ifdef ROM_LOAD_TEST
    // Log how long the load took
    uint64_t us = OSTicksToMicroseconds(OSGetSystemTime() - loadStart);
    std::lock_guard<FileLock> guard(fileLock());
    if (FILE *log = fopen((Settings::basePath + "/romload.txt").c_str(), "a")) {
        fprintf(log, "Keep ROM in RAM = %d: %.2f s for %u of %d bytes, %.2f MB/s\n", Settings::romInRam, us / 1000000.0,
            unsigned(loadEnd), romSize, loadEnd / 1048576.0 / (us / 1000000.0));
        fclose(log);
    }
#endif
}

void Cartridge::writeSavePages() {
    // Only take the save's lock to copy each piece, so a game saving meanwhile doesn't wait for the file
    mutex.lock();
    bool dirty = saveDirty;
    saveDirty = false;
    mutex.unlock();
    if (!dirty) return;

    const char *mode = saveRewrite ? "wb" : "r+b";
    FILE *saveFile;
    {
        std::lock_guard<FileLock> guard(fileLock());
        saveFile = (saveFd == -1) ? fopen(savePath.c_str(), mode) : fdopen(dup(saveFd), mode);
    }
    if (!saveFile) {
        mutex.lock();
        saveDirty = true;
        mutex.unlock();
        return;
    }

    // Write runs of changed pages, up to a size that doesn't keep other threads from their files for long
    static const uint32_t MAX_PAGES = 64;
    uint8_t *buffer = new uint8_t[MAX_PAGES * SAVE_PAGE];
    uint32_t pages = saveSize / SAVE_PAGE;
    uint32_t page = 0;
    while (true) {
        uint32_t count = 0;
        mutex.lock();
        while (page < pages && !(dirtyPages[page / 32] & BIT(page % 32))) page++;
        while (page + count < pages && count < MAX_PAGES && (dirtyPages[(page + count) / 32] & BIT((page + count) % 32))) {
            dirtyPages[(page + count) / 32] &= ~BIT((page + count) % 32);
            count++;
        }
        memcpy(buffer, &save[page * SAVE_PAGE], count * SAVE_PAGE);
        mutex.unlock();
        if (!count) break;

        std::lock_guard<FileLock> guard(fileLock());
        fseek(saveFile, page * SAVE_PAGE, SEEK_SET);
        fwrite(buffer, sizeof(uint8_t), count * SAVE_PAGE, saveFile);
        page += count;
    }
    delete[] buffer;

    std::lock_guard<FileLock> guard(fileLock());
    LOG_INFO("Writing save pages to disk\n");
    fclose(saveFile);
    saveRewrite = false;
}

void Cartridge::writeSave() {
    // Saves written in pages have their own way of updating the file
    if (!dirtyPages.empty()) {
        writeSavePages();
        return;
    }

    // Update the save file if the data changed
    mutex.lock();
    if (saveDirty) {
        std::lock_guard<FileLock> guard(fileLock());
        if (FILE *saveFile = (saveFd == -1) ? fopen(savePath.c_str(), "wb") : fdopen(dup(saveFd), "wb")) {
            // Overwrite and resize without closing the file descriptor
            if (saveFd != -1) {
                fseek(saveFile, 0, SEEK_SET);
                ftruncate(saveFd, saveSize);
            }

            LOG_INFO("Writing save file to disk\n");
            fwrite(save, sizeof(uint8_t), saveSize, saveFile);
            fclose(saveFile);
            saveDirty = false;
        }
    }
    mutex.unlock();
}

void Cartridge::trimRom() {
    // Load all of a ROM that's being loaded into RAM, with its padding
    ensureLoaded(0, romSize);

    // Starting from the end, reduce the ROM size until a non-filler word is found
    int newSize;
    for (newSize = romSize & ~3; newSize > 0; newSize -= 4) {
        if (U8TO32(rom, newSize - 4) != 0xFFFFFFFF)
            break;
    }

    if (newSize < romSize) {
        // Update the ROM in memory
        romSize = newSize;
        uint8_t *newRom = allocRom(newSize);
        memcpy(newRom, rom, newSize * sizeof(uint8_t));
        freeRom(rom);
        rom = newRom;
        romBufSize = newSize;

        // Update the ROM file
        FILE *romFile = (romFd == -1) ? fopen(romPath.c_str(), "wb") : fdopen(dup(romFd), "wb");
        if (romFile) {
            if (newSize > 0)
                fwrite(rom, sizeof(uint8_t), newSize, romFile);
            fclose(romFile);
        }
    }
}

void Cartridge::resizeSave(int newSize, bool dirty) {
    mutex.lock();
    uint8_t *newSave = new uint8_t[newSize];

    // Resize the save
    if (saveSize < newSize) { // New save is larger
        // Copy all of the old save and fill the rest with 0xFF
        if (saveSize < 0) saveSize = 0;
        memcpy(newSave, save, saveSize * sizeof(uint8_t));
        memset(&newSave[saveSize], 0xFF, (newSize - saveSize) * sizeof(uint8_t));
    }
    else { // New save is smaller
        // Copy as much of the old save as possible
        memcpy(newSave, save, newSize * sizeof(uint8_t));
    }

    // Swap the old save for the new one
    delete[] save;
    save = newSave;
    saveSize = newSize;
    if (dirty) saveDirty = true;
    mutex.unlock();
}

void CartridgeNds::saveState(FILE *file) {
    // Write state data to the file
    fwrite(&saveSize, sizeof(saveSize), 1, file);
    if (saveSize > 0) fwrite(save, 1, saveSize, file);
    fwrite(&cmdMode, sizeof(cmdMode), 1, file);
    fwrite(encTable, 4, sizeof(encTable) / 4, file);
    fwrite(encCode, 4, sizeof(encCode) / 4, file);
    fwrite(romAddrReal, 4, sizeof(romAddrReal) / 4, file);
    fwrite(romAddrVirt, 4, sizeof(romAddrVirt) / 4, file);
    fwrite(blockSize, 2, sizeof(blockSize) / 2, file);
    fwrite(readCount, 2, sizeof(readCount) / 2, file);
    fwrite(wordCycles, 4, sizeof(wordCycles) / 4, file);
    fwrite(encrypted, sizeof(bool), sizeof(encrypted) / sizeof(bool), file);
    fwrite(dsiKey, sizeof(bool), sizeof(dsiKey) / sizeof(bool), file);
    fwrite(auxCommand, 1, sizeof(auxCommand), file);
    fwrite(auxAddress, 4, sizeof(auxAddress) / 4, file);
    fwrite(auxWriteCount, 4, sizeof(auxWriteCount) / 4, file);
    fwrite(auxSpiCnt, 2, sizeof(auxSpiCnt) / 2, file);
    fwrite(auxSpiData, 1, sizeof(auxSpiData), file);
    fwrite(romCtrl, 4, sizeof(romCtrl) / 4, file);
    fwrite(romCmdOut, 8, sizeof(romCmdOut) / 8, file);
    fwrite(&nandWindow, sizeof(nandWindow), 1, file);
    fwrite(&nandRead, sizeof(nandRead), 1, file);
    fwrite(&nandWrite, sizeof(nandWrite), 1, file);
    fwrite(&nandWritePos, sizeof(nandWritePos), 1, file);
    fwrite(&nandWriteLen, sizeof(nandWriteLen), 1, file);
    fwrite(&nandStatus, sizeof(nandStatus), 1, file);
    fwrite(nandBuffer, 1, sizeof(nandBuffer), file);
    fwrite(&writeEnable, sizeof(writeEnable), 1, file);
    fwrite(&writeProtect, sizeof(writeProtect), 1, file);
    fwrite(&halfKbGuess, sizeof(halfKbGuess), 1, file);
    fwrite(&evenSaveRead, sizeof(evenSaveRead), 1, file);
    fwrite(&oddSaveRead, sizeof(oddSaveRead), 1, file);
    fwrite(guessWrite, 1, sizeof(guessWrite), file);
}

void CartridgeNds::loadState(FILE *file, uint32_t version) {
    // Read state data from the file
    // Make room for the state's save first, in case it's larger than the one loaded, or there wasn't one
    int size;
    fread(&size, sizeof(size), 1, file);
    if (size > 0 && size != saveSize) resizeSave(size, false);
    saveSize = size;
    if (saveSize > 0) fread(save, 1, saveSize, file);
    fread(&cmdMode, sizeof(cmdMode), 1, file);
    fread(encTable, 4, sizeof(encTable) / 4, file);
    fread(encCode, 4, sizeof(encCode) / 4, file);
    fread(romAddrReal, 4, sizeof(romAddrReal) / 4, file);
    fread(romAddrVirt, 4, sizeof(romAddrVirt) / 4, file);
    fread(blockSize, 2, sizeof(blockSize) / 2, file);
    fread(readCount, 2, sizeof(readCount) / 2, file);
    fread(wordCycles, 4, sizeof(wordCycles) / 4, file);
    fread(encrypted, sizeof(bool), sizeof(encrypted) / sizeof(bool), file);
    fread(dsiKey, sizeof(bool), sizeof(dsiKey) / sizeof(bool), file);
    fread(auxCommand, 1, sizeof(auxCommand), file);
    fread(auxAddress, 4, sizeof(auxAddress) / 4, file);
    fread(auxWriteCount, 4, sizeof(auxWriteCount) / 4, file);
    fread(auxSpiCnt, 2, sizeof(auxSpiCnt) / 2, file);
    fread(auxSpiData, 1, sizeof(auxSpiData), file);
    fread(romCtrl, 4, sizeof(romCtrl) / 4, file);
    wordWaiting = false;
    fread(romCmdOut, 8, sizeof(romCmdOut) / 8, file);
    fread(&nandWindow, sizeof(nandWindow), 1, file);
    fread(&nandRead, sizeof(nandRead), 1, file);
    fread(&nandWrite, sizeof(nandWrite), 1, file);
    fread(&nandWritePos, sizeof(nandWritePos), 1, file);
    fread(&nandWriteLen, sizeof(nandWriteLen), 1, file);
    fread(&nandStatus, sizeof(nandStatus), 1, file);
    fread(nandBuffer, 1, sizeof(nandBuffer), file);

    // States before version 24 don't have the write enable latch and protection, so start without them, as after
    // power-up
    if (version >= 24) {
        fread(&writeEnable, sizeof(writeEnable), 1, file);
        fread(&writeProtect, sizeof(writeProtect), 1, file);
    }
    else {
        writeEnable = false;
        writeProtect = 0;
    }

    // States before version 27 don't have what's known so far about an undetected or guessed save type, so start without
    // it, which leaves a guessed type as it is
    if (version >= 27) {
        fread(&halfKbGuess, sizeof(halfKbGuess), 1, file);
        fread(&evenSaveRead, sizeof(evenSaveRead), 1, file);
        fread(&oddSaveRead, sizeof(oddSaveRead), 1, file);
        fread(guessWrite, 1, sizeof(guessWrite), file);
    }
    else {
        halfKbGuess = evenSaveRead = oddSaveRead = false;
        memset(guessWrite, 0, sizeof(guessWrite));
    }

    // A state only says where a read under way is in the ROM, as the core that saved it held the ROM: read from the file
    // or kept in RAM, which can differ from this one, and with whatever section of it this core has loaded since. So
    // that part of the ROM is loaded again before the read's next word, outside the file lock that loading holds
    staleTransfer = 0;
    for (int cpu = 0; cpu < 2; cpu++)
        if (romCtrl[cpu] & BIT(31)) staleTransfer |= BIT(cpu);

    // Don't overwrite the save file right away; wait until it's modified
    saveDirty = false;
    saveStale = true;
}

bool CartridgeNds::loadRom() {
    // Set the valid NDS save sizes
    if (saveSizes.empty()) {
        saveSizes.push_back(0x000000); // None
        saveSizes.push_back(0x000200); // EEPROM 0.5KB
        saveSizes.push_back(0x002000); // EEPROM 8KB
        saveSizes.push_back(0x008000); // FRAM 32KB
        saveSizes.push_back(0x010000); // EEPROM 64KB
        saveSizes.push_back(0x020000); // EEPROM 128KB
        saveSizes.push_back(0x040000); // FLASH 256KB
        saveSizes.push_back(0x080000); // FLASH 512KB
        saveSizes.push_back(0x100000); // FLASH 1024KB
        saveSizes.push_back(0x800000); // FLASH 8192KB
        saveSizes.push_back(0x1000000); // NAND 16MB
        saveSizes.push_back(0x5200000); // NAND 82MB
    }

    // Try to load the ROM into RAM if enabled; otherwise fall back to file-based loading
    if (!Cartridge::loadRom())
        return false;

    // Only patch DLDI drivers in homebrew, which melonDS tells by an ARM9 binary before the secure area's end or a
    // game code of ####, before anything is read that could be patched
    uint8_t header[0x214];
    readRomFile(romFile, header, 0, sizeof(header));
    core->dldi.setHomebrew(U8TO32(header, 0x20) < 0x4000 || !memcmp(&header[0x0C], "####", 4));

    if (Settings::romInRam && takeKeptRom()) {
        // The ROM is already in RAM from the last core
    }
    else if (Settings::romInRam) {
        // Load the ROM into RAM on another thread, or fall back to reading from file if there isn't room
        // With streaming, the game starts right away and reads load what they need first; otherwise, wait for it all
        // The header has the size of the used part, and another that includes the DSi area
        bool dsi = core->dsiMode && (header[0x12] & BIT(1));
        if (!startRomLoad(U8TO32(header, dsi ? 0x210 : 0x80))) {
            ramFallback.store(true);
            loadRomSection(0, 0x5000);
        }
        else if (Settings::romInRam != 2) {
            waitRomLoad();
        }
    }
    else {
        loadRomSection(0, 0x5000);
    }

    // Get logo data from the ROM header
    core->memory.copyBiosLogo(&rom[0xC0]);

    // Calculate the mask for ROM mirroring
    for (romMask = 1; romMask < uint32_t(romSize); romMask <<= 1);
    romMask -= 1;

    // Save the ROM code, which is mainly used for encryption
    romCode = U8TO32(rom, 0x0C);

    // The ARM9's cycles are counted at 33MHz, half its own speed, which stands in for the waits its loads and stores
    // aren't charged, but code in its instruction TCM never waits; the KORG M01's synth runs there, and at half speed
    // left OAM half filled while the top of the screen was drawn, so its sprites blinked. Counting the TCM at full
    // speed for every game costs others frame rate, so it's only for that one
    core->interpreter[0].fullSpeedItcm = (romCode == 0x4A4D5A42); // BZMJ

    // Instructions alone run twice as fast on a real ARM9 as they're counted (a SUBS/BNE loop takes 2 ticks a turn at the
    // DS's 67MHz, measured at 1 on a DSi at 133MHz, against 4 counted), so code with few loads and stores runs slower here
    // than on a DS; Metal Slug 7's busy scenes then fell to 12-18 updates a second where they hold close to 30 counted
    // like DSi software, and Bowser's Inside Story's Giant Battles fell to 30 while Bowser breathes fire, where the ARM9
    // has over 40% to spare counted that way. Doing that for every game costs others frame rate and moves their timing,
    // so it's per title, unless the ARM9 Speed setting asks for it. At half speed, The World Ends with You's movie after
    // the first battle left Neku's run blank and split its texture VRAM until a 64KB texture didn't fit; the game then
    // freed the missing block through a null pointer, writing 0 over the start of its interrupt handler in the
    // instruction TCM, and hung. Mario & Sonic at the Olympic Winter Games froze entering the cannon to Icepeak (#71)
    uint32_t code3 = romCode & 0xFFFFFF;
    core->memory.fullSpeedArm9 = (code3 == 0x374D59 || code3 == 0x4A4C43 || code3 == 0x4C5741 ||
        code3 == 0x4C4F43); // YM7, CLJ, AWL, COL, any region
    core->memory.updateDsiTiming();

    // The same goes for DSi software at 133MHz, whose ARM9 still counts cached code at half its speed; Hero of Sparta's
    // minotaur fight ran at 20 updates a second, where a DSi has no slowdown. At 3/4 of the cost it's around 26 to 28;
    // at 60% it's 30, but the Wii U dropped to 53 fps, and lighter scenes update 60 times a second instead of 30
    core->memory.arm9Cost = ((romCode & 0xFFFFFF) == 0x48344B) ? 96 : 0; // K4H, any region

    // ROM dumps don't provide a chip ID, so make one up from the ROM's size like melonDS, marking DSi titles with a
    // region; the DSi menu doesn't show a card whose ID doesn't fit it
    uint32_t size = std::max(romMask + 1, 0x100000U);
    chipId = 0xC2 | (((size <= 0x8000000) ? ((size >> 20) - 1) : (0x100 - (size >> 28))) << 8);
    dsiCart = (rom[0x12] & BIT(1)) && U8TO32(rom, 0x1B0);
    if (dsiCart) chipId |= BIT(30);

    // DSi cards keep their DSi code in an area of its own, given in 512KB units
    dsiBase = U8TO16(rom, 0x92) << 19;

    // NAND cards say where their writable part starts, in 128KB units or 512KB for DSi cards, and it ends at a fixed address
    // The oldest one, Band Brothers DX, leaves that out, so use where Jam with the Band's overseas release has it
    bool dsiNand = rom[0x12] & BIT(1);
    if ((romCode & 0xFF) == 'U') {
        nandBase = U8TO16(rom, 0x96) << (dsiNand ? 19 : 17);
        if (!nandBase && (romCode & 0xFFFFFF) == 0x425855) nandBase = 0x7200000;
        if (nandBase >= NAND_END) nandBase = 0;
    }

    if (nandBase) {
        chipId |= BIT(27);
        uint32_t size = NAND_END - nandBase;

        // Make a save that's new or the wrong size, which writes the whole file the first time
        bool rewrite = (saveSize != int(size));
        if (rewrite) resizeSave(size, false);
        dirtyPages.assign((size / SAVE_PAGE + 31) / 32, rewrite ? 0xFFFFFFFF : 0);
        saveRewrite = saveDirty = rewrite;

        // The last 128KB of a DS card's writable part is read-only, and holds an ID that Jam with the Band checks; the
        // same ID comes from a command (values from a Jam with the Band card, via melonDS)
        static const uint8_t id[0x10] = {
            0xEC, 0x00, 0x9E, 0xA1, 0x51, 0x65, 0x34, 0x35, 0x30, 0x35, 0x30, 0x31, 0x19, 0x19, 0x02, 0x0A
        };
        static const uint8_t chip[5] = { 0xEC, 0xF1, 0x00, 0x95, 0x40 };
        memcpy(nandId, chip, sizeof(chip));
        memcpy(&nandId[0x18], id, sizeof(id));
        nandWritable = size;
        if (!dsiNand) {
            nandWritable = size - 0x20000;
            memset(&save[nandWritable], 0xFF, 0x20000);
            memcpy(&save[size - 0x800], id, sizeof(id));
        }
    }

    // Band Brothers DX keeps its save on an 8MB FLASH chip, and only starts when the chip holds the ID its cards come
    // with, "BBDX1234" 0x14 bytes into each of the last two 64KB sectors; a blank chip gets a card error. So a new
    // save starts with it, as the card would
    if (romCode == 0x4A425841 && saveSize == -1) { // AXBJ
        resizeSave(0x800000, false);
        for (uint32_t base: { 0x7E0000, 0x7F0000 })
            memcpy(&save[base + 0x14], "BBDX1234", 8);
        dirtyPages.assign((0x800000 / SAVE_PAGE + 31) / 32, 0xFFFFFFFF);
        saveRewrite = saveDirty = true;
    }

    // Check if the ROM is encrypted
    if (romSize >= 0x8000) { // ROM has secure area
        // Decrypt the 'encryObj' string
        uint64_t data = U8TO64(rom, 0x4000);
        initKeycode(2);
        data = decrypt64(data);
        initKeycode(3);
        data = decrypt64(data);

        // If decryption was successful, the ROM is encrypted
        if (data == 0x6A624F7972636E65) { // encryObj
            LOG_INFO("Detected an encrypted ROM!\n");
            romEncrypted = true;
        }
    }
    return true;
}

void CartridgeNds::loadNdsCode(bool arm7) {
    // Extract information about initial NDS code from the header
    if (romFile) loadRomSection(0, 0x200);
    uint32_t offset = U8TO32(rom, arm7 ? 0x30 : 0x20);
    core->interpreter[arm7].entryAddr = U8TO32(rom, arm7 ? 0x34 : 0x24);
    uint32_t address = U8TO32(rom, arm7 ? 0x38 : 0x28);
    uint32_t size = U8TO32(rom, arm7 ? 0x3C : 0x2C);
    LOG_INFO("ARM%d code ROM offset: 0x%X\n", arm7 ? 7 : 9, offset);
    LOG_INFO("ARM%d code entry address: 0x%X\n", arm7 ? 7 : 9, core->interpreter[arm7].entryAddr);
    LOG_INFO("ARM%d RAM address: 0x%X\n", arm7 ? 7 : 9, address);
    LOG_INFO("ARM%d code size: 0x%X\n", arm7 ? 7 : 9, size);

    // Load the code data from file if needed
    uint32_t offset2 = offset;
    if (romFile) {
        loadRomSection(offset, size);
        offset = 0;
    }
    else {
        ensureLoaded(offset, size);
    }

    // Copy the initial NDS code into memory
    for (uint32_t i = 0; i < size && offset2 + i < uint32_t(romSize); i += 4) {
        if (romEncrypted && offset2 + i >= 0x4000 && offset2 + i < 0x4800) {
            if (offset2 + i < 0x4008) {
                // Overwrite the 'encryObj' string
                core->memory.write<uint32_t>(arm7, address + i, 0xE7FFDEFF);
            }
            else {
                // Decrypt the first 2KB of the secure area
                initKeycode(3);
                uint64_t data = decrypt64(U8TO64(rom, (offset + i) & ~0x7));
                core->memory.write<uint32_t>(arm7, address + i, data >> (((offset + i) & 0x4) ? 32 : 0));
            }
        }
        else {
            core->memory.write<uint32_t>(arm7, address + i, U8TO32(rom, offset + i));
        }
    }
}

void CartridgeNds::loadDsiCode(bool arm7) {
    // Extract information about initial DSi code from the header
    if (romFile) loadRomSection(0, 0x200);
    uint32_t offset = U8TO32(rom, arm7 ? 0x1D0 : 0x1C0);
    uint32_t address = U8TO32(rom, arm7 ? 0x1D8 : 0x1C8);
    uint32_t size = U8TO32(rom, arm7 ? 0x1DC : 0x1CC);
    LOG_INFO("ARM%di code ROM offset: 0x%X\n", arm7 ? 7 : 9, offset);
    LOG_INFO("ARM%di RAM address: 0x%X\n", arm7 ? 7 : 9, address);
    LOG_INFO("ARM%di code size: 0x%X\n", arm7 ? 7 : 9, size);

    // Load the code data from file if needed
    uint32_t offset2 = offset;
    if (romFile) {
        loadRomSection(offset, size);
        offset = 0;
    }
    else {
        ensureLoaded(offset, size);
    }

    // Get the initial DSi code
    std::vector<uint32_t> code;
    for (uint32_t i = 0; i < size && offset2 + i < uint32_t(romSize); i += 4)
        code.push_back(U8TO32(rom, offset + i));

    // Decrypt the parts in modcrypt areas, which the DSi's launcher does with AES-CTR before starting a game
    // The key comes from "Nintendo" and the game code twice, and the start of the ARM9i hash; the IV is the start of the
    // ARM9 or ARM7 hash, for the first or second area
    if (romFile) loadRomSection(0, 0x400);
    if (rom[0x1C] & BIT(1)) {
        uint32_t code9 = U8TO32(rom, 0xC);
        uint32_t keyX[4] = { 0x746E694E, 0x6F646E65, code9, __builtin_bswap32(code9) };
        uint32_t keyY[4], iv[4];
        for (int area = 0; area < 2; area++) {
            uint32_t start = U8TO32(rom, 0x220 + area * 8), end = start + U8TO32(rom, 0x224 + area * 8);
            uint32_t from = std::max(start, offset2), to = std::min(end, offset2 + uint32_t(code.size() * 4));
            if (from >= to) continue;
            for (int i = 0; i < 4; i++) {
                keyY[i] = U8TO32(rom, 0x350 + i * 4);
                iv[i] = U8TO32(rom, 0x300 + area * 0x14 + i * 4);
            }
            LOG_INFO("Decrypting modcrypt area %d of the ARM%di code: 0x%X bytes\n", area + 1, arm7 ? 7 : 9, to - from);
            core->aes.decryptCtr(keyX, keyY, iv, (from - start) >> 4, &code[(from - offset2) >> 2], (to - from) >> 2);
        }
    }

    // Copy the initial DSi code into memory
    for (uint32_t i = 0; i < code.size(); i++)
        core->memory.write<uint32_t>(arm7, address + i * 4, code[i]);
}

void CartridgeNds::directBoot() {
    // Load the ROM header and check for DSi mode
    if (romFile) loadRomSection(0, 0x1000);
    bool dsi = core->dsiMode && (rom[0x12] & BIT(1));

    // The system has read a DSi title's DSi area by now, which the title can then read too
    dsiKey[0] = dsiKey[1] = dsi && dsiCart;

    core->rtc.writeRcnt(0xFFFF, 0x8000);

    // Handle the header based on DSi mode
    if (dsi) {
        // Apply the header's WRAM mappings
        core->memory.writeWramCnt(rom[0x1AF]);
        for (int i = 0; i < 4; i++) {
            core->memory.writeMbk1(i, rom[0x180 + i]);
            core->memory.writeMbk23(i + 0, rom[0x184 + i]);
            core->memory.writeMbk23(i + 4, rom[0x188 + i]);
            core->memory.writeMbk45(i + 0, rom[0x18C + i]);
            core->memory.writeMbk45(i + 4, rom[0x190 + i]);
            if (i >= 2) continue;
            core->memory.writeMbk6(i, -1, U8TO32(rom, 0x194 + i * 0xC));
            core->memory.writeMbk7(i, -1, U8TO32(rom, 0x198 + i * 0xC));
            core->memory.writeMbk8(i, -1, U8TO32(rom, 0x19C + i * 0xC));
        }
        core->memory.writeMbk9(-1, U8TO32(rom, 0x1AC));

        // Enable the DSi features as the system does for a DSi title, with some of the ARM7's from the header. The system
        // also takes access to the SCFG and MBK registers from the header, and sets things up for titles it turns off;
        // like melonDS, leave access on instead, so the title's own startup code sets those up and turns it off
        core->memory.setScfgExt(0x8307F100, 0x93FBFB00 | (U8TO32(rom, 0x1B8) & 0x00040407));

        // Copy the DSi ROM header into memory
        for (uint32_t i = 0; i < 0x1000; i += 4)
            core->memory.write<uint32_t>(0, 0x2FFE000 + i, U8TO32(rom, i));

        // Set the system settings flags as the firmware would, with the EULA agreed to and Wi-Fi following its setting
        core->memory.write<uint32_t>(0, 0x2000400, Settings::wifi ? 0x0100000F : 0x01000007);
        core->memory.write<uint8_t>(0, 0x2000410, 1); // EULA version

        // Describe the Wi-Fi firmware for the DSi's Wi-Fi board, as the firmware would
        size_t size;
        const uint8_t *firm = core->spi.getFirmware(size);
        uint8_t board = (firm && size > 0x1FD) ? firm[0x1FD] : 1;
        bool newBoard = (board == 2 || board == 3);
        core->memory.write<uint8_t>(0, 0x20005E0, board);
        core->memory.write<uint16_t>(0, 0x20005E2, newBoard ? 0x5BCA : 0xB57E); // CRC of the next 3 words
        core->memory.write<uint32_t>(0, 0x20005E4, newBoard ? 0x00520000 : 0x00500400);
        core->memory.write<uint32_t>(0, 0x20005E8, newBoard ? 0x00520000 : 0x00500000);
        core->memory.write<uint32_t>(0, 0x20005EC, newBoard ? 0x00020000 : 0x0002E000);

        // The system has uploaded that firmware to the chip by now, which titles count on and can't do themselves
        core->dsiWifi.setFirmwareLoaded();

        // Put the touchscreen controller in DS mode for DSi titles whose header asks for it (flags bit 0 at 1BFh clear),
        // like Korg DS-10+, which read it the DS way
        if (!(rom[0x1BF] & BIT(0)))
            core->spi.setTscDsMode();
    }
    else if (core->dsiMode) {
        // Leave only the DS features, as the system does for a DS title, and put the touchscreen controller in DS mode,
        // since the title only knows how to read the DS one
        core->memory.setScfgExt(0x03000000, 0x12A03000);
        core->spi.setTscDsMode();
    }
    if (core->dsiMode) {
        core->memory.prepareTitle(dsi);

        // Set the console region and its supported languages, which the system copies from the NAND's hardware info
        // (GBATEK: 2FFFD70h, 0=JPN, 1=USA, 2=EUR, 3=AUS, 4=CHN, 5=KOR; 2FFFD68h, 3Eh for Europe). Use the title's own
        // region from the last letter of its game code instead (GBATEK's letter list), like nds-bootstrap's option to,
        // since some titles choose their language by it, like X-Scape (USA), which is in Japanese with the region at JPN
        // or EUR. The language masks for the other regions are nds-bootstrap's
        static const uint8_t languages[] = { 0x01, 0x26, 0x3E, 0x02, 0x40, 0x80 };
        uint8_t region;
        switch (rom[0xF]) {
            case 'J': region = 0; break;
            case 'E': case 'L': case 'O': case 'T': region = 1; break; // USA, USA #2, international, USA+AUS
            case 'U': region = 3; break;
            case 'C': region = 4; break;
            case 'K': region = 5; break;
            case 'P': case 'V': case 'D': case 'F': case 'I': case 'S': case 'H': case 'M': case 'N': case 'Q':
            case 'R': case 'W': case 'X': case 'Y': case 'Z': region = 2; break; // Europe, EUR+AUS, its languages
            default: region = 1; break; // Asian, homebrew and unknown codes
        }
        core->memory.write<uint32_t>(0, 0x2FFFD68, languages[region]);
        core->memory.write<uint8_t>(0, 0x2FFFD70, region);
    }

    // Copy the NDS ROM header into memory, which DSi games read too, like for where their files are
    for (uint32_t i = 0; i < 0x170; i += 4)
        core->memory.write<uint32_t>(0, 0x2FFFE00 + i, U8TO32(rom, i));

    // Load initial NDS/DSi code segments
    loadNdsCode(false);
    loadNdsCode(true);
    if (!dsi) return;
    loadDsiCode(false);
    loadDsiCode(true);

    // DSiWare (title IDs 00030004 and up, not cards) is installed on the NAND in memory, as if launched from there
    if (romFile) loadRomSection(0, 0x1000);
    if (rom[0x234] & BIT(2)) bootDsiWare();
}

void CartridgeNds::readRom(uint32_t offset, uint8_t *data, uint32_t size) {
    // Copy part of the ROM for something other than the card bus, like a DSiWare title's SD card, with 0xFFs past the end
    uint32_t count = (offset < uint32_t(romSize)) ? std::min<uint32_t>(size, romSize - offset) : 0;
    if (romFile && count) {
        loadRomSection(offset, count);
        memcpy(data, rom, count);
    }
    else if (count) {
        ensureLoaded(offset, count);
        memcpy(data, &rom[offset], count);
    }
    memset(&data[count], 0xFF, size - count);
}

void CartridgeNds::bootDsiWare() {
    // Install the title and its saves on the NAND, in memory only; the header still has to be read after, since reading
    // the ROM can load other parts of it over the header
    if (romFile) loadRomSection(0, 0x1000);
    uint8_t header[0x1000];
    memcpy(header, rom, sizeof(header));
    core->dsiWareNand.create(header, getSavePath());

    // Give the title the devices the DSi menu would, as seen when it launches one from the NAND; the saves come last,
    // since entries can only refer back
    // Entries are a drive letter, flags, access rights, then a name and a path; the physical NAND partitions are always
    // there, with no access for titles that aren't system ones
    // Photos are given in full, as the DSi menu does; the title's own SDK then takes away the rights its header doesn't
    // ask for (1B4h bits 11 and 12), and can't add any, so Brain Age Express: Arts & Letters needs them here
    struct Device { char letter; uint8_t flags, access; std::string name, path; };
    std::vector<Device> devices = {
        { 'A', 0x81, 0x00, "nand", "/" },
        { 'B', 0xA1, 0x00, "nand2", "/" },
        { 'D', 0x11, 0x04, "shared1", "nand:/shared1" },
        { 'F', 0x31, 0x06, "photo", "nand2:/photo" },
        { 'I', 0x00, 0x06, "sdmc", "/" },
    };
    for (int i = 0; i < 2; i++) {
        std::string path = core->dsiWareNand.savePath(i);
        if (!path.empty()) devices.push_back({ i ? 'G' : 'H', 0x09, 0x06, i ? "dataPrv" : "dataPub", path });
    }
    uint32_t list = U8TO32(header, 0x1D4);
    for (uint32_t i = 0; i < 0x400; i += 4)
        core->memory.write<uint32_t>(1, list + i, 0);
    for (size_t i = 0; i < devices.size(); i++) {
        uint32_t entry = list + i * 0x54;
        core->memory.write<uint8_t>(1, entry + 0, devices[i].letter);
        core->memory.write<uint8_t>(1, entry + 1, devices[i].flags);
        core->memory.write<uint8_t>(1, entry + 2, devices[i].access);
        for (size_t j = 0; j < devices[i].name.size(); j++)
            core->memory.write<uint8_t>(1, entry + 0x04 + j, devices[i].name[j]);
        for (size_t j = 0; j < devices[i].path.size(); j++)
            core->memory.write<uint8_t>(1, entry + 0x14 + j, devices[i].path[j]);
    }

    // The title finds its own file by the path at the end of the list, and the SDK finds banner.sav from its folders
    std::string path = core->dsiWareNand.appPath();
    for (size_t j = 0; j < path.size(); j++)
        core->memory.write<uint8_t>(1, list + 0x3C0 + j, path[j]);
}

uint64_t CartridgeNds::encrypt64(uint64_t value) {
    // Encrypt a 64-bit value using the Blowfish algorithm
    // This is a translation of the pseudocode from GBATEK to C++

    uint32_t y = value;
    uint32_t x = value >> 32;

    for (int i = 0x00; i <= 0x0F; i++) {
        uint32_t z = encTable[i] ^ x;
        x = encTable[0x012 + ((z >> 24) & 0xFF)];
        x = encTable[0x112 + ((z >> 16) & 0xFF)] + x;
        x = encTable[0x212 + ((z >> 8) & 0xFF)] ^ x;
        x = encTable[0x312 + ((z >> 0) & 0xFF)] + x;
        x ^= y;
        y = z;
    }

    return ((uint64_t)(y ^ encTable[0x11]) << 32) | (x ^ encTable[0x10]);
}

uint64_t CartridgeNds::decrypt64(uint64_t value) {
    // Decrypt a 64-bit value using the Blowfish algorithm
    // This is a translation of the pseudocode from GBATEK to C++

    uint32_t y = value;
    uint32_t x = value >> 32;

    for (int i = 0x11; i >= 0x02; i--) {
        uint32_t z = encTable[i] ^ x;
        x = encTable[0x012 + ((z >> 24) & 0xFF)];
        x = encTable[0x112 + ((z >> 16) & 0xFF)] + x;
        x = encTable[0x212 + ((z >> 8) & 0xFF)] ^ x;
        x = encTable[0x312 + ((z >> 0) & 0xFF)] + x;
        x ^= y;
        y = z;
    }

    return ((uint64_t)(y ^ encTable[0x00]) << 32) | (x ^ encTable[0x01]);
}

void CartridgeNds::powerReset() {
    // Start over as a card does when the DSi powers its slot off or holds it in reset
    cmdMode = CMD_NONE;
    for (int i = 0; i < 2; i++) {
        encrypted[i] = dsiKey[i] = false;
        romCtrl[i] &= ~BIT(29);
    }
    nandWindow = nandRead = nandWrite = nandWritePos = nandWriteLen = 0;
    nandStatus = 0x20;
}

void CartridgeNds::initKeycode(int level, bool dsi) {
    // Initialize the Blowfish encryption table, with the DSi's other table for the DSi parts of DSi cards
    // This is a translation of the pseudocode from GBATEK to C++

    for (int i = 0; i < 0x412; i++)
        encTable[i] = core->memory.readKeyTable(i, dsi);

    encCode[0] = romCode;
    encCode[1] = romCode / 2;
    encCode[2] = romCode * 2;

    if (level >= 1) applyKeycode();
    if (level >= 2) applyKeycode();

    encCode[1] *= 2;
    encCode[2] /= 2;

    if (level >= 3) applyKeycode();
}

void CartridgeNds::applyKeycode() {
    // Apply a keycode to the Blowfish encryption table
    // This is a translation of the pseudocode from GBATEK to C++
    
    uint64_t enc1 = encrypt64(((uint64_t)encCode[2] << 32) | encCode[1]);
    encCode[1] = enc1;
    encCode[2] = enc1 >> 32;

    uint64_t enc2 = encrypt64(((uint64_t)encCode[1] << 32) | encCode[0]);
    encCode[0] = enc2;
    encCode[1] = enc2 >> 32;

    for (int i = 0; i <= 0x11; i++) {
        uint32_t byteReverse = 0;
        for (int j = 0; j < 4; j++)
            byteReverse |= ((encCode[i % 2] >> (j * 8)) & 0xFF) << ((3 - j) * 8);

        encTable[i] ^= byteReverse;
    }

    uint64_t scratch = 0;

    for (int i = 0; i <= 0x410; i += 2) {
        scratch = encrypt64(scratch);
        encTable[i + 0] = scratch >> 32;
        encTable[i + 1] = scratch;
    }
}

void CartridgeNds::wordReady(bool cpu) {
    // Indicate that a word is ready, which can start a new burst of ARM7 words
    romCtrl[cpu] |= BIT(23);
    if (cpu == 1) {
        burstLeft = BURST_WORDS - 1;
        burstDone = 0;
    }

    // Trigger DS cartridge DMA transfers
    core->dma[cpu].trigger((cpu == 0) ? 5 : 2);
    core->ndma[cpu].trigger(0x4);
}

void CartridgeNds::scheduleWord(bool cpu, uint32_t delay) {
    // Games read a lot of words while loading, and a scheduled task for each makes the CPU stop running compiled code
    // So if nothing needs to happen when an ARM9 word is ready, just note when that is for reads to check
    // The ARM7 can run behind the global cycles, so its words are always scheduled
    if (cpu == 0 && !core->dma[0].cartArmed() && !core->ndma[0].cartArmed()) {
        wordWaiting = true;
        wordTime = core->globalCycles + wordCycles[0] + delay;
        return;
    }

    // The DSi's launcher reads cards with ARM7 DMA, and a task for each word keeps the ARM9 from running compiled code
    // So with fast timing, a DMA takes several words at once, and the next task comes later to make up for it
    if (cpu == 1 && burstLeft && !delay && Settings::fastTiming && core->dma[1].cartArmed()) {
        burstLeft--;
        burstDone++;
        romCtrl[1] |= BIT(23);
        return;
    }
    core->schedule(SchedTask(CART9_WORD_READY + cpu), wordCycles[cpu] * (cpu ? burstDone + 1 : 1) + delay);
}

void CartridgeNds::checkWord() {
    // Mark a noted word as ready once its time has come
    if (wordWaiting && int32_t(core->globalCycles - wordTime) >= 0) {
        wordWaiting = false;
        romCtrl[0] |= BIT(23);
    }
}

void CartridgeNds::flushWord() {
    // Schedule a noted word for real, for when something depends on the task being there
    checkWord();
    if (!wordWaiting) return;
    wordWaiting = false;
    core->schedule(CART9_WORD_READY, wordTime - core->globalCycles);
}

void CartridgeNds::resetCycles() {
    // Move a noted word's time along with the global cycles; one that's due is handled first, so it can't wrap
    checkWord();
    if (wordWaiting) wordTime -= core->globalCycles;
}

void CartridgeNds::writeAuxSpiCnt(bool cpu, uint16_t mask, uint16_t value) {
    // Write to one of the AUXSPICNT registers
    mask &= 0xE043;
    uint16_t old = auxSpiCnt[cpu];
    auxSpiCnt[cpu] = (auxSpiCnt[cpu] & ~mask) | (value & mask);

    // Switching the slot from SPI back to ROM mode releases a held chip select, which Dementium II's save type probe
    // relies on to end each command (melonDS)
    if ((old & 0x2040) == 0x2040 && !(auxSpiCnt[cpu] & BIT(13)))
        deselectAuxSpi(cpu);
}

void CartridgeNds::deselectAuxSpi(bool cpu) {
    // Settle the save type by the whole first write, or note a read's length for that; a read of 4 bytes can be a single
    // byte after a 2 byte address, so it says nothing
    if (saveSize == -1 && auxWriteCount[cpu] > 1) {
        if (auxCommand[cpu] == 0x02)
            settleFirstWrite(cpu);
        else if (auxCommand[cpu] == 0x03 && (auxWriteCount[cpu] & 1))
            oddSaveRead = true;
        else if (auxCommand[cpu] == 0x03 && auxWriteCount[cpu] >= 6)
            evenSaveRead = true;
    }

    // Writing has to be enabled again after each write, program or erase (GBATEK)
    if (auxWriteCount[cpu] > 0) {
        switch (auxCommand[cpu]) {
        case 0x02: case 0x0A:
            // A first write that fits in a page confirms a guessed EEPROM 0.5KB
            if (saveSize == 0x200) halfKbGuess = false;
            // Fall through
        case 0x01: case 0xDB: case 0xD8:
            writeEnable = false;
            break;
        }
    }
    auxWriteCount[cpu] = 0;
}

void CartridgeNds::settleFirstWrite(bool cpu) {
    // Reads and writes of an even number of bytes have an even length after the 1 byte address of EEPROM 0.5KB, counting
    // the command byte, and an odd one after the 2 byte address of larger EEPROMs. Star Wars Episode III only shows it's
    // for EEPROM 0.5KB this way, reading and then writing 8 bytes. Some games also write an odd number of bytes to
    // larger EEPROMs, so the write's length isn't enough: the reads before it have to agree, with at least one of an even
    // length and none of an odd one. A write for EEPROM 0.5KB also has to fit in a 16 byte page; anything else is for
    // EEPROM 64KB
    uint32_t count = auxWriteCount[cpu];
    bool half = evenSaveRead && !oddSaveRead && count >= 6 && count <= 18 && !(count & 1) &&
        (guessWrite[1] & 0xF) + count - 2 <= 16;
    LOG_INFO("Detected EEPROM %s save type\n", half ? "0.5KB" : "64KB");
    resizeSave(half ? 0x200 : 0x10000, false);
    replaySaveWrite(cpu, count);
}

void CartridgeNds::replaySaveWrite(bool cpu, int count) {
    // Send the start of a write again, now that the save type is known, leaving the chip selected
    uint16_t cnt = auxSpiCnt[cpu];
    auxSpiCnt[cpu] |= BIT(6);
    auxWriteCount[cpu] = 0;
    for (int i = 0; i < count; i++)
        writeAuxSpiData(cpu, (i == 0) ? 0x02 : guessWrite[i]);
    auxSpiCnt[cpu] = cnt;
}

void CartridgeNds::writeRomCmdOutL(bool cpu, uint32_t mask, uint32_t value) {
    // Write to one of the ROMCMDOUT registers (low)
    romCmdOut[cpu] = (romCmdOut[cpu] & ~((uint64_t)mask)) | (value & mask);
}

void CartridgeNds::writeRomCmdOutH(bool cpu, uint32_t mask, uint32_t value) {
    // Write to one of the ROMCMDOUT registers (high)
    romCmdOut[cpu] = (romCmdOut[cpu] & ~((uint64_t)mask << 32)) | ((uint64_t)(value & mask) << 32);
}

void CartridgeNds::writeAuxSpiData(bool cpu, uint8_t value) {
    // Do nothing if there is no save
    if (saveSize == 0) return;

    if (auxWriteCount[cpu] == 0) {
        // On the first write, set the command byte
        if (value == 0) return;
        auxCommand[cpu] = value;
        auxAddress[cpu] = 0;
        auxSpiData[cpu] = 0;

        // Write enable and disable set the latch that every write, program and erase needs (GBATEK)
        if (value == 0x06) writeEnable = true;
        else if (value == 0x04) writeEnable = false;
    }
    else if (auxCommand[cpu] == 0x05) {
        // Read the status register, the same way for every save type
        auxSpiData[cpu] = readSaveStatus();
    }
    else if (auxCommand[cpu] == 0x01) {
        // Write the status register, which only sets EEPROM and FRAM protection, if writing was enabled (GBATEK)
        if (auxWriteCount[cpu] == 1 && writeEnable && saveSize < 0x40000)
            writeProtect = value & 0x8C;
        auxSpiData[cpu] = 0;
    }
    else {
        // Incredibly naive save type detection, based on commands that might be sent
        if (saveSize == -1) {
            switch (auxCommand[cpu]) {
            case 0x0B: // EEPROM 0.5KB: Read from upper memory
                LOG_INFO("Detected EEPROM 0.5KB save type\n");
                resizeSave(0x200, false);
                break;

            case 0x02: // EEPROM 0.5KB or 64KB: Write to memory
                // Hold back the start of the write until its length shows the type, which a write longer than a 16 byte
                // page after a 1 byte address already does
                if (auxWriteCount[cpu] < 18) {
                    guessWrite[auxWriteCount[cpu]++] = value;
                    auxSpiData[cpu] = 0;
                    if (!(auxSpiCnt[cpu] & BIT(6))) // Deselect chip
                        deselectAuxSpi(cpu);
                    return;
                }
                LOG_INFO("Detected EEPROM 64KB save type\n");
                resizeSave(0x10000, false);
                replaySaveWrite(cpu, 18);
                break;

            case 0x0A: // FLASH 512KB: Page write
            case 0xDB: case 0xD8: // FLASH 512KB: Page and sector erase, which EEPROMs don't have
                LOG_INFO("Detected FLASH 512KB save type\n");
                resizeSave(0x80000, false);
                break;

            case 0x03: // EEPROM 0.5KB: Read from lower memory
                // Until the type is known, read as a blank chip would
                auxSpiData[cpu] = 0xFF;
                // Only EEPROM 0.5KB has a 1 byte address, so a read that ends after it with 1 data byte must be from one
                // Other types need more address bytes, so a read that short would get no data from them
                // Some games probe with reads of every length on any chip, though, and a blank chip answers all of them
                // the same (Bejeweled 3 and Twist on 64KB EEPROM, SpongeBob's Atlantis SquarePantis on 0.5KB), so
                // this stays a guess until the first write shows the page size
                if (auxWriteCount[cpu] == 2 && !(auxSpiCnt[cpu] & BIT(6))) {
                    LOG_INFO("Detected EEPROM 0.5KB save type\n");
                    resizeSave(0x200, false);
                    halfKbGuess = true;
                    break;
                }
                if (auxWriteCount[cpu] == 1)
                    auxAddress[cpu] = value;
                // Keep track of the write count
                auxWriteCount[cpu]++;
                if (!(auxSpiCnt[cpu] & BIT(6))) // Deselect chip
                    deselectAuxSpi(cpu);
                return;

            default:
                // Deselect chip
                if (!(auxSpiCnt[cpu] & BIT(6)))
                    auxWriteCount[cpu] = 0;
                return;
            }
        }

        switch (saveSize) {
        case 0x200: // EEPROM 0.5KB
            switch (auxCommand[cpu]) {
            case 0x03: // Read from lower memory
                if (auxWriteCount[cpu] < 2) {
                    // On the second write, set the 1 byte address to read from
                    auxAddress[cpu] = value;
                    auxSpiData[cpu] = 0;
                }
                else {
                    // On writes 3+, read data from the save and send it back, wrapping around at the end (ST M95040
                    // datasheet)
                    auxSpiData[cpu] = save[auxAddress[cpu] & 0x1FF];
                    auxAddress[cpu] = (auxAddress[cpu] + 1) & 0x1FF;
                }
                break;

            case 0x0B: // Read from upper memory
                if (auxWriteCount[cpu] < 2) {
                    // On the second write, set the 1 byte address to read from
                    auxAddress[cpu] = 0x100 + value;
                    auxSpiData[cpu] = 0;
                }
                else {
                    // On writes 3+, read data from the save and send it back, wrapping around at the end (ST M95040
                    // datasheet)
                    auxSpiData[cpu] = save[auxAddress[cpu] & 0x1FF];
                    auxAddress[cpu] = (auxAddress[cpu] + 1) & 0x1FF;
                }
                break;

            case 0x02: // Write to lower memory
                if (halfKbGuess && auxWriteCount[cpu] >= 18) {
                    // A write longer than a 16 byte page after a 1 byte address can't be for EEPROM 0.5KB, so the
                    // guess was wrong; nothing was saved yet, so start over blank as EEPROM 64KB and replay this write
                    LOG_INFO("Detected EEPROM 64KB save type\n");
                    halfKbGuess = false;
                    resizeSave(0x10000, false);
                    mutex.lock();
                    memset(save, 0xFF, 0x10000);
                    mutex.unlock();
                    replaySaveWrite(cpu, 18);
                    writeAuxSpiData(cpu, value);
                    return;
                }
                if (halfKbGuess)
                    guessWrite[auxWriteCount[cpu]] = value;
                if (auxWriteCount[cpu] < 2) {
                    // On the second write, set the 1 byte address to write to
                    auxAddress[cpu] = value;
                    auxSpiData[cpu] = 0;
                }
                else {
                    // On writes 3+, write data to the save if writing was enabled and the address isn't protected,
                    // wrapping around within the 16 byte page (GBATEK; ST M95040 datasheet)
                    if (writeEnable && !isWriteProtected(auxAddress[cpu] & 0x1FF)) {
                        mutex.lock();
                        save[auxAddress[cpu] & 0x1FF] = value;
                        saveDirty = true;
                        mutex.unlock();
                    }

                    auxAddress[cpu] = (auxAddress[cpu] & ~0xF) | ((auxAddress[cpu] + 1) & 0xF);
                    auxSpiData[cpu] = 0;
                }
                break;

            case 0x0A: // Write to upper memory
                if (auxWriteCount[cpu] < 2) {
                    // On the second write, set the 1 byte address to write to
                    auxAddress[cpu] = 0x100 + value;
                    auxSpiData[cpu] = 0;
                }
                else {
                    // On writes 3+, write data to the save if writing was enabled and the address isn't protected,
                    // wrapping around within the 16 byte page (GBATEK; ST M95040 datasheet)
                    if (writeEnable && !isWriteProtected(auxAddress[cpu] & 0x1FF)) {
                        mutex.lock();
                        save[auxAddress[cpu] & 0x1FF] = value;
                        saveDirty = true;
                        mutex.unlock();
                    }

                    auxAddress[cpu] = (auxAddress[cpu] & ~0xF) | ((auxAddress[cpu] + 1) & 0xF);
                    auxSpiData[cpu] = 0;
                }
                break;

            default:
                LOG_CRIT("Write to AUX SPI with unknown EEPROM 0.5KB command: 0x%X\n", auxCommand[cpu]);
                auxSpiData[cpu] = 0xFF;
                break;
            }
            break;

        case 0x2000: case 0x8000: case 0x10000: case 0x20000: // EEPROM 8KB, 64KB, 128KB; FRAM 32KB
            switch (auxCommand[cpu]) {
            case 0x03: // Read from memory
                if (auxWriteCount[cpu] < ((saveSize == 0x20000) ? 4 : 3)) {
                    // On writes 2-3, set the 2 byte address to read from (not EEPROM 128KB)
                    // EEPROM 128KB uses a 3 byte address, so it's set on writes 2-4
                    auxAddress[cpu] |= value << ((((saveSize == 0x20000) ? 3 : 2) - auxWriteCount[cpu]) * 8);
                    auxSpiData[cpu] = 0;
                }
                else {
                    // On writes 4+, read data from the save and send it back, ignoring address bits past its size
                    auxSpiData[cpu] = save[auxAddress[cpu] & (saveSize - 1)];
                    auxAddress[cpu]++;
                }
                break;

            case 0x02: // Write to memory
                if (auxWriteCount[cpu] < ((saveSize == 0x20000) ? 4 : 3)) {
                    // On writes 2-3, set the 2 byte address to write to (not EEPROM 128KB)
                    // EEPROM 128KB uses a 3 byte address, so it's set on writes 2-4
                    auxAddress[cpu] |= value << ((((saveSize == 0x20000) ? 3 : 2) - auxWriteCount[cpu]) * 8);
                    auxSpiData[cpu] = 0;
                }
                else {
                    // On writes 4+, write data to the save if writing was enabled and the address isn't protected,
                    // ignoring address bits past its size (GBATEK)
                    uint32_t address = auxAddress[cpu] & (saveSize - 1);
                    if (writeEnable && !isWriteProtected(address)) {
                        mutex.lock();
                        save[address] = value;
                        saveDirty = true;
                        mutex.unlock();
                    }

                    auxAddress[cpu]++;
                    auxSpiData[cpu] = 0;
                }
                break;

            default:
                LOG_CRIT("Write to AUX SPI with unknown EEPROM/FRAM command: 0x%X\n", auxCommand[cpu]);
                auxSpiData[cpu] = 0xFF;
                break;
            }
            break;

        case 0x40000: case 0x80000: case 0x100000: case 0x800000: // FLASH 256KB, 512KB, 1024KB, 8192KB
            switch (auxCommand[cpu]) {
            case 0x03: // Read data bytes
                if (auxWriteCount[cpu] < 4) {
                    // On writes 2-4, set the 3 byte address to read from
                    auxAddress[cpu] |= value << ((3 - auxWriteCount[cpu]) * 8);
                    auxSpiData[cpu] = 0;
                }
                else {
                    // On writes 5+, read data from the save and send it back
                    auxSpiData[cpu] = (auxAddress[cpu] < uint32_t(saveSize)) ? save[auxAddress[cpu]] : 0xFF;
                    auxAddress[cpu]++;
                }
                break;

            case 0x0B: // Fast read data bytes
                if (auxWriteCount[cpu] < 5) {
                    // On writes 2-4, set the 3 byte address to read from, then take a dummy byte on write 5
                    if (auxWriteCount[cpu] < 4)
                        auxAddress[cpu] |= value << ((3 - auxWriteCount[cpu]) * 8);
                    auxSpiData[cpu] = 0;
                }
                else {
                    // On writes 6+, read data from the save and send it back
                    auxSpiData[cpu] = (auxAddress[cpu] < uint32_t(saveSize)) ? save[auxAddress[cpu]] : 0xFF;
                    auxAddress[cpu]++;
                }
                break;

            case 0x0A: // Page write
            case 0x02: // Page program
                if (auxWriteCount[cpu] < 4) {
                    // On writes 2-4, set the 3 byte address to write to
                    auxAddress[cpu] |= value << ((3 - auxWriteCount[cpu]) * 8);
                    auxSpiData[cpu] = 0;
                }
                else {
                    // On writes 5+, write data to the save
                    // Page program can only change bits from 1 to 0, while page write erases the bytes first; both
                    // are ignored unless writing was enabled (GBATEK)
                    if (writeEnable) {
                        growFlashSave(auxAddress[cpu]);
                        if (auxAddress[cpu] < uint32_t(saveSize)) {
                            mutex.lock();
                            save[auxAddress[cpu]] = (auxCommand[cpu] == 0x02) ? (save[auxAddress[cpu]] & value) : value;
                            saveDirty = true;
                            mutex.unlock();
                        }
                    }

                    auxAddress[cpu]++;
                    auxSpiData[cpu] = 0;
                }
                break;

            case 0xDB: // Page erase
            case 0xD8: // Sector erase
                if (auxWriteCount[cpu] < 4) {
                    // On writes 2-4, set the 3 byte address in the 256 byte page or 64KB sector to erase
                    auxAddress[cpu] |= value << ((3 - auxWriteCount[cpu]) * 8);
                    auxSpiData[cpu] = 0;

                    // Once the address is set, erase to 0xFF if writing was enabled (GBATEK)
                    if (auxWriteCount[cpu] == 3 && writeEnable) {
                        uint32_t size = (auxCommand[cpu] == 0xDB) ? 0x100 : 0x10000;
                        uint32_t start = auxAddress[cpu] & ~(size - 1);
                        growFlashSave(start);
                        if (start < uint32_t(saveSize)) {
                            mutex.lock();
                            memset(&save[start], 0xFF, std::min(size, uint32_t(saveSize) - start));
                            saveDirty = true;
                            mutex.unlock();
                        }
                    }
                }
                break;

            case 0x08: // IR-related
                // If a gamecode starts with 'I', the game has an infrared port in its cartridge
                // This shares the same SPI as FLASH memory
                // Some games check this command as an anti-piracy measure
                auxSpiData[cpu] = ((romCode & 0xFF) == 'I') ? 0xAA : 0;
                break;

            default:
                LOG_CRIT("Write to AUX SPI with unknown FLASH command: 0x%X\n", auxCommand[cpu]);
                auxSpiData[cpu] = 0;
                break;
            }
            break;

        default:
            LOG_CRIT("Write to AUX SPI with unknown save size: 0x%X\n", saveSize);
            break;
        }
    }

    // Keep track of the write count
    if (auxSpiCnt[cpu] & BIT(6)) { // Keep chip selected
        auxWriteCount[cpu]++;
    }
    else { // Deselect chip
        deselectAuxSpi(cpu);
    }
}

void CartridgeNds::growFlashSave(uint32_t address) {
    // Commands don't reveal the FLASH size, so grow the save if a game goes past the end of it
    if (address < uint32_t(saveSize)) return;
    for (int size: { 0x80000, 0x100000, 0x800000 }) {
        if (address < uint32_t(size)) {
            LOG_INFO("Detected FLASH %dKB save type\n", size / 0x400);
            resizeSave(size, false);
            return;
        }
    }
}

uint8_t CartridgeNds::readSaveStatus() {
    // Report the write enable latch and EEPROM and FRAM protection, with the bits each type fixes; writes finish
    // right away, so the chip is never busy (GBATEK)
    uint8_t status = writeEnable << 1;
    if (saveSize == 0x200) // EEPROM 0.5KB has its unused bits set
        status |= 0xF0 | (writeProtect & 0x0C);
    else if (saveSize > 0 && saveSize < 0x40000) // EEPROM 8KB-128KB and FRAM
        status |= writeProtect;
    return status;
}

bool CartridgeNds::isWriteProtected(uint32_t address) {
    // EEPROM and FRAM can protect their upper quarter, upper half, or all of their memory (GBATEK)
    switch ((writeProtect >> 2) & 0x3) {
    case 1: return address >= uint32_t(saveSize) / 4 * 3;
    case 2: return address >= uint32_t(saveSize) / 2;
    case 3: return true;
    default: return false;
    }
}

void CartridgeNds::writeRomCtrl(bool cpu, uint32_t mask, uint32_t value) {
    bool transfer = false;

    // Set the release reset bit, but never clear it
    romCtrl[cpu] |= (value & BIT(29));

    // Start a transfer if the start bit changes from 0 to 1
    if (!(romCtrl[cpu] & BIT(31)) && (value & BIT(31)))
        transfer = true;

    // Write to one of the ROMCTRL registers
    mask &= 0xDF7F7FFF;
    romCtrl[cpu] = (romCtrl[cpu] & ~mask) | (value & mask);

    // Set the time to transfer a word: 4 cycles at either 4.2MHz or 6.7MHz
    wordCycles[cpu] = (romCtrl[cpu] & BIT(27)) ? (4 * 8) : (4 * 5);

    if (!transfer) return;
    staleTransfer &= ~BIT(cpu);

    // Let a word from an earlier transfer finish on its own
    if (cpu == 0) flushWord();

    // Determine the size of the block to transfer
    uint8_t size = (romCtrl[cpu] & 0x07000000) >> 24;
    switch (size) {
        case 0: blockSize[cpu] = 0; break;
        case 7: blockSize[cpu] = 4; break;
        default: blockSize[cpu] = 0x100 << size; break;
    }

    // Reverse the byte order of the ROM command
    uint64_t command = 0;
    for (int i = 0; i < 8; i++)
        command |= ((romCmdOut[cpu] >> (i * 8)) & 0xFF) << ((7 - i) * 8);

    // Decrypt the ROM command if encryption is enabled
    // DSi cards use level 1 of the DSi's table for their DSi parts
    if (encrypted[cpu]) {
        initKeycode(dsiKey[cpu] ? 1 : 2, dsiKey[cpu]);
        command = decrypt64(command);
    }

    cmdMode = CMD_NONE;

    // Interpret the ROM command
    if (rom && !(nandBase && nandCommand(command))) {
        if (command == 0x0000000000000000) { // Get header
            cmdMode = CMD_HEADER;
            loadTransfer(cpu);
        }
        else if (command == 0x9000000000000000 || (command >> 60) == 0x1 || command == 0xB800000000000000) { // Get chip ID
            cmdMode = CMD_CHIP;
        }
        else if ((command >> 56) == 0x3C) { // Activate KEY1 encryption mode
            // Initialize KEY1 encryption
            encrypted[cpu] = true;
            dsiKey[0] = dsiKey[1] = false;
        }
        else if ((command >> 56) == 0x3D && core->dsiMode && dsiCart) { // Activate KEY1 encryption mode for the DSi area
            // Like 0x3C, but for the DSi parts of a DSi card, which only a DSi asks for; the card stays unlocked for both
            // CPUs, since titles read from the ARM9 what the launcher asked for from the ARM7
            encrypted[cpu] = true;
            dsiKey[0] = dsiKey[1] = true;
        }
        else if ((command >> 60) == 0x2) { // Get secure area
            cmdMode = CMD_SECURE;
            romAddrReal[cpu] = ((command & 0x0FFFF00000000000) >> 44) * 0x1000;

            // The DSi area's secure area is at its start, which like the ROM's starts 0x1000 bytes before it
            if (dsiKey[cpu]) romAddrReal[cpu] += dsiBase - 0x1000;
            loadTransfer(cpu);
        }
        else if ((command >> 60) == 0xA) { // Enter main data mode
            // Disable KEY1 encryption
            // On hardware, this is where KEY2 encryption would start
            encrypted[cpu] = false;
        }
        else if ((command >> 56) == 0xB7) { // Get data
            cmdMode = CMD_DATA;
            romAddrReal[cpu] = (command >> 24) & romMask;

            // DSi cards only let the DSi area be read after a DSi asked for it, apart from its first 0x3000 bytes, which
            // read like the ROM's first 0x8000 (from melonDS)
            if (dsiCart && romAddrReal[cpu] >= dsiBase && (!dsiKey[cpu] || romAddrReal[cpu] < dsiBase + 0x3000))
                romAddrReal[cpu] = 0x8000 + (romAddrReal[cpu] & 0x1FF);
            loadTransfer(cpu);
        }
        else if (command != 0x9F00000000000000) { // Unknown (not dummy)
            LOG_CRIT("ROM transfer with unknown command: 0x%llX\n", command);
        }
    }

    if (blockSize[cpu] == 0) {
        // End the transfer right away if the block size is 0
        romCtrl[cpu] &= ~BIT(23); // Word not ready
        romCtrl[cpu] &= ~BIT(31); // Block ready

        // Trigger a block ready IRQ if enabled
        if (auxSpiCnt[cpu] & BIT(14))
            core->interpreter[cpu].sendInterrupt(19);
    }
    else {
        // Schedule the first word to be ready; a real card first takes the 8 command bytes and the leading gaps set in
        // ROMCTRL, which aren't counted for writes (GBATEK; melonDS counts them the same way). Without them, Bowser's
        // Inside Story's 0x200-byte reads took a quarter of their real time, which hung its Giant Battle intro once its
        // ARM9 ran at a real DS's speed. With the ARM9 counted at half speed it never did, and the gaps make loading
        // 1-3 seconds longer, so they're only counted while the ARM9 runs fast
        if (cpu == 1) burstLeft = burstDone = 0;
        uint32_t clocks = 0;
        if (core->memory.fastArm9()) {
            clocks = 8;
            if (!(romCtrl[cpu] & BIT(30)))
                clocks += (romCtrl[cpu] & 0x1FFF) + ((romCtrl[cpu] >> 16) & 0x3F);
        }
        scheduleWord(cpu, clocks * wordCycles[cpu] / 4);
        readCount[cpu] = 0;
    }
}

void CartridgeNds::loadTransfer(bool cpu) {
    // Have the part of the ROM a read command reads where its reads look for it: read from the file, the section is
    // loaded into the ROM buffer, starting at its address in it for the secure area and data past the first 0x8000
    // bytes, and kept in RAM, it's at its own address once loaded
    switch (cmdMode) {
    case CMD_HEADER:
        if (romFile)
            loadRomSection(0, blockSize[cpu]);
        else
            ensureLoaded(0, blockSize[cpu]);
        return;

    case CMD_SECURE: case CMD_DATA:
        if (!romFile) {
            ensureLoaded(romAddrReal[cpu], blockSize[cpu]);
            romAddrVirt[cpu] = romAddrReal[cpu];
        }
        else if (cmdMode == CMD_DATA && romAddrReal[cpu] < 0x8000) {
            // Workaround for address redirection when loading from file
            loadRomSection(0, 0x8200 + blockSize[cpu]);
            romAddrVirt[cpu] = romAddrReal[cpu];
        }
        else {
            loadRomSection(romAddrReal[cpu], blockSize[cpu]);
            romAddrVirt[cpu] = 0;
        }
        return;

    default:
        return;
    }
}

bool CartridgeNds::nandCommand(uint64_t command) {
    // Handle a command for a card with NAND memory, returning whether it was one
    uint32_t address = command >> 24;
    uint32_t end = nandBase + saveSize;
    bool window = (nandWindow >= nandBase && nandWindow < end);
    bool inWindow = (window && address >= nandWindow && address < nandWindow + 0x20000);

    switch (command >> 56) {
    case 0x81: // Write to the write buffer
        // This is sent 4 times, for 0x200 bytes each, and the address of the first is what counts
        cmdMode = CMD_NAND_WRITE;
        if (!(nandStatus & BIT(4)) || !window)
            nandWrite = 0;
        else if (!nandWrite && inWindow)
            nandWrite = address;
        return true;

    case 0x82: // Write the write buffer to NAND
        commitNand();
        return true;

    case 0x84: // Discard the write buffer
        nandWrite = nandWritePos = nandWriteLen = 0;
        return true;

    case 0x85: // Write enable
        if (nandWindow) {
            nandStatus |= BIT(4);
            nandWritePos = 0;
        }
        return true;

    case 0x87: // Write disable
        nandStatus &= ~BIT(4);
        return true;

    case 0x8B: // Select the ROM
        nandWindow = 0;
        return true;

    case 0x94: // Read the NAND ID
        cmdMode = CMD_NAND_ID;
        return true;

    case 0xB2: // Select a 128KB window of the writable part, which stays on the ROM for addresses before it
        if ((address & ~0x1FFFF) >= nandBase)
            nandWindow = address & ~0x1FFFF;
        return true;

    case 0xB7: // Read from the ROM or the selected window
        if (!nandWindow) {
            // The writable part reads as endless 0xFFs from the ROM
            return address >= nandBase && address < end;
        }
        if (inWindow) {
            cmdMode = CMD_NAND_READ;
            nandRead = address - nandBase;
        }
        return true;

    case 0xD6: // Read the status
        cmdMode = CMD_NAND_STATUS;
        return true;

    default:
        return false;
    }
}

void CartridgeNds::commitNand() {
    // Write the write buffer to NAND, unless it's for the read-only part
    uint32_t offset = nandWrite - nandBase;
    if (nandWrite && nandWriteLen && offset + 0x800 <= nandWritable) {
        mutex.lock();
        memcpy(&save[offset], nandBuffer, 0x800);

        // Write everything once a state changed what the file should have
        if (saveStale) {
            std::fill(dirtyPages.begin(), dirtyPages.end(), 0xFFFFFFFF);
            saveStale = false;
        }
        for (uint32_t i = offset / SAVE_PAGE; i <= (offset + 0x7FF) / SAVE_PAGE; i++)
            dirtyPages[i / 32] |= BIT(i % 32);
        saveDirty = true;
        mutex.unlock();
    }

    // Writing finishes by leaving write mode
    if (nandWrite && nandWriteLen) nandWrite = nandWritePos = nandWriteLen = 0;
    nandStatus &= ~BIT(4);
}

uint32_t CartridgeNds::readRomCtrl(bool cpu) {
    // Read from one of the ROMCTRL registers
    if (cpu == 0) checkWord();
    return romCtrl[cpu];
}

inline void CartridgeNds::nextWord(bool cpu) {
    // Mark the next word as not ready
    romCtrl[cpu] &= ~BIT(23);

    // Increment the read counter
    if ((readCount[cpu] += 4) == blockSize[cpu]) {
        // End the transfer when the block size has been reached
        romCtrl[cpu] &= ~BIT(31); // Block ready

        // Trigger a block ready IRQ if enabled
        if (auxSpiCnt[cpu] & BIT(14))
            core->interpreter[cpu].sendInterrupt(19);
    }
    else {
        // Schedule the next word to be ready
        scheduleWord(cpu);
    }
}

void CartridgeNds::writeRomDataIn(bool cpu, uint32_t mask, uint32_t value) {
    // Don't transfer unless the card is ready for a word and the transfer is a write
    if (cpu == 0) checkWord();
    if ((romCtrl[cpu] & (BIT(23) | BIT(30))) != (BIT(23) | BIT(30)))
        return;

    nextWord(cpu);
    if (cmdMode != CMD_NAND_WRITE || !nandWrite)
        return;

    // Add the word to the write buffer
    U32TO8(nandBuffer, nandWritePos, (U8TO32(nandBuffer, nandWritePos) & ~mask) | (value & mask));
    nandWritePos = (nandWritePos + 4) & 0x7FF;
    nandWriteLen = std::min(nandWriteLen + 4, 0x800U);
}

uint32_t CartridgeNds::readRomDataIn(bool cpu) {
    // Don't transfer if the word ready bit isn't set
    if (cpu == 0) checkWord();
    if (!(romCtrl[cpu] & BIT(23)))
        return 0;

    nextWord(cpu);
    if (staleTransfer & BIT(cpu)) {
        // The rest of a read from before a state was loaded
        staleTransfer &= ~BIT(cpu);
        loadTransfer(cpu);
    }

    // Return a value from the cart depending on the current command
    switch (cmdMode) {
    case CMD_HEADER:
        // Read the ROM header, repeated every 0x1000 bytes
        return U8TO32(rom, (readCount[cpu] - 4) & 0xFFF);

    case CMD_CHIP:
        // Read the chip ID, repeated every 4 bytes
        return chipId;

    case CMD_SECURE:
        // Encrypt the first 2KB of the secure area
        if (!romEncrypted && romAddrReal[cpu] == 0x4000 && readCount[cpu] <= 0x800) {
            // Supply the 'encryObj' string for the first 8 bytes (overwritten during decryption)
            uint64_t data = (readCount[cpu] <= 8) ? 0x6A624F7972636E65 :
                U8TO64(rom, (romAddrVirt[cpu] + readCount[cpu] - 4) & ~7);

            // Encrypt the data
            initKeycode(3);
            data = encrypt64(data);

            // Double-encrypt the 'encryObj' string
            if (readCount[cpu] <= 8) {
                initKeycode(2);
                data = encrypt64(data);
            }

            return data >> (((romAddrReal[cpu] + readCount[cpu]) & 4) ? 0 : 32);
        }

        // Read data from the selected secure area block
        return U8TO32(rom, romAddrVirt[cpu] + readCount[cpu] - 4);

    case CMD_DATA: {
        // Read ROM data from the given address
        // This command can't read the first 32KB of a ROM, so it redirects the address
        // Some games verify that the first 32KB are unreadable as an anti-piracy measure
        uint32_t address = romAddrVirt[cpu] + readCount[cpu] - 4;
        if (romAddrReal[cpu] + readCount[cpu] <= 0x8000) address = 0x8000 + (address & 0x1FF);
        if (address < uint32_t(romSize)) return U8TO32(rom, address);
        break;
    }

    case CMD_NAND_ID:
        // Read the NAND ID, which is zero after its first part
        return (readCount[cpu] <= sizeof(nandId)) ? U8TO32(nandId, readCount[cpu] - 4) : 0;

    case CMD_NAND_STATUS:
        // Read the status, repeated in every byte
        return nandStatus * 0x01010101;

    case CMD_NAND_READ: {
        // Read from the selected window, wrapping around within a 4KB page
        uint32_t data = 0;
        for (int i = 0; i < 4; i++) {
            uint32_t offset = (nandRead & ~0xFFF) | ((nandRead + readCount[cpu] - 4 + i) & 0xFFF);
            data |= save[offset] << (i * 8);
        }
        return data;
    }

    default:
        break;
    }

    // Default to endless 0xFFs if there's no actual data to read
    return 0xFFFFFFFF;
}

void CartridgeGba::saveState(FILE *file) {
    // Write state data to the file
    fwrite(&saveSize, sizeof(saveSize), 1, file);
    if (saveSize > 0) fwrite(save, 1, saveSize, file);
    fwrite(&eepromCount, sizeof(eepromCount), 1, file);
    fwrite(&eepromCmd, sizeof(eepromCmd), 1, file);
    fwrite(&eepromData, sizeof(eepromData), 1, file);
    fwrite(&eepromDone, sizeof(eepromDone), 1, file);
    fwrite(&flashCmd, sizeof(flashCmd), 1, file);
    fwrite(&bankSwap, sizeof(bankSwap), 1, file);
    fwrite(&flashErase, sizeof(flashErase), 1, file);
}

void CartridgeGba::loadState(FILE *file, uint32_t) {
    // Read state data from the file, making room for the state's save first, in case it's larger than the one loaded
    int size;
    fread(&size, sizeof(size), 1, file);
    if (size > 0 && size != saveSize) resizeSave(size, false);
    saveSize = size;
    if (saveSize > 0) fread(save, 1, saveSize, file);
    fread(&eepromCount, sizeof(eepromCount), 1, file);
    fread(&eepromCmd, sizeof(eepromCmd), 1, file);
    fread(&eepromData, sizeof(eepromData), 1, file);
    fread(&eepromDone, sizeof(eepromDone), 1, file);
    fread(&flashCmd, sizeof(flashCmd), 1, file);
    fread(&bankSwap, sizeof(bankSwap), 1, file);
    fread(&flashErase, sizeof(flashErase), 1, file);

    // Don't overwrite the save file right away; wait until it's modified
    saveDirty = false;
}

bool CartridgeGba::findString(std::string string) {
    // Scan a GBA ROM for a string and report if it was found
    for (int i = 0; i < romSize; i += 4) {
        bool found = true;

        for (size_t j = 0; j < string.length(); j++) {
            if (i + j >= size_t(romSize) || rom[i + j] != string[j]) {
                found = false;
                break;
            }
        }

        if (found)
            return true;
    }

    return false;
}

void CartridgeGba::allocPages() {
    // Allocate whole 4KB pages for the ROM, since they're mapped whole: reads past the end of one at the top of the heap
    // would crash, as MiGoomba's do when it looks for another game after the last one; they get 0xFFs, as unmapped ones do
    size_t size = (size_t(romSize) + 0xFFF) & ~size_t(0xFFF);
    freeRom(rom);
    rom = allocRom(size);
    romBufSize = rom ? size : 0;
    if (!rom) throw ERROR_MEMORY;
    memset(&rom[romSize], 0xFF, size - romSize);
}

bool CartridgeGba::loadGbRom() {
    // Check the header for the start of the Nintendo logo and a ROM size the GB emulator knows
    uint8_t header[0x150];
    readRomFile(romFile, header, 0, sizeof(header));
    if (header[0x104] != 0xCE || header[0x105] != 0xED || header[0x106] != 0x66 || header[0x107] != 0x66 ||
        header[0x148] > 8)
        return false;

    // The GB emulator finds the game right after itself, at the size its header gives, so pad or cut it to that
    size_t fileSize = romSize, gameSize = 0x8000 << header[0x148];
    romSize = gbEmulatorSize + gameSize;

    // It has no save type string to detect, so give it 64KB of SRAM, as on flash carts, where MiGoomba saves 32KB cart
    // RAM (Pokemon's) as the game writes it; with only 32KB, that's saved when its menu opens
    gbRom = true;
    if (saveSize == -1) resizeSave(0x10000, false);
    if (takeKeptRom()) return true;
    allocPages();
    memcpy(rom, gbEmulator, gbEmulatorSize);
    readRomFile(romFile, &rom[gbEmulatorSize], 0, std::min(fileSize, gameSize));
    if (fileSize < gameSize) memset(&rom[gbEmulatorSize + fileSize], 0, gameSize - fileSize);
    fclose(romFile);
    romFile = nullptr;
    setRomLoaded();
    return true;
}

bool CartridgeGba::loadRom() {
    // Set the valid GBA save sizes
    if (saveSizes.empty()) {
        saveSizes.push_back(0x00000); // None
        saveSizes.push_back(0x00200); // EEPROM 0.5KB
        saveSizes.push_back(0x02000); // EEPROM 8KB
        saveSizes.push_back(0x08000); // SRAM 32KB
        saveSizes.push_back(0x10000); // FLASH 64KB
        saveSizes.push_back(0x20000); // FLASH 128KB
    }

    // Load the ROM into memory, with the GB emulator ahead of Game Boy ROMs
    std::string path = getRomPath();
    std::string ext = path.substr(std::min(path.rfind('.'), path.size()));
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    if (!Cartridge::loadRom()) return false;
    if (gbEmulator && (ext == ".gb" || ext == ".gbc")) {
        if (!loadGbRom()) return false;
    }
    else if (!takeKeptRom()) {
        allocPages();
        loadRomSection(0, romSize);
        fclose(romFile);
        romFile = nullptr;
        setRomLoaded();
    }

    // Calculate the mask for ROM mirroring
    if (romSize > 0xAC && rom[0xAC] == 'F') { // NES classic
        // NES classic ROMs are mirrored based on their size
        for (romMask = 1; romMask < uint32_t(romSize); romMask <<= 1);
        romMask--;
    }
    else {
        // Most ROMs are only mirrored each 32MB wait state area
        romMask = 0x1FFFFFF;
    }

    // Detect if the cart has an RTC by searching for the relevant string
    // Pokemon hacks of the gen 3 games often add an RTC without the plain string, so enable it for those too (any region)
    // Goomba Color builds (GMBC) also use the RTC for MBC3 clocks, and only if it reads back as present
    std::string code = (romSize > 0xB0) ? std::string((char*)&rom[0xAC], 4) : "";
    std::string game = code.substr(0, 3);
    if (findString("SIIRTC_V") || game == "AXV" || game == "AXP" || game == "BPE" || game == "BPR" ||
        game == "BPG" || code == "GMBC")
        core->rtc.enableGpRtc();

    // Update the memory maps at the GBA ROM locations
    core->memory.updateMap9(0x08000000, 0x0A000000);
    core->memory.updateMap7(0x08000000, 0x0D000000);

    // If the save size is unknown, try to detect it
    if (saveSize == -1) {
        const std::string saveStrs[] = { "EEPROM_V", "SRAM_V", "FLASH_V", "FLASH512_V", "FLASH1M_V" };

        // Unlike the DS, a GBA cart's save type can be detected by searching for strings in the ROM
        // Search the ROM for a save string so a new save of that type can be created
        for (int i = 0; i < 5; i++) {
            if (!findString(saveStrs[i]))
                continue;

            // Create a new GBA save of the detected type
            switch (i) {
            case 0: // EEPROM
                // EEPROM can be either 0.5KB or 8KB, so it must be guessed based on how the game uses it
                return true;

            case 1: // SRAM 32KB
                LOG_INFO("Detected SRAM 32KB save type\n");
                resizeSave(0x8000, false);
                return true;

            case 2: case 3: // FLASH 64KB
                LOG_INFO("Detected FLASH 64KB save type\n");
                resizeSave(0x10000, false);
                return true;

            case 4: // FLASH 128KB
                LOG_INFO("Detected FLASH 128KB save type\n");
                resizeSave(0x20000, false);
                return true;
            }
        }
    }
    return true;
}

uint8_t CartridgeGba::eepromRead() {
    if (saveSize == -1) {
        // Detect the save size based on how many command bits were sent before reading
        if (eepromCount == 9) {
            LOG_INFO("Detected EEPROM 0.5KB save type\n");
            resizeSave(0x200, false);
        }
        else {
            LOG_INFO("Detected EEPROM 8KB save type\n");
            resizeSave(0x2000, false);
        }
    }

    // EEPROM 0.5KB uses 8-bit commands, and EEPROM 8KB uses 16-bit commands
    uint8_t length = (saveSize == 0x200) ? 8 : 16;

    if (((eepromCmd & 0xC000) >> 14) == 0x3 && eepromCount >= length + 1) { // Read
        if (++eepromCount >= length + 6) {
            // Read the data bits, MSB first
            int bit = 63 - (eepromCount - (length + 6));
            uint16_t addr = (saveSize == 0x200) ? ((eepromCmd & 0x3F00) >> 8) : (eepromCmd & 0x03FF);
            uint8_t value = (save[addr * 8 + bit / 8] & BIT(bit % 8)) >> (bit % 8);

            // Reset the transfer at the end
            if (eepromCount >= length + 69) {
                eepromCount = 0;
                eepromCmd = 0;
                eepromData = 0;
            }

            return value;
        }
    }
    else if (eepromDone) {
        // Signal that a write has finished
        return 1;
    }

    return 0;
}

void CartridgeGba::eepromWrite(uint8_t value) {
    eepromDone = false;

    // EEPROM 0.5KB uses 8-bit commands, and EEPROM 8KB uses 16-bit commands
    uint8_t length = (saveSize == 0x200) ? 8 : 16;

    if (eepromCount < length) {
        // Get the command bits
        eepromCmd |= (value & BIT(0)) << (16 - ++eepromCount);
    }
    else if (((eepromCmd & 0xC000) >> 14) == 0x3) { // Read
        // Accept the last bit to finish the read command
        if (eepromCount < length + 1)
            eepromCount++;
    }
    else if (((eepromCmd & 0xC000) >> 14) == 0x2) { // Write
        // Get the data bits, MSB first
        if (++eepromCount <= length + 64)
            eepromData |= (uint64_t)(value & BIT(0)) << (length + 64 - eepromCount);

        if (eepromCount >= length + 65) {
            // Games will probably read first, so the save size can be detected from that
            // If something decides to write first, it becomes a lot harder to detect the size
            // In this case, just assume EEPROM 8KB and create an empty save
            if (saveSize == -1) {
                LOG_INFO("Detected EEPROM 8KB save type\n");
                resizeSave(0x2000, false);
            }

            // Write the data after all the bits have been received
            mutex.lock();
            uint16_t addr = (saveSize == 0x200) ? ((eepromCmd & 0x3F00) >> 8) : (eepromCmd & 0x03FF);
            for (unsigned int i = 0; i < 8; i++)
                save[addr * 8 + i] = eepromData >> (i * 8);
            saveDirty = true;
            mutex.unlock();

            // Reset the transfer
            eepromCount = 0;
            eepromCmd = 0;
            eepromData = 0;
            eepromDone = true;
        }
    }
}

uint8_t CartridgeGba::sramRead(uint32_t address) {
    // Read GB emulator SRAM, mirrored like the real thing, which MiGoomba checks to tell 32KB from 64KB
    if (gbRom && (saveSize == 0x8000 || saveSize == 0x10000))
        return save[address & (saveSize - 1)];

    if (saveSize == 0x8000 && address < 0xE008000) { // SRAM
        // Read a single byte because the data bus is only 8 bits
        return save[address - 0xE000000];
    }
    else if ((saveSize == 0x10000 || saveSize == 0x20000) && address < 0xE010000) { // FLASH
        // Run a FLASH command
        if (flashCmd == 0x90 && address == 0xE000000) {
            // Read the chip manufacturer ID
            return 0xC2;
        }
        else if (flashCmd == 0x90 && address == 0xE000001) {
            // Read the chip device ID
            return (saveSize == 0x10000) ? 0x1C : 0x09;
        }
        else {
            // Read a single byte
            if (bankSwap) address += 0x10000;
            return save[address - 0xE000000];
        }
    }

    return 0xFF;
}

void CartridgeGba::sramWrite(uint32_t address, uint8_t value) {
    if (gbRom && (saveSize == 0x8000 || saveSize == 0x10000)) {
        // Write GB emulator SRAM, mirrored
        mutex.lock();
        save[address & (saveSize - 1)] = value;
        saveDirty = true;
        mutex.unlock();
        return;
    }

    if (saveSize == 0x8000 && address < 0xE008000) { // SRAM
        // Write a single byte because the data bus is only 8 bits
        mutex.lock();
        save[address - 0xE000000] = value;
        saveDirty = true;
        mutex.unlock();
    }
    else if ((saveSize == 0x10000 || saveSize == 0x20000) && address < 0xE010000) { // FLASH
        // Run a FLASH command
        if (flashCmd == 0xA0) {
            // Write a single byte
            if (bankSwap) address += 0x10000;
            mutex.lock();
            save[address - 0xE000000] = value;
            saveDirty = true;
            mutex.unlock();
            flashCmd = 0xF0;
        }
        else if (flashErase && (address & ~0x000F000) == 0xE000000 && (value & 0xFF) == 0x30) {
            // Erase a sector
            if (bankSwap) address += 0x10000;
            mutex.lock();
            memset(&save[address - 0xE000000], 0xFF, 0x1000 * sizeof(uint8_t));
            saveDirty = true;
            mutex.unlock();
            flashErase = false;
        }
        else if (saveSize == 0x20000 && flashCmd == 0xB0 && address == 0xE000000) {
            // Swap the ROM banks on 128KB carts
            bankSwap = value;
            flashCmd = 0xF0;
        }
        else if (address == 0xE005555) {
            // Write the FLASH command byte
            flashCmd = value;

            // Handle erase commands
            if (flashCmd == 0x80) {
                flashErase = true;
            }
            else if (flashCmd != 0xAA) {
                flashErase = false;
            }
            else if (flashErase && flashCmd == 0x10) {
                mutex.lock();
                memset(save, 0xFF, saveSize * sizeof(uint8_t));
                saveDirty = true;
                mutex.unlock();
            }
        }
    }
}
