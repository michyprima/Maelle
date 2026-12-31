# Simulated Wii U GPU

Runs the GPU 3D renderer on the Mac, and the whole app around it if asked. `gpu3d_wiiu.cpp` and its compiled shaders are used
as they are, built with devkitPPC and run in Unicorn like the rest of the harness's `gcc-` modes; only the GX2 functions they
call go to `latte.cpp`, which does what the Wii U's GPU does with them, in software. It knows what Maelle uses and some more, see
"What it knows" below, and stops with a message starting with `latte:` at anything else. It isn't a Wii U emulator, and has no timing.

**A difference from another renderer isn't a bug in Maelle until the console shows it too.** This only counts as evidence for what
was compared with a console, which the tables below list.

## Using it

For the whole app and the console check, initialise the MiGoomba submodule with `git submodule update --init`.
The builds use the local wiki if available when generating missing manual pages, otherwise they use the offline placeholder.
If the replay ROM hasn't been built, the scenes use a homebrew header from devkitPro's ndstool.

`JIT_GUEST_GPU=1` builds it into the harness's guest, and `gpu` picks it (`gpu=1` for Multisample), with `highres`, `highres=3` or
`highres=4` for the scale:

```
JIT_GUEST_GPU=1 tests/jit/game.sh <ROM> <system files> 300 --modes gcc-native gpu highres ppm=out.ppm
```

| Variable | What it does |
|---|---|
| `LATTE_PIXEL=x,y` | Prints every draw, value and test that reaches a pixel, at the target's own resolution |
| `LATTE_WIDTH=n` | Only in targets this wide |
| `LATTE_RULES=name=value,...` | Tries another rounding rule, see `rules.h` |
| `LATTE_THREADS=n` | How many threads draw; the results are the same |
| `LATTE_SHOTS=path:N,N,...` | In the app, saves what these refreshes give the TV and GamePad as `path.N.tv.ppm` and `path.N.drc.ppm`; `path:/N` saves every Nth |
| `LATTE_RECORD=path:N,N,...` | In the app, records what the interface draws for these refreshes, for the check's `app` group |

## The whole app

`JIT_GUEST_UI=1` builds Maelle itself: `ui.cpp` has `main_wiiu.cpp` in it as it is, with the rest of the interface and WHB's
own display code, and stands in for the system around them. There's a GamePad with buttons and touches from the command line and
an SD card in a folder, but no sound comes out and there's no other controller, camera, microphone, keyboard or network.

```
JIT_GUEST_UI=1 tests/jit/guest/build.sh <build folder> <Unicorn folder>
LATTE_SHOTS=shot:60,300 <build folder>/host <build folder>/guest.elf <SD card's folder> rom=roms/game.nds frames=301
```

| Argument | What it does |
|---|---|
| `rom=` | Starts this one, as a forwarder would; without it, the file browser opens |
| `frames=N` | Ends at this refresh, 600 if not given |
| `keys=N:hex,...` | From refresh N on, holds these `VPAD_BUTTON_` bits; `N:0` lets go |
| `touch=N:x:y,...` | From refresh N on, touches there, in the units of `VPADTouchData` after calibration; `N:-1:0` lets go |
| `tv=1080\|720\|480\|480w` | The TV's mode; `480` is 4:3 |
| `nogamepad` | No GamePad, though without other controllers |
| `font=file` | A copy of the system's font; without it, menus use the bitmap one, unlike on the console |

Settings come from `wiiu/apps/maelle/maelle.ini` in the SD card's folder. The app has a clock
of its own, on which work takes no time, so runs repeat, and nothing here tells how smooth or fast it is.

The pictures are what the app gives the system. How the TV and GamePad scale them after that isn't simulated.

## What it knows

All that Maelle calls, and since then these too, which it doesn't, so that it could. They were compared with a console in the
`calls` group of the GPU check, in a ninth, tenth and eleventh run. The first two ended early, at draws that make the console's GPU
stop, and the last one, without those, got to the end.

- State: every `GX2Set...` for the alpha test, blending, colors, depths and stencils, culling, clipping, line and point sizes,
  scissors, channel masks and views, with its `GX2Init...Reg`, `GX2Get...Reg` and `GX2Set...Reg`, and the default state. They
  become the GPU's registers in `gx2.cpp`, and `latte.cpp` reads those and leaves a copy in the context's memory.
- Draws: strips, fans, loops and quad strips, restarting, a first instance and values for every few instances, indices of all four
  types, immediate ones, and `GX2RDrawIndexed`.
- `GX2ClearBuffersEx`, the values depth buffers are cleared to, tiling apertures, semaphores, event callbacks, what shaders need,
  the rest of GX2R's memory functions, and what the system answers.

**All that these runs gave is the same now**, but for the size, tile mode, swizzle and alignment of tiled surfaces, which are all
kept as rows here, and what's noted as only here to look things up.

These were right the first time, so they're blind results:

- Lines, strips, fans and loops without indices, and lists with indices of all four types.
- Restarting in all nine kinds of draw, with the default index and others, also at the end of a list and twice in a row. It
  compares all 32 bits, so the default one never ends anything with indices of 16.
- A first instance with values for every 1, 2 or 3 instances, `GX2RDrawIndexed`, and big-endian immediate indices.
- `GX2ClearBuffersEx`, semaphores, what shaders need, event callbacks and the system's answers.
- Tiling apertures of surfaces with 4 and 16 bytes a pixel, read and written, in the three byte orders that can be asked for.
- Restarting with immediate indices.

These were changed to fit the console's results. The eleventh run then tested the rules for points, lines and one-byte apertures on
others, with nothing changed: new points and lines of random sizes, with 1 and 4 samples (1,048,576 pixels), and apertures of three
other sizes. They were all the same. The other rules only have the results they come from:

