# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""gaps item 1: the m2_vs listing (DXIL SV_VertexID shader, no vertex buffer) in the host interpreter: three vertices give the triangle of the HLSL source.
Needs the build products of tools/dxilfe and of `make -C tools/agx3c be` (AGX3C_BIN), skipped otherwise. Also a first-vertex case (vertex ids 5, 6, 7 with U8 = 5 give the same triangle)."""
import os
import struct
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..')))
M2_DXIL = os.environ.get('M2_VS_DXIL', './scratch/agxumd-m2-wt/win/gpu/agxumd/m2/m2_vs.dxil')
DXILFE = os.environ.get('DXILFE', './scratch/dxil-fe-wt/build/dxilfe')
AGX3C = os.environ.get('AGX3C_BIN', '')


@unittest.skipUnless(os.path.exists(M2_DXIL) and os.path.exists(DXILFE) and os.path.exists(AGX3C), 'dxilfe / agx3c / m2_vs.dxil not built')
class VertexId(unittest.TestCase):
    def listing(self):
        from tools.agx3c.frag import dxil_vs
        d = tempfile.mkdtemp()
        res = dxil_vs.run(M2_DXIL, d, 'm2_vs', vout={1: 0})
        self.assertEqual(res['validator_findings'], [])
        return [l.split(';')[0].strip() for l in open(os.path.join(d, 'm2_vs.vs.s')) if l.split(';')[0].strip()]

    def run_vs(self, lines, first):
        from tools.agx3c.interp import fp
        from tools.agx3c.interp import vert as VI
        from tools.agx3c.interp import textasm, ops  # noqa: F401  (ops registers the compute subset)
        prog = textasm.load(lines)
        m = VI.VertMachine(prog, [first, first + 1, first + 2], 0x10000, bytes(16))
        m.U[8] = first
        m.run()
        return [[fp.b2f(m.outputs[l][i]) for i in range(8)] for l in range(3)]

    def test_triangle(self):
        lines = self.listing()
        want = [[-0.4, -0.4, 0.5, 1.0], [0.4, -0.4, 0.5, 1.0], [0.0, 0.4, 0.5, 1.0]]
        for first in (0, 5):
            got = self.run_vs(lines, first)
            for l in range(3):
                for j in range(4):
                    self.assertAlmostEqual(got[l][j], want[l][j], places=5, msg='first=%d lane %d comp %d' % (first, l, j))
                self.assertEqual(got[l][4:8], [0.0, 0.5, 1.0, 1.0])




@unittest.skipUnless(os.path.exists(DXILFE) and os.path.exists(AGX3C), 'dxilfe / agx3c not built')
class ConstantBuffer(unittest.TestCase):
    """gaps item 2: vs_cbuffer (cbuffer float4x4 mvp + float4 tint, DXIL) in the host interpreter: root CBV b0 = the VA in U2/8 (agx3_binding.h)."""
    CSO = os.environ.get('VS_CBUFFER_CSO', './scratch/dxil-fe-wt/tools/dxilfe/shaders/vs_cbuffer.cso')

    def test_mvp(self):
        import random
        from tools.agx3c.frag import dxil_vs
        from tools.agx3c.interp import fp, textasm, ops  # noqa: F401
        from tools.agx3c.interp import vert as VI
        d = tempfile.mkdtemp()
        res = dxil_vs.run(self.CSO, d, 'vs_cbuffer', base_item='code/4e5e44df53aa4cdc', vin={0: 0, 1: 2}, vout={2: 0, 1: 1}, fetch=True)
        self.assertEqual(res['validator_findings'], [])
        lines = [l.split(';')[0].strip() for l in open(os.path.join(d, 'vs_cbuffer.vs.s')) if l.split(';')[0].strip()]
        rnd = random.Random(3)
        for _ in range(8):
            cb = [round(rnd.uniform(-2, 2), 3) for _ in range(20)]       # 4 columns (vec4) + tint
            vb = [round(rnd.uniform(-2, 2), 3) for _ in range(36)]        # 3 vertices x 12 floats (pos4 col4 uv2 pad2)
            m = VI.VertMachine(textasm.load(lines), [0, 1, 2], 0x10000, b''.join(struct.pack('<f', x) for x in vb))
            m.mem.map(0x20000, 80)[:] = b''.join(struct.pack('<f', x) for x in cb)
            m.U[2], m.U[3] = 0x20000, 0
            m.run()
            f32 = lambda x: struct.unpack('<f', struct.pack('<f', x))[0]
            for lane in range(3):
                p = vb[12 * lane:12 * lane + 3] + [1.0]
                for i in range(4):
                    want = sum(cb[4 * j + i] * p[j] for j in range(4))
                    got = fp.b2f(m.outputs[lane][i])
                    self.assertAlmostEqual(got, want, delta=1e-4, msg='lane %d out %d' % (lane, i))
                for i in range(4):
                    self.assertEqual(m.outputs[lane][6 + i], struct.unpack('<I', struct.pack('<f', cb[16 + i]))[0], 'tint %d' % i)
                self.assertEqual(fp.b2f(m.outputs[lane][4]), f32(vb[12 * lane + 8]))
                self.assertEqual(fp.b2f(m.outputs[lane][5]), f32(vb[12 * lane + 9]))


@unittest.skipUnless(os.path.exists(AGX3C), 'agx3c not built')
class InstanceAndBase(unittest.TestCase):
    """gaps item 1: SR_INSTID (zero based), first vertex U8, base instance U9, as NIR's system values: VertexIndex = SR_VERTEXID, InstanceIndex = SR_INSTID + base_instance."""
    SRC = '''#version 460
layout(location = 0) out vec4 c;
void main() {
    gl_Position = vec4(float(gl_VertexIndex), float(gl_InstanceIndex), 0.0, 1.0);
    c = vec4(float(gl_VertexIndex - gl_BaseVertex), float(gl_InstanceIndex - gl_BaseInstance), 0.0, 1.0);
}
'''

    def test_draw_parameters(self):
        from tools.agx3c.frag import dxil_vs
        from tools.agx3c.interp import fp, textasm, ops  # noqa: F401
        from tools.agx3c.interp import vert as VI
        d = tempfile.mkdtemp()
        src = os.path.join(d, 'ip.vert')
        open(src, 'w').write(self.SRC)
        res = dxil_vs.run(src, d, 'ip', vout={0: 0})
        self.assertEqual(res['validator_findings'], [])
        lines = [l.split(';')[0].strip() for l in open(os.path.join(d, 'ip.vs.s')) if l.split(';')[0].strip()]
        self.assertTrue(any('SR_INSTID' in l for l in lines) and any('SR_VERTEXID' in l for l in lines))
        m = VI.VertMachine(textasm.load(lines), [5, 6, 7], 0x10000, bytes(16))
        m.iids = [0, 1, 0]
        m.U[8], m.U[9] = 5, 2
        m.run()
        for lane, (vid, iid) in enumerate([(5, 0), (6, 1), (7, 0)]):
            self.assertEqual(fp.b2f(m.outputs[lane][0]), float(vid))
            self.assertEqual(fp.b2f(m.outputs[lane][1]), float(iid + 2))
            self.assertEqual(fp.b2f(m.outputs[lane][4]), float(vid - 5))
            self.assertEqual(fp.b2f(m.outputs[lane][5]), float(iid))


if __name__ == '__main__':
    unittest.main()
