#!/usr/bin/env python3
# Turns the capture.bin that a `./build-wiiu-debug.sh capture` build of Maelle writes to its folder on the SD card into
# images, one set per captured frame, to see at which step of the pipeline a frame first goes wrong:
#   NN_layer.ppm   the 3D layer as the 2D engine read it, at the DS's resolution, with transparent pixels as a checkerboard
#   NN_screens.ppm both screens as the 2D engine finished them, top over bottom
#   NN_mark.ppm    the same, with the pixels the 2D engine took from the 3D layer in magenta
#   NN_ui.ppm      the screens as the UI got them
#   NN_hires.ppm   with high-res 3D, the high-res 3D frame the UI drew over them
# It also lists each frame with the 3D frames its rows came from. Frames the emulator didn't draw, since the UI was
# behind, have no screens
# The file has a header of 6 big-endian words (magic, frame count, first frame, frame size, 3D frame count and size),
# then the frames and the 3D frames, as src/core/frame_capture.h lays them out
# Usage: capture.py <capture.bin> <folder for images> [frame numbers to write]
import struct, sys, os

def rgb6(v):
    return bytes(((v >> s & 0x3F) * 255 // 63) for s in (0, 6, 12))

def write_ppm(path, w, h, pix):
    with open(path, 'wb') as f:
        f.write(b'P6 %d %d 255\n' % (w, h))
        f.write(pix)

def main():
    path, out = sys.argv[1], sys.argv[2]
    pick = set(int(a) for a in sys.argv[3:])
    os.makedirs(out, exist_ok=True)
    data = open(path, 'rb').read()
    magic, frames, first, fsize, renders, rsize = struct.unpack('>6I', data[:24])
    assert magic == 0x4E434150, hex(magic)
    words = {'layer': 256 * 192, 'rowRender': 192, 'rowVCount': 192, 'screens': 256 * 192 * 2, 'ui': 256 * 192 * 2,
             'hiRes3D': 512 * 384, 'hiResScreens': 1, 'hiResShift': 1}
    expect = 4 * (2 + sum(words.values()))
    print(f'frames {frames} first {first} frame size {fsize} (layout expects {expect}), renders {renders}')
    assert fsize == expect, 'frame layout differs from this reader'
    rbase = 24 + frames * fsize
    rend = {}
    for i in range(renders):
        rid, emu, vc, d3, cio, polys, st, et = struct.unpack('>6I2Q', data[rbase + i * rsize: rbase + i * rsize + 40])
        rend[rid] = (emu, vc, d3, polys, (et - st) if et >= st else -1)
    for n in range(frames):
        if pick and n not in pick:
            continue
        base = 24 + n * fsize
        emu, ui_frame = struct.unpack('>2I', data[base:base + 8])
        o = base + 8
        f = {}
        for k, cnt in words.items():
            f[k] = struct.unpack('>%dI' % cnt, data[o:o + 4 * cnt])
            o += 4 * cnt
        rows = sorted(set(f['rowRender']))
        info = ', '.join(f'3D frame {r}: emu {rend[r][0]} vcount {rend[r][1]} disp3dcnt {rend[r][2]:04X} polys {rend[r][3]}'
                         for r in rows if r in rend)
        print(f'{n:02d}: emu {emu} ui {ui_frame} hiResScreens {f["hiResScreens"][0]} shift {f["hiResShift"][0]} | {info}')
        lay = bytearray()
        for i, v in enumerate(f['layer']):
            if (v >> 18) & 0x3F:
                lay += rgb6(v)
            else:
                x, y = i % 256, i // 256
                lay += b'\x60\x60\x60' if ((x >> 3) + (y >> 3)) & 1 else b'\x30\x30\x30'
        write_ppm(f'{out}/{n:02d}_layer.ppm', 256, 192, bytes(lay))
        scr = bytearray(); mark = bytearray()
        for v in f['screens']:
            c = rgb6(v)
            scr += c
            mark += b'\xff\x00\xff' if v & (1 << 26) else c
        write_ppm(f'{out}/{n:02d}_screens.ppm', 256, 384, bytes(scr))
        write_ppm(f'{out}/{n:02d}_mark.ppm', 256, 384, bytes(mark))
        ui = bytearray()
        for v in f['ui']:
            ui += bytes((v & 0xFF, v >> 8 & 0xFF, v >> 16 & 0xFF))  # words of 0xAABBGGRR
        write_ppm(f'{out}/{n:02d}_ui.ppm', 256, 384, bytes(ui))
        if f['hiResScreens'][0]:
            hr = bytearray()
            for i, v in enumerate(f['hiRes3D']):
                if (v >> 18) & 0x3F:
                    hr += rgb6(v)
                else:
                    x, y = i % 512, i // 512
                    hr += b'\x60\x60\x60' if ((x >> 4) + (y >> 4)) & 1 else b'\x30\x30\x30'
            write_ppm(f'{out}/{n:02d}_hires.ppm', 512, 384, bytes(hr))

main()
