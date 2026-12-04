/*
    Copyright 2019-2026 Hydr8gon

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
#include <cmath>
#include <cstring>
#include "../core.h"
#include "../file_lock.h"
#include "wifi_ap.h"

Language Spi::language = LG_ENGLISH;
std::u16string Spi::nickname;

Spi::~Spi() {
    // Save any access point settings that are waiting, and free any dynamic memory
    writeWfcSettings();
    if (firmware) delete[] firmware;
}

void Spi::saveState(FILE *file) {
    // Write state data to the file
    fwrite(&writeCount, sizeof(writeCount), 1, file);
    fwrite(&address, sizeof(address), 1, file);
    fwrite(&command, sizeof(command), 1, file);
    fwrite(&spiCnt, sizeof(spiCnt), 1, file);
    fwrite(&spiData, sizeof(spiData), 1, file);
    fwrite(&tscDsiMode, sizeof(tscDsiMode), 1, file);
    fwrite(&tscIndex, sizeof(tscIndex), 1, file);
    fwrite(&tscPage, sizeof(tscPage), 1, file);
    fwrite(tscPage3, sizeof(tscPage3), 1, file);
    fwrite(tscIntSelect, sizeof(tscIntSelect), 1, file);
    fwrite(&tscGpi12, sizeof(tscGpi12), 1, file);
    fwrite(&tscGpi3, sizeof(tscGpi3), 1, file);
    fwrite(&tscHeadset, sizeof(tscHeadset), 1, file);
    fwrite(&tscMicPga, sizeof(tscMicPga), 1, file);
    fwrite(&tscHeadsetChanged, sizeof(tscHeadsetChanged), 1, file);
    fwrite(&tscPressed, sizeof(tscPressed), 1, file);
    fwrite(&tscChangedX, sizeof(tscChangedX), 1, file);
    fwrite(&tscChangedY, sizeof(tscChangedY), 1, file);
}

void Spi::loadState(FILE *file, uint32_t) {
    // Read state data from the file
    fread(&writeCount, sizeof(writeCount), 1, file);
    fread(&address, sizeof(address), 1, file);
    fread(&command, sizeof(command), 1, file);
    fread(&spiCnt, sizeof(spiCnt), 1, file);
    fread(&spiData, sizeof(spiData), 1, file);
    fread(&tscDsiMode, sizeof(tscDsiMode), 1, file);
    fread(&tscIndex, sizeof(tscIndex), 1, file);
    fread(&tscPage, sizeof(tscPage), 1, file);
    fread(tscPage3, sizeof(tscPage3), 1, file);
    fread(tscIntSelect, sizeof(tscIntSelect), 1, file);
    fread(&tscGpi12, sizeof(tscGpi12), 1, file);
    fread(&tscGpi3, sizeof(tscGpi3), 1, file);
    fread(&tscHeadset, sizeof(tscHeadset), 1, file);
    fread(&tscMicPga, sizeof(tscMicPga), 1, file);
    setMicPga(tscMicPga);
    fread(&tscHeadsetChanged, sizeof(tscHeadsetChanged), 1, file);
    fread(&tscPressed, sizeof(tscPressed), 1, file);
    fread(&tscChangedX, sizeof(tscChangedX), 1, file);
    fread(&tscChangedY, sizeof(tscChangedY), 1, file);

    // Games convert touches with the calibration copied to RAM at boot, which a state carries from the system it was
    // made on; if that system had other firmware, like the generated one, touches converted with this firmware's
    // calibration land in the wrong place, so keep using the game's copy while it looks valid. Main RAM is loaded first
    useStateCalib = false;
    if (firmware && !core->gbaMode) {
        for (int i = 0; i < 12; i++)
            stateCalib[i] = core->memory.read<uint8_t>(0, 0x2FFFCD8 + i);
        uint16_t adcX1 = U8TO16(stateCalib, 0), adcY1 = U8TO16(stateCalib, 2);
        uint16_t adcX2 = U8TO16(stateCalib, 6), adcY2 = U8TO16(stateCalib, 8);
        uint8_t scrX1 = stateCalib[4], scrY1 = stateCalib[5], scrX2 = stateCalib[10], scrY2 = stateCalib[11];
        useStateCalib = memcmp(stateCalib, &firmware[firmSize - 0xA8], 12) && scrX2 > scrX1 && scrY2 > scrY1 &&
            scrY2 <= 191 && adcX2 > adcX1 && adcY2 > adcY1 && adcX2 <= 0xFFF && adcY2 <= 0xFFF;
    }
}

uint16_t Spi::crc16(uint32_t value, uint8_t *data, size_t size) {
    static const uint16_t table[] = { 0xC0C1, 0xC181, 0xC301, 0xC601, 0xCC01, 0xD801, 0xF001, 0xA001 };

    // Calculate a CRC16 value for the given data
    for (size_t i = 0; i < size; i++) {
        value ^= data[i];
        for (size_t j = 0; j < 8; j++)
            value = (value >> 1) ^ ((value & 1) ? (table[j] << (7 - j)) : 0);
    }

    return value;
}

void Spi::writeNickname(uint8_t *settings) {
    // Write the nickname specified by the frontend to a copy of the user settings, if there is one
    if (nickname.empty()) return;
    size_t length = std::min<size_t>(nickname.size(), 10);
    for (size_t i = 0; i < 10; i++) {
        uint16_t value = (i < length) ? nickname[i] : 0;
        settings[0x06 + i * 2] = value >> 0;
        settings[0x07 + i * 2] = value >> 8;
    }
    settings[0x1A] = length;
    settings[0x1B] = 0;
}

bool Spi::loadFirmware() {
    // Ensure firmware memory isn't already allocated
    if (firmware)
        delete[] firmware;
    useStateCalib = false;

    // Start the DSi's touchscreen controller in its own mode, with its page 3 registers as melonDS has them
    tscDsiMode = core->dsiMode;
    static const uint8_t page3[] = { 0x00, 0x00, 0x18, 0x87, 0x22, 0x04, 0x20, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x00,
        0xAD, 0xA0, 0x88, 0x81 };
    memset(tscPage3, 0, sizeof(tscPage3));
    memcpy(tscPage3, page3, sizeof(page3));
    setMicPga(0x2B);

    // Load the firmware from a file if it exists
    std::string &path = core->dsiMode ? Settings::dsiFirmPath : Settings::ndsFirmPath;
    if (FILE *file = fopen(path.c_str(), "rb")) {
        fseek(file, 0, SEEK_END);
        firmSize = ftell(file);
        fseek(file, 0, SEEK_SET);
        firmware = new uint8_t[firmSize];
        fread(firmware, sizeof(uint8_t), firmSize, file);
        fclose(file);

        if (core->id > 0) {
            // Increment the MAC address based on the instance ID
            // This allows instances to be detected as separate systems
            firmware[0x3B] += core->id;

            // Recalculate the WiFi config CRC
            uint16_t crc = crc16(0, &firmware[0x2C], 0x138);
            firmware[0x2A] = crc >> 0;
            firmware[0x2B] = crc >> 8;
        }

        // Set the language and nickname specified by the frontend in both copies of the user settings
        // A copy that already fails its CRC is left alone, so that it doesn't start looking valid
        for (uint32_t addr = firmSize - 0x200; firmSize >= 0x200 && addr < firmSize; addr += 0x100) {
            if (crc16(0xFFFF, &firmware[addr], 0x70) != U8TO16(firmware, addr + 0x72))
                continue;
            firmware[addr + 0x64] = (firmware[addr + 0x64] & ~0x7) | language;
            writeNickname(&firmware[addr]);
            uint16_t crc = crc16(0xFFFF, &firmware[addr], 0x70);
            firmware[addr + 0x72] = crc >> 0;
            firmware[addr + 0x73] = crc >> 8;
        }

        // Apply saved Wi-Fi settings and the emulated access point
        loadWfcSettings();
        if (Settings::wifi) addAccessPoint();

        // Check if the firmware is from the correct system based on its size
        return core->dsiMode ? (firmSize <= 0x20000) : (firmSize > 0x20000);
    }

    // Create a basic, non-bootable firmware if one isn't provided
    firmSize = 0x20000;
    firmware = new uint8_t[firmSize];
    memset(firmware, 0, firmSize);

    // Set some firmware header data
    firmware[0x20] = 0xC0; // User settings offset / 8, byte 1
    firmware[0x21] = 0x3F; // User settings offset / 8, byte 2

    // Set some WiFi config data
    firmware[0x2C] = 0x38; // Config length, byte 1
    firmware[0x2D] = 0x01; // Config length, byte 2
    firmware[0x36] = 0x00; // MAC address, byte 1
    firmware[0x37] = 0x09; // MAC address, byte 2
    firmware[0x38] = 0xBF; // MAC address, byte 3
    firmware[0x39] = 0x12; // MAC address, byte 4
    firmware[0x3A] = 0x34; // MAC address, byte 5
    firmware[0x3B] = core->id; // MAC address, byte 6
    firmware[0x3C] = 0xFE; // Enabled channels, byte 1
    firmware[0x3D] = 0x3F; // Enabled channels, byte 2

    // Calculate the WiFi config CRC
    uint16_t crc = crc16(0, &firmware[0x2C], 0x138);
    firmware[0x2A] = crc >> 0;
    firmware[0x2B] = crc >> 8;

    // Configure the WiFi access points
    for (uint32_t addr = 0x1FA00; addr <= 0x1FC00; addr += 0x100) {
        // Set some access point data
        firmware[addr + 0xE7] = 0xFF; // Not configured
        firmware[addr + 0xF5] = 0x28; // Unknown

        // Calculate the access point CRC
        crc = crc16(0, &firmware[addr], 0xFE);
        firmware[addr + 0xFE] = crc >> 0;
        firmware[addr + 0xFF] = crc >> 8;
    }

    // Configure the user settings
    for (uint32_t addr = 0x1FE00; addr <= 0x1FF00; addr += 0x100) {
        // Set some user settings data
        firmware[addr + 0x00] = 5; // Version
        firmware[addr + 0x02] = 2; // Favorite color
        firmware[addr + 0x03] = 5; // Birthday month
        firmware[addr + 0x04] = 25; // Birthday day
        firmware[addr + 0x06] = 'N'; // Nickname, char 1
        firmware[addr + 0x08] = 'o'; // Nickname, char 2
        firmware[addr + 0x0A] = 'o'; // Nickname, char 3
        firmware[addr + 0x0C] = 'D'; // Nickname, char 4
        firmware[addr + 0x0E] = 'S'; // Nickname, char 5
        firmware[addr + 0x1A] = 5; // Nickname length

        // Set the touch calibration data
        firmware[addr + 0x5E] = 0xF0; // ADC X2, byte 1
        firmware[addr + 0x5F] = 0x0F; // ADC X2, byte 2
        firmware[addr + 0x60] = 0xF0; // ADC Y2, byte 1
        firmware[addr + 0x61] = 0x0B; // ADC Y2, byte 2
        firmware[addr + 0x62] = 0xFF; // SCR X2
        firmware[addr + 0x63] = 0xBF; // SCR Y2

        // Set the language and nickname specified by the frontend
        firmware[addr + 0x64] = language;
        writeNickname(&firmware[addr]);

        // Calculate the user settings CRC
        crc = crc16(0xFFFF, &firmware[addr], 0x70);
        firmware[addr + 0x72] = crc >> 0;
        firmware[addr + 0x73] = crc >> 8;
    }

    // Apply saved Wi-Fi settings and the emulated access point
    loadWfcSettings();
    if (Settings::wifi) addAccessPoint();
    return false;
}

size_t Spi::apOffset() {
    // Get where the 3 access point settings are, right before the user settings, or 0 if that's out of range
    size_t offset = (firmware[0x20] | (firmware[0x21] << 8)) * 8;
    return (offset >= 0x400 && offset + 0x200 <= firmSize) ? offset - 0x400 : 0;
}

void Spi::loadWfcSettings() {
    // Load the access point settings games saved, which are kept apart so a firmware dump is never changed
    size_t offset = apOffset();
    if (!offset) return;
    std::lock_guard<FileLock> guard(fileLock());
    if (FILE *file = fopen((Settings::basePath + "/bios/wfcsettings.bin").c_str(), "rb")) {
        uint8_t data[0x300];
        if (fread(data, 1, sizeof(data), file) == sizeof(data))
            memcpy(&firmware[offset], data, sizeof(data));
        fclose(file);
    }
}

void Spi::writeWfcSettings() {
    // Save the access point settings games changed, which hold the Nintendo WFC user ID they create
    // This runs on the thread that writes save files, so file access stays off the emulator's core
    // The settings are copied under the mutex and written after, so the emulator never waits on the file
    uint8_t data[sizeof(wfcCopy)];
    mutex.lock();
    bool dirty = wfcDirty;
    if (dirty) memcpy(data, wfcCopy, sizeof(data));
    wfcDirty = false;
    mutex.unlock();
    if (!dirty) return;

    std::lock_guard<FileLock> guard(fileLock());
    if (FILE *file = fopen((Settings::basePath + "/bios/wfcsettings.bin").c_str(), "wb")) {
        fwrite(data, 1, sizeof(data), file);
        fclose(file);
    }
    else {
        // Try again next time if the file couldn't be opened, unless newer settings came in meanwhile
        mutex.lock();
        if (!wfcDirty) {
            memcpy(wfcCopy, data, sizeof(data));
            wfcDirty = true;
        }
        mutex.unlock();
    }
}

void Spi::addAccessPoint() {
    // Set up an access point slot for the emulated access point, reusing one that's already set up for it, or
    // else taking the first unused one, or the last one if they're all used
    size_t offset = apOffset();
    if (!offset) return;
    // A slot set up under the app's old name counts as its own, so it keeps its WFC user ID
    static const char oldSsid[8] = "NooDS U";
    int slot = -1;
    for (int i = 0; i < 3 && slot < 0; i++)
        if (!memcmp(&firmware[offset + i * 0x100 + 0x40], WifiAp::ssid, sizeof(WifiAp::ssid)) ||
                !memcmp(&firmware[offset + i * 0x100 + 0x40], oldSsid, sizeof(oldSsid)))
            slot = i;
    for (int i = 0; i < 3 && slot < 0; i++)
        if (firmware[offset + i * 0x100 + 0xE7] == 0xFF)
            slot = i;
    if (slot < 0) slot = 2;

    // Keep everything in a slot already set up for it, like the WFC user ID, otherwise start it from scratch
    uint8_t *ap = &firmware[offset + slot * 0x100];
    if (!memcmp(&ap[0x40], oldSsid, sizeof(oldSsid))) {
        memset(&ap[0x40], 0, 0x20);
        memcpy(&ap[0x40], WifiAp::ssid, sizeof(WifiAp::ssid));
    }
    else if (memcmp(&ap[0x40], WifiAp::ssid, sizeof(WifiAp::ssid))) {
        memset(ap, 0, 0x100);
        memcpy(&ap[0x40], WifiAp::ssid, sizeof(WifiAp::ssid));
        ap[0xEF] = 0x01; // Configured
    }
    // Get the IP address automatically, and use the DNS server from the settings, or else get it automatically too
    memset(&ap[0xC0], 0, 0x11);
    unsigned int dns[4];
    if (sscanf(Settings::wfcDns.c_str(), "%u.%u.%u.%u", &dns[0], &dns[1], &dns[2], &dns[3]) == 4 &&
            dns[0] < 256 && dns[1] < 256 && dns[2] < 256 && dns[3] < 256)
        for (int i = 0; i < 4; i++)
            ap[0xC8 + i] = dns[i];
    ap[0xE6] = 0; // No WEP
    ap[0xE7] = 0; // Normal connection
    uint16_t crc = crc16(0, ap, 0xFE);
    ap[0xFE] = crc >> 0;
    ap[0xFF] = crc >> 8;
}

void Spi::directBoot() {
    useStateCalib = false;

    // Load the user settings into memory
    for (uint32_t i = 0; i < 0x70; i++)
        core->memory.write<uint8_t>(0, 0x2FFFC80 + i, firmware[firmSize - 0x100 + i]);
}

void Spi::setTouch(int x, int y) {
    if (!firmware)
        return;

    // Read calibration points from the firmware, or from the game's copy if a state brought a different one
    const uint8_t *calib = useStateCalib ? stateCalib : &firmware[firmSize - 0xA8];
    uint16_t adcX1 = U8TO16(calib, 0x0);
    uint16_t adcY1 = U8TO16(calib, 0x2);
    uint8_t scrX1 = calib[0x4];
    uint8_t scrY1 = calib[0x5];
    uint16_t adcX2 = U8TO16(calib, 0x6);
    uint16_t adcY2 = U8TO16(calib, 0x8);
    uint8_t scrX2 = calib[0xA];
    uint8_t scrY2 = calib[0xB];

    // Ensure the coordinates are within bounds
    // A one pixel border around the screen is ignored to avoid potential underflow/overflow
    // This should be fine; GBATEK says that pressing near the screen borders may be impossible anyways
    if (x < 1) x = 1; else if (x > 254) x = 254;
    if (y < 1) y = 1; else if (y > 190) y = 190;

    // Convert the coordinates to ADC values
    if (scrX2 - scrX1 != 0) touchX = (x - (scrX1 - 1)) * (adcX2 - adcX1) / (scrX2 - scrX1) + adcX1;
    if (scrY2 - scrY1 != 0) touchY = (y - (scrY1 - 1)) * (adcY2 - adcY1) / (scrY2 - scrY1) + adcY1;
}

void Spi::clearTouch() {
    // Set the ADC values to their default state
    touchX = 0x000;
    touchY = 0xFFF;
}

void Spi::writeTscDsi(uint8_t value) {
    // Handle the DSi touchscreen controller: the first byte picks a register and whether to read it, sending back 0,
    // then each byte reads or writes one, moving to the next
    if (writeCount == 0) {
        tscIndex = value;
        spiData = 0;
        return;
    }

    // Read the pen state, noting a change for the next coordinates read
    bool pressed = (touchY != 0xFFF);
    if (pressed != tscPressed) {
        tscPressed = pressed;
        tscChangedX = tscChangedY = true;
    }

    uint8_t reg = tscIndex >> 1;
    bool read = tscIndex & 0x1;
    if (reg == 0) { // Page select
        if (read) spiData = tscPage;
        else tscPage = value;
    }
    else if (tscPage == 0x00) {
        // Headset detection, which follows the headphones while enabled, and the pins they're wired to
        bool headset = core->dsiGpio.readHeadphones();
        bool detect = (tscHeadset & BIT(7));
        switch (reg) {
        case 0x2C: // DAC interrupt flags, sticky until read
            spiData = (read && detect && tscHeadsetChanged) ? BIT(4) : 0;
            if (read) tscHeadsetChanged = false;
            break;
        case 0x2E: // DAC interrupt flags, current state
            spiData = (read && detect && headset) ? BIT(4) : 0;
            break;
        case 0x30: case 0x31: // INT1 and INT2 sources
            if (read) spiData = tscIntSelect[reg - 0x30];
            else tscIntSelect[reg - 0x30] = value;
            break;
        case 0x39: // GPI1 and GPI2, which shows the headphone pin unless powered down
            if (read) spiData = tscGpi12 | ((tscGpi12 & 0x06) && headset);
            else tscGpi12 = value & 0x66;
            break;
        case 0x3A: // GPI3
            if (read) spiData = tscGpi3;
            else tscGpi3 = value & 0x60;
            break;
        case 0x43: // Headset detection, reporting a headset without a microphone
            if (read) spiData = tscHeadset | ((detect && headset) << 5);
            else tscHeadset = value & 0x9F;
            break;
        default:
            spiData = 0;
            break;
        }
    }
    else if (tscPage == 0x01 && reg == 0x2F) {
        // The microphone amplifier's gain
        if (read) spiData = tscMicPga;
        else setMicPga(value);
    }
    else if (tscPage == 0x03) {
        // Registers 0x09 and 0x0E show whether the pen is down
        if (reg == 0x09) tscPage3[reg] = pressed ? 0x80 : 0x40;
        if (reg == 0x0E) tscPage3[reg] = (tscPage3[reg] & ~0x01) | !pressed;
        if (read) spiData = tscPage3[reg];
        else if (reg == 0x0D || reg == 0x0E)
            tscPage3[reg] = (tscPage3[reg] & 0x03) | (value & 0xFC);
    }
    else if (tscPage == 0xFC && read) {
        // Buffers of X then Y coordinates, big-endian, with bit 15 set when the pen state changed and 0x7000 when up
        if (reg < 0x15) {
            bool x = reg < 0x0B;
            bool &changed = x ? tscChangedX : tscChangedY;
            uint16_t coord = pressed ? (x ? touchX : touchY) : 0x7000;
            if (changed) coord |= 0x8000;
            spiData = (reg & 0x1) ? (coord >> 8) : coord;
            changed = false;
        }
        else {
            spiData = 0;
        }
    }
    else if (tscPage == 0xFF && reg == 0x05) {
        // Choosing DS mode, which stays until the next reset
        if (read) {
            spiData = tscDsiMode;
        }
        else if (!value) {
            tscDsiMode = false;
            return;
        }
    }
    else {
        spiData = 0;
    }
    tscIndex += 2;
}

void Spi::changeHeadset() {
    // Set the sticky flag for headphones being plugged in or out while headset detection is on
    if (tscHeadset & BIT(7)) tscHeadsetChanged = true;
}

void Spi::sendMicData(const int16_t *samples, size_t count, size_t rate) {
    mutex.lock();

    // Add the samples to the microphone buffer, dropping the oldest ones if it overflows
    for (size_t i = 0; i < count; i++)
        micBuffer[micWrite++ & (MIC_SIZE - 1)] = samples[i];
    if (micWrite - micRead > MIC_SIZE)
        micRead = micWrite - MIC_SIZE;

    // Set the number of cycles per sample
    micRate = rate;
    micStep = (60 * 263 * 355 * 6) / rate;

    mutex.unlock();
}

int16_t Spi::blowSample(uint32_t cycles) {
    // Blowing into a microphone makes a loud rumble, mostly below a few hundred Hz, that drives it past its limits;
    // white noise doesn't pass for it, since games like Bowser's Inside Story filter out higher pitches before checking
    // the level (it took a sine below 1kHz at half the full range or more), so pick random levels 400 times a second,
    // go between them in straight lines, and clip them half again louder. Levels come from the time, so they don't
    // depend on how often software reads the microphone
    const uint32_t period = (60 * 263 * 355 * 6) / 400;
    auto level = [](uint32_t n) {
        n = (n ^ (n >> 16)) * 0x85EBCA6B;
        n = (n ^ (n >> 13)) * 0xC2B2AE35;
        return int32_t((n ^ (n >> 16)) & 0xFFFF) - 0x8000;
    };
    uint32_t node = cycles / period;
    int32_t from = level(node), to = level(node + 1);
    int32_t value = from + int32_t(int64_t(to - from) * (cycles % period) / period);
    return std::max(-0x8000, std::min(0x7FFF, value * 3 / 2));
}

int16_t Spi::readMic(uint32_t cycles) {
    // Make the sound of blowing while it's held
    if (micBlow.load()) return blowSample(cycles);

    // Get the microphone sample for a time, which can be a little in the past
    int16_t value = 0;
    mutex.lock();
    if (micStep) {
        // Move past the samples that played since the last read; a time before that, from a reader catching up after
        // another one moved on, gets the older sample that was playing then
        uint32_t back = 0;
        if (int32_t(cycles - micCycles) > 0) {
            uint32_t played = (cycles - micCycles) / micStep;
            micRead += played;
            micCycles += played * micStep;
        }
        else {
            back = (micCycles - cycles + micStep - 1) / micStep;
        }

        // Stay a few frames behind the newest samples, skipping ahead if reads fell behind, and
        // wait for more if they ran out, like when reading stopped or the emulator ran fast
        if (int32_t(micWrite - micRead) > int32_t(micRate / 10))
            micRead = micWrite - micRate / 30;
        if (int32_t(micWrite - micRead) <= 0)
            micRead = micWrite, micCycles = cycles;
        else if (micWrite - (micRead - back) <= MIC_SIZE)
            value = micBuffer[(micRead - back) & (MIC_SIZE - 1)];
    }
    mutex.unlock();

    // Apply the gain software asked the DSi's amplifier for
    if (!tscDsiMode) return value;
    return std::max(-0x8000, std::min(0x7FFF, (value * micGain) >> 12));
}

void Spi::setMicPga(uint8_t value) {
    // Set the microphone amplifier's gain, 0 to 59.5dB in half dBs, or 0dB with bit 7; the host's microphone is already
    // at a usable level, so the system's 21.5dB is taken as no change and other settings change it by the difference,
    // like DSi Sound's 33dB making it 3.8 times louder
    tscMicPga = value;
    float db = (value & 0x80) ? 0 : std::min(value & 0x7F, 0x77) * 0.5f;
    micGain = int32_t(4096 * powf(10, (db - 21.5f) / 20) + 0.5f);
}

void Spi::resetCycles() {
    // Adjust the microphone's sample time for the global reset
    micCycles -= core->globalCycles;
}

void Spi::writeSpiCnt(uint16_t mask, uint16_t value) {
    // Write to the SPICNT register
    mask &= 0xCF03;
    spiCnt = (spiCnt & ~mask) | (value & mask);
}

uint8_t *Spi::powerReg(uint8_t index) {
    // Get a power management register, following GBATEK's mirrors: on a DS Lite 5-7 mirror 4 and the rest mirror
    // 0-7, while a DSi has only 0-4 (and 10h, not emulated) and reads 0 elsewhere
    if (core->dsiMode) return (index <= 4) ? &pmRegs[index] : nullptr;
    index &= 0x7;
    return &pmRegs[std::min<uint8_t>(index, 4)];
}

void Spi::writeSpiData(uint8_t value) {
    // Don't do anything if the SPI isn't enabled
    if (!(spiCnt & BIT(15))) {
        spiData = 0;
        return;
    }

    if (((spiCnt & 0x0300) >> 8) == 2 && tscDsiMode) {
        writeTscDsi(value);
    }
    else if (writeCount == 0) {
        // On the first write, set the command byte
        command = value;
        address = 0;
        spiData = 0;

        // Set or clear the firmware's write enable latch, which commands without parameters do right away
        if (((spiCnt & 0x0300) >> 8) == 1) {
            if (command == 0x06) firmStatus |= BIT(1);
            else if (command == 0x04) firmStatus &= ~BIT(1);
        }
    }
    else {
        switch ((spiCnt & 0x0300) >> 8) { // Device
        case 0: // Power management
            // After the index byte, read or write the register it selects, by bit 7 (GBATEK)
            if (writeCount == 1) {
                uint8_t *reg = powerReg(command & 0x7F);
                if (command & BIT(7)) {
                    spiData = reg ? *reg : 0;
                    break;
                }
                spiData = 0;
                switch (reg ? (reg - pmRegs) : -1) {
                case 0: // Control, where bit 6 shuts the system down
                    *reg = value & 0x7F;
                    if (value & BIT(6)) core->powerOffRequested.store(true);
                    break;
                case 2: *reg = value & 0x01; break; // Microphone amplifier
                case 3: *reg = value & 0x03; break; // Microphone gain
                case 4: *reg = (*reg & ~0x07) | (value & 0x07); break; // Backlight levels
                }
            }
            break;

        case 1: // Firmware
            switch (command) {
            case 0x03: // Read data bytes
                if (writeCount < 4) {
                    // On writes 2-4, set the 3 byte address to read from
                    address |= value << ((3 - writeCount) * 8);
                }
                else {
                    // On writes 5+, read data from the firmware and send it back
                    spiData = (address < firmSize) ? firmware[address] : 0;

                    // Increment the address
                    // 16-bit mode is bugged; the address is incremented accordingly, but only the lower 8 bits are sent
                    address += (spiCnt & BIT(10)) ? 2 : 1;
                }
                break;

            case 0x0B: // Fast read data bytes
                if (writeCount < 4) {
                    // On writes 2-4, set the 3 byte address to read from
                    address |= value << ((3 - writeCount) * 8);
                }
                else if (writeCount > 4) {
                    // After a dummy byte, read data from the firmware and send it back
                    spiData = (address < firmSize) ? firmware[address] : 0;
                    address++;
                }
                break;

            case 0x05: // Read status register
                spiData = firmStatus;
                break;

            case 0x9F: // Read identification
                spiData = (writeCount == 1) ? 0x20 : (writeCount == 2) ? 0x40 : (writeCount == 3) ? 0x12 : 0;
                break;

            case 0x0A: case 0x02: // Page write, page program
                if (writeCount < 4) {
                    // On writes 2-4, set the 3 byte address to write to
                    address |= value << ((3 - writeCount) * 8);
                }
                else if ((firmStatus & BIT(1)) && address < firmSize) {
                    // Write data to the firmware, where programming can only clear bits, wrapping within the page
                    firmware[address] = (command == 0x0A) ? value : (firmware[address] & value);
                    size_t offset = apOffset();
                    if (offset && address >= offset && address < offset + 0x300)
                        apWritten = true;
                    address = (address & ~0xFF) | ((address + 1) & 0xFF);
                }
                break;

            case 0xDB: case 0xD8: // Page erase, sector erase
                if (writeCount < 4)
                    address |= value << ((3 - writeCount) * 8);
                if (writeCount == 3 && (firmStatus & BIT(1))) {
                    // Fill the page or sector with ones once the address is set
                    size_t size = (command == 0xDB) ? 0x100 : 0x10000;
                    size_t start = address & ~(size - 1);
                    if (start < firmSize)
                        memset(&firmware[start], 0xFF, std::min(size, firmSize - start));
                    size_t offset = apOffset();
                    if (offset && start < offset + 0x300 && start + size > offset)
                        apWritten = true;
                }
                break;

            default:
                LOG_CRIT("Write to SPI with unknown firmware command: 0x%X\n", command);
                spiData = 0;
                break;
            }
            break;

        case 2: // Touchscreen
            switch ((command & 0x70) >> 4) { // Channel
            case 1: // Y-coordinate
                // Send the ADC Y coordinate MSB first, with 3 dummy bits in front
                spiData = (writeCount & 1) ? (touchY >> 5) : (touchY << 3);
                break;

            case 5: // X-coordinate
                // Send the ADC X coordinate MSB first, with 3 dummy bits in front
                spiData = (writeCount & 1) ? (touchX >> 5) : (touchX << 3);
                break;

            case 6: // AUX input
                if (writeCount & 1) {
                    // Load the sample for the current time, converted to an unsigned 12-bit value
                    int16_t value = readMic(core->globalCycles);
                    micSample = (value >> 4) + 0x800;

                    // Send the most significant 7 bits of the sample first
                    spiData = micSample >> 5;
                    break;
                }

                // Send the last 5 bits of the sample. with 3 dummy bits in front
                spiData = micSample << 3;
                break;

            default:
                LOG_WARN("Write to SPI with unknown touchscreen channel: %d\n", (command & 0x70) >> 4);
                spiData = 0;
                break;
            }
            break;

        default:
            LOG_CRIT("Write to SPI with unknown device: %d\n", (spiCnt & 0x0300) >> 8);
            spiData = 0;
            break;
        }
    }

    // Keep track of the write count
    if (spiCnt & BIT(11)) { // Keep chip selected
        writeCount++;
    }
    else { // Deselect chip
        // Finish writes to the firmware, clearing the write enable latch and saving any access point changes
        if (((spiCnt & 0x0300) >> 8) == 1 && writeCount > 0 &&
            (command == 0x0A || command == 0x02 || command == 0xDB || command == 0xD8)) {
            firmStatus &= ~BIT(1);
            if (apWritten) {
                // Copy the access point settings to be saved
                mutex.lock();
                memcpy(wfcCopy, &firmware[apOffset()], sizeof(wfcCopy));
                wfcDirty = true;
                mutex.unlock();
            }
            apWritten = false;
        }
        writeCount = 0;
    }

    // Trigger a transfer finished IRQ if enabled
    if (spiCnt & BIT(14))
        core->interpreter[1].sendInterrupt(23);
}
