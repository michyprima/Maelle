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
#include <cstdlib>
#include <cstring>
#include <new>
#include <coreinit/core.h>

#include "../core.h"
#include "../hle/hle_math.h"
#include "../emu_profile.h"
#include "../file_lock.h"

// Blocks are allocated in groups and reused, since allocating one at a time can stall a frame while a game is running
// They're only allocated and deleted by one thread at a time, so this doesn't need a lock
static const size_t BLOCK_GROUP = 256;
static void *spareBlocks = nullptr;

void *JitBlock::operator new(size_t size) {
    if (!spareBlocks) {
        uint8_t *group = (uint8_t*)malloc(size * BLOCK_GROUP);
        if (!group) throw std::bad_alloc();
        for (size_t i = 0; i < BLOCK_GROUP; i++) {
            *(void**)(group + i * size) = spareBlocks;
            spareBlocks = group + i * size;
        }
    }
    void *block = spareBlocks;
    spareBlocks = *(void**)block;
    return block;
}

void JitBlock::operator delete(void *block) {
    *(void**)block = spareBlocks;
    spareBlocks = block;
}

// The most instructions to put in one block, to limit how much is recompiled when code changes
static const int MAX_INSTRS = 64;

#ifdef JIT_SPLIT
uint64_t jitSplit[JS_COUNT];
uint32_t jitSplitBlocks, jitSplitBytes;
#endif

#ifdef JIT_LOG
#include <cstdarg>
#include <coreinit/thread.h>

void jitLog(const char *format, ...) {
    // Append a line and close the file every time, so it survives a freeze
    static int lines = 0;
    if (++lines > 2000) return;
    std::lock_guard<FileLock> fileGuard(fileLock());
    FILE *file = fopen((Settings::basePath + "/jit.log").c_str(), lines == 1 ? "w" : "a");
    if (!file) return;
    va_list args;
    va_start(args, format);
    vfprintf(file, format, args);
    va_end(args);
    fputc('\n', file);
    fclose(file);
}
#endif

bool Jit::testing = false;

Jit::Jit(Core *core, bool arm7): core(core), arm7(arm7) { clearCache(); }

Jit::~Jit() {
    // Free all blocks and give up the codegen area
    freeCodegen();
    for (size_t i = 0; i < table.size(); i++)
        delete table[i];
    for (size_t i = 0; i < graveyard.size(); i++)
        delete graveyard[i];
}

void Jit::enable(bool value) {
    // Only run compiled code in NDS and DSi mode
    if (value && core->gbaMode)
        value = false;
    if (!value) reset();
    enabled = value;
    halfCycles = nextHalfCycles = core->memory.fastArm9() && !arm7;

    // Set up the memory that code is compiled from, with the writable parts first so their pages are numbered first
    // Main RAM and the ARM7 BIOS are bigger in DSi mode, which also has the DS BIOSes to switch to for DS titles
    Memory &mem = core->memory;
    regionCount = 0;
    regions[regionCount++] = { mem.ram, mem.ramSize, true };
    if (arm7) {
        regions[regionCount++] = { mem.wram, 0x8000, true };
        regions[regionCount++] = { mem.wram7, 0x10000, true };
        // DSiWare runs most of its ARM7 code from new WRAM block A; the others can be the DSP's, which writes to them
        // directly
        if (core->dsiMode) regions[regionCount++] = { mem.getNwram(0), 0x40000, true };
        regions[regionCount++] = { mem.bios7, core->dsiMode ? 0x10000U : 0x4000U, false };
        regions[regionCount++] = { mem.ndsBios7, 0x4000, false };
    }
    else {
        regions[regionCount++] = { mem.instrTcm, 0x8000, true };
        regions[regionCount++] = { mem.bios9, 0x10000, false };
        regions[regionCount++] = { mem.ndsBios9, 0x8000, false };
    }
    tableSize = 0;
    uint32_t pageCount = 0;
    for (int i = 0; i < regionCount; i++) {
        tableSize += regions[i].size;
        if (regions[i].writable) pageCount += regions[i].size >> 12;
    }
    if (enabled && table.empty()) {
        table.resize(tableSize / 2);
        pages.resize(pageCount);
    }
}

void Jit::reset() {
    EP_INC(EC_JIT_RESETS);
#if defined(PROFILE_EMU) && defined(HEARTBEAT)
    EmuProfile::traceBlock(EmuProfile::TRACE_RESET, arm7, 0, codeStart, codeEnd, nullptr, 0);
#endif
    // Free all blocks and forget which pages have code
    for (size_t i = 0; i < table.size(); i++) {
        if (table[i]) graveyard.push_back(table[i]);
        table[i] = nullptr;
    }
    for (size_t i = 0; i < pages.size(); i++)
        pages[i] = JitPage();
    pendingLinks.clear();
    unlinks.clear();
    linkedBlocks.clear();
    clearCache();
    codeChanged = 1;
    codePtr = codeStart;
    codeChunk = 0;
    listStubs.clear();

    // Map the pages that were unmapped for having code, which the other CPU's code might still keep unmapped
    if (codePages) {
        codePages = 0;
        core->memory.updateMap9(0x00000000, 0x04000000);
        core->memory.updateMap7(0x02000000, 0x04000000);
        if (core->dsiMode) {
            core->memory.updateMap9(0x0C000000, 0x0D000000);
            core->memory.updateMap7(0x0C000000, 0x0D000000);
        }
    }
}

uint8_t **Jit::codeMap() {
    // Get the memory map that this CPU fetches code through
    return arm7 ? core->memory.readMap7 : core->memory.readMap9A;
}

int Jit::tableIndex(uint8_t *host) {
    // Get the lookup table position for a host address, or -1 if code isn't compiled from there
    // Regions are laid out one after another in the table
    for (int i = 0, offset = 0; i < regionCount; offset += regions[i++].size)
        if (uintptr_t(host - regions[i].base) < regions[i].size)
            return (offset + (host - regions[i].base)) >> 1;
    return -1;
}

int Jit::pageIndex(uint8_t *host) {
    // Get the code page for a host address, or -1 if it's not in writable code memory
    for (int i = 0, page = 0; i < regionCount && regions[i].writable; page += regions[i++].size >> 12)
        if (uintptr_t(host - regions[i].base) < regions[i].size)
            return page + ((host - regions[i].base) >> 12);
    return -1;
}

uint8_t *Jit::pageHost(int page) {
    // Get the host memory of a code page
    for (int i = 0; i < regionCount; page -= regions[i++].size >> 12)
        if (page < int(regions[i].size >> 12))
            return &regions[i].base[page << 12];
    return nullptr;
}

void Jit::clearCache() {
    // Empty the cache of blocks by guest address
    memset(cache, 0, CACHE_SIZE * sizeof(JitCacheEntry));
    for (int i = 0; i < CACHE_SIZE; i++)
        cache[i].key = NO_KEY;
    wramEntries.clear();
    wramFull = false;
}

