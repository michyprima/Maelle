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

// Runs melonDS's core without its frontend: boots a ROM directly, then takes the machine over from what the Mac harness's
// melondump= option saved after loading a Maelle state, and plays on with the same inputs, saving the screens, so a glitch
// can be checked against another emulator from the moment a state was saved; see README.md
#define private public
#define protected public
#include "NDS.h"
#include "NDSCart.h"
#include "GPU.h"
#include "SPU.h"
#include "Platform.h"
#include "SPI_Firmware.h"
#undef protected
#undef private
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <unistd.h>

using namespace melonDS;

// ---- Platform ----
namespace melonDS::Platform {
void SignalStop(StopReason, void*) {}
static FILE *F(FileHandle *h) { return (FILE*)h; }
std::string GetLocalFilePath(const std::string& f) { return f; }
FileHandle* OpenFile(const std::string& path, FileMode mode) {
    const char *m = (mode & FileMode::Write) ? ((mode & FileMode::Read) ? "r+b" : "wb") : "rb";
    if ((mode & FileMode::Write) && (mode & FileMode::Read) && access(path.c_str(), F_OK)) m = "w+b";
    return (FileHandle*)fopen(path.c_str(), m);
}
FileHandle* OpenLocalFile(const std::string& path, FileMode mode) { return OpenFile(path, mode); }
bool FileExists(const std::string& n) { return access(n.c_str(), F_OK) == 0; }
bool LocalFileExists(const std::string& n) { return FileExists(n); }
bool CheckFileWritable(const std::string&) { return true; }
bool CheckLocalFileWritable(const std::string&) { return true; }
bool CloseFile(FileHandle* f) { return fclose(F(f)) == 0; }
bool IsEndOfFile(FileHandle* f) { return feof(F(f)); }
bool FileReadLine(char* s, int c, FileHandle* f) { return fgets(s, c, F(f)); }
u64 FilePosition(FileHandle* f) { return ftell(F(f)); }
bool FileSeek(FileHandle* f, s64 o, FileSeekOrigin w) { return fseek(F(f), o, w == FileSeekOrigin::Start ? SEEK_SET : w == FileSeekOrigin::Current ? SEEK_CUR : SEEK_END) == 0; }
void FileRewind(FileHandle* f) { rewind(F(f)); }
u64 FileRead(void* d, u64 s, u64 c, FileHandle* f) { return fread(d, s, c, F(f)); }
bool FileFlush(FileHandle* f) { return fflush(F(f)) == 0; }
u64 FileWrite(const void* d, u64 s, u64 c, FileHandle* f) { return fwrite(d, s, c, F(f)); }
u64 FileWriteFormatted(FileHandle* f, const char* fmt, ...) { va_list a; va_start(a, fmt); int r = vfprintf(F(f), fmt, a); va_end(a); return r; }
u64 FileLength(FileHandle* f) { long p = ftell(F(f)); fseek(F(f), 0, SEEK_END); long l = ftell(F(f)); fseek(F(f), p, SEEK_SET); return l; }
void Log(LogLevel l, const char* fmt, ...) { if (l < Warn) return; va_list a; va_start(a, fmt); vfprintf(stderr, fmt, a); va_end(a); }
struct Thread { std::thread t; };
Thread* Thread_Create(std::function<void()> f) { return new Thread{std::thread(f)}; }
void Thread_Free(Thread* t) { if (t->t.joinable()) t->t.detach(); delete t; }
void Thread_Wait(Thread* t) { t->t.join(); }
struct Semaphore { std::mutex m; std::condition_variable c; int n = 0; };
Semaphore* Semaphore_Create() { return new Semaphore; }
void Semaphore_Free(Semaphore* s) { delete s; }
void Semaphore_Reset(Semaphore* s) { std::lock_guard<std::mutex> l(s->m); s->n = 0; }
void Semaphore_Wait(Semaphore* s) { std::unique_lock<std::mutex> l(s->m); s->c.wait(l, [&]{ return s->n > 0; }); s->n--; }
bool Semaphore_TryWait(Semaphore* s, int ms) { std::unique_lock<std::mutex> l(s->m); if (!s->c.wait_for(l, std::chrono::milliseconds(ms), [&]{ return s->n > 0; })) return false; s->n--; return true; }
void Semaphore_Post(Semaphore* s, int c) { { std::lock_guard<std::mutex> l(s->m); s->n += c; } s->c.notify_all(); }
struct Mutex { std::mutex m; };
Mutex* Mutex_Create() { return new Mutex; }
void Mutex_Free(Mutex* m) { delete m; }
void Mutex_Lock(Mutex* m) { m->m.lock(); }
void Mutex_Unlock(Mutex* m) { m->m.unlock(); }
bool Mutex_TryLock(Mutex* m) { return m->m.try_lock(); }
void Sleep(u64 us) { usleep(us); }
void WriteNDSSave(const u8*, u32, u32, u32, void*) {}
void WriteGBASave(const u8*, u32, u32, u32, void*) {}
void WriteFirmware(const Firmware&, u32, u32, void*) {}
void WriteDateTime(int, int, int, int, int, int, void*) {}
void MP_Begin(void*) {}
void MP_End(void*) {}
int MP_SendPacket(u8*, int, u64, void*) { return 0; }
int MP_RecvPacket(u8*, u64*, void*) { return 0; }
int MP_SendCmd(u8*, int, u64, void*) { return 0; }
int MP_SendReply(u8*, int, u64, u16, void*) { return 0; }
int MP_SendAck(u8*, int, u64, void*) { return 0; }
int MP_RecvHostPacket(u8*, u64*, void*) { return 0; }
u16 MP_RecvReplies(u8*, u64, u16, void*) { return 0; }
int Net_SendPacket(u8*, int, void*) { return 0; }
int Net_RecvPacket(u8*, void*) { return 0; }
void Camera_Start(int, void*) {}
void Camera_Stop(int, void*) {}
void Camera_CaptureFrame(int, u32*, int, int, bool, void*) {}
void Mic_Start(void*) {}
void Mic_Stop(void*) {}
int Mic_ReadInput(s16*, int, void*) { return 0; }
AACDecoder* AAC_Init() { return nullptr; }
void AAC_DeInit(AACDecoder*) {}
bool AAC_Configure(AACDecoder*, int, int) { return false; }
bool AAC_DecodeFrame(AACDecoder*, const void*, int, void*, int) { return false; }
bool Addon_KeyDown(KeyType, void*) { return false; }
void Addon_RumbleStart(u32, void*) {}
void Addon_RumbleStop(void*) {}
float Addon_MotionQuery(MotionQueryType, void*) { return 0; }
DynamicLibrary* DynamicLibrary_Load(const char*) { return nullptr; }
void DynamicLibrary_Unload(DynamicLibrary*) {}
void* DynamicLibrary_LoadFunction(DynamicLibrary*, const char*) { return nullptr; }
}

