# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""P9HANG round 21a (text in DM3): the pixel shaders of the 169 text paths compile.
    AGX3CC=<agx3cc> python3 -m pytest tools/agx3c/native/tests/test_text21a.py
Inputs: the AGXUMD_SHADERDUMP files of run 169 (D2D's glyph shaders with a Buffer<uint> Load, Windows Terminal's AtlasEngine pixel shader, a plain colour shader); SKIP without them."""
import os
import subprocess
import tempfile
import unittest

AGX3CC = os.environ.get('AGX3CC', '')
DUMP = os.environ.get('AGX_TEXT_DUMP', './scratch/h-artifacts/m2/agx-int-169-hw/run/shaderdump169')
OK = os.path.exists(AGX3CC) and os.path.isdir(DUMP)


def cc(name, *args):
    out = tempfile.mkdtemp(prefix='t21a')
    r = subprocess.run([AGX3CC, os.path.join(DUMP, name + '.ps.dxil'), '--io-by-semantic', '--listing', *args, '-o', out], capture_output=True, text=True)
    lst = os.path.join(out, name + '.ps.s')
    return r.returncode, (open(lst).read() if os.path.exists(lst) else ''), r.stderr


@unittest.skipUnless(OK, 'agx3cc / the 169 shader dumps not available')
class Text21a(unittest.TestCase):
    def test_buffer_loads_are_2d_loads_of_4096_wide_rows(self):
        for h in ('09cb4306ce80566e', 'f52365b346a98601', 'f092f27382909620'):
            rc, s, err = cc(h, '--rt-format', 'bgra8_unorm')
            self.assertEqual(rc, 0, err)
            self.assertIn('#0xfff', s)                      # x = i & 4095 (Apple: op465 with a driver mask)
            self.assertIn('#0xc, #0x20', s)                 # y = i >> 12 (op17165; Apple: op17219)
            self.assertIn('op16349', s)                     # the one-channel 2-D Load of the index texel

    def test_atlas_engine_dual_source_shader_compiles(self):
        for b in ([], ['--blend', 'add,one,inv_src1_color,add,one,inv_src1_alpha']):
            rc, s, err = cc('01096be94589360c', '--rt-format', 'bgra8_unorm', *b)
            self.assertEqual(rc, 0, err)                    # was: internal: copy of a value without a descriptor (an undefined phi source)

    def test_a8_target_stores_alpha_through_the_r8_epilogue(self):
        rc8, s8, _ = cc('01850e55178fff8d', '--rt-format', 'r8_unorm')
        rca, sa, err = cc('01850e55178fff8d', '--rt-format', 'a8_unorm')
        self.assertEqual((rc8, rca), (0, 0), err)
        self.assertIn('op13963 R0L, #0x10, #0x10', sa)      # the r8 store
        self.assertNotEqual(s8, sa)                         # r8 stores red, a8 the fourth component
        rc, sb, err = cc('01850e55178fff8d', '--rt-format', 'a8_unorm', '--blend', 'add,src_alpha,inv_src_alpha,add,one,inv_src_alpha')
        self.assertEqual(rc, 0, err)
        self.assertIn('op14432', sb)                        # the destination (the stored alpha) is read: alpha equation ONE / INV_SRC_ALPHA


if __name__ == '__main__':
    unittest.main()
