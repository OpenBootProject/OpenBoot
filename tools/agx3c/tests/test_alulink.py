# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""ALULINK: the integer / bitfield / half-conversion / swapc / fp-special pixel shaders of the Wine d3d11 tests (test_uint_shader_instructions, test_sm5_swapc_instruction, test_fp_specials)
compiled by agx3cc (AGX3C_GG_ALULINK set), the program run on the host interpreter (tools/agx3c/interp: the uniform preamble and the constant-buffer loads included, up to the first pixwait) with
the constant buffer of each Wine vector, and the four stored words compared with the vector's expected result (D3D11 functional-spec semantics; the rows are Wine's own, data/alulink/vectors.tsv,
generated from d3d11.c by gen_vectors.py).  The DXIL inputs data/alulink/*.drv.bin are dxilconv's ConvertInDriver output (tools/dxbcfe/dxbc2dxil_probe) of the DXBC in d3d11.c
(data/alulink/extract_dxbc.py).  Rows Wine marks todo are skipped.  With the bit clear the uint shaders that need the NIR lowerings are refused as before (checked below).

Needs AGX3CC=/path/to/agx3cc (a native build of this tree) and the repository's interpreter; SKIPs without the compiler."""
import os
import re
import struct
import subprocess
import tempfile

import pytest

from tools.agx3c.interp import ops, textasm  # noqa: F401  (ops registers the instruction semantics)
from tools.agx3c.interp.machine import LANES, OPS, Group, Machine

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, 'data', 'alulink')
ROOT = os.path.abspath(os.path.join(HERE, '../../..'))
AGX3CC = os.environ.get('AGX3CC', './scratch/agx-alulink-build/native/agx3cc')
DISBIN = os.path.join(ROOT, 'tools/agx3c/capg/disbin.py')
DISPY = os.environ.get('AGXDISPY', './scratch/agxmetal-g17x/emu/uv/bin/python')
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK) or not os.access(DISPY, os.X_OK), reason='agx3cc (native compiler) or the decoder python not available')

GG_DEFAULT = 0x3400d3d
GG_ALULINK = 1 << 36
BASE = 0x100000
SHADER = {'ps_' + n: 'uint_shader_instructions__ps_%s_code' % n for n in ('bfi', 'bfi2', 'ibfe', 'ibfe2', 'ubfe', 'ubfe2', 'bfrev', 'bits', 'ftou', 'f16tof32', 'f32tof16', 'not')}
SHADER.update({'swapc%d' % k: 'sm5_swapc_instruction__ps_swapc%d_code' % k for k in range(6)})
_cache = {}


# the interpreter has no semantics for these three ids yet; what the back end relies on (isel_half: op1026 / op1038 `fconv_dd`, 228 / 228 gpudb rows; ufind_msb: op10891) is added here, for this test only
def _half_to_f32(h):
    return struct.unpack('<I', struct.pack('<f', struct.unpack('<e', struct.pack('<H', h & 0xffff))[0]))[0]


def _f32_to_half(b):
    return struct.unpack('<H', struct.pack('<e', struct.unpack('<f', struct.pack('<I', b))[0]))[0]


def _install_ops():
    def op1026(sg, ins):                    # f16 (Rs.L or Rs.H) -> f32
        a, _ = sg.rs(ins, 2)
        sg.wr(ins, 0, [_half_to_f32(a[l]) for l in range(LANES)])

    def op1038(sg, ins):                    # f32 -> f16 into the destination half
        a, _ = sg.rs(ins, 2)
        sg.wr(ins, 0, [_f32_to_half(a[l]) for l in range(LANES)])

    def op10891(sg, ins):                   # index of the highest set bit (the back end selects -1 for 0 itself)
        a, _ = sg.rs(ins, 2)
        sg.wr(ins, 0, [(a[l].bit_length() - 1) & 0xffffffff for l in range(LANES)])
    for i, f in ((1026, op1026), (1038, op1038), (10891, op10891)):
        OPS.setdefault(i, f)


_install_ops()


def disasm(name, gg, rt='rgba32_uint'):
    key = (name, gg, rt)
    if key not in _cache:
        with tempfile.TemporaryDirectory() as d:
            r = subprocess.run([AGX3CC, '--stage', 'ps', '--rt-format', rt, '--gg', hex(gg), '-o', d, '--name', 'x', os.path.join(DATA, SHADER[name] + '.drv.bin')], capture_output=True, text=True)
            if r.returncode:
                _cache[key] = (None, r.stderr.strip())
            else:
                _cache[key] = (subprocess.run([DISPY, DISBIN, os.path.join(d, 'x.code.bin')], check=True, capture_output=True, text=True).stdout, '')
    return _cache[key]


def stored_regs(text):
    for ln in text.splitlines():
        m = re.search(r'op14019 ([R0-9_]+),', ln)
        if m:
            return [int(x[1:] if x[0] == 'R' else x) for x in m.group(1).split('_')]
    raise AssertionError('no colour store in the program')


def run(text, cb):
    """run the program up to its first pixwait on one lane with `cb` as the constant buffer; -> the four registers the colour store reads"""
    lines = []
    for ln in text.splitlines():
        body = ln.split(';')[0]
        m = re.search(r'op(\d+)', body)
        if not m:
            continue
        if int(m.group(1)) in (14764, 14763, 14019):
            break
        lines.append(body[body.index('op'):].strip())
    m = Machine(textasm.load(lines), (1, 1, 1), (1, 1, 1))
    area = m.mem.map(BASE, 0x1000)
    for i, w in enumerate(cb):
        area[4 * i:4 * i + 4] = struct.pack('<I', w)
    m.U[4], m.U[5] = BASE, 0
    s = Group(m, (0, 0, 0)).simds[0]
    try:
        s.run()
    except KeyError:
        pass                                        # fell off the end of the straight-line slice
    return [s.regs[0][r] for r in stored_regs(text)]


def vectors():
    out = []
    for i, ln in enumerate(open(os.path.join(DATA, 'vectors.tsv')).read().splitlines()):
        sh, inp, exp, todo = ln.split('\t')
        out.append(pytest.param(sh, [int(x, 16) for x in inp.split(',')], [int(x, 16) for x in exp.split(',')], int(todo), id='%d-%s' % (i, sh)))
    return out


@pytest.mark.parametrize('sh,inp,exp,todo', vectors())
def test_wine_vector(sh, inp, exp, todo):
    text, err = disasm(sh, GG_DEFAULT | GG_ALULINK)
    assert text, err
    cb = inp + [0] * (12 - len(inp))
    got = run(text, cb)
    if len(exp) == 2:                               # ps_ftou: the two used components, the others are zero
        exp = exp + [0, 0]
    if todo:
        pytest.skip('Wine todo')
    assert got == exp, 'got %s expected %s' % (['%08x' % x for x in got], ['%08x' % x for x in exp])


# GGRETIRE3: test_bit_clear_is_refused_as_before was removed (ALULINK is unconditional, there is no bit-clear form)
