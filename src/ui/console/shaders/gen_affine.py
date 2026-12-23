#!/usr/bin/env python3
# Writes the screen_affine shaders, for a screen whose engine A shows a capture through an affine background: each
# does the work of the merge, blend plane and mark passes for its pixel, scheduled into groups by README.md's rules,
# then runs a screen shader's own code unchanged. check_affine.py checks them against those passes; assemble each .psh afterwards.
# Usage: ./gen_affine.py
import os, re, sys
D = os.path.dirname(os.path.abspath(__file__)) + '/'
INSTR = re.compile(r'^\s*(\d+)?\s*([xyzw]):\s+(\w+)\s+(R\d+)\.([xyzw]),\s*(.*)$')

def alu(name, clause=-1):
    # The instructions of a shader's ALU clause, as groups of (op, dest reg, dest chan, operands text)
    t = open(D + name + '.psh').read()
    parts = re.split(r'\n\d\d ALU: ADDR\(\d+\) CNT\(\d+\)\n', t)
    body = parts[clause].split('\n0')[0] if clause != -1 else parts[-1]
    body = re.split(r'\n\d\d (EXP_DONE|TEX|ALU)', body)[0]
    groups = []
    for l in body.split('\n'):
        m = INSTR.match(l)
        if not m: continue
        ins = [m.group(3), m.group(4), m.group(5), m.group(6)]
        if m.group(1) is not None or not groups: groups.append([ins])
        else: groups[-1].append(ins)
    return groups

def fmt(groups, start):
    lines = []
    for k, g in enumerate(groups):
        for j, (op, d, c, o) in enumerate(g):
            num = '%5d' % (start + k) if j == 0 else '     '
            lines.append('%s  %s: %s %s.%s, %s' % (num, c, op, d, c, o))
    return lines

def slots(groups):
    n = 0
    for g in groups:
        lits = set()
        for op, d, c, o in g:
            lits |= set(re.findall(r'\(0x[0-9A-Fa-f]+, [^)]*\)\.([xyzw])', o))
        n += len(g) + (2 if len(lits) > 2 else 1 if lits else 0)
    return n

def check(groups):
    # README's rules: slot is the destination channel, one register per channel per source position, at most 4
    # literals, each with its own channel in the order they come
    for g in groups:
        assert len({c for _, _, c, _ in g}) == len(g), g
        ports, tags = {}, []
        for op, d, c, o in g:
            ops = [s.strip() for s in re.split(r',\s*(?![^()]*\))', o)]
            for p, s in enumerate(ops):
                s = s.lstrip('-')
                if re.match(r'R\d+\.', s):
                    reg, ch = s.split('.')
                    if p == 1 and ops[0].lstrip('-') == s: continue
                    assert ports.setdefault((p, ch), reg) == reg, ('port', g)
                elif s.startswith('(0x'): tags.append('xyzw'.index(s[-1]))
        assert tags == list(range(len(tags))) or len(set(tags)) == len(tags) == 0, ('literal order', g, tags)