void Jit::clearWramCache() {
    // Empty only the entries that blocks from WRAM addresses were cached in, unless there were too many to track
    if (wramFull) return clearCache();
    for (size_t i = 0; i < wramEntries.size(); i++) {
        JitCacheEntry &entry = cache[wramEntries[i]];
        if (((entry.key - 3) >> 24) != 0x03) continue; // Replaced since
        entry = JitCacheEntry();
        entry.key = NO_KEY;
    }
    wramEntries.clear();
}

void Jit::mapChanged(uint32_t start) {
    // Forget cached guest addresses if memory with code might have been remapped, and stop any running code
    // The ARM9 only runs code from ITCM, main RAM and the BIOS, and the ARM7 from below I/O; main RAM and the BIOSes only
    // change when a DSi switches to a DS title's RAM size and BIOSes, so other changes don't matter
    if (arm7 ? (start >= 0x04000000) : (start >= 0x03000000 && start < 0xFFFF0000)) return;

    // A page that couldn't be compiled from might be able to now
    memset(noCodePages, 0, sizeof(noCodePages));

    // The DSi's launcher remaps WRAM thousands of times while starting a title, and only addresses there can be affected
    if ((start >> 24) != 0x03) clearCache();
    else clearWramCache();
    codeChanged = 1;

    // Linked jumps might go to code for the old mapping, so send them all through the dispatcher again
    // The DSi's launcher changes the map thousands of times while starting a title, so only blocks with links are visited
    for (size_t i = 0; i < linkedBlocks.size(); i++) {
        unlinkIncoming(linkedBlocks[i]);
        linkedBlocks[i]->linkedPos = -1;
    }
    linkedBlocks.clear();
}

bool Jit::isCodePage(uint8_t *host) {
    // Check if a host address is in a page that has compiled code
    int page = pageIndex(host);
    return page >= 0 && !pages[page].blocks.empty();
}

bool Jit::lineHasCode(uint8_t *host) {
    // Check if any of the 32-byte line around a host address is compiled code
    int page = pageIndex(host);
    if (page < 0) return false;
    uint32_t start = (uintptr_t(host) & 0xFE0) >> 1;
    for (uint32_t i = start; i < start + 16; i++)
        if (pages[page].covered[i]) return true;
    return false;
}

bool Jit::endsBlock(uint32_t op, bool thumb) {
    // Check if an instruction always changes the program counter or CPU state, so nothing after it can run
    // Conditional branches don't end blocks, since execution continues if they aren't taken
    if (thumb) {
        if ((op & 0xF800) == 0xE000) return true; // B label
        if ((op & 0xFF00) == 0xDF00) return true; // SWI #i
        if ((op & 0xE800) == 0xE800) return true; // BL/BLX label (second half)
        if ((op & 0xFF00) == 0x4700) return true; // BX/BLX Rs
        if ((op & 0xFC87) == 0x4487) return true; // ADD/CMP/MOV PC,Rs
        if ((op & 0xFF00) == 0xBD00) return true; // POP {Rlist,PC}
        return false;
    }

    // Stop at anything unusual, like coprocessor or status register accesses, to be safe
    if ((op >> 28) == 0xF) return true; // Reserved condition, including BLX label
    if ((op & 0x0F000000) == 0x0F000000) return true; // SWI #i
    if ((op & 0x0F000010) == 0x0E000010) return true; // MRC/MCR
    // MRS and MSR with native code go on in the block, since games switch interrupts off and back on with them all the
    // time; after an MSR that switches to THUMB, the next instruction is looked up again
    if ((op & 0x0FBF0FFF) == 0x010F0000 && ((op >> 12) & 0xF) != 15) return false; // MRS
    if (((op & 0x0FB000F0) == 0x01200000 || (op & 0x0FB00000) == 0x03200000) && (op & 0x00090000)) return false; // MSR
    if ((op & 0x0D900000) == 0x01000000) return true; // BX, BLX and other miscellaneous opcodes
    if ((op >> 28) != 0xE) return false;
    if ((op & 0x0E000000) == 0x0A000000) return true; // B/BL label
    if ((op & 0x0C00F000) == 0x0000F000) return true; // Data processing or loads with Rd = PC
    if ((op & 0x0C10F000) == 0x0410F000) return true; // LDR PC
    if ((op & 0x0E108000) == 0x08108000) return true; // LDM with PC
    return false;
}

void JitPage::updateReuse(JitBlock *block, bool add) {
    // Entry stubs have no entries of their own. Only index instructions after the first.
    if (!block->code || block->entries.size() < 2 || block->hle || block->guard) return;
    if (reuse.empty()) reuse.resize(0x1000 / REUSE_SIZE);
    unsigned start = block->address & 0xFFF;
    unsigned step = block->thumb ? 2 : 4;
    unsigned first = (start + step) / REUSE_SIZE;
    unsigned last = (start + (block->entries.size() - 1) * step) / REUSE_SIZE;
    for (unsigned i = first; i <= last; i++) {
        auto &bucket = reuse[i];
        if (add) bucket.push_back(block);
        else bucket.erase(std::find(bucket.begin(), bucket.end(), block));
    }
}

