# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Native path tests (item 4): the five shaders' bytes from agx3cc equal the Python + black box reference bytes (ref_all.py), and the interpreter checks of the existing tests (test_gaps_vertex_id,
test_gaps_texture) pass on the DISASSEMBLY OF THE NATIVE BYTES (not on the listing of the Python driver).
    AGX3CC=<agx3cc> AGX3C_BIN=<agx3c> DXILFE_BE=<dxilfe-be> python3 -m pytest tools/agx3c/native/tests/test_native.py
Skipped when the tools are absent."""
import os
import random
import struct
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..', '..')))
AGX3CC = os.environ.get('AGX3CC', '')
OK = os.path.exists(AGX3CC) and os.path.exists(os.environ.get('AGX3C_BIN', '')) and os.path.exists(os.environ.get('DXILFE_BE', './scratch/dxil-fe-wt/build/dxilfe-be'))


def lines_of(code, tex_template=0):
    """the disassembly of the native bytes. A texture program starts with the captured template (tex_template bytes: staging + the 22-byte sample, which `dis` cannot decode in place, E21.5):
    its text is the capture's (frag/tmpl.py), the bytes after it are disassembled."""
    from tools.agx3c.asm import blackbox as BB
    from tools.agx3c.frag import tmpl as T
    out = []
    if tex_template:
        sn, main_cap, ins = T._cap_instrs(T.TEX_ITEM)
        npre = [k for k, x in enumerate(ins) if x is None][0]
        assert code[:tex_template] == main_cap[:tex_template]
        out = [x[0] for x in ins[:npre]] + [T.SMP_TEXT]
        code = code[tex_template:]
    for ln in BB.disassemble(code).splitlines():
        t = ln.split(';')[0].strip()
        if t:
            out.append(t)
    return out


@unittest.skipUnless(OK, 'agx3cc / agx3c / dxilfe-be not available')
class Native(unittest.TestCase):
    def test_five_shaders_equal_reference(self):
        from tools.agx3c.native import ref_all
        d = tempfile.mkdtemp()
        ref_all.build_ref(d + '/ref')
        ref_all.run_native(d + '/nat', AGX3CC)
        self.assertEqual(ref_all.compare(d + '/ref', d + '/nat'), 0)

    def compile(self, name, inp, args):
        d = tempfile.mkdtemp()
        subprocess.run([AGX3CC, inp, '-o', d, '--name', name] + args, check=True, capture_output=True)
        return open(os.path.join(d, name + '.code.bin'), 'rb').read()

    def test_triangle_from_native_bytes(self):
        from tools.agx3c.interp import fp, textasm, ops  # noqa: F401
        from tools.agx3c.interp import vert as VI
        code = self.compile('m2_vs', './scratch/agxumd-m2-wt/win/gpu/agxumd/m2/m2_vs.dxil', ['--vout', '1=0'])
        lines = lines_of(code)
        want = [[-0.4, -0.4, 0.5, 1.0], [0.4, -0.4, 0.5, 1.0], [0.0, 0.4, 0.5, 1.0]]
        for first in (0, 5):
            m = VI.VertMachine(textasm.load(lines), [first, first + 1, first + 2], 0x10000, bytes(16))
            m.U[8] = first
            m.run()
            for l in range(3):
                for j in range(4):
                    self.assertAlmostEqual(fp.b2f(m.outputs[l][j]), want[l][j], places=5)
                self.assertEqual([fp.b2f(m.outputs[l][i]) for i in range(4, 8)], [0.0, 0.5, 1.0, 1.0])

    def test_mvp_from_native_bytes(self):
        from tools.agx3c.interp import fp, textasm, ops  # noqa: F401
        from tools.agx3c.interp import vert as VI
        code = self.compile('vs_cbuffer', './scratch/dxil-fe-wt/tools/dxilfe/shaders/vs_cbuffer.cso', ['--vs-base', 'col_uv', '--vin', '0=0', '--vin', '1=2', '--vout', '2=0', '--vout', '1=1', '--fetch'])
        lines = lines_of(code)
        rnd = random.Random(3)
        for _ in range(8):
            cb = [round(rnd.uniform(-2, 2), 3) for _ in range(20)]
            vb = [round(rnd.uniform(-2, 2), 3) for _ in range(36)]
            m = VI.VertMachine(textasm.load(lines), [0, 1, 2], 0x10000, b''.join(struct.pack('<f', x) for x in vb))
            m.mem.map(0x20000, 80)[:] = b''.join(struct.pack('<f', x) for x in cb)
            m.U[2], m.U[3] = 0x20000, 0
            m.run()
            for lane in range(3):
                p = vb[12 * lane:12 * lane + 3] + [1.0]
                for i in range(4):
                    want = sum(cb[4 * j + i] * p[j] for j in range(4))
                    self.assertAlmostEqual(fp.b2f(m.outputs[lane][i]), want, delta=1e-4)

    def test_sample_times_colour_from_native_bytes(self):
        from tools.agx3c.interp import fp, ops  # noqa: F401
        from tools.agx3c.interp import frag as FR
        from tools.agx3c.frag import glsl_eval as G
        code = self.compile('ps_textured', './scratch/dxil-fe-wt/tools/dxilfe/shaders/ps_textured.cso', [])
        lines = lines_of(code, 84)
        texfn = lambda u, v: (G.f32(u * 0.5 + 0.125), G.f32(v * 0.25 + 0.25), G.f32((u + v) * 0.5), G.f32(0.75))
        rnd = random.Random(5)
        for it in range(4):
            n = 16
            uv = [(round(rnd.uniform(0, 1), 3), round(rnd.uniform(0, 1), 3)) for _ in range(n)]
            col = [[round(rnd.uniform(0, 1), 3) for _ in range(4)] for _ in range(n)]
            iw = [[1.0, 0.5, 0.25, 2.0][i % 4] for i in range(n)]
            coef = {1: [fp.f2b(G.f32(uv[i][0] * iw[i])) for i in range(n)], 2: [fp.f2b(G.f32(uv[i][1] * iw[i])) for i in range(n)]}
            for c in range(4):
                coef[3 + c] = [fp.f2b(G.f32(col[i][c] * iw[i])) for i in range(n)]
            m = FR.run(lines, list(range(n)), [5] * n, [fp.f2b(w) for w in iw], coef, None, {}, texfn=texfn)
            for i in range(n):
                t = texfn(G.f32(uv[i][0]), G.f32(uv[i][1]))
                want = [G.f32(t[k] * col[i][k]) for k in range(4)]
                pp = m.prepack[i]
                got = list(pp.get('lo', (0, 0))) + list(pp.get('hi', (0, 0)))
                for k in range(4):
                    self.assertAlmostEqual(got[k], want[k], delta=1e-5)
                self.assertFalse(m.violations)


if __name__ == '__main__':
    unittest.main()