def schedule(lines):
    # Pack instructions written one per line into groups by README.md's rules, the longest chain of results first;
    # returns groups in alu()'s form, with literal channels numbered in the order they come
    import struct
    INLINE = ('0.0f', '0.5f', '1.0f')
    insts = []
    for line in lines:
        m = re.match(r'^([xyzw]):\s+(\w+)\s+(R\d+)\.([xyzw]),\s*(.*)$', line.strip())
        assert m and m.group(1) == m.group(4), line
        srcs = []
        for o in re.split(r',\s*(?![^()]*\))', m.group(5)):
            o = o.strip(); neg = o.startswith('-'); b = o.lstrip('-')
            r = re.match(r'^(R\d+|C\d+)\.([xyzw])$', b)
            if r: srcs.append(('reg' if b[0] == 'R' else 'const', r.group(1), r.group(2), neg))
            elif o in INLINE: srcs.append(('inline', o))
            else:
                v = float(o.rstrip('f'))
                srcs.append(('lit', '0x%08X' % struct.unpack('>I', struct.pack('>f', v))[0], v))
        insts.append(dict(op=m.group(2), dst=(m.group(3), m.group(4)), srcs=srcs))
    reads = lambda i: [(s[1], s[2]) for s in i['srcs'] if s[0] == 'reg']
    n = len(insts); raw = [set() for _ in range(n)]; war = [set() for _ in range(n)]
    lastw, readers = {}, {}
    for k, i in enumerate(insts):
        for r in reads(i):
            if r in lastw: raw[k].add(lastw[r])
        d = i['dst']
        if d in lastw: raw[k].add(lastw[d])
        for j in readers.get(d, []): war[k].add(j)
        for r in reads(i): readers.setdefault(r, []).append(k)
        readers[d] = []
        lastw[d] = k
    height = [1] * n
    for k in range(n - 1, -1, -1):
        for j in range(k + 1, n):
            if k in raw[j]: height[k] = max(height[k], height[j] + 1)
    order = sorted(range(n), key=lambda k: (-height[k], k))
    group = [None] * n; groups = []
    while None in group:
        g = len(groups); cur = []
        for k in order:
            if group[k] is not None: continue
            if any(group[j] is None or group[j] >= g for j in raw[k]): continue
            if any(group[j] is None for j in war[k]): continue
            i = insts[k]
            if any(insts[c]['dst'][1] == i['dst'][1] for c in cur): continue
            ok = True
            for p, src in enumerate(i['srcs']):
                if src[0] != 'reg': continue
                for c in cur:
                    cs = insts[c]['srcs']
                    if p < len(cs) and cs[p][0] == 'reg' and cs[p][2] == src[2] and cs[p][1] != src[1]: ok = False
            if sum(1 for c in cur + [k] for src in insts[c]['srcs'] if src[0] == 'lit') > 4: ok = False
            consts = {(src[1], src[2] in 'zw') for c in cur + [k] for src in insts[c]['srcs'] if src[0] == 'const'}
            if len(consts) > 2: ok = False
            if not ok: continue
            cur.append(k); group[k] = g
        assert cur, 'stuck'
        groups.append(cur)
    out = []
    for g in groups:
        li = 0; ng = []
        for k in sorted(g, key=lambda k: 'xyzw'.index(insts[k]['dst'][1])):
            i = insts[k]; ops = []
            for src in i['srcs']:
                if src[0] in ('reg', 'const'): ops.append(('-' if src[3] else '') + src[1] + '.' + src[2])
                elif src[0] == 'inline': ops.append(src[1])
                else:
                    v = src[2]
                    ops.append('(%s, %sf).%s' % (src[1], repr(v) if v != int(v) else '%.1f' % v, 'xyzw'[li])); li += 1
            ng.append([i['op'], i['dst'][0], i['dst'][1], ', '.join(ops)])
        out.append(ng)
    return out

