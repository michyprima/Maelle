// Checks count-up timers through the real registers, scheduler and interrupt flags of both CPUs, with the CPUs halted
// Usage: timers <file for a made-up ROM>; run.sh builds and runs it
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "core.h"

static int fails = 0, checks = 0;
static const char *tag = "";
static Core *c;
static int cpu;

#define EQ(a, b) do { \
    checks++; \
    uint32_t got = (a), want = (b); \
    if (got != want) { \
        fails++; \
        printf("FAIL ARM%d %s, line %d: %s = 0x%X, want 0x%X\n", cpu ? 7 : 9, tag, __LINE__, #a, got, want); \
    } \
} while (0)

enum { DIV64 = 1, DIV1024 = 3, COUNT_UP = 4, IRQ = 0x40, ENABLE = 0x80 };

static uint16_t count(int i) { return c->memory.read<uint16_t>(cpu, 0x4000100 + i * 4, false); }
static void reload(int i, uint16_t value) { c->memory.write<uint16_t>(cpu, 0x4000100 + i * 4, value, false); }
static void control(int i, uint16_t value) { c->memory.write<uint16_t>(cpu, 0x4000102 + i * 4, value, false); }
static void controlByte(int i, int byte, uint8_t value) {
    c->memory.write<uint8_t>(cpu, 0x4000102 + i * 4 + byte, value, false);
}

// Get and acknowledge the timers' interrupt flags, as a bit for each timer
static uint32_t irqs() {
    uint32_t flags = c->memory.read<uint32_t>(cpu, 0x4000214, false) & 0x78;
    c->memory.write<uint32_t>(cpu, 0x4000214, flags, false);
    return flags >> 3;
}

// Run what's scheduled for a number of cycles, the way the core does with both CPUs halted
static void run(uint32_t cycles) {
    uint32_t end = c->globalCycles + cycles;
    while (c->events[0].cycles <= end) {
        c->globalCycles = c->events[0].cycles;
        c->tasks[c->events[0].task]();
        c->events.popFront();
    }
    c->globalCycles = end;
}

static void start(const char *name) {
    // Stop the timers, and let anything still scheduled for them pass
    tag = name;
    for (int i = 0; i < 4; i++) control(i, 0), reload(i, 0);
    run(0x10000 << 10);
    irqs();
}

static void checkTimers() {
    start("counting up");
    reload(1, 0xFFFE);
    control(1, ENABLE | COUNT_UP | IRQ);
    control(0, ENABLE);
    run(0xFFFF); EQ(count(1), 0xFFFE);
    run(1); EQ(count(1), 0xFFFF); EQ(irqs(), 0);
    run(0x10000); EQ(count(1), 0xFFFE); EQ(irqs(), BIT(1));

    start("chain");
    reload(1, 0xFFFF); reload(2, 0xFFFF);
    for (int i = 1; i < 4; i++) control(i, ENABLE | COUNT_UP | IRQ);
    control(0, ENABLE | IRQ);
    run(0x10000); EQ(count(3), 1); EQ(irqs(), 0x7);

    start("stopping a normal timer");
    control(1, ENABLE | DIV64);
    run(64 * 100); control(1, 0);
    EQ(count(1), 100);
    run(64 * 100); EQ(count(1), 100);

    // Two timers make a 32-bit count, read after stopping both
    start("stopping a 32-bit count");
    control(1, ENABLE | COUNT_UP);
    control(0, ENABLE);
    run(0x31234);
    EQ(count(0), 0x1234); EQ(count(1), 3);
    control(0, 0); control(1, 0);
    EQ(count(0), 0x1234); EQ(count(1), 3);
    run(0x20000); EQ(count(1), 3);

    start("starting a 32-bit count again");
    for (int i = 1; i <= 2; i++) {
        control(1, ENABLE | COUNT_UP); control(0, ENABLE);
        EQ(count(1), 0);
        run(0x10000 * i + 5); control(0, 0); control(1, 0);
        EQ(count(0), 5); EQ(count(1), i);
    }

    start("clearing only the enable bit");
    control(1, ENABLE | COUNT_UP | IRQ); control(0, ENABLE);
    run(0x20000); control(1, COUNT_UP | IRQ);
    EQ(count(1), 2);
    run(0x20000); EQ(count(1), 2); EQ(irqs(), 0);

    start("writing the control's unused byte");
    control(1, ENABLE | COUNT_UP); control(0, ENABLE);
    run(0x20000); controlByte(1, 1, 0);
    EQ(count(1), 2);
    run(0x10000); EQ(count(1), 3);

    // The overflow that was coming when a normal timer stopped mustn't happen once it counts up instead
    start("reusing a normal timer");
    reload(1, 0xFF00);
    control(1, ENABLE | DIV1024 | IRQ);
    run(0x20 << 10); control(1, 0); reload(1, 0);
    control(1, ENABLE | COUNT_UP | IRQ); control(0, ENABLE);
    run(0x50000); EQ(count(1), 5); EQ(irqs(), 0);

    // Changing how a running timer counts carries on from its count, which only starting it reloads
    start("normal to counting up");
    reload(1, 0xFF00);
    control(1, ENABLE | DIV64 | IRQ);
    run(64 * 0x20); control(1, ENABLE | COUNT_UP | IRQ);
    EQ(count(1), 0xFF20);
    run(64 * 0x200); EQ(count(1), 0xFF20); EQ(irqs(), 0);
    control(0, ENABLE); run(0x10000); EQ(count(1), 0xFF21);

    start("counting up to normal");
    reload(1, 0xFFF0);
    control(1, ENABLE | COUNT_UP | IRQ); control(0, ENABLE);
    run(0x20000); control(1, ENABLE | IRQ);
    EQ(count(1), 0xFFF2);
    run(0xD); EQ(count(1), 0xFFFF); EQ(irqs(), 0);
    run(1); EQ(count(1), 0xFFF0); EQ(irqs(), BIT(1));
}

int main(int argc, char **argv) {
    // Boot a ROM with nothing but a header, using the HLE BIOS and generated firmware
    if (argc < 2) return 2;
    static uint8_t rom[0x8000];
    rom[0x21] = 0x40; rom[0x31] = 0x40; // Code offsets
    rom[0x27] = rom[0x2B] = 0x02; // ARM9 entry and address
    rom[0x37] = 0x03; rom[0x36] = 0x80; rom[0x3B] = 0x03; rom[0x3A] = 0x80; // ARM7 entry and address
    rom[0x2C] = rom[0x3C] = 4; // Code sizes
    FILE *file = fopen(argv[1], "wb");
    if (!file || fwrite(rom, 1, sizeof(rom), file) != sizeof(rom) || fclose(file)) return 2;
    Settings::directBoot = true;
    Settings::dsiMode = false;
    Settings::threaded2D = false;
    Settings::threaded3D = 0;
    Settings::jit = false;
    try {
        c = new Core(argv[1]);
    }
    catch (CoreError e) {
        printf("core error %d\n", int(e));
        return 2;
    }
    for (int i = 0; i < 2; i++) {
        c->interpreter[i].halt(0);
        c->memory.write<uint32_t>(i, 0x4000208, 0, false); // No interrupts, only their flags
    }

    for (cpu = 0; cpu < 2; cpu++) checkTimers();
    printf("%d checks, %d failed\n", checks, fails);
    fflush(stdout);
    _Exit(fails != 0);
}
