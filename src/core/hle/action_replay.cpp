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

#include "../core.h"
#include "../file_lock.h"

// Starts a note in cheats from a category that should only have one on at a time, followed by the category's name
static const std::string onlyOneNote = "# Only one on: ";

void ARCheat::setOnlyOne(const std::string &category) {
    // Add the note if it's missing, without spaces at the end since loading drops them
    std::string note = onlyOneNote + category;
    note.erase(note.find_last_not_of(" \t\r\n") + 1);
    if (std::find(notes.begin(), notes.end(), note) == notes.end())
        notes.push_back(note);
}

void ActionReplay::setPath(std::string path) {
    // Set the cheat path
    this->path = path;
}

void ActionReplay::setFd(int fd) {
    // Set the cheat descriptor
    this->fd = fd;
}

FILE *ActionReplay::openFile(const char *mode) {
    // Open the cheat file if one is set
    if (fd != -1)
        return fdopen(dup(fd), mode);
    else if (path != "")
        return fopen(path.c_str(), mode);
    return nullptr;
}

static bool readLine(FILE *file, std::string &line) {
    // Read a whole line of any length, so the rest of a long one isn't taken for another
    line.clear();
    char data[512];
    while (fgets(data, sizeof(data), file) != nullptr) {
        line += data;
        if (line.back() == '\n') return true;
    }
    return !line.empty();
}

static void writeText(FILE *file, const std::vector<std::string> &lines) {
    // Write lines outside cheats, with an empty one after them
    for (const std::string &line : lines)
        fprintf(file, "%s\n", line.c_str());
    if (!lines.empty()) fprintf(file, "\n");
}

bool ActionReplay::loadCheats() {
    // Attempt to open the cheat file, keeping other file access out until it's closed
    std::lock_guard<FileLock> guard(fileLock());
    FILE *file = openFile("r");
    if (!file) return false;
    mutex.lock();

    // Reload cheats from the file, ignoring line endings so files written on Windows work too
    cheats.clear();
    before.clear();
    bool inCheat = false;
    std::string line;
    while (readLine(file, line)) {
        if (line.compare(0, 3, "\xEF\xBB\xBF") == 0) line.erase(0, 3); // UTF-8 byte order mark
        line.erase(line.find_last_not_of(" \t\r\n") + 1);

        if (line[0] == '[') {
            // Create a new cheat when one is found, even without an empty line before it
            cheats.push_back(ARCheat());
            ARCheat &cheat = cheats.back();
            inCheat = true;

            // Parse the cheat name and enabled state from the file
            cheat.enabled = (line.back() == '+');
            cheat.name = line.substr(1, line.rfind(']') - 1);
            LOG_INFO("Loaded cheat: %s (%s)\n", cheat.name.c_str(), cheat.enabled ? "enabled" : "disabled");
        }
        else if (inCheat && line.empty()) {
            // End the cheat's code at an empty line
            inCheat = false;
        }
        else if (!inCheat) {
            // Keep lines outside cheats, only to write them back
            (cheats.empty() ? before : cheats.back().after).push_back(line);
        }
        else {
            // Load a line of the cheat's code, which starts with 8 hex digits, or keep anything else as a note
            unsigned int first, second;
            if (line.find_first_not_of("0123456789ABCDEFabcdef") < 8 || sscanf(line.c_str(), "%8x %8x", &first, &second) != 2) {
                cheats.back().notes.push_back(line);
                continue;
            }
            cheats.back().code.push_back(first);
            cheats.back().code.push_back(second);
        }
    }

    // Drop empty lines at the end of text outside cheats, since saving adds one
    auto trim = [](std::vector<std::string> &lines) {
        while (!lines.empty() && lines.back().empty()) lines.pop_back();
    };
    trim(before);
    for (ARCheat &cheat : cheats) trim(cheat.after);

    // Close the file after reading it
    mutex.unlock();
    fclose(file);
    return true;
}

