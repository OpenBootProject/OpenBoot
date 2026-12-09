# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""OITCHAIN (OITCHAIN-DECODE, directxtk sdk_oit11): part A, the pixel RWBuffer<uint4> viewed as R8G8B8A8_UINT (DXGI 30) is a packed word: mask + shift + or to ONE 32-bit device store.
With the bit clear the format is refused as before ("pack / unpack not modelled"); atomics on such a view stay refused.  Needs AGX3CC and dxc; SKIPs without them."""
import os
import re
import subprocess
import tempfile

import pytest

from test_psuav import AGX3CC, DXC, DATA

HERE = os.path.dirname(os.path.abspath(__file__))
TSV = os.path.join(HERE, '..', '..', '..', 'win', 'gpu', 'agxumd', 'gg_bits.tsv')
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK) or not os.access(DXC, os.X_OK), reason='agx3cc (native compiler) or dxc not available')


def bit(name):
    m = re.search(r'^(\d+)\t%s\t' % name, open(TSV).read(), re.M)
    return 1 << int(m.group(1)) if m else 0      # a retired bit (#retired line, GGRETIRE7): unconditional, no mask bit


OITCHAIN, PSTBUF = bit('OITCHAIN'), bit('PSTBUF')
BASE = 0x3ff573f7f7905ed4      # the package-215 default (OITCHAIN not in it); a bit the compile needs by name is added below
FMT = ['--typed-fmt', '18=41', '--typed-fmt', '19=30', '--typed-fmt', '20=42']      # u2 R32_FLOAT, u3 R8G8B8A8_UINT, u4 R32_UINT


def compile_ps(name, gg, fmt=FMT):
    d = tempfile.mkdtemp()
    dx = os.path.join(d, name + '.dxil')
    r = subprocess.run([DXC, '-nologo', '-T', 'ps_6_0', '-E', 'main', '-Fo', dx, os.path.join(DATA, name + '.hlsl')], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    r = subprocess.run([AGX3CC, '--stage', 'ps', '--gg', hex(gg), '--io-by-semantic', *fmt, '--listing', '-o', d, '--name', name, dx], capture_output=True, text=True)
    lst = os.path.join(d, name + '.s')
    return r.returncode, r.stdout + r.stderr, open(lst).read().splitlines() if r.returncode == 0 and os.path.exists(lst) else []


def test_twin_define_matches_the_registry():
    ir = open(os.path.join(HERE, '..', 'be', 'agx3_ir.h')).read()
    assert '#define AGX3_GG_OITCHAIN (1ull << %d)' % (OITCHAIN.bit_length() - 1) in ir


def test_rgba8_uint_refused_without_the_bit():
    rc, out, _ = compile_ps('t_oit_pack_ps', BASE)
    assert rc != 0 and 'typed buffer of format 30' in out


def test_rgba8_uint_store_is_one_packed_word_with_the_bit():
    rc, out, lines = compile_ps('t_oit_pack_ps', BASE | OITCHAIN)
    assert rc == 0, out
    ops = [ln.split()[0] for ln in lines]
    assert ops.count('op442') >= 3                      # the & 0xff of the components (the compiler drops one that a clamp already bounds)
    assert ops.count('op14496') == 3                    # the three ors (op442/op15311 shift pairs, the first component stays in place)
    assert sum(1 for ln in lines if ln.startswith('op17333') and 'U8/8' in ln) == 1      # ONE device store at the u3 pair


def test_the_bit_changes_nothing_for_a_32_bit_format():
    fmt = ['--typed-fmt', '18=41', '--typed-fmt', '19=3', '--typed-fmt', '20=42']
    rc0, out0, l0 = compile_ps('t_oit_pack_ps', BASE, fmt)
    rc1, out1, l1 = compile_ps('t_oit_pack_ps', BASE | OITCHAIN, fmt)
    assert rc0 == rc1 and l0 == l1


def test_rgba8_uint_load_is_one_word_and_four_extracts():
    rc, out, lines = compile_ps('t_oit_unpack_ps', BASE | OITCHAIN)
    assert rc == 0, out
    assert sum(1 for ln in lines if ln.startswith('op13555')) == 1      # ONE device load
    rc, out, _ = compile_ps('t_oit_unpack_ps', BASE)
    assert rc != 0 and 'typed buffer of format 30' in out


# ---- part B (OITB-DECODE): the atomic with a used result beside buffer pairs, the late frame fed by the z varying, the compute dynamic local ----
DEFAULT = 0x8ef00072abdecdc      # the package-219 default (OITCHAIN not in it)
FMTR = ['--typed-fmt', '19=42', '--typed-fmt', '20=42']


def compile_cs(name, gg, entry='main', fmt=()):
    d = tempfile.mkdtemp()
    dx = os.path.join(d, name + '.dxil')
    r = subprocess.run([DXC, '-nologo', '-T', 'cs_6_0', '-E', entry, '-Fo', dx, os.path.join(DATA, name + '.hlsl')], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    r = subprocess.run([AGX3CC, '--stage', 'cs', '--compact-slots', '--gg', hex(gg), '--listing', '-o', d, '--name', name, *fmt, dx], capture_output=True, text=True)
    lst = os.path.join(d, name + '.s')
    return r.returncode, r.stdout + r.stderr, open(lst).read().splitlines() if r.returncode == 0 and os.path.exists(lst) else []


def oracle_ops(case):
    out, prog = [], -1
    for ln in open(os.path.join(DATA, 'oracle', case + '.dis')):
        m = re.match(r'== program (\d+)', ln)
        if m:
            prog = int(m.group(1))
        m = re.match(r'\s*[0-9a-f]{4}\s+\d+ (op\d+ .*?)\s*;', ln)
        if prog == 1 and m:
            out.append(m.group(1).strip())
    return out


def test_oracle_fs_oit_is_present():
    assert os.path.exists(os.path.join(DATA, 'oracle', 'fs_oit.dis'))


def test_atomic_with_result_refused_without_the_bit():
    rc, out, _ = compile_ps('t_oit_fill_ps', DEFAULT)
    assert rc != 0 and ('with a result' in out or 'typed buffer of format 30' in out)
    rc, out, _ = compile_ps('t_oit_result_ps', DEFAULT, FMTR)
    assert rc != 0 and 'with a result' in out


def test_fill_ps_matches_fs_oit_core():
    rc, out, lines = compile_ps('t_oit_fill_ps', DEFAULT | OITCHAIN)
    assert rc == 0, out
    ops = [ln.split()[0] for ln in lines]
    assert ops.count('op16257') == 1 and ops.count('op10966') == 1 and ops.count('op10918') == 0
    a = [ln for ln in lines if ln.startswith('op16257')][0]
    assert 'U2/8' in a and 'U14/4' in a and 'U4/8' in a and 'U0/8' in a            # fs_oit: table U2/8, handle U14/4 behind four pairs (CBV + three buffers), samplers U4/8, window U0/8
    o = [x for x in oracle_ops('fs_oit') if x.startswith(('op16257', 'op10966'))]
    assert 'U2/8' in o[0] and 'U14/4' in o[0] and 'U4/8' in o[0]
    d = [ln for ln in lines if ln.startswith('op10966')][0].split(',')
    assert d[2].strip() == '#0x20040200'      # the add code; the oracle's op10966 has the same code word
    assert o[1].split(',')[2].strip() == '#0x20040200'
    assert ops.index('op14764') < ops.index('op16257') < ops.index('op10966')      # pixwait, address, atomic (fs_oit order)
    assert ops[-4:] == ['op14764', 'op622', 'op14763', 'op706']                    # the late depth frame ends the program (fs_oit: op622 + pixrel)
    assert 'ps_img_form 1540' in out                                                # ATOMIC (4) | the last pair 6 << 8 (b0 = pair 3, u2..u4 = pairs 4..6)
    assert 'varying slot 5 location 31 component 0' in out                          # the z varying feeds the frame


def test_result_ps_handle_is_u8_behind_one_buffer():
    rc, out, lines = compile_ps('t_oit_result_ps', DEFAULT | OITCHAIN, FMTR)
    assert rc == 0, out
    a = [ln for ln in lines if ln.startswith('op16257')][0]
    assert 'U8/4' in a and 'U2/8' in a and 'U4/8' in a                              # fs_result: handle U8
    assert sum(1 for ln in lines if ln.startswith('op10966')) == 1
    assert 'ps_img_form 772' in out                                                 # 4 | 3 << 8


def test_bit_clear_listing_of_an_atomic_without_buffers_is_unchanged():
    # the no-result atomic of the PSATOM tests keeps its form and handle U6 with or without the bit
    from test_psuav import BASE as PB, compile_ps as cps, PSUAV
    rc0, out0, l0 = cps('t_pstexaa_ps', PB | PSUAV)
    rc1, out1, l1 = cps('t_pstexaa_ps', PB | PSUAV | OITCHAIN)
    assert rc0 == 0 and rc1 == 0 and l0 == l1
    assert any(ln.startswith('op16257') and 'U6/4' in ln for ln in l0)


def test_compute_dynamic_local_refused_without_the_bit_compiled_with_it():
    rc, out, _ = compile_cs('t_oit_dynlocal_cs', DEFAULT)
    assert rc != 0 and 'NIR instruction' in out
    rc, out, lines = compile_cs('t_oit_dynlocal_cs', DEFAULT | OITCHAIN)
    assert rc == 0, out
    assert lines


def test_sort_and_render_cs_of_the_real_oit_sample():
    rc, out, _ = compile_cs('t_oit_cs_real', DEFAULT, 'SortAndRenderCS')
    assert rc != 0 and 'NIR instruction' in out
    rc, out, lines = compile_cs('t_oit_cs_real', DEFAULT | OITCHAIN, 'SortAndRenderCS')
    assert rc == 0, out
    assert lines


def test_compute_without_a_dynamic_array_is_byte_identical_with_the_bit():
    rc0, out0, l0 = compile_cs('t_oit_cs_real', DEFAULT, 'CreatePrefixSum_Pass0_CS')
    rc1, out1, l1 = compile_cs('t_oit_cs_real', DEFAULT | OITCHAIN, 'CreatePrefixSum_Pass0_CS')
    assert rc0 == 0 and rc1 == 0 and l0 == l1


def compile_dxil(name, path, gg):
    d = tempfile.mkdtemp()
    r = subprocess.run([AGX3CC, '--stage', 'cs', '--compact-slots', '--gg', hex(gg), '-o', d, '--name', name, path], capture_output=True, text=True)
    return r.returncode, r.stdout + r.stderr


@pytest.mark.parametrize('name,why', [('CreatePrefixSum_Pass1_CS', 'ior of a boolean and an integer'), ('SortAndRenderCS', 'NIR instruction type 1')])
def test_dxilconv_oit_kernels_of_the_umd_route(name, why):
    """the DXIL the UMD's dxilconv route hands the compiler (UAVCS drv.bin of the real OIT11 DXBC): the bool / int mix and the uint[128] local array only the bit lifts"""
    path = os.path.join(DATA, 'oracle', 'oit_cs_%s.dxilconv.dxil' % name)
    rc, out = compile_dxil(name, path, DEFAULT)
    assert rc != 0 and why in out
    rc, out = compile_dxil(name, path, DEFAULT | OITCHAIN)
    assert rc == 0, out
    m = re.search(r'code_size (\d+)', out)
    assert m and int(m.group(1)) < 45056, out      # a compute kernel is at most 45056 bytes (AGX_CSB_CODE_MAX): the stride-4 array of dxilconv (uint[128] at 4 * i) is compressed to uint[32]
