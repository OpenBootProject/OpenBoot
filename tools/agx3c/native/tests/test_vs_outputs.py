# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""INTEGRATION.md 029 (many_draws_10k alpha 0): two vertex outputs that copy the same value (gpubench vs_draw: SV_Position.w and TEXCOORD0.w are both the constant 1.0) must both be written.
The peephole CSE merged the two pinned output copies, the second export register (R9, COLOR.w) was never written and the M5 exported the high half of a multiply there (alpha 0 on every pixel).
    AGX3CC=<agx3cc of this tree> <python with unicorn (the agx3asm decoder)> -m pytest tools/agx3c/native/tests/test_vs_outputs.py
Skipped when agx3cc or the decoder is absent."""
import os
import re
import subprocess
import sys
import tempfile
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..', '..'))
AGX3CC = os.environ.get('AGX3CC', '')
GB = os.path.join(ROOT, 'win', 'gpu', 'agxumd', 'tools', 'gb_shaders.h')


def shader(name):
    s = open(GB).read()
    m = re.search(r'static const unsigned char g_gb_%s\[(\d+)\] = \{(.*?)\};' % name, s, re.S)
    b = bytes(int(x, 16) for x in re.findall(r'0x[0-9a-f]{2}', m.group(2)))
    assert len(b) == int(m.group(1))
    return b


def decoder():
    try:
        sys.path.insert(0, os.path.join(ROOT, 'tools', 'agx3asm'))
        import agx3mc, agx3mcasm
        return agx3mcasm.McAsm(agx3mc.AGX3MC())
    except Exception:
        return None


def listing(asm, code):
    out, off = [], 0
    while off < len(code):
        ins = asm.mc.decode(code[off:off + 32])
        if not ins.status or not ins.size:
            raise AssertionError('undecodable at %#x' % off)
        t = asm.text(ins).split(';')[0].strip()
        if not t.startswith('op14404'):
            out.append(t)
        off += ins.size
    return out


def regs_written(t):
    """registers written by one instruction: the first operand when it is R<n> or a tuple R<a>_R<b>..."""
    m = re.match(r'op\d+ (R\d+(?:_R\d+)*)\b', t)
    return [int(x[1:]) for x in m.group(1).split('_')] if m else []


@unittest.skipUnless(os.path.exists(AGX3CC) and decoder() is not None, 'agx3cc or the agx3asm decoder (unicorn) not available')
class VertexOutputs(unittest.TestCase):
    def compile(self, name, *args):
        d = tempfile.mkdtemp()
        src = os.path.join(d, name + '.dxil')
        open(src, 'wb').write(shader(name))
        subprocess.run([AGX3CC, *args, '--name', name, '-o', d, src], check=True, capture_output=True)
        return open(os.path.join(d, name + '.code.bin'), 'rb').read()

    def test_vs_draw_exports_alpha_one(self):
        """vs_draw with the general vertex mode of the UMD (the pixel stage reads COLOR .xyzw): output 7 (COLOR.w) is the constant 1.0, the same SSA value as gl_Position.w (output 3)"""
        code = self.compile('vs_draw', '--vgen', '16', '--vvary', '1.0', '--vvary', '1.1', '--vvary', '1.2', '--vvary', '1.3')
        lines = listing(decoder(), code)
        last = {}          # register -> text of its last writer so far
        exported = {}      # output index -> text of the writer of its register at the copy-out
        staged = {}        # U<k> -> (register copied into it, text of that register's writer at the copy)
        for t in lines:
            m = re.match(r'op612 U(\d+)/4, #0x0, #0x\w+, R(\d+),', t)
            if m:
                staged[int(m.group(1))] = (int(m.group(2)), last.get(int(m.group(2))))
                continue
            m = re.match(r'op17766 #0x\w+, #(0x\w+), U(\d+)/4,', t)
            if m and int(m.group(2)) in staged:
                exported[int(m.group(1), 16)] = staged.pop(int(m.group(2)))
                continue
            for r in regs_written(t):
                last[r] = t
        self.assertEqual(sorted(exported), list(range(8)), lines)
        one = '#0x3f800000'
        for k in (3, 7):
            reg, w = exported[k]
            self.assertIsNotNone(w, 'output %u (R%u) is exported but never written' % (k, reg))
            if one not in w:          # a copy of the register that holds 1.0
                m = re.match(r'op(?:606|11079) R\d+, #0x\w+, (?:#0x0, )?R(\d+)', w)
                self.assertTrue(m and one in (last.get(int(m.group(1))) or ''), 'output %u (R%u): last writer %r is not 1.0 or a copy of it' % (k, reg, w))
        self.assertNotEqual(exported[3][0], exported[7][0])


if __name__ == '__main__':
    unittest.main()
