# Checking a state in melonDS

Plays on from a Maelle save state in melonDS as well as in Maelle, on the Mac, saving both's screens, to tell a glitch Maelle
makes from one the game makes itself. melonDS can't load Maelle's states, so the Mac harness loads the state and saves the
machine as it is then, and a small program around melonDS's core boots the game, puts that machine in place and carries on.

```
melonds.sh <DS ROM> <folder with the system files> <state> <frames> [press=N] [keys=frame:key,...] [from=N] [to=N] [boot=N]
```

The folder needs `bios9.bin`, `bios7.bin` and `firmware.bin`, the ones the state was made with. The state can be one from the
console, as `statefile=` takes them in `tests/jit`. `press=` and `keys=` give both the same inputs, counted the same way as
in `tests/jit/game.sh`, from frame 1, which is when the state loads. `from=` and `to=` choose the frames whose screens are
kept, both screens as one 256x384 PPM per frame, named by frame, in `maelle-melonds-run/maelle` and `maelle-melonds-run/melonds`
in `$TMPDIR`. `boot=` is how many frames melonDS runs the game from the start before taking over, 300 by default.

The first run downloads melonDS at a fixed commit and builds its core, without its frontend or JIT, into
`$TMPDIR/maelle-melonds-<commit>`, or under `MELONDS_TEST_BUILD`. It needs `cmake` and `ninja`.

## Reading the results

The two emulators don't time things the same, so the same moment can land on frames some way apart, and inputs on fixed
frames can be taken at different points: compare what happens, not frame numbers. Mario & Luigi: Bowser's Inside Story's
state after a won battle, with `press=20`, fades back to the field at frame 136 in Maelle and 143 or 162 in melonDS, and
both draw the same black blocks in the fade's first two frames, so that one is the game's.

## What carries over

Main RAM, shared and ARM7 WRAM, the TCMs, VRAM and its mapping, palettes and OAM; both CPUs' registers in every mode,
whether they're halted and their interrupt registers; timers, DMA, the IPC registers and FIFOs; the 2D engines' registers,
display capture's, POWCNT, EXMEMCNT, KEYCNT and DISPSTAT; the 3D engine's matrices and stacks, viewport and its
rendering registers; the sound channels; the save; and a few more registers listed in the harness's `melonDump`.

Not carried over: what the game set up once at startup and doesn't change, like the ARM9's caches and memory protection,
which melonDS gets from running the game for `boot=` frames first; the geometry the 3D engine has, so whatever the frame
before the state showed isn't drawn until the game draws again; and transfers half done, like a card read or DMA under way.
The game going wrong in melonDS soon after the state, when it doesn't in Maelle, is the first thing to suspect from those.

The harness writes the values in its own order, which `driver.cpp` reads back in the same order and checks it reached the
end, so the two have to change together.
