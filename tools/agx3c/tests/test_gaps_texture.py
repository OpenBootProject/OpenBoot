# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""gaps item 3: ps_textured (DXIL: Texture2D + SamplerState, sample * interpolated colour) through the back end on the captured texture template, in the host interpreter.
The texel function is the test's (the descriptors are the hardware's); interpolated uv takes slots 1, 2, the colour slots 3..6 (agx3_binding.h)."""
import os
import random
import sys
import unittest

sys.path.insert(0, os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..')))
DXILFE = os.environ.get('DXILFE', './scratch/dxil-fe-wt/build/dxilfe')
CSO = os.environ.get('PS_TEXTURED_CSO', './scratch/dxil-fe-wt/tools/dxilfe/shaders/ps_textured.cso')
AGX3C = os.environ.get('AGX3C_BIN', '')


@unittest.skipUnless(os.path.exists(DXILFE) and os.path.exists(CSO) and os.path.exists(AGX3C), 'dxilfe / agx3c / ps_textured.cso not built')
class TexturedPixel(unittest.TestCase):
    def test_sample_times_colour(self):
        import tempfile
        from tools.agx3c.frag import dxil_ps
        from tools.agx3c.interp import fp, ops  # noqa: F401
        from tools.agx3c.interp import frag as FR
        from tools.agx3c.frag import glsl_eval as G
        res = dxil_ps.compile_ps_texture(CSO, tempfile.mkdtemp(), 'ps_textured')
        self.assertEqual([v['slot'] for v in res['varyings']], [3, 4, 5, 6])
        texfn = lambda u, v: (G.f32(u * 0.5 + 0.125), G.f32(v * 0.25 + 0.25), G.f32((u + v) * 0.5), G.f32(0.75))   # continuous: no wrap discontinuity under f32 rounding
        rnd = random.Random(5)
        for it in range(4):
            n = 16
            uv = [(round(rnd.uniform(0, 1), 3), round(rnd.uniform(0, 1), 3)) for _ in range(n)]
            col = [[round(rnd.uniform(0, 1), 3) for _ in range(4)] for _ in range(n)]
            iw = [[1.0, 0.5, 0.25, 2.0][i % 4] for i in range(n)]
            coef = {1: [fp.f2b(G.f32(uv[i][0] * iw[i])) for i in range(n)], 2: [fp.f2b(G.f32(uv[i][1] * iw[i])) for i in range(n)]}
            for c in range(4):
                coef[3 + c] = [fp.f2b(G.f32(col[i][c] * iw[i])) for i in range(n)]
            m = FR.run(res['lines'], list(range(n)), [5] * n, [fp.f2b(w) for w in iw], coef, None, {}, texfn=texfn)
            for i in range(n):
                t = texfn(G.f32(uv[i][0]), G.f32(uv[i][1]))
                want = [G.f32(t[k] * col[i][k]) for k in range(4)]
                pp = m.prepack[i]
                got = list(pp.get('lo', (0, 0))) + list(pp.get('hi', (0, 0)))
                for k in range(4):
                    self.assertAlmostEqual(got[k], want[k], delta=1e-5, msg='pixel %d comp %d' % (i, k))
                self.assertEqual(m.stores[i], 1)
                self.assertFalse(m.violations)


if __name__ == '__main__':
    unittest.main()
