// Maelle's interface as it is, menus and all, on the simulated GPU: main_wiiu.cpp with stand-ins for the parts of the
// system around it, buttons from the command line, and the pictures it gives the TV and GamePad saved by latte.cpp
// Copyright 2026 michyprima

#define main maelleMain
#include "../../../src/ui/console/main_wiiu.cpp"
#undef main

#include <arpa/inet.h>
#include <cerrno>
#include <malloc.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <coreinit/dynload.h>
#include <coreinit/filesystem.h>
#include <coreinit/memexpheap.h>
#include <coreinit/memory.h>
#include <coreinit/userconfig.h>
#include <gx2r/buffer.h>
#include <gx2r/mem.h>
#include <gx2/registers.h>
#include <nn/ac/ac_c.h>
#include "../../../src/core/memory/rom_heap.h"

// What the command line asks for
static std::string sdFolder, fontPath;
static uint32_t lastSwap = 600, swapsDone;
static GX2TVScanMode scanMode = GX2_TV_SCAN_MODE_1080P;
static GX2AspectRatio aspect = GX2_ASPECT_RATIO_16_9;
static bool gamepadOn = true;
struct Press { uint32_t swap, keys; };
struct Point { uint32_t swap; int x, y; };
static std::vector<Press> presses; // Each holds until the next
static std::vector<Point> points; // The same, with x below 0 for not touching

static SDL_AudioCallback audioCallback;
static int audioSamples;

