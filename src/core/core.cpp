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

#include <cstdio>
#include <algorithm>
#include <cstring>
#include <thread>

#include "core.h"
#include "emu_profile.h"

#ifdef HEARTBEAT
volatile uint32_t Heartbeat::values[HB_COUNT];
#endif

#ifdef PROFILE_EMU
uint64_t EmuProfile::ticks[EP_COUNT];
uint64_t EmuProfile::taskTicks[64];
uint32_t EmuProfile::counts[EC_COUNT];
uint64_t EmuProfile::renderTicks[4][RP_COUNT];
uint64_t EmuProfile::pixelTicks[3][PX_COUNT];
#endif

#if defined(PROFILE_EMU) && defined(HEARTBEAT)
EmuFrameRecord EmuProfile::records[RECORDS];
volatile uint32_t EmuProfile::recordCount = 0;

Draw2DTimes EmuProfile::draw2D[2];
uint32_t EmuProfile::frameStart = 0, EmuProfile::reachedMiddle = 0, EmuProfile::reachedEnd = 0;
uint16_t EmuProfile::emuLine[193];

uint32_t EmuProfile::sinceFrameStart(uint32_t time) {
    return OSTicksToMicroseconds(uint32_t(time - frameStart));
}

void EmuProfile::drawn2D(int engine, bool away, uint32_t start, uint32_t waited3D, int line) {
    // Add a finished scanline to its engine's times, leaving out time spent waiting for 3D
    uint32_t end = OSGetSystemTick();
    uint32_t total = OSTicksToMicroseconds(uint32_t(end - start));
    uint32_t net = total - std::min(total, waited3D);
    Draw2DTimes &times = draw2D[engine];
    if (!times.firstEnd) {
        times.firstStart = sinceFrameStart(start);
        times.firstEnd = sinceFrameStart(end);
    }
    times.lastEnd = sinceFrameStart(end);
    times.busy += net;
    if (net > 150) {
        times.longTime += net;
        times.longLines++;
    }
    if (away) times.awayLines++;
    if (line >= 0 && line < 192) {
        times.lineDone[line] = std::min<uint32_t>(times.lastEnd, 0xFFFF);
        times.lineWait3D[line] = std::min<uint32_t>(waited3D, 0xFFFF);
    }
}

void EmuProfile::recordFrame(uint32_t frame, uint32_t ringLevel, bool ringLow) {
    // Record what the emulator thread did since the last frame, from the differences in the totals
    static uint64_t lastTicks[EP_COUNT];
    static uint64_t lastTasks[64];
    static uint32_t lastCounts[EC_COUNT], lastHb[4];
    static OSTick lastTime = OSGetSystemTick();
    OSTick time = OSGetSystemTick();
    EmuFrameRecord &record = records[recordCount % RECORDS];
    record.frame = frame;
    record.draw2D[0] = draw2D[0];
    record.draw2D[1] = draw2D[1];
    record.reachedMiddle = reachedMiddle;
    record.reachedEnd = reachedEnd;
    memcpy(record.emuLine, emuLine, sizeof(emuLine));
    record.ringLevel = ringLevel;
    record.ringLow = ringLow;
    for (int i = 0; i < 64; i++) {
        record.taskTime[i] = OSTicksToMicroseconds(taskTicks[i] - lastTasks[i]);
        lastTasks[i] = taskTicks[i];
    }
    record.wall = OSTicksToMicroseconds(uint32_t(time - lastTime));
    lastTime = time;
    for (int i = 0; i < EP_COUNT; i++) {
        uint64_t t = ticks[i];
        record.ticks[i] = OSTicksToMicroseconds(t - lastTicks[i]);
        lastTicks[i] = t;
    }
    for (int i = 0; i < EC_COUNT; i++) {
        record.counts[i] = counts[i] - lastCounts[i];
        lastCounts[i] = counts[i];
    }
#ifdef TRACE_GPU_PRIOR
    // Debug: with GPU_TIMELINE, record how long the GPU took to finish work queued before each 3D frame as its build time
    const HeartbeatSlot slots[4] = { HB_GPU_FRAMES, HB_GPU_PRIOR_US, HB_GPU_DRAW_US, HB_3D_WAIT_US };
#else
    const HeartbeatSlot slots[4] = { HB_GPU_FRAMES, HB_GPU_BUILD_US, HB_GPU_DRAW_US, HB_3D_WAIT_US };
#endif
    uint32_t *values[4] = { &record.gpuFrames, &record.gpuBuild, &record.gpuDraw, &record.wait3D };
    for (int i = 0; i < 4; i++) {
        uint32_t value = Heartbeat::values[slots[i]];
        *values[i] = value - lastHb[i];
        lastHb[i] = value;
    }
    __sync_synchronize();
    recordCount = recordCount + 1;
}

uint32_t EmuProfile::traceWords[TRACE_WORDS];
volatile uint32_t EmuProfile::traceHead = 0;