JitBlock *Jit::compile(uint32_t address, bool thumb, uint8_t *host, int index, uint32_t guardPrev) {
    JS_START(newStart);
    JitBlock *block = new JitBlock();
    JS_ADD(JS_NEW, newStart);
    block->address = address;
    block->thumb = thumb;
    block->start = host;
    block->index = index;
    // Code the interpreter ran until compiled code could count its time, the ARM7's BIOS and the DS ARM9 BIOS on a DSi,
    // checks after every instruction like the interpreter does, so its time and what it sees stay the same
    block->exact = arm7 ? address < 0x10000 : uintptr_t(host - core->memory.ndsBios9) < 0x8000;

    // Look for a routine that can run natively, see hle_math.cpp; a loop's can start in the middle of another block
    int page = pageIndex(host);
    uint32_t step = thumb ? 2 : 4;
    const JitPage *patched = (page >= 0 && pages[page].patched) ? &pages[page] : nullptr;
    block->guard = patched && isPatched(*patched, host, step);
    int hle = (!arm7 && !thumb && codeFast && !testing && !block->guard && (address >> 24) == 0x02) ?
        HleMath::find(core, address) : -1;

    // If this starts in the middle of a block with generated code, reuse that block's code from there
    // Its instructions are the same, so only a small entry point is needed instead of another copy
    JS_START(reuseStart);
    const std::vector<JitBlock*> *candidates = nullptr;
    if (page >= 0 && hle < 0 && !block->guard && pages[page].covered[(uintptr_t(host) & 0xFFF) >> 1] &&
        !pages[page].reuse.empty())
        candidates = &pages[page].reuse[(address & 0xFFF) / JitPage::REUSE_SIZE];
    for (size_t i = 0; candidates && i < candidates->size(); i++) {
        JitBlock *other = (*candidates)[i];
        if (other->thumb != thumb || host <= other->start || host >= other->end) continue;
        size_t skip = (host - other->start) / step;
        if ((host - other->start) % step || other->address + skip * step != address) continue;
        if (void *code = generateEntry(block, other, skip)) {
            block->instrs.assign(other->instrs.begin() + skip, other->instrs.end());
            block->end = other->end;
            block->code = code;
            block->entryHost = other;
            other->entryBlocks.push_back(block);
            linkEntry(block);
            break;
        }
    }
    JS_ADD(JS_REUSE, reuseStart);

    // Otherwise decode instructions until one that ends the block, the end of the page, or the size limit
    // The page is the guest's, since host memory isn't page aligned and the next guest page can be somewhere else
    JS_START(decodeStart);
    // They're decoded into a list here first, so the block's list is allocated once, at the right size
    uint8_t *pageEnd = host + (0x1000 - (address & 0xFFF));
    uint8_t *ptr = host;
    JitInstr decoded[MAX_INSTRS];
    int count = 0;

    // A routine that can run natively is a single instruction, covering all its code so writes there still reach the block
    if (hle >= 0) {
        block->hle = true;
        decoded[count].opcode = HleMath::OPCODE | hle;
        decoded[count++].arm = &Interpreter::hleMath;
        ptr = pageEnd = host + HleMath::size(hle);
    }
    while (!block->code && ptr < pageEnd && count < MAX_INSTRS) {
        // The block ends before an instruction that keeps being patched, which gets a block of its own
        if (patched && count > 0 && (block->guard || isPatched(*patched, ptr, step))) break;
        JitInstr &instr = decoded[count++];
        if (thumb) {
            instr.opcode = readLsb<uint16_t>(ptr);
            instr.thumb = Interpreter::thumbInstrs[(instr.opcode >> 6) & 0x3FF];
            ptr += 2;
        }
        else {
            instr.opcode = readLsb<uint32_t>(ptr);
            instr.arm = Interpreter::armInstrs[((instr.opcode >> 16) & 0xFF0) | ((instr.opcode >> 4) & 0xF)];
            ptr += 4;
        }
        if (endsBlock(instr.opcode, thumb)) break;
    }
    if (!block->code) {
        block->instrs.assign(decoded, decoded + count);
        block->end = ptr;
    }
    if (block->guard) {
        // Its code goes by the value there now and the one before it
        block->variants[0] = decoded[0].opcode;
        block->variantCount = 1;
        if (guardPrev && guardPrev != decoded[0].opcode) block->variants[block->variantCount++] = guardPrev;
    }
    JS_ADD(JS_DECODE, decodeStart);

    // Replace any block already at this position
    JS_START(retireStart);
    if (table[index]) retire(table[index]);
    table[index] = block;
    JS_ADD(JS_RETIRE, retireStart);
    JS_START(trackStart);

    // Track the block in its page, unmapping the page for writes if it's the first code there
    if (page >= 0) {
        JitPage &p = pages[page];
        if (p.blocks.empty()) {
            p.blocks.push_back(block);
            p.overwrites = 0;
            JS_START(protectStart);
            protect(page);
            JS_ADD(JS_PROTECT, protectStart);
        }
        else {
            p.blocks.push_back(block);
        }
        for (uint8_t *i = block->start; i < block->end && !block->guard; i += 2) {
            uint8_t &count = p.covered[(uintptr_t(i) & 0xFFF) >> 1];
            if (count == 0xFF) p.saturated = true;
            else count++;
        }
        core->memory.forgetCleanLines();
    }

    JS_ADD(JS_TRACK, trackStart);

    // Generate host code for the block if a backend is available
    JS_START(generateStart);
    if (!block->code) block->code = generate(block);
    if (block->code) joinChunk(block);
    if (page >= 0) pages[page].updateReuse(block, true);
    JS_ADD(JS_GENERATE, generateStart);
    return block;
}

void Jit::retire(JitBlock *block) {
    // Remove a block from the lookup table and its page, and delete it once it's not running
    if (block->retired) return;
    block->retired = true;
    if (table[block->index] == block)
        table[block->index] = nullptr;
    int page = pageIndex(block->start);
    if (page >= 0) {
        std::vector<JitBlock*> &blocks = pages[page].blocks;
        for (size_t i = 0; i < blocks.size(); i++) {
            if (blocks[i] != block) continue;
            blocks.erase(blocks.begin() + i);
            break;
        }

        // Take the block out of the coverage counts, or count the remaining blocks again if they were saturated
        JitPage &p = pages[page];
        p.updateReuse(block, false);
        if (p.saturated) {
            memset(p.covered, 0, sizeof(p.covered));
            p.saturated = false;
            for (size_t i = 0; i < blocks.size(); i++) {
                for (uint8_t *j = blocks[i]->start; j < blocks[i]->end && !blocks[i]->guard; j += 2) {
                    uint8_t &count = p.covered[(uintptr_t(j) & 0xFFF) >> 1];
                    if (count == 0xFF) p.saturated = true;
                    else count++;
                }
            }
        }
        else {
            for (uint8_t *j = block->start; j < block->end && !block->guard; j += 2)
                p.covered[(uintptr_t(j) & 0xFFF) >> 1]--;
        }
        if (blocks.empty()) codePages--;
    }
    JitCacheEntry &entry = cacheEntry(cacheKey(block->address, block->thumb));
    if (entry.block == block) {
        entry = JitCacheEntry();
        entry.key = NO_KEY;
    }
    unlinkIncoming(block);
    if (block->linkedPos >= 0) {
        // Fill its place in the list with the last block, since blocks are often retired
        linkedBlocks.back()->linkedPos = block->linkedPos;
        linkedBlocks[block->linkedPos] = linkedBlocks.back();
        linkedBlocks.pop_back();
        block->linkedPos = -1;
    }
    removeLinks(block);

    // Entry points jump into the block's code, whose chunk can be used again once the block is deleted, so they go too
    if (JitBlock *host = block->entryHost) {
        std::vector<JitBlock*> &entries = host->entryBlocks;
        for (size_t i = 0; i < entries.size(); i++) {
            if (entries[i] != block) continue;
            entries[i] = entries.back();
            entries.pop_back();
            break;
        }
        block->entryHost = nullptr;
    }
    while (!block->entryBlocks.empty()) {
        JitBlock *entry = block->entryBlocks.back();
        block->entryBlocks.pop_back();
        entry->entryHost = nullptr;
        retire(entry);
    }
    codeChanged = 1;
    graveyard.push_back(block);
    EP_INC(EC_JIT_RETIRED);
}

void Jit::emptyGraveyard() {
    // Put back jumps linked to retired blocks and delete them, once no generated code is running
    // Their chunks can then be used again, so if the jumps couldn't be put back, the blocks wait
    if (!unlinks.empty()) applyUnlinks();
    if (!unlinks.empty()) return;
    for (size_t i = 0; i < graveyard.size(); i++) {
        leaveChunk(graveyard[i]);
        delete graveyard[i];
    }
    graveyard.clear();
}

void Jit::joinChunk(JitBlock *block) {
    // List a block with new code in the chunk being generated into
    if (chunks.empty() || block->chunk >= 0) return;
    block->chunk = codeChunk;
    block->chunkPos = chunks[codeChunk].size();
    chunks[codeChunk].push_back(block);
}