- `GX2GetStencilMaskReg` gives its masks back the wrong way around, and so does `GX2GetPointSizeReg` its sizes, without their
  fractions. The other nine kinds of registers were right, but for the last bit of the guard band.
- A context's memory is little-endian. The defaults for stencil masks, line widths and two bits of the polygon mode.
- Quad strips split between the first and last corner of each four.
- The top of a point is rounded up to 1/16 of a pixel. Wide, steep lines lost pixels here near their ends, which was a mistake in
  the simulator and not a rule.
- Apertures of surfaces with one byte a pixel mix up their pixels, see `gx2.cpp`. Smaller ones than 64x32 stop the simulator.
- GX2R's alignments, and that clears leave the space after each row alone.

Little-endian immediate indices stop the simulator: with 16 bits they make the console's GPU stop, and with 32 it drew nothing.

Then these, which the `more` group compared in a twelfth, thirteenth and fourteenth run, and `more2`, `more3` and `more4` in the three after that:

- Drawing polygons as lines or points, culling, offsets, both sides' stencils, logic operations, sample masks, alpha to mask, the
  limits of points' sizes, no rasterizer, and cutting shapes where they're too near, too far or too far past the view.
- Uniform blocks, textures in vertex shaders, borders, truncated coordinates and textures compared with a depth.
- Display lists, `GX2CopySurfaceEx`, swizzles, the sizes and registers of hierarchical depths, and `GX2GetLastFrame`.

These were right the first time:

- Culling, polygons as lines and points but for quad strips, stencils, logic operations, sample masks, vertex textures, borders,
  copies, swizzles, and what lists draw and leave.
- In the thirteenth run, after the rules were changed for the twelfth: offsets of polygons as lines and points, no rasterizer, what's
  said of the last frame, and textures compared with any depth at any coordinates.
- In the fourteenth, new pictures of cut shapes, offsets and compared textures, but not the random shapes below.

These were changed to fit the console's results, so they aren't blind:

- What's left of a cut shape, and its values and depths, see `clip`. Polygons drawn as lines or points become those before they're
  cut, but each triangle that's left of them has its own side and offset, and one without an area always counts as a back.
- Places on the screen go from -16384 pixels to 1/256 below 16384, as far as 23 bits with a sign do.
- What's equal at both ends of a side that's cut stays the same, places and weights, instead of getting a bit smaller.
- What a much larger number leaves of a smaller one in a sum, see `add`: nothing, for the weights and 1/W of cut shapes too.
- A uniform block's size has 9 bits, in steps of 256 bytes. One of 0x20000 bytes reads as zeros, which is what the first draw with
  blocks got.
- Offsets, see `depthOffset`. The dithers of alpha to mask, truncated coordinates, and the weights of compared textures.
- How large the parts of display lists are, and what `GX2GetLastFrame` gives: what was on the screens before the app. It's black here,
  and drawing with it wasn't tried on the console.

What still differs or isn't known:

- Random shapes, 1,024 in each picture (`more-draw-any-` and `more-depth-any-`), cut or not, in views of all sizes, were drawn in
  four runs. Each run's shapes were new to the rules, which then changed for them:

  | Group | Pictures | Pixels that differed at first | Causes |
  |---|---|---|---|
  | `more` | 8 | 9,198 of 2,097,152 | Facing and offsets of polygons as lines and points, places too far away |
  | `more2` | 24 | 7,629 of 6,291,456 | Sums for weights of shapes that get close to a W of 0, and a piece that was left out |
  | `more3` | 48 | 2,407 of 12,582,912, only in values, in 4 of 49,152 shapes | The last place on the right, and equal weights |
  | `more4` | 48 | 131 of 12,582,912, in 1 of 49,152 shapes | Values counted from a corner with a W of 0 |

  Now all of them are the same, which isn't a blind result any more.

Then the gaps that were left, in the `gaps` group and, each made after the rules that the one before told, `gaps2` to `gaps4`, in an
eighteenth to twenty-first run:

- Shapes and lines cut exactly where W is 0, and values from corners there.
- 2 samples a pixel, with sample masks and alpha to mask.
- Borders with a color of their own, for pixel and vertex shaders. The geometry shaders' ones are only kept.
- Linear filtering of R8, R16, RG16, D24, R32F, RG32F, RGBA32F and sRGB RGBA8, and what sRGB's 256 values are.
- What `GX2SetDefaultState` sets, and contexts that are set again after it.

| Group | Pictures and lists | The same at first | What was wrong |
|---|---|---|---|
| `gaps2` | 82 | 70 | Borders of textures with their channels in another order, sRGB borders, 16-bit depths to compare with, contexts, one depth |
| `gaps3` | 40 | 36 | Rounding of 16-bit borders right below a half, and a context's memory |
| `gaps4` | 13 | 12 | A guess about a context's memory, which is gone |

**All of them are the same now**, but for what's only there to look things up: the commands of the default state, and the sizes of
surfaces with 2 samples, where the simulator has no compression data. The border pictures of `gaps` itself can't be compared, since
that check didn't wait for the GPU. These were right the first time:

- Everything with 2 samples: 21 pictures.
- In `gaps2`, 16 pictures of any shapes near a W of 0 but for one pixel, and 2 full of shapes with both Z and W at 0; filtering in all
  formats; triangles whose depth hardly changes.
- In `gaps3`, 19 more pictures of such shapes and depths, the sRGB borders, and contexts set again in six ways.
- In `gaps4`, all 12 pictures of borders, half of whose colors are right next to where they round to another number.

What these runs told:

- Depths keep the rules of other sums: slopes under a quarter of the last bit are left out, see `polygonDepth`, and so is a tiny depth
  that's subtracted from a much larger one.
- Formats with one or two channels repeat them, depths with stencils too.
- A border's channels don't follow the texture's into every order they can be put in, see `borderSlot`.
- The colors of borders are registers that change at once, also for draws from before that the GPU is yet to do. The simulator stops
  when that could happen.