void EmuProfile::traceBlock(int type, bool arm7, uint32_t key, const void *start, const void *end,
    const uint32_t *opcodes, uint32_t count) {
    // Append an entry, publishing it only once it's complete
    uint32_t head = traceHead;
    uint32_t header[5] = { (uint32_t(type) << 24) | (uint32_t(arm7) << 16) | count, recordCount, key,
        uint32_t(uintptr_t(start)), uint32_t(uintptr_t(end)) };
    for (int i = 0; i < 5; i++)
        traceWords[head++ % TRACE_WORDS] = header[i];
    for (uint32_t i = 0; i < count; i++)
        traceWords[head++ % TRACE_WORDS] = opcodes[i];
    __sync_synchronize();
    traceHead = head;
}
#endif

Core::Core(std::string ndsRom, std::string gbaRom, int id, int ndsRomFd, int gbaRomFd,
    int ndsSaveFd, int gbaSaveFd, int ndsStateFd, int gbaStateFd, int ndsCheatFd):
        id(id), actionReplay(this), aes(this), cartridgeGba(this), cartridgeNds(this), cp15(this), divSqrt(this), dldi(
        this), dma { Dma(this, 0), Dma(this, 1) }, gpu(this), gpu2D { Gpu2D(this, 0), Gpu2D(this, 1) }, gpu3D(this),
        gpu3DRenderer(this), gbaSerial(this), hleBios { HleBios(this, 0, HleBios::swiTable9), HleBios(this, 1, HleBios::
        swiTable7), HleBios(this, 1, HleBios::swiTableGba) }, i2c(this), input(this), interpreter { Interpreter(
        this, 0), Interpreter(this, 1) }, ipc(this), jit(this, 0), jit7(this, 1), memory(this), ndma { Ndma(this, 0), Ndma(this, 1) }, rtc(this),
        saveStates(this), sdMmc(this, false), sdio(this, true), slot2(this), dsiWifi(this), dsiMic(this), dsiGpio(this), dsiCamera(this), dsiWareNand(this), dsiDsp(this), spi(this), spu(this), timers { Timers(this, 0), Timers(this, 1) }, wifi(this) {
    // Set DSi mode and direct boot now and ignore changes to them later; DSi-only titles (unit code 3) run in DSi mode
    // whatever the setting, and DSiWare (title ID bit 2 at 234h) starts directly, since the DSi menu can't launch it
    dsiMode = Settings::dsiMode;
    directBoot = Settings::directBoot;

    // The DSi has no GBA slot and its menu can't start GBA games, or Game Boy ones in MiGoomba, so without direct boot
    // they start from the DS firmware instead
    if (!directBoot && ndsRom == "" && ndsRomFd == -1 && (gbaRom != "" || gbaRomFd != -1))
        dsiMode = false;

    if (ndsRom != "") {
        uint8_t header[0x238] = {};
        std::lock_guard<FileLock> guard(fileLock());
        if (FILE *file = fopen(ndsRom.c_str(), "rb")) {
            fread(header, sizeof(uint8_t), sizeof(header), file);
            fclose(file);
        }
        if (header[0x12] == 0x03) {
            dsiMode = true;
            if (header[0x234] & BIT(2)) directBoot = true;
        }

        // DSiWare is only installed when booted directly, so the DSi menu after a reset starts without it
        if (header[0x234] & BIT(2)) {
            if (resetRam.empty())
                dsiWareTitle = U8TO64(header, 0x230);
            else
                ndsRom = "";
        }
    }

    // A reset that asked for the DSi menu starts there, with the main RAM and MCU boot flag it left, once
    memory.allocRam(dsiMode || !resetRam.empty());
    if (!resetRam.empty()) {
        dsiMode = true;
        directBoot = false;
        memcpy(memory.mainRam(), resetRam.data(), std::min<size_t>(resetRam.size(), memory.mainRamSize()));
        i2c.setBootFlag(resetBootFlag);
        std::vector<uint8_t>().swap(resetRam);
    }
    memory.updateDsiTiming();
    updateRun();

    // Try to load BIOS and firmware; require DS files when not direct booting
    bool req = !directBoot || dsiMode || (ndsRom == "" && gbaRom == "" && ndsRomFd == -1 && gbaRomFd == -1);
    if (!memory.loadBios9() && req) throw dsiMode ? ERROR_DSI_BIOS : ERROR_NDS_BIOS;
    if (!memory.loadBios7() && req) throw dsiMode ? ERROR_DSI_BIOS : ERROR_NDS_BIOS;
    if (!spi.loadFirmware() && req) throw dsiMode ? ERROR_DSI_FIRM : ERROR_NDS_FIRM;
    realGbaBios = memory.loadGbaBios();
    if (dsiMode) dsiWifi.reset();

    // Define the tasks that can be scheduled
    tasks[UPDATE_RUN] = std::bind(&Core::updateRun, this);
    tasks[RESET_CYCLES] = std::bind(&Core::resetCycles, this);
    tasks[CART9_WORD_READY] = std::bind(&CartridgeNds::wordReady, &cartridgeNds, 0);
    tasks[CART7_WORD_READY] = std::bind(&CartridgeNds::wordReady, &cartridgeNds, 1);
    tasks[DMA9_TRANSFER0] = std::bind(&Dma::transfer, &dma[0], 0);
    tasks[DMA9_TRANSFER1] = std::bind(&Dma::transfer, &dma[0], 1);
    tasks[DMA9_TRANSFER2] = std::bind(&Dma::transfer, &dma[0], 2);
    tasks[DMA9_TRANSFER3] = std::bind(&Dma::transfer, &dma[0], 3);
    tasks[DMA7_TRANSFER0] = std::bind(&Dma::transfer, &dma[1], 0);
    tasks[DMA7_TRANSFER1] = std::bind(&Dma::transfer, &dma[1], 1);
    tasks[DMA7_TRANSFER2] = std::bind(&Dma::transfer, &dma[1], 2);
    tasks[DMA7_TRANSFER3] = std::bind(&Dma::transfer, &dma[1], 3);
    tasks[NDS_SCANLINE256] = std::bind(&Gpu::scanline256, &gpu);
    tasks[NDS_SCANLINE355] = std::bind(&Gpu::scanline355, &gpu);
    tasks[GBA_SCANLINE240] = std::bind(&Gpu::gbaScanline240, &gpu);
    tasks[GBA_SCANLINE308] = std::bind(&Gpu::gbaScanline308, &gpu);
    tasks[GPU3D_COMMANDS] = std::bind(&Gpu3D::runCommands, &gpu3D);
    tasks[ARM9_INTERRUPT] = std::bind(&Interpreter::interrupt, &interpreter[0]);
    tasks[ARM7_INTERRUPT] = std::bind(&Interpreter::interrupt, &interpreter[1]);
    tasks[NDS_SPU_SAMPLE] = std::bind(&Spu::runSamples, &spu);
    tasks[GBA_SPU_SAMPLE] = std::bind(&Spu::runGbaSample, &spu);
    tasks[GBA_SERIAL_DONE] = std::bind(&GbaSerial::finishTransfer, &gbaSerial);
    tasks[TIMER9_OVERFLOW0] = std::bind(&Timers::overflow, &timers[0], 0);
    tasks[TIMER9_OVERFLOW1] = std::bind(&Timers::overflow, &timers[0], 1);
    tasks[TIMER9_OVERFLOW2] = std::bind(&Timers::overflow, &timers[0], 2);
    tasks[TIMER9_OVERFLOW3] = std::bind(&Timers::overflow, &timers[0], 3);
    tasks[TIMER7_OVERFLOW0] = std::bind(&Timers::overflow, &timers[1], 0);
    tasks[TIMER7_OVERFLOW1] = std::bind(&Timers::overflow, &timers[1], 1);
    tasks[TIMER7_OVERFLOW2] = std::bind(&Timers::overflow, &timers[1], 2);
    tasks[TIMER7_OVERFLOW3] = std::bind(&Timers::overflow, &timers[1], 3);
    tasks[WIFI_COUNT_MS] = std::bind(&Wifi::countMs, &wifi);
    tasks[WIFI_TRANS_REPLY] = std::bind(&Wifi::transmitPacket, &wifi, CMD_REPLY);
    tasks[WIFI_TRANS_ACK] = std::bind(&Wifi::transmitPacket, &wifi, CMD_ACK);
    tasks[AES_UPDATE] = std::bind(&Aes::update, &aes);
    tasks[NDMA9_UPDATE] = std::bind(&Ndma::update, &ndma[0]);
    tasks[NDMA7_UPDATE] = std::bind(&Ndma::update, &ndma[1]);
    tasks[SDMMC_READ_BLOCK] = std::bind(&SdMmc::readBlock, &sdMmc);
    tasks[SDMMC_WRITE_BLOCK] = std::bind(&SdMmc::writeBlock, &sdMmc);
    tasks[SDIO_READ_BLOCK] = std::bind(&SdMmc::readBlock, &sdio);
    tasks[SDIO_WRITE_BLOCK] = std::bind(&SdMmc::writeBlock, &sdio);
    tasks[CARD_POWER_OFF] = std::bind(&Memory::cardPowerOff, &memory);
    tasks[RTC_TICK] = std::bind(&Rtc::tick, &rtc);
    tasks[MIC_UPDATE] = std::bind(&DsiMic::update, &dsiMic);
    tasks[SDMMC_CARD_DETECT] = std::bind(&SdMmc::detectCard, &sdMmc);
    tasks[SDMMC_FLUSH] = std::bind(&SdMmc::flush, &sdMmc);
    tasks[CAM_FRAME] = std::bind(&DsiCamera::frameStart, &dsiCamera);
    tasks[CAM_LINE] = std::bind(&DsiCamera::transferLine, &dsiCamera);
    tasks[DSP_UPDATE] = std::bind(&DsiDsp::update, &dsiDsp);
    tasks[DSP_HLE_FINISH] = std::bind(&DsiDsp::finishHle, &dsiDsp);
    tasks[ARM7_VCOUNT_WAKE] = std::bind(&Memory::endVCountWait, &memory);
    tasks[ENTER_GBA_MODE] = [this] {
        // The run loop removes the first event after a task, and entering GBA mode replaces them all, so give it one
        // that does nothing new to remove
        enterGbaMode();
        schedule(UPDATE_RUN, 0);
    };

    // Schedule initial tasks for NDS mode
    schedule(RESET_CYCLES, 0x7FFFFFFF);
    schedule(NDS_SCANLINE256, 256 * 6);
    schedule(NDS_SCANLINE355, 355 * 6);
    schedule(NDS_SPU_SAMPLE, SPU_BATCH * 512 * 2);

    // Initialize memory maps and anything else that needs it
    memory.updateMap9(0x00000000, 0xFFFFFFFF);
    memory.updateMap7(0x00000000, 0xFFFFFFFF);
    interpreter[0].init();
    interpreter[1].init();
    gpu.init();

    // HLE boot stage 1 in DSi mode since it's not easily dumpable
    if (dsiMode) {
        // Read the stage 2 header
        uint8_t header[0x200];
        FILE *nand = fopen(Settings::dsiNandPath.c_str(), "rb");
        if (!nand) throw ERROR_DSI_NAND;
        fseek(nand, 0x200, SEEK_SET);
        fread(header, sizeof(uint8_t), 0x200, nand);

        // Apply the header's WRAM mappings
        memory.writeWramCnt(header[0x1AF]);
        for (int i = 0; i < 4; i++) {
            memory.writeMbk1(i, header[0x180 + i]);
            memory.writeMbk23(i + 0, header[0x184 + i]);
            memory.writeMbk23(i + 4, header[0x188 + i]);
            memory.writeMbk45(i + 0, header[0x18C + i]);
            memory.writeMbk45(i + 4, header[0x190 + i]);
            if (i >= 2) continue;
            memory.writeMbk6(i, -1, U8TO32(header, 0x194 + i * 0xC));
            memory.writeMbk7(i, -1, U8TO32(header, 0x198 + i * 0xC));
            memory.writeMbk8(i, -1, U8TO32(header, 0x19C + i * 0xC));
        }

        // Normally, a Y-key is extracted from an RSA block and used to generate the final key
        // Just hardcode the result here instead, to avoid needing the RSA key
        aes.writeKey(0, 0, -1, 0x8080EE98);
        aes.writeKey(0, 1, -1, 0xF6B46C00);
        aes.writeKey(0, 2, -1, 0x626EC23A);
        aes.writeKey(0, 3, -1, 0xAD34ECF9);

        // Extract ARM9 code details and load the code itself
        uint32_t offset9 = U8TO32(header, 0x20);
        uint32_t size9 = U8TO32(header, 0x24);
        uint32_t entry9 = interpreter[0].entryAddr = U8TO32(header, 0x28);
        uint32_t align9 = U8TO32(header, 0x2C);
        uint8_t *code9 = new uint8_t[size9];
        fseek(nand, offset9, SEEK_SET);
        fread(code9, sizeof(uint8_t), size9, nand);

        // Configure AES for CTR decryption with IV based on aligned ARM9 code size
        aes.writeBlkcnt(-1, size9 << 12);
        aes.writeIv(0, -1, align9);
        aes.writeIv(1, -1, -align9);
        aes.writeIv(2, -1, ~align9);
        aes.writeIv(3, -1, 0);
        aes.writeCnt(-1, 0xA000C000);

        // Send ARM9 code through the AES engine and write it to memory
        for (int i = 0; uint32_t(i) < size9 / 64; i++) {
            for (int j = 0; j < 64; j += 4)
                aes.writeWrfifo(-1, U8TO32(code9, i * 64 + j));
            aes.update();
            for (int j = 0; j < 64; j += 4)
                memory.write<uint32_t>(0, entry9 + i * 64 + j, aes.readRdfifo());
            aes.update();
        }

        // Reset the AES FIFO
        aes.writeCnt(-1, 0xC00);

        // Extract ARM7 code details and load the code itself
        uint32_t offset7 = U8TO32(header, 0x30);
        uint32_t size7 = U8TO32(header, 0x34);
        uint32_t entry7 = interpreter[1].entryAddr = U8TO32(header, 0x38);
        uint32_t align7 = U8TO32(header, 0x3C);
        uint8_t *code7 = new uint8_t[size7];
        fseek(nand, offset7, SEEK_SET);
        fread(code7, sizeof(uint8_t), size7, nand);

        // Configure AES for CTR decryption with IV based on aligned ARM7 code size
        aes.writeBlkcnt(-1, size7 << 12);
        aes.writeIv(0, -1, align7);
        aes.writeIv(1, -1, -align7);
        aes.writeIv(2, -1, ~align7);
        aes.writeIv(3, -1, 0);
        aes.writeCnt(-1, 0xA000C000);

        // Send ARM7 code through the AES engine and write it to memory
        for (int i = 0; uint32_t(i) < size7 / 64; i++) {
            for (int j = 0; j < 64; j += 4)
                aes.writeWrfifo(-1, U8TO32(code7, i * 64 + j));
            aes.update();
            for (int j = 0; j < 64; j += 4)
                memory.write<uint32_t>(1, entry7 + i * 64 + j, aes.readRdfifo());
            aes.update();
        }

        // Clean up what was used
        delete[] code9;
        delete[] code7;
        fclose(nand);

        // Map Instruction TCM to its entire available space
        cp15.write(1, 0, 0, 0x0005707D); // Control
        cp15.write(9, 1, 1, 0x00000020); // ITCM size

        // Copy some keys from BIOS9 to ITCM
        for (int i = 0; i < 0x400; i += 4)
            memory.write<uint32_t>(0, 0x1FFC400 + i, memory.read<uint32_t>(0, 0xFFFF87F4 + i));
        for (int i = 0; i < 0x80; i += 4)
            memory.write<uint32_t>(0, 0x1FFC800 + i, memory.read<uint32_t>(0, 0xFFFF9920 + i));
        for (int i = 0; i < 0x1048; i += 4)
            memory.write<uint32_t>(0, 0x1FFC894 + i, memory.read<uint32_t>(0, 0xFFFF99A0 + i));
        for (int i = 0; i < 0x1048; i += 4)
            memory.write<uint32_t>(0, 0x1FFD8DC + i, memory.read<uint32_t>(0, 0xFFFFA9E8 + i));

        // Copy some keys from BIOS7 to WRAM
        for (int i = 0; i < 0x200; i += 4)
            memory.write<uint32_t>(1, 0x3FFC400 + i, memory.read<uint32_t>(1, 0x8188 + i));
        for (int i = 0; i < 0x40; i += 4)
            memory.write<uint32_t>(1, 0x3FFC600 + i, memory.read<uint32_t>(1, 0xB5D8 + i));
        for (int i = 0; i < 0x1048; i += 4)
            memory.write<uint32_t>(1, 0x3FFC654 + i, memory.read<uint32_t>(1, 0xC6D0 + i));
        for (int i = 0; i < 0x1048; i += 4)
            memory.write<uint32_t>(1, 0x3FFD69C + i, memory.read<uint32_t>(1, 0xD718 + i));

        // Start the cameras' frames
        dsiCamera.start();

        // Initialize SD/MMC and fill in the info struct
        uint32_t *mmcCid = sdMmc.init();
        for (int i = 0; i < 0x10; i += 4)
            memory.write<uint32_t>(1, 0x3FFE6E4 + i, mmcCid[i / 4]);

        // Initialize string-based AES slot 0 key X values
        aes.writeKeyx(0, 0, -1, 0x746E694E); // "Nint"
        aes.writeKeyx(0, 1, -1, 0x6F646E65); // "endo"

        // Initialize console-based AES slot 1 key X values
        aes.writeKeyx(1, 0, -1, 0x4E00004A);
        aes.writeKeyx(1, 1, -1, 0x4A00004E);
        aes.writeKeyx(1, 2, -1, sdMmc.readConsoleId(1) ^ 0xC80C4B72);
        aes.writeKeyx(1, 3, -1, sdMmc.readConsoleId(0));

        // Initialize string-based AES slot 2 key X values
        aes.writeKeyx(2, 0, -1, 0x746E694E); // "Nint"
        aes.writeKeyx(2, 1, -1, 0x6F646E65); // "endo"
        aes.writeKeyx(2, 2, -1, 0x00534420); // " DS"

        // Initialize console-based AES slot 3 key X/Y values
        aes.writeKeyx(3, 0, -1, sdMmc.readConsoleId(0));
        aes.writeKeyx(3, 1, -1, sdMmc.readConsoleId(0) ^ 0x24EE6906);
        aes.writeKeyx(3, 2, -1, sdMmc.readConsoleId(1) ^ 0xE65B601D);
        aes.writeKeyx(3, 3, -1, sdMmc.readConsoleId(1));
        aes.writeKeyy(3, 0, -1, 0x0AB9DC76);
        aes.writeKeyy(3, 1, -1, 0xBD4DC4D3);
        aes.writeKeyy(3, 2, -1, 0x202DDD1D);

        interpreter[0].directBoot();
        interpreter[1].directBoot();
    }

    if (gbaRom != "" || gbaRomFd != -1) {
        // Load a GBA ROM
        if (!cartridgeGba.setRom(gbaRom, gbaRomFd, gbaSaveFd, gbaStateFd, -1))
            throw ERROR_ROM;

        // Enable GBA mode right away if direct boot is enabled
        if (directBoot && ndsRom == "" && ndsRomFd == -1) {
            memory.write<uint16_t>(0, 0x4000304, 0x8003); // POWCNT1
            enterGbaMode();
        }
    }

    if (ndsRom != "" || ndsRomFd != -1) {
        // Load an NDS ROM
        if (!cartridgeNds.setRom(ndsRom, ndsRomFd, ndsSaveFd, ndsStateFd, ndsCheatFd))
            throw ERROR_ROM;
        updateRun(); // The ROM can set the ARM9's speed, see CartridgeNds::loadRom

        // Load cheats if any exist
        actionReplay.loadCheats();

        // Prepare to boot the NDS ROM directly if direct boot is enabled
        if (directBoot) {
            // Set some registers as the BIOS/firmware would
            cp15.write(1, 0, 0, 0x0005707D); // CP15 Control
            cp15.write(9, 1, 0, 0x0300000A); // Data TCM base/size
            cp15.write(9, 1, 1, 0x00000020); // Instruction TCM size
            memory.write<uint8_t>(0, 0x4000247, 0x03); // WRAMCNT
            memory.write<uint8_t>(0, 0x4000300, 0x01); // POSTFLG (ARM9)
            memory.write<uint8_t>(1, 0x4000300, 0x01); // POSTFLG (ARM7)
            memory.write<uint16_t>(0, 0x4000304, 0x0001); // POWCNT1
            memory.write<uint16_t>(1, 0x4000504, 0x0200); // SOUNDBIAS
            if (dsiMode) {
                // Set sound and the GPIO pins as the DSi menu leaves them for DS and DSi titles alike; nothing emulated
                // acts on these values, so they only change what software reads back
                memory.write<uint16_t>(1, 0x4004700, 0x800F); // SNDEXCNT, all DS sound
                memory.write<uint16_t>(1, 0x4004C00, 0x80D7); // GPIO_DATA and GPIO_DIR, GPIO33[3] an output
                memory.write<uint16_t>(1, 0x4004C02, 0x4000); // GPIO_IEDGE and GPIO_IE, GPIO33[2] interrupting
                memory.write<uint16_t>(1, 0x4004C04, 0x0100); // GPIO_WIFI, DS Wi-Fi mode
            }

            cartridgeNds.directBoot();

            // Set some memory values as the BIOS/firmware would, once main RAM is the size the title gets
            memory.write<uint32_t>(0, 0x2FFF800, cartridgeNds.getChipId()); // Chip ID 1
            memory.write<uint32_t>(0, 0x2FFF804, cartridgeNds.getChipId()); // Chip ID 2
            memory.write<uint16_t>(0, 0x2FFF850, 0x5835); // ARM7 BIOS CRC
            memory.write<uint16_t>(0, 0x2FFF880, 0x0007); // Message from ARM9 to ARM7
            memory.write<uint16_t>(0, 0x2FFF884, 0x0006); // ARM7 boot task
            memory.write<uint32_t>(0, 0x2FFFC00, cartridgeNds.getChipId()); // Copy of chip ID 1
            memory.write<uint32_t>(0, 0x2FFFC04, cartridgeNds.getChipId()); // Copy of chip ID 2
            memory.write<uint16_t>(0, 0x2FFFC10, 0x5835); // Copy of ARM7 BIOS CRC
            // Boot indicator: 1 for a card, 3 for DSiWare as the DSi menu leaves it for titles launched from the NAND; the
            // SDK checks for 3 before opening the title's banner.sav, and titles that have one need it
            memory.write<uint16_t>(0, 0x2FFFC40, dsiWareNand.active() ? 0x0003 : 0x0001);

            interpreter[0].directBoot();
            interpreter[1].directBoot();
            spi.directBoot();
        }
    }

    // Fill the GBA slot with an accessory, or look for extras on the GBA ROM's cart
    slot2.init();

    // Run code with the JIT if enabled
    jit.enable(Settings::jit);
    jit7.enable(Settings::jit);

    // Let the core run
    running.store(true);
}