void Jit::leaveChunk(JitBlock *block) {
    // Take a block out of its chunk's list, filling its place with the last block there
    if (block->chunk < 0) return;
    std::vector<JitBlock*> &list = chunks[block->chunk];
    list[block->chunkPos] = list.back();
    list[block->chunkPos]->chunkPos = block->chunkPos;
    list.pop_back();
    block->chunk = block->chunkPos = -1;
}

void Jit::evictChunk() {
    // Drop the blocks of the chunk with the fewest, other than the one being generated into, so it can be used again
    // Blocks still in use are compiled again as they run, which is far less than all code at once
    int best = -1;
    for (int i = 0; i < int(chunks.size()); i++)
        if (i != codeChunk && (best < 0 || chunks[i].size() < chunks[best].size())) best = i;
    if (best < 0) return;
    EP_INC(EC_JIT_EVICTS);
    std::vector<JitBlock*> blocks = chunks[best];
    for (size_t i = 0; i < blocks.size(); i++)
        retire(blocks[i]);
    emptyGraveyard();
}

void Jit::addLinked(JitBlock *block) {
    // Remember that a block has jumps linked to it
    if (block->linkedPos >= 0) return;
    block->linkedPos = linkedBlocks.size();
    linkedBlocks.push_back(block);
}

void Jit::unlinkIncoming(JitBlock *block) {
    // Send jumps linked to a block through the dispatcher again, waiting to relink if it's compiled again
    // Patching code has to wait until nothing is running, so it's queued
    uint32_t key = block->address | block->thumb;
    for (size_t i = 0; i < block->incoming.size(); i++) {
        JitBlock *owner = block->incoming[i].first;
        uint32_t *site = block->incoming[i].second;
        for (size_t j = 0; j < owner->links.size(); j++)
            if (owner->links[j].site == site) owner->links[j].target = nullptr;
        pendingLinks.insert(std::make_pair(key, block->incoming[i]));
        unlinks.push_back(site);
    }
    block->incoming.clear();
}

void Jit::removeLinks(JitBlock *block) {
    // Forget the jumps in a block's code, which won't run again
    for (size_t i = 0; i < block->links.size(); i++) {
        JitLink &link = block->links[i];
        if (link.target) {
            std::vector<std::pair<JitBlock*, uint32_t*>> &in = link.target->incoming;
            for (size_t j = 0; j < in.size(); j++) {
                if (in[j].second != link.site) continue;
                in.erase(in.begin() + j);
                break;
            }
        }
        else {
            auto range = pendingLinks.equal_range(link.key);
            for (auto it = range.first; it != range.second; it++) {
                if (it->second.second != link.site) continue;
                pendingLinks.erase(it);
                break;
            }
        }
    }
    block->links.clear();
}

JitBlock *Jit::lookup(uint32_t address, bool thumb) {
    // Find a compiled block with generated code for a guest address, if there is one
    uint8_t *host = codeMap()[address >> 12];
    if (!host) return nullptr;
    int index = tableIndex(host + (address & 0xFFF));
    if (index < 0) return nullptr;
    JitBlock *block = table[index];
    return (block && block->address == address && block->thumb == thumb && block->code) ? block : nullptr;
}

void Jit::linkBlock(JitBlock *block, std::vector<uint32_t*> &patched) {
    // Link a new block's jumps to blocks that already exist, and link waiting jumps to the new block
    // This is called while the codegen area is writable, and the patched jumps need flushing
    for (size_t i = 0; i < block->links.size(); i++) {
        JitLink &link = block->links[i];
        JitBlock *target = lookup(link.key & ~1, link.key & 1);
        if (target && target != block) {
            patchJump(link.site, (uint8_t*)target->code + (link.sameLine ? target->afterFetch : 0));
            link.target = target;
            target->incoming.push_back(std::make_pair(block, link.site));
            addLinked(target);
            patched.push_back(link.site);
        }
        else {
            pendingLinks.insert(std::make_pair(link.key, std::make_pair(block, link.site)));
        }
    }
    auto range = pendingLinks.equal_range(block->address | block->thumb);
    for (auto it = range.first; it != range.second;) {
        JitBlock *owner = it->second.first;
        uint32_t *site = it->second.second;
        bool sameLine = false;
        for (size_t j = 0; j < owner->links.size(); j++) {
            if (owner->links[j].site != site) continue;
            owner->links[j].target = block;
            sameLine = owner->links[j].sameLine;
        }
        patchJump(site, (uint8_t*)block->code + (sameLine ? block->afterFetch : 0));
        block->incoming.push_back(it->second);
        addLinked(block);
        patched.push_back(site);
        it = pendingLinks.erase(it);
    }
}

void Jit::protect(int page) {
    // Unmap every mirror of a page from the write maps, so writes to it go through the JIT
    // Mirrors are only unmapped if they point to the page, in case something else is mapped over them
    // Main RAM and WRAM can be written by either CPU; ITCM only appears in the ARM9's lower addresses
    // In DSi mode, main RAM also appears at 0x0C000000
    Memory &mem = core->memory;
    uint8_t *host = pageHost(page);
    codePages++;
    if (uintptr_t(host - mem.instrTcm) < 0x8000) {
        for (uint32_t i = 0; i < 0x02000; i++)
            if (mem.writeMap9A[i] == host) mem.writeMap9A[i] = nullptr;
        return;
    }
    // Main RAM is mapped at its offset within each mirror by the RAM mask, so only those pages can point to it, unless
    // it's the GBA's, which mirrors less of it
    bool ram = uintptr_t(host - mem.ram) < mem.ramSize;
    uint32_t first = 0, step = 1;
    if (ram && !core->gbaMode) {
        uint32_t offset = host - mem.ram, mask = mem.ramMask();
        if (offset & ~mask) return;
        first = offset >> 12;
        step = (mask + 1) >> 12;
    }
    for (int area = 0; area < ((ram && core->dsiMode) ? 2 : 1); area++) {
        uint32_t start = area ? 0x0C000 : ram ? 0x02000 : 0x03000;
        for (uint32_t i = start + first; i < start + 0x1000; i += step) {
            if (mem.writeMap9A[i] == host) mem.unmapJit(mem.writeMap9A, i);
            if (mem.writeMap9B[i] == host) mem.unmapJit(mem.writeMap9B, i);
            if (mem.writeMap7[i] == host) mem.unmapJit(mem.writeMap7, i);
        }
    }
}

bool Jit::writeCode(uint8_t *host, int size) {
    // Check if a write overlaps compiled code, and return whether the page still has code after it
    int page = pageIndex(host);
    if (page < 0) return false;
    JitPage &p = pages[page];
    bool overlap = false;
    for (int i = 0; i < size; i += 2)
        if (p.covered[((uintptr_t(host) + i) & 0xFFF) >> 1]) overlap = true;

    // Invalidate every block that overlaps the write
    // After several such writes, the page is probably being loaded over, so drop all of its code; the page can then be
    // mapped back, which makes the rest of the writes much faster
    // Code that overwrites its own page would keep compiling itself again, so each time takes twice as many writes,
    // until it's more than a page can hold and blocks only go when they're overwritten
    if (overlap) {
        notePatch(p, host, size);
        bool clear = ++p.overwrites >= (8 << p.cleared);
        if (clear) {
            p.overwrites = 0;
            if (p.cleared < 10) p.cleared++;
        }
        hitBlocks.clear();
        for (size_t i = 0; i < p.blocks.size(); i++)
            if (clear || (host < p.blocks[i]->end && host + size > p.blocks[i]->start))
                hitBlocks.push_back(p.blocks[i]);
        for (size_t i = 0; i < hitBlocks.size(); i++)
            retire(hitBlocks[i]);
    }
    return !p.blocks.empty();
}

