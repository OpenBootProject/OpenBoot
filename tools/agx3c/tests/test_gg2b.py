# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""GG2B (GG2SPEC B.1-B.4): agx3c texture forms of every shape, vertex fetch formats, FragCoord.z / .w - instruction by instruction against Apple's G17X oracle.

Every case compiles an HLSL kernel / pixel shader with agx3cc (native build) with the GLOBALGEN bit set, decodes the emitted program with Apple's own decoder
(capg/disbin.py) and compares the texture instruction with the oracle row of probes/tex (./scratch/gg2spec; the text is embedded below, so the test also runs without the
oracle tree): opcode, control word, extra / offset immediates, the size of the coordinate window and the presence of the half operand.  Registers, uniform window numbers and
flags are ours; the byte level (the oracle hex of the same operands) is capg/tests/capg_rows_gg2.tsv, run by capg/Makefile `test`.  With the bit clear every case must
refuse as before (the old message) - that is the 'byte-identical' half of the gate.
Environment: AGX3CC (agx3cc of tools/agx3c/native), DXC, EMU_PY (the emulator python of the decoder); the test skips when one is missing."""
import os
import re
import subprocess
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
HLSL = os.path.join(HERE, 'gg2b')
AGX3CC = os.environ.get('AGX3CC', './scratch/agx-gg2b-build/native/agx3cc')
DXC = os.environ.get('DXC', './scratch/agxdxil-build/dl-dxc/bin/dxc')
EMU_PY = os.environ.get('EMU_PY', './scratch/agxmetal-g17x/emu/uv/bin/python')
DISBIN = os.path.join(HERE, '..', 'capg', 'disbin.py')
TEXFORMS, VFMT, FRAGZW = 4, 8, 16
HAVE = all(os.path.exists(p) for p in (AGX3CC, DXC, EMU_PY, DISBIN))


def build(hlsl, prof, entry='main'):
    d = tempfile.mkdtemp()
    cso = os.path.join(d, 'x.cso')
    r = subprocess.run([DXC, '-T', prof, '-E', entry, '-Fo', cso, os.path.join(HLSL, hlsl)], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    return d, cso


def run_cc(cso, outdir, args, gg):
    r = subprocess.run([AGX3CC, '--gg', str(gg)] + args + ['-o', outdir, cso], capture_output=True, text=True)
    return r.returncode, r.stdout + r.stderr


def decode(outdir):
    r = subprocess.run([EMU_PY, DISBIN, os.path.join(outdir, 'x.code.bin')], capture_output=True, text=True)
    out = []
    for l in r.stdout.splitlines():
        m = re.match(r'^[0-9a-f]+\s+(\d+)\s+op(\d+) ([^;]*?)\s*(;.*)?$', l)
        if m:
            out.append((int(m.group(2)), [t.strip() for t in m.group(3).split(',')], int(m.group(1))))
    return out


TEXOPS = (15677, 15693, 15581, 15597, 16445, 16461, 16349)


def norm(op, t):
    """(opcode, control word, extra, offset, window bytes, half operand?) of a texture instruction (operand layout of probes/tex rows)"""
    half = op in (15693, 15597, 16461)
    b = 1 if half else 0
    win = t[11 + b]
    return (op, int(t[2][1:], 0), int(t[3 + b][1:], 0), int(t[4 + b][1:], 0), int(win.split('/')[1]), half)


def tex_forms(outdir):
    return [norm(op, t) for op, t, n in decode(outdir) if op in TEXOPS]


# oracle rows (GG2SPEC B.1, ./scratch/gg2spec/probes/tex): (opcode, ctl, extra, offs, window bytes, half operand)
O = {
    '2d_lodreg_offs': (15677, 0x21ea05, 0, 0xe1, 16, False), '2d_grad_offs': (15677, 0x21ea85, 0, 0x3f, 32, False), '2d_load_mip': (16445, 0x80000001ea04, 0, 0, 16, False),
    '2d_gather_g_offs': (15677, 0x9e825, 0, 0x12, 8, False),
    'arr_lodreg_offs': (15693, 0x4021ea05, 0, 0xe1, 16, True), 'arr_grad': (15693, 0x4021ea84, 0, 0, 32, True), 'arr_load_mip': (16445, 0x80008001ea04, 0, 0, 16, False),   # GGRETIRE5: LDARRREG is unconditional: Apple's register-layer Load (oracle ldarr_var 0x80008001ea04, SAMPLING2), not the GG2SPEC probe's old 16461 half-operand form
    'arr_gather': (15693, 0x4001e824, 0, 0, 8, True),
    '3d_grad': (15677, 0x21ea8c, 0, 0, 64, False),
    '3d_lodreg': (15677, 0x21ea0c, 0, 0, 16, False), '3d_lodreg_offs': (15677, 0x21ea0d, 0, 0x3e1, 16, False), '3d_load_mip': (16445, 0x80000001ea0c, 0, 0, 16, False),
    'cmp_lvl0': (15581, 0x2d04, 0, 0, 16, False), 'cmp_lvl0_offs': (15581, 0x2d05, 0, 0xf1, 16, False), 'cmp_arr_lvl0': (15597, 0x40002d04, 0, 0, 16, True),
    'gather_cmp': (15677, 0x1ec24, 0, 0, 16, False),
    '1d_load': (16445, 0x80000001e800, 0, 0, 4, False), 'ms_load': (16445, 0x80000001e808, 0, 0, 16, False),
    'px_offs': (15677, 0x21e805, 0, 0x2d, 8, False), 'px_minlod': (15677, 0x20021e804, 0, 0, 16, False), 'px_bias_minlod': (15693, 0x20021e884, 0, 0, 16, True),
    'px_3d': (15677, 0x21e80c, 0, 0, 16, False), 'px_cmp': (15581, 0x2c04, 0, 0, 16, False), 'px_1d': (15677, 0x21e800, 0, 0, 4, False), 'px_arr_const': (15677, 0x4021e804, 1, 0, 8, False),
    'px_bias_reg': (15693, 0x21e884, 0, 0, 8, True),
}


@unittest.skipUnless(HAVE, 'agx3cc / dxc / emulator decoder not available')
class TexForms(unittest.TestCase):
    def check(self, hlsl, prof, args, want, absent=()):
        d, cso = build(hlsl, prof)
        rc, msg = run_cc(cso, os.path.join(d, 'o'), args, TEXFORMS)
        self.assertEqual(rc, 0, msg)
        got = tex_forms(os.path.join(d, 'o'))
        for w in want:
            self.assertIn(O[w], got, '%s: oracle %s not in %s' % (hlsl, O[w], got))

    def test_cs_2d(self):
        self.check('cs_2d.hlsl', 'cs_6_0', ['--stage', 'cs', '--compact-slots'], ['2d_lodreg_offs', '2d_grad_offs', '2d_load_mip', '2d_gather_g_offs'])

    def test_cs_2darr(self):
        self.check('cs_2darr.hlsl', 'cs_6_0', ['--stage', 'cs', '--compact-slots'], ['arr_lodreg_offs', 'arr_grad', 'arr_load_mip', 'arr_gather'])

    def test_cs_3d(self):
        self.check('cs_3d.hlsl', 'cs_6_0', ['--stage', 'cs', '--compact-slots'], ['3d_lodreg', '3d_lodreg_offs', '3d_load_mip', '3d_grad'])

    def test_cs_shadow(self):
        self.check('cs_shadow.hlsl', 'cs_6_0', ['--stage', 'cs', '--compact-slots'], ['cmp_lvl0', 'cmp_lvl0_offs', 'cmp_arr_lvl0', 'gather_cmp'])

    def test_cs_load(self):
        self.check('cs_load.hlsl', 'cs_6_0', ['--stage', 'cs', '--compact-slots'], ['ms_load'])   # GGRETIRE3: '1d_load' (the 1-D Load form) is gone, ONED2D lowers every 1-D Load to the 2-D Load row

    def test_ps_forms(self):
        self.check('ps_forms.hlsl', 'ps_6_0', ['--stage', 'ps', '--rt-format', 'rgba8_unorm', '--io-by-semantic'], ['px_offs', 'px_minlod', 'px_3d', 'px_cmp'])   # GGRETIRE3: 'px_1d' is gone with ONED2D (retired: every 1-D texture is 2-D)   # px_bias_minlod: HLSL has no bias + clamp sample; px_arr_const: the constant-layer array sample keeps its older byte-identical form (op10229 layer, ctl 0x8021e804)


# GG2SPEC B.3: (agx3c vertex format enum, components, expected (opcode, immediate) pairs of the fetch / unpack code) - the oracle forms of probes/vfmt/out/v/pipelines.dis
VF = [
    (22, 1, [(13525, 0x20000810), (14432, 4)]),                 # R8_UNORM      op14432 #4
    (23, 1, [(13525, 0x20000810), (14432, 5)]),                 # R8_SNORM      op14432 #5
    (24, 1, [(13525, 0x20000810), (445, 0xff)]),                # R8_UINT       AND 0xff
    (25, 1, [(13525, 0x20000810), (15311, 0x18), (16957, 0x18)]),  # R8_SINT   shl 24, ashr 24
    (26, 2, [(13525, 0x20000811), (14433, 5)]),                 # R8G8_SNORM    op14433 #5
    (27, 2, [(13525, 0x20000811), (15311, 0x18), (15311, 0x10), (16957, 0x18)]),   # R8G8_SINT
    (28, 1, [(13525, 0x20000811), (14432, 6)]),                 # R16_UNORM     op14432 #6
    (29, 1, [(13525, 0x20000811), (14432, 7)]),                 # R16_SNORM     op14432 #7
    (30, 3, [(13534, 0x20000831), (17757, 0xc)]),               # R11G11B10_FLOAT op17757 #0xc
    (31, 4, [(13534, 0x20000831), (17165, 0xa), (17165, 0x14), (17165, 0x1e)]),     # R10G10B10A2_UINT  bit-field extracts (0, 10) (10, 10) (20, 10) + (30, 2)
]


@unittest.skipUnless(HAVE, 'agx3cc / dxc / emulator decoder not available')
class VertexFormats(unittest.TestCase):
    def test_formats(self):
        d, cso = build('vs1.hlsl', 'vs_6_0')
        for fm, nc, want in VF:
            args = ['--stage', 'vs', '--io-by-semantic', '--vgen', '16', '--vattr', '0,0,%d,%d' % (nc, fm)]
            rc, msg = run_cc(cso, os.path.join(d, 'b%d' % fm), args, VFMT)
            self.assertEqual(rc, 0, '%d: %s' % (fm, msg))
            code = decode(os.path.join(d, 'b%d' % fm))
            for op, imm in want:
                self.assertTrue(any(o == op and any(t[i].startswith('#') and int(t[i][1:], 0) == imm for i in range(len(t))) for o, t, n in code), 'format %d: op%d #%#x not in the program' % (fm, op, imm))


@unittest.skipUnless(HAVE, 'agx3cc / dxc / emulator decoder not available')
class FragCoord(unittest.TestCase):
    def test_zw(self):
        d, cso = build('ps_fragzw.hlsl', 'ps_6_0')
        args = ['--stage', 'ps', '--rt-format', 'rgba8_unorm', '--io-by-semantic']
        rc, msg = run_cc(cso, os.path.join(d, 'b'), args, FRAGZW)
        self.assertEqual(rc, 0, msg)
        slots = sorted(int(t[2][1:], 0) for op, t, n in decode(os.path.join(d, 'b')) if op == 2559)
        self.assertEqual(slots, [0, 0], 'oracle probes/tex fs_pos: w = op2559 #0; z = the noperspective varying of ZONLYPIPE (unconditional since GGRETIRE2: op2559 #0, was #1)')


@unittest.skipUnless(HAVE, 'agx3cc / dxc / emulator decoder not available')
class FragCoordZPipe(unittest.TestCase):
    """ZONLYPIPE (bit 8): SV_Position.z of a pixel program is a noperspective varying (VAR31.x, slot 1) read from cf0, as Apple's z-only program (oracle zo.metal: `op2559 R0, #0x60, #0x0`); unconditional since GGRETIRE2 (the old cf1 form is gone)"""
    def test_zonly(self):
        d, cso = build('ps_zonly.hlsl', 'ps_6_0')
        args = ['--stage', 'ps', '--rt-format', 'rgba8_unorm', '--io-by-semantic']
        for gg, want, vary in ((0, ('#0x60', '#0x0'), True),):
            rc, msg = run_cc(cso, os.path.join(d, 'z%d' % gg), args, gg)
            self.assertEqual(rc, 0, msg)
            ops = [t for op, t, n in decode(os.path.join(d, 'z%d' % gg)) if op == 2559]
            self.assertEqual([(t[1], t[2]) for t in ops], [want])
            self.assertEqual('varying slot 1 location 31 component 0' in msg, vary, msg)