std::vector<uint8_t> Core::resetRam;
uint8_t Core::resetBootFlag = 0;

bool Core::keepResetRam() {
    // Check the launcher parameters left in main RAM when the DSi asked to be reset, as GBATEK describes them: "TLNC",
    // the data's length and CRC16, the caller's and the target's title IDs, then flags with bit 0 set when valid
    // DSi Sound's way back to the menu leaves a target of 0 and flags 13h; a reset without them, like Brain Age Express
    // restarting itself after picking a language, starts the same title over as before
    uint8_t *param = &memory.mainRam()[0x300];
    if (!dsiMode || gbaMode || memcmp(param, "TLNC", 4) || param[5] < 0x12 || param[5] > 0x18 ||
        Spi::crc16(0xFFFF, &param[8], param[5]) != U8TO16(param, 6) || !(param[0x18] & BIT(0)))
        return false;

    // Directly booted DSiWare restarting itself does so directly, since the DSi menu doesn't have it
    uint64_t target = U8TO64(param, 0x10);
    if (target && target == dsiWareTitle)
        return false;

    // Keep main RAM and the MCU's boot flag for the DSi menu to start with, as a reset leaves them
    resetRam.assign(memory.mainRam(), memory.mainRam() + memory.mainRamSize());
    resetBootFlag = i2c.bootFlag();
    return true;
}