void Jit::notePatch(JitPage &p, uint8_t *host, int size) {
    // Code that patches one of its own instructions over and over would be compiled again after every write, as Golden
    // Sun: Dark Dawn's title screen does, switching an instruction in ITCM between a branch and a move dozens of times a
    // frame; once the same word is written over 8 times in a frame, it's left to the interpreter, so blocks stop before
    // it and writes there have no code to drop. Loading code over old code writes each word once, so it's not affected
    uintptr_t word = uintptr_t(host) & ~3;
    JitPatch &patch = patches[(word >> 2) & (PATCH_SIZE - 1)];
    uint32_t frame = core->gpu.frameNumber;
    if (patch.word != word || patch.frame != frame) {
        patch.word = word;
        patch.frame = frame;
        patch.count = 0;
    }
    if (++patch.count < 8) return;
    for (uintptr_t half = uintptr_t(host) & ~1; half < uintptr_t(host) + size; half += 2)
        p.patchedBits[(half & 0xFFF) >> 6] |= BIT(((half & 0xFFF) >> 1) & 31);
    p.patched = true;
}

bool Jit::isPatched(const JitPage &p, uint8_t *host, int size) {
    // Check if any halfword of an instruction is left to the interpreter
    for (uintptr_t half = uintptr_t(host); half < uintptr_t(host) + size; half += 2)
        if (p.patchedBits[(half & 0xFFF) >> 6] & BIT(((half & 0xFFF) >> 1) & 31)) return true;
    return false;
}

bool Jit::guardMatches(const JitBlock *block) {
    // Check if a patched instruction's block has the value there now
    uint32_t op = readLsb<uint32_t>(block->start);
    for (int i = 0; i < block->variantCount; i++)
        if (block->variants[i] == op) return true;
    return false;
}

bool Jit::run(const uint32_t *limit) {
    // Leave code in a page that can't be compiled to the interpreter straight away, since this is called for every
    // instruction there; the DSi's launcher runs ARM7 code from NWRAM while starting a title
    Interpreter &arm = core->interpreter[arm7];
    bool thumb = arm.cpsr & BIT(5);
    uint32_t address = arm.registersUsr[15] - (thumb ? 2 : 4);
    uint32_t &noCode = noCodePages[(address >> 12) & (NO_CODE_SIZE - 1)];
    if (noCode == (address >> 12) + 1) return false;

    // The ARM7's BIOS is timed at full speed, unlike the rest of the ARM7's code; the interpreter counts by where the
    // program counter reads, so the last instructions of the DSi's, which compiled code would count by where its block
    // starts, are left to it
    if (arm7 && address >= 0xFE00 && address < 0x10000) return false;

    // Put back unlinked jumps and delete blocks that were invalidated, now that none are running
    emptyGraveyard();

    // Set up code generation the first time it's possible, since it only works from one CPU core
    // This happens here so it's done by the thread that runs the emulator
#ifdef JIT_LOG
    static bool logged = false;
    if (!logged) {
        logged = true;
        JLOG("run: core %u, thread %p, priority %d, affinity %X", OSGetCoreId(), OSGetCurrentThread(),
            OSGetThreadPriority(OSGetCurrentThread()), OSGetThreadAffinity(OSGetCurrentThread()));
    }
#endif
    if (!codeArea && !codeFailed)
        initCodegen();

    // Code generated with fast timing, for the ARM9's other speed or for the ARM7's other timing counts cycles
    // differently, so start over if any changed
    bool fullSpeed = arm7 && core->interpreter[1].fullSpeedWram;
    if (bool(Settings::fastTiming) != codeFast || nextHalfCycles != halfCycles || fullSpeed != codeFullSpeed) {
        reset();
        emptyGraveyard();
        codeFast = Settings::fastTiming;
        halfCycles = nextHalfCycles;
        codeFullSpeed = fullSpeed;
    }

    // Find the host memory for the next instruction, if it's somewhere code can be compiled from
    uint8_t *host = codeMap()[address >> 12];
    if (!host) {
        noCode = (address >> 12) + 1;
        return false;
    }
    host += address & 0xFFF;
    int index = tableIndex(host);
    if (index < 0) {
        noCode = (address >> 12) + 1;
        return false;
    }

    // Look up the block, compiling it if it's missing or was compiled for another address or mode
    // If generated code is close to filling its area, empty the chunk of it with the fewest blocks to make room, or
    // start over if that didn't work
    JitBlock *block = table[index];
    uint32_t guardPrev = 0;
    // Only the ARM9 running alone runs them, see generate, at its own speed and cost; otherwise the run loop's
    // interpreter does, as it times them, between the two CPUs or with an odd half cycle
    bool alone = *limit == 0xFFFFFFFF && !halfCycles && !core->memory.arm9Cost &&
        !(!arm7 && core->interpreter[0].fullSpeedItcm && Interpreter::itcm(address));
    if (block && block->guard && block->address == address && block->thumb == thumb && !alone) return false;
    if (block && block->guard && block->address == address && block->thumb == thumb && !guardMatches(block)) {
        // An instruction that keeps being patched was patched to something its block doesn't have, so compile it
        // again for that and what it was
        guardPrev = block->variants[0];
        block = nullptr;
    }
    if (!block || block->address != address || block->thumb != thumb) {
        // An instruction that keeps being patched gets a block of its own with generated code, see notePatch, or is
        // run by the interpreter
        int page = pageIndex(host);
        if (page >= 0 && pages[page].patched && isPatched(pages[page], host, thumb ? 2 : 4) &&
                (thumb || !alone || !codeArea || testing || OSGetCoreId() != codeCore))
            return false;
        if (codeFull()) {
            evictChunk();
            if (codeFull()) {
                reset();
                emptyGraveyard();
            }
        }
        EP_START(comp);
#if defined(PROFILE_EMU) && defined(HEARTBEAT)
        uint8_t *codeBefore = codePtr;
#endif
        JS_START(compileStart);
        block = compile(address, thumb, host, index, guardPrev);
        JS_ADD(JS_TOTAL, compileStart);
#ifdef JIT_SPLIT
        jitSplitBlocks++;
#endif
        EP_ADD(EP_COMPILE, comp);
        EP_INC(EC_JIT_COMPILED);
#if defined(PROFILE_EMU) && defined(HEARTBEAT)
        // Log the block with the code it generated, for the frame tracer
        uint32_t opcodes[MAX_INSTRS];
        uint32_t count = std::min<size_t>(block->instrs.size(), MAX_INSTRS);
        for (uint32_t i = 0; i < count; i++)
            opcodes[i] = block->instrs[i].opcode;
        EmuProfile::traceBlock(EmuProfile::TRACE_BLOCK, arm7, address | thumb, codeBefore, codePtr, opcodes, count);
#endif
    }

    // Cache the block so running code can jump to it, and run it
    JitCacheEntry &entry = cacheEntry(cacheKey(address, thumb));
    entry.key = cacheKey(address, thumb);
    entry.code = block->code ? block->code : codeDispatchMiss; // Generated code jumps to it without looking
    entry.block = block;
    if ((address >> 24) == 0x03 && !wramFull) {
        wramEntries.push_back(&entry - cache);
        wramFull = wramEntries.size() >= MAX_WRAM_ENTRIES;
    }
    execute(block, limit);
    return true;
}

