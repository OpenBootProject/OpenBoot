#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""texfmt_check: compares texfmt's descriptors, storage model and expectations with the macOS capture (needs ./scratch/agxcap-m5-2026-11-20 and the decode path of agxtex2).
  texfmt_check.py [golden]     golden prints the golden table (scene, kind, params, 32 bytes) that tests/agx3asm/test_texfmt.py embeds"""
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, '<repo>/tools/agx3asm')
import agxtex2 as T  # noqa: E402
import texfmt as F  # noqa: E402

ROOT = './scratch/agxcap-m5-2026-11-20/scenes2/'
ROOT1 = './scratch/agxcap-m5-2026-11-19/scenes/'
FMTS9 = ['rgba8', 'r8', 'rg8', 'r16f', 'rgba16f', 'r32f', 'rgba32f', 'bgra8', 'rgb10a2']

# scene, state index, kind, typ, fmt, w, h, depth, levels, compressed
CASES = []
for f in ['rgba8', 'r8', 'rg8', 'r16f', 'rgba16f', 'r32f', 'rgba32f', 'bgra8', 'rgb10a2', 'srgb8', 'r16u', 'rgba32u', 'rg11b10f', 'rgb9e5']:
    CASES.append(('c2_twr_' + f, 0, 'write', F.T2D, f, 16, 16, 1, 1, True))
for f in ['rgba8', 'r8', 'rg8', 'r16f', 'rgba16f', 'r32f', 'rgba32f', 'bgra8', 'rgb10a2', 'srgb8']:
    CASES.append(('c2_twr_lin_' + f, 0, 'write', F.T2D, f, 16, 16, 1, 1, False))
for f in ['rgba8', 'r8', 'rgba16f', 'r32f', 'rgba32f', 'r16u']:
    CASES.append(('c2_tcpu_' + f, 0, 'read', F.T2D, f, 16, 16, 1, 1, True))
for f in ['rgba8', 'r8', 'rgba16f']:
    CASES.append(('c2_tcpu_lin_' + f, 0, 'read', F.T2D, f, 16, 16, 1, 1, False))
CASES += [
    ('c2_tmip_read', 0, 'read', F.T2D, 'rgba8', 32, 32, 1, 6, True),
    ('c2_tmip_write', 0, 'write', F.T2D, 'rgba8', 32, 32, 1, 4, True),
    ('c2_tarr_read_cpu', 0, 'read', F.TARR, 'rgba8', 8, 8, 4, 1, False),
    ('c2_tarr_write', 0, 'read', F.TARR, 'rgba8', 8, 8, 4, 1, False),
    ('c2_tarr_write', 1, 'write', F.TARR, 'rgba8', 8, 8, 4, 1, False),
    ('c2_t3d_write', 0, 'write', F.T3D, 'rgba8', 8, 8, 8, 1, False),
    ('c2_t3d_write_lin', 0, 'write', F.T3D, 'rgba8', 8, 8, 8, 1, False),
    ('c2_tcpu_rgba8_64', 0, 'read', F.T2D, 'rgba8', 64, 64, 1, 1, True),
    ('c2_twr_rgba8_64', 0, 'write', F.T2D, 'rgba8', 64, 64, 1, 1, True),
    ('c2_twr_rgba8_256', 0, 'write', F.T2D, 'rgba8', 256, 256, 1, 1, True),
]


def state(scene, idx):
    cap, w, A, st, Tt, q = T.tables(scene)
    return cap.gread(q[0] + 32 * idx, 32)


def check():
    bad = 0
    for sc, idx, kind, typ, fmt, w, h, d, lv, comp in CASES:
        try:
            b = state(sc, idx)
        except Exception as e:
            print('%-24s ERR %s' % (sc, e))
            bad += 1
            continue
        f = F.state_fields(b)
        mine = F.build_state(kind, typ, fmt, w, h, d, lv, f['base'], f['tag'], comp)
        ok = mine == b
        bad += not ok
        print('%-24s %-5s %s%s' % (sc, kind, 'OK  ' if ok else 'DIFF', '' if ok else '\n     capture %s\n     builder %s' % (b.hex(' ', 4), mine.hex(' ', 4))))
    return bad


def golden():
    print('GOLDEN = [  # scene, state index, kind, typ, fmt, w, h, depth, levels, compressed, base, tag, 32 bytes')
    for sc, idx, kind, typ, fmt, w, h, d, lv, comp in CASES:
        b = state(sc, idx)
        f = F.state_fields(b)
        print('    (%r, %d, %r, %#x, %r, %d, %d, %d, %d, %r, %#x, %#x, %r),' % (sc, idx, kind, typ, fmt, w, h, d, lv, comp, f['base'], f['tag'], b.hex()))
    print(']')


if __name__ == '__main__':
    if sys.argv[1:] == ['golden']:
        golden()
    elif not sys.argv[1:]:
        sys.exit(1 if check() else 0)


def check_writes():
    """model vs the d001 data plane of the uncompressed write scenes (Morton order, byte exact) or, where the capture has no d001, vs the CPU read-back txc-t0.bin (row-major bytes: the
    conversion only); then the array and 3-D write scenes"""
    import extract_render as X  # noqa: F401
    bad = 0
    for f in FMTS9:
        sc = 'c2_twr_lin_' + f
        lay = F.Layout(F.T2D, f, 16, 16)
        exp = F.fill_write_expect(lay, lambda x, y, z, l: F.write_colour_2d(x, y), 0xdeadbeef)
        if os.path.isdir(os.path.join(ROOT, sc, 'd001')):
            cap, w, A, st, Tt, q = T.tables(sc)
            base = F.state_fields(cap.gread(q[0], 32))['base']
            cap1 = X.Cap(os.path.join(ROOT, sc), dumps=('d001',))
            got = struct.unpack('<%dI' % len(exp), cap1.gread(base, 4 * len(exp)))
            wrong = [i for i in range(len(exp)) if exp[i] != got[i]]
            how = 'd001 Morton, %d words' % len(exp)
        else:
            txc = open(os.path.join(ROOT, sc, 'txc-t0.bin'), 'rb').read()
            wrong = []
            for y in range(16):
                for x in range(16):
                    if F.write_texel(f, F.write_colour_2d(x, y)) != txc[(y * 16 + x) * lay.bpp:(y * 16 + x + 1) * lay.bpp]:
                        wrong.append((x, y))
            how = 'txc-t0 row-major (no d001), 256 texels'
        bad += bool(wrong)
        print('%-22s write model %s (%s)' % (sc, 'OK' if not wrong else 'DIFF %d, first %s' % (len(wrong), wrong[0]), how))
    for sc, typ, w, h, d, den, zf in (('c2_tarr_write', F.TARR, 8, 8, 4, 7, lambda z: Fraction(z, 4)), ('c2_t3d_write_lin', F.T3D, 8, 8, 8, 7, lambda z: F.fdiv(z, 7))):
        cap, w_, A, st, Tt, q = T.tables(sc)
        base = F.state_fields(cap.gread(q[0], 32))['base']
        lay = F.Layout(typ, 'rgba8', w, h, d)
        exp = F.fill_write_expect(lay, lambda x, y, z, l: (F.fdiv(x, 7), F.fdiv(y, 7), zf(z), Fraction(1)), 0xdeadbeef)
        cap1 = X.Cap(os.path.join(ROOT, sc), dumps=('d001',))
        got = struct.unpack('<%dI' % len(exp), cap1.gread(base, 4 * len(exp)))
        wrong = [i for i in range(len(exp)) if exp[i] != got[i]]
        bad += bool(wrong)
        print('%-22s write model %s' % (sc, 'OK' if not wrong else 'DIFF %d words, first %d: model %08x capture %08x' % (len(wrong), wrong[0], exp[wrong[0]], got[wrong[0]])))
    return bad


from fractions import Fraction  # noqa: E402
if __name__ == '__main__' and sys.argv[1:] == ['writes']:
    sys.exit(1 if check_writes() else 0)
