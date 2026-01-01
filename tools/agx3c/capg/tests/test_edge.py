# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""CAPTURE-G-COMPILER 19: the Edge / ANGLE shader features against Apple's programs (oracle listings in tests/s19e_oracle).  Each test compiles a probe of tools/dxbcfe/shaders/edge with
our compiler (DXC SM6.0 -> agx3cc), decodes the program with Apple's decoder (capg/disbin.py) and checks the frame Apple's G17X compiler emits for the same construct:
  depth output: the coverage half (rld SR_INSTVAL, op11089 #0x420, op11095 #0x410), op12716 #0xff00, copies U1 (depth) / U0, pixwait #0 #1, op622 `#wait, U0/8, #0x100010`, pixrel #0 #1 (#0x201 without colour)
  render targets 1..8: lstcol offsets 4 t, highest first, and the pixel-order waits / releases of the oracle mrt2 / mrt3 / mrt5 / mrt8 programs
  derivatives: op1100 / op1132; discard in control flow: one frame at the top level; SampleBias / SampleGrad: op15677 #0x21e884 / op15693 / op15677 #0x21ea84 U0/32; blending: op12991 / op13015.
  AGX3_OUT=<native build> DXC=<dxc> python3 -m pytest tools/agx3c/capg/tests/test_edge.py"""
import os, re, subprocess, tempfile, unittest
HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.environ.get('AGX3_OUT', './scratch/agx-edgec-build/native')
AGX3CC = os.environ.get('AGX3CC', OUT + '/agx3cc')
DXC = os.environ.get('DXC', './scratch/agxdxil-build/dl-dxc/bin/dxc')
DISPY = os.environ.get('AGXORACLE_DISPY', './scratch/agxmetal-g17x/emu/uv/bin/python')
EDGE = os.path.join(HERE, '..', '..', '..', 'dxbcfe', 'shaders')

def compile_ps(src, entry, *opts):
    w = tempfile.mkdtemp(prefix='edge_')
    cso = os.path.join(w, 'x.cso')
    subprocess.run([DXC, '-nologo', '-T', 'ps_6_0', '-E', entry, '-Fo', cso, os.path.join(EDGE, src)], check=True, capture_output=True)
    r = subprocess.run([AGX3CC, '--stage', 'ps', *opts, '-o', w, '--name', 'x', cso], capture_output=True, text=True)
    if r.returncode:
        raise AssertionError(r.stdout + r.stderr)
    d = subprocess.run([DISPY, os.path.join(HERE, '..', 'disbin.py'), os.path.join(w, 'x.code.bin')], capture_output=True, text=True, check=True).stdout
    return [re.sub(r'\s+', '', m.group(2)) and (int(m.group(1)), re.sub(r'\s+', '', m.group(2))) for m in re.finditer(r'^\s*[0-9a-f]{4}\s+\d+ op(\d+) ([^;]*)', d, re.M)], r.stdout

def seq(lst, ids):
    return [(i, o) for i, o in lst if i in ids]

class Edge(unittest.TestCase):
    def test_depth_frame_is_apples(self):
        lst, info = compile_ps('edge/clear_ps.hlsl', 'ps_clear_f1')
        self.assertIn('ps_depth_out 1', info)
        ids = [i for i, _ in lst]
        k = ids.index(622)
        frame = [i for i in ids if i in (14981, 11089, 11095, 12716, 622)]
        self.assertEqual(frame, [14981, 11089, 11095, 12716, 622])
        self.assertTrue(any(o.startswith('R') and o.endswith(',#0x20,#0xff00') for i, o in lst if i == 12716))
        self.assertTrue(re.fullmatch(r'#0x[0-9a-f]000000,U0/8,#0x100010', lst[k][1]), lst[k][1])
        self.assertEqual(lst[k + 1], (14763, '#0x0,#0x1'))
        self.assertEqual(lst[k - 1], (14764, '#0x0,#0x0,#0x1'))
        self.assertEqual(sorted(o.split(',')[0] for i, o in lst[k - 6:k - 1] if i == 612), ['U0/4', 'U1/4'])
        self.assertEqual([i for i, _ in lst[-4:]], [14764, 13971, 14763, 706])
        self.assertEqual((lst[-4], lst[-2]), ((14764, '#0x0,#0x2,#0xc'), (14763, '#0x0,#0x20c')))

    def test_depth_only_ends_with_pixrel_0x201(self):
        lst, _ = compile_ps('edge/clear_ps.hlsl', 'ps_clear_depth')
        self.assertEqual([i for i, _ in lst][-3:], [622, 14763, 706])
        self.assertEqual(lst[-2], (14763, '#0x0,#0x201'))

    def test_depth_dropped_without_a_depth_target(self):
        lst, info = compile_ps('edge/clear_ps.hlsl', 'ps_clear_f1', '--no-depth-out')
        self.assertNotIn(622, [i for i, _ in lst])
        self.assertNotIn('ps_depth_out', info)

    def test_eight_targets_waits_of_the_oracle(self):
        lst, _ = compile_ps('edge/clear_ps.hlsl', 'ps_clear_f8')
        tail = [(i, o) for i, o in lst if i in (13971, 14764, 14763)][-15:]
        got = [(i, o.split(',')[3] if i == 13971 else o) for i, o in tail]
        want = [(14764, '#0x0,#0x2,#0xc')] + [(13971, '#0x%x' % (4 * t)) for t in (7, 6, 5, 4, 3)] + [(14764, '#0x0,#0x2,#0xc0'), (13971, '#0x8'), (14763, '#0x0,#0xc0'),
               (14764, '#0x0,#0x2,#0x30'), (13971, '#0x4'), (14763, '#0x0,#0x30'), (13971, '#0x0'), (14763, '#0x0,#0x20c')]
        self.assertEqual(got[-len(want):], want)

    def test_derivatives(self):
        lst, _ = compile_ps('edge/deriv_ps.hlsl', 'ps_ddfine')
        ids = [i for i, _ in lst]
        self.assertEqual(ids.count(1100), 2)
        self.assertEqual(ids.count(1132), 2)

    def test_discard_in_control_flow_is_one_top_level_frame(self):
        for e in ('ps_discard_if', 'ps_discard_cb', 'ps_discard_else'):
            lst, _ = compile_ps('edge/discard_ps.hlsl', e)
            ids = [i for i, _ in lst]
            self.assertEqual(ids.count(14347), 1, e)
            k = ids.index(14347)
            self.assertIn((612, lst[k - 3][1] if ids[k - 3] == 612 else lst[k - 2][1]), lst[k - 3:k], e)    # copy U0 <- M, [pixwait #1 #0x200 when none came earlier], pixwait #0 #1: Apple's ps_discard_if / _cb
            self.assertTrue(any(i == 612 and o.startswith('U0/4') for i, o in lst[k - 3:k]), e)
            self.assertIn(10713, ids[:k], e)                                       # the coverage half's select (Apple: op10713 / op10717 if-converted)
            self.assertEqual(lst[k - 1], (14764, '#0x0,#0x0,#0x1'), e)
            self.assertEqual(lst[k + 1], (14763, '#0x0,#0x1'), e)

    def test_bias_and_grad_forms(self):
        lst, _ = compile_ps('edge/samp_ps.hlsl', 'ps_bias')
        self.assertTrue(any(i == 15677 and o.split(',')[2:4] == ['#0x21e884', '#0xfe0'] for i, o in lst))
        lst, _ = compile_ps('edge/samp_ps.hlsl', 'ps_biascb')
        self.assertTrue(any(i == 15693 and o.split(',')[2:4] == ['#0x21e884', 'U3/2'] for i, o in lst))
        self.assertTrue(any(i == 14741 and o.startswith('U3/4') and '#0x102' in o for i, o in lst))
        lst, _ = compile_ps('edge/samp_ps.hlsl', 'ps_grad')
        s = [o for i, o in lst if i == 15677]
        self.assertTrue(s and s[0].split(',')[2] == '#0x21ea84' and s[0].split(',')[11] == 'U0/32', s)
        self.assertEqual(sorted(o.split(',')[0] for i, o in lst if i == 612), ['U0/4', 'U1/4', 'U4/4', 'U5/4', 'U6/4', 'U7/4'])

    def test_blend_formats_read_the_tile_as_apple(self):
        for fmt, op in (('r8_unorm', 12991), ('rg8_unorm', 12991), ('rgba16_float', 13015)):
            lst, _ = compile_ps('quad_ps.hlsl', 'main', '--rt-format', fmt, '--blend', 'add,src_alpha,inv_src_alpha,add,one,inv_src_alpha')
            ids = [i for i, _ in lst]
            self.assertIn(op, ids, fmt)
            self.assertEqual([o for i, o in lst if i == 14764][-1], '#0x0,#0x2,#0x4', fmt)

if __name__ == '__main__':
    unittest.main()
