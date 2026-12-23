#!/usr/bin/env python3
# Writes screen_packed_alpha_under_wiiu.psh and screen_tiled_alpha_under_wiiu.psh, used for frames whose engine A
# blended 3D over 2D, from screen_packed_wiiu.psh and screen_tiled_wiiu.psh: their instructions one at a time, with the
# blend plane's 2D pixel blended with the high-res 3D added, then scheduled into groups by README.md's rules and split
# into ALU clauses of at most 128 slots. screen_packed_alpha_wiiu and screen_tiled_alpha_wiiu, for frames that only
# blended 2D over 3D, do the first kind alone, cheaper.
# A pixel with bit 28 blended a 2D pixel over 3D: it shows min(63, floor((2D * EVA + high-res * EVB) / 16)) where the
# high-res pixel has alpha. A pixel with bit 24 blended 3D over a 2D pixel by the 3D's alpha: it shows
# floor((high-res * e + 2D * (64 - e)) / 64), where e is the high-res pixel's alpha plus 1, or 0 where it has none, which
# shows the 2D pixel. Both are faded like the high-res 3D. check_alpha.py checks them; assemble each .psh afterwards.
# Usage: ./gen_alpha.py
import os, re, struct, sys, textwrap
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gen_affine import D, alu, schedule, check, slots, fmt

def lit(v):
    return '%sf' % repr(float(v))

def flat(name):
    # The main ALU clause's instructions one at a time, in an order with the same meaning: in a group, every instruction
    # reads before any writes, so readers of a register go before its writer
    out = []
    for g in alu(name):
        left = list(g)
        while left:
            for i in left:
                dst = i[1] + '.' + i[2]
                if not any(dst in re.findall(r'R\d+\.[xyzw]', j[3]) for j in left if j is not i):
                    out.append('%s: %s %s.%s, %s' % (i[2], i[0], i[1], i[2], i[3])); left.remove(i); break
            else:
                raise Exception('cycle in group')
    # Literals as plain values, which schedule() numbers again
    return [re.sub(r'\((0x[0-9A-Fa-f]+), [^)]*\)\.[xyzw]', lambda m: lit(struct.unpack('>f', struct.pack('>I', int(m.group(1), 16)))[0]), l)
            for l in out]

