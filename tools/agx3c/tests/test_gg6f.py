# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""GG6F (GG6SPEC 7.3): load_global / store_global through 64-bit pointers.  The kernel tests/gg6f/g_glob.comp reads two pointer pairs from buffer 0 and loads / stores through them
(scalar and vec4); compiled with the phase-6 bit it uses Apple's register-pair base forms (rows capg_rows_glob.tsv), without it it is refused as in 188.  The listing runs on the interpreter.
Needs AGX3CC=/path/to/agx3cc and glslangValidator; SKIPs without them."""
import os
import shutil
import subprocess
import tempfile

import pytest

from helpers import run
from tools.agx3c.interp import ktab, runner

AGX3CC = os.environ.get('AGX3CC', './scratch/agx-gg6f-build/native/agx3cc')
GLSLANG = shutil.which('glslangValidator')
HERE = os.path.dirname(os.path.abspath(__file__))
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK) or not GLSLANG, reason='agx3cc or glslangValidator not available')
GG_SO = 0x10000000


def compile_cs(gg):
    d = tempfile.mkdtemp()
    spv = os.path.join(d, 'k.spv')
    subprocess.run([GLSLANG, '-V', '--target-env', 'vulkan1.2', os.path.join(HERE, 'gg6f', 'g_glob.comp'), '-o', spv], check=True, capture_output=True)
    r = subprocess.run([AGX3CC, '--spirv', '--stage', 'cs', '--gg', hex(gg), '--listing', '--name', 'k', '-o', d, spv], capture_output=True, text=True)
    lst = os.path.join(d, 'k.s')
    return r, (open(lst).read().splitlines() if os.path.exists(lst) else None)


def test_global_access_uses_the_register_pair_base_forms():
    r, lst = compile_cs(0xd3d | GG_SO)
    assert r.returncode == 0, r.stderr
    body = [l for l in lst if l.startswith('op')]
    pair_base = [l for l in body if l.split()[0] in ('op13555', 'op17333', 'op13582', 'op17360') and l.split(', ')[3].startswith('R')]
    assert len(pair_base) == 4, body       # scalar load + store, vec4 load + store, each with R<n>_R<n+1> as the base


def test_global_kernel_on_the_interpreter():
    r, lst = compile_cs(0xd3d | GG_SO)
    assert r.returncode == 0, r.stderr
    prog = [l for l in lst if l.startswith('op')]
    vin = runner.BASE + ktab.X_IN
    ptrs = [vin + 1024, runner.BASE, vin + 2048, runner.BASE + 1024]       # src, dst, src4, dst4
    words = [0] * 1024
    for i, p in enumerate(ptrs):
        words[2 * i], words[2 * i + 1] = p & 0xffffffff, p >> 32
    for i in range(64):
        words[256 + i] = 1000 + 7 * i
    for i in range(256):
        words[512 + i] = 0x10000 * i
    m, out = run(prog, inp=words, grid=(64, 1, 1), local=(64, 1, 1), nout=512)
    assert out[:64] == [(1000 + 7 * i) * 3 + 1 for i in range(64)]
    assert out[256:512] == [0x10000 * (4 * i + c) + 1 + c for i in range(64) for c in range(4)]


# ---- AGX3C_STAGE_VS_CS and the passthrough vertex program (GG6SPEC 7.2) ----
import struct

from tools.agx3c.interp import textasm


def _cc(args, src=None, stage=None):
    d = tempfile.mkdtemp()
    inp = '/dev/null'
    if src:
        inp = os.path.join(d, 'k.spv')
        subprocess.run([GLSLANG, '-V', os.path.join(HERE, 'gg6f', src), '-o', inp], check=True, capture_output=True)
        args = ['--spirv', '--stage', stage] + args
    r = subprocess.run([AGX3CC, '--listing', '--name', 'k', '-o', d] + args + [inp], capture_output=True, text=True)
    rd = lambda e: open(os.path.join(d, 'k.' + e), 'rb').read() if os.path.exists(os.path.join(d, 'k.' + e)) else None
    return r, rd


VSCS_KEY = ['--vgen', '32', '--vattr', '0,0,4', '--vattr', '1,16,4']


def _f(x):
    return struct.unpack('<I', struct.pack('<f', x))[0]


def _run_vscs(indexed, nvert, ninst, first, basevtx, ib=()):
    r, rd = _cc(['--gg', hex(0xd3d | GG_SO), '--vscs', '2,%d' % indexed] + VSCS_KEY, 'vs_cs.vert', 'vscs')
    assert r.returncode == 0, r.stderr
    prog = [l for l in rd('s').decode().splitlines() if l.startswith('op')]
    words = [0] * 64
    cfg = ktab.Cfg(grid=(64, 1, 1), local=(64, 1, 1), tgmem=0, nin=64, nout=64, nbuf=2)
    k = ktab.Kernel(0, 'vscs', 0, 0, b'', words, [0] * 64, cfg)
    m = runner.setup(k, prog=textasm.load(prog))
    HEAP, VB, IB = 0x8000, 0x10000, 0x18000
    count, out = nvert * ninst, 256
    params = [count, 0, nvert, first, basevtx, 0, out]
    put = lambda off, ws: [m.area.__setitem__(slice(off + 4 * i, off + 4 * i + 4), (w & 0xffffffff).to_bytes(4, 'little')) for i, w in enumerate(ws)]
    put(HEAP, params)
    vb = []
    for v in range(16):
        vb += [_f(v), _f(10 + v), _f(-v), _f(1)] + [_f(0.25 * v), _f(1), _f(2), _f(3 + v)]
    put(VB, vb)
    put(IB, list(ib))
    for s, a in ((0, HEAP), (1, VB), (2, IB)):
        m.U[2 * s], m.U[2 * s + 1] = (runner.BASE + a) & 0xffffffff, (runner.BASE + a) >> 32
    m.run()
    got = [int.from_bytes(m.area[HEAP + out + 4 * i:HEAP + out + 4 * i + 4], 'little') for i in range(count * 8 + 4)]
    exp = []
    for t in range(count):
        i, j = t % nvert, t // nvert
        vid = (ib[first + i] + basevtx) if indexed else first + i
        p = [float(vid), 10.0 + vid, -float(vid), 1.0]
        c = [0.25 * vid, 1.0, 2.0, 3.0 + vid]
        exp += [_f(p[0] * 2 + vid), _f(p[1] * 2 + j), _f(p[2] * 2), _f(p[3] * 2 + 1)] + [_f(c[2]), _f(c[1]), _f(c[0]), _f(c[3])]
    assert got[:count * 8] == exp
    assert got[count * 8:] == [0] * 4                 # threads past the count write nothing


def test_vs_cs_draw_on_the_interpreter():
    _run_vscs(0, nvert=5, ninst=3, first=2, basevtx=0)


def test_vs_cs_indexed_draw_on_the_interpreter():
    _run_vscs(1, nvert=4, ninst=2, first=1, basevtx=1, ib=(9, 4, 0, 3, 2, 7))


def test_passthrough_vs_equals_the_general_vertex_mode_of_the_same_key():
    r, rd = _cc(['--passthrough', '3', '--gg', hex(0xd3d | GG_SO)])
    assert r.returncode == 0, r.stderr
    vary = sum((['--vvary', '%d.%d' % (l, c)] for l in range(2) for c in range(4)), [])
    r2, rd2 = _cc(['--gg', hex(0xd3d | GG_SO), '--vgen', '48', '--vattr', '0,0,4', '--vattr', '1,16,4', '--vattr', '2,32,4'] + vary, 'pt3.vert', 'vs')
    assert r2.returncode == 0, r2.stderr
    assert rd('code.bin') == rd2('code.bin') and rd('rec.bin') == rd2('rec.bin')
