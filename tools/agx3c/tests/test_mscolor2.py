# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""MSCOLOR2 (MSCOLOR2.md): the multisample (4x) pixel forms MSCOLOR refused, from Apple's compiler on the M1 oracle (tests/data/mscolor2/oracle/*_s4.dis, Metal rasterSampleCount 4 against 1):
several render targets, a partial write mask, discard and alpha to coverage.  The one-sample listing is unchanged (the sample count is in the key flags, bits 24..27).  Blending and depth output stay refused.
Needs AGX3CC and dxc; SKIPs without them."""
import os
import re
import subprocess
import tempfile

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, 'data', 'mscolor2')
AGX3CC = os.environ.get('AGX3CC', './scratch/agx-mscolor2-build/native/agx3cc')
DXC = os.environ.get('DXC', './scratch/agxdxil-build/dl-dxc/bin/dxc')
BASE = 0x3f93d3d
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK) or not os.access(DXC, os.X_OK), reason='agx3cc (native compiler) or dxc not available')
S4 = 4 << 24
A2C = 0x4
MRT2 = ['--rt', '0=rgba8_unorm', '--rt', '1=rgba8_unorm', '--mixed-rt']


def compile_ps(name, flags, *extra):
    d = tempfile.mkdtemp()
    dx = os.path.join(d, name + '.dxil')
    r = subprocess.run([DXC, '-nologo', '-T', 'ps_6_0', '-E', 'main', '-Fo', dx, os.path.join(DATA, name + '.hlsl')], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    cmd = [AGX3CC, '--stage', 'ps', '--gg', hex(BASE), '--io-by-semantic', '--listing', '-o', d, '--name', name, '--pk-flags', hex(flags)] + list(extra) + [dx]
    r = subprocess.run(cmd, capture_output=True, text=True)
    lst = os.path.join(d, name + '.s')
    return r.returncode, r.stdout + r.stderr, open(lst).read().splitlines() if r.returncode == 0 and os.path.exists(lst) else []


def oracle(case):
    """the fragment program (program 1) of an oracle case as 'opN operands' lines"""
    out, prog = [], -1
    for ln in open(os.path.join(DATA, 'oracle', case + '.dis')):
        m = re.match(r'== program (\d+)', ln)
        if m:
            prog = int(m.group(1))
            continue
        m = re.match(r'\s*[0-9a-f]{4}\s+\d+ (op\d+ .*?)\s*;', ln)
        if prog == 1 and m:
            out.append(m.group(1).strip())
    return out


def ids(lines, *want):
    return [x.split()[0] for x in lines if x.split()[0] in want]


def ops(lines, *want):
    return [x for x in lines if x.split()[0] in want]


def shape(line):
    """an instruction with its register numbers and token waits blanked: the form, not the allocation"""
    op, rest = line.split(' ', 1)
    return op + ' ' + re.sub(r'#0x[0-9a-f]*(10|00|40|60)0*0*\b', '#W', re.sub(r'R\d+', 'R', rest))


def test_one_sample_has_none_of_the_multisample_forms():
    for name, extra in (('t_mrt2', MRT2), ('t_mrt4', []), ('t_disc', []), ('t_a2c', [])):
        rc, out, lines = compile_ps(name, A2C if name == 't_a2c' else 0, *extra)
        assert rc == 0, out
        assert not ops(lines, 'op13973', 'op13965', 'op584', 'op3313') and not any('SR_CVGINFO' in x for x in lines), name


def test_two_targets_wait_once_and_release_once():
    rc, out, lines = compile_ps('t_mrt2', S4, *MRT2[:4], '--mixed-rt')
    assert rc == 0, out
    a = oracle('m2_s4')
    assert shape(ops(lines, 'op14764')[1]) == shape(ops(a, 'op14764')[1]) and '#0x3c' in ops(lines, 'op14764')[1]          # pixwait #2 #0x3c
    st = ops(lines, 'op13973')
    assert len(st) == 2 and not ops(lines, 'op13971')
    assert [x.split(',')[3].strip() for x in st] == ['#0x4', '#0x0']                                                       # the selector: target 1 first, then 0
    assert [shape(x) for x in st] == [shape(x) for x in ops(a, 'op13973')]
    assert ops(lines, 'op14763')[0].endswith('#0x23c') and ops(a, 'op14763')[0].endswith('#0x23c')
    assert '#0x1000010' in st[0]                                                                                         # the first store waits the coverage read (token 1)


def test_four_targets_use_the_group_wait_of_three_and_up():
    rc, out, lines = compile_ps('t_mrt4', S4, *sum((['--rt', '%d=rgba8_unorm' % t] for t in range(4)), []))      # PSGAP (retired, always on): bind the four targets like the UMD's key
    assert rc == 0, out
    a = oracle('m4_s4')
    st = ops(lines, 'op13973')
    assert [x.split(',')[3].strip() for x in st] == ['#0xc', '#0x8', '#0x4', '#0x0']
    assert [shape(x) for x in st] == [shape(x) for x in ops(a, 'op13973')]
    assert '#0xfc' in ops(lines, 'op14764')[1] and ops(lines, 'op14763')[0].endswith('#0x2fc')
    assert ids(lines, 'op14764', 'op14763', 'op14981') == ids(a, 'op14764', 'op14763', 'op14981')


def test_a_partial_write_mask_takes_the_coverage_half_store():
    rc, out, lines = compile_ps('t_wm', S4, '--write-mask', '0x5', '--rt-format', 'rgba8_unorm')
    assert rc == 0, out
    a = oracle('wm_rb_s4')                                  # Metal mask red | blue = D3D 0x5: the half store op13965 with the mask #0x50
    st = ops(lines, 'op13965', 'op13971', 'op13963')
    assert len(st) == 1, st
    assert st[0].split()[0] == 'op13965' or st[0].split()[0] == 'op13973'
    assert not ops(lines, 'op13963', 'op13971')


def test_masked_several_targets_keep_the_per_target_waits():
    rc, out, lines = compile_ps('t_mrt2', S4, *MRT2, '--write-mask', '7', '--rt-mask', '1=15')
    assert rc == 0, out
    a = oracle('m2_wm_s4')
    assert [shape(x) for x in ops(lines, 'op13973')] == [shape(x) for x in ops(a, 'op13973')]
    assert [x.split()[-1] for x in ops(lines, 'op14764', 'op14763')] == [x.split()[-1] for x in ops(a, 'op14764', 'op14763')]    # #0x30, #0x30, #0xc, #0x20c in both
    assert [x.split(',')[2].strip() for x in ops(lines, 'op13973')] == ['#0xf0', '#0x70']


def test_discard_is_a_flagged_scope_and_the_full_mask_frame():
    rc, out, lines = compile_ps('t_disc', S4)
    assert rc == 0, out
    a = oracle('disc_s4')
    keep = ('op602', 'op597', 'op14347', 'op14981', 'op454', 'op427', 'op11095', 'op12716', 'op14764', 'op14763', 'op13973')
    assert ids(lines, *keep) == ids(a, *keep)                 # the order of Apple's discard scope, mask frame and colour store
    assert any('#0xf00' in x for x in ops(lines, 'op12716'))   # the full sample mask 0xf << 8
    assert len(ops(lines, 'op14981')) == 2                      # the frame's coverage read, then the colour's own
    assert not ops(lines, 'op13971', 'op10713')


def test_a_varying_discard_has_the_same_scope():
    rc, out, lines = compile_ps('t_discv', S4)
    assert rc == 0, out
    a = oracle('discv_s4')
    keep = ('op602', 'op597', 'op14347', 'op14981', 'op454', 'op427', 'op11095', 'op12716', 'op14764', 'op14763', 'op13973')
    assert ids(lines, *keep) == ids(a, *keep)


def test_alpha_to_coverage_at_4x_is_apples_frame():
    rc, out, lines = compile_ps('t_a2cv', S4 | A2C)
    assert rc == 0, out
    a = oracle('a2c_v_s4')
    keep = ('op3313', 'op10225', 'op584', 'op14981', 'op454', 'op427', 'op11089', 'op11095', 'op14347', 'op13973', 'op14763')
    rest = tuple(k for k in keep if k != 'op14981')               # Apple's scheduler puts the first coverage read one instruction earlier (behind op3313); ours sits behind the conversion
    assert ids(lines, *rest) == ids(a, *rest) and len(ops(lines, 'op14981')) == len(ops(a, 'op14981')) == 2
    for op in ('op10225', 'op584', 'op454', 'op11089', 'op11095'):      # op427's last-use hint differs (T is one value of two halves here: #0x20 instead of #0x10, a hint only)
        assert [shape(x) for x in ops(lines, op)] == [shape(x) for x in ops(a, op)], op


def test_what_has_no_oracle_form_is_still_refused():
    rc, out, _ = compile_ps('t_bl', S4, '--blend', 'add,src_alpha,inv_src_alpha,add,one,inv_src_alpha')
    assert rc != 0 and 'MSCOLOR2' in out                       # blending: Apple's 4x blend is a per-sample loop (op14753, op456, op482), not built
    rc, out, _ = compile_ps('t_dep', S4)
    assert rc != 0 and 'MSCOLOR2' in out                       # SV_Depth: the per-sample loop of op719 / op17165 / op622, not built
    rc, out, _ = compile_ps('t_a2c', 8 << 24 | A2C)
    assert rc != 0 and 'alpha to coverage at 8 samples' in out
    rc, out, _ = compile_ps('t_a2c', 3 << 24 | A2C)
    assert rc != 0


def test_depth_attachment_alone_changes_nothing():
    a, b = oracle('dep_f4_s4'), oracle('plain_s4')            # Metal: a depth buffer with a plain colour pixel shader is the same program (early depth is fixed function)
    assert [shape(x) for x in a] == [shape(x) for x in b]