void Core::saveState(FILE *file) {
    // Write state data to the file
    fwrite(&dsiMode, sizeof(dsiMode), 1, file);
    fwrite(&gbaMode, sizeof(gbaMode), 1, file);
    fwrite(&globalCycles, sizeof(globalCycles), 1, file);

    // Parse the scheduler and save its events
    uint32_t count = events.size();
    fwrite(&count, sizeof(count), 1, file);
    for (uint32_t i = 0; i < count; i++)
        fwrite(&events[i], sizeof(events[i]), 1, file);
}

void Core::loadState(FILE *file, uint32_t) {
    // Read state data from the file
    fread(&dsiMode, sizeof(dsiMode), 1, file);
    fread(&gbaMode, sizeof(gbaMode), 1, file);
    fread(&globalCycles, sizeof(globalCycles), 1, file);
    syncEnd = globalCycles;
    ipcSyncEnd = globalCycles;

    // Reset the scheduler and refill it with loaded events
    events.clear();
    uint32_t count;
    SchedEvent event(MAX_TASKS, 0);
    fread(&count, sizeof(count), 1, file);
    for (uint32_t i = 0; i < count; i++) {
        fread(&event, sizeof(event), 1, file);
        events.insert(event);
    }

    // Update the run function pointer
    updateRun();
}

