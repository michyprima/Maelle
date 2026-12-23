#!/usr/bin/env python3
# Checks each screen_affine shader against the passes it replaces, both simulated as Latte runs them: the merge, blend
# plane and mark passes each writing an RGBA8 texture, rounded to bytes, then the screen shader reading them, against
# the screen_affine shader reading the same random screen, high-res 3D, capture and blend plane, with some fades and
# blend factors; every word should be the same. The _under ones, which have no passes to compare with, are checked
# against the CPU's integer colors instead, as Gpu::getFrame works them out. Needs numpy. Usage: ./check_affine.py [seed]
import os, re, struct, sys, numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gen_affine import alu, check, slots, D
f = np.float32
N = 1 << 20
rng = np.random.default_rng(int(sys.argv[1]) if __name__ == '__main__' and len(sys.argv) > 1 else 5)

def val(st, o):
    o = o.strip(); n = o.startswith('-'); o = o.lstrip('-')
    m = re.match(r'^\((0x[0-9A-Fa-f]+)', o)
    if m: v = f(struct.unpack('>f', struct.pack('>I', int(m.group(1), 16)))[0])
    elif o[0] in 'RC': v = st[o]
    else: v = f(float(o.rstrip('f')))
    return -v if n else v

OPS = {'MULADD': lambda a: f(1) * (a[0] * a[1]) + a[2], 'MUL': lambda a: a[0] * a[1], 'ADD': lambda a: a[0] + a[1],
       'FLOOR': lambda a: np.floor(a[0]), 'FRACT': lambda a: a[0] - np.floor(a[0]),
       'SETGE': lambda a: (a[0] >= a[1]).astype(f), 'SETGT': lambda a: (a[0] > a[1]).astype(f),
       'CNDGT': lambda a: np.where(a[0] > 0, a[1], a[2]).astype(f), 'MOV': lambda a: a[0],
       'MIN': lambda a: np.minimum(a[0], a[1]), 'MAX': lambda a: np.maximum(a[0], a[1])}

def run(groups, st):
    for g in groups:
        w = []
        for op, d, c, o in g:
            a = [val(st, x) for x in re.split(r',\s*(?![^()]*\))', o)]
            w.append((d + '.' + c, np.broadcast_to(np.asarray(OPS[op](a), f), (N,))))
        st.update(w)
    return st

def word(st, reg):
    ch = [np.clip(np.floor(st[reg + '.' + c].astype(np.float64) * 255 + 0.5), 0, 255).astype(np.uint32) for c in 'xyzw']
    return (ch[0] << 24) | (ch[1] << 16) | (ch[2] << 8) | ch[3]

def tex(st, reg, v):
    for c, s in zip('xyzw', (24, 16, 8, 0)): st[reg + '.' + c] = ((v >> s) & 255).astype(f) / f(255)

def consts(st, shift, sel, fade, blend):
    # C0: hi-res offset, bit select, fade multiply and add (setFade); C1: blend factors (setBlend)
    factor = fade & 0x1F
    mul = (16 - factor) / 16.0; add = 0 if not fade else (63 * factor / 16.0) if fade & 0x4000 else 15 / 16.0
    for c, v in zip('xyzw', (shift, sel, mul, add)): st['C0.' + c] = f(v)
    for c, v in zip('xyzw', ((blend & 0xFF) / 16.0, (blend >> 8) / 16.0 - 1, 1.0 / 32, 63)): st['C1.' + c] = f(v)

def rnd(): return rng.integers(0, 1 << 32, N, dtype=np.uint64).astype(np.uint32)

def program(name):
    t = open(D + name + '.psh').read()
    clauses = re.findall(r'\n\d\d ALU: ADDR\(\d+\) CNT\(\d+\)\n', t)
    return [alu(name, i) for i in range(2, len(clauses) + 1)]  # parts[1] is clause 00, the coordinates

