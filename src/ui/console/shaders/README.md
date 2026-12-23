# Shaders

The `.psh` and `.vsh` files are Latte (R700) assembly, built into `.gsh` files by `latte-assembler`, which only runs
on x86-64 Linux, for example in devkitPro's Docker image:

    docker run --rm --platform linux/amd64 -v "$PWD":/s -w /s devkitpro/devkitppc \
        ./latte-assembler compile gpu3d_aa.gsh --vsh gpu3d.vsh --psh gpu3d_aa.psh

Rebuild the `.gsh` after changing its `.psh`, since the build embeds the `.gsh` as it is. The assembler checks each
clause's `CNT`, the number of 64-bit slots including literals, and says what it expected.

Use `gpu3d_mark.vsh` with `gpu3d_mark.psh` for the crack marker. Its fetch shader only supplies the position.
Use `gpu3d_band.vsh` for the pixel shaders with `_band_` in their name, including the depth and lite variants.
The depth shaders keep just the 16-bit depth in the second target. The fill shader reads solid coverage
from color alpha. The lite shaders write only color for translucent passes that leave depth unchanged.

The MSAA attribute shaders (`gpu3d_ms_attr` and `gpu3d_ms_band_attr`) handle passes made entirely of
solid modulated triangles. They sample texture alpha for the alpha test and write full-precision ID, flags
and depth to the second target. The three edge distances are zero for these triangles, so the usual
coverage calculation adds a constant `(1 - 0.5) * 0.984375 = 0.4921875` to the rounded ID and flags.

When edge marking is enabled and a translucent polygon can write depth or opaque texels, the polygon shaders add
256 to the ID and flags for pixels more than one pixel inside the polygon. Only opaque fragments update that channel.
The stencil narrows down the candidates, then `gpu3d_edge.psh` rejects interior pixels and ignores bit 8 when
comparing neighboring IDs. Run `python3 check_edges.py` with NumPy to test the shader arithmetic and packing.

## Packing ALU instructions

The GPU runs an ALU group of up to five instructions, x, y, z and w plus the transcendental slot t, in the time of one,
so the GPU 3D shaders pack independent instructions together. The assembler doesn't check any of the GPU's rules for
groups, and breaking one gives wrong results without an error, so a group follows these:

- A vector instruction goes in the slot of its destination channel, so two can't write the same channel.
- Every instruction in a group reads its sources before any of them writes, so a result can only be read from the
  next group on, and an instruction can write a register that another one in the group still reads.
- Registers are read over three cycles, source 1 of every instruction in the first, source 2 in the second, source 3
  in the third, and each cycle reads one register per channel. So two instructions can't take the same source position
  from the same channel of different registers, like `R4.y` and `R5.y` both as source 1. A source 2 that's the same
  register and channel as its source 1 shares that read.
- Constants (`C0` and up) take at most two reads per group, each covering the x and y or z and w channels of one
  constant.
- The assembler stores a literal word for every literal operand in the order the operands come, slot x first, and
  ignores the channel each one names, while the GPU reads the word at that channel. So each literal operand gets a
  channel of its own, `.x` to `.w` in the order they come, even when two operands have the same value, which limits a
  group to four. Out of order, an operand silently reads another one's value: the packed-to-RGBA8 capture merge failed
  on the console that way. Literals equal to 0, 0.5 and 1 become inline constants and don't count, while other plain
  values like `0.25f` take the next free channel.
- Transcendental instructions (`RECIP_IEEE`, `LOG_IEEE`, `EXP_IEEE`) and kills get a group of their own.

These are the rules Mesa's r600 driver follows with every bank swizzle left as the assembler sets it. Packed shaders
gave the same frames as their unpacked versions on the console in Spirit Tracks, Pokemon Black and Pokemon Black 2,
which `./build-wiiu-debug.sh gpucrc` checks.

## Blended screens

Frames whose engine A blended 2D over 3D (bit 28) use `screen_packed_alpha` or `screen_tiled_alpha` instead of the
plain screen shaders, blending the 2D pixel in the blend plane over the high-res 3D. Frames that also blended 3D over 2D
by its alpha (bit 24) use `screen_packed_alpha_under` or `screen_tiled_alpha_under`, which blend the high-res 3D over the
2D pixel by each high-res pixel's own alpha too; they cost the GPU about 14% more, so they're only used for those frames.
`gen_alpha.py` writes the `_under` ones from the plain screen shaders, scheduling them by the rules above, and
`check_alpha.py` simulates all four against the CPU's colors.

## Capture screens

A screen whose engine A shows a display capture through an affine background, like Pokemon Black 2's door transitions,
is drawn with a `screen_affine` shader, one for each format of the high-res 3D frame and the capture, with and without
2D blended over the 3D. When both inputs are tiled RGBA8 and the screen uses alpha blending,
`screen_affine_tiled_alpha_wiiu` blends the two high-res colors directly in 6-bit channels. It decodes just one packed
word per pixel, either the blend plane or the native fallback. The other variants prepare the inputs in one ALU clause
and reuse the screen shader's arithmetic.

Frames that also blend translucent 3D over the capture, like Black 2's medals over the room behind them, use the
`_alpha_under` ones, which put the capture's high-res color below the 3D. No passes do that, so `check_affine.py` and the
console shader test check them against the CPU's colors, and if one fails to load the capture is shown at the DS's resolution.

`gen_affine.py` generates these shaders. `check_affine.py` and the console shader test compare them with the separate
merge, blend plane and mark passes followed by the screen shader. Those passes remain available if a shader fails to load.

They're drawn as one quad for each run of scanlines whose affine parameters follow from the line before, which is
usually the whole screen: 192 one-scanline quads took the GPU 0.6 ms longer than one quad for the same pixels at 4x.