- The default state sets less than a new context has: not the sample mask, the scissor or the viewport.
- After no context is set, the last one's memory doesn't get what's set. But it comes back with all of that. Why isn't known.

Then 55 more formats, in the `fmts` group and, each made after the rules that the one before told, `fmts2` to `fmts6`, in a
twenty-second to twenty-seventh run: those with 4, 5, 6, 8, 10, 11, 16 and 32 bits a channel, signed, whole numbers and floats, depths with
stencils, and BC1 to BC5. They're read, filtered, compared with borders, drawn to, cleared, blended and averaged wherever GX2 can,
and so are the 7 that were only read before.

| Group | Records | The same at first | What was wrong |
|---|---|---|---|
| `fmts` | 100 | 41 | Filtering, texels of signed and compressed formats. It stopped the console's GPU before its end |
| `fmts2` | 399 | 186 | Borders, clears, blending, averages, some writes and filters |
| `fmts3` | 420 | 347 | Borders with the channels in any order, infinities and very small numbers, averages of floats |
| `fmts4` | 506 | 394 | Borders with the channels in any order, and 62 values blended with 16 or 32 bits |
| `fmts5` | 411 | 378 | Blend constants, which were cut to 12 bits in all formats, a kind of factor from 1, and filtering what isn't a number |
| `fmts6` | 445 | 438 | The sign of a filtered 0, and a blend constant that isn't a number in `RGBA8` |

**All of `fmts3` to `fmts6` are the same now**, and what of the first two can be compared. The rules for borders' channels passed
`fmts5` and `fmts6` at the first try, and those for blending, from `fmts5`, passed `fmts6`. What `fmts6` told is too little to need a
run of its own, so nothing tested that blind. These can't be compared:

- The 10 pictures of compressed textures in `fmts`, which had them in rows. The console reads other blocks then, or its GPU stops when
  it filters, so the simulator stops.
- 33 pictures in `fmts2` that blend in rows in the 11 formats with 1 or 2 bytes a pixel. The console loses some of what's drawn, not
  always the same, so the simulator stops there too. In tiles they're fine.

These were right the first time:

- In `fmts3`, blending in those 11 formats in tiles, all texels, filters, writes and sizes, and sRGB's lowest levels.
- In `fmts4`, all of that again with other values, all clears, and every average, also of floats of any size, infinities and NaN.
- In `fmts5`, all 1,296 orders of a border's channels with other colors in each of 64 formats.
- In `fmts6`, those again, 256 borders in each of 62 formats, blending right next to where its rule changes, blend constants of any
  size in all formats but `RGBA8`, and infinities filtered.

What these runs told:

- Which of a border's channels one of the texture's gets depends on the order and on how many the format has. `fmts4` has all 1,296
  orders in each format.
- Averages of floats add one color after the other, see `average`. The order isn't the samples' own: the GPU keeps a pixel's colors in
  numbered places, a draw takes the first one that no other sample has, and they're added from the last place to the first, each once and
  times the samples that have it. With blending, each color that's covered changes where it is, and one that's only covered in part is split.
- Colors for 8-bit formats and small floats have 6 bits of exponent: smaller ones than 2^-30 are 0, and the largest is just below 2^32.
- A blend constant is taken like a color of the shader: all of it with 32 bits, cut to 12 in others, and with the format's limits.
- Texels of 16 and 32 bits that are all 0 are filtered to 0, but to -0 if there's only one, also when it's repeated at an edge.
- Signed 10-bit colors are cleared and averaged as if they had no sign, but not blended.

Not known:

- How large the compression data of surfaces with 2 samples is.
- What the debug capture functions do; they do nothing here, and the check doesn't call them.

Then what else GX2 has for vertices, textures and other shaders, in the groups from `fetches` to `sides`, in a twenty-eighth run that
stopped the console's GPU in its second group, a twenty-ninth, and four more with other pictures of the same kinds, which were drawn
before the console ran them. The thirty-first stopped the GPU too, see tessellation below:

| Group | Records | What it has | The same at first | In the thirtieth run | The thirty-first | The thirty-second | The thirty-third |
|---|---|---|---|---|---|---|---|
| `fetches` | 301 | Vertices' values in all 20 formats, whole numbers, swaps and offsets, with fetch shaders run as programs | 244 | | | | |
| `fetches2` | 316 | The same with other values, made after the rules for those | 314 | 316 | | | |
| `depths2` | 226 | All depth buffers, with stencils, offsets, samples and conversions | 163 | | | | |
| `repeats` | 89 | Repeating textures whose size isn't a power of 2, in all formats | 61 | 89 | | | |
| `layers` | 262 | 3D, cube, array and 1D textures, their slices and views, NV12 and where levels are | 91 | 262 | | | |
| `compute` | 6 | What's set for compute shaders, read by vertices | 6 | | | | |
| `levels` | 119 | Levels: which is read, mixed and drawn to, and anisotropic filters | 35 | 117 | 118 | 118 | 118 |
| `streams` | 90 | Vertices written to memory | | 82, of which all 75 that weren't questions | | | 87 |
| `geometry` | 75 | Geometry shaders with their rings, settings and slices | | 75 | | | |
| `asks` | 100 | What the ones before didn't tell: levels of 3D and cube textures, settings that trade levels for speed, comparing at cubes' corners | | 25 | 98 | 100 | |
| `tess` | 325 | Pictures of tessellation, and the fetch shaders that GX2 writes for it | | | | 281 | 346 of 346 |
| `splits` | 408 | The vertices that it makes, written to memory | | | | 408 | 408 |
| `sides` | 834 | Tessellation with a level for each side, what's in registers after GX2's fetch shaders, and buffers that are too small | | | | | 460 of 554 |

**All of them are the same now, but for these**, which a console doesn't always give the same either:

