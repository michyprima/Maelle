#!/usr/bin/env python3
# Checks each screen_affine shader against the passes it replaces, both simulated as Latte runs them: the merge, blend
# plane and mark passes each writing an RGBA8 texture, rounded to bytes, then the screen shader reading them, against
# the screen_affine shader reading the same random screen, high-res 3D, capture and blend plane, with some fades and
# blend factors; every word should be the same. Needs numpy. Usage: ./check_affine.py [seed]
import os, re, struct, sys, numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gen_affine import alu, D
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
    print('PASS' if total == 0 else 'FAIL')
