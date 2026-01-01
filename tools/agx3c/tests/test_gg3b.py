# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""GG3B (AGX_GG_MRT extended): blending and write masks of render targets 1..7 against Apple's own G17X code (oracle probes ./scratch/gg3b/probes, run.sh / run2.sh, the fragment programs are in
tests/data/gg3b/*.dis).  The oracle is a Metal pipeline with per-attachment blend / writeMask.  The test compares the skeleton of the epilogue: the tile loads (lldcol id, mask, tile offset, the
pixwait in front of each), the packs (id + mode), the stores (id, mask, tile offset) and the pixel-order waits / releases.  Registers, the order of the arithmetic and the load tokens differ (Apple
gives the loads the tokens 8, 1, 2, 3, the compiler token 8 for all); the byte level of the oracle rows is capg/tests/capg_rows_gg3b.tsv.

Needs AGX3CC=/path/to/agx3cc (make -C tools/agx3c/native OUT=... RA_GEN=... agx3cc); SKIPs without it."""
import os
import re
import subprocess
import tempfile

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '../../..'))
DATA = os.path.join(HERE, 'data', 'gg3b')
MRT_PS = os.path.join(ROOT, 'tests/agxumd_host/data/mrt4_ps.cso')
AGX3CC = os.environ.get('AGX3CC', './scratch/agx-gg3b-build/native/agx3cc')
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK) or not os.path.exists(MRT_PS), reason='agx3cc (native compiler) not built')

PACK = {10245, 10246, 10257, 990}
LOAD = {12999, 13015, 12991}
STORE = {13963, 13971, 13987, 13995, 14003, 14019}
WAIT = {14764, 14763}
ALPHA = 'add,src_alpha,inv_src_alpha,add,one,zero'
PREMUL = 'add,one,inv_src_alpha,add,one,zero'
ADD = 'add,one,one,add,one,one'


def skeleton(text):
    ld, pk, st, wt, un = [], [], [], [], 0
    for ln in text.splitlines():
        m = re.search(r'\bop(\d+)\s+(.*?)(?:\s*;.*)?$', ln.strip())
        if not m:
            continue
        op = int(m.group(1))
        a = [x.strip() for x in m.group(2).split(',')]
        if op in LOAD:
            ld.append((op, a[2], a[3]))
        elif op in PACK and not (op == 990):
            pk.append((op, a[2]))
        elif op in STORE:
            st.append((op, a[2], a[3]))
        elif op in WAIT:
            wt.append((op,) + tuple(a))
        elif op in (14432, 14433):
            un += 1
    return ld, sorted(pk), st, wt, un


def oracle(name):
    return skeleton(open(os.path.join(DATA, name + '.dis')).read())


def ours(args):
    d = tempfile.mkdtemp()
    r = subprocess.run([AGX3CC, '--stage', 'ps', '--listing', '--name', 't', '-o', d, '--mixed-rt'] + args + [MRT_PS], capture_output=True, text=True)
    if r.returncode:
        return None, r.stderr.strip()
    return skeleton(open(os.path.join(d, 't.s')).read()), ''


def targets(fmts):
    a = []
    for i, f in enumerate(fmts):
        a += ['--rt', '%d=%s' % (i, f)]
    return a


def blend(t, eq):
    return ['--blend', eq] if t == 0 else ['--rt-blend', '%d=%s' % (t, eq)]


def mask(t, m):
    return ['--write-mask', str(m)] if t == 0 else ['--rt-mask', '%d=%d' % (t, m)]


R8 = ['rgba8_unorm'] * 2
R8_3 = ['rgba8_unorm'] * 3
R8_4 = ['rgba8_unorm'] * 4
# oracle name, targets, [(target, blend eq)], [(target, D3D mask)]
BLEND = [
    ('m2_b1_alpha', R8, [(1, ALPHA)], []), ('m2_b1_premul', R8, [(1, PREMUL)], []), ('m2_b1_add', R8, [(1, ADD)], []), ('m2_b0_alpha', R8, [(0, ALPHA)], []),
    ('m2_b01_alpha', R8, [(0, ALPHA), (1, ALPHA)], []), ('m2_b01_mix', R8, [(0, ADD), (1, ALPHA)], []),
    ('m3_b1_alpha', R8_3, [(1, ALPHA)], []), ('m3_b2_alpha', R8_3, [(2, ALPHA)], []), ('m3_b12_alpha', R8_3, [(1, ALPHA), (2, ALPHA)], []),
    ('m3_b02_alpha', R8_3, [(0, ALPHA), (2, ALPHA)], []), ('m3_b012_alpha', R8_3, [(0, ALPHA), (1, ALPHA), (2, ALPHA)], []),
    ('m4_b2_alpha', R8_4, [(2, ALPHA)], []), ('m4_b3_alpha', R8_4, [(3, ALPHA)], []), ('m4_b13_alpha', R8_4, [(1, ALPHA), (3, ALPHA)], []),
    ('m4_b0123_alpha', R8_4, [(t, ALPHA) for t in range(4)], []),
    ('m3f_b1_alpha', ['rgba16_float', 'rgba8_unorm', 'r32_float'], [(1, ALPHA)], []), ('m3f_b0_alpha', ['rgba16_float', 'rgba8_unorm', 'r32_float'], [(0, ALPHA)], []),
    ('m2f_b1_alpha', ['rgba8_unorm', 'rgba16_float'], [(1, ALPHA)], []),
]
MASK = [
    ('m2_w1_ra', R8, [], [(1, 9)]), ('m2_w1_rgb', R8, [], [(1, 7)]), ('m2_w0_ra', R8, [], [(0, 9)]), ('m2_w01', R8, [], [(0, 9), (1, 6)]),
    ('m3_w2_ra', R8_3, [], [(2, 9)]), ('m3_w12', R8_3, [], [(1, 9), (2, 6)]),
    ('m4_w3_ra', R8_4, [], [(3, 9)]), ('m4_w23', R8_4, [], [(2, 9), (3, 6)]), ('m4_w1_rgb', R8_4, [], [(1, 7)]), ('m4_w1_g', R8_4, [], [(1, 2)]), ('m4_w1_a', R8_4, [], [(1, 8)]),
    ('m4_w1_rg', R8_4, [], [(1, 3)]), ('m4_w0_g_w1_b', R8_4, [], [(0, 2), (1, 4)]),
    ('m2_b1_alpha_w1', R8, [(1, ALPHA)], [(1, 9)]), ('m2_b1_alpha_rgb', R8, [(1, ALPHA)], [(1, 7)]), ('m2_b0_alpha_w1_rg', R8, [(0, ALPHA)], [(1, 3)]),
]


def run(name, fmts, bl, mk):
    args = targets(fmts)
    for t, eq in bl:
        args += blend(t, eq)
    for t, m in mk:
        args += mask(t, m)
    return ours(args)


@pytest.mark.parametrize('name,fmts,bl,mk', BLEND + MASK)
def test_epilogue_skeleton(name, fmts, bl, mk):
    """blends: the loads / stores / waits are Apple's in order; masks: the same set (Apple orders the stores of masked targets by the readiness of their packs, we keep highest target first)"""
    want = oracle(name)
    got, err = run(name, fmts, bl, mk)
    assert got is not None, err
    key = sorted if mk and not bl else (lambda x: x)
    assert got[0] == want[0], 'loads: ours %r\noracle %r' % (got[0], want[0])
    assert key(got[2]) == key(want[2]), 'stores: ours %r\noracle %r' % (got[2], want[2])
    assert key(got[3]) == key(want[3]), 'waits: ours %r\noracle %r' % (got[3], want[3])
    assert got[1] == want[1], 'packs: ours %r\noracle %r' % (got[1], want[1])
    assert got[4] == want[4], 'unpacks'


def test_refusals():
    got, err = ours(targets(R8) + ['--rt-blend', '1=' + ALPHA])
    assert got is not None
    d = tempfile.mkdtemp()
    r = subprocess.run([AGX3CC, '--stage', 'ps', '--listing', '--name', 't', '-o', d] + targets(R8) + ['--rt-blend', '1=' + ALPHA, MRT_PS], capture_output=True, text=True)
    assert r.returncode != 0 and 'other than 0' in r.stderr                      # without the MRT flag a blended target > 0 is refused as before
    got, err = ours(targets(R8) + ['--rt-blend', '1=add,src1_color,inv_src1_color,add,one,zero'])
    assert got is None and 'SRC1' in err                                           # dual source needs target 0 alone
    got, err = ours(targets(['rgba8_unorm', 'rgba16_float']) + ['--rt-mask', '1=9'])
    assert got is None and 'write mask' in err                                     # a mask on rgba16f: no oracle form here
    got, err = ours(targets(['rgba8_unorm', 'r8_unorm']) + ['--rt-blend', '1=' + ALPHA])
    assert got is not None                                                         # r8 blends with the single-target forms
