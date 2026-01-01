# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""INTRT: the epilogues of the 8 / 16-bit integer render targets (AGX3_PK_INT) against Apple's own G17X code (oracle probes tools/agx3c/capg/oracle-intrt: the target gets a flat-varying
value, so the clamp and the merge are per pixel; the fragment programs are in tests/data/intrt/*.dis).  The test compares the epilogue skeleton: clamp selects (id, condition, immediate), op454,
op15359, op610 (destination half) and the stores (id, mask, tile offset).  The clamp bounds are ldimm registers in ours and uniforms in Apple's (its constant pool); the byte level of every
oracle row is capg/tests/capg_rows_intrt.tsv.

Needs AGX3CC=/path/to/agx3cc and dxc (DXC); SKIPs without them."""
import os
import re
import subprocess
import tempfile

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '../../..'))
DATA = os.path.join(HERE, 'data', 'intrt')
VC_PS = os.path.join(ROOT, 'tests/agxumd_host/data/vc_ps.cso')
MRT_PS = os.path.join(ROOT, 'tests/agxumd_host/data/mrt4_ps.cso')
AGX3CC = os.environ.get('AGX3CC', './scratch/agx-intrt-build/native/agx3cc')
DXC = os.environ.get('DXC', './scratch/agxdxil-build/dl-dxc/bin/dxc')
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK) or not os.access(DXC, os.X_OK), reason='agx3cc (native compiler) or dxc not available')

STORE = {13963, 13971, 13987, 13995}


def skeleton(lines):
    out = []
    for ln in lines:
        m = re.search(r'\bop(\d+)\s+(.*?)(?:\s*;.*)?$', ln.strip())
        if not m:
            continue
        op = int(m.group(1))
        a = [x.strip() for x in m.group(2).split(',')]
        if op == 12289:
            out.append((op, a[2], a[5]))
        elif op == 12300:
            out.append((op, a[2]))
        elif op == 454:
            out.append((op, a[4]))
        elif op in (15359, 610):
            if op == 610 and a[1] != '#0x0':      # the preamble's `op610 R0L, #0x1000000000, R0L` (not part of the epilogue)
                continue
            out.append((op, a[0][-1]))
        elif op in STORE:
            out.append((op, a[2], a[3]))
    return sorted(out)


def oracle(name):
    return skeleton(open(os.path.join(DATA, name + '.dis')).read().splitlines())


def dxil(name):
    out = os.path.join(tempfile.mkdtemp(), name + '.dxil')
    r = subprocess.run([DXC, '-nologo', '-T', 'ps_6_0', '-E', 'main', '-Fo', out, os.path.join(DATA, name + '.hlsl')], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    return out


def ours(shader, args):
    d = tempfile.mkdtemp()
    r = subprocess.run([AGX3CC, '--stage', 'ps', '--listing', '--name', 't', '-o', d, '--gg', '0x8000000'] + args + [shader], capture_output=True, text=True)
    if r.returncode:
        return None, r.stderr.strip()
    return open(os.path.join(d, 't.s')).read().splitlines(), ''


FULL = [('RGBA8Uint', 'rgba8_uint', 'ui4'), ('RGBA8Sint', 'rgba8_sint', 'si4'), ('RG8Uint', 'rg8_uint', 'ui2'), ('RG8Sint', 'rg8_sint', 'ii2'), ('RG16Uint', 'rg16_uint', 'ui2'),
        ('RG16Sint', 'rg16_sint', 'ii2'), ('RGBA16Uint', 'rgba16_uint', 'ui4'), ('RGBA16Sint', 'rgba16_sint', 'si4'), ('RGB10A2Uint', 'rgb10a2_uint', 'ui4'),
        ('R8Uint', 'r8_uint', 'ui1'), ('R8Sint', 'r8_sint', 'ii1'), ('R16Uint', 'r16_uint', 'ui1'), ('R16Sint', 'r16_sint', 'ii1')]


@pytest.mark.parametrize('oname,fmt,shader', FULL)
def test_full_target(oname, fmt, shader):
    got, err = ours(dxil(shader), ['--rt-format', fmt])
    assert got is not None, err
    assert skeleton(got) == oracle(oname), '%s: ours %r\noracle %r' % (fmt, skeleton(got), oracle(oname))
    if fmt == 'rgb10a2_uint':                 # ours clamps to the format (1023 / 3); Apple's program clamps to 0xffff (= RGBA16Uint's)
        assert any('#0x3ff' in ln for ln in got) and any(re.search(r'op12715 R\d+, #0x0, #0x3$', ln.strip()) for ln in got)


# Metal write mask (r 8 g 4 b 2 a 1) of the probe -> the D3D mask (r 1 g 2 b 4 a 8)
MASKED = [('m10_RGBA8Uint', 'rgba8_uint', 5), ('m1_RGBA8Uint', 'rgba8_uint', 8), ('m12_RGBA8Sint', 'rgba8_sint', 3), ('m2_RGBA8Sint', 'rgba8_sint', 4),
          ('m12_RGBA16Uint', 'rgba16_uint', 3), ('m1_RGBA16Sint', 'rgba16_sint', 8), ('m4_RG16Sint', 'rg16_sint', 2), ('m8_RG16Uint', 'rg16_uint', 1), ('m4_RG8Uint', 'rg8_uint', 2),
          ('m9_RGB10A2Uint', 'rgb10a2_uint', 9)]


@pytest.mark.parametrize('oname,fmt,wm', MASKED)
def test_write_mask(oname, fmt, wm):
    got, err = ours(VC_PS, ['--rt-format', fmt, '--write-mask', str(wm)])
    assert got is not None, err
    assert skeleton(got) == oracle(oname), '%s mask %u: ours %r\noracle %r' % (fmt, wm, skeleton(got), oracle(oname))


def test_three_bytes():
    """rgba8 uint r g b (oracle m14_RGBA8Uint): P.L = op15359(r, g), b into P.H, lstcol 13971 #0x70.  Apple merges into R3H and copies both halves into R0 (two op610); ours merges into P.L and writes P.H once"""
    got, err = ours(VC_PS, ['--rt-format', 'rgba8_uint', '--write-mask', '7'])
    assert got is not None, err
    want = [x for x in oracle('m14_RGBA8Uint') if x[0] not in (610, 15359)] + [(15359, 'L'), (610, 'H')]
    assert skeleton(got) == sorted(want)


def test_three_halves_are_refused():
    for fmt, wm in (('rgba16_uint', 7), ('rgba16_sint', 14), ('rgb10a2_uint', 7)):
        got, err = ours(VC_PS, ['--rt-format', fmt, '--write-mask', str(wm)])
        assert got is None and 'three channels' in err


def test_mixed_targets():
    """tile offsets of integer targets among others (oracle mrt_b: rgba8 sint / rg16 uint / r8 uint at 0 / 4 / 8; mrt_a: rgb10a2 uint, then r32 uint at 8)"""
    got, err = ours(MRT_PS, ['--mixed-rt', '--rt', '0=rgba8_sint', '--rt', '1=rg16_uint', '--rt', '2=r8_uint'])
    assert got is not None, err
    assert skeleton(got) == oracle('mrt_b')
    got, err = ours(MRT_PS, ['--mixed-rt', '--rt', '0=rgb10a2_uint', '--rt', '1=r32_uint'])
    assert got is not None, err
    st = [x for x in skeleton(got) if x[0] in STORE]
    assert st == [x for x in oracle('mrt_a') if x[0] in STORE]


def test_blend_state_is_ignored():
    """an integer target does not blend (D3D ignores the blend state; Metal refuses the pipeline: the probe bl_RGBA8Uint fails validation): the program is the one without blending"""
    plain, err = ours(dxil('ui4'), ['--rt-format', 'rgba8_uint'])
    assert plain is not None, err
    got, err = ours(dxil('ui4'), ['--rt-format', 'rgba8_uint', '--blend', 'add,src_alpha,inv_src_alpha,add,one,zero'])
    assert got is not None, err
    assert [ln for ln in got if 'op' in ln] == [ln for ln in plain if 'op' in ln]