extern "C" {

// ---------------------------------------------------------------------------------------------------------------------
// The displays, which refresh on the runtime's own clock

extern bool guestClock;
void latteWaitRefresh(); // In gx2.cpp
void latteFlipped();
uint32_t LatteSwap();
void GX2SwapScanBuffers() {
    static double owed = 0;
    swapsDone = LatteSwap();
    if (swapsDone >= lastSwap) {
        fflush(stdout);
        _Exit(0);
    }
    // As many sound samples as are played in a refresh
    for (owed += 32768 / 59.94; audioCallback && owed >= audioSamples; owed -= audioSamples) {
        std::vector<uint8_t> buffer(audioSamples * 4);
        audioCallback(nullptr, buffer.data(), buffer.size());
    }
    latteFlipped();
    latteWaitRefresh();
}
void GX2GetSwapStatus(uint32_t *swap, uint32_t *flip, OSTime *lastFlip, OSTime *lastVsync) {
    *swap = *flip = swapsDone;
    *lastFlip = *lastVsync = OSGetSystemTime();
}
void GX2Init(uint32_t*) {}
void GX2Shutdown() {}
void GX2ResetGPU(uint32_t) {}
void GX2SetTVEnable(BOOL) {}
void GX2SetDRCEnable(BOOL) {}
void GX2SetTVScale(uint32_t, uint32_t) {}
void GX2SetDRCScale(uint32_t, uint32_t) {}
void GX2SetTVBuffer(void*, uint32_t, GX2TVRenderMode, GX2SurfaceFormat, GX2BufferingMode) {}
void GX2SetDRCBuffer(void*, uint32_t, GX2DrcRenderMode, GX2SurfaceFormat, GX2BufferingMode) {}
// Only what the pictures are copied to on the console needs this memory, so any size does
void GX2CalcTVSize(GX2TVRenderMode, GX2SurfaceFormat, GX2BufferingMode, uint32_t *size, uint32_t *unknown) { *size = 0x1000; *unknown = 0; }
void GX2CalcDRCSize(GX2DrcRenderMode, GX2SurfaceFormat, GX2BufferingMode, uint32_t *size, uint32_t *unknown) { *size = 0x1000; *unknown = 0; }
GX2TVScanMode GX2GetSystemTVScanMode() { return scanMode; }
GX2AspectRatio GX2GetSystemTVAspectRatio() { return aspect; }
GX2DrcRenderMode GX2GetSystemDRCMode() { return gamepadOn ? GX2_DRC_RENDER_MODE_SINGLE : GX2_DRC_RENDER_MODE_DISABLED; }
// Only for DRC_DEBUG builds; the GamePad never connects or disconnects here
GX2DrcRenderMode GX2GetSystemDRCScanMode() { return GX2GetSystemDRCMode(); }
GX2DRCConnectCallback GX2SetDRCConnectCallback(uint32_t, GX2DRCConnectCallback) { return nullptr; }
void GX2RSetAllocator(GX2RAllocFunction, GX2RFreeFunction) {}
BOOL GfxHeapInitMEM1() { return TRUE; }
BOOL GfxHeapDestroyMEM1() { return TRUE; }
BOOL GfxHeapInitForeground() { return TRUE; }
BOOL GfxHeapDestroyForeground() { return TRUE; }
void *GfxHeapAllocForeground(uint32_t size, uint32_t alignment) { return memalign(alignment, size); }
void GfxHeapFreeForeground(void *block) { free(block); }

// ---------------------------------------------------------------------------------------------------------------------
// Controllers: the GamePad alone, with what the command line says

int32_t VPADRead(VPADChan, VPADStatus *status, uint32_t, VPADReadError *error) {
    static uint32_t before;
    memset(status, 0, sizeof(*status));
    if (!gamepadOn) {
        *error = VPAD_READ_INVALID_CONTROLLER;
        return 0;
    }
    for (const Press &press : presses) if (swapsDone >= press.swap) status->hold = press.keys;
    status->trigger = status->hold & ~before;
    status->release = before & ~status->hold;
    before = status->hold;
    status->battery = 0xC0;
    for (const Point &point : points) {
        if (swapsDone < point.swap) continue;
        status->tpNormal.touched = point.x >= 0;
        status->tpNormal.x = std::max(point.x, 0);
        status->tpNormal.y = std::max(point.y, 0);
    }
    *error = VPAD_READ_SUCCESS;
    return 1;
}
void VPADGetTPCalibratedPoint(VPADChan, VPADTouchData *to, const VPADTouchData *from) { *to = *from; }
int32_t VPADControlMotor(VPADChan, const uint8_t*, uint8_t) { return 0; }
void VPADStopMotor(VPADChan) {}
void KPADInit() {}
void KPADShutdown() {}
uint32_t KPADReadEx(KPADChan, KPADStatus*, uint32_t, KPADError *error) { *error = KPAD_ERROR_INVALID_CONTROLLER; return 0; }
void WPADEnableURCC(BOOL) {}
void WPADControlMotor(WPADChan, BOOL) {}

// ---------------------------------------------------------------------------------------------------------------------
// The rest of the system: no sound comes out, and there's no camera, microphone, keyboard or network

int SDL_Init(Uint32) { return 0; }
void SDL_Quit() {}
SDL_AudioDeviceID SDL_OpenAudioDevice(const char*, int, const SDL_AudioSpec *want, SDL_AudioSpec *got, int) {
    audioCallback = want->callback;
    audioSamples = want->samples;
    *got = *want;
    return 1;
}
void SDL_PauseAudioDevice(SDL_AudioDeviceID, int) {}
void SDL_CloseAudioDevice(SDL_AudioDeviceID) { audioCallback = nullptr; }

BOOL WHBMountSdCard() { return TRUE; }
BOOL WHBUnmountSdCard() { return TRUE; }
char *WHBGetSdCardMountPath() { return (char*)sdFolder.c_str(); }
BOOL WHBLogPrint(const char *text) { fprintf(stderr, "%s\n", text); return TRUE; }

void ProcUIInit(ProcUISaveCallback) {}
void ProcUIShutdown() {}
ProcUIStatus ProcUIProcessMessages(BOOL) { return PROCUI_STATUS_IN_FOREGROUND; }
void ProcUIDrawDoneRelease() {}
void ProcUIRegisterCallback(ProcUICallbackType, ProcUICallback, void*, uint32_t) {}
void OSSavesDone_ReadyToRelease() {}
BOOL OSEnableHomeButtonMenu(BOOL) { return TRUE; }
OSExceptionCallbackFn OSSetExceptionCallbackEx(OSExceptionMode, OSExceptionType, OSExceptionCallbackFn) { return nullptr; }
void SYSLaunchMenu() {
    puts("back to the system menu");
    fflush(stdout);
    _Exit(0);
}
BOOL SYSDeserializeSysArgs(SYSDeserializeCallback, void*) { return FALSE; }
int32_t SYSDeserializeSysArgsFromBlock(void*, uint32_t, SYSDeserializeCallback, void*) { return FALSE; }
BOOL _SYSDeserializeStandardArg(SYSDeserializeArg*, SYSStandardArgs*) { return FALSE; }

BOOL OSGetSharedData(OSSharedDataType, uint32_t, void **data, uint32_t *size) {
    // The console's own font, if there's a copy of it; without one the app uses its bitmap font
    FILE *file = fontPath.empty() ? nullptr : fopen(fontPath.c_str(), "rb");
    if (!file) return FALSE;
    fseek(file, 0, SEEK_END);
    *size = ftell(file);
    fseek(file, 0, SEEK_SET);
    *data = malloc(*size);
    bool read = fread(*data, 1, *size, file) == *size;
    fclose(file);
    return read;
}

int32_t MCP_Open() { return -1; }
int32_t MCP_Close(int32_t) { return 0; }
MCPError MCP_GetSysProdSettings(int32_t, MCPSysProdSettings*) { return -1; }
CAMError CAMClose(CAMHandle) { return CAMERA_ERROR_OK; }
void CAMExit(CAMHandle) {}
int32_t CAMGetMemReq(CAMStreamInfo*) { return 0; }
CAMHandle CAMInit(int, CAMSetupInfo*, CAMError*) { return -1; }
CAMError CAMOpen(CAMHandle) { return CAMError(-1); }
CAMError CAMSubmitTargetSurface(CAMHandle, CAMSurface*) { return CAMError(-1); }
MICHandle MICInit(MICInstance, int, MICWorkMemory*, MICError *error) { *error = MICError(-1); return -1; }
MICError MICOpen(MICHandle) { return MICError(-1); }
MICError MICClose(MICHandle) { return MICError(-1); }
MICError MICUninit(MICHandle) { return MICError(-1); }
MICError MICGetStatus(MICHandle, MICStatus*) { return MICError(-1); }
MICError MICSetDataConsumed(MICHandle, int) { return MICError(-1); }
UCHandle UCOpen() { return -1; }
UCError UCClose(UCHandle) { return UCError(-1); }
UCError UCReadSysConfig(UCHandle, uint32_t, UCSysConfig*) { return UCError(-1); }
void FSInit() {}
FSStatus FSAddClient(FSClient*, FSErrorFlag) { return FSStatus(-1); }
FSStatus FSDelClient(FSClient*, FSErrorFlag) { return FSStatus(-1); }
OSDynLoad_Error OSDynLoad_Acquire(const char*, OSDynLoad_Module*) { return OSDynLoad_Error(-1); }
OSDynLoad_Error OSDynLoad_FindExport(OSDynLoad_Module, OSDynLoad_ExportType, const char*, void**) { return OSDynLoad_Error(-1); }
void OSDynLoad_Release(OSDynLoad_Module) {}
static void *plainAlloc(uint32_t size) { return memalign(64, size); }
MEMAllocFromDefaultHeapFn MEMAllocFromDefaultHeap = plainAlloc;

NNResult ACGetAssignedAddress(uint32_t*) { return { -1 }; }
int accept(int, struct sockaddr*, socklen_t*) { errno = ENOSYS; return -1; }
int bind(int, const struct sockaddr*, socklen_t) { errno = ENOSYS; return -1; }
int listen(int, int) { errno = ENOSYS; return -1; }
ssize_t recv(int, void*, size_t, int) { errno = ENOSYS; return -1; }
ssize_t recvfrom(int, void*, size_t, int, struct sockaddr*, socklen_t*) { errno = ENOSYS; return -1; }
ssize_t send(int, const void*, size_t, int) { errno = ENOSYS; return -1; }
ssize_t sendto(int, const void*, size_t, int, const struct sockaddr*, socklen_t) { errno = ENOSYS; return -1; }
int setsockopt(int, int, int, const void*, socklen_t) { errno = ENOSYS; return -1; }
int socket(int, int, int) { errno = ENOSYS; return -1; }
uint16_t htons(uint16_t value) { return value; }
char *inet_ntoa(struct in_addr) { return (char*)"0.0.0.0"; }
}