if __name__ == '__main__':
    total = 0
    for live in ('packed', 'tiled'):
        for alpha in (False, True):
            for capture in ('packed', 'tiled'):
                same = (live == 'tiled') == (capture == 'tiled')
                name = 'screen_affine_%s%s%s_wiiu' % (live, '_alpha' if alpha else '', '' if same else ('_rgba8' if capture == 'tiled' else '_packed'))
                base = 'screen_%s%s_wiiu' % (live, '_alpha' if alpha else '')
                blendReg = ('R15' if live == 'packed' else 'R17') if alpha else None
                fused = program(name)
                bodies = program(base)
                merge = alu('screen_merge_wiiu' if same else 'screen_merge_t2p_wiiu' if capture == 'tiled' else 'screen_merge_p2t_wiiu')
                mergeOut = 'R6' if same else 'R12' if capture == 'tiled' else 'R10'
                for fade, blend in ((0, 0x0808), (0x4005, 0x0410), (0x800D, 0x100C), (0, 0x0010)):
                    n, h, c = rnd(), rnd(), rnd()
                    b = rnd() & np.uint32(0x3FFFF)
                    # Reference: each pass into a byte texture
                    st = {}; tex(st, 'R2', n); tex(st, 'R3', h); tex(st, 'R4', c)
                    merged = word(run(merge, st), mergeOut)
                    st = {}; tex(st, 'R2', n); run(alu('screen_mark_wiiu'), st); marked = word(st, 'R5')
                    plane = b
                    if alpha and capture == 'tiled':
                        st = {}; tex(st, 'R2', n); tex(st, 'R3', b); tex(st, 'R4', c)
                        plane = word(run(alu('screen_top_wiiu'), st), 'R12')
                    st = {}; consts(st, 0, 1.0 / 8, fade, blend)
                    tex(st, 'R2', marked); tex(st, 'R3', merged)
                    if live == 'tiled': tex(st, 'R15', marked)
                    if alpha: tex(st, blendReg, plane)
                    for ch in 'xyzw': st['R1.' + ch] = f(1)
                    for body in bodies: run(body, st)
                    want = word(st, 'R10')
                    # Fused
                    st = {}; consts(st, 0, 1.0 / 8, fade, blend)
                    tex(st, 'R2', n); tex(st, 'R3', h); tex(st, 'R4', c)
                    if alpha: tex(st, blendReg, b)
                    for ch in 'xyzw': st['R1.' + ch] = rng.random(N).astype(f)
                    for cl in fused: run(cl, st)
                    got = word(st, 'R10')
                    bad = int((got != want).sum()); total += bad
                    sel = ((n >> 29) & 1) & ~((n >> 28) & 1) & 1
                    print('%-42s fade %04X blend %04X: %d of %d wrong (%d showing the capture)' % (name, fade, blend, bad, N, sel.sum()))
                    if bad:
                        i = np.nonzero(got != want)[0][:3]
                        print('   ', [(hex(n[j]), hex(h[j]), hex(c[j]), hex(b[j]), hex(got[j]), hex(want[j])) for j in i])

    def levels(v, tiled):
        # A high-res pixel's red, green, blue and alpha levels, in the renderer's RGBA8 or packed
        return [((v >> s) & 63).astype(np.int64) for s in ((26, 18, 10, 2) if tiled else (0, 6, 12, 18))]
    def fadeLevel(l, fade):
        k = fade & 31
        return l + (63 - l) * k // 16 if fade & 0x4000 else l - l * k // 16 if fade & 0x8000 else l
    for live in ('packed', 'tiled'):
        for capture in ('packed', 'tiled'):
            same = live == capture
            name = 'screen_affine_%s_alpha_under%s_wiiu' % (live, '' if same else '_rgba8' if capture == 'tiled' else '_packed')
            fused = program(name)
            for cl in fused: check(cl)
            bad = 0; counts = [0] * 5
            for fade in (0, 0x4001, 0x4008, 0x4010, 0x8003, 0x8008, 0x8010):
                for eva, evb in ((16, 0), (0, 16), (8, 8), (3, 13), (16, 16), (12, 9), (5, 11)):
                    n, h, c, junk = rnd(), rnd(), rnd(), rnd()
                    b = rnd() & np.uint32(0x3FFFF)
                    # At most one of bits 24, 26 and 28, bit 29 at random, and other high bits junk
                    n &= np.uint32(0xEAFFFFFF)
                    n |= np.choose(rng.integers(0, 4, N), np.array([0, 1 << 24, 1 << 26, 1 << 28], np.uint32))
                    # A fifth of the high-res pixels have no alpha, and a tenth all of it
                    def alphas(v, tiled):
                        mask = np.uint32(63 << (2 if tiled else 18)); r = rng.random(N)
                        return np.where(r < .2, v & ~mask, np.where(r < .3, v | mask, v)).astype(np.uint32)
                    h = alphas(h, live == 'tiled'); c = alphas(c, capture == 'tiled')
                    st = {}; consts(st, 0, 1.0 / 8, fade, eva | (evb << 8))
                    tex(st, 'R2', n); tex(st, 'R3', h); tex(st, 'R4', c)
                    tex(st, 'R15' if live == 'packed' else 'R17', b)
                    for ch in 'xyzw': st['R1.' + ch] = rng.random(N).astype(f)
                    for cl in fused: run(cl, st)
                    got = word(st, 'R10')
                    bit = lambda k: ((n >> k) & 1) == 1
                    H, C = levels(h, live == 'tiled'), levels(c, capture == 'tiled')
                    has, cap = H[3] > 0, C[3] > 0
                    under, over, alone = bit(24), bit(28) & has, bit(29) & ~bit(24) & ~bit(28)
                    e = np.where(has, H[3] + 1, 0)
                    want = np.full(N, 255, np.uint32)
                    for i in range(3):
                        p = np.where(bit(29) & cap, C[i], (b >> (6 * i)) & 63)
                        x = np.where(alone, C[i], np.where(under, (H[i] * e + p * (64 - e)) // 64,
                            np.where(over, np.minimum((p * eva + H[i] * evb) // 16, 63), H[i])))
                        shown = np.where(alone, cap, under | over | (bit(26) & has))
                        level = np.where(shown, fadeLevel(x, fade), (n >> (6 * i)) & 63) * 255 // 63
                        want |= level.astype(np.uint32) << np.uint32(24 - 8 * i)
                    bad += int((got != want).sum())
                    for i, k in enumerate((alone, under & bit(29) & cap & has, under & ~has, over & bit(29) & cap, bit(26) & has)):
                        counts[i] += int(k.sum())
                    if (got != want).any() and bad < 10:
                        for j in np.nonzero(got != want)[0][:3]:
                            print('   ', hex(n[j]), hex(h[j]), hex(c[j]), hex(b[j]), 'got', hex(got[j]), 'want', hex(want[j]))
            total += bad
            print('%-46s %d groups, clauses of %s slots: %d of %d wrong; capture alone %d, 3D over it %d, no 3D over it %d, '
                  'it over 3D %d, 3D %d' % (name, sum(map(len, fused)), [slots(cl) for cl in fused], bad, 49 * N, *counts))
    print('PASS' if total == 0 else 'FAIL')