- 3 numbers in `streams`. In the thirty-third run also the first place that's saved: it was where the run before had stopped, so there's
  another draw before it now.
- 54 pictures of lines with a level of their own. GX2's fetch shader for them uses predicates that it never sets, and gets what other shaders
  left there. The simulator stops when that can happen, and now they're drawn before anything sets one. That order wasn't on a console yet.
- 4 pictures of the thirty-second run's `tess` that showed a register nothing writes.

`tess` and `splits` had no difference that the rules caused in the last run. In `levels` each of the last three had one number that wasn't the
same, always in an anisotropic filter, and in `sides` it was in which order the triangles of strips come, and quads with only their opposite
sides the same. The rules were then changed for those. 280 records of buffers that are too small were only to look at, and the rule for them
was found from them.

What these runs told:

- Slices and levels are each multiplied by how much of them there is and cut, and added from the last to the first.
- The level comes from logarithms in steps of 1/512 that are added in steps of 1/64, see `logOf` and `lengthOf`. Anisotropic filters take an
  even number of samples around the pixel, with the ones in the middle counting twice, see `alongOf`. Where they are is cut down to a float,
  see `placeOf`.
- Bicubic filters give numbers like 1E16 on the console, so they stop the simulator.
- Registers past the ones a shader says it has read as the first one, and writes to them are lost.
- What `GX2SaveStreamOutContext` saves right after a draw is still where the draw before it ended, unless the GPU was flushed or waited for
  in between. Small draws are at times faster than that, which is the 3 numbers above.
- Values that don't change over a primitive come from its last vertex, whatever kind it is.
- With three axes the shortest one counts half as much as the one between, see `lengthOf`. Opposite faces of a cube are infinitely apart.
- The settings for speed make the part of the second level or slice change faster around the middle, see `closer`.
- Whether depths pass is filtered as if it were the format's own largest number or 0. With a stencil, the second and fourth channels are 0.
- The registers of depth buffers, and the fetch shaders that GX2 writes for tessellation, but for adaptive ones.

Tessellation comes from the pictures of the thirtieth run and the lists of vertices of the three after it, in `splitPatches`:

- Points are a step apart that comes from a table of 1/n in 10 bits, and what's past the middle is given from the other end, with the
  patch's vertices the other way around.
- Triangles are split in rows with whole levels, and in rings around the middle with others. Quads are split in quarters.
- With one level for all, it's only its fraction and the last two bits of its exponent: 0 is like 2, 16 like 1 and -2 like 2. The least
  level that's set does nothing.
- With a level for each side they're all held between the least and the most. The inside has the least of them, for quads in each direction,
  and strips join it to the sides. Quads with the same levels across are split in quarters as well, with other sizes in each direction.
- Vertices are written to memory once each, in the order they're made, but the place in the buffer moves by a line or triangle for each one
  that the hardware counts. For rows of points that's one for each point of the first row, and for each but the first of the others. A buffer
  that's too small gets the vertices that are out by the last one that fits.
- Triangles at a level from 15 to 16 hang the GPU, at least in rows. That's what stopped the thirty-first run, at its 948th record.
- Strips of quads make nothing.
- The vertex shader's registers come after the fetch shader's own, so that's where what GX2's fetch shaders write ends up. In the ones for
  quads two instructions want another register from the same place at once, and both get the last one's. In the ones for lines with their own
  levels, what should tell the two halves apart does nothing.

The levels in the last two runs' `tess`, `splits` and `sides` were random and drawn before them.

Then shaders with loops and branches, in the `flows` group, and what else was left, in `rest`: queries, drawing by their results,
rectangles, geometry shaders that get quads or what tessellation makes, compute shaders, writes to a buffer that any shader can use, and the
sizes and expansion of compressed surfaces. The thirty-fourth to thirty-sixth run stopped the GPU, which fits how the check wrote its
programs for `flows`, see `POP` below. One stop of the thirty-sixth was in `rest`, which that doesn't explain, and it never came back. The
thirty-seventh had all of it, drawn before the console ran it:

| Group | Records | The same at first | What was wrong |
|---|---|---|---|
| `rest` | 218 | 218 | |
| `flows` | 132 | 129 | Which constant a loop's step comes from, a loop with a count of 0, and one way to leave loops that no compiler uses |

They're all the same now, but for that last one, which stops the simulator. The thirty-eighth run had other values, and compute shaders,
pixels that write to memory and rectangles that are written to it, drawn before the console ran it as well. 396 of 398 records were the
same at first. The other two were rectangles with two corners level with each other, and they're the same now too.

The thirty-ninth run had other values again, with rectangles that often have corners level with each other, what's written to memory after
rectangles, pixels that write to memory with an alpha test or 4 samples, and draws whose places are in pixels. **All 463 records were the
same at first.**

The fortieth run had pixels that write to memory with depth and stencil tests, which were the same at first, as were 488 of all 495 records.
Six others were off by a pixel that a setting from the test before them dropped, a mistake of the check. The last was a loop with an ALU
clause that goes on to the next round, see below, which stops the simulator now. What it had to look up, those tests with pixels that are
dropped as well, was found from it.

The forty-first run tested that blind, with pixels that the shader, the alpha test or alpha to mask drops, and how many pixels are counted.
**All 614 records were the same at first.**

The forty-second run had pixels that write to memory and give a depth, and in the `guess` group what the simulator still guessed. It
stopped in the middle, through a mistake of the check that wrote over memory of its own. Two rules changed for it, the edges of cubes and
how many pixels are counted. In the forty-third, with other values, 737 of 743 records were the same at first. The other six were that
count again. What it had to look up gave the rules for it, and for relative registers, the registers of surfaces and most of GX2's special
states. They're all the same now.

