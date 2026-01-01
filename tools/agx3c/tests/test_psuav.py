# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""PSUAV (AGX3C_GG_PSUAV = 1 << 32, PSUAV.md): pixel-shader UAV buffers.  With the bit clear every shader here is refused as in package 188; with it each compiles with the compute device forms
(stdev / lddev / atomics at the pair of its pixel buffer slot) inside Apple's test frame: [earlydepthstencil] = the coverage frame with the kept half 0x100 and cmsk FIRST (oracle fs_store_e,
tests/data/psuav/oracle), otherwise the depth frame (op622) AFTER the body (oracle fs_store, fs_store_nc).  Needs AGX3CC and dxc (DXC); SKIPs without them."""
import os
import re
import subprocess
import tempfile

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, 'data', 'psuav')
AGX3CC = os.environ.get('AGX3CC', './scratch/psuav/native/agx3cc')
DXC = os.environ.get('DXC', './scratch/agxdxil-build/dl-dxc/bin/dxc')
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK) or not os.access(DXC, os.X_OK), reason='agx3cc (native compiler) or dxc not available')
BASE = 0x3f93d3d & ~(1 << 5)      # legacy hand mask; bit 5 is PSIMGRO in the registry now (UAV2): kept clear so these tests keep their compiles
PSUAV = 1 << 32
SHADERS = ['t_psuav_ps', 't_psuav_e_ps', 't_psuav_nc_ps', 't_psuav_nce_ps', 't_psatom_ps', 't_psld_ps']


def compile_ps(name, gg):
    d = tempfile.mkdtemp()
    dx = os.path.join(d, name + '.dxil')
    r = subprocess.run([DXC, '-nologo', '-T', 'ps_6_0', '-E', 'main', '-Fo', dx, os.path.join(DATA, name + '.hlsl')], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    r = subprocess.run([AGX3CC, '--stage', 'ps', '--gg', hex(gg), '--io-by-semantic', '--listing', '-o', d, '--name', name, dx], capture_output=True, text=True)
    lst = os.path.join(d, name + '.s')
    return r.returncode, r.stdout + r.stderr, open(lst).read().splitlines() if r.returncode == 0 and os.path.exists(lst) else []


def oracle(case):
    """the main fragment program (program 1 behind its preamble, which ends with the first `end`) of an oracle case as 'opN operands' lines"""
    out, prog = [], -1
    for ln in open(os.path.join(DATA, 'oracle', case + '.dis')):
        m = re.match(r'== program (\d+)', ln)
        if m:
            prog = int(m.group(1))
            continue
        m = re.match(r'\s*[0-9a-f]{4}\s+\d+ (op\d+ .*?)\s*;', ln)
        if prog == 1 and m:
            out.append(m.group(1).strip())
    return out[out.index('op706 #0x0') + 1:]


def ids(lines):
    return [ln.split()[0] for ln in lines]


def bindings(out):
    return [tuple(int(x) for x in m.groups()) for m in re.finditer(r'binding cls (\d+) space \d+ reg (\d+) slot (\d+)', out)]


@pytest.mark.parametrize('name', SHADERS)
def test_refused_without_the_bit_compiled_with_it(name):
    rc, out, lines = compile_ps(name, BASE | PSUAV)
    assert rc == 0, out
    assert 'ps_uav' in out and lines


def test_early_frame_is_apples_first_nine_instructions():
    _, out, lines = compile_ps('t_psuav_e_ps', BASE | PSUAV)
    assert 'ps_uav 3' in out and 'ps_depth_out' not in out
    assert lines[:9] == oracle('fs_store_e')[:9]          # rld INSTVAL, coverage, ldimm 0x100, copy U0/4, pixwaits, cmsk, pixrel: operand for operand
    assert 'op622' not in ids(lines)
    assert ids(lines)[-4:] == ids(oracle('fs_store_e'))[-4:]   # pixwait #2 #0xc, lstcol, pixrel #0x20c, end


def test_early_frame_without_colour_ends_with_pixrel_0x200():
    _, out, lines = compile_ps('t_psatom_ps', BASE | PSUAV)
    a = oracle('fs_atomret_e')
    assert lines[1:9] == a[1:9] and ids(lines)[0] == ids(a)[0]      # Apple's first rld here is the 4-byte form without flag 0x40; ours keeps the 0x40 every render program starts with
    assert bindings(out) == [(1, 1, 2), (1, 2, 3)]        # u1 -> U4/8, u2 -> U6/8 (the first free pixel CBV cells)
    _, out, lines = compile_ps('t_psuav_nce_ps', BASE | PSUAV)
    assert lines[1:9] == oracle('fs_store_nce')[1:9]
    assert lines[-2:] == ['op14763 #0x0, #0x200', 'op706 #0x0'] == oracle('fs_store_nce')[-2:]


def test_late_frame_tests_depth_after_the_store():
    _, out, lines = compile_ps('t_psuav_ps', BASE | PSUAV)
    assert 'ps_uav 5' in out and 'ps_depth_out 1' in out
    i = ids(lines)
    assert i.index('op17333') < i.index('op622') < i.index('op13971')
    assert 'op14347' not in i and 'op2559' in i
    a = oracle('fs_store_nc')
    assert [x for x in lines if x.startswith('op622')] == [x for x in a if x.startswith('op622')]


def test_late_frame_without_colour_ends_with_pixrel_0x201():
    _, out, lines = compile_ps('t_psuav_nc_ps', BASE | PSUAV)
    assert lines[-2:] == ['op14763 #0x0, #0x201', 'op706 #0x0']
    assert bindings(out) == [(1, 0, 2)]


def test_uav_loads_and_stores_use_the_compute_device_forms():
    _, out, lines = compile_ps('t_psld_ps', BASE | PSUAV)
    assert any(x.startswith('op13555 ') and 'U4/8' in x for x in lines)
    assert any(x.startswith('op17333 ') and 'U4/8' in x for x in lines)