void Core::runAsleep() {
    // Run a frame of sleep mode, where the CPUs, timers, display and sound are stopped, so nothing in the core advances
    // apart from what can wake the ARM7: the keys, the lid and the clock; like melonDS, silence keeps the frontend in pace
    auto woken = [this] {
        Interpreter &arm7 = interpreter[1];
        return (arm7.readIe(0) & arm7.readIrf(0)) || (arm7.readIe(1) & arm7.readIrf(1));
    };
    if (!woken()) {
        input.update();
        rtc.updateAsleep();

        // Games clear the lid's interrupt right before sleeping, so one that takes a while to could miss the lid opening
        // and never wake; if only the lid (22) or the card (20) can wake it, wake it when the lid is open, which is a
        // precaution and not known to be what a DS does
        uint32_t ie = interpreter[1].readIe(0);
        if ((ie & BIT(22)) && !(ie & ~(BIT(22) | BIT(20))) && !input.isLidClosed())
            interpreter[1].sendInterrupt(22);

        for (int i = 0; i < 32768 / 60; i++)
            spu.pushSample(0, 0);
        frameEnded.store(true);
    }

    // Continue where the system stopped once an enabled interrupt is requested
    if (woken()) interpreter[1].unhalt(2);
}

void Core::updateRun() {
    // Set the run function based on active CPUs and core mode
    if (interpreter[0].halted && interpreter[1].halted)
        runFunc = &Interpreter::runCoreNone;
    else if (gbaMode)
        runFunc = &Interpreter::runCoreSingle<true, 0>;
    else if (!interpreter[0].halted && !interpreter[1].halted)
        runFunc = memory.fastArm9() ? &Interpreter::runCoreNds<true> : &Interpreter::runCoreNds<false>;
    else if (interpreter[0].halted)
        runFunc = &Interpreter::runCoreSingle<true, 1>;
    else
        runFunc = memory.fastArm9() ? &Interpreter::runCoreSingle<false, -1> : &Interpreter::runCoreSingle<false, 0>;
    running.store(false);
}

