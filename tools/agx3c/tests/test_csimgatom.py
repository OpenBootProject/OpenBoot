# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""UAVATOM1 (AGX3C_GG_CSIMGATOM): RW texture atomics in a compute kernel (vkd3d uav-atomics on the RWTexture2D<uint> / <int> variants).
Apple's forms (oracle UAVCS-DECODE-data/oracle_imgatom k_*.dis, byte rows capg/tests/capg_rows_csimgatom.tsv): op16257 texel address (table U0/8, handle word U<h>/4 behind the last buffer pair, samplers U2/8, staged
window), then op10918 without a result, op10966 with a result (add, exchange), op10967 compare-exchange.  With the bit clear every one of these kernels is refused as before.  Needs AGX3CC and dxc; SKIPs without them."""
import os
import re
import subprocess
import tempfile

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
AGX3CC = os.environ.get('AGX3CC', './scratch/psuav/native/agx3cc')
DXC = os.environ.get('DXC', './scratch/agxdxil-build/dl-dxc/bin/dxc')
DATA = os.path.join(HERE, 'data', 'csimgatom')
ORACLE = 'UAVCS-DECODE-data/oracle_imgatom'
TSV = os.path.join(HERE, '..', '..', '..', 'win', 'gpu', 'agxumd', 'gg_bits.tsv')
pytestmark = pytest.mark.skipif(not os.access(AGX3CC, os.X_OK) or not os.access(DXC, os.X_OK), reason='agx3cc (native compiler) or dxc not available')
BASE = 0x3f93d3d & ~(1 << 5)


def bit(name):
    return 1 << int(re.search(r'^(\d+)\t%s\t' % name, open(TSV).read(), re.M).group(1))


CSIMGATOM = bit('CSIMGATOM')


def compile_cs(name, gg):
    d = tempfile.mkdtemp()
    dx = os.path.join(d, name + '.dxil')
    r = subprocess.run([DXC, '-nologo', '-T', 'cs_6_0', '-E', 'main', '-Fo', dx, os.path.join(DATA, name + '.hlsl')], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    r = subprocess.run([AGX3CC, '--stage', 'cs', '--compact-slots', '--gg', hex(gg), '--listing', '-o', d, '--name', name, dx], capture_output=True, text=True)
    lst = os.path.join(d, name + '.s')
    return r.returncode, r.stdout + r.stderr, open(lst).read().splitlines() if r.returncode == 0 and os.path.exists(lst) else [], d


def ids(lines):
    return [ln.split()[0] for ln in lines]


def oracle_ops(case):
    out = []
    for ln in open(os.path.join(ORACLE, case + '.dis')):
        m = re.match(r'\s*[0-9a-f]+\s+\d+ (op\d+ .*?)\s*;', ln)
        if m:
            out.append(m.group(1).strip())
    return out


def shape(line):
    """the operands of an atomic line without the flag word, the register numbers and the token words"""
    f = [x.strip() for x in line.split(' ', 1)[1].split(',')]
    return [re.sub(r'R\d+(_R\d+)?', 'R', x) for x in f[1:]]


@pytest.mark.parametrize('name', ['i_atom_tex_cs', 'i2_atom_tex_add_cs', 'i3_atom_tex_int_cs', 'i4_atom_tex_res_cs'])
def test_refused_without_the_bit_compiled_with_it(name):
    rc, out, _, _ = compile_cs(name, BASE)
    assert rc != 0 and 'RW texture atomics' in out, out
    rc, out, lines, _ = compile_cs(name, BASE | CSIMGATOM)
    assert rc == 0, out
    assert '16257' in ' '.join(ids(lines)).replace('op', '')


def test_twin_define_matches_the_registry():
    ir = open(os.path.join(HERE, '..', 'be', 'agx3_ir.h')).read()
    m = re.search(r'#define AGX3_GG_CSIMGATOM \(1ull << (\d+)\)', ir)
    assert m and (1 << int(m.group(1))) == CSIMGATOM


def test_add_is_apples_k_add():
    rc, out, lines, _ = compile_cs('i2_atom_tex_add_cs', BASE | CSIMGATOM)
    assert rc == 0, out
    a = [x for x in oracle_ops('k_add') if x.startswith(('op16257 ', 'op10918 '))]
    ours = [x for x in lines if x.startswith(('op16257 ', 'op10918 '))]
    assert len(ours) == 2
    assert ids(ours) == ids(a)
    assert 'U0/8' in ours[0] and 'U2/8' in ours[0] and 'U6/4' in ours[0]            # table, samplers, the handle word behind (tex, smp, cbv): U6/4 as the oracle's one-buffer kernel
    assert ours[1].split(',')[1].strip() == '#0x20040200'
    assert 'binding cls 4 space 0 reg 0 slot 0' in out and 'binding cls 10 space 0 reg 0 slot 3' in out


def test_all_forms_of_the_vkd3d_case():
    rc, out, lines, _ = compile_cs('i_atom_tex_cs', BASE | CSIMGATOM)
    assert rc == 0, out
    i = ids(lines)
    assert i.count('op16257') == 11 and i.count('op10918') == 8 and i.count('op10966') == 1 and i.count('op10967') == 2, i
    codes = sorted(x.split(',')[2 if x.startswith(('op10966', 'op10967')) else 1].strip() for x in lines if x.startswith(('op10918 ', 'op10966 ', 'op10967 ')))
    assert codes == sorted('#0x200402%02x' % c for c in (8, 3, 0, 9, 6, 4, 0xa, 2, 0, 3, 0)), codes
    # the result forms are the oracle's (k_xchg / k_cmpx) up to registers
    for case, op in (('k_xchg', 'op10966'), ('k_cmpx', 'op10967')):
        a = [x for x in oracle_ops(case) if x.startswith(op + ' ')][0]
        o = [x for x in lines if x.startswith(op + ' ')][0]
        assert shape(a)[1:3] == shape(o)[1:3] and shape(a)[4:7] == shape(o)[4:7], (a, o)      # ctl, the pair, the three words behind it (flag words carry the tokens; the pair's own modifier and the data modifier are not compared)
    assert [x for x in lines if x.startswith('op10967 ')][0].split(',')[2].strip() == '#0x20040203'


def test_signed_min_max_codes():
    rc, out, lines, _ = compile_cs('i3_atom_tex_int_cs', BASE | CSIMGATOM)
    assert rc == 0, out
    codes = [x.split(',')[1].strip() for x in lines if x.startswith('op10918 ')]
    assert codes == ['#0x20040207', '#0x20040205'], codes


def test_encodings_decode_through_the_black_box():
    try:
        from tools.agx3c.asm import blackbox as BB
    except Exception:
        pytest.skip('black box unavailable')
    rc, out, lines, d = compile_cs('i_atom_tex_cs', BASE | CSIMGATOM)
    assert rc == 0, out
    code = open(os.path.join(d, 'i_atom_tex_cs.code.bin'), 'rb').read()
    try:
        text = BB.disassemble(code)
    except Exception as e:
        pytest.skip('black box: %s' % e)
    assert 'undecodable' not in text
    for op in ('op10966', 'op10967', 'op10918'):
        dec = [re.sub(r'\s*;.*$', '', x) for x in text.split('\n') if x.startswith(op + ' ')]
        ours = [x for x in lines if x.startswith(op + ' ')]
        # the modifier words (#0x0 / #0x10) of the pair and the data are not all part of the bytes: compare without them (the oracle k_xchg prints #0x0 behind the pair, our listing keeps the read's #0x10)
        norm = lambda x: re.sub(r',\s*#0x(10|0)\b', '', x)
        assert [norm(x) for x in dec] == [norm(x) for x in ours], (op, dec, ours)


def test_results_stored_to_a_buffer_encode():
    """the data of the first exchange is a constant-buffer load (token 8): the flag word of op10966 / op10967 cannot carry a wait on tokens 5..8, the compile puts it on a carrier (it was refused by the encoder before)"""
    rc, out, lines, _ = compile_cs('i4_atom_tex_res_cs', BASE | CSIMGATOM)
    assert rc == 0, out
    for x in lines:
        if x.startswith(('op10966 ', 'op10967 ')):
            assert not int(x.split(',')[1].strip().lstrip('#'), 16) >> 28, x


def test_a_dropped_result_stays_reserved_until_its_token_is_waited():
    """hardware probe csimg-diag3: CompareStore's dead destination register was taken by the next constant and overwritten by the late result (`old == 2` compared against 3): each dropped result is read by a staging copy that waits for it"""
    rc, out, lines, _ = compile_cs('i_atom_tex_cs', BASE | CSIMGATOM)
    assert rc == 0, out
    dest = [(k, x.split(',')[0].split()[1]) for k, x in enumerate(lines) if x.startswith('op10967 ')]
    # the first compare-exchange of the kernel (CompareStore) has no reader: the next instruction is a staging copy of its destination
    k, d = dest[0]
    assert lines[k + 1].startswith('op612 ') and lines[k + 1].split(',')[3].strip().startswith(d), lines[k:k + 2]