int Jit::interleave(const uint32_t *limit) {
    // Called after an instruction when the next one can't run straight away, with the global cycles
    // still at the start of that instruction; returns whether the CPU can continue
    // The ARM7 always stops, letting its run loop decide what's next, since only the ARM9 or a task can be due
    // With only the ARM9 running, it stops, and the run loop catches up the global cycles
    if (arm7) return 0;
    // With fast timing, the ARM7 catches up from behind and the ARM9 gets a new slice, like the run loop does
    // If only compiled code changed, the ARM9 has to stop to look it up again, but it's not time for anything else yet
    if (limit == &core->sliceLimit) {
        uint32_t next = core->interpreter[0].cycles;
        if (next <= *limit && next < core->events[0].cycles) {
            core->globalCycles = next;
            return 0;
        }
        if (!Interpreter::runArm7Behind(*core)) return 0;
        core->sliceLimit = core->interpreter[1].cycles + core->sliceSize();
        return !codeChanged;
    }
    if (limit == &core->singleLimit)
        return runTasks();
    if (limit != &core->interpreter[1].cycles)
        return 0;

    // Otherwise run the ARM7 like the interpreter's loop would, until the ARM9 or a task is due
    return Interpreter::runArm7UntilArm9(*core) && !codeChanged;
}

int Jit::runTasks() {
    // With the ARM9 running alone, run the tasks that are due like the run loop would, then go on through the
    // dispatcher if they left the CPU as it was, which finds the block the run loop would; leaving and coming back costs
    // much more than the tasks often do. It stops if a task took an interrupt, changed code or the CPU's speed, or
    // stopped the run loop, which then returns. Returns 2 to dispatch, or 0 to stop
    Interpreter &arm = core->interpreter[0];
    if (codeChanged) return 0;
    uint32_t pc = arm.registersUsr[15], cpsr = arm.cpsr;
    // The run loop fills the pipeline before going on, which can read memory with side effects outside mapped pages
    if (!core->memory.readMap9A[(pc - 4) >> 12] || !core->memory.readMap9A[pc >> 12]) return 0;
    arm.lazyPipeline = false;
    EP_START(tasks);
    do {
        core->globalCycles = core->events[0].cycles;
        while (core->events[0].cycles <= core->globalCycles) {
            EP_TASK(*core);
            core->events.popFront();
        }
        if (!core->running.exchange(true)) {
            core->leaveRun = true;
            break;
        }
        core->globalCycles = std::max(core->globalCycles, arm.cycles);
    }
    while (core->events[0].cycles <= arm.cycles);
    EP_ADD(EP_TASKS, tasks);
    arm.lazyPipeline = true;
    if (core->leaveRun || codeChanged || arm.registersUsr[15] != pc || arm.cpsr != cpsr || arm.halted ||
            Settings::fastTiming != codeFast || nextHalfCycles != halfCycles)
        return 0;
    return 2;
}

void Jit::writeCpsrCall(Interpreter *arm, uint32_t opcode, uint32_t value) {
    // Let generated code write the CPSR the interpreter's way
    arm->writeCpsr(opcode, value);
}

void Jit::restoreCpsrCall(Interpreter *arm, uint32_t before) {
    // Let generated code restore the CPSR the interpreter's way
    arm->restoreCpsr(before);
}

bool Jit::half(const JitBlock *block) {
    // Check if a block's cycles count half, as for the DSi's ARM9 at 133MHz, or code in the instruction TCM of a game
    // whose ARM9 counts that at its own speed
    return halfCycles || (!arm7 && core->interpreter[0].fullSpeedItcm && Interpreter::itcm(block->address));
}

bool Jit::pollsGxStat(JitBlock *block, size_t index) {
    // Check if a block's instructions from an index are a loop that only reads a register and tests it until it changes,
    // like games waiting on GXSTAT for the geometry engine to finish: LDR Rd,[Rn,#imm], then TST/TEQ/CMP/CMN Rd,#imm,
    // then a conditional branch back to the load; the block can go on with what runs after the loop. The branch can
    // also go forward to a second test of the same register and a branch back, as in the SDK's card reads, which wait
    // on ROMCTRL with the word ready bit skipping the part that takes the word, see pollsAround; that's only for an ARM9
    // counting half cycles, which spins there long enough for skipping to pay, since the cartridge then waits its gaps
    // too, while at the DS's own speed the next word is mostly too close and the call each time around costs more
    // At 133MHz, or a title's ARM9 at full speed, cycles count half, which with fast timing only rounds each check's
    // down; exact timing keeps an odd half for the next instruction, and is left out, as is code in the instruction TCM
    bool itcm = core->interpreter[0].fullSpeedItcm && Interpreter::itcm(block->address);
    if (arm7 || block->thumb || itcm || (halfCycles && !codeFast) || testing || block->instrs.size() < index + 3)
        return false;
    uint32_t load = block->instrs[index].opcode, test = block->instrs[index + 1].opcode, branch = block->instrs[index + 2].opcode;
    uint32_t rd = (load >> 12) & 0xF, rn = (load >> 16) & 0xF;
    if ((load & 0xFF700000) != 0xE5100000 || rd == rn || rd == 15 || rn == 15) return false;
    if ((test & 0xFF90F000) != 0xE3100000 || ((test >> 16) & 0xF) != rd) return false;
    if ((branch & 0x0F000000) != 0x0A000000 || (branch >> 28) >= 0xE) return false;
    uint32_t address = block->address + index * 4, test2, branch2;
    if (address + 16 + ((int32_t)(branch << 8) >> 6) == address) return true;
    return halfCycles && pollsAround(address, load, branch, test2, branch2);
}

bool Jit::pollsAround(uint32_t address, uint32_t load, uint32_t branch, uint32_t &test2, uint32_t &branch2) {
    // Check if a poll whose load is at an address has its branch go forward over a few instructions to a second test of
    // the loaded register and a conditional branch back to the load, and give those two; they're read from memory, since
    // they can be in another block, and checked again each time the loop is skipped, in case the code changed
    uint32_t target = address + 16 + ((int32_t)(branch << 8) >> 6);
    if (target <= address + 12 || target > address + 0x40) return false;
    test2 = core->memory.read<uint32_t>(false, target);
    branch2 = core->memory.read<uint32_t>(false, target + 4);
    if ((test2 & 0xFF90F000) != 0xE3100000 || ((test2 >> 16) & 0xF) != ((load >> 12) & 0xF) || (test2 >> 28) != 0xE)
        return false;
    if ((branch2 & 0x0F000000) != 0x0A000000 || (branch2 >> 28) >= 0xE) return false;
    return target + 12 + ((int32_t)(branch2 << 8) >> 6) == address;
}