void Core::resetCycles() {
    // Reset the global cycle count periodically to prevent overflow
    for (size_t i = 0; i < events.size(); i++)
        events[i].cycles -= globalCycles;
    for (int i = 0; i < 2; i++)
        interpreter[i].resetCycles(), timers[i].resetCycles();
    cartridgeNds.resetCycles();
    spu.resetCycles();
    spi.resetCycles();
    dsiMic.resetCycles();
    dsiDsp.resetCycles();
    ipcSyncEnd = std::max(int32_t(ipcSyncEnd - globalCycles), 0);
    globalCycles -= globalCycles;
    schedule(RESET_CYCLES, 0x7FFFFFFF);
}

void Core::schedule(SchedTask task, uint32_t cycles) {
    // Add a task to the scheduler, sorted by least to most cycles until execution
    events.insert(SchedEvent(task, globalCycles + cycles));
}

void Core::enterGbaMode() {
    // Switch to GBA mode, where the JIT isn't used
    jit.enable(false);
    jit7.enable(false);
    gpu.enterGbaMode();
    gbaMode = true;
    interpreter[0].halt(2);
    updateRun();

    // Reset the scheduler and schedule initial tasks for GBA mode
    events.clear();
    schedule(RESET_CYCLES, 1);
    schedule(GBA_SCANLINE240, 240 * 4);
    schedule(GBA_SCANLINE308, 308 * 4);
    schedule(GBA_SPU_SAMPLE, 512);

    // Reset the system for GBA mode
    memory.updateMap7(0x00000000, 0xFFFFFFFF);
    interpreter[1].init();
    interpreter[1].gbaTimed = true;
    rtc.enterGbaMode();
    memory.writeGbaWaitCnt(0xFFFF, 0); // WAITCNT starts at 0
    gbaSerial.reset();

    // Set VRAM blocks A and B to plain access mode
    // This is used by the GPU to access the VRAM borders
    memory.write<uint8_t>(0, 0x4000240, 0x80); // VRAMCNT_A
    memory.write<uint8_t>(0, 0x4000241, 0x80); // VRAMCNT_B

    // Disable HLE BIOS if a real one was loaded
    if (realGbaBios) {
        interpreter[1].bios = nullptr;
        return;
    }

    // Enable HLE BIOS and boot the GBA ROM directly
    interpreter[1].bios = &hleBios[2];
    interpreter[1].directBoot();
    memory.write<uint16_t>(1, 0x4000088, 0x200); // SOUNDBIAS
    memory.write<uint16_t>(1, 0x4000134, 0x8000); // RCNT, as the BIOS's boot leaves it: General Purpose, all inputs
}

