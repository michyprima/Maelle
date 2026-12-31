# JIT tests

Checks the JIT's generated PowerPC on a Mac by running it in the [Unicorn](https://www.unicorn-engine.org/) emulator and
comparing the results with the interpreter. The real `compile()`, `generate()`, linking and retiring are used. C++ called
from generated code, like memory accesses and interpreter handlers, is caught by the test, which checks how it's called and
overwrites the registers C++ is allowed to change. Generated code reaching guest memory itself in a page the memory maps
don't have fails the case too.

```
tests/jit/run.sh <small ROM> <folder with bios7.bin, bios9.bin, firmware.bin> [suites]
tests/jit/mutate.sh <small ROM> <same folder> [suites]
```

Any small DS ROM works, since the game itself isn't run. The first run makes a Python environment to get Unicorn and builds a
changed copy of `src/core` in `$TMPDIR/maelle-jit-test`; set `JIT_TEST_BUILD` to use another folder, and `JIT_TEST_SHARDS` to
limit the processes. It exits with a failure if anything differs. `mutate.sh` plants the bugs listed in `patch.py` one at a
time and checks that each is noticed; add one there when adding a kind of test.

## Suites

| Suite | What it covers |
|---|---|
| `thumb` | All 65,536 THUMB encodings on both CPUs, in System, IRQ and FIQ modes, with memory mapped, unmapped and mixed |
| `arm` | Every position of the interpreter's ARM table with all 16 conditions and random registers and offsets, on both CPUs |
| `forms` | ARM instructions with exact encodings, which random bits rarely make: `BX`, `BLX`, `CLZ`, `MRS`, `SWP`, multiplies, and every transfer addressing mode |
| `flags` | Flag-setting ARM and THUMB instructions over every pair of edge values and starting carry, multiplies included, then each again followed by an instruction that makes the JIT leave out all of its flags, all but the carry, N and Z, or all but V |
| `conditions` | Every condition with every flag value, on each way through a condition |
| `lists` | `PUSH`, `POP`, `LDM` and `STM` with lists crossing into pages that take the slow path, which is where the routine each list of registers shares stops moving words directly and goes a word at a time, and with memory that's only mapped for reading, like pages with compiled code |
| `returns` | ALU instructions with flags that write the program counter, returning to every kind of saved mode on both CPUs, which of them generated code leaves to the interpreter, and code after a return using the new mode's banked registers, with the JIT's real table of them |
| `math` | Every access to the math registers at `0x4000280` to `0x40002BF` against the real ones, for what generated code reaches directly and what it leaves to C++, then random runs of accesses against the same run done only in C++, and the same for `IME`, `IE` and `IF` |
| `liveness` | Which flags generated code works out, since with fast timing it leaves out the ones nothing reads before they're set again: every run of three from a set of instructions that set, keep and read each flag in every way the JIT tells apart, in ARM and THUMB on both CPUs, then longer random runs, entered in the middle sometimes, loads whose offset is rotated through the carry, and what the JIT works out for a few blocks, directly. Each run is done three times: with the flags the JIT leaves out as they were, then forced to 0, then to 1 from where it stops keeping them, so that a flag left out by mistake has the wrong value in at least one, whatever it was before |
| `blocks` | Random ARM and THUMB blocks with batching on: entered at the start or the middle, ending at a page end or with a THUMB call, stopping at every check, partway, at a deadline from an event or the other CPU, or from an event a C++ call made due, and with code changing during a store. Every stop must show exactly the state after an instruction, flags included |
| `links` | Blocks jumping to each other directly and through the dispatcher, changing CPU mode, as they're compiled, dropped and compiled again. THUMB calls, which link when the second half follows its first, with stops between the halves, a block of the other kind at the target, and the second half entered on its own with the link register leading there or somewhere else. These and the random blocks take turns at the three ways with left-out flags too |
| `reference` | The interpreter's handlers against Unicorn's ARM946, an independent model of the same CPU: all THUMB encodings and sampled ARM ones, with banked registers, SPSRs and memory compared. The ARM7 is only compared on what it has in common with the ARM946 |

