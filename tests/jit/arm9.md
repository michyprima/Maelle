# Profiling generated ARM9 PowerPC

Run a game from a Wii U state, letting the JIT warm up for ten frames before counting 30 frames.

```sh
tests/jit/game.sh "$rom" "$system" 40 --modes native fast from=0 statefile="$state" countfrom=10 profile9
```

Use absolute paths. For a boot profile, omit `from` and `statefile`. The usual totals cover the whole run.
The ARM9 breakdown starts at `countfrom` and includes entries from C++ and calls back into memory helpers,
interpreter handlers and the interleave helper. The run folder printed by the script contains `run-native/arm9.tsv`.
Sort it with `sort -rn arm9.tsv | head -30` to see the busiest emitter lines. The columns give the number of
PowerPC instructions executed, the emitter or stub, and the emitter statement. One statement can emit several words.

In the test copy of the JIT, each emitted word gets a source label in a separate table. Rewriting a word updates
its label, so linked jumps can appear under `patchJump` and reused code addresses count toward the current block.
Unicorn counts each ARM9 instruction as it executes. The harness checks that every executed word has a label
and that the breakdown sums to the ARM9 count for the selected interval. ARM7 retains the usual block estimate
unless `exact` is also given.

## Five saved scenes at f0a3ffc

One state per game, DS mode, fast timing, Auto ARM9 speed, frames 10–39. Each run matched a separate `exact`
run over all 40 frames for screen hashes, cycles, PCs, final RAM and WRAM hashes and ARM9 instruction count.

| Game | PPC/frame | Memory | Flags | Cycle checks | Dispatch | C++ memory calls/frame | Interpreter calls/frame |
|---|---:|---:|---:|---:|---:|---:|---:|
| Bowser’s Inside Story (USA) | 11.41M | 8.74% | 27.57% | 11.62% | 1.25% | 2,017 | 2.0 |
| New Super Mario Bros. (Europe) | 2.72M | 17.59% | 10.80% | 9.42% | 2.43% | 5,294 | 6.5 |
| Phantom Hourglass (Europe) | 2.07M | 17.86% | 10.25% | 8.73% | 3.14% | 4,057 | 11.7 |
| Solatorobo (Europe) | 1.16M | 15.00% | 10.33% | 9.83% | 2.87% | 824 | 2.1 |
| Ultimate Mortal Kombat (Europe) | 2.45M | 13.94% | 12.01% | 9.25% | 1.45% | 2,867 | 24.7 |

Percentages cover only the bodies of `codeMemory`, `codeFlags`, `codePost` and `codeDispatch`, respectively.
Call sites, register accesses, list transfers, slow cycle checks and dispatch misses have separate labels.
The counts exclude execution inside C++ and say nothing about cache stalls, branch prediction or elapsed
time on Espresso. The Mac harness substitutes helper addresses, which can also change call lengths.

## Where to experiment

- **Cycle checks** returned directly in 98.95–99.75% of checks. Compare the counts for `e.mr(R_CYCLES, 3)`
  and `e.add(3, 3, R_CYCLES)` in `codePost`. Saving one instruction on the common path would remove roughly
  1.7–2.0% of the generated work in each scene. Preserve the old global time on the slow path.
- **Memory** reached the mapped path on 88–98% of single-access stub entries. All 2,959,304 mapped word loads
  took the aligned return. Test whether known alignment can avoid the alignment check while retaining rotation
  for other loads. The map lookup and page-offset mask also deserve measurement on hardware.
- **Flags** were especially expensive in Bowser’s Inside Story. Of 5.76M arithmetic flag updates, 5.74M used
  subtraction. Check which consumers need all four flags before specializing that path.
- **Dispatch and interpreter calls** have less potential by instruction count here. The generated interpreter
  call sequence stayed under 0.012% in each scene. Time the handlers separately before inferring their cost.

## Wii U timing with Door AD

The experiment kept ARM9 R0–R2 in PowerPC r14–r16 across generated blocks. We dropped the prototype
because the measured savings were too small to justify the extra register synchronization logic.

All 40 passes on December 22, 2026 passed the state, activity, configuration and native JIT checks.
One instrumented build ran each scene four times, alternating ABBA and BAAB between games. A used
the usual register handling and B cached R0–R2. Both used the same display and audio settings.
The log verified the first saved PowerPC register on each pass (r17 for A and r14 for B).
The harness had the same ten GPU and I/O profile mismatches in both modes.

The table shows mean emulation time from the end of input polling until the frame finished, before
the display wait. Each mode contributed 600 frames per game, frames 41–340 of two runs. Positive
savings mean less time with caching. Percentages use unrounded timings.

| Game | A (ms) | B (ms) | Savings |
|---|---:|---:|---:|
| Pokémon Black 2 | 11.444 | 11.295 | +1.30% |
| Mario Kart DS | 9.257 | 9.228 | +0.31% |
| Final Fantasy Crystal Chronicles – Ring of Fates | 9.624 | 9.586 | +0.39% |
| Solatorobo | 17.026 | 16.916 | +0.65% |
| Contra 4 | 7.753 | 7.694 | +0.76% |
| Metal Slug 7 | 9.999 | 9.902 | +0.97% |
| Tokyo Beat Down | 8.299 | 8.300 | −0.01% |
| Metroid Prime Pinball | 6.354 | 6.291 | +1.00% |
| Arkanoid DS | 10.722 | 10.678 | +0.40% |
| New Super Mario Bros. | 10.546 | 10.566 | −0.18% |

Mean time fell from 10.102 to 10.046 ms. Giving each game equal weight, savings averaged 0.56%.
Restricting each pair to frames with matching ARM9 PC and polygon count retained 5,952 of 6,000
comparisons and gave 0.54%. Both adjacent pairs agreed on the direction in each game.
Frames over 16.68 ms fell from 387 to 381, while skipped frames rose from 65 to 68. Solatorobo
accounted for all audio underruns and all but three baseline and two cached skips. With only two
runs per mode, the data support a small saving in core work, with no clear improvement in delivery.