static std::vector<u8> readFile(const char *p) {
    FILE *f = fopen(p, "rb"); if (!f) { fprintf(stderr, "can't open %s\n", p); exit(1); }
    fseek(f, 0, SEEK_END); long l = ftell(f); fseek(f, 0, SEEK_SET);
    std::vector<u8> d(l); fread(d.data(), 1, l, f); fclose(f); return d;
}

struct Reader {
    std::vector<u8> d; size_t at = 0;
    void get(void *p, size_t n) { memcpy(p, &d[at], n); at += n; }
    u32 u() { u32 v; get(&v, 4); return v; }
};

static void savePpm(NDS &nds, const std::string &path) {
    void *top, *bottom;
    nds.GPU.GetFramebuffers(&top, &bottom);
    FILE *f = fopen(path.c_str(), "wb");
    fprintf(f, "P6\n256 384\n255\n");
    for (int s = 0; s < 2; s++) {
        u32 *fb = (u32*)(s ? bottom : top);
        for (int i = 0; i < 256 * 192; i++) {
            u32 c = fb[i]; // 0xAARRGGBB
            u8 rgb[3] = { u8(c >> 16), u8(c >> 8), u8(c) };
            fwrite(rgb, 1, 3, f);
        }
    }
    fclose(f);
}

static void applyDump(NDS &nds, Reader &r) {
    memcpy(nds.MainRAM, &r.d[r.at], 0x400000); r.at += 0x400000;
    r.get(nds.SharedWRAM, 0x8000); u32 wramCnt = r.u(); r.get(nds.ARM7WRAM, 0x10000);
    r.get(nds.ARM9.ITCM, 0x8000); r.get(nds.ARM9.DTCM, 0x4000);
    GPU &g = nds.GPU;
    r.get(g.VRAM_A, 0x20000); r.get(g.VRAM_B, 0x20000); r.get(g.VRAM_C, 0x20000); r.get(g.VRAM_D, 0x20000);
    r.get(g.VRAM_E, 0x10000); r.get(g.VRAM_F, 0x4000); r.get(g.VRAM_G, 0x4000); r.get(g.VRAM_H, 0x8000); r.get(g.VRAM_I, 0x4000);
    u32 vramCnt[9]; for (int i = 0; i < 9; i++) vramCnt[i] = r.u();
    r.get(g.Palette, 0x800); r.get(g.OAM, 0x800);
    nds.ARM9IOWrite8(0x4000247, wramCnt);
    for (int i = 0; i < 9; i++) nds.ARM9IOWrite8(i < 7 ? 0x4000240 + i : 0x4000241 + i, vramCnt[i]);
    // Palette and OAM changed underneath the renderers' caches,
    // and so did VRAM, which the renderers read through flat copies updated only from the banks marked as written
    g.PaletteDirty = 0xF; g.OAMDirty = 0x3;
    for (int i = 0; i < 9; i++) g.VRAMDirty[i].SetRange(0, 128 * 1024 / VRAMDirtyGranularity);

    for (int c = 0; c < 2; c++) {
        ARM &a = c ? (ARM&)nds.ARM7 : (ARM&)nds.ARM9;
        u32 usr[16], fiq[7], svc[2], abt[2], irq[2], und[2];
        r.get(usr, 64); r.get(fiq, 28); r.get(svc, 8); r.get(abt, 8); r.get(irq, 8); r.get(und, 8);
        u32 cpsr = r.u(), sFiq = r.u(), sSvc = r.u(), sAbt = r.u(), sIrq = r.u(), sUnd = r.u();
        u32 halted = r.u(), ime = r.u(), ie = r.u(), irf = r.u(), next = r.u(); r.u(); r.u();
        // melonDS keeps the current mode's registers in R and the others' banked copies aside; go through System mode
        for (int i = 0; i < 16; i++) a.R[i] = usr[i];
        for (int i = 0; i < 7; i++) a.R_FIQ[i] = fiq[i];
        a.R_FIQ[7] = sFiq;
        a.R_SVC[0] = svc[0]; a.R_SVC[1] = svc[1]; a.R_SVC[2] = sSvc;
        a.R_ABT[0] = abt[0]; a.R_ABT[1] = abt[1]; a.R_ABT[2] = sAbt;
        a.R_IRQ[0] = irq[0]; a.R_IRQ[1] = irq[1]; a.R_IRQ[2] = sIrq;
        a.R_UND[0] = und[0]; a.R_UND[1] = und[1]; a.R_UND[2] = sUnd;
        a.CPSR = (cpsr & ~0x3F) | 0x1F;
        a.UpdateMode(0x1F, cpsr & 0x1F);
        a.CPSR = cpsr;
        a.JumpTo(next | ((cpsr & 0x20) ? 1 : 0));
        a.CPSR = cpsr; // JumpTo can touch the T bit
        a.Halted = halted ? 1 : 0;
        nds.IME[c] = ime; nds.IE[c] = ie; nds.IF[c] = irf;

        // Timers: reload and control through the registers, then the counter
        for (int i = 0; i < 4; i++) {
            u32 counter = r.u(), reload = r.u(), cnt = r.u();
            u32 id = c * 4 + i;
            nds.Timers[id].Reload = reload;
            nds.TimerStart(id, 0);
            nds.TimerStart(id, cnt);
            nds.Timers[id].Counter = counter << 10;
        }
        // DMA: addresses and control, without starting anything that isn't armed for a later trigger
        for (int i = 0; i < 4; i++) {
            u32 sad = r.u(), dad = r.u(), cnt = r.u();
            u32 base = 0x40000B0 + i * 12;
            if (c == 0) { nds.ARM9IOWrite32(base, sad); nds.ARM9IOWrite32(base + 4, dad); }
            else { nds.ARM7IOWrite32(base, sad); nds.ARM7IOWrite32(base + 4, dad); }
            u32 timing = c ? ((cnt >> 28) & 3) : ((cnt >> 27) & 7);
            if ((cnt & 0x80000000) && timing == 0) cnt &= ~0x80000000; // never restart an immediate one
            if (c == 0) nds.ARM9IOWrite32(base + 8, cnt); else nds.ARM7IOWrite32(base + 8, cnt);
        }
        // IPC
        u32 sync = r.u(), fifoCnt = r.u(), recv = r.u(), n = r.u();
        (void)recv;
        // melonDS keeps only the control bits and works out the empty and full ones when read
        if (c == 0) { nds.IPCSync9 = sync; nds.IPCFIFOCnt9 = fifoCnt & 0xC404; nds.IPCFIFO9.Clear(); }
        else { nds.IPCSync7 = sync; nds.IPCFIFOCnt7 = fifoCnt & 0xC404; nds.IPCFIFO7.Clear(); }
        for (u32 k = 0; k < n; k++) { u32 v = r.u(); (c == 0 ? nds.IPCFIFO9 : nds.IPCFIFO7).Write(v); }
    }

    for (int e = 0; e < 2; e++) {
        u32 o = e ? 0x1000 : 0;
        auto w16 = [&](u32 a, u32 v) { nds.ARM9IOWrite16(0x4000000 + o + a, v); };
        auto w32 = [&](u32 a, u32 v) { nds.ARM9IOWrite32(0x4000000 + o + a, v); };
        w32(0x00, r.u());
        for (int i = 0; i < 4; i++) w16(0x08 + i * 2, r.u());
        for (int i = 0; i < 4; i++) { w16(0x10 + i * 4, r.u()); w16(0x12 + i * 4, r.u()); }
        for (int i = 0; i < 2; i++) {
            u32 b = 0x20 + i * 0x10;
            w16(b, r.u()); w16(b + 2, r.u()); w16(b + 4, r.u()); w16(b + 6, r.u()); w32(b + 8, r.u()); w32(b + 12, r.u());
        }
        u32 x1[2], x2[2], y1[2], y2[2];
        for (int i = 0; i < 2; i++) { x1[i] = r.u(); x2[i] = r.u(); y1[i] = r.u(); y2[i] = r.u(); }
        for (int i = 0; i < 2; i++) { w16(0x40 + i * 2, (x1[i] << 8) | (x2[i] & 0xFF)); w16(0x44 + i * 2, (y1[i] << 8) | (y2[i] & 0xFF)); }
        w16(0x48, r.u()); w16(0x4A, r.u()); w16(0x4C, r.u()); w16(0x50, r.u()); w16(0x52, r.u()); w16(0x54, r.u());
        w16(0x6C, r.u());
    }
    nds.ARM9IOWrite32(0x4000064, r.u() & ~0x80000000u); // DISPCAPCNT, not capturing
    nds.ARM9IOWrite16(0x4000304, r.u());
    nds.ARM9IOWrite16(0x4000204, r.u());
    nds.ARM9IOWrite16(0x4000132, r.u()); nds.ARM7IOWrite16(0x4000132, r.u());

    // 3D
    nds.ARM9IOWrite16(0x4000060, r.u());
    u32 clearColor = r.u(), clearDepth = r.u(), fogColor = r.u(), fogOffset = r.u(), alphaRef = r.u();
    nds.ARM9IOWrite32(0x4000350, clearColor); nds.ARM9IOWrite16(0x4000354, clearDepth);
    nds.ARM9IOWrite32(0x4000358, fogColor); nds.ARM9IOWrite16(0x400035C, fogOffset); nds.ARM9IOWrite16(0x4000340, alphaRef);
    for (int i = 0; i < 32; i++) nds.ARM9IOWrite16(0x4000380 + i * 2, r.u());
    for (int i = 0; i < 8; i++) nds.ARM9IOWrite16(0x4000330 + i * 2, r.u());
    for (int i = 0; i < 32; i++) nds.ARM9IOWrite8(0x4000360 + i, r.u());
    GPU3D &g3 = g.GPU3D;
    u32 gxStat = r.u(); g3.MatrixMode = r.u();
    r.get(g3.ProjMatrix, 64); r.get(g3.ProjMatrixStack, 64);
    r.get(g3.PosMatrix, 64); for (int i = 0; i < 32; i++) r.get(g3.PosMatrixStack[i], 64);
    r.get(g3.VecMatrix, 64); for (int i = 0; i < 32; i++) r.get(g3.VecMatrixStack[i], 64);
    r.get(g3.TexMatrix, 64); r.get(g3.TexMatrixStack, 64);
    g3.PosMatrixStackPointer = (gxStat >> 8) & 0x1F;
    g3.ProjMatrixStackPointer = (gxStat >> 13) & 1;
    g3.TexMatrixStackPointer = 0;
    g3.ClipMatrixDirty = true;
    g3.GXStat = (g3.GXStat & ~0xC0000000) | (gxStat & 0xC0000000);
    u32 param = r.u(); // VIEWPORT, set as its command does
    g3.Viewport[0] = param & 0xFF; g3.Viewport[1] = (191 - ((param >> 8) & 0xFF)) & 0xFF;
    g3.Viewport[2] = (param >> 16) & 0xFF; g3.Viewport[3] = (191 - (param >> 24)) & 0xFF;
    g3.Viewport[4] = (g3.Viewport[2] - g3.Viewport[0] + 1) & 0x1FF; g3.Viewport[5] = (g3.Viewport[1] - g3.Viewport[3] + 1) & 0xFF;
    g3.PolygonAttr = g3.CurPolygonAttr = r.u();
    // Whatever geometry melonDS had from its own boot is dropped: the game swaps every frame here
    g3.NumVertices = g3.NumPolygons = g3.NumOpaquePolygons = 0;

    // Sound
    for (int i = 0; i < 16; i++) {
        u32 cnt = r.u(), sad = r.u(), tmr = r.u(), pnt = r.u(), len = r.u();
        u32 b = 0x4000400 + i * 16;
        nds.ARM7IOWrite32(b + 4, sad); nds.ARM7IOWrite16(b + 8, tmr); nds.ARM7IOWrite16(b + 10, pnt); nds.ARM7IOWrite32(b + 12, len);
        nds.ARM7IOWrite32(b, cnt);
    }
    nds.ARM7IOWrite16(0x4000500, r.u()); nds.ARM7IOWrite16(0x4000504, r.u());

    // Save memory
    u32 saveSize = r.u();
    if (saveSize) {
        std::vector<u8> save(saveSize); r.get(save.data(), saveSize);
        nds.SetNDSSave(save.data(), saveSize);
    }
    for (;;) {
        u32 cpu = r.u(), addr = r.u(), size = r.u(), v = r.u();
        if (!size) break;
        if (cpu == 0) { if (size == 2) nds.ARM9IOWrite16(addr, v); else nds.ARM9IOWrite32(addr, v); }
        else { if (size == 2) nds.ARM7IOWrite16(addr, v); else nds.ARM7IOWrite32(addr, v); }
    }
    u32 magic = r.u();
    if (magic != 0x4D454C4F || r.at != r.d.size()) { fprintf(stderr, "the dump doesn't match this driver\n"); exit(1); }
}