def generate(kind):
    src = 'screen_%s_wiiu' % kind
    plane, tex = ('R15', 't2, s2') if kind == 'packed' else ('R17', 't3, s3')
    alpha = 'R5.x' if kind == 'packed' else 'R6.w'       # the high-res pixel's 6-bit alpha, rounded down
    chans = {'red': 'y', 'green': 'w', 'blue': 'z'} if kind == 'packed' else {'red': 'x', 'green': 'y', 'blue': 'z'}
    # Temporaries the screen shader doesn't use
    T, U, V, W = ('R16', 'R17', 'R18', 'R19') if kind == 'packed' else ('R18', 'R19', 'R20', 'R21')
    P = ('R20', 'R21', 'R22') if kind == 'packed' else ('R22', 'R23', 'R24')
    setup = [
        # The plane's 2D color, packed like the screen's with nothing above bit 17: bits 16-17, 8-15 and 0-7 hold the top
        # of blue, the rest of blue and the top of green, and the rest of green and red
        'y: MULADD %s.y, %s.y, 255.0f, 0.5f' % (U, plane), 'y: FLOOR %s.y, %s.y' % (U, U),
        'z: MULADD %s.z, %s.z, 255.0f, 0.5f' % (U, plane), 'z: FLOOR %s.z, %s.z' % (U, U),
        'w: MULADD %s.w, %s.w, 255.0f, 0.5f' % (U, plane), 'w: FLOOR %s.w, %s.w' % (U, U),
        'z: MUL %s.z, %s.z, 0.0625f' % (V, U), 'z: FLOOR %s.z, %s.z' % (V, V),
        'w: MULADD %s.w, %s.z, -16.0f, %s.z' % (V, V, U),
        'x: MUL %s.x, %s.w, 0.015625f' % (V, U), 'x: FLOOR %s.x, %s.x' % (V, V),
        'x: MULADD %s.x, %s.x, -64.0f, %s.w' % (P[0], V, U),          # red: the low 6 bits of the last byte
        'y: MULADD %s.y, %s.w, 4.0f, %s.x' % (P[1], V, V),            # green: 4 bits from the middle byte, 2 from the last
        'z: MULADD %s.z, %s.y, 16.0f, %s.z' % (P[2], U, V),           # blue: 2 bits from the first byte, 4 from the middle
    ]
    pick = {'red': '%s.x' % P[0], 'green': '%s.y' % P[1], 'blue': '%s.z' % P[2]}
    # Each pixel's factors: EVA for the 2D color and EVB for the high-res one, (C1.x, 1 + C1.y) with bit 28,
    # ((64 - e) / 64, e / 64) with bit 24, and (0, 1) otherwise, which leaves the high-res color as it is
    factors = [
        # bit 28 is bit 4 of the top byte, whose 32nds have a fraction of a half or more when it's set; bit 24 is bit 0,
        # whose halves do
        'x: MUL %s.x, R11.x, C1.z' % T, 'x: FRACT %s.x, %s.x' % (T, T), 'x: SETGE %s.x, %s.x, 0.5f' % (T, T),
        'y: MUL %s.y, R11.x, 0.5f' % T, 'y: FRACT %s.y, %s.y' % (T, T), 'y: SETGE %s.y, %s.y, 0.5f' % (T, T),
        'z: SETGE %s.z, %s, 0.5f' % (T, alpha), 'z: ADD %s.z, %s, %s.z' % (T, alpha, T),       # e
        'w: MULADD %s.w, %s.z, -0.015625f, 1.0f' % (T, T),                                    # (64 - e) / 64
        'x: MULADD %s.x, %s.z, 0.015625f, -1.0f' % (W, T),                                    # e / 64 - 1
        'y: MUL %s.y, %s.x, C1.x' % (W, T), 'y: MULADD %s.y, %s.y, %s.w, %s.y' % (W, T, T, W),  # EVA
        'z: MULADD %s.z, %s.x, C1.y, 1.0f' % (W, T), 'z: MULADD %s.z, %s.y, %s.x, %s.z' % (W, T, W, W),  # EVB
    ]
    chain = {}
    for color, c in chans.items():
        r = 'R%d' % (int(P[0][1:]) + 3 + list(chans).index(color))
        chain[c] = ['%s: MUL %s.%s, %s, %s.y' % (c, r, c, pick[color], W),
                    '%s: MULADD %s.%s, R6.%s, %s.z, %s.%s' % (c, r, c, c, W, r, c),
                    '%s: FLOOR %s.%s, %s.%s' % (c, r, c, r, c),
                    '%s: MIN R6.%s, %s.%s, C1.w' % (c, c, r, c)]
    out = []
    lines = flat(src)
    # The factors need the screen's top byte and the high-res alpha, so they go after both are worked out
    alphaDone = 'x: FLOOR R5.x, R5.x' if kind == 'packed' else 'w: FLOOR R6.w, R4.w'
    added = topDone = haveAlpha = False
    for l in lines:
        m = re.match(r'^([xyzw]): (\w+) (R\d+)\.([xyzw]), (.*)$', l)
        c = m.group(1)
        if m.group(2) == 'MULADD' and m.group(3) == 'R6' and m.group(5) == 'R6.%s, C0.z, C0.w' % c and c in chans.values():
            out += chain[c]                                  # blend before the fade
        if kind == 'packed' and l == 'x: MUL R8.x, R8.x, R14.z':
            # Shown: 3D or bit 28 where the high-res pixel has alpha, or bit 24
            out += ['w: MAX %s.w, R14.z, %s.x' % (V, T), 'x: MUL R8.x, R8.x, %s.w' % V, 'x: MAX R8.x, R8.x, %s.y' % T]
            continue
        out.append(l)
        if l == 'x: FLOOR R11.x, R11.x' and not topDone:
            out += setup; topDone = True
        if l == alphaDone: haveAlpha = True
        if topDone and haveAlpha and not added:
            out += factors; added = True
        if kind == 'tiled' and l == 'x: MUL R8.x, R8.x, R8.y':
            out.append('x: MAX R8.x, R8.x, %s.x' % T)
        if kind == 'tiled' and l == 'w: MUL R8.w, R8.w, R8.x':
            out.append('w: MAX R8.w, R8.w, %s.y' % T)
    assert added and sum('MIN R6' in l for l in out) == 3
    groups = schedule(out)
    check(groups)
    # ALU clauses of at most 128 slots
    clauses = [[]]
    for g in groups:
        if slots(clauses[-1] + [g]) > 128: clauses.append([])
        clauses[-1].append(g)

    text = open(D + src + '.psh').read()
    head = text.split('\n00 ALU')[0].split('\n')
    keep = [l for l in head if l.startswith('; $')]
    k = 2 if kind == 'packed' else 3
    hdr = []
    for l in keep:
        if l.startswith('; $UNIFORM_VARS[0].name'):
            hdr += ['; $SAMPLER_VARS[%d].name = "blend"' % k, '; $SAMPLER_VARS[%d].type = "sampler2D"' % k,
                    '; $SAMPLER_VARS[%d].location = %d' % (k, k)]
        hdr.append(l)
        if l.startswith('; $UNIFORM_VARS[0].block'):
            hdr += ['; $UNIFORM_VARS[1].name = "blendFactors"', '; $UNIFORM_VARS[1].type = "float4"',
                    '; $UNIFORM_VARS[1].count = 1', '; $UNIFORM_VARS[1].offset = 4', '; $UNIFORM_VARS[1].block = -1']
    desc = ('Generated by gen_alpha.py: like %s.psh, which it is used in place of for frames whose engine A blended 3D '
            'over 2D, and maybe 2D over 3D too, with the 2D pixel in the blend texture in %s, packed like the screen\'s with nothing '
            'above bit 17. A pixel with bit 28 blended a 2D pixel over 3D: where the high-res pixel has alpha it shows '
            'min(C1.w, floor(2D * EVA + high-res * EVB)), where C1.x and C1.y are EVA / 16 and EVB / 16 - 1, and C1.z is '
            '1/32 to read bit 28. A pixel with bit 24 blended 3D over a 2D pixel by the 3D\'s alpha: it shows floor((high-res '
            '* e + 2D * (64 - e)) / 64), where e is the high-res pixel\'s alpha plus 1, or 0 where it has none, which shows '
            'the 2D pixel. Both are then faded as the high-res 3D is. The rest is as in %s.psh; see its comments.'
            % (src, plane, src))
    lines = hdr + [''] + ['; ' + l for l in textwrap.wrap(desc, 118)]
    tail_src = text.split('\n00 ALU', 1)[1]
    alu0 = '00 ALU' + tail_src.split('\n01 TEX')[0]
    texs = re.search(r'01 TEX: ADDR\(\d+\) CNT\((\d+)\) VALID_PIX\n((?:\s+\d+\s+SAMPLE.*\n)+)', tail_src)
    samples = texs.group(2).rstrip('\n').split('\n')
    samples.append('    %d  SAMPLE %s, R0.xy00, %s' % (len(samples) + 1, plane, tex))
    total = sum(slots(c) for c in clauses)
    texAddr = -(-(34 + total) // 16) * 16
    lines += [alu0, '01 TEX: ADDR(%d) CNT(%d) VALID_PIX' % (texAddr, len(samples))] + samples
    addr, num = 34, len(samples) + 1
    for n, c in enumerate(clauses):
        lines += ['%02d ALU: ADDR(%d) CNT(%d)' % (2 + n, addr, slots(c))] + fmt(c, num)
        addr += slots(c); num += len(c)
    lines += ['%02d EXP_DONE: PIX0, R10' % (2 + len(clauses)), 'END_OF_PROGRAM', '']
    name = 'screen_%s_alpha_under_wiiu' % kind
    open(D + name + '.psh', 'w').write('\n'.join(lines))
    print(name, len(groups), 'groups in', len(clauses), 'clauses')

if __name__ == '__main__':
    for kind in ('packed', 'tiled'):
        generate(kind)
