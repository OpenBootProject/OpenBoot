# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""P9HANG round 25 (text on our GPU): partial colour write masks with and without blending, and the R16_UINT / R16_SINT / R8G8_UINT vertex fetch forms, against the sequences of
Apple's G17X compiler (agxoracle on the M1: nb_rgb / nb_gba / nb_g / nb_a, bl_premul_rgb / bl_premul_a, v_ushortbits / v_uchar2bits).
    AGX3CC=<agx3cc> python3 -m pytest tools/agx3c/native/tests/test_text25.py
SKIP without agx3cc / the 169 shader dumps (pixel tests) / dxc (vertex test)."""
import os
import re
import subprocess
import tempfile
import unittest

AGX3CC = os.environ.get('AGX3CC', '')
DUMP = os.environ.get('AGX_TEXT_DUMP', './scratch/h-artifacts/m2/agx-int-169-hw/run/shaderdump169')
DXC = os.environ.get('AGX_DXC', './scratch/agxdxil-build/dl-dxc/bin/dxc')
DISBIN = os.path.join(os.path.dirname(__file__), '..', '..', 'capg', 'disbin.py')
DISPY = os.environ.get('AGXORACLE_DISPY', './scratch/agxmetal-g17x/emu/uv/bin/python')
PS = '01850e55178fff8d'          # a plain colour pixel shader (round 21a)
PREMUL = 'add,one,inv_src_alpha,add,one,inv_src_alpha'


def ps(*args):
    out = tempfile.mkdtemp(prefix='t25')
    r = subprocess.run([AGX3CC, os.path.join(DUMP, PS + '.ps.dxil'), '--io-by-semantic', '--listing', '--rt-format', 'bgra8_unorm', *args, '-o', out], capture_output=True, text=True)
    lst = os.path.join(out, PS + '.ps.s')
    ops = [l.split()[0] + ' ' + l.split(None, 1)[1] if ' ' in l else l for l in open(lst).read().splitlines() if l.startswith('op')] if os.path.exists(lst) else []
    return r.returncode, ops, r.stderr


def tail(ops):
    return [o for o in ops if re.match(r'op(10245|10246|14764|1396[3]|13971) ', o)]


@unittest.skipUnless(os.path.exists(AGX3CC) and os.path.isdir(DUMP), 'agx3cc / the 169 shader dumps not available')
class Masks(unittest.TestCase):
    def test_rgb_without_blending_is_a_pair_a_single_and_the_full_store_0x70(self):
        rc, ops, err = ps('--write-mask', '7')
        self.assertEqual(rc, 0, err)
        t = tail(ops)
        self.assertTrue(t[0].startswith('op10246 R') and 'L, #0x0, #0x4' in t[0], t)      # r, g packed into the low half
        self.assertTrue(t[1].startswith('op10245 R') and 'H, #0x0, #0x4' in t[1], t)      # b into the high half
        self.assertEqual(t[2:4], ['op14764 #0x0, #0x1, #0x200', 'op14764 #0x0, #0x2, #0xc'])
        self.assertRegex(t[4], r'^op13971 R\d+, #0x10, #0x70, ')                           # oracle nb_rgb

    def test_one_channel_masks_store_the_half_with_the_d3d_bit(self):
        for wm, imm in (('2', '#0x20'), ('8', '#0x80'), ('1', '#0x10')):                 # oracle nb_g (#0x20), nb_a (#0x80)
            rc, ops, err = ps('--write-mask', wm)
            self.assertEqual(rc, 0, err)
            self.assertRegex(tail(ops)[-1], r'^op13963 R\d+L, #0x10, %s, ' % imm)

    def test_gba_is_compacted(self):
        rc, ops, err = ps('--write-mask', '14')
        self.assertEqual(rc, 0, err)
        self.assertRegex(tail(ops)[-1], r'^op13971 R\d+, #0x10, #0xe0, ')                  # oracle nb_gba

    def test_premultiplied_rgb_reads_the_tile_blends_three_channels_and_waits_4(self):
        rc, ops, err = ps('--write-mask', '7', '--blend', PREMUL)
        self.assertEqual(rc, 0, err)
        self.assertTrue(any(o.startswith('op12999 ') for o in ops))                        # the tile read
        self.assertEqual(sum(o.startswith('op2212 ') for o in ops), 3)                     # three fma: r, g, b (alpha is not blended: oracle bl_premul_rgb)
        t = tail(ops)
        self.assertEqual(t[-2], 'op14764 #0x0, #0x2, #0x4')
        self.assertRegex(t[-1], r'^op13971 R\d+, #0x10, #0x70, ')

    def test_premultiplied_alpha_only(self):
        rc, ops, err = ps('--write-mask', '8', '--blend', PREMUL)
        self.assertEqual(rc, 0, err)
        self.assertEqual(sum(o.startswith('op2212 ') for o in ops), 1)
        self.assertRegex(tail(ops)[-1], r'^op13963 R\d+L, #0x10, #0x80, ')                 # oracle bl_premul_a

    def test_full_mask_is_unchanged(self):
        self.assertEqual(ps('--blend', PREMUL)[1], ps('--write-mask', '15', '--blend', PREMUL)[1])


VS = '''struct VI { float2 pos : SV_Position; uint st : shadingType; uint2 rs : renditionScale; int2 p : position; };
struct VO { float4 pos : SV_Position; float4 c : COLOR; };
VO main(VI i) { VO o; o.pos = float4(i.pos + float2(i.p), 0, 1); o.c = float4(float(i.st), float(i.rs.x), float(i.rs.y), 1); return o; }
'''


@unittest.skipUnless(os.path.exists(AGX3CC) and os.path.exists(DXC) and os.path.exists(DISPY), 'agx3cc / dxc / the agx3 decoder not available')
class Fetch(unittest.TestCase):
    def test_terminal_instance_layout_r16_uint_and_r8g8_uint(self):
        d = tempfile.mkdtemp(prefix='t25v')
        open(os.path.join(d, 'v.hlsl'), 'w').write(VS)
        subprocess.run([DXC, '-nologo', '-T', 'vs_6_0', '-E', 'main', '-Fo', os.path.join(d, 'v.dxil'), os.path.join(d, 'v.hlsl')], check=True, capture_output=True)
        r = subprocess.run([AGX3CC, os.path.join(d, 'v.dxil'), '--io-by-semantic', '--vgen', '8', '--vslot1', 'e,8,1', '--vattr', '0,0,2,0', '--vattr', '1,0,1,19', '--vattr', '2,2,2,21',
                            '--vattr', '3,4,2,12', '--vvary', '1.0', '--vvary', '1.1', '--vvary', '1.2', '--vvary', '1.3', '-o', d], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        dis = subprocess.run([DISPY, DISBIN, os.path.join(d, 'v.code.bin')], capture_output=True, text=True).stdout
        self.assertEqual(len(re.findall(r'op13525 R\d+L, #0x800000, #0x20000811', dis)), 2, dis)  # R16_UINT and R8G8_UINT: one 16-bit load each (oracle: #0x20000811)
        self.assertRegex(dis, r'op11084 R\d+, #0x80000020, R\d+L, #0x10')                  # R16_UINT: the zero-extended half, first unpack waits for the fetch
        self.assertRegex(dis, r'op445 R\d+, #0x20, R\d+L, #0x10, #0xff')                    # R8G8_UINT byte 0
        self.assertRegex(dis, r'op17168 R\d+, #0x20, #0x0, R\d+L, #0x20, #0x8, #0x8')       # R8G8_UINT byte 1


if __name__ == '__main__':
    unittest.main()
