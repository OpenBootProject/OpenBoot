# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""MSLOOP4: Apple's 4x per-sample loop frame for pixel programs with UAV stores / SV_SampleIndex (oracle atom_s4 / satom_s4 / scol_s4 of ./scratch/h-artifacts/m2/agx-msaa-dec202/oracle; capture g10_ms4_psatom;
MSLOOP4-DECODE.md; Wine test_sample_shading).  The 9 shaders of the test are dxc builds of their HLSL (data/msloop4/*.hlsl).  Rules checked:
 * bit clear: the refusals are unchanged (MSCOLOR2 for the UAV programs, load_sample_id for the sample-index ones);
 * bit set: all compile; a program that reads SV_SampleIndex has its body INSIDE the loop (between op603 and the pop), a pixel-frequency one runs the body once BEFORE it (the atomics precede op603);
 * the frame order is Apple's: op603 + op482 skip, [body], op13973 colour store, op597 #1, bit shift, counter add, op599 break #2, op478 back edge, op597 #2, pixrel #0x200 (Apple's loop has no op602 push: dropped);
 * the 1x compile is byte-identical with and without the bit.
Needs AGX3CC (a build of this tree) and dxc; SKIPs without them."""
import os
import re
import subprocess
import tempfile

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, 'data', 'msloop4')
AGX3CC = os.environ.get('AGX3CC_MSLOOP4', os.environ.get('AGX3CC', './scratch/agx-msloop4-build/native/agx3cc'))
DXC = os.environ.get('DXC', './scratch/agxdxil-build/dl-dxc/bin/dxc')
ORACLE = './scratch/h-artifacts/m2/agx-msaa-dec202/oracle'
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK) or not os.access(DXC, os.X_OK), reason='agx3cc (native compiler) or dxc not available')
S4 = 4 << 24
SMPLUT = 1 << 9
S1SAMPID = 1 << 3
MSLOOP4 = 1 << 30
BASE = S1SAMPID | SMPLUT

IN_LOOP = ['sidx', 'sposi', 'pcolor']                              # read SV_SampleIndex: the whole body runs per sample
HOISTED = ['unused', 'spos', 'sposr', 'sinfo', 'sinfor', 'psample']  # pixel frequency: the body runs once per pixel, in front of the loop
ALL = IN_LOOP + HOISTED


def compile_ps(name, flags, gg):
    d = tempfile.mkdtemp()
    dx = os.path.join(d, name + '.dxil')
    r = subprocess.run([DXC, '-nologo', '-T', 'ps_6_0', '-E', 'main', '-Fo', dx, os.path.join(DATA, name + '.hlsl')], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    r = subprocess.run([AGX3CC, '--pk-flags', hex(flags), '--stage', 'ps', '--gg', hex(gg), '--listing', '-o', d, '--name', name, dx], capture_output=True, text=True)
    lst = ''
    p = os.path.join(d, name + '.s')
    if r.returncode == 0 and os.path.exists(p):
        lst = open(p).read()
    code = open(os.path.join(d, name + '.code.bin'), 'rb').read() if r.returncode == 0 else b''
    return r.returncode, r.stdout + r.stderr, lst.split('\n'), code


def ids(lst):
    out = []
    for ln in lst:
        m = re.match(r'op(\d+) ', ln)
        if m:
            out.append((int(m.group(1)), ln))
    return out


def test_flag_clear_keeps_the_refusals():
    rc, out, _, _ = compile_ps('unused', S4, BASE)
    assert rc != 0 and 'MSCOLOR2' in out, out
    rc, out, _, _ = compile_ps('sidx', S4, BASE)
    assert rc != 0 and 'load_sample_id' in out, out
    rc, out, _, _ = compile_ps('pcolor', S4, BASE)
    assert rc != 0 and 'load_sample_id' in out, out


@pytest.mark.parametrize('name', ALL)
def test_all_nine_shaders_compile_with_the_bit(name):
    rc, out, lst, _ = compile_ps(name, S4, BASE | MSLOOP4)
    assert rc == 0, out
    seq = [i for i, _ in ids(lst)]
    assert 'ps_uav' not in out or name != 'pcolor'
    # the frame, in Apple's order (atom_s4 0xce..0x1a0): push + skip, store, pop, shift, add, break, back edge, pop, pixrel
    core = [i for i in seq if i in (603, 482, 13973, 597, 599, 478, 14763)]
    assert core == [603, 482, 13973, 597, 599, 478, 597, 14763], core
    assert 602 not in seq                          # Apple's loop has no op602 push (the IR's push is dropped behind the last pass)
    pops = [ln for i, ln in ids(lst) if i == 597]
    assert pops[0].endswith('#0x1') and pops[1].endswith('#0x2'), pops
    brk = [ln for i, ln in ids(lst) if i == 599][0]
    assert brk.endswith('#0x2'), brk
    assert ids(lst)[-2][1].endswith('#0x200'), ids(lst)[-2]        # pixrel #0x200 behind the loop, then the end
    assert seq[-1] == 706


@pytest.mark.parametrize('name', IN_LOOP)
def test_sample_frequency_body_is_inside_the_loop(name):
    rc, out, lst, _ = compile_ps(name, S4, BASE | MSLOOP4)
    assert rc == 0, out
    seq = [i for i, _ in ids(lst)]
    a, b = seq.index(603), seq.index(597)
    body = [i for i in seq[a:b] if i in (10914, 13973)]
    assert body, seq
    assert all(i not in (10914,) for i in seq[:a])      # no UAV atomic in front of the loop


@pytest.mark.parametrize('name', HOISTED)
def test_pixel_frequency_body_runs_once_in_front_of_the_loop(name):
    rc, out, lst, _ = compile_ps(name, S4, BASE | MSLOOP4)
    assert rc == 0, out
    seq = [i for i, _ in ids(lst)]
    a, b = seq.index(603), seq.index(597)
    assert seq[:a].count(10914) == 2 or (name == 'unused' and seq[:a].count(10914) == 1), seq
    assert 10914 not in seq[a:b]


def test_the_frame_has_the_oracle_order_of_atom_s4():
    """the ids of the loop frame of the hoisted atomic program against the oracle's atom_s4 (offsets / registers differ, the frame order must not)"""
    rc, out, lst, _ = compile_ps('unused', S4, BASE | MSLOOP4)
    assert rc == 0, out
    keep = (603, 482, 622, 13973, 599, 478)
    ours = [i for i, _ in ids(lst) if i in keep]
    p = os.path.join(ORACLE, 'atom_s4.program1.dis')
    if not os.path.exists(p):
        pytest.skip('oracle atom_s4 not present')
    theirs = []
    for ln in open(p):
        m = re.match(r'[0-9a-f]{4}\s+\d+ op(\d+) ', ln)
        if m and int(m.group(1)) in keep:
            theirs.append(int(m.group(1)))
    # Apple keeps the compare flags live across the body and the counter idiom differs: the spine (scope push / skip, the depth frame, the colour store, break, back edge) is what must match
    assert [i for i in theirs if i in (603, 482, 622, 13973, 599, 478)] == [603, 482, 622, 13973, 599, 478]
    assert [i for i in ours if i in (603, 482, 622, 13973, 599, 478)] == [603, 482, 622, 13973, 599, 478]


def test_1x_compile_is_identical_with_and_without_the_bit():
    for name in ('unused', 'pcolor', 'sidx'):
        a = compile_ps(name, 0, BASE)
        b = compile_ps(name, 0, BASE | MSLOOP4)
        assert a[0] == b[0] and a[3] == b[3], name
