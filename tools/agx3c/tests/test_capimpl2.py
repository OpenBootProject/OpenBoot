# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""CAPIMPL2 B2 (AGX3C_GG_CAPIMPL = 1 << 42): vertex-stage textures.  Apple's vertex programs that sample (captures g4_vtex_1 / _vb / _lod, oracle vtex) use the pixel / compute texture forms:
texture operand = element of U0/8 (states), sampler operand = element of U2/8, the Load names sampler element n = the sampler count (no default slot), and the vertex buffer pointer moves to U4/8.
The rows of those programs are capg/tests/capg_rows_vtex.tsv (byte-exact).  With the bit clear a vertex sample is refused as before.  Needs AGX3CC and dxc (DXC); SKIPs without them."""
import os
import re
import subprocess
import tempfile

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, 'data', 'capimpl2')
AGX3CC = os.environ.get('AGX3CC', './scratch/agx-capimpl2-build/nat/agx3cc')
DXC = os.environ.get('DXC', './scratch/agxdxil-build/dl-dxc/bin/dxc')
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK) or not os.access(DXC, os.X_OK), reason='agx3cc (native compiler) or dxc not available')
BASE = 0x2ce07f93dbd          # package 192's default (BINDLIM in it)
CAPIMPL = 1 << 42
BINDLIM = 1 << 33
VGEN = ['--vgen', '24', '--vattr', '0,0,4,0', '--vattr', '1,16,2,0']


def compile_vs(name, gg, extra=()):
    d = tempfile.mkdtemp()
    dx = os.path.join(d, name + '.dxil')
    r = subprocess.run([DXC, '-nologo', '-T', 'vs_6_0', '-E', 'main', '-Fo', dx, os.path.join(DATA, name + '.hlsl')], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    r = subprocess.run([AGX3CC, '--stage', 'vs', '--gg', hex(gg), '--io-by-semantic', '--vvary', '0.0', *extra, '--listing', '-o', d, '--name', name, dx], capture_output=True, text=True)
    lst = os.path.join(d, name + '.s')
    return r.returncode, r.stdout + r.stderr, open(lst).read().splitlines() if r.returncode == 0 and os.path.exists(lst) else []


def tex_rows(lines):
    """(id, texture index, sampler index) of each texture instruction: operands 5..10 are U0/8, #0, #t, U2/8, #0, #s"""
    out = []
    for ln in lines:
        m = re.match(r'op(15677|16445|16349) (.*)', ln)
        if m:
            ops = [o.strip() for o in m.group(2).split(',')]
            assert ops[5] == 'U0/8' and ops[8] == 'U2/8', ln
            out.append((int(m.group(1)), int(ops[7][1:], 16), int(ops[10][1:], 16)))
    return out


def test_vertex_sample_is_refused_with_the_bit_clear():
    rc, out, _ = compile_vs('t_vtex_vs', BASE, ['--vgen', '16'])
    assert rc != 0 and 'texture sample in a vertex shader' in out


def test_vertex_textures_take_apples_dense_operands_and_the_load_sampler_is_the_sampler_count():
    rc, out, lines = compile_vs('t_vtex_vs', BASE | CAPIMPL, ['--vgen', '16'])
    assert rc == 0, out
    # oracle vtex (t0 / s0 and t5 / s3, t5.read): op15677 0 / 0, op15677 1 / 1, op16445 1 / Load sampler #2
    assert tex_rows(lines) == [(15677, 0, 0), (15677, 1, 1), (16445, 1, 2)]
    assert any('U12/4' in ln for ln in lines)                       # first vertex: U8 + 4
    assert not any(re.search(r'\bU8/4\b', ln) for ln in lines)


def test_the_vertex_buffer_and_cbv_pairs_move_up_by_four_words():
    rc, out, lines = compile_vs('t_vtex_vb_vs', BASE | CAPIMPL, VGEN)
    assert rc == 0, out
    assert tex_rows(lines) == [(15677, 0, 0)]
    assert any(re.match(r'op13582 .*, U6/8,', ln) for ln in lines)   # cbuffer b0: U2/8 + 4
    lod = [ln for ln in lines if ln.startswith('op15677')][0]
    assert lod.split(', ')[3] == '#0x80'                            # SampleLevel(.., 2): g4_vtex_lod's level code
    rc0, _, lines0 = compile_vs('t_vtex_vb_vs', BASE | CAPIMPL, VGEN)
    assert lines0 == lines