def trimmed(live, alpha, capture, blend):
    # The passes' work, each value worked out once: the screen pixel's bits 29, 28 and 26, then the capture put into the
    # live 3D, its color into the blend plane, and the mark, writing only what the screen shader reads
    same = (live == 'tiled') == (capture == 'tiled')
    top = alpha and capture == 'tiled'
    L = []; a = L.append
    a('x: MULADD R5.x, R2.x, 255.0f, 0.5f')
    a('x: FLOOR R5.x, R5.x')
    a('x: MUL R6.x, R5.x, 0.015625f'); a('y: MUL R6.y, R5.x, 0.03125f'); a('z: MUL R6.z, R5.x, 0.125f')
    a('x: FRACT R6.x, R6.x'); a('y: FRACT R6.y, R6.y'); a('z: FRACT R6.z, R6.z')
    a('x: SETGE R8.x, R6.x, 0.5f'); a('y: SETGT R8.y, 0.5f, R6.y'); a('z: SETGT R8.z, 0.5f, R6.z')
    a('x: MUL R9.x, R8.x, R8.y')                      # shows the capture: bit 29 without 28
    a('z: MUL R9.z, R9.x, R8.z')                      # marked: and without 26
    if top:
        a('y: MULADD R9.y, -R8.x, R8.y, R8.x')        # blends it: bits 29 and 28
        a('x: SETGT R14.x, R4.w, 0.013725491f')       # the capture's pixel has alpha: its channel is at least 4
        a('w: MUL R9.w, R9.y, R14.x')
    a('x: MULADD R2.x, R9.z, 0.015686275f, R2.x')     # the mark: 4 more on the top byte
    if live == 'tiled':
        a('x: MOV R15.x, R2.x')                       # the source, the screen for live 3D; only its top byte is read
    channels = 'xyzw' if live == 'tiled' else 'yzw'   # the packed screens don't read the frame's top byte
    if capture == 'tiled' and (not same or top):
        # The capture's 6-bit levels, the top of each RGBA8 channel
        for c, src in zip('yzwx', 'xyzw'):
            if c == 'x' and same: continue            # alpha only goes into a packed frame
            a('%s: MULADD R10.%s, R4.%s, 63.75f, 0.001f' % (c, c, src))
            a('%s: FLOOR R10.%s, R10.%s' % (c, c, c))
        # Packed like the 2D engine's pixels: the top 2 bits of blue, then the rest of blue and the top 4 of green, then
        # the rest of green and red, with alpha above blue for the frame
        a('w: MUL R11.w, R10.w, 0.0625f'); a('w: FLOOR R11.w, R11.w')
        a('z: MUL R11.z, R10.z, 0.25f'); a('z: FLOOR R11.z, R11.z')
        a('y: MULADD R12.y, R11.w, -16.0f, R10.w')
        a('x: MULADD R12.x, R11.z, -4.0f, R10.z')
        a('z: MULADD R13.z, R12.y, 16.0f, R11.z')
        a('w: MULADD R13.w, R12.x, 64.0f, R10.y')
        a('z: MUL R13.z, R13.z, 0.003921569f')
        a('w: MUL R13.w, R13.w, 0.003921569f')
        if not same:
            a('y: MULADD R13.y, R10.x, 4.0f, R11.w')
            a('y: MUL R13.y, R13.y, 0.003921569f')
            for c in channels: a('%s: CNDGT R3.%s, R9.x, R13.%s, R3.%s' % (c, c, c, c))
        if top:
            a('y: MUL R14.y, R11.w, 0.003921569f')
            for c, v in zip('yzw', ('R14.y', 'R13.z', 'R13.w')):
                a('%s: CNDGT %s.%s, R9.w, %s, %s.%s' % (c, blend, c, v, blend, c))
    if same:
        for c in channels: a('%s: CNDGT R3.%s, R9.x, R4.%s, R3.%s' % (c, c, c, c))
    elif capture == 'packed':
        # The capture's bytes, split into alpha, blue, green and red, each put in the top 6 bits of its RGBA8 channel
        for c in 'yzw':
            a('%s: MULADD R10.%s, R4.%s, 255.0f, 0.5f' % (c, c, c)); a('%s: FLOOR R10.%s, R10.%s' % (c, c, c))
        a('y: MUL R11.y, R10.y, 0.25f'); a('y: FLOOR R11.y, R11.y')
        a('z: MUL R11.z, R10.z, 0.0625f'); a('z: FLOOR R11.z, R11.z')
        a('w: MUL R11.w, R10.w, 0.015625f'); a('w: FLOOR R11.w, R11.w')
        a('x: MULADD R12.x, R11.y, -4.0f, R10.y')
        a('y: MULADD R12.y, R11.z, -16.0f, R10.z')
        a('z: MULADD R12.z, R11.w, -64.0f, R10.w')
        a('w: MULADD R12.w, R12.x, 16.0f, R11.z')
        a('x: MULADD R13.x, R12.y, 4.0f, R11.w')
        for c, v in zip('xyzw', ('R12.z', 'R13.x', 'R12.w', 'R11.y')):
            a('%s: MUL R14.%s, %s, 0.015686275f' % (c, c, v))
            a('%s: CNDGT R3.%s, R9.x, R14.%s, R3.%s' % (c, c, c, c))
    for c in 'xyzw': a('%s: MOV R1.%s, 1.0f' % (c, c))
    return schedule(L)

