#!/usr/bin/env python3
"""Reads the results of check.cpp.
check.py expect <simulator's results> <expected.bin>   the hashes that go into the console's app
check.py compare <simulator's> <console's> [record]    what differs, with examples; a record's name shows more of them
        --base <results>: the simulator's results the app was built with, when these are from a later simulator
check.py reciprocals <out> <simulator's> <console's>
        makes reciprocals.bin from the tables check
check.py frames <folder> <frames from the harness's record3d, named NN-scale.*>
        packs them for the check, which draws them after its scenes; they hold a game's data, so they aren't in the repository
check.py picture <results> <record> <out.ppm> [simulator's results, when the first are the console's]
Copyright 2026 michyprima"""
import os, struct, sys, zlib
from collections import Counter

BLOCK = 1024

def read(path, base=None, skipped=None):
    """Unchanged blocks come from base. Blocks marked different but omitted are placeholders listed in skipped."""
    data, at, records = open(path, 'rb').read(), 0, {}
    while at + 40 <= len(data):
        name = data[at:at + 32].split(b'\0')[0].decode()
        size, count = struct.unpack('>II', data[at + 32:at + 40])
        at += 40
        full = -(-size // BLOCK)
        if base is not None and name in base and len(base[name]) == size: out = bytearray(base[name])
        elif count == full: out = bytearray(size)
        else: raise SystemExit(f'{name} has {count} of {full} blocks, and the simulator\'s results don\'t have it like that')
        unknown = set()
        for i in range(count):
            if at + 4 > len(data):
                print(f'{path} ends inside {name}')
                return records
            index = struct.unpack('>I', data[at:at + 4])[0]
            if index >> 31: # It differs, but its contents weren't kept
                if skipped is None: raise SystemExit(f'{name} has missing data in {path}')
                unknown.add(index & 0x7FFFFFFF)
                at += 4
                continue
            if at + 4 + BLOCK > len(data):
                print(f'{path} ends inside {name}')
                return records
            part = data[at + 4:at + 4 + min(BLOCK, size - index * BLOCK)]
            out[index * BLOCK:index * BLOCK + len(part)] = part
            at += 4 + BLOCK
        records[name] = bytes(out)
        if skipped is not None: skipped[name] = unknown
    return records

def fnv(data):
    h = 0x811C9DC5
    for b in data: h = ((h ^ b) * 0x01000193) & 0xFFFFFFFF
    return h

# Records with the depths of each sample
SAMPLES = ('vertex-samples', 'setup-samples', 'setup-line-samples', 'setup-line-samples-wide')

# How the texels of targets are stored, for the format checks
TEXELS = {}
for _f in ('r8', 'r8s', 'r8ui', 'r8i'): TEXELS[_f] = 'B', 1
for _f in ('rg8', 'rg8s', 'rg8ui', 'rg8i'): TEXELS[_f] = '2B', 2
for _f in ('srgb8', 'rgba8s', 'rgba8ui', 'rgba8i'): TEXELS[_f] = '4B', 4
for _f in ('r5g6b5', 'rgb5a1', 'rgba4', 'a1bgr5', 'r16', 'r16s', 'r16f', 'r16ui', 'r16i'): TEXELS[_f] = '<H', 2
for _f in ('rg16', 'rg16s', 'rg16f', 'rg16ui', 'rg16i'): TEXELS[_f] = '<2H', 4
for _f in ('rgba16', 'rgba16s', 'rgba16f', 'rgba16ui', 'rgba16i'): TEXELS[_f] = '<4H', 8
for _f in ('rgb10a2', 'a2bgr10', 'rgb10a2s', 'r11g11b10f', 'rgb10a2ui', 'a2bgr10ui', 'rgb10a2i', 'r32ui', 'r32i'): TEXELS[_f] = '<I', 4
for _f in ('rg32ui', 'rg32i'): TEXELS[_f] = '<2I', 8
for _f in ('rgba32ui', 'rgba32i'): TEXELS[_f] = '<4I', 16
TEXELS.update(r32f=('<f', 4), rg32f=('<2f', 8), rgba32f=('<4f', 16))

def layout(name, size):
    """How a record's pixels are stored: struct format, bytes a pixel, width"""
    if name.startswith(('scene-', 'frame-')):
        scale = int(name[6])
        return ('4B', 4, 256 * scale) if name.endswith(('-full', '-gpu', '-rows')) else ('4B', 4, 256)
    if name.startswith('math') or name.startswith('shapes'): return '<4f', 16, 256 if name.startswith('math') else 512
    if '-info-' in name or name.endswith(('-at', '-sizes', '-samplers')) or name == 'fetch-shaders': return '>I', 4, 1
    if name.startswith(('fetch-', 'fetch1-')): return '>I', 4, 256 # 4 values for each of 64x64 vertices
    if name.startswith('tess-fetch-'): return '>I', 4, 1
    if name.startswith('tess-'): return '<4f', 16, 128 if size in (128 * 128 * 16, 128 * 16 * 16) else 64
    if name.startswith('split-'): return '<I', 4, 8
    if name.startswith('stream-') and not name.endswith(('-picture', '-drawn')) or name.endswith('-stream'): return '<f', 4, 8
    if name.startswith('levels-drawn'): return '4B', 4, round((size / 4) ** 0.5)
    if name.startswith(('repeats-', 'layers-', 'compute-', 'levels-', 'stream-', 'geometry-')): return '<4f', 16, round((size / 16) ** 0.5)
    if name.startswith('depths-') and not name[7].isdigit(): return ('<I' if name.endswith('-s') else '<f'), 4, 512
    if name.startswith('depths'): return '<4f', 16, 512
    if name.startswith('filter-'): return '<4f', 16, 256
    if name.startswith('quads-'): return '4B', 4, int(name.split('-')[1])
    if name.startswith('app-'): # The TV's or GamePad's picture, or what the screens were put together in
        sizes = [(1920, 1080), (1280, 720), (854, 480), (640, 480), (240, 160)] + [(256 * n, 192 * n) for n in range(1, 5)]
        return '4B', 4, next(w for w, h in sizes if w * h * 4 == size)
    if name.startswith('calls-draw-') and name.endswith('-samples'): return '4B', 4, 512
    if name.startswith('calls-draw-'): return '<4f', 16, 512
    if name.startswith(('calls-aperture-r8', 'calls-written-r8')): return 'B', 1, int((name.split('-') + ['100'])[3])
    if name.startswith(('calls-aperture-', 'calls-written-', 'calls-clear-buffers')): return '4B', 4, 64 if 'clear' in name else 100 * (4 if '32f' in name else 1)
    if name.startswith('calls-'): return '>I', 4, 1
    if name.startswith('more-draw-'): return '<4f', 16, 512
    if name.startswith('more-byte-'): return '4B', 4, 512
    if name.startswith('more-copy32'): return '<4f', 16, 256
    if name.startswith('more-copy'): return '4B', 4, 256
    if name.startswith(('more-offset', 'more-depth')): return '>I', 4, 512
    if name.startswith('more-'): return '>I', 4, 1
    if name.startswith(('gap2-', 'gap3-', 'gap4-')): name = 'gaps-' + name[5:]
    if name.startswith(('fmt2-', 'fmt3-', 'fmt4-', 'fmt5-', 'fmt6-')): name = 'fmts-' + name[5:]
    if name.startswith('fmts-'):
        parts = name.split('-')
        kind, texel = parts[1].rstrip('0123456789'), TEXELS.get(parts[2] if len(parts) > 2 else '')
        if kind in ('sizes', 'tiled', 'aux', 'info'): return '>I', 4, 1
        if kind == 'orders': return ('<4I' if parts[2].endswith(('ui', 'i')) else '<4f'), 16, 64
        if kind in ('texel', 'filter', 'border', 'compare'):
            width = 512 if parts[2].startswith('bc') and kind == 'texel' else 256 if kind in ('texel', 'filter') else 128
            if parts[2].endswith(('ui', 'i')) and parts[2] != 'i': return '<4I', 16, width
            n = 4 if kind != 'texel' or not parts[2].startswith(('bc4', 'bc5')) else 1 if parts[2].startswith('bc4') else 2
            return '<%df' % n, n * 4, width
        return texel[0], texel[1], 32 if kind == 'clear' else 256
    if name.startswith('gaps-byte-'): return '4B', 4, 512
    if name.startswith('gaps-depth'): return '>I', 4, 512
    if name.startswith('gaps-filter-') or name == 'gaps-draw-srgb': return '<4f', 16, 256
    if name.startswith('gaps-draw-'): return '<4f', 16, 512
    if name.startswith('gaps-'): return '>I', 4, 1
    if name.startswith('texel-'): return '<4f', 16, 256
    if name.startswith('table-log'): return '<f', 4, 1024
    if name in SAMPLES: return '<I', 4, 2048
    if name.startswith('setup-area'): return '>I', 4, 512
    if name.startswith('setup-'): return '<4f', 16, 512
    if name.startswith(('table-', 'vertex-w-')): return 'b', 1, 256 if name == 'vertex-w-sizes' else 1024
    if name == 'format-rg16': return '<2H', 4, 512
    if name == 'format-r16': return '<H', 2, 512
    if name == 'format-rg32f': return '<2f', 8, 512
    if name == 'clears': return '4B', 4, 64
    return '4B', 4, 256 if name.startswith(('lookup', 'alphatest')) else 512

# The order of 8x8 pixels in memory, which interleaves the bits of x and y
ORDER = [(sum((i >> k * 2 & 1) << k for k in range(3)), sum((i >> k * 2 + 1 & 1) << k for k in range(3))) for i in range(64)]

def depths(data, width=512):
    """Depths a console read as a texture, laid out like the simulator's. In memory each 8x8 pixels are 64 bytes of stencil and
    then 3 bytes of depth a pixel, in the order that interleaves the bits of x and y; the texture reads that as whole pixels"""
    pixels = struct.unpack('<%df' % (len(data) // 4), data)
    if not any(pixels[1::4]): return data # The simulator's own
    out = [0.0] * len(pixels)
    for top in range(0, len(pixels) // 4 // width, 8):
        for left in range(0, width, 8):
            at = [((top + y) * width + left + x) * 4 for x, y in ORDER]
            tile = b''.join((round(pixels[i] * 0xFFFFFF) | round(pixels[i + 1] * 0xFF) << 24).to_bytes(4, 'little') for i in at)
            for n, i in enumerate(at): out[i] = int.from_bytes(tile[64 + n * 3:67 + n * 3], 'little') / 0xFFFFFF
    return struct.pack('<%df' % len(out), *out)

def samples(data):
    """The depths of a 512x512 target's samples, 4 a pixel, from its memory read as a texture of 1024x1024 with one sample.
    The console keeps 256 bytes of stencil and then 768 of depth for each 8x8 pixels, a pixel's samples together. Where each 256
    go was found by matching a run's results with the simulator's: each bit of the place in tiles flips some of the address"""
    words = struct.unpack('>%dI' % (len(data) // 4), data)
    def part(row, column): # 256 bytes in memory, which the texture reads as 8x8 pixels
        return b''.join(words[(row * 8 + y) * 1024 + column * 8 + x].to_bytes(4, 'little') for x, y in ORDER)
    number = lambda b, i: int.from_bytes(b[i * 3:i * 3 + 3], 'little')
    out = [0] * len(words)
    if len(set(part(0, 0))) > 1: # The simulator's own: pixels in rows, each 64 with their stencil first
        for row in range(128):
            for column in range(128):
                b = part(row, column)[64:]
                for i, (x, y) in enumerate(ORDER): out[(row * 8 + y) * 1024 + column * 8 + x] = number(b, i)
    else:
        down = ((1, 0), (5, 3), (9, 1), (16, 0), (32, 0), (64, 0))
        across = ((0, 1), (0, 2), (0, 16), (0, 32), (0, 64), (2, 2))
        for tile in range(64 * 64):
            row = column = 0
            for k in range(6):
                for place, flips in ((tile >> 6, down), (tile & 63, across)):
                    if place >> k & 1: row ^= flips[k][0]; column ^= flips[k][1]
            b = b''.join(part(row, column ^ n) for n in (4, 8, 12))
            for i, (x, y) in enumerate(ORDER):
                at = (((tile >> 6) * 8 + y) * 512 + (tile & 63) * 8 + x) * 4
                for s in range(4): out[at + s] = number(b, i * 4 + s)
    return struct.pack('<%dI' % len(out), *out)

def compare(sim, con, only, base=None):
    skipped = {}
    a = read(sim); b = read(con, read(base) if base else a, skipped)
    if 'end' not in b: print('The run did not get to the end')
    missing = [n for n in a if n not in b]
    if missing: print('Not run:', ' '.join(missing))
    for name in a:
        if name not in b or (only and name != only): continue
        x, y = a[name], b[name]
        unknown = skipped[name]
        if not unknown and x == y:
            if name != 'end': print(f'{name}: the same')
            continue
        if len(x) != len(y): print(f'{name}: {len(x)} bytes and {len(y)}'); continue
        if unknown:
            print(f'{name}: incomplete, unsaved blocks differing from the original simulator: {len(unknown)}')
            # Reordering tiles moves the missing bytes to other blocks. Don't compare reconstructed pixels in that case.
            if name in SAMPLES or (name.startswith('depths-') and name[7].isdigit()): continue
        if name.startswith('depths-') and name[7].isdigit(): x, y = depths(x), depths(y)
        if name in SAMPLES: x, y = samples(x), samples(y)
        if not unknown and x == y: print(f'{name}: the same'); continue
        fmt, size, width = layout(name, len(x))
        n, bad, steps, examples = len(x) // size, 0, Counter(), []
        for i in range(n):
            if i * size // BLOCK in unknown: continue
            p, q = x[i * size:i * size + size], y[i * size:i * size + size]
            if p == q: continue
            v, w = struct.unpack(fmt, p), struct.unpack(fmt, q)
            # Floats by how many of the smallest steps apart, everything else by the difference
            ints = [struct.unpack('<%di' % (size // 4), z) for z in (p, q)] if 'f' in fmt else (v, w)
            apart = tuple(s - r for r, s in zip(*ints))
            if 'f' in fmt and all(r == s or (r != r and s != s) for r, s in zip(v, w)): continue
            bad += 1
            steps[apart if max(map(abs, apart)) < 100 else 'far'] += 1
            if len(examples) < (60 if only else 3): examples.append(f'  {i % width},{i // width}: {v} -> {w}')
        checked = n - sum(min(BLOCK, len(x) - i * BLOCK) // size for i in unknown)
        details = ', '.join(f'{k} {c}x' for k, c in steps.most_common(12 if only else 4))
        print(f'{name}: {bad} of {checked} differ' + (' among available values' if unknown else '') + ('; ' + details if details else ''))
        if examples: print('\n'.join(examples))

def frames(folder, files):
    """Each frame's polygons and registers for every scale, and its textures and palettes, which are the same for them all"""
    os.makedirs(folder, exist_ok=True)
    memories = {}
    for path in files:
        number, scale = os.path.basename(path).split('.')[0].split('-')
        data = open(path, 'rb').read()
        polygons, vertices = struct.unpack('>II', data[8:16])
        split = 16 + polygons * 24 + vertices * 24 + (5 + 8 + 32) * 4
        if memories.setdefault(number, data[split:]) != data[split:]: raise SystemExit(f'{path} has other textures')
        open(f'{folder}/{number}-{scale}.bin', 'wb').write(data[:split])
    for number, data in memories.items(): open(f'{folder}/{number}.mem', 'wb').write(data)
    print(f'{len(memories)} frames')

def picture(path, name, out, base=None):
    skipped = {}
    data = read(path, read(base) if base else None, skipped)[name]
    if skipped[name]: raise SystemExit(f'{name} has missing data in {path}')
    fmt, size, width = layout(name, len(data))
    pixels, n = bytearray(), len(data) // size
    for i in range(n):
        v = struct.unpack(fmt, data[i * size:i * size + size])
        if name.startswith('scene-') and not name.endswith(('-full', '-gpu')):
            # Pixels as the emulator hands them over, blue first
            w = int.from_bytes(bytes(v), 'big')
            pixels += bytes(w >> s & 255 for s in (0, 8, 16))
        elif name.startswith(('shapes', 'calls-draw-', 'more-draw-')):
            k = int(v[0] * 64) if v[0] == v[0] else 0
            pixels += bytes((k * 7 & 255, k * 13 & 255, int(v[2] * 255) & 255)) if any(v) else b'\0\0\0'
        elif 'B' in fmt: pixels += bytes(v[:3])
        else: pixels += bytes([int(max(0, min(1, v[0] / (65535 if 'H' in fmt else 1))) * 255) if v[0] == v[0] else 0] * 3)
    open(out, 'wb').write(b'P6 %d %d 255\n' % (width, n // width) + pixels)

def reciprocals(out, simulators, consoles):
    """For each mantissa, whether the console's RECIP is unlike rounding up from 0.7 of a step"""
    skipped = {}
    records = read(consoles, read(simulators), skipped)
    steps = []
    for part in range(8):
        name = 'table-recip-' + str(part)
        if skipped[name]: raise SystemExit(f'{name} has missing data in {consoles}')
        data = records[name]
        steps += struct.unpack('%db' % len(data), data)[::len(data) >> 20]
    bits = bytearray(1 << 20)
    for n, step in enumerate(steps):
        # The results are steps of 2^-24 from the rounded reciprocal
        m = (1 << 23) + n
        cut, left = divmod(1 << 47, m)
        up = (left * 2 > m) + step
        if up not in (0, 1): raise SystemExit(f'mantissa {n:06X} is {up} steps from the exact one cut')
        if up != (left * 100 >= 70 * m): bits[n >> 3] |= 128 >> (n & 7)
    open(out, 'wb').write(zlib.compress(bytes(bits), 9))

if __name__ == '__main__':
    mode, args = (sys.argv[1] if len(sys.argv) > 1 else ''), sys.argv[2:]
    if mode == 'expect':
        records = read(args[0])
        with open(args[1], 'wb') as f:
            f.write(struct.pack('>I', len(records)))
            for name, data in records.items():
                parts = [data[i:i + BLOCK] for i in range(0, len(data), BLOCK)]
                f.write(name.encode().ljust(32, b'\0') + struct.pack('>I', len(parts)))
                f.write(b''.join(struct.pack('>I', fnv(p)) for p in parts))
    elif mode == 'compare':
        base = args.pop(args.index('--base') + 1) if '--base' in args else None
        if base: args.remove('--base')
        compare(args[0], args[1], args[2] if len(args) > 2 else None, base)
    elif mode == 'frames': frames(args[0], args[1:])
    elif mode == 'picture': picture(*args)
    elif mode == 'reciprocals': reciprocals(*args)
    else: raise SystemExit(__doc__)
