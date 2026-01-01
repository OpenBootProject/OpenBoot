# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""MSCOLOR (AGX3_PK_SAMPLES in the pipeline key flags, bits 24..27, MSCOLOR.md): a multisample pixel program reads the coverage (rld16 SR_CVGINFO) and stores its colour with the coverage form of lstcol
(op13973 = the 1x op13971 + 2, the coverage half as an extra source), the form of Apple's compiler on the M1 oracle (tests/data/mscolor/oracle/*.dis; the capg rows are in capg_rows_mscolor.tsv).
One sample (the flag clear) keeps every byte.  Needs AGX3CC and dxc (DXC); SKIPs without them."""
import os
import re
import subprocess
import tempfile

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, 'data', 'mscolor')
AGX3CC = os.environ.get('AGX3CC', './scratch/agx-mscolor-build/native/agx3cc')
DXC = os.environ.get('DXC', './scratch/agxdxil-build/dl-dxc/bin/dxc')
BASE = 0x3f93d3d
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK) or not os.access(DXC, os.X_OK), reason='agx3cc (native compiler) or dxc not available')
S4 = 4 << 24
SMASK = 0x8 | 0xb << 16          # MSAAFIX3: the D3D mask 0xb of a 4x pipeline (partial: the coverage frame)


def compile_ps(name, flags):
    d = tempfile.mkdtemp()
    dx = os.path.join(d, name + '.dxil')
    r = subprocess.run([DXC, '-nologo', '-T', 'ps_6_0', '-E', 'main', '-Fo', dx, os.path.join(DATA, name + '.hlsl')], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    cmd = [AGX3CC, '--stage', 'ps', '--gg', hex(BASE), '--io-by-semantic', '--listing', '-o', d, '--name', name, dx]
    if flags is not None:
        cmd[1:1] = ['--pk-flags', hex(flags)]
    r = subprocess.run(cmd, capture_output=True, text=True)
    lst = os.path.join(d, name + '.s')
    return r.returncode, r.stdout + r.stderr, open(lst).read().splitlines() if r.returncode == 0 and os.path.exists(lst) else []


def oracle(case):
    """the main fragment program of an oracle case (program 1 behind its preamble) as 'opN operands' lines"""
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


def ops(lines, *ids):
    return [x for x in lines if x.split()[0] in ids]


def shape(line):
    """an instruction with its register numbers and token waits blanked: the form, not the allocation"""
    op, rest = line.split(' ', 1)
    return op + ' ' + re.sub(r'#0x[0-9a-f]*(10|00|40|60)0*0*\b', '#W', re.sub(r'R\d+', 'R', rest))


def test_one_sample_keeps_every_byte():
    _, _, a = compile_ps('t_col_ps', None)
    _, _, b = compile_ps('t_col_ps', 0)
    assert a == b and a
    assert not ops(a, 'op14981', 'op13973')
    assert ops(a, 'op13971')


@pytest.mark.parametrize('n', [2, 4, 8])
def test_the_coverage_store_of_a_multisample_colour(n):
    rc, out, lines = compile_ps('t_col_ps', n << 24)
    assert rc == 0, out
    a = oracle('fs_col_s4')
    rld = ops(lines, 'op14981')
    assert len(rld) == 1 and rld[0].split(',')[0].endswith('L') and 'SR_CVGINFO' in rld[0] and '#0x100040' in rld[0]    # first instruction (the 0x40 flag), token 1
    assert lines[0] == rld[0]                                                      # at the start of the program, like Apple's
    st = ops(lines, 'op13973')
    assert len(st) == 1 and not ops(lines, 'op13971')
    assert shape(st[0]) == shape(ops(a, 'op13973')[0])                              # R, #W, #0xf0, #0x0, RL, #0x10, #0x0 x3: Apple's operands
    assert st[0].split(',')[4].strip() == rld[0].split(' ')[1].rstrip(',')          # the coverage half the store reads is the one the rld wrote
    assert '#0x1000010' in st[0]                                                    # waits for token 1 (the rld)
    assert [x.split()[0] for x in lines if x.split()[0] in ('op14764', 'op14763', 'op706')] == [x.split()[0] for x in a if x.split()[0] in ('op14764', 'op14763', 'op706')]
    assert shape(ops(a, 'op14981')[0]) == shape(rld[0])


def test_the_sample_mask_frame_reads_the_coverage_again_before_the_store():
    rc, out, lines = compile_ps('t_smask_ps', S4 | SMASK)
    assert rc == 0, out
    a = oracle('fs_smask_s4')
    i = [x.split()[0] for x in lines]
    r = [k for k, x in enumerate(i) if x == 'op14981']
    assert len(r) == 2 and i.index('op14347') < r[1] < i.index('op13973')              # frame (cmsk) first, then the coverage the cmsk left, then the store
    assert [shape(x) for x in ops(lines, 'op14981', 'op13973')] == [shape(x) for x in ops(a, 'op14981', 'op13973')]
    assert [shape(x) for x in ops(lines, 'op454', 'op427', 'op11095', 'op12716', 'op14347', 'op14763')][:6] == [shape(x) for x in ops(a, 'op454', 'op427', 'op11095', 'op12716', 'op14347', 'op14763')][:6]


def test_the_one_sample_sample_mask_is_unchanged():
    _, _, a = compile_ps('t_smask_ps', SMASK)
    _, _, b = compile_ps('t_smask_ps', SMASK | 0)
    assert a == b and len(ops(a, 'op14981')) == 1 and ops(a, 'op13971')


def test_a_sample_count_without_a_form_is_refused():
    rc, out, _ = compile_ps('t_col_ps', 3 << 24)
    assert rc != 0 and 'sample count 3' in out
    rc, out, _ = compile_ps('t_col_ps', 5 << 24)
    assert rc != 0 and 'sample count 5' in out


def test_a_varying_program_reads_the_coverage_behind_the_interpolation_preamble():
    rc, out, lines = compile_ps('t_vary_ps', S4)
    assert rc == 0, out
    a = oracle('interp_RGBA8Unorm_s4')
    i = [x.split()[0] for x in lines]
    assert i.index('op2550') < i.index('op3248') < i.index('op14981') < i.index('op13582')          # behind the interpolation preamble, in front of the body (Apple: inside it, the scheduler's choice)
    assert [shape(x) for x in ops(lines, 'op14981', 'op13973')] == [shape(x) for x in ops(a, 'op14981', 'op13973')]
    assert not ops(lines, 'op13971')