uint32_t Jit::skipPoll(uint32_t load, uint32_t test, uint32_t branch, uint32_t cycles, uint32_t next, uint32_t address) {
    // Called at the start of a loop that pollsGxStat found, with the global cycles and when something else has to run
    // GXSTAT only changes when a task runs, or when the CPU writes, which the loop doesn't, so while the loop waits on
    // it, every time around reads the same value and leaves the same register and flags; skip as many times around as
    // finish before something else has to run, and return their cycles. The time around that reaches that point still
    // runs, so it stops in the same place. ROMCTRL is the same, except that the ARM9's next word can be ready without a
    // task, at a time the cartridge notes, so the times around skipped also have to read before that
    Interpreter &arm = core->interpreter[0];
    uint32_t offset = load & 0xFFF;
    uint32_t reg = *arm.registers[(load >> 16) & 0xF] + ((load & BIT(23)) ? offset : -offset);
    if (reg != 0x4000600 && reg != 0x40001A4) return 0;
    uint32_t test2 = 0, branch2 = 0;
    bool around = (address + 16 + ((int32_t)(branch << 8) >> 6) != address);
    if (around && !pollsAround(address, load, branch, test2, branch2)) return 0;

    // With exact timing, each time around has to take the same cycles, so leave it to the loop while a line of its code
    // isn't in the code cache yet: the time around that fetches it takes longer, and skipping would land out of step
    // with the interpreter; fast timing's cycles are only close anyway, and the check costs time in every skip
    Cp15 &cp15 = core->cp15;
    uint32_t target = address + 16 + ((int32_t)(branch << 8) >> 6);
    if (!codeFast && cp15.codeCache && (cp15.codeMissing(address) || cp15.codeMissing(address + 8) ||
            (around && (cp15.codeMissing(target) || cp15.codeMissing(target + 4)))))
        return 0;
    uint32_t limit = next, word;
    if (reg == 0x40001A4 && core->cartridgeNds.wordNoted(word)) {
        if (int32_t(word - cycles) <= 0) return 0;
        if (int32_t(word - cycles) < int32_t(next - cycles)) limit = word;
    }

    // Run the load and the tests the interpreter's way, which is what each time around leaves; going around the
    // second way, the first branch skips to the second test, and the times around are two checks, one for each block
    uint32_t *rd = arm.registers[(load >> 12) & 0xF];
    uint32_t value = *rd, cpsr = arm.cpsr;
    auto run = [&](uint32_t op) { return (arm.*Interpreter::armInstrs[((op >> 16) & 0xFF0) | ((op >> 4) & 0xF)])(op); };
    auto scale = [&](uint32_t c) {
        if (!halfCycles) return c; // Each check's cycles count like the post-instruction stubs count them
        return core->memory.arm9Cost ? (c * core->memory.arm9Cost + 128) >> 8 : c >> 1;
    };
    uint32_t loop = run(load);
    loop += run(test) + 3;
    bool loops = Interpreter::condition[((branch >> 24) & 0xF0) | (arm.cpsr >> 28)];
    if (around && loops) {
        loop = scale(loop) + scale(run(test2) + 3);
        loops = Interpreter::condition[((branch2 >> 24) & 0xF0) | (arm.cpsr >> 28)];
    }
    else {
        loop = scale(loop);
    }
    if (loop && loops && limit - cycles <= next - cycles && limit > cycles && limit - 1 - cycles >= loop)
        return (limit - 1 - cycles) / loop * loop;

    // Otherwise leave it all for the loop to do
    *rd = value;
    arm.cpsr = cpsr;
    return 0;
}

uint32_t Jit::skipPollCall(Jit *jit, uint32_t load, uint32_t test, uint32_t branch, uint32_t cycles, uint32_t next,
        uint32_t address) {
    // Entry point for generated code
    return jit->skipPoll(load, test, branch, cycles, next, address);
}

uint32_t Jit::sendsWords(JitBlock *block, size_t index) {
    // Check if a block's instruction at an index is the branch back of a loop that sends words from memory to one address,
    // like the SDK's MI_CpuSend32 that games feed GXFIFO with: CMP Ra,Rb, then LDMLTIA Ra!,{Rv}, then STRLT Rv,[Rp], then
    // BLT back to the CMP; returns the four registers packed, or 0. It's only for fast timing, whose checks the helper
    // follows
    if (arm7 || block->thumb || half(block) || testing || !codeFast || index < 3 || index >= block->instrs.size()) return 0;
    uint32_t cmp = block->instrs[index - 3].opcode, load = block->instrs[index - 2].opcode;
    uint32_t store = block->instrs[index - 1].opcode, branch = block->instrs[index].opcode;
    uint32_t ra = (cmp >> 16) & 0xF, rb = cmp & 0xF, rp = (store >> 16) & 0xF, rv = (store >> 12) & 0xF;
    if ((cmp & 0xFFF0FFF0) != 0xE1500000 || (load & 0xFFFF0000) != (0xB8B00000 | (ra << 16)) || (load & 0xFFFF) != BIT(rv))
        return 0;
    if ((store & 0xFFF00FFF) != 0xB5800000 || branch != 0xBAFFFFFB) return 0;
    if (ra == 15 || rb == 15 || rp == 15 || rv == 15 || rv == ra || rv == rb || rv == rp || rp == ra) return 0;
    return 0x10000 | (ra << 12) | (rb << 8) | (rv << 4) | rp;
}

uint32_t Jit::refreshNext(const uint32_t *limit) {
    // When generated code stops next, worked out like its refresh stub does after anything that could change it
    uint32_t next = core->events[0].cycles, stop = *limit + 1;
    if (stop != 0 && stop < next) next = stop;
    return codeChanged ? 0 : next;
}

