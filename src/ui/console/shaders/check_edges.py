#!/usr/bin/env python3
"""Exercise the Wii U polygon and edge shader ALU groups for Solatorobo (#65). Requires NumPy."""
import re
import numpy as np
from gen_affine import alu, check
from check_affine import OPS, val

OPS.update(RECIP_IEEE=lambda a: 1 / a[0], LOG_IEEE=lambda a: np.log2(a[0]),
           CNDE=lambda a: np.where(a[0] == 0, a[1], a[2]),
           SETNE=lambda a: np.float32(a[0] != a[1]))


def execute(shader, clause, registers):
    groups = alu('gpu3d_' + shader, clause)
    check(groups)
    for group in groups:
        writes = {}
        for op, reg, channel, operands in group:
            args = [val(registers, s) for s in re.split(r',\s*(?![^()]*\))', operands)]
            writes[reg + '.' + channel] = np.float32(OPS[op](args))
        registers.update(writes)


# Each distance input can be the nearest outer edge, including a fully covered edge.
for shader in ('color', 'modulate', 'toon', 'decal', 'band_modulate', 'band_toon', 'band_decal'):
    for nearest in ('R0.z', 'R0.w', 'R2.y'):
        for flag in (0, 256):
            r = {f'{reg}.{c}': np.float32(1) for reg in
                 ('C0', 'C1', 'C2', 'C3', 'R0', 'R1', 'R2', 'R3', 'R4', 'R7') for c in 'xyzw'}
            distance = np.array([-.5, 0, .5, .99, 1, 1.01, 1000], dtype='f')
            r['R0.z'] = r['R0.w'] = r['R2.y'] = np.float32(1000)
            r[nearest] = distance
            r['R2.x'] = np.float32(255)
            r['C2.y'] = r['C3.x'] = np.float32(0)
            r['C3.y'] = np.float32(flag)
            execute(shader, 1, r)
            if shader != 'color':
                for c in 'xyzw':
                    r['R0.' + c] = np.float32(1)
                execute(shader, 2, r)
            expected = 255 + flag * (distance > 1) + np.clip(.5 - distance, 0, 1) * .984375
            np.testing.assert_allclose(r['R2.x'], expected, atol=3.1e-5, err_msg=shader)


# A nearby line from a different polygon cannot mark an interior pixel. A neighbor's
# interior flag must never change its ID. Test each direction and every ID pair.
center, neighbor = np.indices((64, 64), dtype='f') * 4
for side in range(4, 8):
    for interior in (0, 256):
        for other in (0, 256):
            for depth in (9, 10, 11):
                r = {'C0.x': np.float32(1), 'C0.y': np.float32(0)}
                for k in range(3, 8):
                    r[f'R{k}.x'] = (neighbor + other + 3.9921875 if k == side else center + interior + 1)
                    r[f'R{k}.y'] = np.float32(depth if k == side else 10)
                execute('edge', 1, r)
                np.testing.assert_array_equal(r['R12.z'] > 0, (center != neighbor) & (depth > 10) & (interior == 0))
print('Polygon attributes and edge decisions passed')