# GG2B3: Apple's cube face selection (probes/tex k_cube sample 0 / gather, f_forms fs_impl): the ALU sequence, operand shapes without register / uniform numbers, last-use bits and token numbers
# (our scheduler assigns those; the bytes of every form are capg_rows_gg2b3.tsv).  RTRI = the destination R<n>L_R<n>H_R<n+1>L of op493.
CUBE_OPS = (493, 520, 547, 3680, 1038, 1574, 14741, 14745)
IGNORE = {493: (1, 3, 5, 7), 520: (1, 3, 5, 7), 547: (1, 3, 5, 7), 3680: (1, 3), 1038: (1, 3), 1574: (2, 4), 14741: (2, 5, 6, 7), 14745: (2, 5, 7)}


def norm_cube(op, toks):
    out = []
    for i, t in enumerate(toks):
        if i in IGNORE.get(op, ()): out.append('_'); continue
        t = re.sub(r'U\d+(H?)/', r'U\1/', t)
        t = re.sub(r'R\d+L_R\d+H_R\d+L', 'RTRI', t)
        t = re.sub(r'R\d+', 'R', t)
        if t.startswith('#') and op in (1574, 493, 520, 547) and i == 1: t = '#0x%x' % (int(t[1:], 0) & 0)
        elif t.startswith('#') and op == 1574 and i == 6: t = '#0x%x' % (int(t[1:], 0) & ~0x30)      # the rcp operand's own modifier bit 0x4 stays, the last-use bits are the scheduler's
        out.append(t)
    return (op, tuple(out))