def generate(live, alpha, capture):
    base = 'screen_%s%s_wiiu' % (live, '_alpha' if alpha else '')
    blend = ('R15' if live == 'packed' else 'R17') if alpha else None
    same = (live == 'tiled') == (capture == 'tiled')
    top = alpha and capture == 'tiled'
    pre = trimmed(live, alpha, capture, blend)
    check(pre)
    # The screen shader's ALU clauses after the first, which works out where the high-res frame is read
    count = len(re.findall(r'\n\d\d ALU: ADDR\(\d+\) CNT\(\d+\)\n', open(D + base + '.psh').read()))
    bodies = [alu(base, i) for i in range(2, count + 1)]
    for body in bodies: check(body)

    src = open(D + base + '.psh').read()
    head = src.split('\n00 ALU')[0].split('\n')
    # Samplers: screen, hires, capture, then the blend plane
    out, comment = [], []
    for l in head:
        if l.startswith('; $SAMPLER_VARS') or l.startswith('; $MODE'): continue
        if l.startswith('; $'): out.append(l)
        else: comment.append(l)
    samplers = ['screen', 'hires', 'capture'] + (['blend'] if alpha else [])
    sv = ['; $MODE = "UniformRegister"']
    for i, n in enumerate(samplers):
        sv += ['; $SAMPLER_VARS[%d].name = "%s"' % (i, n), '; $SAMPLER_VARS[%d].type = "sampler2D"' % i,
               '; $SAMPLER_VARS[%d].location = %d' % (i, i)]
    p, b = slots(pre), sum(slots(body) for body in bodies)
    tex = -(-(34 + p + b) // 16) * 16
    samples = ['    1  SAMPLE R2, R0.xy00, t0, s0', '    2  SAMPLE R3, R7.xy00, t1, s1', '    3  SAMPLE R4, R1.xy00, t2, s2']
    if alpha: samples.append('    4  SAMPLE %s, R0.xy00, t3, s3' % blend)
    name = 'screen_affine_%s%s%s_wiiu' % (live, '_alpha' if alpha else '',
                                         '' if same else ('_rgba8' if capture == 'tiled' else '_packed'))
    desc = ['', '; Generated by gen_affine.py: a screen whose engine A shows a capture through an affine background, drawn',
            '; as quads covering runs of scanlines, where R1.xy is where the background reads the capture\'s high-res frame',
            '; for this pixel, sampled into R4 (%s). The first ALU clause does what the passes it replaces' % (
                'RGBA8' if capture == 'tiled' else 'packed'),
            '; would have left in their textures for this pixel: where the screen has bit 29 and not 28, the capture goes',
            '; into the live high-res 3D in R3%s,%s and those pixels get bit 26 in R2%s; then R1 is set to the 1' % (
                ', converted to its format' if not same else '',
                ' where it has both and the capture\'s pixel has alpha, its color goes into the blend plane in %s,' % blend
                if top else '', ', and in R15, the source, which for live 3D is the screen' if live == 'tiled' else ''),
            '; it is for other screens. The rest is %s\'s, unchanged; see its comments.' % (base + '.psh')]
    import textwrap
    text = ' '.join(l[2:] for l in desc[1:])
    desc = [''] + ['; ' + l for l in textwrap.wrap(text, 118)]
    alu0 = ['00 ALU: ADDR(32) CNT(2)', '    0  x: ADD R7.x, R0.x, C0.x', '       y: MOV R7.y, R0.y']
    lines = sv + out + desc + alu0 + ['01 TEX: ADDR(%d) CNT(%d) VALID_PIX' % (tex, len(samples))] + samples
    lines += ['02 ALU: ADDR(34) CNT(%d)' % p] + fmt(pre, len(samples) + 1)
    addr, num = 34 + p, len(samples) + 1 + len(pre)
    for n, body in enumerate(bodies):
        lines += ['%02d ALU: ADDR(%d) CNT(%d)' % (3 + n, addr, slots(body))] + fmt(body, num)
        addr += slots(body); num += len(body)
    lines += ['%02d EXP_DONE: PIX0, R10' % (3 + len(bodies)), 'END_OF_PROGRAM', '']
    open(D + name + '.psh', 'w').write('\n'.join(lines))
    return name

if __name__ == '__main__':
    for live in ('packed', 'tiled'):
        for alpha in (False, True):
            for capture in ('packed', 'tiled'):
                print(generate(live, alpha, capture))