int main(int argc, char **argv) {
    if (argc < 5) {
        printf("Usage: driver <folder with bios9.bin, bios7.bin, firmware.bin> <ROM> <dump> <frames> [boot=N] [press=N] "
            "[keys=frame:key,...] [ppm=folder] [from=N] [to=N]\n");
        return 1;
    }
    std::string sys = argv[1];
    auto b9 = readFile((sys + "/bios9.bin").c_str()), b7 = readFile((sys + "/bios7.bin").c_str());
    auto fw = readFile((sys + "/firmware.bin").c_str()), rom = readFile(argv[2]);
    Reader dump; dump.d = readFile(argv[3]);
    int frames = atoi(argv[4]), boot = 300, press = 0, from = 0, to = 1 << 30;
    std::string ppm;
    std::vector<std::pair<int, int>> keys; // Frame and key to press then, for 2 frames, numbered like KEYINPUT's bits
    for (int i = 5; i < argc; i++) {
        std::string arg = argv[i];
        if (arg.rfind("boot=", 0) == 0) boot = atoi(arg.c_str() + 5);
        else if (arg.rfind("press=", 0) == 0) press = atoi(arg.c_str() + 6);
        else if (arg.rfind("ppm=", 0) == 0) ppm = arg.substr(4);
        else if (arg.rfind("from=", 0) == 0) from = atoi(arg.c_str() + 5);
        else if (arg.rfind("to=", 0) == 0) to = atoi(arg.c_str() + 3);
        else if (arg.rfind("keys=", 0) == 0) {
            for (size_t at = 5; at < arg.size();) {
                size_t end = arg.find(',', at);
                std::string pair = arg.substr(at, end == std::string::npos ? std::string::npos : end - at);
                keys.push_back({ atoi(pair.c_str()), atoi(pair.c_str() + pair.find(':') + 1) });
                at = (end == std::string::npos) ? arg.size() : end + 1;
            }
        }
        else { fprintf(stderr, "unknown option %s\n", arg.c_str()); return 1; }
    }

    NDSArgs args;
    args.ARM9BIOS = std::make_unique<ARM9BIOSImage>(); memcpy(args.ARM9BIOS->data(), b9.data(), std::min(b9.size(), args.ARM9BIOS->size()));
    args.ARM7BIOS = std::make_unique<ARM7BIOSImage>(); memcpy(args.ARM7BIOS->data(), b7.data(), std::min(b7.size(), args.ARM7BIOS->size()));
    args.Firmware = Firmware(fw.data(), fw.size());
    args.JIT = std::nullopt;
    auto nds = std::make_unique<NDS>(std::move(args));
    nds->Reset();
    auto cart = NDSCart::ParseROM(rom.data(), rom.size(), nullptr, std::nullopt);
    if (!cart) { fprintf(stderr, "melonDS can't read the ROM\n"); return 1; }
    nds->SetNDSCart(std::move(cart));
    nds->SetupDirectBoot("game.nds");
    nds->Start();

    // Run the game a while first, so it's set up what a state doesn't carry, like its caches and memory protection,
    // pressing A now and then to get past anything that waits
    for (int i = 0; i < boot; i++) {
        nds->SetKeyMask((i % 40 < 2) ? 0xFFE : 0xFFF);
        nds->RunFrame();
    }

    // Frames count like the harness's: its state loads before frame 1, and inputs go down before their frame and
    // last 2 frames, so the same press= and keys= line up
    u32 held = 0;
    for (int i = 1; i < frames; i++) {
        if (i == 1) applyDump(*nds, dump);
        if (press && i % press == 0) held |= 1;
        if (press && i % press == 2) held &= ~1;
        for (auto &k: keys) {
            if (i == k.first) held |= 1 << k.second;
            if (i == k.first + 2) held &= ~(1 << k.second);
        }
        nds->SetKeyMask(~held & 0xFFF);
        nds->RunFrame();
        if (!ppm.empty() && i >= from && i <= to) savePpm(*nds, ppm + "/" + std::to_string(i) + ".ppm");
    }
    printf("melonDS: %d frames from the dump\n", frames - 1);
    return 0;
}