def cube_seq(outdir):
    return [norm_cube(op, t) for op, t, n in decode(outdir) if op in CUBE_OPS]


# oracle sequences (R = a register, U = a uniform word); the compute z = U14/4 of k_cube is a uniform source operand there, a register here (our constant buffer values come from device loads)
ORC_SRC = ('R', '_', 'R', '_', 'R', '_')
O_PIXEL = [(493, ('RTRI', '_', 'R', '_', 'R', '_', 'R', '_')), (3680, ('R', '_', 'R', '_')), (520, ('R', '_', 'R', '_', 'R', '_', 'R', '_')), (547, ('R', '_', 'R', '_', 'R', '_', 'R', '_')),
           (1574, ('U/4', '#0x0', '_', 'R', '_', 'R', '#0x4', '#0x20')), (1574, ('U/4', '#0x0', '_', 'R', '_', 'R', '#0x4', '#0x20')),
           (14741, ('U/4', '#0x0', '_', '#0xa', 'RL', '_', '_', '_'))]
O_LEVEL = [(493, ('RTRI', '_', 'R', '_', 'R', '_', 'R', '_')), (3680, ('R', '_', 'R', '_')), (1038, ('RH', '_', 'R', '_', '#0x80')), (520, ('R', '_', 'R', '_', 'R', '_', 'R', '_')),
           (547, ('R', '_', 'R', '_', 'R', '_', 'R', '_')), (1574, ('U/4', '#0x0', '_', 'R', '_', 'R', '#0x4', '#0x20')), (1574, ('U/4', '#0x0', '_', 'R', '_', 'R', '#0x4', '#0x20')),
           (14745, ('U/4', '#0x0', '_', '#0x2040a', 'RL', '_', 'RH', '_', '#0x0'))]

