# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""GG3R (GG3SPEC R.2 / R.3): the epilogues of the new render-target formats and of targets of mixed formats against Apple's own G17X code (oracle probes of
./scratch/gg3spec/probes/rtfmt, the fragment programs are in tests/data/gg3r/*.dis).  The test compares the store skeleton: the pack instructions (id + mode), the stores (id, mask, tile offset)
and the pixel-order waits / releases; registers and the way the values arrive (Apple's programs copy uniforms) differ.  The byte level of every oracle row is capg/tests/capg_rows_gg3r.tsv.

Needs AGX3CC=/path/to/agx3cc (make -C tools/agx3c/native OUT=... RA_GEN=... agx3cc); SKIPs without it."""
import os
import re
import subprocess
import tempfile

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '../../..'))
DATA = os.path.join(HERE, 'data', 'gg3r')
VC_PS = os.path.join(ROOT, 'tests/agxumd_host/data/vc_ps.cso')
MRT_PS = os.path.join(ROOT, 'tests/agxumd_host/data/mrt4_ps.cso')
AGX3CC = os.environ.get('AGX3CC', './scratch/agx-gg3r-build/native/agx3cc')
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK) or not os.path.exists(MRT_PS), reason='agx3cc (native compiler) not built')

PACK = {10245, 10246, 10257, 14567, 14568, 990}
STORE = {13963, 13971, 13987, 13995, 14003, 14019}
WAIT = {14764, 14763}


def skeleton(lines, ours):
    pk, st, wt = [], [], []
    for ln in lines:
        m = re.search(r'\bop(\d+)\s+(.*?)(?:\s*;.*)?$', ln.strip())
        if not m:
            continue
        op = int(m.group(1))
        a = [x.strip() for x in m.group(2).split(',')]
        if op in PACK:
            pk.append((op, a[2] if op != 990 else '-'))
        elif op in STORE:
            st.append((op, a[2], a[3]))
        elif op in WAIT:
            wt.append((op,) + tuple(a))
    return sorted(pk), sorted(st), wt


def oracle(name):
    return skeleton(open(os.path.join(DATA, name + '.dis')).read().splitlines(), False)


def ours(shader, args):
    d = tempfile.mkdtemp()
    r = subprocess.run([AGX3CC, '--stage', 'ps', '--listing', '--name', 't', '-o', d] + args + [shader], capture_output=True, text=True)
    if r.returncode:
        return None, r.stderr.strip()
    return skeleton(open(os.path.join(d, 't.s')).read().splitlines(), True), ''


SINGLE = [('R8Snorm', 'r8_snorm'), ('RG8Snorm', 'rg8_snorm'), ('R8Uint', 'r8_uint'), ('R8Sint', 'r8_sint'), ('R16Unorm', 'r16_unorm'), ('R16Snorm', 'r16_snorm'), ('R16Uint', 'r16_uint'),
          ('R16Sint', 'r16_sint'), ('RG16Unorm', 'rg16_unorm'), ('RG16Snorm', 'rg16_snorm'), ('RGBA16Unorm', 'rgba16_unorm'), ('RGBA16Snorm', 'rgba16_snorm'), ('R32Sint', 'r32_sint'),
          ('RG32Float', 'rg32_float'), ('RG32Uint', 'rg32_uint'), ('RGBA32Uint', 'rgba32_uint'), ('RGBA32Sint', 'rgba32_sint'), ('RG11B10Float', 'rg11b10_float')]


@pytest.mark.parametrize('oname,fmt', SINGLE)
def test_single_format(oname, fmt):
    want = oracle('single_' + oname)
    got, err = ours(VC_PS, ['--rt-format', fmt])
    assert got is not None, err
    assert got == want, '%s: ours %r\noracle %r' % (fmt, got, want)


def keyargs(fmts):
    a = ['--mixed-rt']
    for i, f in enumerate(fmts):
        a += ['--rt', '%d=%s' % (i, f)]
    return a


MIXED = [('mrt3', ['rgba16_float', 'rgba8_unorm', 'r32_float']), ('mrt3b', ['rg32_float', 'rgba8_unorm', 'r16_unorm']),
         ('mrt4', ['rgba8_unorm', 'r8_unorm', 'rgba16_unorm', 'rg16_float']), ('mrt2', ['rgba32_float', 'r8_uint']), ('mrt3u', ['rg11b10_float', 'r16_snorm', 'rgba16_snorm'])]


@pytest.mark.parametrize('oname,fmts', MIXED)
def test_mixed_targets(oname, fmts):
    """the packs and stores (id, mask, tile offset) equal Apple's; the waits are the same set (the order of the stores is ours: highest target first, as the r_mrt4 capture)"""
    want = oracle(oname)
    got, err = ours(MRT_PS, keyargs(fmts))
    assert got is not None, err
    assert got[0] == want[0]
    assert got[1] == want[1], 'stores: ours %r\noracle %r' % (got[1], want[1])
    assert sorted(got[2]) == sorted(want[2])


def test_null_slot_is_the_dense_program():
    """a NULL slot (key format none between two targets) compiles to the dense two-target program of the oracle (rgba8 + r32f, tile offset 0 / 4)"""
    want = oracle('mrt2d')
    got, err = ours(MRT_PS, ['--mixed-rt', '--rt', '0=rgba8_unorm', '--rt', '1=none', '--rt', '2=r32_float'])
    assert got is not None, err
    assert got[0] == want[0]
    assert got[1] == want[1]


def test_refusals():
    got, err = ours(MRT_PS, ['--rt-format', 'rgba16_float', '--rt', '1=rgba8_unorm'])
    assert got is None and 'another format than target 0' in err                      # without the mixed flag the old refusal stays
    got, err = ours(MRT_PS, keyargs(['rgba8_unorm', 'rgba8_unorm']) + ['--blend', 'add,src_alpha,inv_src_alpha,add,one,zero'])
    assert got is not None                                                              # GG3B: target 0 may blend with several targets (the per-target blend epilogue; was refused in GG3R)
    got, err = ours(MRT_PS, ['--mixed-rt', '--rt', '1=rgba8_unorm', '--rt', '0=none'])
    assert got is not None                                                              # target 0 unbound: the shader's SV_Target0 is dropped


def test_null_slot0_mrtnull0():
    """S10-W1 MRTNULL0 (MRTFIX, unconditional since GGRETIRE2): slot 0 NULL with only target 1 bound: one store at tile offset 0 holding output 1 (the RGBA8 default made four stores from offset 0)"""
    args = ['--mixed-rt', '--rt', '0=none', '--rt', '1=rgba8_unorm']
    on, err = ours(MRT_PS, args)
    assert on is not None, err
    assert len(on[1]) == 1
    assert on[1][0][2].lstrip('#') in ('0x0', '0')