## What this doesn't cover

- **Speed.** Unicorn has no timing, so only the console can show whether something is faster.
- **The real CPU.** A pass relies on Unicorn behaving like Espresso, which it's set up as a PowerPC 750 to approximate.
- **What the handlers do, in places.** The `reference` suite checks them against QEMU's model, which isn't a real DS. It leaves
  out CP15, SWI, undefined encodings, cycle counts and everything the report lists as skipped, because the architecture doesn't
  promise a result there or QEMU is known to differ: misaligned accesses, a base in its own register list, stored PCs, writeback
  over loaded data and invalid modes. ARMv5 additions and loads of the PC aren't compared on the ARM7 at all.
- **Real memory and I/O.** Slow memory accesses are stood in for by the test and only reach RAM, so registers with side effects,
  DMA and interrupts aren't involved. Real writes over compiled code, and what the ARM7 does during a stop, aren't either.
- **Long-running behavior.** These are single instructions and short blocks, not a game; `game.sh` below runs whole games.

The JIT self-test on the console (`./build-wiiu-debug.sh jittest`) covers most of this, but turns batching off, so it doesn't
reach batches or the flags left out inside them. On the console those are reached by `tests/rom`'s ROM in its fast timing
run, which has cases for them, and by playing games.

## Whole games

`game.sh` runs a game with the generated PowerPC in Unicorn and compares it with the interpreter, frame by frame. This covers
what the cases above leave out: real memory and I/O, the ARM7 and tasks running during stops, invalidation and linking over
millions of blocks, and how all of that adds up over time.

```
tests/jit/game.sh <ROM, or - for none> <folder with the system files> <frames> [--modes "interp native"] [--mutate N] [--live]
    [--window] [--input] [--wifi] [options]
```

The folder needs `bios9.bin`, `bios7.bin` and `firmware.bin`, plus `bios9i.bin`, `bios7i.bin`, `firmwarei.bin` and `nand.bin`
for DSi mode. A `.gba` ROM starts in GBA mode directly, with `gba_bios.bin` from the same folder; GBA mode doesn't use the JIT,
so its runs only check the rest of the core, as when comparing two builds. Each way of running is given by `--modes`: `interp`
without the JIT, `portable` with the JIT's portable executor, and `native` with generated code, and `clear` and `set` with
generated code that has the flags the JIT leaves out forced to 0 or to 1, as the `liveness` suite does. `gcc-interp`,
`gcc-native` and `gcc-portable` are those ways with the core as the console's compiler builds it, see below. Each prints a line
per frame with a hash of the screens, the cycle counts and both CPUs' program counters, then hashes of RAM and WRAM, and every
way is compared with the first. Options are:

- `fast` for fast timing, `dsi` for DSi mode, and `firmware` to start a ROM from the firmware's menu instead of directly
- `press=N`, `start=N` and `touch=N` to press A, press START or touch the middle of the bottom screen every N frames
- `keys=frame:key,...` to press keys at given frames, numbered like KEYINPUT's bits, then 10 and 11 for X and Y
- `motion=frame:turn:right:down,...` to move the GamePad from given frames on, for GBA carts with a gyro or tilt sensor, in
  thousandths of a clockwise turn per second and of a g along the screen's right and down axes