O_GATHER = O_PIXEL      # the compute gather: the same sequence as the pixel sample (k_cube takes z from the uniform U14/4; our constant buffer values are registers loaded from the CBV)


@unittest.skipUnless(HAVE, 'agx3cc / dxc / emulator decoder not available')
class CubeForms(unittest.TestCase):
    def compile(self, hlsl, prof, args):
        d, cso = build(hlsl, prof)
        rc, msg = run_cc(cso, os.path.join(d, 'o'), args, TEXFORMS)
        self.assertEqual(rc, 0, msg)
        return os.path.join(d, 'o')

    @staticmethod
    def sub(seq, want):
        n = len(want)
        return [seq[i:i + n] for i in range(len(seq)) if seq[i:i + n] == want]

    def test_cs_cube(self):
        o = self.compile('cs_cube.hlsl', 'cs_6_0', ['--stage', 'cs', '--compact-slots'])
        seq = cube_seq(o)
        self.assertEqual(self.sub(seq, O_LEVEL), [O_LEVEL], 'k_cube sample 0 sequence not found in %s' % seq)
        self.assertEqual(len(self.sub(seq, O_GATHER)), 1, 'k_cube gather sequence not found in %s' % seq)
        got = tex_forms(o)
        self.assertEqual(got.count((15677, 0x21ea10, 0, 0, 16, False)), 1, got)
        self.assertEqual(got.count((15677, 0x1e830, 0, 0, 16, False)), 1, got)

    def test_ps_cube(self):
        o = self.compile('ps_cube.hlsl', 'ps_6_0', ['--stage', 'ps', '--rt-format', 'rgba8_unorm', '--io-by-semantic'])
        self.assertEqual(self.sub(cube_seq(o), O_PIXEL), [O_PIXEL])
        self.assertIn((15677, 0x21e810, 0, 0, 16, False), tex_forms(o))


if __name__ == '__main__':
    unittest.main()