The forty-fourth run tested those blind, and 856 of 858 records were the same at first. The other two were killed pixels with 2 samples.
What it had to look up gave the rules for the states that copy depths. The forty-fifth run had those with samples too, and more killed
pixels, and 372 of 383 records were the same at first. Three killed draws with 2 or 4 samples and the copies with samples changed two
rules, see below, and are the same now. The last record isn't: the console wrote a part of the picture before it into a depth buffer that
had its memory by then, which is a mistake of the check.

The forty-sixth run had copies of depths into 16 formats, with and without samples, and 465 of 496 records were the same at first. The
others gave the rules for depths that are floats and for the order of averages. With those, six pixels are still different, all of them
where the console's timing decides, and the same mistake of the check. What it had to look up gave the rules for clears and blending in
the formats of depth buffers. The check draws 18 of its records in another way since, so those can't be compared with it any more.

The forty-seventh run tested that blind, and 574 of 587 records were the same at first. Eleven of the others were averages of floats drawn
to many times, which told how colors with more than one sample are added, and one had clears with the smallest float there is. They're all
the same now. The last is the mistake of the check, whose first remedy didn't work. Copies that depend on the console's timing were drawn
twice, and three samples weren't the same the second time.

The forty-eighth run tested the averages again, also after drawing only some of the channels and after `GX2ExpandAAColorBuffer`, and 610 of
612 records were the same at first. One was which small reds are kept in clears of 0x811, which is known now. The other is the mistake of
the check: parts of a picture that another test had cleared were written into the depth buffer that got its memory. Those tests keep
their memory now.

The forty-ninth run tested that, and **all 612 records were the same at first**. What it had to look up told which pixels run together,
what loops do with an ALU clause that goes on to the next round, and where strips with a level for each side get their indices.

The fiftieth run tested those blind, and 1065 of 1228 records were the same at first: all of the strips, the queue of indices and which
pixels run together. The rule for loops was wrong, and some draws had groups of pixels that the console sent early, see below. Those tests
now draw less at once, so that it does the same every time.

The fifty-first run had other values, deeper loops, indices of 16 bits, and more samples with depths, stencils and a scissor. It stopped at
a strip of quads that the run before had drawn without stopping. 1363 of the 1447 records that it had were the same at first, with the
simulator started again where the console was. The others gave the rules for loops, for what the queue has and for which pixels run
together with more samples. All but one are the same now: that's the first place that's saved after the console started again, as in the
thirty-third run. With those rules the loops of the fiftieth run are the same as well, if the simulator takes the console's groups.

The next runs each had other values, and tests for what was still a guess. Where the console stopped, the simulator was started again there:

| Run | The same at first | What the others gave |
|---|---|---|
| 52 | 1569 of 1594 | What goes back where a loop's round ends in a branch, which was still wrong for more than one, and a wrong rule for strips that are too short |
| 53 | 1703 of 1738 | That short strips take as many indices as they have, for each instance |
| 54 | 1778 of 1808 | That it's a place of the whole stack that goes back, not of the loop's part. Of six versions that were made before the run, one has all 344 loops |
| 55 | 1799 of 1854 | Which place that is for loops in two or three branches. The 344 other loops were the same at first |

| 56 | 2004 of 2004 | The first with nothing new. It has 536 loops, 128 of them in two to seven branches. How it goes on after three was a guess before |

1591, 1735, 1806 and 1851 of the first four are the same now, all loops too. The other 11 aren't rules, as far as these runs tell:

- 2 are the first place that's saved after the console started again.
- 7 are places that were 0 after draws that make nothing, where others like them kept the one before. That came five times in the four
  runs, and not when one of them was drawn again with the same values.
- In 1 the first 64 vertices were written 36 vertices too far, and not when it was drawn again.
- In 1 the console sent a group of pixels early, with 9 of its 16 blocks. With that in the simulator all of the picture is the same.

The fifty-first to fifty-third run stopped the GPU five times, always at quads with a level for each side, and so did the fifty-sixth in the
tests for that at its end, which aren't counted above. After it the console gave the same as the simulator for the other 512 of them, but for
the place that's saved when nothing is written to memory, which is 0. All six had read the index that starts others over as the fourth level
of a quad, with more after it. That often came from what others had left in the queue, so it looked like it stopped at random.

The last two runs only had tests for that, in the group `freezes`: 576 draws of quads and triangles, and 704 with other values. The console
stopped at 24 and 32, all where the simulator does now. It drew the other 492 and 556 that it got to with the same results, but for one
place that was saved right after such a stop. Less than a quad after that index is enough, which was a guess that the last run changed, and
another instance isn't. It doesn't matter if the index is a number. In the app `GX2ResetGPU(0)` got the GPU to work again each time, so it
went on by itself. What that function's number is for isn't known.

What these runs told:

- A `POP` goes on at its address when nothing was active before it, as after a break. With an address of 0, which the check had until the
  thirty-seventh run, the program starts over with the pixels that are still in the loop, and the GPU stops or loses the others. That
  explains the results of the two runs before it as well.
- A break's own pop count is only used when it jumps, so what's on the stack depends on which pixels run together.
- The constants of loops are found by number, not in bytes. The end of a loop has one of its own, and that's the one with the step.
- Rectangles go from the first corner to the third. In a direction where those are level, they go to the second instead. They're never culled.
- Compute shaders run as points without a place, 64 for every group whatever size the shader says those are, with only their number.
- All pixels of a 2x2 write to memory, also those outside of the triangle or killed before, as long as one of the others is left.
- Rectangles are written to memory without looking at whether they fit. What's written next goes after them, but the place that's saved is
  as if they weren't there.
- Pixels that the alpha test drops write to memory as well.
- Pixels that a depth or stencil test drops don't, as those tests come first. With alpha to mask, the alpha test or a shader
  that says it drops pixels they come after the shader, and all that are covered write.
- A shader tells the GPU in `DB_SHADER_CONTROL` if it drops pixels, as all that a compiler makes do. If it doesn't, the ones that it drops
  still change stencils and are counted.
