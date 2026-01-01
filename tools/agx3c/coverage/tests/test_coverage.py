# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Tests of the coverage pass (tools/agx3c/coverage).
    AGX3CC=<agx3cc> TEST_COV_BYTES=<test_cov_bytes> DXC=<dxc> AGX3C_BB_TOOL=<agx3mcasm.py> python3 -m pytest tools/agx3c/coverage/tests/test_coverage.py
Each fix is checked on bytes: the new instruction encodings against the corpus bytes of Apple-compiled shaders (test_cov_bytes: 20 / 20 rows), and the compiled shaders through
Apple's own decoder (the black box `dis`): every instruction decodes and the ids the fix is about are in the program. Skipped when a tool is absent."""
import os
import re
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.abspath(os.path.join(HERE, '..', '..', '..', '..')))
AGX3CC = os.environ.get('AGX3CC', './scratch/agx-cov-build/native/agx3cc')
BYTES = os.environ.get('TEST_COV_BYTES', './scratch/agx-cov-build/native/test_cov_bytes')
COV = os.environ.get('AGX3COV', './scratch/agx-cov-build/native/agx3cov')
DXC = os.environ.get('DXC', './scratch/agxdxil-build/dl-dxc/bin/dxc')
os.environ.setdefault('AGX3C_BB_TOOL', os.path.abspath(os.path.join(HERE, '..', '..', '..', 'agx3asm', 'agx3mcasm.py')))


def build(name, prof, extra=()):
    d = tempfile.mkdtemp()
    dx = os.path.join(d, name + '.dxbc')
    subprocess.run([DXC, '-T', prof, '-E', 'main', '-Fo', dx, os.path.join(HERE, 'hlsl', name + '.hlsl')], check=True, capture_output=True)
    r = subprocess.run([AGX3CC, *extra, '-o', d, dx], capture_output=True, text=True)
    code = os.path.join(d, name + '.code.bin')
    return r, (open(code, 'rb').read() if os.path.exists(code) else None)


def ids_of(code):
    from tools.agx3c.asm import blackbox as BB
    text = BB.disassemble(code)
    assert 'undecodable' not in text, text
    return set(int(m) for m in re.findall(r'\bop(\d+)\b', text)), text


@unittest.skipUnless(os.path.exists(AGX3CC) and os.path.exists(DXC), 'agx3cc / dxc not available')
class Coverage(unittest.TestCase):
    def test_new_encodings_equal_corpus_bytes(self):
        if not os.path.exists(BYTES):
            self.skipTest('test_cov_bytes not built')
        r = subprocess.run([BYTES, os.path.join(HERE, 'cov_rows.tsv')], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout)
        self.assertIn('rows 20 equal 20', r.stdout)

    def test_transcendentals_in_a_pixel_shader(self):
        r, code = build('t_math_ps', 'ps_6_0')
        self.assertEqual(r.returncode, 0, r.stderr)
        ids, _ = ids_of(code)
        self.assertTrue({3680, 3872, 1294, 2592} <= ids, sorted(ids))

    def test_int_minmax_is_compare_and_select(self):
        r, code = build('t_minmax_cs', 'cs_6_0', ['--compact-slots'])
        self.assertEqual(r.returncode, 0, r.stderr)
        ids, _ = ids_of(code)
        self.assertNotIn(12300, ids)            # the fused form has no hardware proof
        self.assertTrue({12297, 12290} <= ids, sorted(ids))   # isel_cmp + isel: the two hardware-proven forms

    def test_compute_constant_buffer_is_a_buffer_slot(self):
        r, code = build('t_cbv_cs', 'cs_6_0', ['--compact-slots'])
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn('nbuf 3', r.stdout)       # t5 -> slot 0, u2 -> slot 1, b3 -> slot 2 (declaration order)
        ids_of(code)

    def test_unwritten_varying_component_exports_zero(self):
        if not os.path.exists(COV):
            self.skipTest('agx3cov not built')
        d = tempfile.mkdtemp()
        dx, out = os.path.join(d, 'v.dxbc'), os.path.join(d, 'v.bin')
        subprocess.run([DXC, '-T', 'vs_6_0', '-E', 'main', '-Fo', dx, os.path.join(HERE, 'hlsl', 't_vs_f3.hlsl')], check=True, capture_output=True)
        r = subprocess.run([COV, 'vs', dx], capture_output=True, text=True, env=dict(os.environ, AGX3COV_OUT=out))
        self.assertTrue(r.stdout.startswith('PASS'), r.stdout)
        ids, text = ids_of(open(out, 'rb').read())
        self.assertIn(574, ids)                 # ldimm0: the undefined .w of the float3 varying
        self.assertEqual(text.count('op17766'), 8)   # the base's fixed output block: 8 exports, all present

    def test_sized_alu_source_in_an_address_is_a_refusal_not_an_abort(self):
        r, _ = build('t_pack_cs', 'cs_6_0', ['--compact-slots'])
        self.assertEqual(r.returncode, 1, (r.returncode, r.stderr))     # 1 = refusal; a signal would be negative, an assert prints "Assertion"
        self.assertNotIn('Assertion', r.stderr)
        self.assertIn('unsupported', r.stderr)


GG_CSATOM = '0x2000d3d'      # AGX3C_GG_CSATOM (1 << 25) on top of the default 0xd3d


@unittest.skipUnless(os.path.exists(AGX3CC) and os.path.exists(DXC), 'agx3cc / dxc not available')
class CsAtom(unittest.TestCase):
    """GG5SPEC A: compute atomics / barriers compile with the CSATOM bit and are refused without it; the listing has exactly the oracle ids."""

    def _pair(self, name, want):
        r, _ = build(name, 'cs_6_0', ['--compact-slots', '--gg', '0xd3d'])
        self.assertNotEqual(r.returncode, 0, 'the bit is clear: the 184 refusal must stay')
        self.assertIn('unsupported', r.stderr + r.stdout)
        r, code = build(name, 'cs_6_0', ['--compact-slots', '--gg', GG_CSATOM])
        self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
        ids, _ = ids_of(code)
        self.assertTrue(want <= ids, sorted(ids))

    def test_device_atomics_with_a_result(self):
        self._pair('t_atomret_cs', {10962, 10963, 10915})

    def test_threadgroup_atomics_with_a_result(self):
        self._pair('t_tgatom_cs', {12668, 12669})

    def test_device_barrier(self):
        self._pair('t_devbar_cs', {466})


if __name__ == '__main__':
    unittest.main()
