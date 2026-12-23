#!/usr/bin/env python3
# Checks the blended screen shaders, simulated as Latte runs them, against the CPU's integer colors for random pixels
# of every kind: 2D, 3D, 2D blended over 3D (bit 28) and, for the _under ones, 3D blended over 2D (bit 24), with
# high-res pixels with and without alpha, and some fades and blend factors; every pixel should match. Needs numpy.
# Usage: ./check_alpha.py [old.psh] - with an old packed or tiled blended shader, also checks that pixels without bit 24
# give what the _under one gives
import os, re, struct, sys, numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gen_affine import D, alu, check
from check_affine import val, OPS
f = np.float32
N = 1 << 18
rng = np.random.default_rng(11)

def clauses(path):
    t = open(path).read()
    count = len(re.findall(r'\n\d\d ALU: ADDR\(\d+\) CNT\(\d+\)\n', t))
    name = os.path.basename(path)[:-4]
    if os.path.dirname(os.path.abspath(path)) + '/' != D:
        import shutil; shutil.copy(path, D + '_check_tmp.psh'); name = '_check_tmp'
    try:
        return [alu(name, i) for i in range(2, count + 1)]
    finally:
        if name == '_check_tmp': os.remove(D + '_check_tmp.psh')

def run(cls, st):
    st = dict(st)
    for groups in cls:
        for g in groups:
            w = []
            for op, d, c, o in g:
                a = [val(st, x) for x in re.split(r',\s*(?![^()]*\))', o)]
                w.append((d + '.' + c, np.broadcast_to(np.asarray(OPS[op](a), f), (N,))))
            st.update(w)
    return np.stack([st['R10.' + c] for c in 'xyzw'])

def fadeLevel(l, fade):
    k = fade & 31
    return l + (63 - l) * k // 16 if fade & 0x4000 else l - l * k // 16 if fade & 0x8000 else l

def words(v): return [((v >> s) & 255).astype(f) / f(255) for s in (24, 16, 8, 0)]

old = sys.argv[1] if len(sys.argv) > 1 else None
total = 0
for kind, withUnder in (('packed', False), ('tiled', False), ('packed', True), ('tiled', True)):
    name = 'screen_%s_alpha%s_wiiu' % (kind, '_under' if withUnder else '')
    cls = clauses(D + name + '.psh')
    for groups in cls: check(groups)
    oldCls = clauses(old) if old and withUnder and kind in os.path.basename(old) else None
    planeReg = 'R15' if kind == 'packed' else 'R17'
    bad = tot = 0; sameOld = True
    for fade in (0, 0x4001, 0x4008, 0x4010, 0x8003, 0x8008, 0x8010):
        for eva, evb in ((16, 0), (0, 16), (8, 8), (3, 13), (16, 16), (12, 9), (5, 11)):
            k = fade & 31; mul = (16 - k) / 16; add = 63 * k / 16 if fade & 0x4000 else 15 / 16 if fade & 0x8000 else 0
            scr, hi, plane, junk = [rng.integers(0, 1 << 32, N, dtype=np.uint64) for _ in range(4)]
            # Screen words: an 18-bit color, at most one of bits 24, 26 and 28, other high bits junk
            kinds = rng.integers(0, 4 if withUnder else 3, N)
            scr = (scr & 0x3FFFF) | (junk & 0xEAFC0000)
            for kk, bit in ((1, 26), (2, 28), (3, 24)):
                scr = np.where(kinds == kk, scr | np.uint64(1 << bit), scr)
            plane = plane & 0x3FFFF
            alpha = (hi >> 18) & 63
            alpha = np.where(rng.random(N) < 0.2, 0, np.where(rng.random(N) < 0.1, 63, alpha))
            hi = (hi & ~np.uint64(63 << 18)) | (alpha << 18)
            c = hi & 0x3FFFF
            tex = hi
            if kind == 'tiled':
                # RGBA8 bytes whose top six bits are the 6-bit channels, the low two junk
                tex = ((c & 63) << 26) | (((c >> 6) & 63) << 18) | (((c >> 12) & 63) << 10) | (alpha << 2) | (junk & 0x03030303)
            st = {}
            for r, v in (('R2', scr), ('R3', tex), (planeReg, plane)):
                for q, x in zip('xyzw', words(v)): st['%s.%s' % (r, q)] = x
            if kind == 'tiled':
                for q, x in zip('xyzw', words(scr)): st['R15.%s' % q] = x   # live 3D: the screen is its own source
            for q in 'xyzw': st['R1.' + q] = np.ones(N, f)
            st.update({'C0.x': f(0), 'C0.y': f(1 / 8), 'C0.z': f(mul), 'C0.w': f(add),
                       'C1.x': f(eva / 16), 'C1.y': f(evb / 16 - 1), 'C1.z': f(1 / 32), 'C1.w': f(63)})
            R = run(cls, st)
            has = alpha > 0
            is3D = (((scr >> 26) & 1) == 1) & has
            over = (((scr >> 28) & 1) == 1) & has
            under = ((scr >> 24) & 1) == 1
            e = np.where(has, alpha + 1, 0)
            for i in range(3):
                n = (scr >> (6 * i)) & 63; h = (c >> (6 * i)) & 63; t = (plane >> (6 * i)) & 63
                x = np.where(over, np.minimum((t * eva + h * evb) // 16, 63), np.where(under, (h * e + t * (64 - e)) // 64, h))
                x = fadeLevel(x, fade)
                want = (np.where(is3D | over | under, x, n) * 255 // 63).astype(int)
                got = np.rint(R[i] * 255).astype(int)
                bad += int((want != got).sum()); tot += N
            if oldCls:
                keep = under == 0
                if not np.array_equal(run(oldCls, st)[:, keep], R[:, keep]): sameOld = False
    total += bad
    print('%s: %d groups, %d of %d channels wrong%s' % (name, sum(len(g) for g in cls), bad, tot,
          ('; same as the old shader without bit 24: %s' % sameOld) if oldCls else ''))
print('PASS' if total == 0 else 'FAIL')