- When pixels leave a loop's round and something comes off the stack later, the console can also leave out pixels that left in rounds
  before. It keeps who left in one place. That goes on the stack with the ones of this round, if there are any, and comes back from there.
  When the last ones leave from a branch, what comes back is what was put in one place of the stack, or in the last if there are less. That's
  the first place from the loop's own on, counted from 0, that's 1 or 2 past a multiple of 4. Loops in up to seven branches do that.
  Which ones depends on the pixels that run together. None of Maelle's shaders have loops.
- 16 blocks of 2x2 pixels run together, also from different triangles. They're packed in tiles of 32x32, 8x8 and 4x4 from the corner that a
  shape starts at, or in rows of an 8x8 tile when there are more samples and it isn't covered whole, a scissor cuts it, or depths or
  stencils are tested. With about 27 groups or more running, a console sometimes sends one that isn't full. It doesn't do that the same way
  twice, so the simulator never does.
- Indices for tessellation wait in a queue in pieces of 16 bytes. Strips with a level for each side only take one patch's, so later draws get
  what's left, with their own size of indices: two of 16 bits can become one of 32. Strips too short for a patch take what they have.
- Levels that aren't numbers are the most or the least by their sign.
- When a quad's fourth level is the index that starts others over, that quad isn't made if it's the last one. If there are any more indices after it, the
  GPU stops. The simulator stops there with a message. For triangles, and for a quad's other sides, it's a level like any other.
- `GX2ResolveAAColorBuffer` leaves a linear surface empty.
- A shader that gives depths runs before the depth and stencil tests, whatever else it does.
- When it also drops pixels without telling, those are tested with their triangle's depth, but only in tiles of 8x8 pixels that the
  triangle covers all of. How far from a tile's middle the edges have to be is 3.62 to 3.63 pixels, 3.745 to 3.77 with 2 samples and
  3.615 to 3.92 with 4. The simulator has 3 5/8, 3 3/4 and 3 7/8.
- What a cube's coordinates add up to on an edge depends on which two faces it's between when it's less than 1.
- Geometry shaders get the vertices of the last 16 indices again, looked up a primitive at a time.
- Relative registers past the shader's own read the first one, and uniform registers past the last read 0. What's written past the last
  register is lost.
- GX2's special state 1 draws at the depth that clears leave. 3 and 7 leave colors alone, and 4 and 8 change nothing.
- Its states 5 and 6 put the depth that's left after the tests in red and the stencil in green, as a whole number. 5 also turns
  multisampling off, and then all samples get the depth and stencil of the first one.
- Into formats with less than 16 bits a channel, or floats of 16, those copies come out scattered. The colors of a 2x2 leave the shader as
  floats of 18 bits, but depths and stencils are still written as if they had 32: the first pixel gets its own, the second and third get
  pieces of the second one's, and the fourth keeps its color. Formats without a stencil keep the color's bits there.
- With samples, the third pixel gets the second one's same sample if the same shape drew it, or else its first one. The console often reads
  that one from before the last few blocks were drawn, and which ones depends on its timing, so the simulator stops where that matters.
- Colors in the formats of depth buffers have a depth of 24 bits in red and a whole number in green. They're never blended.
- Clears of those take both as whole numbers. As the depth's bits are then read as a float, 0x011 is cleared to 0 but for reds of around a
  billion. 0x811 instead is cleared to all ones by all reds but 0 and the smallest float there is, and its stencil is the low half of green
  as a float of 16 bits.

### Not compared with a console yet

Guesses are marked in the code. Those in `latte.cpp` are about slices of depth buffers, how values round where the sides of polygons
drawn as lines or points are clipped, lines that end where W is 0, copies past a surface's edge, who's left out where a
round ends in branches of a loop that's in more than seven.

These stop the simulator: GX2's special states 5 and 6 where what's copied depends on the console's timing, two vertices or pixels that write different things to the same place, and functions that aren't in wut's headers, but for the ones the groups use.

The `calls` group sets another context before the default state now. That gives what the console gave before, but the console hasn't run
it like this. That showing the progress did the same back then is a guess.

The registers of tessellation, stream out and samplers were looked up in AMD's R6xx 3D register guide (x.org), and how rings, stream
out and tessellation are set in the sources of Cemu 2.6 and decaf. No code was taken from them.

## What was compared with a console

One run of `maelle-3d.nds` and fifty-eight of the GPU check below, from 2026-12-29 to 31. The second one was at native resolution only, and drew
every pixel of its scenes like the first. The third one only ran the `vertices` group, the fourth `setup`, the
fifth `blind`, the sixth `blind2`, the seventh `screens` and the eighth `app`. The three after that ran `calls`, six more
`more` to `more4`, four `gaps` to `gaps4`, six `fmts` to `fmts6`, six `fetches` to `sides` and
the last twenty-five `rest`, `flows`, `guess` and `freezes`, whose results are above.

**All that was compared is the same with the rules as they are now**, but for the numbers and pictures mentioned above. That doesn't make it exact for everything the renderer could
do: apart from `blind2` and `app`, the rules were found from these same results, and the table below says what each was checked with.

- The four scenes of `maelle-3d.nds` at native resolution: all 196,608 pixels are the same.
- The first 19 scenes of the GPU check, as the game sees them, with DS-Style anti-aliasing and Multisample: at 1x all 933,888
  pixels are the same in both, and so are all 5,603,328 at 2x to 4x. Those are the game's copies at the DS's resolution. Of the full
  pictures at 2x to 4x, the 4,128,768 pixels compared are the same; most of the DS-Style ones weren't.
- `blind`: 14 more scenes and 24 frames from Mario Kart DS, Pokémon Black 2 and Pokémon Pearl, at every scale, with the full
  pictures.

`blind` was drawn before the console ran it, with nothing in it used for the rules until then. **203 of its 141,950,976 pixels were
different, in 31 of 684 pictures.** That's what to expect from scenes that weren't compared yet. They had four causes, and with
those fixed they're all the same, which isn't a blind result any more:

- `MULADD` sent every half up when adding; it only does after losing bits, and otherwise goes to the even side.
- With perspective, when two vertices have the largest 1/W, weights count from the leftmost, not from a right triangle's corner.
- Values are divided by 1/W also when it's the same for all three vertices.
- Blending cuts by the exponents of the factors, not of their products, and rounds halves like `MULADD`. That made the difference in
  `blend-ties` (323 of 8,192 pixels) and 2 pixels of the first run, not in the 203.

`blind2` was made after those fixes, to test them on pictures they weren't found from: 14 other scenes, 30 other frames from 17
games, and separate checks full of the ties that the first one hardly had. The rules didn't change between making it and the
console's run. **All 164,364,288 pixels of its 792 pictures were the same, and so were all 991,232 of the separate checks.** With
the rules from before the fixes, 387 pixels in 65 of the pictures would have been different, and 97,445 of the separate checks.

`screens` is what the menus and screens need. **All 52,397,504 of its pixels that were compared are the same.** The rule for
filtering comes from 21 of its 26 filtering pictures; it was final before the rest was looked at, which is the other 5, the 128
pictures of shaders and the 28 of screens and menu pieces. The guess it had before gives another value in 5,117,988 pixels of
those last two. The console's file has no room for 458,496 more pixels, in two of the 1080p pictures, so those weren't compared.

- The 32 shaders that aren't the 3D renderer's, on random texels and values like the app's.
- The app's six ways to draw a screen, and 200 menu pieces blended over each other, at 1080p, 720p, 480p and the GamePad's size.
  How the system scales the pictures for the TV and GamePad wasn't compared.

`app` is a blind test too: 31 screens recorded from the app in the simulator, 16 of menus and 15 of Mario Kart DS, Pokémon
Black 2, Pokémon Pearl and two GBA games, in all four TV modes. The rules hadn't changed since `screens`. **All 60,742,272 pixels of
its 90 pictures were the same**: what the TV and GamePad get, and the screens put together for them. Rounding the filter's
sum to the nearest 1/8 instead of up would have changed 195,025 of them, and not rounding it 136,575. The 3D scenes are in it as
finished pictures, no game screen uses the Nearest filter, and the menus have the bitmap font instead of the console's.

Most rules come from the separate checks and the scenes at native resolution, so the high-res scenes test them on their own. The
`setup` group settled the last ones. It was drawn before its rules were known, and with them the 57 depths and 11 values that still
differed in the earlier runs came out right too, without having been used for them.

| Rule | How it compares |
|---|---|
| Colors for 8-bit targets, and the blend constant, are cut to 12 bits of mantissa, then rounded | All 1,048,576 values |
| Stored colors are read back for blending as floats rounded to 12 bits, and `dst - dst * alpha` comes before adding or subtracting the source, see `sum` | All 3,145,728 pixels, blended in the two ways the renderer uses and by adding, subtracting and taking the lower, and 8,192 next to where one level turns into the next |
| Samples are at (-2,-6), (6,-2), (-6,2) and (2,6) sixteenths of a pixel, or (4,4) and (-4,-4) when there are 2, and are averaged like blending | All pixels |
| Texels are the nearest float, and formats with one or two channels repeat them | All values of 8 and 16 bits |
| Texture coordinates are rounded to 1/64 of a texel. Repeating takes their fraction as a float first, see `steps` | All 1,572,864 lookups, and all the filtering |
| Linear filtering mixes texels in those 64 steps, cuts the sum to 1/64 and takes it up to 1/8, see `filter` | All 1,703,936 pixels, on 10 sizes |
| Repeating a texture whose size isn't a power of 2 takes the fraction's product exactly, and across an edge cuts both sides' sums apart | All pixels in 119 pictures, which it was found from. Maelle never does it |
| The same for 16 and 24 bits, see `filterSum` and `filter24`, and for floats and sRGB, see `filterFloat` | All pixels: 65,536 in each of 22 pictures, twice |
| sRGB's values are the standard's, to the nearest float with 8 bits | All 256 |
| Float textures are read little-endian, whoever wrote them | All checks |
| Triangles cover pixels and samples by the top-left rule, and quads split between their second and fourth corners | All pixels, and all samples of 4,096 triangles with corners on eighths of a pixel |
| Lines cover the pixels whose diamond they leave, and their edges go like a triangle's. With 4 samples the pixel's own diamond counts, not each sample's; see `setupLine` | All pixels and samples, also of 4,096 lines on quarters and eighths of a pixel, where many edges and ends are exactly on one |
| Weights of the vertices, with and without perspective | All 252,595 pixels of each |
| Values between vertices, and along lines | All, also between values of opposite signs |
| A vertex's 1/W | All 8,388,608 mantissas and 65,536 values of other sizes, from the formula in `recipW` |
| Depths of polygons are worked out from the middle of each 8x8 pixels, then taken times 2^24 - 1 and rounded, see `polygonDepth24` | All 1,310,720 pixels in five checks, and 4,720,040 in 12,288 triangles whose depths go from 0 to 1 |
| The table that 1 / area starts from, in `lineSlope`, has slopes that are up to half a step off a formula | Measured with 48 triangles for each of its 256 lines |
| Depths of samples, the same way | All 1,048,576 |
| Depth buffers read as textures give their memory as it is, stencils first | With one sample a pixel. With 4, the simulator keeps them in another order and `check.py` sorts the console's |
| A draw that reads what it draws to gets what was there before | Fits both runs, but the console's caches decide |
| `MUL`, `ADD`, `FLOOR`, `FRACT`, `MIN`, `MAX`, `MUL_IEEE` | All values |
| `MULADD` keeps 26 bits of the product, see `mulAdd` | All 195,584 values, and `blind2`'s, which are full of halves |
| `RECIP` | All 8,388,608 mantissas, from the table in `reciprocals.bin` |
| Blending in formats with 16 bits or more cuts both products to one grid, 36 bits below the larger, or 24 for small floats, see `blendSum` | All values in 22 formats, in any mode, and floats of any size |
| `EXP` and `LOG` use 32 cubic curves each, see `cubic` | All 16,777,216 values of each in the tables, and all the random and special ones |
| The alpha test, also of values too small for a normal float | All values |
| Instruction and register fields | Looked up in Cemu's source, v2.6 (MPL 2.0) |