- `rumble` to print the stretches of frames the GBA slot rumbled in (Rumble Pak or a GBA cart's motor)
- `taps=frame:x:y,...` to touch the bottom screen at given frames and positions, for 8 frames each
- `audio` to mix the sound as well, which is left out otherwise for speed, and add a running hash of it to every frame's
  line, so comparing runs shows the first frame it differs on, with how many samples have been made by then, which shows
  the sound moving against the frames as a count
- `wav=file` to also save the sound as a WAV file, at 32768 Hz in 16-bit stereo, which turns on `audio`
- `ring` to also play the sound the way the console does when syncing to the display: samples go through the ring buffer,
  and after each frame a refresh's worth, 1/59.94 of a second, is read back 512 at a time as the console's audio callback
  reads it, unless saved-up refreshes or a low ring let the emulator go on without waiting, as `ConsoleUI::waitForDisplay`
  does. Every frame's line then also has a running hash of what was played, how many samples the ring ran dry for, which
  repeat the last one, and how many are in the ring, in samples and milliseconds, which is how far behind the frames the
  sound is played. It turns on `audio`
- `late=frame:refreshes,...` to have those frames take that many refreshes, as a slow frame would on the console, so the
  ring runs low or dry and the emulator catches up, which turns on `ring`; every other frame is taken to fit in its refresh
- `ringwav=file` to save what `ring` played as a WAV file too, like `wav`
- `realtime` to run at most 60 frames a second, to watch a run in its window or give a network real time to answer
- `highres` to draw 3D at twice the resolution, or `highres=3` and `highres=4` for 3x and 4x. Saved screens use the selected scale.
- `scale=frame:factor` to switch resolution after a frame, e.g. `scale=20:3 scale=40:4 scale=60:1`. The first frame at the new scale follows the switch.
- `threads` to run with the 2D threads drawing behind the emulator, as fast 2D does on the console; their timing varies, so
  runs with it aren't expected to match each other
- `worker3d` to execute geometry commands on a worker thread, as the console does, instead of as they're taken from the FIFO
- `vramstress` to run only a test of VRAM reads from another thread during VRAM bank changes, which ignores the frame count
  and exits as soon as it's done, or crashes if a read can follow a mapping that's only partly there. Planted bug 113 removes
  what stops that, so `--mutate 113` with this option should crash; `mutate.sh` doesn't run it, since it runs the cases above. Planted bug 114 breaks ADPCM sound for both the interpreter and generated code, so check it by comparing an `audio` run against one without it, and planted bug 115 stops the ring's output from
  interpolating, which only `ring`'s hash shows, the same way
- `romtest=file` to run `tests/rom`'s ROM, saving its results there and stopping when it's done; it needs the registers the
  ROM talks to, so build with `JIT_TEST_CFLAGS=-DROM_TEST`. The frames differ from run to run, since the ROM times itself
  with the real clock, so compare the `C` and `S` lines of the files instead
- `selftest` to have generated code check for events after every instruction, as the console's JIT self-test does; with
  `fast`, runs with generated code then have to match the interpreter's, as with exact timing
- `fullarm9` to set ARM9 Speed to Full, as in the settings, instead of Auto.
- `exact` to count the PowerPC instructions generated code runs one by one. The count is otherwise taken from the size of
  each piece of code entered, which is quick but misses how much of it ran, so it's only good for comparing like with like;
  this is many times slower
- `profile9` to count each executed ARM9 PowerPC instruction by emitter and shared stub in the Mac's `native` mode.
  Use `countfrom=N` to omit warmup from the breakdown. See [ARM9 profiling](arm9.md) for the output and sample results.
- `trace=N` to also print both CPUs' registers at the start of every scanline from frame N; in GBA mode, the ARM7's, with
  whether it's halted, IME, IE and IF
- `ppm=file` to save the last frame, `ram=file` to save main RAM at the end, and `results=file` to save what
  `tests/hardware`'s ROM recorded, for its build
- `headphones=N` to plug headphones into the DSi at frame N, as the GamePad's jack would
- `lid=C:O` to close the lid at frame C and open it at frame O; frames go on being counted while the game sleeps
- `sd=file` to give DSi mode an SD card image, which the run writes to, so give it a copy; without it the SD slot is empty
- `shots=N` with `ppm=file` to also save the screens every N frames, named after it with the frame number added
- `state=S:L` to save a state before frame S and load it before frame L, and `statefile=file` to load that file at frame L
  instead, such as a state from the console: those are big-endian, and every value is byte-swapped as it's read, by its
  type, with the field sizes of structures saved whole listed in `stateLayout`. The system files must be the ones the
  console has, since a state can stop a CPU inside the BIOS
- `bestates=file:F,...` to save a state before each frame F to `file.F`, as the console writes them (big-endian, which the
  Mac's build swaps them to), and `from=F` with `statefile=` to start at frame F from such a state, for the console's build
  to carry on a run from there (`tests/pgo` runs stretches of games at once that way); `countfrom=F` makes a profiled build
  (`tests/pgo/generate.sh`'s) count only from frame F
- `record3d=file:F,...` to save all that the 3D renderer draws from in each frame F to `file.F`: polygons, vertices at the
  scale `highres` gives, registers, and the texture and palette memory. `tests/gpu3d/sim`'s check draws these again
- `melondump=file` with `state=`, in DS mode, to save the machine right after the state loads, for `tests/melonds` to carry
  on from in melonDS

A run also ends early when the DSi asks to be reset, as it does to go back to its menu, since the harness can't start a new
core; it prints the frame, and the NAND and SD images keep what was written.

To watch a run, `--live` also prints each way's lines as they come, marked with its mode, and `--window` shows each way's
screens in a window of its own, at most 60 times a second. The window needs SDL2 (`brew install sdl2`), and is only built
with `--window`; closing it lets the run carry on without it, while quitting from the menu bar ends the run.

`--input` also takes input from the window, at 60 frames a second: clicking or dragging on the bottom screen touches it,
and the keyboard has the buttons: arrows for the D-pad, X for A, Z for B, S for X, A for Y, Q for L, W for R, Enter for
START and right Shift for SELECT. Input only counts while the window has focus, and closing the window ends the run; give
enough frames to play, since it also stops after them.

`--wifi` turns on the software access point and links the real libslirp (`brew install libslirp`) in place of the stubs, so
runs can go online, like System Settings' connection test. What comes back from the network differs from run to run, so
runs with it aren't expected to match each other.

The first run also builds Unicorn, which needs `cmake` and `ninja`: a development version, pinned in `game.sh`, since the
release checks every write to RAM for code being written over, which makes runs much slower. Set `JIT_TEST_UNICORN` to
another Unicorn source folder, built in its `build` folder, to use that instead.

It builds in `$TMPDIR/maelle-jit-test-game`, and leaves each run's output in a `run-<mode>` folder there; set
`JIT_TEST_GAME_BUILD` to use another folder, and `JIT_TEST_CFLAGS` to build with more flags, like
`-fsanitize=address,undefined -g`.

Set `JIT_CODEGEN_SIZE` to give the JITs a smaller codegen area than the console's 32MB, like `0x200000`, so a game fills it
within seconds: generated code then goes into chunks of the area freed by retired blocks, and chunks still holding blocks are
emptied to make room, all the time, which a normal run only reaches after many minutes. The ARM9 gets three quarters of it.
Planted bugs 117 and 118 break how chunks are shared, and are caught this way, with `interp native` on Pokémon Black 2 walking
in and out of a building or Mario Kart DS with `press=40`; `mutate.sh` doesn't run them.

### As the console builds it

The other ways build the core with the Mac's compiler, and only generated code runs as PowerPC. The `gcc-` modes build
`src/core` as it is, with devkitPPC's GCC and the Makefile's flags, link-time optimisation included, plus the frame log's
sound hooks that both builds have for `audio` and `ring` (`AUDIO_CAPTURE` and `FRAME_LOG`, which only change `spu.cpp`), together with
`game.cpp` and a small runtime in `guest/`, into one PowerPC program that runs whole in Unicorn: the interpreter, the
JIT compiling, generated code calling the core's C++ directly, all of it as the console's build does it. That covers what
the Mac's build can't: code GCC makes differently from Clang, undefined behaviour each takes its own way, and the core on a
big-endian host. A `gcc-` run should match `interp` exactly, and `--mutate` plants its bug in this build too.

`guest/host.cpp` loads the program and serves its files, clock and time zone from the Mac. Its threads, like the ROM's
prefetching, take turns, only switching when one waits, so a run goes the same way every time. It reads the ROM from its
file, there being no thread to load it into memory on, which doesn't change what the game sees. The window and Wi-Fi
need the Mac's build, as do `clear` and `set`, which need its changes to the core. It needs devkitPPC, and builds in
`$TMPDIR/maelle-jit-test-gcc`, or `JIT_TEST_GCC_BUILD`.

`JIT_GUEST_GPU=1` adds the GPU 3D renderer to these modes, drawing with a simulated GPU when `gpu` or `gpu=1` is given; see
`tests/gpu3d/sim/README.md` for what that can and can't show.

What's still left to the console is the CPU itself: Unicorn's PowerPC 750 keeps its caches coherent and has no timing, so
generated code that isn't flushed to the instruction cache, and anything to do with speed, still only show there.

`GUEST_PROFILE=first:last:file` counts the PowerPC instructions run at each address from frame `first` to before `last`, the
C++ included, and saves them to the file as lines of address and count, with generated code as one line at the codegen area's
start. Counting starts at the first frame, and makes those frames many times slower. `GUEST_CALLERS=address,...` also
counts where calls to those function addresses came from, by their link register. `guest/profile.py` sums the file up by
function, lists the callers, or shows a function's instructions and source lines with their counts:

```
tests/jit/guest/profile.py <guest.elf> <file> <frames counted> [functions [N] | callers | annotate <function or address>]
```

It needs the `guest.elf` that made the file, from the build folder, since building again moves the addresses. They're instructions, not time: on the console, code that mostly moves data between buffers or
threads can take the same time with fewer of them, so check a change there with the console's frame log.

### Comparing with a release

Each run also counts the PowerPC instructions generated code runs for each CPU. Unicorn has no timing, but with the same
frames, more instructions in generated code means more work for the console, so `bench.sh` compares them with an older
commit's, like the last release before making a new one:

```
tests/jit/bench.sh <commit or tag> <ROM, or - for none> <folder with the system files> <frames> [game.sh options]
```

It checks the commit out in `$TMPDIR/maelle-jit-test-bench-tree` with this tree's harness, runs both cores at once in
`game.sh`, then prints each run's counts, the change in instructions, and whether the frames and memory still match. Older
cores only work as far back as `patch.py` still applies to them; v0.5 does. The counts leave out the C++ that generated
code calls, which runs natively on the Mac, so a change there only shows in the `interp` time, and only roughly. At 17fa864,
Mario Kart DS in a race (`press=40`, 2500 frames) and Pokemon Black (`press=37`, 6000) ran within 3 instructions of v0.5
in billions, with the same frames; Pokemon's main RAM differed, probably from the new cartridge chip ID.

Fast timing lets generated code count cycles in batches, so its runs differ from the interpreter's by design; it can still be
run alone to see that a game works. With exact timing, any difference is a bug, and so is any with fast timing and
`selftest`, which makes generated code check after every instruction like the interpreter; the run loop's other fast-timing
rules, like how long the ARM9 runs ahead of the ARM7, still apply. Before a release, run that over every ROM there is:

```
tests/jit/selftest.sh <folder of .nds ROMs> <folder with the system files> [frames, 1500] [workers, 8]
```

It runs each ROM in DS and in DSi mode with `fast selftest frameskip=5 press=60`, as the console's self-test does, prints
each result and fails if any run parts or doesn't finish, with the logs in `$TMPDIR/maelle-jit-test-selftest`. Sweeps
compared only exact timing with the interpreter until 794a6eb, which is how a fast-timing difference in 41 of 62 ROMs went
unnoticed in v2.0; 62 ROMs take about 10 minutes on 8 workers.

Fast timing is also what lets generated code leave out flags, since they can only go unread between the instructions of a
batch. `--modes "native clear set"` with `fast` checks that on a whole game: all three should match frame for frame and in
memory, and each run says how many flag-setting instructions it generated without their flags, or with only the carry.

The emulator works on the core's own state while generated code runs. The block cache and the memory maps are areas whose
reads go to the core, with the 64-bit pointers in them turned into the emulator's 32-bit addresses. The interpreter and the
scheduler's values are read and written far more often, so they're copied into the emulator in its byte order when generated
code is entered or a call from it returns, and copied back when it calls or returns, which is the only time C++ runs; a
write anywhere generated code shouldn't write stops the run. Main RAM and the core object are mapped into the emulator
directly, so memory the maps point to is shared; anywhere else gets a null pointer, which sends accesses through the slow
path. Memory generated code doesn't run from is mapped without execute permission, so Unicorn doesn't check writes to it
for code being written over. Calls from generated code
to C++, like interpreter handlers and the interleave helper, run for real. Each CPU has its own emulator, since ARM7 code
can run during a stop in ARM9 code.

Mario Kart DS with `press=40` reaches a race by about frame 1500. DSi mode with no ROM and `press=1250` is at the DSi menu
by frame 1300; the next press, at frame 2500, starts the DSi Browser, which runs until it finds no network. With
`keys=1500:0`, Left (key 5) every 40 frames from 1640 to 1880 and `1960:0`, it starts System Settings, up by frame 2900.
Pokemon Black 2 in DSi mode with `press=37` names the rival by frame 4400. With generated code in Unicorn, these run at 15 to 65 frames a second.

## NDMA

`ndma.sh <ROM> <system files folder>` checks the DSi's NDMA channels and everything that triggers them, on the Mac with the
interpreter, and prints how many checks passed. The ROM is only read from, by the DS cart trigger's checks, so it needs to be at
least 1.5MB; any game will do. It runs in DSi mode, so the folder needs a NAND. See `tests/hardware` for the ROM that showed how a
real DSi behaves.

## GBA slot

`slot2.sh <DS ROM> <system files folder>` checks the GBA slot in DS mode, on the Mac with the interpreter, and prints how many
checks passed: what an empty slot reads at each ROM access time, `EXMEMCNT` giving the slot to one CPU, each accessory (Rumble
Pak, Memory Expansion Pak, Guitar Grip, Easy Piano, paddle, solar sensor), the GPIO pins of Boktai and WarioWare: Twisted
carts in DS and GBA mode (WarioWare's gyro read the way GBATEK's example does), and Yoshi Topsy-Turvy's tilt sensor in GBA mode,
with small GBA ROMs it makes. The DS ROM only gives the solar sensor's header its logo, and GBA mode
needs `gba_bios.bin` in the folder. The expected values come from GBATEK, DeSmuME and melonDS, not a real DS.

## Display FIFO

`fifo.sh <DS ROM> <system files folder>` checks the main memory display FIFO, on the Mac with the interpreter, and prints how
many checks passed: what writes of each size to `DISP_MMEM_FIFO` do, engine A showing it in display mode 3 with master
brightness, display capture taking it as source B alone and blended, DMA timing 4 filling it in different ways and being
stopped at V-blank, the ring repeating when nothing fills it, and DSi NDMA mode 9. The display checks run in DS mode, DS mode
with the 2D threads and fast 2D, and DSi mode, so the folder needs a NAND. Any small ROM will do, since it isn't run. The
expected values come from GBATEK and melonDS, not a real DS; `tests/hardware`'s FIFO test is for that.

## DSi microphone

`mic.sh <DS ROM> <system files folder>` checks the DSi's microphone FIFO (`MIC_CNT`, `MIC_DATA`) and `SNDEXCNT`, on the Mac
with the interpreter, and prints how many checks passed: register bits, nothing arriving unless both enable bits are set,
every rate and data format through NDMA mode 0xC, the order of samples in each word, the status bits as the FIFO fills to
an overrun, clearing it, the interrupt modes, NDMA starting late and stopping, and save states. Any small ROM will do, since
it isn't run. It runs in DSi mode, so the folder needs a NAND. The expected values come from GBATEK, not a real DSi.

## Loading ROMs into RAM

`romload.sh <DS ROM> <system files folder>` checks loading ROMs into RAM with the padding after their used part left for when
it's read, on the Mac, and prints how many checks passed: what gets loaded for the size in the header, reads all over the ROM
against the file, with marks in the padding, while streaming and after, restarts keeping what was loaded, stopping early,
sizes in the header that can't be right, and homebrew being loaded whole. It changes a copy of the ROM, which needs at least
4 MB of padding; a DSi-enhanced one like Korg DS-10+ checks the DSi's size too.
`JIT_TEST_CFLAGS="-fsanitize=thread -g"`, with its own `JIT_TEST_GAME_BUILD`, checks the threads.

## DSi SD card and NAND

`sdmmc.sh <DS ROM> <system files folder>` checks what the DSi's SD/MMC controller reports about its cards, on the Mac with
the interpreter, and prints how many checks passed: the NAND's CSD (a real DSi eMMC's), the CSD of standard- and
high-capacity SD images of several sizes and the capacity a driver works out from it, the OCR's capacity bit, the SCR and SD
status read through the FIFO, the bus width from ACMD6, the card detect after a reset, multi-block writes with the first block
in the FIFO before the command and NDMA sending the rest (as Flipnote Studio's backup does), the cache writing back to the
files only later and never past their ends, and an empty SD slot, whose commands time out while the NAND and Wi-Fi
chip still answer. It makes sparse images in its run folder and removes them. Any small ROM will do, since it isn't run. It
runs in DSi mode, so the folder needs a NAND. The SD card values come from the SD specification, not a real DSi.

## Save states

`states.sh <DS ROM> <system files folder>` checks save states' files, on the Mac with the interpreter, and prints how many checks
passed: the quick state and the listed ones holding the same data, a game going on the same from either, pictures reading
back exactly, the list's order and which files it takes, states from the same second, files that aren't states or are from
DSi mode, replacing a state without losing the old one if that fails, and deleting the last one. The ROM is run for 400
frames in DS mode first, so it has to be a game that boots. The menus, hotkeys and taking the picture need the console.

## Cheats

`cheats.sh <DS ROM> <system files folder>` checks cheats, on the Mac, and prints how many checks passed: cheat files with either
line ending, with or without empty lines between cheats, saving them, and Action Replay codes for writes, conditions, loops,
the counter, the data register and copies, and reading a made-up `usrcheat.dat`, whole and damaged. Any ROM that loads will
do, since it isn't run. The expected results come from GBATEK and Nitro Hax's cheat engine, not a real Action Replay. The
menus need the console.

## DSi headphones

`gpio.sh <DS ROM> <system files folder>` checks the DSi's GPIO pins and the touchscreen controller's headset detection, on the
Mac with the interpreter, and prints how many checks passed: the pins' register bits and idle levels, outputs ANDed with the
lines, the headphone pin following the GamePad's jack with its interrupt on the chosen edge, the codec's headset detection,
sticky change flag and GPI2 pin, save states, and nothing in DS mode. Any small ROM will do, since it isn't run. It runs in DSi
mode, so the folder needs a NAND. The expected values come from GBATEK, not a real DSi.

## DSi cameras

`camera.sh <DS ROM> <system files folder>` checks the DSi's cameras, on the Mac with the interpreter, and prints how many
checks passed: which I2C devices answer (the MCU and the two Aptina sensors, not the alternate cameras some software looks
for), the sensors reading 0xFF while CAM_MCNT holds them in reset, their chip ID and MCU variables, the sequencer's preview
and capture modes, a 256x192 preview picture copied by NDMA as the DSi Camera does it, mirrored and not, the conversion to
RGB555, trimming with CAM_SOFS and CAM_EOFS, overruns, standby and save states, and the AES-CCM job with only associated data
that signs a photo finishing with its interrupt and MAC. The pictures come from DsiCamera::sendFrame,
as the GamePad's camera sends them on the console. Any small ROM will do, since it isn't run. It runs in DSi mode, so the
folder needs a NAND. The expected values come from GBATEK and melonDS, not a real DSi.
