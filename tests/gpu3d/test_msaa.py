"""Run the production wait and MSAA clear branches with a host queue and stub GX2 calls."""
from pathlib import Path
import subprocess
import tempfile
import unittest

CONSOLE = Path(__file__).resolve().parents[2] / 'src/ui/console'


def section(text, start, end):
    i = text.index(start)
    return text[i:text.index(end, i)]


class MsaaTest(unittest.TestCase):
    def test_wait_and_clear(self):
        ui = (CONSOLE / 'console_ui.cpp').read_text()
        gpu = (CONSOLE / 'gpu3d_wiiu.cpp').read_text()
        source = '''
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

struct Gpu {
    std::atomic<bool> ready{false};
    bool frameReady() const { return ready.load(); }
};
''' + section(ui, 'static std::atomic<bool> resizeReady', 'ScreenLayout *ConsoleUI::gamepadLayout') + '''
namespace Settings { bool gpuOverlap = true, frameskip = false; }
using OSTime = int64_t;
struct Renderer {
''' + section(gpu, '    struct MsaaClear {', '    GpuVertex *vertices') + '''
    int colors = 0, depths = 0;
    OSTime last = 0;
    struct { int msaaColor, msaaDepth; } view;
    void GX2SetContextState(int) {}
    void GX2ClearColor(int*, float, float, float, float) { ++colors; }
    void GX2ClearDepthStencilEx(int*, float, uint8_t, int) { ++depths; }
    void GX2Flush() { ++last; }
    OSTime GX2GetLastSubmittedTimeStamp() { return last; }
    int scale3D = 2, polygonCount = 1, state = 0, GX2_CLEAR_FLAGS_BOTH = 3;
    uint32_t clear = 0;
    float depthClear = 1, clearR = 0, clearG = 0, clearB = 0, clearA = 0;
    uint8_t clearStencil = 0;
    bool tiled = true, msaa = true, bitmap = false;
    struct {
        bool available = true, locked = false;
        bool try_lock() { assert(!locked); return locked = available; }
        void unlock() { assert(locked); locked = false; }
    } guard;
    bool draw(bool uiSubmitted = false) {
        bool clearedMS = false;
        int before = colors;
''' + section(gpu, '    const MsaaClear clearValues', '#endif') + '''
        bool reused = clearedMS && colors == before;
        assert(!guard.locked);
        if (!guard.available && !reused) assert(!clearedMS); // setupPass must clear
        OSTime submitted = ++last;
        if (uiSubmitted) ++last;
''' + section(gpu, '        // The previous clear has retired', '#endif') + '''
        assert(colors == depths && !guard.locked);
        return reused;
    }
};

int main() {
    Gpu gpu;
    // Publication before waiting and between the predicate check and notification.
    for (int i = 0; i < 50; ++i) {
        gpu.ready = false;
        std::thread producer([&] { gpu.ready = true; signalFrame(); });
        waitForFrame(gpu, 100);
        assert(gpu.ready);
        producer.join();
    }
    gpu.ready = false;
    resizeReady = true;
    waitForFrame(gpu, 100);
    resizeReady = false;
    auto start = std::chrono::steady_clock::now();
    waitForFrame(gpu, 100);
    assert(std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(90));
    start = std::chrono::steady_clock::now();
    waitForFrame(gpu, 10);
    auto waited = std::chrono::steady_clock::now() - start;
    assert(waited >= std::chrono::milliseconds(9) && waited < std::chrono::milliseconds(90));

    Renderer r;
    for (int scale = 2; scale <= 4; ++scale) {
        r.scale3D = scale;
        assert(!r.draw());
        assert(r.draw());
        ++r.clear;
        assert(!r.draw());
        r.depthClear = 1 - r.depthClear;
        assert(!r.draw());
        ++r.clearStencil;
        assert(!r.draw());
        assert(r.draw(true));
        assert(!r.preparedStamp);
        assert(!r.draw());
        r.guard.available = false;
        assert(r.draw());
        assert(!r.draw() && !r.preparedStamp);
        r.guard.available = true;
        assert(!r.draw());
        bool *switches[] = {&r.msaa, &r.tiled, &r.bitmap, &Settings::gpuOverlap, &Settings::frameskip};
        for (auto flag : switches) {
            *flag = !*flag;
            assert(!r.draw() && !r.preparedStamp);
            *flag = !*flag;
            assert(!r.draw());
        }
    }
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / 'msaa'
            subprocess.run(['c++', '-std=c++17', '-pthread', '-x', 'c++', '-', '-o', binary],
                           input=source, text=True, check=True)
            subprocess.run([binary], check=True, timeout=5)
