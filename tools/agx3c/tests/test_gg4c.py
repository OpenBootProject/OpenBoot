# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""GG4C (AGX3C_GG_VSLOTS 1<<21, AGX3C_GG_CLIPCULL 1<<22): vertex slots through a pointer table, step rates, SV_IsFrontFace as a value, clip / cull distances (GG4SPEC V.1, C).
The instruction forms are Apple's (oracle probes tools/agx3c/capg/oracle-gg4c, byte-exact rows capg/tests/capg_rows_gg4c.tsv); these tests check the program shapes.
Needs AGX3CC=/path/to/agx3cc; SKIPs without it."""
import os
import re
import subprocess
import tempfile

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, 'data', 'gg4c')
DISPY = os.environ.get('AGXORACLE_DISPY', './scratch/agxmetal-g17x/emu/uv/bin/python')
DISBIN = os.path.join(HERE, '..', 'capg', 'disbin.py')
AGX3CC = os.environ.get('AGX3CC', './scratch/agx-gg4c-build/native/agx3cc')
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK), reason='agx3cc (native compiler) not built')
VS_ARGS = ['--stage', 'vs', '--io-by-semantic', '--vgen', '16', '--vattr', '0,0,4,0,0', '--vattr', '1,0,2,0,1', '--vattr', '2,0,2,0,2', '--vvary', '0.0', '--vvary', '1.0']


def run(args, name):
    d = tempfile.mkdtemp()
    r = subprocess.run([AGX3CC, '--listing', '--name', 'x', '-o', d] + args + [os.path.join(DATA, name)], capture_output=True, text=True)
    if r.returncode:
        return None, r.stderr.strip()
    txt = open(os.path.join(d, 'x.s')).read()
    if os.access(DISPY, os.X_OK):       # the whole program (fetch and export blocks included) decoded with Apple's decoder
        txt = subprocess.run([DISPY, DISBIN, os.path.join(d, 'x.code.bin')], capture_output=True, text=True).stdout
    return txt, ''


def ids(text):
    return [int(m.group(1)) for m in re.finditer(r'op(\d+) ', text)]


def test_vslots_a_table_mode():
    t, e = run(['--gg', '0x200000', '--vslot', '0=16,0', '--vslot', '1=16,3', '--vslot', '2=16,2'] + VS_ARGS, 'il_append_aligned.vs.cso')
    assert t is not None, e
    i = ids(t)
    assert t.count('U0/8') == 3 and i.count(13564) >= 3              # one 8-byte pointer load per used slot
    assert i.count(13582) == 1 and 17165 in i                        # float4 fetch (register base + index), rate 2 = instance id >> 1
    assert i.count(11753) >= 3                                       # index * stride
    assert 'SR_VERTEXID' in t and 'SR_INSTID' in t


def test_vslots_rates():
    t, e = run(['--gg', '0x200000', '--vslot', '0=16,0', '--vslot', '1=16,6', '--vslot', '2=16,1'] + VS_ARGS, 'il_append_aligned.vs.cso')
    assert t is not None, e
    assert 11724 in ids(t) and '0x33333334' in t                     # rate 5: hi32(instance * (2^32 / 5 + 1))
    t, e = run(['--gg', '0x200000', '--vslot', '0=16,0', '--vslot', '1=16,4098', '--vslot', '2=16,1'] + VS_ARGS, 'il_append_aligned.vs.cso')
    assert t is None and 'step rate' in e


def test_front_face_value():
    t, e = run(['--stage', 'ps', '--gg', '0x400000'], 'face_culling.ps.cso')
    assert t is not None, e
    assert t.count('SR_BACKFACE') == 2 and ids(t).count(12320) == 2


def test_clip_cull_lowering():
    t, e = run(['--stage', 'vs', '--io-by-semantic', '--gg', '0x400000', '--vgen', '24', '--vattr', '0,0,4,0', '--vattr', '1,16,1,0', '--vattr', '2,20,1,0', '--vvary', '0.0', '--vvary', '5.0', '--vclip', '1,0,5,6'], 'clip_distance.vs.cso')
    assert t is not None, e
    assert 'op10605' in t or 'U5/4' in t                              # the clip distance is exported as varying 5
    t, e = run(['--stage', 'ps', '--io-by-semantic', '--gg', '0x400000', '--pclip', '1,1,5,6'], 'il_append_aligned.ps.cso')
    assert t is not None, e
    assert '0x3f7ffe00' in t                                         # the cull indicator threshold 1 - 2^-15 (CLIPCULLU, unconditional since GGRETIRE2)
