/*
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

#include "cheat_database.h"
#include "../file_lock.h" // Before defines.h, which replaces ftruncate
#include "../defines.h"

// The format is from melonDS's ARDatabaseDAT.cpp, checked against DeadSkullzJr's database:
// - A header with "R4 CheatCode" and 0x100, then from 0x100 16 bytes for each game: its game code, the inverted CRC32 of the
//   first 0x200 bytes of its ROM, the offset of its cheats and zero, ending with zeros
// - For each game, its name, padding to 4 bytes, a word with the number of items in the low 28 bits, and 8 words of master code
// - Each item is a word, then its name and note, ending with zeros, and padding to 4 bytes. Bit 28 of the word makes it a
//   category, with the number of cheats in it in the low 24 bits and bit 24 for only one on at a time. Otherwise it's a
//   cheat, followed by a word with the number of code words and the code itself

DatabaseResult CheatDatabase::load(const std::string &path, const std::string &romPath) {
    game.clear();
    categories.clear();
    cheats.clear();

    // Read the ROM's header, for its game code and checksum
    std::lock_guard<FileLock> guard(fileLock());
    uint8_t header[0x200];
    FILE *file = fopen(romPath.c_str(), "rb");
    if (!file) return DATABASE_GAME_FAIL;
    size_t length = fread(header, 1, sizeof(header), file);
    fclose(file);
    if (length != sizeof(header)) return DATABASE_GAME_FAIL;
    uint32_t checksum = 0xFFFFFFFF;
    for (uint8_t byte : header) {
        checksum ^= byte;
        for (int i = 0; i < 8; i++)
            checksum = (checksum >> 1) ^ ((checksum & 1) ? 0xEDB88320 : 0);
    } // A CRC32 ends by being inverted, so leaving that out gives the inverted one

    // Check the database's header and size
    if (!(file = fopen(path.c_str(), "rb"))) return DATABASE_FILE_FAIL;
    uint8_t start[0x100];
    if (fread(start, 1, sizeof(start), file) != sizeof(start) || memcmp(start, "R4 CheatCode\x00\x01\x00\x00", 16)) {
        fclose(file);
        return DATABASE_FORMAT_FAIL;
    }
    fseek(file, 0, SEEK_END);
    uint32_t size = ftell(file);
    fseek(file, sizeof(start), SEEK_SET);

    // Find the exact ROM in the list, or the first one with the same game code, and where each one's cheats end, which is
    // where the next one's start
    uint32_t exact = 0, other = 0;
    std::vector<uint32_t> offsets;
    std::vector<uint8_t> list(0x4000);
    for (bool done = false; !done;) {
        size_t count = fread(list.data(), 16, list.size() / 16, file);
        done = (count < list.size() / 16);
        for (size_t i = 0; i < count; i++) {
            const uint8_t *entry = &list[i * 16];
            if (!U8TO32(entry, 0)) {
                done = true;
                break;
            }
            uint32_t offset = U8TO32(entry, 8);
            offsets.push_back(offset);
            if (memcmp(entry, &header[0xC], 4)) continue;
            if (!exact && U8TO32(entry, 4) == checksum) exact = offset;
            if (!other) other = offset;
        }
    }
    uint32_t offset = exact ? exact : other, end = size;
    if (!offset) {
        fclose(file);
        return DATABASE_GAME_FAIL;
    }
    for (uint32_t next : offsets)
        if (next > offset) end = std::min(end, next);

    // Read the game's cheats, which are under 1MB in real databases
    std::vector<uint8_t> data;
    if (offset < end && end - offset <= 0x1000000) {
        data.resize(end - offset);
        fseek(file, offset, SEEK_SET);
        data.resize(fread(data.data(), 1, data.size(), file));
    }
    fclose(file);
    if (!parse(data)) return DATABASE_FORMAT_FAIL;
    if (cheats.empty()) return DATABASE_GAME_FAIL;
    return exact ? DATABASE_SUCCESS : DATABASE_OTHER_VERSION;
}

bool CheatDatabase::parse(const std::vector<uint8_t> &data) {
    // Read strings and words, staying inside the data
    size_t pos = 0;
    bool valid = true;
    auto readWord = [&]() -> uint32_t {
        if (data.size() < 4 || pos > data.size() - 4) {
            valid = false;
            return 0;
        }
        pos += 4;
        return U8TO32(data, pos - 4);
    };
    auto readString = [&]() {
        // Keep strings to one line, since they can end up in a cheat file
        std::string string;
        while (pos < data.size() && data[pos]) {
            string += (data[pos] < 0x20) ? ' ' : char(data[pos]);
            pos++;
        }
        if (pos >= data.size()) valid = false;
        pos++;
        return string;
    };

    // Read the game's name and the number of items, skipping the master code
    game = readString();
    pos = (pos + 3) & ~3;
    uint32_t count = readWord() & 0xFFFFFFF;
    pos += 8 * 4;

    uint32_t left = 0;
    for (uint32_t i = 0; i < count; i++) {
        // Read what every item has
        uint32_t flags = readWord();
        std::string name = readString();
        std::string note = readString();
        pos = (pos + 3) & ~3;
        if (!valid) return false;

        // Start a category
        if (flags & BIT(28)) {
            DatabaseCategory category;
            category.name = name;
            category.note = note;
            category.single = flags & BIT(24);
            categories.push_back(category);
            left = flags & 0xFFFFFF;
            continue;
        }

        // Read a cheat, leaving out ones without any code, used as text, and broken ones ending in half a line
        uint32_t words = readWord();
        if (!valid || pos > data.size() || words > (data.size() - pos) / 4) return false;
        if (words && !(words & 1)) {
            DatabaseCheat cheat;
            cheat.name = name;
            cheat.note = note;
            cheat.category = left ? int(categories.size()) - 1 : -1;
            for (uint32_t j = 0; j < words; j++)
                cheat.code.push_back(U8TO32(data, pos + j * 4));
            cheats.push_back(cheat);
        }
        pos += words * 4;
        if (left) left--;
    }
    return valid;
}