int Jit::sendWords(uint32_t address, uint32_t regs, const uint32_t *limit, uint32_t cycles, uint32_t next) {
    // Called when a loop that sendsWords found goes back to its start at an address, with the global cycles and when to
    // stop next, after the branch's check. Each time around
    // that sends to GXFIFO from mapped memory goes here instead, doing what the generated code would: the memory routine
    // storing the cycles before the store and refreshing after it, the check after the store with the run's cycles, then
    // the branch's, and when a check has to stop, the slow path's call to interleave, with the program counter and cycles
    // it would see. The generated code goes on with the loop from its start, which is left for anything else, like the
    // last time around; it returns 2 if it went around none, so the generated code's cycles stay as they are, and 1 if
    // the generated code has to refresh them, which reads the global cycles that are stored for it, since nothing else
    // reads them before they're next stored. It returns 0 if the CPU has to stop, like the slow path's exit
    Interpreter &arm = core->interpreter[0];
    Memory &memory = core->memory;
    Cp15 &cp15 = core->cp15;
    uint32_t *ra = arm.registers[(regs >> 12) & 0xF], *rb = arm.registers[(regs >> 8) & 0xF];
    uint32_t *rv = arm.registers[(regs >> 4) & 0xF], *rp = arm.registers[regs & 0xF];
    bool sent = false;
    auto check = [&](uint32_t taken) {
        uint32_t after = cycles + taken;
        if (after < next) {
            cycles = after;
            return true;
        }
        arm.cycles = after;
        core->globalCycles = cycles;
        bool go = interleave(limit);
        cycles = core->globalCycles;
        next = refreshNext(limit);
        return go;
    };

    while (true) {
        uint32_t a = *ra, b = *rb, p = *rp;
        uint8_t *data = memory.readMap9A[a >> 12];
        if ((int32_t)a >= (int32_t)b || (p & ~0x3F) != 0x4000400 || memory.writeMap9A[p >> 12] || !data) break;
        if (cp15.codeCache && (cp15.codeMissing(address) || cp15.codeMissing(address + 12))) break;

        // CMP, then LDM, which writes back first
        uint32_t result = a - b;
        arm.cpsr = (arm.cpsr & ~0xF0000000) | (result & BIT(31)) | ((result == 0) << 30) | ((a >= b) << 29) |
            ((((a ^ b) & (a ^ result)) >> 31) << 28);
        *ra = a + 4;
        uint32_t value = readLsb<uint32_t>(&data[a & 0xFFC]);
        *rv = value;

        // STR, through the memory routine, which stores the cycles first and refreshes after; GXFIFO is the first thing
        // the memory handlers check for
        arm.cycles = cycles;
        core->globalCycles = cycles;
        core->gpu3D.writeGxFifoWord(value);
        sent = true;
        cycles = core->globalCycles;
        next = refreshNext(limit);
        arm.registersUsr[15] = address + 16;
        if (!check(4)) return 0;

        // BLT, taken, which stores where it goes first
        arm.registersUsr[15] = address + 4;
        if (!check(3)) return 0;
    }
    if (!sent) return 2;
    core->globalCycles = cycles;
    return 1;
}

int Jit::sendWordsCall(Jit *jit, uint32_t address, uint32_t regs, const uint32_t *limit, uint32_t cycles, uint32_t next) {
    // Entry point for generated code
    return jit->sendWords(address, regs, limit, cycles, next);
}

int Jit::interleaveCall(Jit *jit, const uint32_t *limit) {
    // Entry point for generated code
    return jit->interleave(limit);
}

void Jit::execute(JitBlock *block, const uint32_t *limit) {
    // Let jumps skip filling the pipeline, since it only matters once the interpreter takes over
    Interpreter &arm = core->interpreter[arm7];
    arm.lazyPipeline = true;
    running = true;
    codeChanged = 0;

    // Run generated code if there is any, which only works on the codegen core
    if (block->code && OSGetCoreId() == codeCore) {
#ifdef JIT_LOG
        static uint32_t entries = 0;
        bool log = (++entries <= 200) || (entries % 100000) == 0;
        if (log) JLOG("enter %u: %08X %s code %p", entries, block->address, block->thumb ? "T" : "A", block->code);
#endif
        HB_SET(HB_JIT_BLOCK, block->address);
        HB_SET(HB_JIT_INSIDE, 1);
        HB_INC(HB_JIT_ENTRIES);
        ((void(*)(Interpreter*, EventQueue*, const uint32_t*, void*, uint32_t*, JitCacheEntry*))
            codeEnter)(&arm, &core->events, limit, block->code, &core->globalCycles, cache);
        HB_SET(HB_JIT_INSIDE, 0);
#ifdef JIT_LOG
        if (log) JLOG("exit %u: pc %08X cycles %u", entries, arm.registersUsr[15], arm.cycles);
#endif
        block = nullptr;
    }

    // Run each instruction like the interpreter does, setting the program counter as if it was fetched
    // When the next instruction can't follow straight away, the other CPU and scheduler are handled like the
    // interpreter would; otherwise execution continues into the next block if it's cached
    while (block) {
        uint32_t step = block->thumb ? 2 : 4;
        uint32_t pc = block->address + step * 2;
        size_t count = block->instrs.size();
        bool stop = false;
        for (size_t i = 0; i < count; i++, pc += step) {
            JitInstr &instr = block->instrs[i];
            arm.registersUsr[15] = pc;
            if (!arm7) EP_INC(EC_INTERP9);

            // A line the ARM9's code cache doesn't hold is fetched first, like an instruction before this one that
            // only takes time, with the program counter where the run loop would have it
            Cp15 &cp15 = core->cp15;
            bool fetch = !arm7 && cp15.codeCache && cp15.codeMissing(pc - step * 2);
            int cycles;
            if (fetch) {
                cycles = cp15.codeMiss(pc - step * 2) << halfCycles;
                arm.registersUsr[15] = pc - step;
            }
            else if (block->thumb) {
                cycles = (arm.*instr.thumb)(instr.opcode);
            }
            else {
                switch (Interpreter::condition[((instr.opcode >> 24) & 0xF0) | (arm.cpsr >> 28)]) {
                    case 0: cycles = 1; break; // False
                    case 2: cycles = arm.handleReserved(instr.opcode); break; // Reserved
                    default: cycles = (arm.*instr.arm)(instr.opcode); break;
                }
            }

            // Count the cycles, doubled for the half-speed ARM7 and halved for the DSi's ARM9, and continue to the next
            // instruction if nothing else needs to run first
            // An instruction that took no time also stops at the limit, since the run loop would run the ARM7 next if
            // it was due when the instruction started, which is now
            if (half(block)) cycles = arm.dsiCycles(cycles);
            else if (arm7) cycles = arm.arm7Cycles(cycles, pc);
            uint32_t next = core->globalCycles + cycles;
            arm.cycles = next;
            if (next > *limit || (!cycles && next == *limit) || next >= core->events[0].cycles || codeChanged) {
                if (!interleave(limit)) {
                    stop = true;
                    break;
                }
            }
            else {
                core->globalCycles = next;
            }
            if (fetch) {
                // Run the instruction now that its line is there
                i--;
                pc -= step;
                continue;
            }
            if (arm.registersUsr[15] != pc || bool(arm.cpsr & BIT(5)) != block->thumb) break; // Jumped or switched
        }
        if (stop) break;

        // Find the next block in the cache, or stop and let the run loop look it up
        bool thumb = arm.cpsr & BIT(5);
        uint32_t address = arm.registersUsr[15] - (thumb ? 2 : 4);
        JitCacheEntry &entry = cacheEntry(cacheKey(address, thumb));
        if (entry.key != cacheKey(address, thumb) || !entry.block || entry.block->guard)
            break;
        block = entry.block;
    }

    // The program counter is always past the next instruction here, but the pipeline needs filling
    arm.pipelineStale = true;
    arm.lazyPipeline = false;
    running = false;
}