bool ActionReplay::saveCheats() {
    // Attempt to open the cheat file, keeping other file access out until it's closed
    std::lock_guard<FileLock> guard(fileLock());
    FILE *file = openFile("w");
    if (!file) return false;
    mutex.lock();

    // Write cheats back to the file, with the text around them
    writeText(file, before);
    for (uint32_t i = 0; i < cheats.size(); i++) {
        fprintf(file, "[%s]%c\n", cheats[i].name.c_str(), cheats[i].enabled ? '+' : '-');
        for (const std::string &note : cheats[i].notes)
            fprintf(file, "%s\n", note.c_str());
        for (uint32_t j = 0; j < cheats[i].code.size(); j += 2)
            fprintf(file, "%08X %08X\n", cheats[i].code[j], cheats[i].code[j + 1]);
        fprintf(file, "\n");
        writeText(file, cheats[i].after);
    }

    // Close the file after writing it, which can fail too if the SD card is full
    mutex.unlock();
    bool failed = ferror(file);
    return fclose(file) == 0 && !failed;
}

void ActionReplay::enableCheat(size_t index) {
    // Turn on a cheat, and turn off the others from its category if only one should be on
    std::lock_guard<std::mutex> guard(mutex);
    for (const std::string &note : cheats[index].notes) {
        if (note.compare(0, onlyOneNote.size(), onlyOneNote)) continue;
        for (ARCheat &cheat : cheats)
            if (std::find(cheat.notes.begin(), cheat.notes.end(), note) != cheat.notes.end())
                cheat.enabled = false;
    }
    cheats[index].enabled = true;
}

void ActionReplay::removeCheat(size_t index) {
    // Remove a cheat, but keep the text after it, which can be about the next ones
    std::lock_guard<std::mutex> guard(mutex);
    std::vector<std::string> &text = index ? cheats[index - 1].after : before;
    const std::vector<std::string> &after = cheats[index].after;
    if (!text.empty() && !after.empty()) text.push_back("");
    text.insert(text.end(), after.begin(), after.end());
    cheats.erase(cheats.begin() + index);
}