## The GPU check

`check.cpp` settles the guesses. It draws the same things on the console and here, and compares them value by value: shader
instructions, how each format rounds, blending, the alpha test, texture lookups next to texel edges, which pixels triangles, quads and
lines cover, the weights between vertices, multisampling, depths, every mantissa of `RECIP`, `LOG`, `EXP` and a vertex's
1/W, and the 33 scenes of `scenes9.c` through the renderer at every scale and anti-aliasing mode. The last 14 scenes were made
after the simulator's rules, to test them with something they weren't found from.

```
tests/gpu3d/sim/build-check.sh <Unicorn folder>
```

`CHECK_FLAGS=-DCHECK_NATIVE` before it leaves out the high-res scenes, which take most of the time, and
`CHECK_FLAGS=-DCHECK_ONLY=vertices` runs one group. `blind` is scenes 20 to 33 and frames from games. `blind2` is scenes 34
to 47, frames from games, sums and blending that end on halves or close to them, and shapes whose corners share a W.
`screens` is filtering and the shaders of the menus and screens, and `app` is recorded screens of the app, see below. `calls`
and `more` are the GX2 functions that Maelle doesn't use, `more2` to `more4` random shapes made after the rules for the ones before them, `gaps` to `gaps4` what was missing
after those, and `fmts` to `fmts6` the other formats. The ones from `fetches` to `sides` are in
`check_stages.h`, `flows` and `rest` in `check_rest.h`, and `guess` in `check_guess.h`. `calls+fmts3` runs two groups. The records with `-info-` in their names are for looking things up and are expected to differ.
`-DCHECK_SEEDS=0x3100` in `CHECK_FLAGS` draws other pictures of the same kinds, to try the rules on what they weren't found from.
On the Mac, `blind:0` to `blind:9` as the group only run one scale and anti-aliasing mode, to run them at the same time, and
`blind2:0` to `blind2:9` do the same.

Frames from games aren't in the repository. `game.sh` records what the 3D renderer gets in a frame with `record3d=`, once for
each scale (without `highres`, and with `highres`, `highres=3` and `highres=4`), as `NN-1` to `NN-4` with NN counting from 01. Then:

```
tests/gpu3d/sim/check.py frames <folder> <recorded files>
CHECK_FRAMES=<folder> tests/gpu3d/sim/build-check.sh <Unicorn folder>
```

This runs it here, then builds `maelle-gpucheck.wuhb` with a hash of each kilobyte of the results. The app runs by itself, shows how far it
is, and ends with `DONE`. It writes `wiiu/apps/maelle/gpucheck/results.bin`, which only has the kilobytes that came out different,
so the results made by the same build are needed to read it:

```
tests/gpu3d/sim/check.py compare tests/gpu3d/build/check/simulator.bin results.bin [record]
```

The `app` group draws screens of the real app: every draw the interface made for a refresh, on the pictures it had, with the 3D
scene as one of them. `LATTE_RECORD` writes a `.bin` for each refresh and the pictures as `.img` files with their hash as the
name. Put them all in one folder, with the `.bin` files renamed `app-01.bin`, `app-02.bin` and so on, and build with
`CHECK_FLAGS=-DCHECK_ONLY=app CHECK_FRAMES=<folder>`; `app:3` only draws the fourth.

After changing the simulator, give its new results first and the ones the app was built with as `--base`.
When too many blocks differ, the console saves only some of their contents. The comparison marks those records
as incomplete and counts only available values. It skips pixel comparisons for incomplete depth and sample records
that need their tiles rearranged.

`reciprocals.bin` has one bit for each mantissa of `RECIP`: whether the console's rounds unlike the simple rule in `recip` in
`rules.h`. It was made from the console's results of the `tables` group, with `check.py reciprocals`.

If nothing gets done for a minute, `results.bin.stopped.txt` says where every thread was. After a restart the app goes on with what comes after
what stopped it, and leaves out more like that. `results.bin.tried.txt` has how far it got, until it's done.

When the GPU stops, the app resets it. In `freezes` it then goes on by itself, and elsewhere it asks to be closed with HOME and opened
again. Whether HOME works after such a stop wasn't tested.

Cemu can't replace the console for this: it doesn't round like it, doesn't copy most targets back to memory, and Cemu 2.6 hangs on the
first high-res frame, in Maelle itself too. It also sometimes loses a wake-up when a thread locks a mutex just as another
starts waiting on a condition with it.

## Files

| File | What it is |
|---|---|
| `latte.cpp`, `latte.h` | The simulator |
| `rules.h` | How each step rounds |
| `reciprocals.bin` | How the console's `RECIP` rounds, read by `latte.cpp` |
| `gx2.cpp` | The GX2 functions that don't need the simulator: registers, clears, GX2R, apertures, events |
| `gx2_calls.h`, `guest.cpp` | The jumps from the renderer's GX2 calls to the simulator, and the system functions it needs |
| `check.cpp`, `check.py`, `app/` | The GPU check, its reader and its Wii U app |
| `check_code.h`, `check_stages.h`, `check_rest.h`, `check_guess.h` | Shaders put together while the check runs, and its groups from `fetches` on |
| `scenes9.c`, `build-scenes.sh` | The ROM with its scenes |
| `shaders/` | The check's shaders, assembled with latte-assembler |