#ifdef STATE_DEBUG
std::string Core::debugSnapshot(const char *reason) {
    // Describe the state that decides whether the CPUs run, for finding out why a game stops: each CPU's halt bits,
    // interrupt enables, requests and master enable, status, PC and wakes, the run function, every scheduled event,
    // and the display, 3D, IPC and JIT state that can wake them
    char text[8192];
    int length = 0;
    auto add = [&](const char *format, auto... args) {
        if (length < (int)sizeof(text)) length += snprintf(text + length, sizeof(text) - length, format, args...);
    };
    const char *run = (runFunc == &Interpreter::runCoreNone) ? "none" :
        (runFunc == &Interpreter::runCoreNds<false>) ? "nds" : (runFunc == &Interpreter::runCoreNds<true>) ? "dsi" :
        (runFunc == &Interpreter::runCoreSingle<true, 1>) ? "single-arm7" :
        (runFunc == &Interpreter::runCoreSingle<false, 0>) ? "single-arm9" :
        (runFunc == &Interpreter::runCoreSingle<false, -1>) ? "single-arm9-dsi" :
        (runFunc == &Interpreter::runCoreSingle<true, 0>) ? "single-gba" : "?";
    add("=== %s\nrun %s, running %d, DSi %d, GBA %d, global cycles %u, JIT %d/%d\n", reason, run,
        (int)running.load(), dsiMode, gbaMode, globalCycles, (int)jit.hasCode(), (int)jit7.hasCode());
    for (int i = 0; i < 2; i++) {
        Interpreter &cpu = interpreter[i];
        add("ARM%d: halted %02X, IME %d, IE %08X%08X, IF %08X%08X, CPSR %08X (IRQ %s), PC %08X, wakes %u\n",
            i ? 7 : 9, cpu.halted, cpu.ime, uint32_t(cpu.ie >> 32), uint32_t(cpu.ie), uint32_t(cpu.irf >> 32),
            uint32_t(cpu.irf), cpu.cpsr, (cpu.cpsr & BIT(7)) ? "off" : "on", cpu.getPC(), cpu.wakes);
    }
    add("display: VCOUNT %u, DISPSTAT %04X %04X, 3D dirty %u, GXSTAT %08X, pipe %u, queue start %u end %u head %u "
        "tail %u, worker sleeping %d\n", gpu.vCount, gpu.dispStat[0], gpu.dispStat[1], gpu.dirty3D, gpu3D.gxStat | gpu3D.gxStatExec,
        gpu3D.pipeSize, gpu3D.queueStart, gpu3D.queueEnd, gpu3D.queueHead.load(), gpu3D.queueTail.load(),
        (int)gpu3D.workerSleeping.load());
    add("IPC: sync %04X %04X, FIFO control %04X %04X, FIFO sizes %u %u\n", ipc.ipcSync[0], ipc.ipcSync[1],
        ipc.ipcFifoCnt[0], ipc.ipcFifoCnt[1], (uint32_t)ipc.fifos[0].size(), (uint32_t)ipc.fifos[1].size());
    add("events (%u):", (uint32_t)events.size());
    for (size_t i = 0; i < events.size() && i < 48; i++)
        add(" %d@%u", (int)events[i].task, events[i].cycles);
    add("\n");
    return std::string(text);
}
#endif

void Core::endFrame() {
    // Break execution at the end of a frame and count it
    HB_INC(HB_EMU_FRAMES);
    running.store(false);
    frameEnded.store(true);
    fpsCount++;

    // Update the FPS and reset the counter every second
    std::chrono::duration<double> fpsTime = std::chrono::steady_clock::now() - lastFpsTime;
    if (fpsTime.count() >= 1.0f) {
        fps = fpsCount;
        fpsCount = 0;
        lastFpsTime = std::chrono::steady_clock::now();
    }

    // Schedule WiFi updates only when needed
    if (wifi.shouldSchedule())
        wifi.scheduleInit();
}