void ActionReplay::applyCheats() {
    // Count the frame for C5 codes, once for all of them as Nitro Hax does, and as Kodewerx guesses the Trainer Toolkit does
    mutex.lock();
    counter++;

    // Execute the code of enabled cheats
    for (uint32_t i = 0; i < cheats.size(); i++) {
        // Define registers for executing a cheat
        if (!cheats[i].enabled) continue;
        uint32_t offset = 0;
        uint32_t dataReg = 0;
        uint32_t loopCount = 0;
        uint32_t loopAddress = 0;
        bool condFlag = false;

        // Loop through lines of a cheat's code
        for (uint32_t address = 0; address < cheats[i].code.size(); address += 2) {
            // Check the condition flag; one is enough for nested conditions, since skipped ones don't count as nested,
            // so any condition outside an unmet one is met (GBATEK, and Nitro Hax's cheat engine)
            uint32_t *line = &cheats[i].code[address];
            if (condFlag) {
                // Handle adjustments that happen regardless of condition
                uint8_t op = (line[0] >> 24);
                if ((op >> 4) == 0xE || op == 0xC2) // Parameter copy, run code
                    address += ((line[1] + 0x7) & ~0x7) >> 2;

                // Skip non-control opcodes if the flag is set
                if (op != 0xD0 && op != 0xD1 && op != 0xD2)
                    continue;
            }

            // Interpret a line of the code
            switch (line[0] >> 28) {
            case 0x0: // Write word
                // Write a word to memory
                core->memory.write<uint32_t>(1, (line[0] & 0xFFFFFFF) + offset, line[1]);
                continue;

            case 0x1: // Write half
                // Write a half-word to memory
                core->memory.write<uint16_t>(1, (line[0] & 0xFFFFFFF) + offset, line[1]);
                continue;

            case 0x2: // Write byte
                // Write a byte to memory
                core->memory.write<uint8_t>(1, (line[0] & 0xFFFFFFF) + offset, line[1]);
                continue;

            case 0x3: { // If greater than word
                // Set the condition flag if a word isn't greater than a memory value
                uint32_t addr = (line[0] & 0xFFFFFFF) ? (line[0] & 0xFFFFFFF) : offset;
                condFlag = (line[1] <= core->memory.read<uint32_t>(1, addr));
                continue;
            }

            case 0x4: { // If less than word
                // Set the condition flag if a word isn't less than a memory value
                uint32_t addr = (line[0] & 0xFFFFFFF) ? (line[0] & 0xFFFFFFF) : offset;
                condFlag = (line[1] >= core->memory.read<uint32_t>(1, addr));
                continue;
            }

            case 0x5: { // If equal to word
                // Set the condition flag if a word isn't equal to a memory value
                uint32_t addr = (line[0] & 0xFFFFFFF) ? (line[0] & 0xFFFFFFF) : offset;
                condFlag = (line[1] != core->memory.read<uint32_t>(1, addr));
                continue;
            }

            case 0x6: { // If not equal to word
                // Set the condition flag if a word is equal to a memory value
                uint32_t addr = (line[0] & 0xFFFFFFF) ? (line[0] & 0xFFFFFFF) : offset;
                condFlag = (line[1] == core->memory.read<uint32_t>(1, addr));
                continue;
            }

            case 0x7: { // If greater than half
                // Set the condition flag if a half-word isn't greater than a masked memory value
                uint32_t addr = (line[0] & 0xFFFFFFF) ? (line[0] & 0xFFFFFFF) : offset;
                condFlag = (line[1] & 0xFFFF) <= (core->memory.read<uint16_t>(1, addr) & ~(line[1] >> 16));
                continue;
            }

            case 0x8: { // If less than half
                // Set the condition flag if a half-word isn't less than a masked memory value
                uint32_t addr = (line[0] & 0xFFFFFFF) ? (line[0] & 0xFFFFFFF) : offset;
                condFlag = (line[1] & 0xFFFF) >= (core->memory.read<uint16_t>(1, addr) & ~(line[1] >> 16));
                continue;
            }

            case 0x9: { // If equal to half
                // Set the condition flag if a half-word isn't equal to a masked memory value
                uint32_t addr = (line[0] & 0xFFFFFFF) ? (line[0] & 0xFFFFFFF) : offset;
                condFlag = (line[1] & 0xFFFF) != (core->memory.read<uint16_t>(1, addr) & ~(line[1] >> 16));
                continue;
            }

            case 0xA: { // If not equal to half
                // Set the condition flag if a half-word is equal to a masked memory value
                uint32_t addr = (line[0] & 0xFFFFFFF) ? (line[0] & 0xFFFFFFF) : offset;
                condFlag = (line[1] & 0xFFFF) == (core->memory.read<uint16_t>(1, addr) & ~(line[1] >> 16));
                continue;
            }

            case 0xB: // Load offset
                // Set the offset to a word from memory
                offset = core->memory.read<uint32_t>(1, (line[0] & 0xFFFFFFF) + offset);
                continue;

            case 0xC:
                switch (line[0] >> 24) {
                case 0xC0: // For loop
                    // Set the loop count and address to loop to
                    loopCount = line[1];
                    loopAddress = address;
                    continue;

                case 0xC2: // Run code
                    // Skip the machine code that Nitro Hax would run here, so it isn't taken for more lines
                    LOG_WARN("Skipping AR machine code: %08X %08X\n", line[0], line[1]);
                    address += ((line[1] + 0x7) & ~0x7) >> 2;
                    continue;

                case 0xC5: // If counter
                    // Set the condition flag if the masked counter isn't equal to a half-word
                    condFlag = (counter & line[1] & 0xFFFF) != (line[1] >> 16);
                    continue;

                case 0xC6: // Write offset
                    // Write the offset value to a memory word
                    core->memory.write<uint32_t>(1, line[1], offset);
                    continue;
                }
                goto invalid;

            case 0xD:
                switch (line[0] >> 24) {
                case 0xD0: // End if
                    // Clear the condition flag
                    condFlag = false;
                    continue;

                case 0xD1: // Next loop
                    // Jump to the loop address until the loop count runs out
                    // The condition from the loop's start is restored every time, and a loop only starts if it's met
                    condFlag = false;
                    if (loopCount) {
                        loopCount--;
                        address = loopAddress;
                    }
                    continue;

                case 0xD2: // Next loop and flush
                    // Jump to the loop address and reset registers after looping, restoring the condition like above
                    condFlag = false;
                    if (loopCount) {
                        loopCount--;
                        address = loopAddress;
                        continue;
                    }
                    offset = 0;
                    dataReg = 0;
                    continue;

                case 0xD3: // Set offset
                    // Set the offset to a word
                    offset = line[1];
                    continue;

                case 0xD4: { // Change data
                    // Change the data register with a word; a real Action Replay only adds, and the other operations are
                    // Nitro Hax's, whose shifts use the low byte as ARM instructions do
                    uint8_t shift = line[1];
                    switch (line[0] & 0xFF) {
                    case 0x1: dataReg |= line[1]; continue;
                    case 0x2: dataReg &= line[1]; continue;
                    case 0x3: dataReg ^= line[1]; continue;
                    case 0x4: dataReg = (shift < 32) ? (dataReg << shift) : 0; continue;
                    case 0x5: dataReg = (shift < 32) ? (dataReg >> shift) : 0; continue;
                    case 0x6: dataReg = (dataReg >> (shift & 31)) | (dataReg << (-shift & 31)); continue;
                    case 0x7: dataReg = int32_t(dataReg) >> std::min<int>(shift, 31); continue;
                    case 0x8: dataReg *= line[1]; continue;
                    default: dataReg += line[1]; continue;
                    }
                }

                case 0xD5: // Set data
                    // Set the data register to a word
                    dataReg = line[1];
                    continue;

                case 0xD6: // Write data word
                    // Write the data register to a memory word and increment the offset
                    core->memory.write<uint32_t>(1, line[1] + offset, dataReg);
                    offset += 4;
                    continue;

                case 0xD7: // Write data half
                    // Write the data register to a memory half-word and increment the offset
                    core->memory.write<uint16_t>(1, line[1] + offset, dataReg);
                    offset += 2;
                    continue;

                case 0xD8: // Write data byte
                    // Write the data register to a memory byte and increment the offset
                    core->memory.write<uint8_t>(1, line[1] + offset, dataReg);
                    offset += 1;
                    continue;

                case 0xD9: // Read data word
                    // Set the data register to a word from memory
                    dataReg = core->memory.read<uint32_t>(1, line[1] + offset);
                    continue;

                case 0xDA: // Read data half
                    // Set the data register to a half-word from memory
                    dataReg = core->memory.read<uint16_t>(1, line[1] + offset);
                    continue;

                case 0xDB: // Read data byte
                    // Set the data register to a byte from memory
                    dataReg = core->memory.read<uint8_t>(1, line[1] + offset);
                    continue;

                case 0xDC: // Add offset
                    // Add a word to the offset
                    offset += line[1];
                    continue;
                }
                goto invalid;

            case 0xE: // Parameter copy
                // Copy parameter bytes to memory and jump to the next opcode
                for (uint32_t j = 0; j < line[1] && address + (j >> 2) + 2 < cheats[i].code.size(); j++) {
                    uint8_t value = line[(j >> 2) + 2] >> ((j & 0x3) * 8);
                    core->memory.write<uint8_t>(1, (line[0] & 0xFFFFFFF) + offset + j, value);
                }
                address += ((line[1] + 0x7) & ~0x7) >> 2;
                continue;

            case 0xF: // Memory copy
                // Copy bytes from one memory location to another
                for (uint32_t j = 0; j < line[1]; j++) {
                    uint8_t value = core->memory.read<uint8_t>(1, offset + j);
                    core->memory.write<uint8_t>(1, (line[0] & 0xFFFFFFF) + j, value);
                }
                continue;

            default:
            invalid:
                LOG_CRIT("Invalid AR code: %08X %08X\n", line[0], line[1]);
                continue;
            }
        }
    }
    mutex.unlock();
}