namespace nn::act {
nn::Result Initialize() { return nn::Result(nn::Result::LEVEL_FATAL, nn::Result::RESULT_MODULE_NN_ACT, 1); }
nn::Result Finalize() { return Initialize(); }
nn::Result GetMiiName(int16_t[MiiNameSize]) { return Initialize(); }
}

RomHeapInfo romHeapInfo() { return {}; } // Shown in the settings only

namespace nn::swkbd {
// Never opened, since it isn't given any memory
uint32_t GetWorkMemorySize(uint32_t) { return ~0u; }
bool Create(const CreateArg&) { return false; }
void Destroy() {}
bool AppearInputForm(const AppearArg&) { return false; }
bool DisappearInputForm() { return true; }
State GetStateInputForm() { return State::Hidden; }
const char16_t *GetInputFormString() { return u""; }
bool IsDecideOkButton(bool*) { return false; }
bool IsDecideCancelButton(bool*) { return true; }
bool IsNeedCalcSubThreadFont() { return false; }
bool IsNeedCalcSubThreadPredict() { return false; }
void CalcSubThreadFont() {}
void CalcSubThreadPredict() {}
void Calc(const ControllerInfo&) {}
void DrawTV() {}
void DrawDRC() {}
}

int main(int argc, char **argv) {
    if (argc < 2) {
        puts("usage: ui <SD card's folder> [rom=path from it] [frames=N] [keys=frame:hex,...] [touch=frame:x:y,...] "
            "[tv=1080|720|480|480w] [nogamepad] [font=file]");
        return 1;
    }
    sdFolder = argv[1];
    for (int i = 2; i < argc; i++) {
        std::string arg = argv[i];
        size_t equals = arg.find('=');
        std::string name = arg.substr(0, equals), value = equals == std::string::npos ? "" : arg.substr(equals + 1);
        if (name == "rom") launchRom = value[0] == '/' ? value : "/" + value;
        else if (name == "frames") lastSwap = atoi(value.c_str());
        else if (name == "font") fontPath = value;
        else if (name == "nogamepad") gamepadOn = false;
        else if (name == "tv") {
            scanMode = value == "1080" ? GX2_TV_SCAN_MODE_1080P : value == "720" ? GX2_TV_SCAN_MODE_720P : GX2_TV_SCAN_MODE_480P;
            aspect = value == "480" ? GX2_ASPECT_RATIO_4_3 : GX2_ASPECT_RATIO_16_9;
        }
        else if (name == "keys" || name == "touch") {
            for (const char *at = value.c_str(); at && *at; at = strchr(at, ',') ? strchr(at, ',') + 1 : nullptr) {
                unsigned swap = 0, keys = 0;
                int x = -1, y = -1;
                if (name == "keys" && sscanf(at, "%u:%x", &swap, &keys) == 2) presses.push_back({ swap, keys });
                else if (name == "touch" && sscanf(at, "%u:%d:%d", &swap, &x, &y) >= 2) points.push_back({ swap, x, y });
                else { printf("can't read %s\n", arg.c_str()); return 1; }
            }
        }
        else { printf("unknown argument %s\n", arg.c_str()); return 1; }
    }
    guestClock = true;
    return maelleMain();
}
