# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""D3D11-PATH.md D.17: textured pixel programs (the fs_tex coordinate template) with flat and noperspective inputs, against Apple's G17X programs for the same shapes
(oracle on the M1: s23_texvary_oracle/texvary.metal, fragment listings fs_{f,n,m}.dis; our side: texvary_ps.hlsl through DXC SM6.0 and agx3cc).
  f: texture(uv) * flat float4         Apple: W cf0, uv cf1 cf2 (smooth), flat ldcfr #3..#6
  n: texture(uv) * noperspective float2 Apple: W cf0, uv cf1 cf2, noperspective f32interp #3 #4
  m: uv + smooth float4 + flat float4 + noperspective float2: smooth cf3..6, flat cf7..10, noperspective cf11, cf12
The coordinate prologue (itrcoords, rcp, the two coordinate f32interp) is byte-identical (f, n; in m Apple shares the rcp of W with the colour, so only its cf registers are compared); after it the cf register of every ldcfr / f32interp must be Apple's (registers, tokens and Apple's
half-precision choice for some interpolants differ: not compared).
  AGX3_OUT=<native build> DXC=<dxc> python3 -m pytest tools/agx3c/capg/tests/test_texvary.py"""
import os, re, subprocess, tempfile, unittest
HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.environ.get('AGX3_OUT', './scratch/agx-dwm3-build/native')
AGX3CC = os.environ.get('AGX3CC', OUT + '/agx3cc')
DXC = os.environ.get('DXC', './scratch/agxdxil-build/dl-dxc/bin/dxc')
DISPY = os.environ.get('AGXORACLE_DISPY', './scratch/agxmetal-g17x/emu/uv/bin/python')
ORC = os.path.join(HERE, 's23_texvary_oracle')
ROW = re.compile(r'^\s*([0-9a-f]{4})\s+\d+ op(\d+) ([^;]*);\s*([0-9a-f]+)', re.M)

def rows(text):
    return [(int(m.group(2)), re.sub(r'\s+', '', m.group(3)), m.group(4)) for m in ROW.finditer(text)]

def ours(entry):
    w = tempfile.mkdtemp(prefix='texvary_')
    cso = os.path.join(w, 'x.cso')
    subprocess.run([DXC, '-nologo', '-T', 'ps_6_0', '-E', entry, '-Fo', cso, os.path.join(ORC, 'texvary_ps.hlsl')], check=True, capture_output=True)
    r = subprocess.run([AGX3CC, '--stage', 'ps', '-o', w, '--name', 'x', cso], capture_output=True, text=True)
    if r.returncode:
        raise AssertionError(r.stdout + r.stderr)
    d = subprocess.run([DISPY, os.path.join(HERE, '..', 'disbin.py'), os.path.join(w, 'x.code.bin')], capture_output=True, text=True, check=True).stdout
    return rows(d), r.stdout

def apple(v):
    return rows(open(os.path.join(ORC, 'fs_%s.dis' % v)).read())

def prologue(lst):
    """the coordinate interpolation: itrcoords, rcp, the f32interp of cf1 and cf2 (bytes)"""
    out = [x for x in lst if x[0] in (2550, 3664, 2559)][:4]
    return [b for _, _, b in out]

def cfs(lst):
    """after the coordinate: (kind, cf) of every interpolant read; kind flat = ldcfr, smooth = f32interp followed by an f32mul of the same cf, noperspective = f32interp alone"""
    body = [x for x in lst if x[0] in (2559, 12704, 3248)]
    body = body[2:]                                     # the two coordinate f32interp
    mul = {o.split(',')[-1].lstrip('#') for i, o, _ in body if i == 3248}
    got = set()
    for i, o, _ in body:
        cf = o.split(',')[-1].lstrip('#')
        if i == 12704:
            got.add(('flat', int(cf, 16)))
        elif i == 2559:
            got.add(('smooth' if cf in mul else 'nop', int(cf, 16)))
    return sorted(got)

class TexVary(unittest.TestCase):
    def check(self, v, want_slots, same_bytes=True):
        lst, info = ours('ps_' + v)
        ref = apple(v)
        if same_bytes:
            self.assertEqual(prologue(lst), prologue(ref))
        else:                                           # m: Apple shares the rcp of W between the coordinate and the smooth colour (other registers): the cf of the coordinate only
            self.assertEqual([o.split(',')[-1] for i, o, _ in lst if i == 2559][:2], [o.split(',')[-1] for i, o, _ in ref if i == 2559][:2])
        self.assertEqual(cfs(lst), cfs(ref))
        slots = [int(m) for m in re.findall(r'^varying slot (\d+)', info, re.M)]
        self.assertEqual(slots, want_slots)            # the program's own varyings start after the template's coordinate (slots 1, 2)

    def test_textured_with_a_flat_float4(self):
        self.check('f', [3, 4, 5, 6])
        self.assertEqual(cfs(apple('f')), [('flat', 3), ('flat', 4), ('flat', 5), ('flat', 6)])

    def test_textured_with_a_noperspective_float2(self):
        self.check('n', [3, 4])
        self.assertEqual(cfs(apple('n')), [('nop', 3), ('nop', 4)])

    def test_textured_with_smooth_flat_and_noperspective(self):
        self.check('m', list(range(3, 13)), same_bytes=False)
        self.assertEqual(cfs(apple('m')), [('flat', c) for c in range(7, 11)] + [('nop', 11), ('nop', 12)] + [('smooth', c) for c in range(3, 7)])

if __name__ == '__main__':
    unittest.main()
